#include "PitchCurve.h"
#include "Content/ContentPatchGeometry.h"
#include "Content/ContentEditCommands.h"
#include "PitchUtils.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>

namespace OpenTune {

namespace {
// 峰值沿用旧比较次序逐元素取最大；空/全静音 → 0。
float computeClipRefMag(const std::vector<float>& samples) noexcept
{
    float peak = 0.0f;
    for (const float e : samples)
        if (e > peak) peak = e;
    return peak;
}
} // namespace

OriginalEnergy::OriginalEnergy(std::vector<float> energySamples)
    : samples(std::move(energySamples))
    , clipRefMag(computeClipRefMag(samples))
{}

void PitchCurve::replaceOriginalAnalysis(std::vector<float> f0, std::vector<float> energy,
                                         int hopSize, double sampleRate)
{
    const auto previous = getSnapshot();
    const auto& erasedRanges = previous->getErasedRanges();
    for (auto* frames : { &f0, &energy }) {
        for (const auto& range : erasedRanges) {
            const auto start = std::min(frames->size(), static_cast<size_t>(range.startFrame));
            const auto end = std::min(frames->size(), static_cast<size_t>(range.endFrameExclusive));
            std::fill(frames->begin() + start, frames->begin() + end, 0.0f);
        }
    }
    auto next = std::make_shared<const PitchCurveSnapshot>(
        std::move(f0), std::make_shared<const OriginalEnergy>(std::move(energy)),
        previous->getCorrectionSegments(),
        hopSize, sampleRate, incrementGeneration(), erasedRanges);
    std::atomic_store(&snapshot_, std::move(next));
}

namespace {

void insertSegmentSorted(std::vector<PitchCorrectionSegment>& segments, PitchCorrectionSegment&& seg)
{
    auto insertPos = std::lower_bound(segments.begin(), segments.end(), seg.startFrame,
        [](const PitchCorrectionSegment& s, int frame) {
            return s.startFrame < frame;
        });
    segments.insert(insertPos, std::move(seg));
}

void insertVoicedSegmentPieces(std::vector<PitchCorrectionSegment>& segments,
                               const PitchCorrectionSegment& segment,
                               const std::vector<float>& originalF0)
{
    int pieceStart = -1;
    auto flush = [&](int endFrame) {
        if (pieceStart >= 0 && endFrame > pieceStart)
            insertSegmentSorted(segments, sliceCorrectionSegment(segment, pieceStart, endFrame));
        pieceStart = -1;
    };

    // 工程恢复时原始音高还没重新分析，曲线是空的。这时不能用原始音高
    // 把已保存的修音段全部滤掉，否则加载后只剩红线。原始音高到位后再切一次。
    const bool originalReady = !originalF0.empty();
    for (int frame = segment.startFrame; frame < segment.endFrame; ++frame) {
        const int offset = frame - segment.startFrame;
        const bool savedValueVoiced = offset >= 0
            && offset < static_cast<int>(segment.f0Data.size())
            && segment.f0Data[static_cast<size_t>(offset)] > 0.0f;
        const bool originalVoiced = !originalReady
            || (frame >= 0
                && frame < static_cast<int>(originalF0.size())
                && originalF0[static_cast<size_t>(frame)] > 0.0f);
        if (frame >= 0 && savedValueVoiced && originalVoiced) {
            if (pieceStart < 0)
                pieceStart = frame;
        } else {
            flush(frame);
        }
    }
    flush(segment.endFrame);
}

// 清除 [startFrame, endFrame) 内命中的段并保留跨界段的段外部分。
// preserveManualSegments 为 true 时只保留手工段（手绘/线锚），None 与 NoteBased
// 一律清除——历史 None 段不能与新 NoteBased 段重叠（forEachCorrectionF0Span
// 依赖按 endFrame 二分的有序前提）；显式编辑（手绘/橡皮擦）传 false 全清。
void clearSegmentsInRangePreserveOutside(std::vector<PitchCorrectionSegment>& segments, int startFrame, int endFrame,
                                         bool preserveManualSegments)
{
    if (startFrame >= endFrame) {
        return;
    }

    std::vector<PitchCorrectionSegment> kept;
    kept.reserve(segments.size() + 1);

    for (const auto& seg : segments) {
        if (seg.endFrame <= startFrame || seg.startFrame >= endFrame
            || (preserveManualSegments && isManualCorrectionSource(seg.source))) {
            kept.push_back(seg);
            continue;
        }

        if (seg.startFrame < startFrame
            && static_cast<size_t>(startFrame - seg.startFrame) <= seg.f0Data.size())
            kept.push_back(sliceCorrectionSegment(seg, seg.startFrame, startFrame));

        if (seg.endFrame > endFrame
            && static_cast<size_t>(seg.endFrame - seg.startFrame) <= seg.f0Data.size())
            kept.push_back(sliceCorrectionSegment(seg, endFrame, seg.endFrame));
    }

    segments.swap(kept);
}

float smootherstep(float t) noexcept
{
    t = juce::jlimit(0.0f, 1.0f, t);
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

// 零相位FIR低通滤波器：使用汉宁窗，更好的阻带衰减
// 窗口大小为windowFrames帧，截止频率约 sampleRate/(2*windowFrames*hopSize) Hz
// 汉宁窗主瓣宽度3个bin，旁瓣衰减-31dB，适合分离drift(<3Hz)和vibrato(>5Hz)
// 无声帧(NaN)不参与平均，通过权重归零处理
std::vector<float> computeZeroPhaseDrift(const std::vector<float>& deviations, int windowFrames)
{
    const int n = static_cast<int>(deviations.size());
    if (n <= 0 || windowFrames <= 1) {
        return deviations;
    }
    
    // 确保奇数窗口，保证对称性
    const int win = (windowFrames % 2 == 0) ? windowFrames + 1 : windowFrames;
    const int halfWin = win / 2;
    
    // 预计算汉宁窗系数
    std::vector<float> hanning(win);
    for (int k = 0; k < win; ++k) {
        hanning[k] = 0.5f * (1.0f - std::cos(2.0f * 3.14159265f * k / (win - 1)));
    }
    
    std::vector<float> drift(n);
    
    for (int i = 0; i < n; ++i) {
        float sum = 0.0f;
        float weightSum = 0.0f;
        
        for (int k = -halfWin; k <= halfWin; ++k) {
            int idx = i + k;
            // 对称镜像边界处理：超出范围时镜像反射
            if (idx < 0) idx = -idx;
            if (idx >= n) idx = 2 * n - idx - 2;
            idx = std::max(0, std::min(n - 1, idx));
            
            // 跳过无声帧(NaN)
            const float dev = deviations[idx];
            if (std::isnan(dev)) continue;
            
            const float w = hanning[k + halfWin];
            sum += dev * w;
            weightSum += w;
        }
        
        drift[i] = (weightSum > 0.0f) ? (sum / weightSum) : 0.0f;
    }
    
    return drift;
}

double noteTransitionFrameAt(const Note& leftNote,
                             const Note& rightNote,
                             double secondsPerFrame) noexcept
{
    return 0.5 * (leftNote.endTime + rightNote.startTime) / secondsPerFrame;
}

struct NoteTransitionSpan
{
    size_t leftNoteIndex = 0;
    size_t rightNoteIndex = 0;
    double boundaryFrame = 0.0;
    double leftHalfWidthFrames = 0.0;   // boundary 左侧过渡宽度，由左音符 retuneSpeed 缩放
    double rightHalfWidthFrames = 0.0;  // boundary 右侧过渡宽度，由右音符 retuneSpeed 缩放
};

struct NoteCorrectionInfo
{
    float anchorPitch = 0.0f;
    float anchorMidi = 0.0f;
    float targetMidi = 0.0f;
    float retuneSpeed = 0.0f;
    float rotationRad = 0.0f;
    double timeCenterSeconds = 0.0;
};

} // namespace

bool PitchCurveSnapshot::hasCorrectionInRange(int startFrame, int endFrame) const {
    if (correctionSegments_.empty()) {
        return false;
    }

    auto it = std::lower_bound(correctionSegments_.begin(), correctionSegments_.end(), startFrame,
        [](const PitchCorrectionSegment& seg, int frame) {
            return seg.endFrame <= frame;
        });

    while (it != correctionSegments_.end() && it->startFrame < endFrame) {
        if (it->endFrame > startFrame) {
            return true;
        }
        ++it;
    }

    return false;
}

F0FrameRange PitchCurve::expandNoteBasedCorrectionRange(int startFrame, int endFrameExclusive, int frameCount) noexcept
{
    if (frameCount <= 0 || endFrameExclusive <= startFrame) {
        return {};
    }

    const int rangeStart = juce::jlimit(0, frameCount, startFrame);
    const int rangeEnd = juce::jlimit(0, frameCount, endFrameExclusive);
    if (rangeEnd <= rangeStart) {
        return {};
    }

    return {
        std::max(0, rangeStart - 2 * getCorrectedF0BoundaryContextFrames()),
        std::min(frameCount, rangeEnd + 2 * getCorrectedF0BoundaryContextFrames())
    };
}



std::shared_ptr<const PitchCurveSnapshot> PitchCurve::applyCorrectionToRange(
    const std::vector<Note>& notes,
    int startFrame,
    int endFrame,
    float sourcePitchRatio,
    float retuneSpeed,
    float vibratoDepth,
    float vibratoRate,
    float pitchDriftScale)
{
    const auto snapshot = getSnapshot();
    startFrame = std::max(0, startFrame);
    endFrame = std::min(static_cast<int>(snapshot->size()), endFrame);
    if (startFrame >= endFrame)
        return snapshot;
    const auto calculation = expandNoteBasedCorrectionRange(
        startFrame, endFrame, static_cast<int>(snapshot->size()));
    return applyCorrectionToGroups(
        notes, {{calculation, {{startFrame, endFrame}}}}, sourcePitchRatio,
        retuneSpeed, vibratoDepth, vibratoRate, pitchDriftScale);
}

std::shared_ptr<const PitchCurveSnapshot> PitchCurve::applyCorrectionToGroups(
    const std::vector<Note>& notes,
    const std::vector<CorrectionGroup>& groups,
    float sourcePitchRatio,
    float retuneSpeed,
    float vibratoDepth,
    float vibratoRate,
    float pitchDriftScale)
{
    auto oldSnapshot = getSnapshot();
    const auto& originalF0 = oldSnapshot->getOriginalF0();
    if (originalF0.empty() || groups.empty())
        return oldSnapshot;

    const int maxFrame = static_cast<int>(originalF0.size());
    const int hopSize = oldSnapshot->getHopSize();
    const double sampleRate = oldSnapshot->getSampleRate();
    if (hopSize <= 0 || sampleRate <= 0.0)
        return oldSnapshot;

    auto correctionSegments = oldSnapshot->getCorrectionSegments();
    bool wroteAnyRange = false;
    for (const auto& group : groups) {
        const auto calculationRange = group.calculation;
        if (calculationRange.isEmpty() || group.writes.empty())
            continue;
        const int calculationStartFrame = calculationRange.startFrame;
        const int calculationEndFrame = calculationRange.endFrameExclusive;

        // 手工段覆盖表：计算区内被手工段（手绘/线锚）占用的帧不让 NoteBased 重算
        // 写入，主循环对这些帧写 0 让位；清除只发生在写区且保留手工段（决策 1），
        // insertVoicedSegmentPieces 按有声分片后，NoteBased 段在手工段边界自然
        // 断开，两段共存。
        std::vector<bool> manualCovered(static_cast<size_t>(calculationEndFrame - calculationStartFrame), false);
        for (const auto& seg : correctionSegments) {
            if (!isManualCorrectionSource(seg.source))
                continue;
            const int overlapStart = std::max(seg.startFrame, calculationStartFrame);
            const int overlapEnd = std::min(seg.endFrame, calculationEndFrame);
            for (int f = overlapStart; f < overlapEnd; ++f)
                manualCovered[static_cast<size_t>(f - calculationStartFrame)] = true;
        }

    std::vector<NoteCorrectionInfo> noteInfos(notes.size());

    const float radToDeg = 180.0f / juce::MathConstants<float>::pi;
    const float slopeAngleMinDeg = 10.0f;
    const float slopeAngleMaxDeg = 30.0f;
    const float slopeAt45DegSemitonesPerSecond = 7.0f;

    const F0Timeline f0tl(hopSize, sampleRate, maxFrame);
    const double secondsPerFrame = static_cast<double>(hopSize) / sampleRate;
    std::vector<size_t> relevantNoteIndices;
    for (size_t noteIndex = 0; noteIndex < notes.size(); ++noteIndex) {
        const auto& note = notes[noteIndex];

        size_t noteStartFrame = static_cast<size_t>(f0tl.frameAtOrBefore(note.startTime));
        size_t noteEndFrame = static_cast<size_t>(f0tl.exclusiveFrameAt(note.endTime));

        if (static_cast<int>(noteEndFrame) <= calculationStartFrame
            || static_cast<int>(noteStartFrame) >= calculationEndFrame) {
            continue;
        }

        relevantNoteIndices.push_back(noteIndex);

        NoteCorrectionInfo info;
        float anchorPitch = note.originalPitch;
        if (anchorPitch <= 0.0f) anchorPitch = note.pitch;
        info.anchorPitch = anchorPitch;
        info.anchorMidi = PitchUtils::freqToMidi(anchorPitch);
        info.targetMidi = PitchUtils::freqToMidi(note.getAdjustedPitch());
        // 负值 = 跟随全局旋钮：进入 NoteBased 重建计算前解析为本次重算传入的全局 retuneSpeed。
        info.retuneSpeed = juce::jlimit(0.0f, 1.0f,
            note.retuneSpeed >= 0.0f ? note.retuneSpeed : retuneSpeed);
        info.timeCenterSeconds = (note.startTime + note.endTime) * 0.5;

        if (info.anchorMidi > 0.0f && noteStartFrame < noteEndFrame) {
            std::vector<float> voicedTimes;
            std::vector<float> voicedMidis;
            for (int f = static_cast<int>(noteStartFrame);
                 f < static_cast<int>(noteEndFrame) && f < static_cast<int>(originalF0.size());
                 ++f) {
                const float rawF0 = originalF0[f];
                const float f0 = rawF0 > 0.0f ? rawF0 * sourcePitchRatio : rawF0;
                if (f0 <= 0.0f) continue;
                const double tSec = f0tl.timeAtFrame(f);
                voicedTimes.push_back(static_cast<float>(tSec));
                voicedMidis.push_back(PitchUtils::freqToMidi(f0));
            }

            if (voicedTimes.size() >= 6) {
                size_t n = voicedTimes.size();
                size_t segCount = std::max<size_t>(3, n / 5);

                std::vector<float> earlyMidis(voicedMidis.begin(), voicedMidis.begin() + segCount);
                std::vector<float> lateMidis(voicedMidis.end() - segCount, voicedMidis.end());
                std::sort(earlyMidis.begin(), earlyMidis.end());
                std::sort(lateMidis.begin(), lateMidis.end());

                float earlyMidi = earlyMidis[earlyMidis.size() / 2];
                float lateMidi = lateMidis[lateMidis.size() / 2];

                float earlyTime = voicedTimes[segCount / 2];
                float lateTime = voicedTimes[n - segCount + (segCount / 2)];

                float deltaTime = lateTime - earlyTime;
                if (deltaTime > 0.0001f) {
                    float slope = (lateMidi - earlyMidi) / deltaTime;
                    float signedAngleRad = std::atan(slope / slopeAt45DegSemitonesPerSecond);
                    float absAngleDeg = std::abs(signedAngleRad * radToDeg);

                    if (absAngleDeg >= slopeAngleMinDeg && absAngleDeg <= slopeAngleMaxDeg) {
                        info.rotationRad = -signedAngleRad;
                    }
                }
            }
        }

        noteInfos[noteIndex] = info;
    }

    if (relevantNoteIndices.empty())
        continue;
    std::sort(relevantNoteIndices.begin(), relevantNoteIndices.end(),
        [&notes](size_t left, size_t right) {
            return notes[left].startTime < notes[right].startTime;
        });

    const double defaultHalfWidthFrames =
        static_cast<double>(getCorrectedF0BoundaryContextFrames());
    const auto calculateTransitionSpan = [&](size_t position)
        -> std::optional<NoteTransitionSpan> {
        if (position + 1 >= relevantNoteIndices.size()) {
            return std::nullopt;
        }

        const size_t leftIndex = relevantNoteIndices[position];
        const size_t rightIndex = relevantNoteIndices[position + 1];
        const double gapFrames =
            (notes[rightIndex].startTime - notes[leftIndex].endTime) / secondsPerFrame;
        // 最大可能 span 需要的间隙（两侧都取 default 时的总宽度）
        const double maxLeftHalf = defaultHalfWidthFrames * (1.0 - noteInfos[leftIndex].retuneSpeed);
        const double maxRightHalf = defaultHalfWidthFrames * (1.0 - noteInfos[rightIndex].retuneSpeed);
        if (gapFrames >= maxLeftHalf + maxRightHalf) {
            return std::nullopt;
        }

        const double boundaryFrame =
            noteTransitionFrameAt(notes[leftIndex], notes[rightIndex], secondsPerFrame);
        double leftHalf = maxLeftHalf;
        double rightHalf = maxRightHalf;

        // 防止相邻过渡区重叠：clip 到前一边界的中点
        if (position > 0) {
            const size_t previousLeftIndex = relevantNoteIndices[position - 1];
            const size_t previousRightIndex = relevantNoteIndices[position];
            const double previousGapFrames =
                (notes[previousRightIndex].startTime - notes[previousLeftIndex].endTime)
                / secondsPerFrame;
            const double prevMaxLeftHalf = defaultHalfWidthFrames
                * (1.0 - noteInfos[previousLeftIndex].retuneSpeed);
            const double prevMaxRightHalf = defaultHalfWidthFrames
                * (1.0 - noteInfos[previousRightIndex].retuneSpeed);
            if (previousGapFrames < prevMaxLeftHalf + prevMaxRightHalf) {
                const double previousBoundaryFrame = noteTransitionFrameAt(
                    notes[previousLeftIndex], notes[previousRightIndex], secondsPerFrame);
                leftHalf = std::min(
                    leftHalf,
                    boundaryFrame - 0.5 * (previousBoundaryFrame + boundaryFrame));
            }
        }

        if (position + 2 < relevantNoteIndices.size()) {
            const size_t nextLeftIndex = relevantNoteIndices[position + 1];
            const size_t nextRightIndex = relevantNoteIndices[position + 2];
            const double nextGapFrames =
                (notes[nextRightIndex].startTime - notes[nextLeftIndex].endTime)
                / secondsPerFrame;
            const double nextMaxLeftHalf = defaultHalfWidthFrames
                * (1.0 - noteInfos[nextLeftIndex].retuneSpeed);
            const double nextMaxRightHalf = defaultHalfWidthFrames
                * (1.0 - noteInfos[nextRightIndex].retuneSpeed);
            if (nextGapFrames < nextMaxLeftHalf + nextMaxRightHalf) {
                const double nextBoundaryFrame = noteTransitionFrameAt(
                    notes[nextLeftIndex], notes[nextRightIndex], secondsPerFrame);
                rightHalf = std::min(
                    rightHalf,
                    0.5 * (boundaryFrame + nextBoundaryFrame) - boundaryFrame);
            }
        }

        return NoteTransitionSpan{leftIndex, rightIndex, boundaryFrame, leftHalf, rightHalf};
    };

    // 预计算每个音符的漂移分量d(t)：零相位汉宁窗FIR，完整音符作为分析域
    // 偏差相对anchorPitch（原始音高）计算，确保：
    // 1. midi(shiftedF0) - midi(targetBaseF0) = midi(f0) - midi(anchorPitch)（pitch shift是常量）
    // 2. drift工具缩放的是原始音高曲线的慢速分量，与移调无关
    struct NoteDriftInfo {
        std::vector<float> driftComponent;  // d(t) in semitones
        int noteStartFrame = 0;
        int noteEndFrame = 0;
    };
    std::vector<NoteDriftInfo> noteDriftInfos(notes.size());
    
    // 窗口大小：约500ms（~43帧@86Hz帧率），汉宁窗-3dB点约0.44/fs
    // 500ms窗口截止频率约2Hz，确保vibrato(>5Hz)不泄漏
    const int driftWindowFrames = std::max(5, static_cast<int>(std::lround(0.5 * sampleRate / hopSize)));
    
    for (size_t ni = 0; ni < notes.size(); ++ni) {
        const auto& note = notes[ni];
        const float noteAnchorPitch = note.originalPitch;
        if (noteAnchorPitch <= 0.0f || note.startTime >= note.endTime) continue;
        
        const int noteStartFrame = static_cast<int>(f0tl.frameAtOrBefore(note.startTime));
        const int noteEndFrame = static_cast<int>(f0tl.exclusiveFrameAt(note.endTime));
        // 使用完整音符范围，不裁剪到calculationRange，保证编辑顺序无关
        const int fullStart = std::max(0, noteStartFrame);
        const int fullEnd = std::min(maxFrame, noteEndFrame);
        if (fullEnd <= fullStart) continue;
        
        const int noteFrameCount = fullEnd - fullStart;
        std::vector<float> deviations(noteFrameCount);
        
        for (int f = fullStart; f < fullEnd; ++f) {
            const float rawF0 = originalF0[f];
            const float f0 = rawF0 > 0.0f ? rawF0 * sourcePitchRatio : rawF0;
            if (f0 <= 0.0f) {
                // 无声帧：标记为NaN，后续跳过不参与平均
                deviations[f - fullStart] = std::numeric_limits<float>::quiet_NaN();
                continue;
            }
            // 偏差相对anchorPitch（原始音高），不含vibrato和pitch shift
            deviations[f - fullStart] = PitchUtils::freqToMidi(f0) - PitchUtils::freqToMidi(noteAnchorPitch);
        }
        
        auto& info = noteDriftInfos[ni];
        info.driftComponent = computeZeroPhaseDrift(deviations, driftWindowFrames);
        info.noteStartFrame = fullStart;
        info.noteEndFrame = fullEnd;
    }

    std::vector<float> correctedF0Buffer(calculationEndFrame - calculationStartFrame, 0.0f);
    size_t activeNoteCursor = 0;
    size_t transitionPairCursor = 0;
    std::optional<NoteTransitionSpan> currentTransitionSpan;
    const auto updateCurrentTransitionSpan = [&]() {
        currentTransitionSpan.reset();
        while (transitionPairCursor + 1 < relevantNoteIndices.size()) {
            currentTransitionSpan = calculateTransitionSpan(transitionPairCursor);
            if (currentTransitionSpan.has_value()) {
                return;
            }
            ++transitionPairCursor;
        }
    };
    updateCurrentTransitionSpan();

    for (int i = calculationStartFrame; i < calculationEndFrame; ++i) {
        // 手工段覆盖帧写 0 让位：置于有声判断之前，覆盖帧不参与 NoteBased 重算。
        if (manualCovered[static_cast<size_t>(i - calculationStartFrame)]) {
            correctedF0Buffer[i - calculationStartFrame] = 0.0f;
            continue;
        }
        const float rawF0 = originalF0[i];
        float f0 = rawF0 > 0.0f ? rawF0 * sourcePitchRatio : rawF0;
        if (f0 <= 0.0f) {
            correctedF0Buffer[i - calculationStartFrame] = 0.0f;
            continue;
        }

        const double timeSeconds = f0tl.timeAtFrame(i);

        while (activeNoteCursor < relevantNoteIndices.size()
               && timeSeconds >= notes[relevantNoteIndices[activeNoteCursor]].endTime) {
            ++activeNoteCursor;
        }

        const Note* activeNote = nullptr;
        size_t activeNoteIndex = 0;
        if (activeNoteCursor < relevantNoteIndices.size()) {
            const size_t idx = relevantNoteIndices[activeNoteCursor];
            const auto& note = notes[idx];
            if (timeSeconds >= note.startTime && timeSeconds < note.endTime) {
                activeNote = &note;
                activeNoteIndex = idx;
            }
        }

        const double frameCenter = static_cast<double>(i) + 0.5;
        while (currentTransitionSpan.has_value()) {
            const auto& span = *currentTransitionSpan;
            const double spanEnd = span.boundaryFrame + span.rightHalfWidthFrames;
            if (frameCenter < spanEnd) {
                break;
            }
            ++transitionPairCursor;
            updateCurrentTransitionSpan();
        }

        const NoteTransitionSpan* transitionSpan = nullptr;
        if (currentTransitionSpan.has_value()) {
            const auto& span = *currentTransitionSpan;
            const double spanStart = span.boundaryFrame - span.leftHalfWidthFrames;
            if (frameCenter >= spanStart)
                transitionSpan = &span;
        }

        float targetMidi = 0.0f;
        float anchorMidi = 0.0f;
        float transitionRetuneSpeed = 0.0f;
        bool hasTransitionContext = false;
        if (transitionSpan != nullptr) {
            const auto& leftInfo = noteInfos[transitionSpan->leftNoteIndex];
            const auto& rightInfo = noteInfos[transitionSpan->rightNoteIndex];
            const double totalWidth = transitionSpan->leftHalfWidthFrames + transitionSpan->rightHalfWidthFrames;
            if (leftInfo.anchorMidi > 0.0f
                && rightInfo.anchorMidi > 0.0f
                && totalWidth > 0.0) {
                const float t = static_cast<float>(
                    (frameCenter - (transitionSpan->boundaryFrame - transitionSpan->leftHalfWidthFrames))
                    / totalWidth);
                const float w = smootherstep(t);
                targetMidi = leftInfo.targetMidi + (rightInfo.targetMidi - leftInfo.targetMidi) * w;
                anchorMidi = leftInfo.anchorMidi + (rightInfo.anchorMidi - leftInfo.anchorMidi) * w;
                transitionRetuneSpeed = leftInfo.retuneSpeed
                    + (rightInfo.retuneSpeed - leftInfo.retuneSpeed) * w;
                hasTransitionContext = true;
            }
        }

        if (activeNote) {
            const auto& activeInfo = noteInfos[activeNoteIndex];
            if (!hasTransitionContext) {
                targetMidi = activeInfo.targetMidi;
                anchorMidi = activeInfo.anchorMidi;
                transitionRetuneSpeed = activeInfo.retuneSpeed;
            }

            float vibratoOffsetSemitones = 0.0f;
            float noteVibratoDepth = activeNote->vibratoDepth;
            float noteVibratoRate = activeNote->vibratoRate;
            if (noteVibratoDepth > 0.0f) {
                const double timeInNote = timeSeconds - activeNote->startTime;
                const float depthSemitones = (noteVibratoDepth / 100.0f) * 1.0f;
                vibratoOffsetSemitones = depthSemitones * std::sin(
                    2.0f * juce::MathConstants<float>::pi * noteVibratoRate * static_cast<float>(timeInNote));
            }

            const float targetBaseF0 = PitchUtils::midiToFreq(targetMidi);

            float baseF0 = f0;
            if (activeInfo.rotationRad != 0.0f) {
                const double tSec = timeSeconds;
                float x = static_cast<float>(tSec - activeInfo.timeCenterSeconds);
                float y = PitchUtils::freqToMidi(f0) - activeInfo.anchorMidi;
                float c = std::cos(activeInfo.rotationRad);
                float s = std::sin(activeInfo.rotationRad);
                float yRot = x * s + y * c;
                baseF0 = PitchUtils::midiToFreq(activeInfo.anchorMidi + yRot);
            }

            float shiftedF0 = baseF0;
            if (activeInfo.anchorPitch > 0.0f && targetBaseF0 > 0.0f) {
                const float sourceResidualSemitones =
                    PitchUtils::freqToMidi(baseF0) - anchorMidi;
                shiftedF0 = PitchUtils::midiToFreq(targetMidi + sourceResidualSemitones);
            }

            // --- Pitch Drift: scale only the slow drift component d(t), leave vibrato untouched ---
            {
                float framePitchDriftScale = pitchDriftScale;
                if (activeNote->pitchDriftScale != 1.0f) {
                    framePitchDriftScale = activeNote->pitchDriftScale;
                }
                if (framePitchDriftScale != 1.0f && activeNote->startTime < activeNote->endTime) {
                    // 使用预计算的零相位漂移分量d(t)
                    const auto& driftInfo = noteDriftInfos[activeNoteIndex];
                    if (i >= driftInfo.noteStartFrame && i < driftInfo.noteEndFrame) {
                        const int localFrame = i - driftInfo.noteStartFrame;
                        const float driftComponent = driftInfo.driftComponent[localFrame];
                        
                        // Deviation is measured around the current absolute
                        // transition target, after target/anchor interpolation.
                        const float devSemitones = PitchUtils::freqToMidi(shiftedF0) - targetMidi;
                        // 调制分量m(t) = devSemitones - d(t)
                        const float modulationComponent = devSemitones - driftComponent;
                        
                        // 缩放漂移分量，保留调制分量不变
                        // f'(t) = transitionTarget + s*d(t) + m(t)
                        const float scaledDev = driftComponent * framePitchDriftScale + modulationComponent;
                        shiftedF0 = PitchUtils::midiToFreq(targetMidi + scaledDev);
                    }
                }
            }

            // Vibrato is a per-note modulation, independent of retune strength.
            const float correctedBaseF0 = PitchUtils::mixRetune(
                shiftedF0, targetBaseF0, transitionRetuneSpeed);
            correctedF0Buffer[i - calculationStartFrame] = correctedBaseF0 > 0.0f
                ? PitchUtils::midiToFreq(
                    PitchUtils::freqToMidi(correctedBaseF0) + vibratoOffsetSemitones)
                : correctedBaseF0;
        } else {
            if (hasTransitionContext) {
                const float sourceResidualSemitones =
                    PitchUtils::freqToMidi(f0) - anchorMidi;
                const float correctedMidi = targetMidi
                    + sourceResidualSemitones * (1.0f - transitionRetuneSpeed);
                correctedF0Buffer[i - calculationStartFrame] = PitchUtils::midiToFreq(correctedMidi);
                continue;
            }

            const NoteCorrectionInfo* nearestInfo = nullptr;
            float bestDist = 1e30f;
            const size_t firstCandidatePosition = activeNoteCursor > 0 ? activeNoteCursor - 1 : 0;
            for (size_t candidatePosition = firstCandidatePosition;
                 candidatePosition < relevantNoteIndices.size()
                     && candidatePosition <= activeNoteCursor;
                 ++candidatePosition) {
                const size_t idx = relevantNoteIndices[candidatePosition];
                const auto& note = notes[idx];
                const auto& info = noteInfos[idx];
                if (info.anchorPitch <= 0.0f || info.anchorMidi <= 0.0f)
                    continue;
                const float dist = (timeSeconds < note.startTime)
                    ? static_cast<float>(note.startTime - timeSeconds)
                    : static_cast<float>(timeSeconds - note.endTime);
                if (dist < bestDist) {
                    bestDist = dist;
                    nearestInfo = &info;
                }
            }

            if (nearestInfo != nullptr) {
                const float sourceResidualSemitones =
                    PitchUtils::freqToMidi(f0) - nearestInfo->anchorMidi;
                const float correctedMidi = nearestInfo->targetMidi
                    + sourceResidualSemitones * (1.0f - nearestInfo->retuneSpeed);
                correctedF0Buffer[i - calculationStartFrame] = PitchUtils::midiToFreq(correctedMidi);
            } else {
                correctedF0Buffer[i - calculationStartFrame] = f0;
            }
        }
    }

    PitchCorrectionSegment newSeg(
        calculationStartFrame, calculationEndFrame, correctedF0Buffer,
        PitchCorrectionSegment::Source::NoteBased);
    newSeg.parameterSnapshot.retuneSpeed = retuneSpeed;
    newSeg.parameterSnapshot.vibratoDepth = vibratoDepth;
    newSeg.parameterSnapshot.vibratoRate = vibratoRate;
    newSeg.parameterSnapshot.pitchDriftScale = pitchDriftScale;

    // 写回按写区清除并插入：手工段在清除时保留（决策 1），覆盖帧在
    // correctedF0Buffer 中为 0，insertVoicedSegmentPieces 的有声分片让
    // NoteBased 段在手工段边界自然断开，两段共存；计算区只作读上下文。
    for (const auto& write : group.writes) {
        clearSegmentsInRangePreserveOutside(
            correctionSegments, write.startFrame, write.endFrameExclusive, true);
        const auto writeSegment = sliceCorrectionSegment(
            newSeg, write.startFrame, write.endFrameExclusive);
        insertVoicedSegmentPieces(correctionSegments, writeSegment, originalF0);
        wroteAnyRange = true;
    }
    }

    if (!wroteAnyRange)
        return oldSnapshot;
    const uint64_t newGen = incrementGeneration();
    auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
        oldSnapshot->getOriginalF0(),
        oldSnapshot->getOriginalEnergyRef(),
        std::move(correctionSegments),
        hopSize,
        sampleRate,
        newGen, oldSnapshot->getErasedRanges()
    );
    std::atomic_store(&snapshot_, newSnapshot);
    return newSnapshot;
}

void PitchCurve::retainVoicedCorrectionSegments()
{
    auto oldSnapshot = getSnapshot();
    const auto& originalF0 = oldSnapshot->getOriginalF0();
    if (originalF0.empty() || !oldSnapshot->hasCorrectionLayer())
        return;

    std::vector<PitchCorrectionSegment> voicedSegments;
    for (const auto& segment : oldSnapshot->getCorrectionSegments())
        insertVoicedSegmentPieces(voicedSegments, segment, originalF0);

    const uint64_t newGen = incrementGeneration();
    auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
        oldSnapshot->getOriginalF0(),
        oldSnapshot->getOriginalEnergyRef(),
        std::move(voicedSegments),
        oldSnapshot->getHopSize(),
        oldSnapshot->getSampleRate(),
        newGen,
        oldSnapshot->getErasedRanges());
    std::atomic_store(&snapshot_, newSnapshot);
}

