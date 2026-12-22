#pragma once

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "../Utils/Note.h"
#include "../Utils/TimeCoordinate.h"
#include "AutoTunePeriodDetector.h"

namespace OpenTune {

/// 块内样本索引 → F0 帧号，与旧内联式逐位一致：
///   clamp(floor(firstSampleFramePhase + i / (sampleRate / f0FrameRate)), 0, numF0Frames - 1)
/// samplesPerF0Frame 由调用方每块算一次。
inline int autoTuneFrameAt(int sampleIndex, double firstSampleFramePhase,
                           double samplesPerF0Frame, int numF0Frames) noexcept
{
    return std::clamp(
        static_cast<int>(std::floor(
            firstSampleFramePhase + static_cast<double>(sampleIndex) / samplesPerF0Frame)),
        0, numF0Frames - 1);
}

/// Per-sample pitch correction with floating-point cycle resampling.
///
/// The measured cycle period source is either the supplied originalF0 track
/// or, when a detector shadow source is provided, per-sample detected periods
/// from AutoTunePeriodDetector. In shadow mode the detector's valid flag
/// determines voiced/unvoiced — the resampler never hard-resets, preserving
/// address continuity across all transitions. The desired pitch comes from
/// correctedF0; a value <= 0 expresses no correction request and keeps the
/// target rate at 1. The output pointer is resampled with a floating-point
/// rate and one floating-point cycle period is inserted or removed when the
/// pointer crosses the input pointer. Seventy-five samples of lookahead cover
/// the FIR support and cycle-fade drift while keeping output aligned with the
/// published input window.
///
/// shiftChunk only serves the lightweight contract: every resample-rate
/// update must stay within ±75 cents. With a detector shadow only samples
/// with trackingUpdated == true apply a rate update; hop-held samples keep
/// the held rate, so contract validation covers exactly those update points.
/// The input is validated before rendering; a violating request returns an
/// empty vector and renders nothing. The repair entry point resolves detector
/// octave ambiguity before reporting a validation failure.
class AutoTunePitchShifter {
public:
    explicit AutoTunePitchShifter(double sampleRate);

    static constexpr int kLookaheadSamples = 75; // 67 FIR support + 8 drift headroom.
    // At the ±75-cent rate limit, 64 samples drift by less than three samples.
    static constexpr int kCycleJumpFadeSamples = 64;

    /// @return numSamples resampled samples, or an empty vector (with no
    ///         audio rendered) when any resample-rate update falls outside
    ///         the ±75 cent lightweight contract. numSamples == 0 also
    ///         returns an empty vector. Callers use
    ///         shiftChunkWithOctaveRepair to resolve a wrong detector octave.
    std::vector<float> shiftChunk(
        const float* input, int numSamples,
        const float* originalF0, const float* correctedF0,
        int numF0Frames, double f0FrameRate,
        double firstSampleFramePhase,
        const float* lookahead = nullptr,
        int numLookaheadSamples = 0,
        const float* lookbehind = nullptr,
        int numLookbehindSamples = 0,
        const AutoTunePeriodDetector::DetectedPeriod* detectorPeriods = nullptr,
        int numDetectorSamples = 0,
        const bool* snapModeFrames = nullptr);

    struct OctaveRepairResult {
        std::vector<float> audio;
        bool success = false;
        int octave = 0;
        double targetErrorCents = 0.0;
        double continuityCents = 0.0;
    };

    /// Renders the chunk and validates detector-octave repair candidates.
    /// With a detector source, voiced correction requests require confirmed
    /// periods throughout the requested range. Missing evidence reports failure.
    /// The corrected F0 target is fixed. The ±75 cent contract bounds every
    /// rate update: a tracking update or forced span-boundary update whose
    /// requested rate leaves the contract keeps the held rate, and a repair
    /// candidate that still requests such a rate is rejected. Contiguous
    /// samples whose requested rate leaves the contract are retried with the
    /// detector period scaled by 1/2 or 2; the candidate that keeps the
    /// target and the adjacent target residual continuous is published.
    /// A failed repair returns success == false.
    OctaveRepairResult shiftChunkWithOctaveRepair(
        const float* input, int numSamples,
        const float* originalF0, const float* correctedF0,
        int numF0Frames, double f0FrameRate,
        double firstSampleFramePhase,
        const float* lookahead, int numLookaheadSamples,
        const float* lookbehind, int numLookbehindSamples,
        const AutoTunePeriodDetector::DetectedPeriod* detectorPeriods,
        int numDetectorSamples,
        const bool* snapModeFrames) const;

private:
    std::vector<float> shiftChunkInternal(
        const float* input, int numSamples,
        const float* originalF0, const float* correctedF0,
        int numF0Frames, double f0FrameRate,
        double firstSampleFramePhase,
        const float* lookahead, int numLookaheadSamples,
        const float* lookbehind, int numLookbehindSamples,
        const AutoTunePeriodDetector::DetectedPeriod* detectorPeriods,
        int numDetectorSamples,
        const bool* snapModeFrames,
        bool enforceRateContract);

    double sampleRate_;

    std::vector<float> buffer_;
    int bufferSize_ = 0;
    int writePos_ = 0;

