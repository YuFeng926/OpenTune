#pragma once

#include <algorithm>
#include <memory>
#include <vector>

#include "../Utils/Note.h"
#include "../Utils/TimeCoordinate.h"
#include "AutoTunePeriodDetector.h"

namespace OpenTune {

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

/// Per-frame snap-mode track for one render chunk: entry true means the
/// resampler locks the target directly (no EMA), entry false applies the EMA.
///
/// Contract:
/// - Every frame defaults to locked (true). Frames that no Note covers stay
///   locked; a gap between Notes is locked, not a reason to smooth.
/// - A frame is unlocked only by a Note whose retuneSpeed < 1.0 covers it. The
///   decision is binary per hit Note: retuneSpeed == 1.0 keeps the frame
///   locked, any retuneSpeed < 1.0 unlocks it, and the amount is not scaled.
/// - Overlapping Notes: any covering Note with retuneSpeed < 1.0 unlocks the
///   frame, so a slow Note wins over a fully retuned Note on the same frame
///   (the slowest covering Note decides).
/// - A frame is hit when frame * secondsPerFrame falls inside the Note's
///   half-open interval [startTime, endTime). Frame numbers are never derived
///   from seconds, so no seconds -> frame rounding can move a boundary.
/// - Candidates are collected once per chunk: only retuneSpeed < 1.0 Notes
///   overlapping the chunk's frame window are tested against frames, so the
///   content timeline is never walked frame by frame.
inline std::unique_ptr<bool[]> buildSnapModeTrack(
    const std::vector<Note>& notes, double secondsPerFrame,
    int chunkStartFrame, int chunkFrameCount, double originSeconds)
{
    // Both window bounds use the same multiplication as the hit predicate, so
    // a Note skipped here could not have won any frame comparison below.
    const double firstFrameTime =
        TimeCoordinate::stepsToSeconds(chunkStartFrame, secondsPerFrame, originSeconds);
    const double lastFrameTime = TimeCoordinate::stepsToSeconds(
        chunkStartFrame + chunkFrameCount - 1, secondsPerFrame, originSeconds);

    std::vector<const Note*> candidates;
    for (const auto& note : notes) {
        if (!(note.retuneSpeed < 1.0f))
            continue;
        if (note.endTime <= firstFrameTime || note.startTime > lastFrameTime)
            continue;
        candidates.push_back(&note);
    }

    std::unique_ptr<bool[]> track(new bool[chunkFrameCount]);
    std::fill_n(track.get(), chunkFrameCount, true);
    for (int i = 0; i < chunkFrameCount; ++i) {
        const double time =
            TimeCoordinate::stepsToSeconds(chunkStartFrame + i, secondsPerFrame, originSeconds);
        for (const Note* note : candidates) {
            if (time >= note->startTime && time < note->endTime) {
                track[i] = false;
                break;
            }
        }
    }
    return track;
}

} // namespace OpenTune
