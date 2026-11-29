#pragma once

#include <algorithm>
#include <memory>
#include <vector>

#include "../Utils/Note.h"
#include "AutoTunePeriodDetector.h"

namespace OpenTune {

/// 逐帧锁定轨道（shiftChunk 的 snapModeFrames 合同）：块帧区间内按命中音符构造，
/// 帧所在音符 retuneSpeed >= 1.0 → true（直接锁定），否则 false（固定 kDecay EMA）；
/// 无音符帧（含音符间隙）同样直接锁定——间隙帧的目标 F0 也可由邻音生成延续，
/// 锁定语义由命中音符的 retuneSpeed 决定。轨道按音符构造而非全内容音符表扫描，
/// 远端块不受其他音符 retuneSpeed 编辑影响。
/// 帧命中判定与目标 F0（PitchCurve applyCorrectionToGroups）完全一致：帧绝对秒
/// timeAtFrame(frame) = frame * secondsPerFrame 落在音符半开区间 [start, end)，
/// 不做秒→帧的反算取整；不做全表排序与堆分配，音符乱序安全。
inline std::unique_ptr<bool[]> buildSnapModeTrack(const std::vector<Note>& notes,
                                                  double secondsPerFrame,
                                                  int chunkStartFrame,
                                                  int chunkFrameCount)
{
    auto track = std::make_unique<bool[]>(static_cast<std::size_t>(chunkFrameCount));
    std::fill(track.get(), track.get() + chunkFrameCount, true);
    const double chunkStartTime = static_cast<double>(chunkStartFrame) * secondsPerFrame;
    const double chunkEndTime = static_cast<double>(chunkStartFrame + chunkFrameCount) * secondsPerFrame;
    for (const auto& note : notes) {
        if (note.retuneSpeed >= 1.0f)
            continue;
        if (note.endTime <= chunkStartTime || note.startTime >= chunkEndTime)
            continue;
        for (int frame = chunkStartFrame; frame < chunkStartFrame + chunkFrameCount; ++frame) {
            const double timeSeconds = static_cast<double>(frame) * secondsPerFrame;
            if (timeSeconds >= note.startTime && timeSeconds < note.endTime)
                track[static_cast<std::size_t>(frame - chunkStartFrame)] = false;
        }
    }
    return track;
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
    /// snapModeFrames is the per-F0-frame lock track (numF0Frames entries):
    /// true locks the held rate to the frame's target directly, false applies
    /// the fixed EMA decay.
    std::vector<float> shiftChunk(
        const float* input, int numSamples,
        const float* originalF0, const float* correctedF0,
        int numF0Frames, double f0FrameRate,
        double firstSampleFramePhase,
        const float* lookahead,
        int numLookaheadSamples,
        const float* lookbehind,
        int numLookbehindSamples,
        const AutoTunePeriodDetector::DetectedPeriod* detectorPeriods,
        int numDetectorSamples,
        const bool* snapModeFrames);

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

} // namespace OpenTune
