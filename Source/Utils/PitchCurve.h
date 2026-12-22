#pragma once

#include <juce_core/juce_core.h>
#include <cstdint>
#include <algorithm>
#include <optional>
#include <vector>
#include <memory>
#include <atomic>
#include <cmath>
#include <limits>
#include "F0Timeline.h"
#include "AudioEditingScheme.h"
#include "Note.h"
#include "PitchUtils.h"
#include "../DSP/PitchShiftRateContract.h"

namespace OpenTune {

struct PitchCorrectionSegment {
    int startFrame;
    int endFrame;
    std::vector<float> f0Data;
    // 手工段重算所需的原始绘制基线；NoteBased 段不需要。
    std::vector<float> baseF0Data;

    struct ParameterSnapshot {
        float retuneSpeed = PitchControlConfig::kDefaultRetuneSpeedNormalized;
        float vibratoDepth = PitchControlConfig::kDefaultVibratoDepth;
        float vibratoRate = PitchControlConfig::kDefaultVibratoRateHz;
        float pitchDriftScale = 1.0f;
        // F0 选区编辑和 SNAP 授权整段参数快照；未授权时参数由音符派生。
        // 显式选择同一数值也改变授权源，所以不能靠数值比较推断。
        bool parametersAuthored = false;
    };
    ParameterSnapshot parameterSnapshot;

    enum class Source : uint8_t {
        None = 0,
        NoteBased = 1,
        HandDraw = 2,
        LineAnchor = 3
    };
    Source source = Source::None;

