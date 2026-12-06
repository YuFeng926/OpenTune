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

// 手工段来源谓词：只用于 computeVocoderMask 的渲染路由，不参与任何写权限判断。
inline bool isManualCorrectionSource(PitchCorrectionSegment::Source source) noexcept
{
    return source == PitchCorrectionSegment::Source::HandDraw
        || source == PitchCorrectionSegment::Source::LineAnchor;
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

class PitchCurveSnapshot {
public:
    // 原始分析/外部测试直接构造：委托到共享能量构造，峰值随发布能量计算一次。
    PitchCurveSnapshot(
        std::vector<float> originalF0,
        std::vector<float> originalEnergy,
        std::vector<PitchCorrectionSegment> correctionSegments,
        int hopSize,
        double sampleRate,
        uint64_t renderGeneration = 0,
        std::vector<F0FrameRange> erasedRanges = {},
        double originSeconds = 0.0)
        : PitchCurveSnapshot(std::move(originalF0),
                             std::make_shared<const OriginalEnergy>(std::move(originalEnergy)),
                             std::move(correctionSegments), hopSize, sampleRate,
                             renderGeneration, std::move(erasedRanges), originSeconds)
    {}

    PitchCurveSnapshot(
        std::vector<float> originalF0,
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
        , vocoderMask_(computeVocoderMask(originalF0_, correctionSegments_))
    {}

    const std::vector<float>& getOriginalF0() const { return originalF0_; }
    const std::vector<float>& getOriginalEnergy() const { return originalEnergy_->samples; }
    const EnergyRef& getOriginalEnergyRef() const noexcept { return originalEnergy_; }
    float getClipRefMag() const noexcept { return originalEnergy_->clipRefMag; }
    const std::vector<PitchCorrectionSegment>& getCorrectionSegments() const { return correctionSegments_; }
    const std::vector<F0FrameRange>& getErasedRanges() const { return erasedRanges_; }
    int getHopSize() const { return hopSize_; }
    double getSampleRate() const { return sampleRate_; }
    /// F0 帧 0 的来源时间（内容本地秒）。切片保留子帧相位时非 0。
    double getOriginSeconds() const { return originSeconds_; }

    bool isEmpty() const { return originalF0_.empty(); }
    size_t size() const { return originalF0_.size(); }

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
        const int maxFrame = static_cast<int>(originalF0_.size());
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

    bool hasOriginalF0Data() const { return !originalF0_.empty(); }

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
    const std::vector<float> originalF0_;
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
            oldSnapshot->getOriginalF0(), oldSnapshot->getOriginalEnergyRef(),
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
            f0,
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
            originalF0,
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
            std::move(originalF0),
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
            oldSnapshot->getOriginalF0(), oldSnapshot->getOriginalEnergyRef(),
            oldSnapshot->getCorrectionSegments(), oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(), incrementGeneration(), std::move(merged),
            oldSnapshot->getOriginSeconds());
        std::atomic_store(&snapshot_, newSnapshot);
    }

    void setOriginalEnergyRange(size_t startFrame, const std::vector<float>& energyFragment) {
        if (energyFragment.empty()) return;
        
        auto oldSnapshot = getSnapshot();
        auto originalEnergy = oldSnapshot->getOriginalEnergy();
        const size_t endFrame = startFrame + energyFragment.size();
        
        if (originalEnergy.size() < endFrame) {
            originalEnergy.resize(endFrame, 0.0f);
        }
        std::copy(energyFragment.begin(), energyFragment.end(), originalEnergy.begin() + static_cast<std::ptrdiff_t>(startFrame));
        
        auto originalF0 = oldSnapshot->getOriginalF0();
        if (originalF0.size() < originalEnergy.size()) {
            originalF0.resize(originalEnergy.size(), 0.0f);
        }

        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            std::move(originalF0),
            std::make_shared<const OriginalEnergy>(std::move(originalEnergy)),
            oldSnapshot->getCorrectionSegments(),
            oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(),
            oldSnapshot->getRenderGeneration(), oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    std::shared_ptr<const PitchCurveSnapshot> applyCorrectionToRange(
        const std::vector<Note>& notes,
        int startFrame,
        int endFrame,
        float sourcePitchRatio,
        float retuneSpeed,
        std::optional<float> vibratoDepth = std::nullopt,
        std::optional<float> vibratoRate = std::nullopt,
        float pitchDriftScale = 1.0f,
        std::optional<float> retuneSpeedOverride = std::nullopt);

    static constexpr int getCorrectedF0BoundaryContextFrames() noexcept { return 8; }
    static F0FrameRange expandNoteBasedCorrectionRange(int startFrame, int endFrameExclusive, int frameCount) noexcept;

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
            oldSnapshot->getOriginalF0(),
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

    void restoreCorrectionSegment(const PitchCorrectionSegment& segment) {
        auto oldSnapshot = getSnapshot();
        auto segments = oldSnapshot->getCorrectionSegments();
        
        segments.erase(
            std::remove_if(segments.begin(), segments.end(),
                [&](const PitchCorrectionSegment& s) {
                    return s.endFrame > segment.startFrame && s.startFrame < segment.endFrame;
                }),
            segments.end()
        );
        
        segments.push_back(segment);
        
        std::sort(segments.begin(), segments.end(),
            [](const PitchCorrectionSegment& a, const PitchCorrectionSegment& b) {
                return a.startFrame < b.startFrame;
            });
        
        uint64_t newGen = incrementGeneration();
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            oldSnapshot->getOriginalF0(),
            oldSnapshot->getOriginalEnergyRef(),
            segments,
            oldSnapshot->getHopSize(),
            oldSnapshot->getSampleRate(),
            newGen, oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    void clear() {
        uint64_t newGen = incrementGeneration();
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            std::vector<float>(),
            std::vector<float>(),
            std::vector<PitchCorrectionSegment>(),
            512,
            16000.0,
            newGen
        );
        std::atomic_store(&snapshot_, newSnapshot);
    }

    void setHopSize(int hopSize) {
        auto oldSnapshot = getSnapshot();
        auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
            oldSnapshot->getOriginalF0(),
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
            oldSnapshot->getOriginalF0(),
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
            snapshot->getOriginalF0(), snapshot->getOriginalEnergyRef(), snapshot->getCorrectionSegments(),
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

} // namespace OpenTune
