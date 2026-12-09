#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_events/juce_events.h>

#include "../Render/PlaybackReadSource.h"

namespace OpenTune {

/// Rendered audition snippet: pitch-shifted mono preview at a fixed sample rate.
struct NotePitchPreview {
    std::vector<float> mono;
    double sampleRate = 0.0;
};

/// Render one output-side note pitch audition snippet (no cache writes, no disk).
///
/// Reads channel 0 of @p source between @p startSeconds and @p endSeconds
/// (source/content seconds at @p sourceSampleRate). @p originalF0 with
/// @p numOriginalF0Frames at @p originalF0HopSize / @p originalF0SampleRate is
/// the complete source F0 track. Its frame grid is
/// origin + k × hop / sampleRate, so frame lookup takes
/// @p originalF0OriginSeconds phase into account. The preview range is
/// shifted to a constant @p targetHz by PhaseVocoderPitchShifter on the native
/// source rate, while all frames outside the range keep their original F0 as
/// neutral phase context. The result is resampled to @p outputSampleRate.
/// The returned preview is at least 0.3 s long (or the note duration, whichever
/// is longer) and clamped to the source buffer duration. Returns an empty
/// preview on invalid input, when every frame in the preview range is unvoiced,
/// or when @p stopRequested is observed set (cooperative cancellation).
NotePitchPreview renderNotePitchPreview(
    const juce::AudioBuffer<float>& source,
    double sourceSampleRate,
    double startSeconds,
    double endSeconds,
    float targetHz,
    double outputSampleRate,
    const float* originalF0,
    int numOriginalF0Frames,
    int originalF0HopSize,
    double originalF0SampleRate,
    double originalF0OriginSeconds,
    const std::atomic<bool>* stopRequested = nullptr);

/**
 * NotePitchAudition - output-side, non-persistent note transposition audition.
 *
 * A background thread renders audition snippets from an immutable
 * PlaybackReadSource snapshot. Four fixed PCM slots support two audio voices,
 * one pending result, and one worker build. Requests are latest-wins.
 *
 * Threading: request()/stop() are called from the message thread (or any
 * producer thread); mixIntoBuffer() is called from the audio thread. PCM slot
 * ownership crosses threads through lock-free atomic state transitions.
 */
class NotePitchAudition : private juce::Thread
{
public:
    NotePitchAudition();
    ~NotePitchAudition() override;

    /// Request an audition render (producer thread). Latest request wins.
    void request(PlaybackReadSource source,
                 double startSeconds,
                 double endSeconds,
                 float targetHz,
                 double outputSampleRate);

    /// Stop auditioning: drop pending work and fade all voices out.
    void stop();

    /// Audio thread: mix audition voices into all channels of @p output.
    void mixIntoBuffer(juce::AudioBuffer<float>& output,
                       int numSamples,
                       double outputSampleRate) noexcept;

    /// Audio-thread state query: call from the same audio thread as
    /// mixIntoBuffer(), before mixing the block. Reads voices_ only; no locks,
    /// no atomics. Returns true when any voice is sounding or fading.
    bool isActive() const noexcept;

    /// Audio-thread state query: true when any voice is sounding or fading
    /// for @p key. Same threading contract as isActive().
    bool isContentActive(const ContentKey& key) const noexcept;

    /// Message thread: set the target region carried by the next request.
    void setTargetRegion(const void* region) noexcept;

    /// Owner teardown: clear suppression after its mixer claim has been released.
    void clearActiveTargetRegion() noexcept;

    /// Any thread: target region currently sounding or fading to suppress.
    const void* activeTargetRegion() const noexcept;

private:
    enum class SlotState : uint8_t { Free, Building, Pending, AudioOwned, Returned };

    struct Snippet {
        std::vector<float> mono;
        double sampleRate = 0.0;
        ContentKey contentKey;
        const void* targetRegion = nullptr;
    };

    struct Slot {
        Snippet snippet;
        std::atomic<uint8_t> state{static_cast<uint8_t>(SlotState::Free)};
        uint64_t generation = 0;
    };

    struct Request {
        PlaybackReadSource source;
        double startSeconds = 0.0;
        double endSeconds = 0.0;
        float targetHz = 0.0f;
        double outputSampleRate = 0.0;
        const void* targetRegion = nullptr;
        uint64_t generation = 0;
    };

    struct Voice;

    void run() override;
    int claimBuildSlot() noexcept;
    void discardPendingSlots() noexcept;
    void returnSlot(int slotIndex) noexcept;
    void releaseVoice(Voice& voice) noexcept;
    void processRejectedResult();
    void reclaimReturnedSlots() noexcept;

    juce::WaitableEvent wakeup_;
    std::mutex requestMutex_;
    Request pending_;
    bool hasPending_ = false;

    std::atomic<bool> stopRequested_{false};
    std::atomic<uint64_t> controlGeneration_{0};
    std::atomic<uint64_t> stopGeneration_{0};
    std::atomic<uint64_t> rejectedGeneration_{0};
    uint64_t workerRejectedGeneration_ = 0;

    std::atomic<const void*> nextTargetRegion_{nullptr};
    std::atomic<const void*> activeTargetRegion_{nullptr};

    // Audio-thread state -----------------------------------------------------
    struct Voice {
        int slotIndex = -1;
        uint64_t generation = 0;
        int position = 0;
        float gain = 0.0f;
        float targetGain = 0.0f;
    };

    static constexpr int kNumSlots = 4;
    static constexpr int kNumVoices = 2;
    static constexpr double kVoiceFadeSeconds = 0.01;

    std::array<Slot, kNumSlots> slots_{};
    Voice voices_[kNumVoices]{};
    uint64_t appliedStopGeneration_ = 0;

    friend struct AuditionRealtimeTestAccess;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(NotePitchAudition)
};

static_assert(std::atomic<uint8_t>::is_always_lock_free,
              "NotePitchAudition slot state must be lock-free");
static_assert(std::atomic<bool>::is_always_lock_free,
              "NotePitchAudition cancellation state must be lock-free");
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "NotePitchAudition generations must be lock-free");
static_assert(std::atomic<const void*>::is_always_lock_free,
              "NotePitchAudition region pointers must be lock-free");

} // namespace OpenTune