    PitchCorrectionSegment() = default;
    PitchCorrectionSegment(int start, int end, const std::vector<float>& data, Source src = Source::None)
        : startFrame(start), endFrame(end), f0Data(data), source(src) {}
};

// NoteBased 重算参数：音符自身存储值是权威，只有显式覆盖（F0 选区参数编辑）
// 才改写字段；空 = 用目标音符自己的值。
struct NoteCorrectionParams {
    float sourcePitchRatio = 1.0f;
    // 遗留哨兵解析值：音符 retuneSpeed < 0 表示"跟随全局旋钮"，此处给出本次生效值。
    float followGlobalRetuneSpeed = PitchControlConfig::kDefaultRetuneSpeedNormalized;
    std::optional<PitchCorrectionSegment::ParameterSnapshot> explicitParameters;
    // SNAP 授权音符的存储索引：升序去重，snapshotForNote 用二分判定。
    std::vector<std::size_t> snapTargets;
};

// 手工段来源谓词：只用于 computeVocoderMask 的渲染路由，不参与任何写权限判断。
inline bool isManualCorrectionSource(PitchCorrectionSegment::Source source) noexcept
{
    return source == PitchCorrectionSegment::Source::HandDraw
        || source == PitchCorrectionSegment::Source::LineAnchor;
}

// 段内容相等的唯一谓词：逐字段比较（含参数快照与授权位），不含任何容差。
// 规划端的写区差分与提交端的分段去重共用这一份真值，不得各写一份。
inline bool sameSegmentContent(const PitchCorrectionSegment& left,
                               const PitchCorrectionSegment& right) noexcept
{
    return left.startFrame == right.startFrame
        && left.endFrame == right.endFrame
        && left.source == right.source
        && left.f0Data == right.f0Data
        && left.baseF0Data == right.baseF0Data
        && left.parameterSnapshot.retuneSpeed == right.parameterSnapshot.retuneSpeed
        && left.parameterSnapshot.vibratoDepth == right.parameterSnapshot.vibratoDepth
        && left.parameterSnapshot.vibratoRate == right.parameterSnapshot.vibratoRate
        && left.parameterSnapshot.pitchDriftScale == right.parameterSnapshot.pitchDriftScale
        && left.parameterSnapshot.parametersAuthored == right.parameterSnapshot.parametersAuthored;
}

// 持久化加载边界的一次性归一：恢复 f0Data/baseF0Data 与帧跨度的不变量。
// 负 startFrame、f0Data 为空或区间倒置的段丢弃；f0Data 不足时收缩 endFrame，
// 超出时截断尾部；baseF0Data 与 f0Data 对齐，错位时丢弃。
inline void normalizeLoadedCorrectionSegmentLengths(std::vector<PitchCorrectionSegment>& segments)
{
    std::vector<PitchCorrectionSegment> normalized;
    normalized.reserve(segments.size());
    for (auto& segment : segments) {
        if (segment.startFrame < 0 || segment.f0Data.empty()
            || segment.startFrame >= segment.endFrame)
            continue;
        const auto declaredSpan = static_cast<size_t>(segment.endFrame - segment.startFrame);
        if (segment.f0Data.size() < declaredSpan)
            segment.endFrame = segment.startFrame + static_cast<int>(segment.f0Data.size());
        else if (segment.f0Data.size() > declaredSpan)
            segment.f0Data.resize(declaredSpan);
        if (segment.baseF0Data.size() > segment.f0Data.size())
            segment.baseF0Data.resize(segment.f0Data.size());
        else if (!segment.baseF0Data.empty() && segment.baseF0Data.size() < segment.f0Data.size())
            segment.baseF0Data.clear();
        normalized.push_back(std::move(segment));
    }
    segments.swap(normalized);
}

static std::vector<bool> computeVocoderMask(
    const std::vector<float>& originalF0,
    const std::vector<PitchCorrectionSegment>& correctionSegments)
{
    const int numFrames = static_cast<int>(originalF0.size());
    std::vector<bool> mask(numFrames, false);
    for (const auto& seg : correctionSegments) {
        for (int f = seg.startFrame; f < seg.endFrame && f < numFrames; ++f) {
            const int offset = f - seg.startFrame;
            if (offset < 0 || offset >= static_cast<int>(seg.f0Data.size())) continue;
            const float corrected = seg.f0Data[static_cast<size_t>(offset)];
            if (corrected <= 0.0f) continue;
            if (isManualCorrectionSource(seg.source)) {
                // 手工段一律声码器（决策 1）：原轨无声的帧同样路由到声码器，
                // 只要求修正值本身有效；不参与 ±75 音分轻量合同筛选。
                mask[static_cast<size_t>(f)] = true;
                continue;
            }
            const float original = originalF0[static_cast<size_t>(f)];
            if (original <= 0.0f) continue;
            if (!isPitchShiftRateWithinCents(
                    static_cast<double>(corrected) / static_cast<double>(original),
                    kPitchShiftThresholdCents))
                mask[static_cast<size_t>(f)] = true;
        }
    }
    return mask;
}

// 能量向量与其峰值的不可变值对象：发布时计算一次峰值，correction-only 快照共享同一对象。
struct OriginalEnergy
{
    explicit OriginalEnergy(std::vector<float> energySamples);
    const std::vector<float> samples;
    const float clipRefMag;
};
using EnergyRef = std::shared_ptr<const OriginalEnergy>;
using OriginalF0Ref = std::shared_ptr<const std::vector<float>>;

class PitchCurveSnapshot {
public:
    // 原始分析发布时创建只读数据，后续修音快照共享原始 F0 和能量。
    PitchCurveSnapshot(
        std::vector<float> originalF0,
        std::vector<float> originalEnergy,
        std::vector<PitchCorrectionSegment> correctionSegments,
        int hopSize,
        double sampleRate,
        uint64_t renderGeneration = 0,
        std::vector<F0FrameRange> erasedRanges = {},
        double originSeconds = 0.0)
        : PitchCurveSnapshot(std::make_shared<const std::vector<float>>(std::move(originalF0)),
                             std::make_shared<const OriginalEnergy>(std::move(originalEnergy)),
                             std::move(correctionSegments), hopSize, sampleRate,
                             renderGeneration, std::move(erasedRanges), originSeconds)
    {}

    PitchCurveSnapshot(
        OriginalF0Ref originalF0,
        EnergyRef originalEnergy,
        std::vector<PitchCorrectionSegment> correctionSegments,
        int hopSize,
        double sampleRate,
        uint64_t renderGeneration,
        std::vector<F0FrameRange> erasedRanges,
        double originSeconds)
        : originalF0_(std::move(originalF0))
        , originalEnergy_(std::move(originalEnergy))
        , correctionSegments_(std::move(correctionSegments))
        , hopSize_(hopSize)
        , sampleRate_(sampleRate)
        , renderGeneration_(renderGeneration)
        , erasedRanges_(std::move(erasedRanges))
        , originSeconds_(originSeconds)
        , vocoderMask_(computeVocoderMask(*originalF0_, correctionSegments_))
    {}