std::shared_ptr<const PitchCurveSnapshot> PitchCurve::setManualCorrectionRange(
    int startFrame,
    int endFrame,
    const std::vector<float>& f0Data,
    PitchCorrectionSegment::Source source,
    const PitchCorrectionSegment::ParameterSnapshot& snapshot) {
    if (startFrame >= endFrame || f0Data.empty()) {
        return getSnapshot();
    }

    auto oldSnapshot = getSnapshot();
    auto correctionSegments = oldSnapshot->getCorrectionSegments();
    
    PitchCorrectionSegment newSeg(startFrame, endFrame, f0Data, source);
    newSeg.baseF0Data = f0Data;
    newSeg.parameterSnapshot = snapshot;
    clearSegmentsInRangePreserveOutside(correctionSegments, startFrame, endFrame, false);
    insertVoicedSegmentPieces(correctionSegments, newSeg, oldSnapshot->getOriginalF0());

    uint64_t newGen = incrementGeneration();
    auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
        oldSnapshot->getOriginalF0(),
        oldSnapshot->getOriginalEnergyRef(),
        std::move(correctionSegments),
        oldSnapshot->getHopSize(),
        oldSnapshot->getSampleRate(),
        newGen, oldSnapshot->getErasedRanges()
    );
    std::atomic_store(&snapshot_, newSnapshot);
    return newSnapshot;
}

std::shared_ptr<const PitchCurveSnapshot> PitchCurve::clearCorrectionRange(int startFrame, int endFrame) {
    if (startFrame >= endFrame) {
        return getSnapshot();
    }

    auto oldSnapshot = getSnapshot();
    auto correctionSegments = oldSnapshot->getCorrectionSegments();
    // 橡皮擦显式清除：全来源清除，语义不变。
    clearSegmentsInRangePreserveOutside(correctionSegments, startFrame, endFrame, false);

    uint64_t newGen = incrementGeneration();
    auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
        oldSnapshot->getOriginalF0(),
        oldSnapshot->getOriginalEnergyRef(),
        std::move(correctionSegments),
        oldSnapshot->getHopSize(),
        oldSnapshot->getSampleRate(),
        newGen, oldSnapshot->getErasedRanges()
    );
    std::atomic_store(&snapshot_, newSnapshot);
    return newSnapshot;
}

} // namespace OpenTune