    double outputAddr_ = 0.0;
    double inputAddr_ = 0.0;
    double resampleRate_ = 1.0;
    int cycleJumpFadePosition_ = -1;
    double cycleJumpFadeSourceOffset_ = 0.0;
    /// Set when a contract hold would move the output more than ±75 cents
    /// away from the requested target. The render is then discarded.
    bool rateHoldExceeded_ = false;

    static constexpr double kDecayPerTrackingUpdate = 0.995;

    bool isReadable(double addr) const;
    float readInterpolated(double addr) const;
    void feedSample(float sample);
    /// updateResampleRate == false keeps the currently held smoothed rate
    /// (detector shadow hop-held samples between tracking update events).
    /// A tracking update whose target rate leaves the ±75 cent contract also
    /// keeps the held rate; the contract bounds every applied rate.
    float processSample(double cyclePeriod, double targetResampleRate,
                        bool updateResampleRate = true,
                        bool snapMode = false);
};

/// 带授权源的逐帧 retune 区间：帧坐标，半开区间 [startFrame, endFrame)。
/// 授权区间只改该帧取的 retune 值，不动音符的覆盖范围。
struct RetuneSpan { int startFrame = 0; int endFrame = 0; float retuneSpeed = 1.0f; };

/// 一段渲染块的逐帧 snap 轨道：entry true 表示重采样直接锁目标（跳过 EMA），
/// entry false 走 EMA。
///
/// 契约：
/// - 每帧默认锁定（true）。没有被任何音符覆盖的帧保持锁定；音符之间的空隙也锁定，
///   空隙不是平滑的理由。
/// - 只有覆盖该帧的音符才让帧解锁：retuneSpeed < 1.0 解锁，retuneSpeed == 1.0
///   保持锁定。判据是二值，平滑深度不按数值缩放。
/// - 无授权覆写区间时按 1.8.3 的音符权威规则判定：任一覆盖该帧的音符
///   retuneSpeed < 1.0 即解锁。重叠音符不引入新规则，未编辑内容的 PCM 逐采样不变。
/// - 有授权覆写区间时（首个满足 frame >= startFrame && frame < endFrame 的区间），
///   该帧取值只由区间决定，音符的 retuneSpeed 不参与，音符只提供覆盖判定：
///   区间与音符都不覆盖的帧保持锁定。区间只改值不改覆盖范围。
/// - 帧命中用 frame × secondsPerFrame 落在音符半开区间 [startTime, endTime) 判定，
///   帧号不由秒数反推，秒到帧的取整不移动任何边界。
/// - 候选每块收集一次：只有与块帧窗口相交的音符和授权区间进入候选，
///   内容时间线不逐帧遍历。
inline std::unique_ptr<bool[]> buildSnapModeTrack(
    const std::vector<Note>& notes, const std::vector<RetuneSpan>& authoredSpans,
    double secondsPerFrame, int chunkStartFrame, int chunkFrameCount, double originSeconds)
{
    // 两个窗口边界与命中谓词用同一个乘法，这里筛掉的音符和区间不可能命中下方任何帧。
    const double firstFrameTime =
        TimeCoordinate::stepsToSeconds(chunkStartFrame, secondsPerFrame, originSeconds);
    const double lastFrameTime = TimeCoordinate::stepsToSeconds(
        chunkStartFrame + chunkFrameCount - 1, secondsPerFrame, originSeconds);

    std::vector<const Note*> noteCandidates;
    for (const auto& note : notes) {
        if (note.endTime <= firstFrameTime || note.startTime > lastFrameTime)
            continue;
        noteCandidates.push_back(&note);
    }

    const int chunkEndFrame = chunkStartFrame + chunkFrameCount;
    std::vector<const RetuneSpan*> spanCandidates;
    for (const auto& span : authoredSpans) {
        if (span.endFrame <= chunkStartFrame || span.startFrame >= chunkEndFrame)
            continue;
        spanCandidates.push_back(&span);
    }

    std::unique_ptr<bool[]> track(new bool[chunkFrameCount]);
    std::fill_n(track.get(), chunkFrameCount, true);
    for (int i = 0; i < chunkFrameCount; ++i) {
        const int frame = chunkStartFrame + i;
        const double time =
            TimeCoordinate::stepsToSeconds(frame, secondsPerFrame, originSeconds);
        bool covered = false;
        bool anySlowNote = false;
        for (const Note* note : noteCandidates) {
            if (time < note->startTime || time >= note->endTime)
                continue;
            covered = true;
            if (note->retuneSpeed < 1.0f) {
                anySlowNote = true;
                break;
            }
        }

        // 授权覆写区间优先：该帧的 F0 目标是按区间值重算出来的，音频门控取同一个值。
        const RetuneSpan* span = nullptr;
        for (const RetuneSpan* candidate : spanCandidates) {
            if (frame >= candidate->startFrame && frame < candidate->endFrame) {
                span = candidate;
                break;
            }
        }
        if (span != nullptr) {
            if (covered)
                track[i] = !(span->retuneSpeed < 1.0f);
        } else if (anySlowNote) {
            track[i] = false;
        }
    }
    return track;
}

} // namespace OpenTune