    const std::vector<float>& getOriginalF0() const { return *originalF0_; }
    const OriginalF0Ref& getOriginalF0Ref() const noexcept { return originalF0_; }
    const std::vector<float>& getOriginalEnergy() const { return originalEnergy_->samples; }
    const EnergyRef& getOriginalEnergyRef() const noexcept { return originalEnergy_; }
    float getClipRefMag() const noexcept { return originalEnergy_->clipRefMag; }
    const std::vector<PitchCorrectionSegment>& getCorrectionSegments() const { return correctionSegments_; }
    const std::vector<F0FrameRange>& getErasedRanges() const { return erasedRanges_; }
    int getHopSize() const { return hopSize_; }
    double getSampleRate() const { return sampleRate_; }
    /// F0 帧 0 的来源时间（内容本地秒）。切片保留子帧相位时非 0。
    double getOriginSeconds() const { return originSeconds_; }

    bool isEmpty() const { return getOriginalF0().empty(); }
    size_t size() const { return getOriginalF0().size(); }

    uint64_t getRenderGeneration() const { return renderGeneration_; }

    bool hasCorrectionLayer() const { return !correctionSegments_.empty(); }

    bool hasCorrectionInRange(int startFrame, int endFrame) const;

    /// Calls sink(startFrame, f0Data, length) for each correction span;
    /// calls sink(startFrame, nullptr, length) where there is no correction
    /// coverage over the span. The caller must choose a baseline (e.g.
    /// OriginalF0) for those regions.
    template <typename Sink>
    void forEachCorrectionF0Span(int startFrame, int endFrame, Sink&& sink) const {
        if (startFrame >= endFrame || startFrame < 0) return;
        const int maxFrame = static_cast<int>(getOriginalF0().size());
        if (endFrame > maxFrame) endFrame = maxFrame;
        if (startFrame >= maxFrame) return;

        auto it = std::lower_bound(correctionSegments_.begin(), correctionSegments_.end(), startFrame,
            [](const PitchCorrectionSegment& seg, int frame) {
                return seg.endFrame <= frame;
            });

        int currentPos = startFrame;
        while (currentPos < endFrame) {
            if (it != correctionSegments_.end() && it->startFrame < endFrame) {
                if (currentPos < it->startFrame) {
                    const int gapEnd = std::min(it->startFrame, endFrame);
                    sink(currentPos, nullptr, gapEnd - currentPos);
                    currentPos = gapEnd;
                }

                if (currentPos < it->endFrame && currentPos < maxFrame) {
                    const int segStart = std::max(currentPos, it->startFrame);
                    const int segEnd = std::min(endFrame, std::min(it->endFrame, maxFrame));
                    const int offset = segStart - it->startFrame;
                    const int length = segEnd - segStart;
                    if (length <= 0) { ++it; continue; }
                    if (static_cast<size_t>(offset + length) > it->f0Data.size()) { ++it; continue; }
                    sink(segStart, it->f0Data.data() + offset, length);
                    currentPos = segEnd;
                }
                ++it;
            } else {
                sink(currentPos, nullptr, endFrame - currentPos);
                currentPos = endFrame;
            }
        }
    }

    bool hasOriginalF0Data() const { return !getOriginalF0().empty(); }

    bool isVocoderFrame(int frame) const {
        return frame >= 0 && static_cast<size_t>(frame) < vocoderMask_.size() && vocoderMask_[static_cast<size_t>(frame)];
    }

    bool noteNeedsVocoder(double startTime, double endTime, const F0Timeline& tl) const {
        if (vocoderMask_.empty()) return false;
        const auto range = tl.rangeForTimes(startTime, endTime);
        for (int f = range.startFrame; f < range.endFrameExclusive; ++f)
            if (isVocoderFrame(f)) return true;
        return false;
    }

    // 帧区间掩码查询（帧坐标语义，与 noteNeedsVocoder 的时间转帧语义并列）：
    // 任一帧命中掩码即 true；空区间/越界帧为 false。
    bool rangeNeedsVocoder(int startFrame, int endFrameExclusive) const {
        for (int f = startFrame; f < endFrameExclusive; ++f)
            if (isVocoderFrame(f)) return true;
        return false;
    }

private:
    const OriginalF0Ref originalF0_;
    const EnergyRef originalEnergy_;
    const std::vector<PitchCorrectionSegment> correctionSegments_;
    const int hopSize_;
    const double sampleRate_;
    const double originSeconds_ = 0.0;
    const uint64_t renderGeneration_;
    const std::vector<F0FrameRange> erasedRanges_;
    const std::vector<bool> vocoderMask_;
};

class PitchCurve {
public:
    PitchCurve() : snapshot_(std::make_shared<const PitchCurveSnapshot>(
        std::vector<float>(), std::vector<float>(), std::vector<PitchCorrectionSegment>(), 512, 16000.0)) {}
    ~PitchCurve() = default;

