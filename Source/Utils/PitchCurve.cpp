#include "PitchCurve.h"
#include "Utils/TimeCoordinate.h"
#include "Content/ContentPatchGeometry.h"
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
        std::move(f0), std::move(energy),
        previous->getCorrectionSegments(),
        hopSize, sampleRate, incrementGeneration(), erasedRanges, previous->getOriginSeconds());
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

// 用原始音高把段的 f0Data 切成片段：无声帧处断开；带 owners 时归属变化也断开——
// 一个 NoteBased 段只承载一个音符的参数快照，跨音符的段快照必然对某一方撒谎。
// owners 按 frame - segment.startFrame 的偏移索引帧归属；空 = 不按音符切分
// （retainVoicedCorrectionSegments / setManualCorrectionRange 保持整段行为）。
// 工程恢复时原始音高还没重新分析，曲线是空的。这时不能用原始音高
// 把已保存的修音段全部滤掉，否则加载后只剩红线。原始音高到位后再切一次。
std::vector<PitchCorrectionSegment> voicedSegmentPieces(
    const PitchCorrectionSegment& segment,
    const std::vector<float>& originalF0,
    const std::vector<size_t>& owners = {})
{
    static constexpr size_t kNoNoteOwner = std::numeric_limits<size_t>::max();
    std::vector<PitchCorrectionSegment> pieces;
    int pieceStart = -1;
    size_t pieceOwner = kNoNoteOwner;
    auto flush = [&](int endFrame) {
        if (pieceStart >= 0 && endFrame > pieceStart)
            pieces.push_back(sliceCorrectionSegment(segment, pieceStart, endFrame));
        pieceStart = -1;
    };

    const bool originalReady = !originalF0.empty();
    const bool splitByOwner = !owners.empty();
    for (int frame = segment.startFrame; frame < segment.endFrame; ++frame) {
        const int offset = frame - segment.startFrame;
        const bool savedValueVoiced = offset >= 0
            && offset < static_cast<int>(segment.f0Data.size())
            && segment.f0Data[static_cast<size_t>(offset)] > 0.0f;
        const bool originalVoiced = !originalReady
            || (frame >= 0
                && frame < static_cast<int>(originalF0.size())
                && originalF0[static_cast<size_t>(frame)] > 0.0f);
        const size_t owner = splitByOwner
            ? (offset >= 0 && offset < static_cast<int>(owners.size())
                ? owners[static_cast<size_t>(offset)]
                : kNoNoteOwner)
            : kNoNoteOwner;
        const bool voiced = frame >= 0 && savedValueVoiced && originalVoiced;
        if (voiced && pieceStart >= 0 && owner != pieceOwner) {
            // 归属变化：断开，当前帧开新片（SIZE_MAX 与音符归属互为变化）。
            flush(frame);
            pieceStart = frame;
            pieceOwner = owner;
        } else if (voiced) {
            if (pieceStart < 0) {
                pieceOwner = owner;
                pieceStart = frame;
            }
        } else {
            flush(frame);
        }
    }
    flush(segment.endFrame);
    return pieces;
}

void insertVoicedSegmentPieces(std::vector<PitchCorrectionSegment>& segments,
                               const PitchCorrectionSegment& segment,
                               const std::vector<float>& originalF0)
{
    for (auto& piece : voicedSegmentPieces(segment, originalF0))
        insertSegmentSorted(segments, std::move(piece));
}

// 清除 [startFrame, endFrame) 内命中的段并保留跨界段的段外部分。
// preserveManualSegments 为 true 时手工段原样保留；显式橡皮擦传 false 全清。
void clearSegmentsInRange(std::vector<PitchCorrectionSegment>& segments, int startFrame, int endFrame,
                          bool preserveManualSegments = false)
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

double noteTransitionFrameAt(const Note& leftNote, const Note& rightNote,
                             const F0Timeline& timeline) noexcept
{
    return timeline.stepPositionAt(0.5 * (leftNote.endTime + rightNote.startTime));
}

