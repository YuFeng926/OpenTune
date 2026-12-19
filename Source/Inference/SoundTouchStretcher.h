/**
 * SoundTouchStretcher — Wrapper around soundtouch::TDStretch (WSOLA time-stretch).
 *
 * WSOLA is a time-domain algorithm: no STFT analysis-resynthesis, no phase
 * reconstruction.
 *
 * Used for OpenTune Stage 2 time-stretch:
 *   - per-content persistent instance (lazy-constructed by content owner)
 *   - re-built fully on every TimeGrid OR PitchCurve revision change
 *   - ratios always positive; pitch unchanged (Stage 1 vocoder handles pitch)
 *   - endpoints invariant → ∫ ratio dt = totalSourceSeconds (output length == input length)
 *
 * Lifecycle:
 *   1. beginRebuild(schedule)  — clear() + cache schedule + reset counters
 *   2. push(chunk, n, isLast)  — drives setTempo() per-segment + putSamples(); on
 *                                isLast=true feeds zero frames until the FIFO holds
 *                                the expected output length
 *   3. pull(out, max)          — drains receiveSamples(); call until available()==0
 *
 * Endpoint ±N sample drift (WSOLA discrete hops) is handled by the caller via
 * truncate-or-zero-pad against the expected length.
 */
#pragma once

#include "../Utils/TimeGrid.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

// Forward-declare to keep header lean.
namespace soundtouch { class TDStretch; }

namespace OpenTune {

class SoundTouchStretcher {
public:
    /** Input is fed to TDStretch in blocks of at most this size. The engine
     *  FIFO capacity validation reserves room for one full block. */
    static constexpr int kPushBlockFrames = 4096;

    /**
     * Tempo schedule derived from a TimeGridSnapshot.  Each anchor stores the
     * (source_seconds, output_seconds) pair from the corresponding handle; the
     * inter-anchor segment has constant ratio (output_seconds_delta /
     * source_seconds_delta).
     *
     * TDStretch tempo semantics (TDStretch.cpp):
     *   tempo > 1.0  → faster / shorter output
     *   tempo < 1.0  → slower / longer output
     *
     * Therefore for our user-facing "ratio" = output_dur / source_dur:
     *   TDStretch tempo = 1.0 / ratio
     */
    struct TempoSchedule {
        struct Anchor {
            double sourceSeconds;
            double outputSeconds;
        };
        std::vector<Anchor> anchors;       // ascending; endpoints (Clip Start/End) included
        double totalOutputSeconds = 0.0;    // == anchors.back().outputSeconds (端点不变量下亦等于 last source_seconds)
        bool   identity = false;            // every segment ratio == 1.0

        /// Locate the segment index containing sourceSeconds (0-based; clamped to last).
        size_t findSegmentIndex(double sourceSeconds) const noexcept;

        /// Return TDStretch tempo at the given source time (= 1.0 / ratio of segment).
        double soundTouchTempoAt(double sourceSeconds) const noexcept;
    };

    /**
     * Construct with vocal-friendly default settings (see spec §"WSOLA 引擎配置"):
     *   sampleRate / channels
     *   tempo=1.0
     *   auto sequence (0) / SEEKWINDOW_MS=25 / OVERLAP_MS=8 / QUICKSEEK off
     *
     * TDStretch changes tempo only; pitch is unchanged.
     */
    SoundTouchStretcher(double sampleRate, int channels);
    ~SoundTouchStretcher();

    SoundTouchStretcher(const SoundTouchStretcher&) = delete;
    SoundTouchStretcher& operator=(const SoundTouchStretcher&) = delete;

    /**
     * Convert a TimeGridSnapshot to a TempoSchedule for SoundTouch consumption.
     *
     * Each handle's (source_seconds, output_seconds) becomes an anchor.  The schedule
     * has totalOutputSeconds = anchors.back().outputSeconds.  Endpoints invariant
     * guarantees the last output time equals the last source time.
     */
    TempoSchedule buildTempoScheduleFromTimeGrid(const TimeGridSnapshot& grid) const;

    /**
     * Begin a new full-rebuild cycle.  Internally:
     *   1. TDStretch::clear()
     *   2. cache the schedule
     *   3. reset push/pull counters
     *
     * Returns false before changing state when any segment cannot be
     * represented by the engine: integer overflow, an input FIFO requirement
     * beyond its 32-bit byte capacity, or a single bounded put that would
     * generate more output than the output FIFO can hold. A false result
     * leaves the previous schedule untouched. The reachable input of each
     * non-final segment is bounded by its anchor source span; the final
     * segment also serves the unbounded zero-frame flush. On success the
     * instance enters Pushing; call push(...) until isLast=true, then drain via
     * pull().
     */
    bool beginRebuild(const TempoSchedule& schedule);

    /**
     * Stream input into TDStretch.  Internally:
     *   - if input chunk straddles a segment boundary, splits into multiple
     *     setTempo() + putSamples() pairs (each sub-push has constant tempo)
     *   - on isLast=true, feeds zero frames in bounded blocks until
     *     totalPulledSamples_ + available() reaches expectedOutputSamples_; zero
     *     frames are not part of totalPushedSamples_ and keep the last segment tempo
     *
     * Output is collected internally; drain via pull() / available().  Caller
     * may interleave push and pull (no need to wait for full input).
     *
     * @param input         Interleaved (or mono) PCM block of length numSamples
     *                      (per spec: OpenTune is mono, channels=1)
     * @param numSamples    Frame count (NOT sample count for stereo; TDStretch
     *                      uses frame counts in putSamples).
     * @param isLast        true on the final block of the entire clip
     */
    void push(const float* input, size_t numSamples, bool isLast);

    /**
     * Drain output frames in production order.
     *
     * @param output        Output buffer (per-channel interleaved)
     * @param maxSamples    Buffer capacity in frames
     * @return              Number of frames actually written
     */
    size_t pull(float* output, size_t maxSamples);

    /// Number of output frames currently available in production order.
    size_t available() const;

    /**
     * Phase enum for state-machine assertions.
     * Idle: ready for beginRebuild()
     * Pushing: between beginRebuild() and push(...,isLast=true)
     * Drained: after isLast=true and pull() drained available
     */
    enum class Phase : uint8_t { Idle, Pushing, Drained };

    /// Expected output frames for the active schedule (only meaningful after
    /// beginRebuild).  Equals the last source time × sampleRate (endpoints invariant).
    size_t expectedOutputSamples() const noexcept { return expectedOutputSamples_; }

private:
    void setTempoIfChanged(double newTempo);
    void captureEngineOutput();

    std::unique_ptr<soundtouch::TDStretch> impl_;
    double sampleRate_;
    int    channels_;
    Phase  phase_ = Phase::Idle;
    TempoSchedule activeSchedule_;
    size_t totalPushedSamples_ = 0;
    size_t totalPulledSamples_ = 0;
    double currentTempo_ = 1.0;
    int outputBatchSize_ = 0;
    int64_t maxInputSkip_ = 0;
    uint64_t fifoFrames_ = 0;
    size_t expectedOutputSamples_ = 0;

    // TDStretch's output FIFO has a 32-bit byte size. Every bounded put
    // consumes all generated output, retaining only the prefix still missing
    // from the expected production length and discarding the rest. Tempo
    // transitions, flush feeds and back-to-back pushes never accumulate in the
    // vendor FIFO. The pending index is 64-bit and pull() preserves production
    // order.
    std::vector<float> pendingOutput_;
    size_t pendingOffsetFrames_ = 0;
};

} // namespace OpenTune