    std::shared_ptr<const PitchCurveSnapshot> getSnapshot() const {
        return std::atomic_load(&snapshot_);
    }

    bool isEmpty() const { return getSnapshot()->isEmpty(); }
    size_t size() const { return getSnapshot()->size(); }
    int getHopSize() const { return getSnapshot()->getHopSize(); }
    double getSampleRate() const { return getSnapshot()->getSampleRate(); }

    /// F0 帧 0 的来源时间。切片保留相位时非 0；重建快照不改变它。
    double getOriginSeconds() const { return getSnapshot()->getOriginSeconds(); }
    void setOriginSeconds(double seconds) {
        const auto oldSnapshot = getSnapshot();
        std::atomic_store(&snapshot_, std::make_shared<const PitchCurveSnapshot>(
            oldSnapshot->getOriginalF0Ref(), oldSnapshot->getOriginalEnergyRef(),
            oldSnapshot->getCorrectionSegments(), oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(), oldSnapshot->getRenderGeneration(),
            oldSnapshot->getErasedRanges(), seconds));
    }
    bool hasCorrectionInRange(int startFrame, int endFrame) const {
        return getSnapshot()->hasCorrectionInRange(startFrame, endFrame);
    }
    bool hasCorrectionLayer() const { return getSnapshot()->hasCorrectionLayer(); }
    bool hasOriginalF0Data() const { return getSnapshot()->hasOriginalF0Data(); }
    bool hasUsableOriginalF0() const {
        const auto snapshot = getSnapshot();
        return !snapshot->getOriginalF0().empty()
            && snapshot->getHopSize() > 0
            && snapshot->getSampleRate() > 0.0;
    }

    void replaceOriginalAnalysis(std::vector<float> f0, std::vector<float> energy,
                                 int hopSize, double sampleRate);

