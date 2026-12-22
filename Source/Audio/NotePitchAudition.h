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
/// neutral phase context. The result is resampled to @p outputSampleRate, so the
/// returned samples are expressed at that rate: the caller mixes them into
/// blocks running at @p outputSampleRate. The rate is validated once, when the
/// request is made; it is not carried alongside the samples.
/// The returned snippet is at least 0.3 s long (or the note duration, whichever
/// is longer) and clamped to the source buffer duration. Returns an empty
/// vector on invalid input, when every frame in the preview range is unvoiced,
/// or when @p stopRequested is observed set (cooperative cancellation).
std::vector<float> renderNotePitchPreview(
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

/// One output-only audition route per ARA document or local processor.
class NotePitchAudition : private juce::Thread
{
public:
    static constexpr int kNumVoices = 2;

    NotePitchAudition();
    ~NotePitchAudition() override;

    struct SuppressionView {
        const std::atomic<uint64_t>& phase;
        const std::atomic<uint64_t>& target;
        uint64_t suppressedRegion() const noexcept;
    };
    SuppressionView suppressionView() const noexcept { return {phase_, target_}; }
    uint64_t requestForRoute(std::atomic<uint64_t>& grantSlot, uint64_t regionId,
                             PlaybackReadSource source, double startSeconds,
                             double endSeconds, float targetHz,
                             const std::atomic<double>& preparedSampleRate);
    // The prepared rate is read under controlMutex_; updatePreparedSampleRate /
    // updateLocalPreparedSampleRate revoke the mismatched route and write the new
    // rate in that same critical section, so the audio path keeps no second rate copy.
    uint64_t requestLocal(PlaybackReadSource source, double startSeconds,
                          double endSeconds, float targetHz,
                          const std::atomic<double>& preparedSampleRate);
    void stopSession(uint64_t sessionToken);
    void stopLocal();
    void updatePreparedSampleRate(std::atomic<uint64_t>& grantSlot,
                                  std::atomic<double>& preparedSampleRate, double sampleRate);
    // Same rule as updatePreparedSampleRate, bound to the local route's grant slot.
    void updateLocalPreparedSampleRate(std::atomic<double>& preparedSampleRate, double sampleRate);
    void revokeRegion(uint64_t regionId);
    void revokeAll();
    void close();
    void shutdown();

    void mixForGrant(uint64_t grant, juce::AudioBuffer<float>& output, int numSamples,
                     double outputSampleRate, bool hostIsPlaying) noexcept;

    /// Holds the local audio lease from the dry suppression decision through mixing.
    class LocalBlock {
    public:
        LocalBlock() noexcept = default;
        LocalBlock(LocalBlock&& other) noexcept;
        LocalBlock& operator=(LocalBlock&& other) noexcept;
        ~LocalBlock() noexcept;

        explicit operator bool() const noexcept { return owner_ != nullptr; }
        bool isActive() const noexcept;
        bool isContentActive(const ContentKey& key) const noexcept;
        void mix(juce::AudioBuffer<float>& output, int numSamples) noexcept;

    private:
        friend class NotePitchAudition;
        explicit LocalBlock(NotePitchAudition& owner) noexcept : owner_(&owner) {}
        void release() noexcept;
        NotePitchAudition* owner_ = nullptr;
    };
    LocalBlock beginLocalBlock(double outputSampleRate) noexcept;

private:
    static constexpr int kNumSlots = 4;
    static constexpr uint64_t kLocalRegionId = 1;

    enum class SlotState : uint8_t { Free, InUse, Returned };

    struct Snippet {
        std::vector<float> mono;
        ContentKey contentKey;
    };

    struct Slot {
        Snippet snippet;
        std::atomic<SlotState> state{SlotState::Free};
        uint64_t generation = 0;
        uint64_t serial = 0;
    };
    static_assert(std::atomic<SlotState>::is_always_lock_free);

    struct Request {
        PlaybackReadSource source;
        double startSeconds = 0.0;
        double endSeconds = 0.0;
        float targetHz = 0.0f;
        double outputSampleRate = 0.0;
        uint64_t generation = 0;
        uint64_t serial = 0;
    };

    struct Voice {
        int slotIndex = -1;
        uint64_t generation = 0;
        uint64_t serial = 0;
        int position = 0;
        int fadeRemaining = -1;
        int fadeTotal = 0;

        bool active() const noexcept { return slotIndex >= 0 && fadeRemaining != 0; }
        void fadeOut(double outputSampleRate) noexcept;
    };

    static constexpr uint64_t packReady(uint64_t generation, int slotIndex) noexcept
    {
        return (generation << 2) | (static_cast<uint64_t>(slotIndex) & 3u);
    }
    static constexpr uint64_t unpackGen(uint64_t packed) noexcept { return packed >> 2; }
    static constexpr int unpackSlot(uint64_t packed) noexcept { return static_cast<int>(packed & 3u); }

    void run() override;
    void publish(const Request& request, std::vector<float> mono);
    uint64_t requestLocked(std::atomic<uint64_t>& grantSlot, uint64_t regionId, Request&& request);
    void cancelPendingLocked();
    void stopLocked();
    void revokeLocked();
    int claimBuildSlot() noexcept;
    void recycleReady(uint64_t packed) noexcept;
    void reclaimReturnedSlots() noexcept;

    bool isActive() const noexcept;
    void returnSlot(int slotIndex) noexcept;
    void releaseVoice(Voice& voice) noexcept;
    void receiveReady(uint64_t grant, uint64_t stopThreshold, double outputSampleRate) noexcept;
    bool prepareVoices(uint64_t grant, double outputSampleRate, bool hostIsPlaying) noexcept;
    void mixVoices(uint64_t grant, juce::AudioBuffer<float>& output, int numSamples) noexcept;

    juce::WaitableEvent wakeup_;
    std::mutex controlMutex_;
    uint64_t serial_ = 0;
    uint64_t routeGeneration_ = 0;
    uint64_t activeTarget_ = 0;
    std::atomic<uint64_t>* activeGrant_ = nullptr;
    double activeSampleRate_ = 0.0;
    Request pending_;
    bool hasPending_ = false;
    bool closed_ = false;
    bool shutDown_ = false;
    std::atomic<bool> stopRequested_{false};

    // 0: revoked, 2*G: authorised, 2*G+1: sounding and suppressing target_.
    std::atomic<uint64_t> phase_{0};
    std::atomic<uint64_t> target_{0};
    std::atomic<uint64_t> ready_{0};
    std::atomic<uint64_t> stopThrough_{0};
    std::atomic<uint64_t> localGrant_{0};
    std::array<Slot, kNumSlots> slots_{};

    // Only the audio lease holder may touch voices_.
    std::atomic_flag mixing_ = ATOMIC_FLAG_INIT;
    Voice voices_[kNumVoices]{};

#if defined(OPENTUNE_AUDITION_TEST_HOOKS)
    enum class TestHookPoint {
        AfterLeaseAcquired,
        BeforeLeaseReleased,
        AfterReceiveReadyBeforePhaseCommit,
        BeforeFinalPhaseDemote
    };
    using TestHookFn = void (*)(TestHookPoint, void*) noexcept;
    std::atomic<TestHookFn> testHook_{nullptr};
    std::atomic<void*> testHookContext_{nullptr};
    void invokeTestHook(TestHookPoint point) noexcept
    {
        if (auto* fn = testHook_.load(std::memory_order_acquire))
            fn(point, testHookContext_.load(std::memory_order_relaxed));
    }
#endif

    friend struct AuditionRealtimeTestAccess;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(NotePitchAudition)
};

static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<double>::is_always_lock_free);

} // namespace OpenTune