struct NoteTransitionSpan
{
    size_t leftPosition = 0;
    size_t rightPosition = 0;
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

F0FrameRange PitchCurve::correctionCalculationRange(int startFrame, int endFrameExclusive, int frameCount) noexcept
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
    const std::vector<std::size_t>& candidateNoteStorageIndices,
    int startFrame,
    int endFrame,
    const NoteCorrectionParams& params)
{
    auto oldSnapshot = getSnapshot();
    const auto& originalF0 = oldSnapshot->getOriginalF0();

    if (originalF0.empty() || startFrame >= endFrame) {
        return oldSnapshot;
    }

    const int maxFrame = static_cast<int>(originalF0.size());

    const int hopSize = oldSnapshot->getHopSize();
    const double sampleRate = oldSnapshot->getSampleRate();
    if (hopSize <= 0 || sampleRate <= 0.0) {
        return oldSnapshot;
    }

    const auto calculationRange = correctionCalculationRange(startFrame, endFrame, maxFrame);
    if (calculationRange.isEmpty()) {
        return oldSnapshot;
    }
    const int calculationStartFrame = calculationRange.startFrame;
    const int calculationEndFrame = calculationRange.endFrameExclusive;

    auto correctionSegments = oldSnapshot->getCorrectionSegments();
    // 自动重算无权清除手工段：NoteBased 让位于手绘/锚点段。
    clearSegmentsInRange(correctionSegments, calculationStartFrame, calculationEndFrame, true);

    std::vector<bool> manualCovered(
        static_cast<size_t>(calculationEndFrame - calculationStartFrame), false);
    for (const auto& seg : correctionSegments) {
        if (!isManualCorrectionSource(seg.source))
            continue;
        const int overlapStart = std::max(seg.startFrame, calculationStartFrame);
        const int overlapEnd = std::min(seg.endFrame, calculationEndFrame);
        for (int f = overlapStart; f < overlapEnd; ++f)
            manualCovered[static_cast<size_t>(f - calculationStartFrame)] = true;
    }

    const float radToDeg = 180.0f / juce::MathConstants<float>::pi;
    const float slopeAngleMinDeg = 10.0f;
    const float slopeAngleMaxDeg = 30.0f;
    const float slopeAt45DegSemitonesPerSecond = 7.0f;

    const F0Timeline f0tl = F0Timeline::forCurve(*this);
    const double secondsPerFrame = f0tl.secondsPerFrame();
    // 音符自身存储值是权威；只有显式覆盖（F0 选区参数编辑）才改写字段。
    const auto effectiveRetuneSpeed = [&params](const Note& note) {
        return juce::jlimit(0.0f, 1.0f, params.explicitParameters ? params.explicitParameters->retuneSpeed
            : (note.retuneSpeed < 0.0f ? params.followGlobalRetuneSpeed : note.retuneSpeed));
    };
    const auto effectiveVibratoDepth = [&params](const Note& note) {
        return params.explicitParameters ? params.explicitParameters->vibratoDepth : note.vibratoDepth;
    };
    const auto effectiveVibratoRate = [&params](const Note& note) {
        return params.explicitParameters ? params.explicitParameters->vibratoRate : note.vibratoRate;
    };
    const auto effectivePitchDriftScale = [&params](const Note& note) {
        return params.explicitParameters ? params.explicitParameters->pitchDriftScale : note.pitchDriftScale;
    };
    // 候选来源是显式存储索引：先按存储索引升序（保持旧全表遍历的初始顺序，
    // 决定相等 startTime 的 tie 行为），再用与旧实现完全相同的精确帧界判据过滤。
    std::vector<size_t> candidateIndices = candidateNoteStorageIndices;
    std::sort(candidateIndices.begin(), candidateIndices.end());
    std::vector<size_t> relevantNoteIndices;
    relevantNoteIndices.reserve(candidateIndices.size());
    for (const size_t noteIndex : candidateIndices) {
        const auto& note = notes[noteIndex];

        const size_t noteStartFrame = static_cast<size_t>(f0tl.frameAtOrBefore(note.startTime));
        const size_t noteEndFrame = static_cast<size_t>(f0tl.exclusiveFrameAt(note.endTime));

        if (static_cast<int>(noteEndFrame) <= calculationStartFrame
            || static_cast<int>(noteStartFrame) >= calculationEndFrame) {
            continue;
        }

        relevantNoteIndices.push_back(noteIndex);
    }

    if (relevantNoteIndices.empty()) {
        return oldSnapshot;
    }
    std::sort(relevantNoteIndices.begin(), relevantNoteIndices.end(),
        [&notes](size_t left, size_t right) {
            return notes[left].startTime < notes[right].startTime;
        });

    // 排序后的位置与 noteInfos/noteDriftInfos 对齐；存储索引只在写 frameOwners
    // 与段参数快照时使用。NoteCorrectionInfo 的计算逻辑与旧实现逐行一致。
    const size_t relevantCount = relevantNoteIndices.size();
    std::vector<NoteCorrectionInfo> noteInfos(relevantCount);
    for (size_t position = 0; position < relevantCount; ++position) {
        const auto& note = notes[relevantNoteIndices[position]];

        NoteCorrectionInfo info;
        float anchorPitch = note.originalPitch;
        if (anchorPitch <= 0.0f) anchorPitch = note.pitch;
        info.anchorPitch = anchorPitch;
        info.anchorMidi = PitchUtils::freqToMidi(anchorPitch);
        info.targetMidi = PitchUtils::freqToMidi(note.getAdjustedPitch());
        info.retuneSpeed = effectiveRetuneSpeed(note);
        info.timeCenterSeconds = (note.startTime + note.endTime) * 0.5;

        const int noteStartFrame = f0tl.frameAtOrBefore(note.startTime);
        const int noteEndFrame = f0tl.exclusiveFrameAt(note.endTime);
        if (info.anchorMidi > 0.0f && noteStartFrame < noteEndFrame) {
            std::vector<float> voicedTimes;
            std::vector<float> voicedMidis;
            for (int f = noteStartFrame;
                 f < noteEndFrame && f < static_cast<int>(originalF0.size());
                 ++f) {
                const float rawF0 = originalF0[f];
                const float f0 = rawF0 > 0.0f ? rawF0 * params.sourcePitchRatio : rawF0;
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

        noteInfos[position] = info;
    }

    const double defaultHalfWidthFrames =
        static_cast<double>(getCorrectedF0BoundaryContextFrames());
    const auto calculateTransitionSpan = [&](size_t position)
        -> std::optional<NoteTransitionSpan> {
        if (position + 1 >= relevantNoteIndices.size()) {
            return std::nullopt;
        }

        const size_t leftNote = relevantNoteIndices[position];
        const size_t rightNote = relevantNoteIndices[position + 1];
        const double gapFrames = TimeCoordinate::secondsToStepPosition(
            notes[rightNote].startTime - notes[leftNote].endTime, secondsPerFrame);
        // 最大可能 span 需要的间隙（两侧都取 default 时的总宽度）
        const double maxLeftHalf = defaultHalfWidthFrames * (1.0 - noteInfos[position].retuneSpeed);
        const double maxRightHalf = defaultHalfWidthFrames * (1.0 - noteInfos[position + 1].retuneSpeed);
        if (gapFrames >= maxLeftHalf + maxRightHalf) {
            return std::nullopt;
        }

        const double boundaryFrame =
            noteTransitionFrameAt(notes[leftNote], notes[rightNote], f0tl);
        double leftHalf = maxLeftHalf;
        double rightHalf = maxRightHalf;

        // 防止相邻过渡区重叠：clip 到前一边界的中点
        if (position > 0) {
            const size_t previousLeftNote = relevantNoteIndices[position - 1];
            const size_t previousRightNote = relevantNoteIndices[position];
            const double previousGapFrames = TimeCoordinate::secondsToStepPosition(
                notes[previousRightNote].startTime - notes[previousLeftNote].endTime,
                secondsPerFrame);
            const double prevMaxLeftHalf = defaultHalfWidthFrames
                * (1.0 - noteInfos[position - 1].retuneSpeed);
            const double prevMaxRightHalf = defaultHalfWidthFrames
                * (1.0 - noteInfos[position].retuneSpeed);
            if (previousGapFrames < prevMaxLeftHalf + prevMaxRightHalf) {
                const double previousBoundaryFrame = noteTransitionFrameAt(
                    notes[previousLeftNote], notes[previousRightNote], f0tl);
                leftHalf = std::min(
                    leftHalf,
                    boundaryFrame - 0.5 * (previousBoundaryFrame + boundaryFrame));
            }
        }

        if (position + 2 < relevantNoteIndices.size()) {
            const size_t nextLeftNote = relevantNoteIndices[position + 1];
            const size_t nextRightNote = relevantNoteIndices[position + 2];
            const double nextGapFrames = TimeCoordinate::secondsToStepPosition(
                notes[nextRightNote].startTime - notes[nextLeftNote].endTime,
                secondsPerFrame);
            const double nextMaxLeftHalf = defaultHalfWidthFrames
                * (1.0 - noteInfos[position + 1].retuneSpeed);
            const double nextMaxRightHalf = defaultHalfWidthFrames
                * (1.0 - noteInfos[position + 2].retuneSpeed);
            if (nextGapFrames < nextMaxLeftHalf + nextMaxRightHalf) {
                const double nextBoundaryFrame = noteTransitionFrameAt(
                    notes[nextLeftNote], notes[nextRightNote], f0tl);
                rightHalf = std::min(
                    rightHalf,
                    0.5 * (boundaryFrame + nextBoundaryFrame) - boundaryFrame);
            }
        }

        // leftPosition/rightPosition 是 relevant 位置（noteInfos 对齐）。
        return NoteTransitionSpan{position, position + 1, boundaryFrame, leftHalf, rightHalf};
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
    std::vector<NoteDriftInfo> noteDriftInfos(relevantCount);
    
    // 窗口大小：约500ms（~43帧@86Hz帧率），汉宁窗-3dB点约0.44/fs
    // 500ms窗口截止频率约2Hz，确保vibrato(>5Hz)不泄漏
    const int driftWindowFrames = std::max(
        5, static_cast<int>(std::lround(
               TimeCoordinate::stepsForSeconds(
                   0.5, TimeCoordinate::framesPerSecondFor(hopSize, sampleRate)))));
    
    // 只为 relevant 且确实要缩放漂移的音符预计算；计算域仍是完整音符，
    // 不裁剪到 calculationRange（保证编辑顺序无关）。
    for (size_t position = 0; position < relevantCount; ++position) {
        const auto& note = notes[relevantNoteIndices[position]];
        const float noteAnchorPitch = note.originalPitch;
        if (noteAnchorPitch <= 0.0f || note.startTime >= note.endTime) continue;
        if (effectivePitchDriftScale(note) == 1.0f) continue;
        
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
            const float f0 = rawF0 > 0.0f ? rawF0 * params.sourcePitchRatio : rawF0;
            if (f0 <= 0.0f) {
                // 无声帧：标记为NaN，后续跳过不参与平均
                deviations[f - fullStart] = std::numeric_limits<float>::quiet_NaN();
                continue;
            }
            // 偏差相对anchorPitch（原始音高），不含vibrato和pitch shift
            deviations[f - fullStart] = PitchUtils::freqToMidi(f0) - PitchUtils::freqToMidi(noteAnchorPitch);
        }
        
        auto& info = noteDriftInfos[position];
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

    // 逐帧归属：帧落在哪个音符内就属于哪个音符（SIZE_MAX = 不属于任何音符）。
    std::vector<size_t> frameOwners(static_cast<size_t>(calculationEndFrame - calculationStartFrame),
                                    std::numeric_limits<size_t>::max());
    for (int i = calculationStartFrame; i < calculationEndFrame; ++i) {
        const float rawF0 = originalF0[i];
        float f0 = rawF0 > 0.0f ? rawF0 * params.sourcePitchRatio : rawF0;
        if (f0 <= 0.0f) {
            correctedF0Buffer[i - calculationStartFrame] = 0.0f;
            continue;
        }
        if (manualCovered[static_cast<size_t>(i - calculationStartFrame)]) {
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
        if (activeNote != nullptr)
            frameOwners[static_cast<size_t>(i - calculationStartFrame)] = activeNoteIndex;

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
            const auto& leftInfo = noteInfos[transitionSpan->leftPosition];
            const auto& rightInfo = noteInfos[transitionSpan->rightPosition];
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
            const auto& activeInfo = noteInfos[activeNoteCursor];
            if (!hasTransitionContext) {
                targetMidi = activeInfo.targetMidi;
                anchorMidi = activeInfo.anchorMidi;
                transitionRetuneSpeed = activeInfo.retuneSpeed;
            }

            float vibratoOffsetSemitones = 0.0f;
            float noteVibratoDepth = effectiveVibratoDepth(*activeNote);
            float noteVibratoRate = effectiveVibratoRate(*activeNote);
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
                const float framePitchDriftScale = effectivePitchDriftScale(*activeNote);
                if (framePitchDriftScale != 1.0f && activeNote->startTime < activeNote->endTime) {
                    // 使用预计算的零相位漂移分量d(t)
                    const auto& driftInfo = noteDriftInfos[activeNoteCursor];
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
                const auto& note = notes[relevantNoteIndices[candidatePosition]];
                const auto& info = noteInfos[candidatePosition];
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

    // 段参数快照就是该音符自己的参数：按音符归属切分后每片单音符，
    // 音符派生段与显式参数段都记录生效值，后者同时记录整组授权。
    const auto snapshotForNote = [&](size_t noteIndex) {
        PitchCorrectionSegment::ParameterSnapshot snapshot;
        const auto& note = notes[noteIndex];
        snapshot.retuneSpeed = effectiveRetuneSpeed(note);
        snapshot.parametersAuthored = params.explicitParameters.has_value()
            || std::binary_search(params.snapTargets.begin(), params.snapTargets.end(), noteIndex);
        snapshot.vibratoDepth = effectiveVibratoDepth(note);
        snapshot.vibratoRate = effectiveVibratoRate(note);
        snapshot.pitchDriftScale = effectivePitchDriftScale(note);
        return snapshot;
    };

    const PitchCorrectionSegment newSeg(calculationStartFrame, calculationEndFrame,
                                        correctedF0Buffer,
                                        PitchCorrectionSegment::Source::NoteBased);
    for (auto& piece : voicedSegmentPieces(newSeg, originalF0, frameOwners)) {
        const size_t owner =
            frameOwners[static_cast<size_t>(piece.startFrame - calculationStartFrame)];
        if (owner < notes.size())
            piece.parameterSnapshot = snapshotForNote(owner);
        insertSegmentSorted(correctionSegments, std::move(piece));
    }

    uint64_t newGen = incrementGeneration();
    auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
        oldSnapshot->getOriginalF0Ref(),
        oldSnapshot->getOriginalEnergyRef(),
        std::move(correctionSegments),
        hopSize,
        sampleRate,
        newGen, oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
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
        oldSnapshot->getOriginalF0Ref(),
        oldSnapshot->getOriginalEnergyRef(),
        std::move(voicedSegments),
        oldSnapshot->getHopSize(),
        oldSnapshot->getSampleRate(),
        newGen,
        oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds());
    std::atomic_store(&snapshot_, newSnapshot);
}

std::shared_ptr<const PitchCurveSnapshot> PitchCurve::setManualCorrectionRange(
    int startFrame,
    int endFrame,
    const std::vector<float>& f0Data,
    PitchCorrectionSegment::Source source,
    const PitchCorrectionSegment::ParameterSnapshot& parameterSnapshot) {
    if (startFrame >= endFrame || f0Data.empty()) {
        return getSnapshot();
    }

    auto oldSnapshot = getSnapshot();
    auto correctionSegments = oldSnapshot->getCorrectionSegments();
    
    PitchCorrectionSegment newSeg(startFrame, endFrame, f0Data, source);
    newSeg.baseF0Data = f0Data;
    newSeg.parameterSnapshot = parameterSnapshot;
    clearSegmentsInRange(correctionSegments, startFrame, endFrame);
    insertVoicedSegmentPieces(correctionSegments, newSeg, oldSnapshot->getOriginalF0());

    uint64_t newGen = incrementGeneration();
    auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
        oldSnapshot->getOriginalF0Ref(),
        oldSnapshot->getOriginalEnergyRef(),
        std::move(correctionSegments),
        oldSnapshot->getHopSize(),
        oldSnapshot->getSampleRate(),
        newGen, oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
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
    clearSegmentsInRange(correctionSegments, startFrame, endFrame);

    uint64_t newGen = incrementGeneration();
    auto newSnapshot = std::make_shared<const PitchCurveSnapshot>(
        oldSnapshot->getOriginalF0Ref(),
        oldSnapshot->getOriginalEnergyRef(),
        std::move(correctionSegments),
        oldSnapshot->getHopSize(),
        oldSnapshot->getSampleRate(),
        newGen, oldSnapshot->getErasedRanges(), oldSnapshot->getOriginSeconds()
    );
    std::atomic_store(&snapshot_, newSnapshot);
    return newSnapshot;
}

} // namespace OpenTune