    void setOriginalF0(const std::vector<float>& f0) {
        auto oldSnapshot = getSnapshot();
        // 长度相同共享原能量对象；长度改变按原逻辑发布同长全零能量。
        EnergyRef energy = oldSnapshot->getOriginalEnergy().size() == f0.size()
            ? oldSnapshot->getOriginalEnergyRef()
            : std::make_shared<const OriginalEnergy>(std::vector<float>(f0.size(), 0.0f));
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            std::make_shared<const std::vector<float>>(f0),
            std::move(energy),
            oldSnapshot->getCorrectionSegments(),
            oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(),
            oldSnapshot->getRenderGeneration(), std::vector<F0FrameRange>{},
            oldSnapshot->getOriginSeconds()
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    void setOriginalEnergy(const std::vector<float>& energy) {
        auto oldSnapshot = getSnapshot();
        const auto& originalF0 = oldSnapshot->getOriginalF0();
        // 补零/截断到 F0 长度后发布一次新能量对象，峰值随之更新。
        std::vector<float> adjusted = energy;
        if (adjusted.size() < originalF0.size())
            adjusted.resize(originalF0.size(), 0.0f);
        else if (adjusted.size() > originalF0.size())
            adjusted.resize(originalF0.size());
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            oldSnapshot->getOriginalF0Ref(),
            std::make_shared<const OriginalEnergy>(std::move(adjusted)),
            oldSnapshot->getCorrectionSegments(),
            oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(),
            oldSnapshot->getRenderGeneration(), oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    void setOriginalF0Range(size_t startFrame, const std::vector<float>& f0Fragment) {
        if (f0Fragment.empty()) return;
        
        auto oldSnapshot = getSnapshot();
        auto originalF0 = oldSnapshot->getOriginalF0();
        const size_t endFrame = startFrame + f0Fragment.size();
        
        if (originalF0.size() < endFrame) {
            originalF0.resize(endFrame, 0.0f);
        }
        std::copy(f0Fragment.begin(), f0Fragment.end(), originalF0.begin() + static_cast<std::ptrdiff_t>(startFrame));

        // 原能量长度足够时共享；确需扩长按原逻辑补零并发布新能量。
        const auto& oldEnergy = oldSnapshot->getOriginalEnergy();
        EnergyRef energy;
        if (oldEnergy.size() >= originalF0.size()) {
            energy = oldSnapshot->getOriginalEnergyRef();
        } else {
            auto padded = oldEnergy;
            padded.resize(originalF0.size(), 0.0f);
            energy = std::make_shared<const OriginalEnergy>(std::move(padded));
        }

        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            std::make_shared<const std::vector<float>>(std::move(originalF0)),
            std::move(energy),
            oldSnapshot->getCorrectionSegments(),
            oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(),
            oldSnapshot->getRenderGeneration(), oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    void replaceErasedRangesInRange(int startFrame, int endFrame,
                                    const std::vector<F0FrameRange>& ranges) {
        if (endFrame <= startFrame)
            return;
        auto oldSnapshot = getSnapshot();
        std::vector<F0FrameRange> normalized;
        for (const auto& range : oldSnapshot->getErasedRanges()) {
            const int leftEnd = std::min(range.endFrameExclusive, startFrame);
            if (range.startFrame < leftEnd)
                normalized.push_back({range.startFrame, leftEnd});
            const int rightStart = std::max(range.startFrame, endFrame);
            if (rightStart < range.endFrameExclusive)
                normalized.push_back({rightStart, range.endFrameExclusive});
        }
        for (const auto& range : ranges) {
            const int clippedStart = std::max(startFrame, range.startFrame);
            const int clippedEnd = std::min(endFrame, range.endFrameExclusive);
            if (clippedStart < clippedEnd)
                normalized.push_back({clippedStart, clippedEnd});
        }
        auto merged = mergeFrameRanges(std::move(normalized));
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            oldSnapshot->getOriginalF0Ref(), oldSnapshot->getOriginalEnergyRef(),
            oldSnapshot->getCorrectionSegments(), oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(), incrementGeneration(), std::move(merged),
            oldSnapshot->getOriginSeconds());
        std::atomic_store(&snapshot_, newSnapshot);
    }
    // 候选音符由调用方按显式存储索引给出（必填，无全表扫描回退）；核心按精确帧界
    // 判据过滤，结果与旧全表遍历逐值一致。
    std::shared_ptr<const PitchCurveSnapshot> applyCorrectionToRange(
        const std::vector<Note>& notes,
        const std::vector<std::size_t>& candidateNoteStorageIndices,
        int startFrame,
        int endFrame,
        const NoteCorrectionParams& params);

    static constexpr int getCorrectedF0BoundaryContextFrames() noexcept { return 8; }
    // 唯一计算区推导：start/end 合法检查 + clamp 到 [0,frameCount] + ±context 扩张。
    // 空 = 无计算区。applyCorrectionToRange 与 Content 侧候选窗口共用，不得另写一份。
    static F0FrameRange correctionCalculationRange(int startFrame, int endFrameExclusive, int frameCount) noexcept;

    std::shared_ptr<const PitchCurveSnapshot> setManualCorrectionRange(
        int startFrame,
        int endFrame,
        const std::vector<float>& f0Data,
        PitchCorrectionSegment::Source source,
        const PitchCorrectionSegment::ParameterSnapshot& parameterSnapshot = {});

    std::shared_ptr<const PitchCurveSnapshot> clearCorrectionRange(int startFrame, int endFrame);

    // 用当前原始音高把修音段切回有声帧。原始音高尚未就绪时不做任何事。
    void retainVoicedCorrectionSegments();

    void replaceCorrectionSegments(const std::vector<PitchCorrectionSegment>& segments) {
        auto oldSnapshot = getSnapshot();
        auto normalized = segments;
        std::sort(normalized.begin(), normalized.end(),
            [](const PitchCorrectionSegment& a, const PitchCorrectionSegment& b) {
                return a.startFrame < b.startFrame;
            });

        uint64_t newGen = incrementGeneration();
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            oldSnapshot->getOriginalF0Ref(),
            oldSnapshot->getOriginalEnergyRef(),
            std::move(normalized),
            oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(),
            newGen, oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    std::vector<PitchCorrectionSegment> copyCorrectionSegments() const {
        const auto snapshot = getSnapshot();
        const auto& segments = snapshot->getCorrectionSegments();
        return std::vector<PitchCorrectionSegment>(segments.begin(), segments.end());
    }

    void setHopSize(int hopSize) {
        auto oldSnapshot = getSnapshot();
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            oldSnapshot->getOriginalF0Ref(),
            oldSnapshot->getOriginalEnergyRef(),
            oldSnapshot->getCorrectionSegments(),
            hopSize,
            oldSnapshot->getSampleRate(),
            oldSnapshot->getRenderGeneration(), oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    void setSampleRate(double sampleRate) {
        auto oldSnapshot = getSnapshot();
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            oldSnapshot->getOriginalF0Ref(),
            oldSnapshot->getOriginalEnergyRef(),
            oldSnapshot->getCorrectionSegments(),
            oldSnapshot->getHopSize(),
            sampleRate,
            oldSnapshot->getRenderGeneration(), oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    static std::shared_ptr<PitchCurve> fromSnapshot(
        const std::shared_ptr<const PitchCurveSnapshot>& snapshot) {
        if (snapshot == nullptr)
            return nullptr;

        auto copiedCurve = std::make_shared<PitchCurve>();
        copiedCurve->snapshot_ = std::make_shared<const PitchCurveSnapshot>(
            snapshot->getOriginalF0Ref(), snapshot->getOriginalEnergyRef(), snapshot->getCorrectionSegments(),
            snapshot->getHopSize(), snapshot->getSampleRate(), copiedCurve->incrementGeneration(),
            snapshot->getErasedRanges(), snapshot->getOriginSeconds());
        return copiedCurve;
    }

    /// 派生可变副本：新 PitchCurve 对象共享当前不可变快照（拷贝构造因
    /// atomic 成员不可用），后续 replaceXXX 在副本上发布新快照，不回写本对象。
    /// 用于内容 owner 的「读出-修改-整体提交」写入模式。
    std::shared_ptr<PitchCurve> deriveCopy() const
    {
        auto derived = std::make_shared<PitchCurve>();
        std::atomic_store(&derived->snapshot_, getSnapshot());
        derived->nextRenderGeneration_.store(
            nextRenderGeneration_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return derived;
    }

private:
    std::shared_ptr<const PitchCurveSnapshot> snapshot_;
    std::atomic<uint64_t> nextRenderGeneration_{1};

    uint64_t incrementGeneration() {
        return nextRenderGeneration_.fetch_add(1, std::memory_order_relaxed);
    }
};

inline std::optional<PitchCorrectionSegment::ParameterSnapshot> selectedPitchParameters(
    AudioEditingScheme::Scheme scheme,
    const std::vector<int>& selectedNotes,
    const std::vector<std::pair<int, int>>& ranges,
    const std::vector<Note>& notes,
    const PitchCurveSnapshot* curve)
{
    const auto target = AudioEditingScheme::resolveParameterTarget(
        {!selectedNotes.empty(), !ranges.empty()}, scheme);
    if (target == AudioEditingScheme::ParameterTarget::SelectedNotes) {
        if (selectedNotes.size() != 1 || static_cast<size_t>(selectedNotes.front()) >= notes.size())
            return std::nullopt;
        const auto& note = notes[static_cast<size_t>(selectedNotes.front())];
        return PitchCorrectionSegment::ParameterSnapshot{
            note.retuneSpeed, note.vibratoDepth, note.vibratoRate, note.pitchDriftScale};
    }
    if (target != AudioEditingScheme::ParameterTarget::FrameSelection || !curve)
        return std::nullopt;

    std::optional<PitchCorrectionSegment::ParameterSnapshot> snapshot;
    for (const auto& segment : curve->getCorrectionSegments()) {
        if (!std::any_of(ranges.begin(), ranges.end(), [&segment](const auto& range) {
                return segment.endFrame > range.first && segment.startFrame < range.second;
            }))
            continue;
        const auto& value = segment.parameterSnapshot;
        if (snapshot && (snapshot->retuneSpeed != value.retuneSpeed
                         || snapshot->vibratoDepth != value.vibratoDepth
                         || snapshot->vibratoRate != value.vibratoRate
                         || snapshot->pitchDriftScale != value.pitchDriftScale))
            return std::nullopt;
        snapshot = value;
    }
    return snapshot;
}

} // namespace OpenTune
