#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#endif

#include "Audio/NotePitchAudition.h"
#include "DSP/ResamplingManager.h"
#include "Utils/NoteAudition.h"
#include "Utils/TimeCoordinate.h"
#include "CDSPResampler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>

namespace OpenTune {
// The local route must read the prepared rate under controlMutex_; taking a plain
// double would let a caller snapshot the old rate before prepareToPlay changes it.
using LocalRequestSignature = uint64_t (NotePitchAudition::*)(
    PlaybackReadSource, double, double, float, const std::atomic<double>&);
static_assert(std::is_same_v<decltype(&NotePitchAudition::requestLocal), LocalRequestSignature>,
              "requestLocal must take the prepared rate by atomic reference");
}

namespace {
thread_local bool countAllocations = false;
thread_local std::size_t allocations = 0;
}

void* operator new(std::size_t size)
{
    if (countAllocations)
        ++allocations;
    if (void* ptr = std::malloc(size == 0 ? 1 : size))
        return ptr;
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }

namespace {
int g_failures = 0;
constexpr double kSampleRate = 16000.0;

void expect(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

template <typename Callback>
void expectNoAllocation(Callback callback, const char* message)
{
    allocations = 0;
    countAllocations = true;
    callback();
    countAllocations = false;
    expect(allocations == 0, message);
}

juce::AudioBuffer<float> makeSineSource(int numSamples)
{
    juce::AudioBuffer<float> buffer(1, numSamples);
    for (int i = 0; i < numSamples; ++i) {
        const double phase = juce::MathConstants<double>::twoPi * 200.0 * i / kSampleRate;
        buffer.setSample(0, i, static_cast<float>(0.3 * std::sin(phase)));
    }
    return buffer;
}

std::vector<float> render(const juce::AudioBuffer<float>& source, double origin,
                          int voicedFrame, double start, double end,
                          int hop = 160, double f0SampleRate = kSampleRate,
                          double outputSampleRate = kSampleRate)
{
    std::array<float, 64> f0{};
    f0[voicedFrame] = 200.0f;
    return OpenTune::renderNotePitchPreview(source, kSampleRate, start, end, 300.0f,
                                            outputSampleRate, f0.data(),
                                            static_cast<int>(f0.size()),
                                            hop, f0SampleRate, origin);
}

void runSharedSrcCancellationContract()
{
    OpenTune::ResamplingManager resampler;
    std::vector<float> input(48000, 0.25f);
    std::atomic<bool> stop{true};
    expect(resampler.resample(input.data(), input.size(), 48000.0, 44100.0, &stop).empty(),
           "shared SRC cancellation must return empty before allocation");
    stop.store(false, std::memory_order_release);
    const auto output = resampler.resample(input.data(), input.size(), 48000.0, 44100.0, &stop);
    const auto expectedLength = static_cast<size_t>(
        OpenTune::TimeCoordinate::sampleRateProject(48000, 48000.0, 44100.0));
    expect(!output.empty() && output.size() == expectedLength,
           "shared SRC full-clip output length must equal projected samples");
}

// Reference copy of the private r8b implementation removed from NotePitchAudition.
// Tests keep it only as the value-by-value oracle for the shared ResamplingManager.
constexpr int kLegacyResampleInputBlockSamples = 4096;

std::vector<float> legacyResampleMono(const float* input, size_t inputLength,
                                      int inputSR, int targetSR,
                                      const std::atomic<bool>* stopRequested)
{
    if (input == nullptr || inputLength == 0 || inputSR <= 0 || targetSR <= 0)
        return {};
    const auto cancelled = [stopRequested]() {
        return stopRequested != nullptr
            && stopRequested->load(std::memory_order_relaxed);
    };
    if (cancelled())
        return {};
    if (inputSR == targetSR)
        return {input, input + inputLength};

    int outputLength = static_cast<int>(std::min<int64_t>(
        OpenTune::TimeCoordinate::sampleRateProject(static_cast<int64_t>(inputLength),
                                                    static_cast<double>(inputSR),
                                                    static_cast<double>(targetSR)),
        static_cast<int64_t>(std::numeric_limits<int>::max())));
    if (outputLength <= 0)
        outputLength = 1;

    r8b::CDSPResampler24 resampler(
        static_cast<double>(inputSR), static_cast<double>(targetSR),
        kLegacyResampleInputBlockSamples);
    std::vector<double> inputBlock(static_cast<size_t>(kLegacyResampleInputBlockSamples));
    std::vector<float> output(static_cast<size_t>(outputLength));
    size_t inputOffset = 0;
    int outputOffset = 0;

    while (outputOffset < outputLength)
    {
        if (cancelled())
            return {};

        const int inputCount = inputOffset < inputLength
            ? static_cast<int>(std::min<size_t>(
                inputBlock.size(), inputLength - inputOffset))
            : kLegacyResampleInputBlockSamples;
        if (inputOffset < inputLength)
        {
            for (int i = 0; i < inputCount; ++i)
                inputBlock[static_cast<size_t>(i)] =
                    static_cast<double>(input[inputOffset + static_cast<size_t>(i)]);
            inputOffset += static_cast<size_t>(inputCount);
        }
        else
        {
            std::fill(inputBlock.begin(), inputBlock.end(), 0.0);
        }

        double* resampled = nullptr;
        const int resampledCount = resampler.process(
            inputBlock.data(), inputCount, resampled);
        if (cancelled())
            return {};

        const int copyCount = std::min(outputLength - outputOffset, resampledCount);
        for (int i = 0; i < copyCount; ++i)
        {
            if ((i & 0xFFF) == 0 && cancelled())
                return {};
            output[static_cast<size_t>(outputOffset + i)] =
                static_cast<float>(resampled[i]);
        }
        outputOffset += copyCount;
    }

    return output;
}

void runResampleOracleContract()
{
    const std::pair<int, int> rates[] = {
        { 44100, 44100 }, { 44100, 48000 }, { 48000, 44100 }, { 16000, 44100 },
        { 22050, 48000 }, { 44100, 16000 }, { 44100, 96000 }, { 96000, 44100 },
        { 32000, 48000 }
    };
    const size_t lengths[] = { 1, 100, 4095, 4096, 4097, 8192, 10000, 44100 };

    for (const auto& rate : rates)
    {
        for (const size_t length : lengths)
        {
            std::vector<float> input(length, 0.0f);
            for (size_t i = 0; i < length; ++i)
                input[i] = static_cast<float>(0.25 * std::sin(
                    juce::MathConstants<double>::twoPi * 997.0 * static_cast<double>(i)
                    / static_cast<double>(rate.first)));
            if (length > 7)
                input[length / 3] += 1.0f;

            const auto reference = legacyResampleMono(
                input.data(), input.size(), rate.first, rate.second, nullptr);
            OpenTune::ResamplingManager manager;
            const auto actual = manager.resample(
                input.data(), input.size(), static_cast<double>(rate.first),
                static_cast<double>(rate.second));

            expect(reference.size() == actual.size(),
                   "shared SRC output length must match the removed private implementation");
            const size_t compared = std::min(reference.size(), actual.size());
            float maxDiff = 0.0f;
            for (size_t i = 0; i < compared; ++i)
                maxDiff = std::max(maxDiff, std::abs(reference[i] - actual[i]));
            expect(maxDiff == 0.0f,
                   "shared SRC samples must match the removed private implementation");
        }
    }

    {
        std::vector<float> input(48000, 0.25f);
        std::atomic<bool> stop{ true };
        expect(legacyResampleMono(input.data(), input.size(), 48000, 44100, &stop).empty(),
               "removed private implementation cancellation must return empty");
        OpenTune::ResamplingManager manager;
        expect(manager.resample(input.data(), input.size(), 48000.0, 44100.0, &stop).empty(),
               "shared SRC cancellation must match the removed private implementation");
        expect(legacyResampleMono(input.data(), input.size(), 48000, 48000, &stop).empty(),
               "removed private implementation equal-rate cancellation must return empty");
        expect(manager.resample(input.data(), input.size(), 48000.0, 48000.0, &stop).empty(),
               "shared SRC equal-rate cancellation must match the removed private implementation");
    }
}
} // namespace

namespace OpenTune {
struct AuditionRealtimeTestAccess {
    static_assert(NotePitchAudition::kNumSlots == 4);
    static constexpr uint64_t region = 0x100000001ULL;
    std::atomic<uint64_t> grant{0}, nextGrant{0};
    std::atomic<double> rate{kSampleRate};
    NotePitchAudition engine;
    const NotePitchAudition::SuppressionView view = engine.suppressionView();
    juce::AudioBuffer<float> output{1, 2048};

    uint64_t request()
    {
        return engine.requestForRoute(grant, region, {}, 0.0, 1.0, 440.0f, rate);
    }

    // Empty sources keep DSP out of these tests. Stand in for the worker at
    // dequeue, then use the real locked publication path with known PCM.
    NotePitchAudition::Request takeRequest(ContentKey key = {})
    {
        std::lock_guard lock(engine.controlMutex_);
        engine.hasPending_ = false;
        engine.stopRequested_.store(false);
        NotePitchAudition::Request work;
        work.generation = engine.routeGeneration_;
        work.serial = engine.serial_;
        work.source.contentKey = key;
        return work;
    }

    void publish(float value, ContentKey key = {})
    {
        engine.publish(takeRequest(key), std::vector<float>(4096, value));
        expect(engine.ready_.load() != 0, "current request published");
    }

    float mix(uint64_t generation, int size, bool playing)
    {
        output.clear();
        engine.mixForGrant(generation, output, size, rate.load(), playing);
        return output.getMagnitude(0, 0, size);
    }

    int position(uint64_t token) const
    {
        for (const auto& voice : engine.voices_)
            if (voice.active() && voice.serial == token)
                return voice.position;
        return -1;
    }

    int occupied() const
    {
        int count = 0;
        for (const auto& slot : engine.slots_)
            count += slot.state.load() == NotePitchAudition::SlotState::InUse;
        return count;
    }

    void firstBlock(bool playing)
    {
        const auto first = request();
        publish(0.25f);
        const auto generation = grant.load();
        expect(generation != 0 && view.phase.load() == 2 * generation && !view.suppressedRegion(),
               "publication alone does not suppress");
        float peak = 0.0f;
        expectNoAllocation([&] { peak = mix(generation, 64, playing); },
                           "first grant claim allocated on audio thread");
        uint64_t suppressed = 0;
        expectNoAllocation([&] { suppressed = engine.suppressionView().suppressedRegion(); },
                           "suppression snapshot allocated on audio thread");
        expect(view.phase.load() == 2 * generation + 1 && suppressed == region,
               "first block activates suppression");
        if (playing) {
            expect(peak == 0 && position(first) == 0, "playing first block leaves PCM untouched");
            expect(mix(generation, 64, true) == 0.25f && position(first) == 64,
                   "playing second block starts at PCM zero");
        } else {
            expect(peak == 0.25f && position(first) == 64, "stopped first block sounds immediately");
        }

        const auto second = request();
        publish(0.5f);
        expectNoAllocation([&] { peak = mix(generation, 80, true); },
                           "two-voice crossfade allocated on audio thread");
        expect(grant == generation && peak > 0.5f
                   && output.getSample(0, 79) == 0.625f && position(second) == 80
                   && position(first) == 144 && occupied() == 2,
               "same route mixes new voice immediately and halves old gain at 5 ms");
        expect(mix(generation, 80, true) > 0.5f && output.getSample(0, 79) == 0.5f
                   && position(first) == -1 && occupied() == 1 && view.suppressedRegion() == region,
               "only the replacement survives the 10 ms boundary");
    }

    void latestWins(bool playing)
    {
        request();
        publish(0.25f);
        const auto current = request();
        expect(engine.ready_ == 0 && occupied() == 0 && mix(grant, 32, playing) == 0
                   && !view.suppressedRegion() && !engine.isActive(),
               "new request withdraws unclaimed result before its first block");
        publish(0.5f);
        expect(mix(grant, 32, false) == 0.5f, "latest request starts");
        request();
        publish(0.75f);
        request();
        expect(engine.ready_ == 0 && mix(grant, 32, playing) == 0.5f
                   && position(current) == 64 && occupied() == 1,
               "withdrawal leaves the already playing voice intact");
    }

    void fadeBoundary(double sampleRate, int samples)
    {
        rate = sampleRate;
        const auto token = request();
        publish(0.5f);
        expect(mix(grant, 1, false) == 0.5f, "high-rate voice started");
        engine.stopSession(token);
        expect(mix(grant, samples, true) > 0.0f && output.getSample(0, samples - 2) > 0.0f
                   && output.getSample(0, samples - 1) == 0 && !engine.isActive()
                   && !view.suppressedRegion() && occupied() == 0,
               "exact 10 ms fade block releases the last slot and suppression");
    }

    void stopRestart()
    {
        const auto old = request();
        publish(0.25f);
        expect(mix(grant, 1, false) == 0.25f, "stop/restart voice started");
        engine.stopSession(old);
        const auto fresh = request();
        publish(0.5f);
        expect(engine.stopThrough_ == old && fresh > old && mix(grant, 80, true) > 0.5f
                   && position(old) == 81 && position(fresh) == 80 && output.getSample(0, 79) == 0.625f,
               "stop immediately followed by request fades only the older serial");
        expect(mix(grant, 80, true) > 0.5f && position(old) == -1 && mix(grant, 160, true) == 0.5f
                   && position(fresh) == 320 && view.suppressedRegion() == region,
               "replacement keeps sounding after the stop threshold");
    }

    void localBlocks()
    {
        const ContentKey key{DomainKind::StandaloneClip, 41, 0};
        PlaybackReadSource source;
        source.contentKey = key;
        engine.requestLocal(source, 0, 1, 440.0f, rate);
        publish(0.5f, key);
        output.clear();
        bool suppressed = false;
        expectNoAllocation([&] {
            auto first = engine.beginLocalBlock(kSampleRate);
            suppressed = first && first.isActive() && first.isContentActive(key) && !first.isContentActive({});
            first.mix(output, 64);
        }, "local claim and mix allocated on audio thread");
        expect(suppressed, "local suppression is active before the first dry mix");
        expect(output.getMagnitude(0, 0, 64) == 0.5f, "local first block is audible");
        {
            auto early = engine.beginLocalBlock(kSampleRate);
            expect(early && early.isActive() && !engine.beginLocalBlock(kSampleRate),
                   "early-return block holds the only lease");
        }
        engine.stopLocal();
        auto fade = engine.beginLocalBlock(kSampleRate);
        expect(fade && fade.isActive(), "unmixed block returned its lease");
        output.clear();
        fade.mix(output, 160);
        auto silent = engine.beginLocalBlock(kSampleRate);
        expect(output.getMagnitude(0, 0, 160) > 0.0f && silent && !silent.isActive()
                   && !silent.isContentActive(key), "local fade releases dry suppression");
    }

    // The local route follows the same single link: after a revoke the stale
    // voice is released by the next audio block and never sounds at the new rate.
    void localRateChange()
    {
        const ContentKey key{DomainKind::StandaloneClip, 42, 0};
        PlaybackReadSource source;
        source.contentKey = key;
        rate = 48000.0;
        engine.requestLocal(source, 0, 1, 440.0f, rate);
        publish(0.5f, key);
        output.clear();
        auto first = engine.beginLocalBlock(48000.0);
        expect(first && first.isActive() && first.isContentActive(key),
               "local 48 kHz block is active before the dry mix");
        first.mix(output, 64);
        expect(output.getMagnitude(0, 0, 64) == 0.5f, "local 48 kHz block is audible");

        engine.revokeAll();
        output.clear();
        auto revoked = engine.beginLocalBlock(44100.0);
        expect(revoked && !revoked.isActive() && !revoked.isContentActive(key)
                   && !engine.isActive(),
               "revoked local route has no active voice at the new rate");
        revoked.mix(output, 64);
        expect(output.getMagnitude(0, 0, 64) == 0.0f, "revoked local route stays silent");

        rate = 44100.0;
        engine.requestLocal(source, 0, 1, 440.0f, rate);
        publish(0.5f, key);
        output.clear();
        auto fresh = engine.beginLocalBlock(44100.0);
        expect(fresh && fresh.isActive(), "new-rate local request is active");
        fresh.mix(output, 64);
        expect(output.getMagnitude(0, 0, 64) == 0.5f, "new-rate local request is audible");
    }

    // prepareToPlay's local rate route: one critical section withdraws a mismatched
    // route and writes the prepared rate; a same-rate prepare keeps the route.
    void localPreparedSampleRateRule()
    {
        const ContentKey key{DomainKind::StandaloneClip, 43, 0};
        PlaybackReadSource source;
        source.contentKey = key;
        rate = 44100.0;
        engine.requestLocal(source, 0, 1, 440.0f, rate);
        publish(0.25f, key);
        const auto firstGrant = engine.localGrant_.load();
        expect(firstGrant != 0 && engine.ready_.load() != 0, "local route armed at 44.1 kHz");

        engine.updateLocalPreparedSampleRate(rate, 44100.0);
        expect(rate == 44100.0 && engine.localGrant_.load() == firstGrant
                   && view.phase == 2 * firstGrant && engine.ready_.load() != 0,
               "same-rate local prepare keeps the active route");

        engine.updateLocalPreparedSampleRate(rate, 48000.0);
        expect(rate == 48000.0 && engine.localGrant_.load() == 0 && view.phase == 0
                   && engine.ready_.load() == 0 && occupied() == 0 && !engine.isActive()
                   && !view.suppressedRegion(),
               "local rate change withdraws the 44.1 kHz route and writes the new rate");
        output.clear();
        auto stale = engine.beginLocalBlock(48000.0);
        expect(stale && !stale.isActive() && !stale.isContentActive(key),
               "withdrawn local route has no voice at 48 kHz");
        stale.mix(output, 64);
        expect(output.getMagnitude(0, 0, 64) == 0.0f, "withdrawn local route stays silent");

        engine.requestLocal(source, 0, 1, 440.0f, rate);
        publish(0.5f, key);
        output.clear();
        auto fresh = engine.beginLocalBlock(48000.0);
        expect(fresh && fresh.isActive() && fresh.isContentActive(key),
               "new-rate local request is active after the rate change");
        fresh.mix(output, 64);
        expect(output.getMagnitude(0, 0, 64) == 0.5f, "new-rate local request is audible");

        engine.updateLocalPreparedSampleRate(rate, 0.0);
        expect(rate == 0.0 && engine.localGrant_.load() == 0 && engine.ready_.load() == 0
                   && view.phase == 0 && !view.suppressedRegion(),
               "invalid prepared rate revokes the local route");

        rate = 48000.0;
        engine.requestLocal(source, 0, 1, 440.0f, rate);
        publish(0.5f, key);
        engine.updateLocalPreparedSampleRate(rate, -1.0);
        expect(rate == -1.0 && engine.localGrant_.load() == 0 && engine.ready_.load() == 0
                   && view.phase == 0 && !view.suppressedRegion(),
               "negative prepared rate revokes the local route");
    }

    void abandonedGrants()
    {
        std::array<std::atomic<uint64_t>, 11> editors{};
        for (size_t i = 0; i < editors.size(); ++i) {
            auto& slot = editors[i];
            const auto token = engine.requestForRoute(slot, region + i, {}, 0, 1, 440.0f, rate);
            publish(0.25f);
            expect((i == 0 || editors[i - 1] == 0) && mix(slot, 16, false) == 0.25f
                       && view.suppressedRegion() == region + i && position(token) == 16
                       && occupied() == 1, "new grant alone reclaims all abandoned voices");
        }
        engine.revokeAll(); // grant storage must outlive the active route
    }

    using Point = NotePitchAudition::TestHookPoint;
    struct CallbackBarrier {
        NotePitchAudition& engine;
        const Point point;
        std::atomic<int> holders{0}, peakHolders{0};
        std::atomic<bool> paused{false};
        juce::WaitableEvent reached, resume;

        CallbackBarrier(NotePitchAudition& audition, Point at) : engine(audition), point(at)
        {
            engine.testHookContext_.store(this);
            engine.testHook_.store([](Point where, void* context) noexcept {
                auto& gate = *static_cast<CallbackBarrier*>(context);
                if (where == Point::AfterLeaseAcquired) {
                    const int count = ++gate.holders;
                    int peak = gate.peakHolders.load();
                    while (count > peak && !gate.peakHolders.compare_exchange_strong(peak, count)) {}
                }
                if (where == gate.point && !gate.paused.exchange(true)) {
                    gate.reached.signal();
                    gate.resume.wait();
                }
                if (where == Point::BeforeLeaseReleased)
                    --gate.holders;
            });
        }

        ~CallbackBarrier()
        {
            engine.testHook_.store(nullptr);
            engine.testHookContext_.store(nullptr);
        }
    };

    void leaseHandoff()
    {
        const auto old = request();
        publish(0.25f);
        expect(mix(grant, 16, false) == 0.25f, "old editor is playing");
        CallbackBarrier gate(engine, Point::AfterLeaseAcquired);
        juce::AudioBuffer<float> oldOutput(1, 16);
        oldOutput.clear();
        std::thread previous([&] { engine.mixForGrant(grant, oldOutput, 16, kSampleRate, false); });
        gate.reached.wait();
        engine.requestForRoute(nextGrant, region + 1, {}, 0, 1, 440.0f, rate);
        publish(0.5f);
        const auto ready = engine.ready_.load();
        // Join before releasing: a waiting contender could never finish here.
        std::thread contender([&] { mix(nextGrant, 16, false); });
        contender.join();
        expect(output.getMagnitude(0, 0, 16) == 0 && gate.holders == 1 && gate.peakHolders == 1
                   && engine.ready_ == ready && position(old) == 16 && !view.suppressedRegion(),
               "only one lease holder: busy editor cannot consume, mix or release");
        gate.resume.signal();
        previous.join();
        expect(oldOutput.getMagnitude(0, 0, 16) == 0 && gate.holders == 0 && engine.ready_ == ready
                   && view.phase == 2 * nextGrant.load(), "old callback cannot claim or demote new grant");
        std::thread retry([&] { mix(nextGrant, 16, false); });
        retry.join();
        expect(output.getMagnitude(0, 0, 16) == 0.5f && occupied() == 1 && position(old) == -1
                   && gate.peakHolders == 1 && gate.holders == 0 && !engine.ready_.load()
                   && view.suppressedRegion() == region + 1, "next block takes over without old tail");
    }

    // The prepared rate is the single rate source. A rate change revokes the
    // route on the control thread; an unclaimed publication must not survive
    // that withdrawal, because the audio thread no longer re-checks the rate.
    void rateChangeWithdrawsPendingPublication()
    {
        rate = 48000.0;
        request();
        publish(0.25f);
        const auto withdrawn = grant.load();
        expect(withdrawn != 0 && engine.ready_ != 0 && occupied() == 1,
               "48 kHz request published before the rate change");
        engine.updatePreparedSampleRate(grant, rate, 44100.0);
        expect(grant == 0 && view.phase == 0 && engine.ready_ == 0 && occupied() == 0
                   && !engine.isActive() && !view.suppressedRegion(),
               "rate change withdraws the route and recycles its unclaimed publication");
        expect(mix(withdrawn, 16, false) == 0 && engine.ready_ == 0,
               "withdrawn grant stays silent");

        request();
        publish(0.5f);
        expect(mix(grant, 16, false) == 0.5f && view.suppressedRegion() == region,
               "new-rate request sounds and suppresses after the withdrawal");
    }

    // A real rate change withdraws the route while the already sounding voice
    // stays in its audio-side slot: the control thread never clears voices.
    void rateChangeKeepsVoiceSlot()
    {
        rate = 48000.0;
        const auto old = request();
        publish(0.25f);
        const auto oldGrant = grant.load();
        expect(oldGrant != 0 && mix(oldGrant, 16, false) == 0.25f
                   && view.suppressedRegion() == region, "voice sounds at the prepared rate");
        engine.updatePreparedSampleRate(grant, rate, 44100.0);
        expect(grant == 0 && view.phase == 0 && !view.suppressedRegion()
                   && engine.ready_ == 0 && occupied() == 1 && engine.isActive(),
               "rate change revokes suppression but leaves the audio-side voice in its slot");
        expect(mix(oldGrant, 16, false) == 0 && engine.isActive(),
               "revoked grant cannot mix the retained voice");

        request();
        publish(0.5f);
        expect(mix(grant, 16, false) == 0.5f && position(old) == -1 && occupied() == 1
                   && view.suppressedRegion() == region,
               "new-rate mix replaces the stale-generation voice without stacking 0.75");
    }

    void revokeDuringClaim(bool switchRoute, bool sounding)
    {
        if (sounding) {
            request();
            publish(0.125f);
            expect(mix(grant, 16, false) == 0.125f && view.suppressedRegion() == region,
                   "first voice sounds before the replacement claim");
        }
        request();
        publish(0.25f);
        const auto generation = grant.load();
        CallbackBarrier gate(engine, Point::AfterReceiveReadyBeforePhaseCommit);
        std::thread previous([&] { mix(generation, 16, false); });
        gate.reached.wait();
        expect(engine.ready_ == 0 && occupied() == (sounding ? 2 : 1)
                   && view.phase == 2 * generation + sounding,
               "old callback holds the claim before phase commit");
        if (switchRoute) {
            engine.requestForRoute(nextGrant, region + 1, {}, 0, 1, 440.0f, rate);
            publish(0.5f);
        } else {
            engine.revokeRegion(region);
        }
        const auto ready = engine.ready_.load();
        gate.resume.signal();
        previous.join();
        expect(output.getMagnitude(0, 0, 16) == 0 && !engine.isActive() && !view.suppressedRegion()
                   && view.phase == 2 * nextGrant.load() && engine.ready_ == ready
                   && occupied() == (switchRoute ? 1 : 0),
               "revoked claim releases only its own voices and stays silent");
        expect(mix(generation, 16, false) == 0 && engine.ready_ == ready
                   && view.phase == 2 * nextGrant.load() && !view.suppressedRegion(),
               "later old block stays silent without consuming the next grant");
        if (switchRoute)
            expect(mix(nextGrant, 16, false) == 0.5f && occupied() == 1
                       && view.suppressedRegion() == region + 1, "new publication survives old claim");
    }

    void latePublication()
    {
        request();
        const auto old = takeRequest();
        juce::WaitableEvent resume;
        std::thread worker([&] {
            resume.wait();
            engine.publish(old, std::vector<float>(256, 0.25f));
        });
        engine.revokeRegion(region);
        engine.requestForRoute(nextGrant, region + 1, {}, 0, 1, 440.0f, rate);
        publish(0.5f);
        const auto ready = engine.ready_.load();
        resume.signal();
        worker.join();
        expect(engine.ready_ == ready && NotePitchAudition::unpackGen(ready) == nextGrant
                   && occupied() == 1 && mix(nextGrant, 16, false) == 0.5f,
               "revoked worker cannot overwrite a newer publication");
    }

    void lateRelease()
    {
        request();
        engine.publish(takeRequest(), {0.25f, 0.25f});
        const auto old = grant.load();
        expect(mix(old, 1, false) == 0.25f, "old voice has one sample left");
        CallbackBarrier gate(engine, Point::BeforeFinalPhaseDemote);
        std::thread previous([&] { mix(old, 1, false); });
        gate.reached.wait();
        expect(output.getSample(0, 0) == 0.25f && !engine.isActive() && view.suppressedRegion() == region,
               "old final sample mixed before demotion");
        engine.requestForRoute(nextGrant, region + 1, {}, 0, 1, 440.0f, rate);
        const auto authorised = 2 * nextGrant.load();
        expect(authorised != 0 && view.phase == authorised, "switch arms the new generation");
        gate.resume.signal();
        previous.join();
        expect(view.phase == authorised && !view.suppressedRegion() && occupied() == 0,
               "old final sample cannot demote a newer grant");
        publish(0.5f);
        expect(mix(nextGrant, 16, false) == 0.5f && view.phase == authorised + 1
                   && view.suppressedRegion() == region + 1, "new grant activates after old final CAS");
    }
};
} // namespace OpenTune

namespace
{
void runNoteAuditionTests()
{
    using OpenTune::NoteAudition;

    // Same rate: slice + downmix to mono, 5 ms fades at the output rate, additive
    // into every output channel.
    {
        NoteAudition audition;
        constexpr double rate = 48000.0;
        juce::AudioBuffer<float> source(2, 1200);
        for (int i = 0; i < source.getNumSamples(); ++i) {
            source.setSample(0, i, 0.25f);
            source.setSample(1, i, 0.75f);
        }
        audition.play(source, rate, rate, 100, 1000);
        juce::AudioBuffer<float> output(2, 512);
        for (int ch = 0; ch < output.getNumChannels(); ++ch)
            std::fill_n(output.getWritePointer(ch), output.getNumSamples(), 0.5f);
        expectNoAllocation([&] { audition.mixIntoBuffer(output, 512, rate); },
                           "note audition same-rate mix must not allocate");
        expect(output.getSample(0, 0) == 0.5f && output.getSample(1, 0) == 0.5f,
               "note audition same-rate fade-in start must be silent");
        // Mono = (0.25 + 0.75) / 2 = 0.5; 5 ms fade-in at 48 kHz is 240 samples.
        expect(output.getSample(0, 240) == 1.0f && output.getSample(1, 240) == 1.0f,
               "note audition same-rate mix must be additive on every channel");
        expect(output.getSample(0, 511) == 1.0f && output.getSample(1, 511) == 1.0f,
               "note audition same-rate steady samples changed inside block");
    }

    // Block partitioning does not change the prepared clip; the last sample plays
    // and the slot is returned once clipLength is reached.
    {
        NoteAudition audition;
        constexpr double rate = 48000.0;
        juce::AudioBuffer<float> source(1, 1000);
        std::fill_n(source.getWritePointer(0), source.getNumSamples(), 0.25f);

        audition.play(source, rate, rate, 0, 1000);
        juce::AudioBuffer<float> single(1, 1500);
        single.clear();
        audition.mixIntoBuffer(single, 1500, rate);
        expect(std::abs(single.getSample(0, 999) - 0.25f / 240.0f) < 1.0e-6f,
               "note audition last sample must be mixed");
        expect(single.getSample(0, 1000) == 0.0f,
               "note audition mixed past clipLength");

        audition.play(source, rate, rate, 0, 1000);
        juce::AudioBuffer<float> blocked(1, 1500);
        blocked.clear();
        juce::AudioBuffer<float> block(1, 128);
        for (int offset = 0; offset < 1000; offset += 128) {
            block.clear();
            audition.mixIntoBuffer(block, 128, rate);
            blocked.copyFrom(0, offset, block, 0, 0, std::min(128, 1000 - offset));
        }
        expect(std::equal(single.getReadPointer(0), single.getReadPointer(0) + 1000,
                          blocked.getReadPointer(0)),
               "note audition block partitioning changed the prepared clip");
        block.clear();
        audition.mixIntoBuffer(block, 128, rate);
        expect(block.getMagnitude(0, 0, 128) == 0.0f,
               "note audition replayed after completion");
    }

    // A one-sample clip: no fade fits, the single sample plays and then releases.
    {
        NoteAudition audition;
        constexpr double rate = 48000.0;
        juce::AudioBuffer<float> source(1, 1);
        source.setSample(0, 0, 0.25f);
        audition.play(source, rate, rate, 0, 1);
        juce::AudioBuffer<float> output(1, 64);
        std::fill_n(output.getWritePointer(0), 64, 0.5f);
        audition.mixIntoBuffer(output, 64, rate);
        expect(output.getSample(0, 0) == 0.75f,
               "note audition single-sample clip not mixed");
        expect(output.getSample(0, 1) == 0.5f && output.getSample(0, 63) == 0.5f,
               "note audition single-sample clip wrote past its length");
        juce::AudioBuffer<float> after(1, 64);
        after.clear();
        audition.mixIntoBuffer(after, 64, rate);
        expect(after.getMagnitude(0, 0, 64) == 0.0f,
               "note audition single-sample clip was replayed");
    }

    // Different rate: prepared at the output rate with output-rate fades; the
    // clip spans the projected output length and stops after its last sample.
    {
        NoteAudition audition;
        constexpr double sourceRate = 16000.0;
        constexpr double outputRate = 48000.0;
        constexpr int sourceSamples = 500;
        juce::AudioBuffer<float> source(1, sourceSamples);
        std::fill_n(source.getWritePointer(0), sourceSamples, 0.25f);
        OpenTune::ResamplingManager resampler;
        const auto raw = resampler.resample(source.getReadPointer(0),
                                            static_cast<size_t>(sourceSamples),
                                            sourceRate, outputRate);
        const int expectedLength = static_cast<int>(
            OpenTune::TimeCoordinate::sampleRateProject(sourceSamples, sourceRate, outputRate));
        expect(expectedLength == 1500 && static_cast<int>(raw.size()) == expectedLength,
               "note audition resample length contract changed");

        audition.play(source, sourceRate, outputRate, 0, sourceSamples);
        juce::AudioBuffer<float> output(1, 1500);
        output.clear();
        juce::AudioBuffer<float> block(1, 256);
        for (int offset = 0; offset < expectedLength; offset += 256) {
            block.clear();
            audition.mixIntoBuffer(block, 256, outputRate);
            output.copyFrom(0, offset, block, 0, 0, std::min(256, expectedLength - offset));
        }
        expect(output.getSample(0, 0) == 0.0f,
               "note audition resampled fade-in start must be silent");
        expect(std::abs(output.getSample(0, 239) - raw[239]) > 1.0e-6f && output.getSample(0, 240) == raw[240],
               "note audition fade must use the output rate");
        expect(output.getSample(0, 750) == raw[750],
               "note audition resampled middle sample does not match prepared output");
        expect(output.getSample(0, 1259) == raw[1259] && output.getSample(0, 1260) == raw[1260]
                   && std::abs(output.getSample(0, 1261) - raw[1261]) > 1.0e-6f,
               "note audition fade-out must use the output rate");
        expect(output.getSample(0, expectedLength - 1) != 0.0f
                   && output.getSample(0, expectedLength - 1) != raw[expectedLength - 1],
               "note audition resampled last sample must be mixed with the fade tail");
        block.clear();
        audition.mixIntoBuffer(block, 256, outputRate);
        expect(block.getMagnitude(0, 0, 256) == 0.0f,
               "note audition resampled clip was replayed after completion");
    }

    // Extreme downsampling keeps at least one prepared sample and no more.
    {
        NoteAudition audition;
        juce::AudioBuffer<float> source(1, 1);
        source.setSample(0, 0, 0.25f);
        OpenTune::ResamplingManager resampler;
        const auto raw = resampler.resample(source.getReadPointer(0), size_t{1}, 48000.0, 8000.0);
        expect(raw.size() == 1,
               "note audition extreme-downsample resample did not keep one sample");
        audition.play(source, 48000.0, 8000.0, 0, 1);
        juce::AudioBuffer<float> output(1, 64);
        std::fill_n(output.getWritePointer(0), 64, 0.5f);
        audition.mixIntoBuffer(output, 64, 8000.0);
        expect(output.getSample(0, 0) == 0.5f + raw[0]
                   && output.getSample(0, 1) == 0.5f && output.getSample(0, 63) == 0.5f,
               "note audition extreme-downsample clip did not play exactly one sample");
        juce::AudioBuffer<float> after(1, 64);
        after.clear();
        audition.mixIntoBuffer(after, 64, 8000.0);
        expect(after.getMagnitude(0, 0, 64) == 0.0f,
               "note audition extreme-downsample clip was replayed");
    }

    // Rate mismatch or an invalid output rate stops and releases the clip; a
    // later block at the prepared rate must not resume it.
    {
        NoteAudition audition;
        constexpr double rate = 48000.0;
        juce::AudioBuffer<float> source(1, 4000);
        std::fill_n(source.getWritePointer(0), source.getNumSamples(), 0.25f);
        juce::AudioBuffer<float> block(1, 128);

        audition.play(source, rate, rate, 0, 4000);
        block.clear();
        audition.mixIntoBuffer(block, 128, rate);
        expect(block.getMagnitude(0, 0, 128) > 0.0f,
               "note audition prepared clip was not audible");
        block.clear();
        audition.mixIntoBuffer(block, 128, 44100.0);
        expect(block.getMagnitude(0, 0, 128) == 0.0f,
               "note audition played a clip at a mismatched rate");
        block.clear();
        audition.mixIntoBuffer(block, 128, rate);
        expect(block.getMagnitude(0, 0, 128) == 0.0f,
               "note audition resumed a clip after a rate mismatch");

        audition.play(source, rate, rate, 0, 4000);
        block.clear();
        audition.mixIntoBuffer(block, 128, rate);
        expect(block.getMagnitude(0, 0, 128) > 0.0f,
               "note audition restarted clip was not audible");
        block.clear();
        audition.mixIntoBuffer(block, 128, 0.0);
        expect(block.getMagnitude(0, 0, 128) == 0.0f,
               "note audition played at an invalid output rate");
        block.clear();
        audition.mixIntoBuffer(block, 128, rate);
        expect(block.getMagnitude(0, 0, 128) == 0.0f,
               "note audition resumed a clip after an invalid rate");

        audition.play(source, rate, rate, 0, 4000);
        block.clear();
        audition.mixIntoBuffer(block, 128, 44100.0);
        expect(block.getMagnitude(0, 0, 128) == 0.0f,
               "note audition pending clip played at a mismatched rate");
        block.clear();
        audition.mixIntoBuffer(block, 128, rate);
        expect(block.getMagnitude(0, 0, 128) == 0.0f,
               "note audition pending clip resumed after a rate mismatch");
    }

    // Stop and replacement requests stay isolated by generation.
    {
        NoteAudition audition;
        constexpr double rate = 48000.0;
        juce::AudioBuffer<float> first(1, 2000);
        std::fill_n(first.getWritePointer(0), first.getNumSamples(), 0.25f);
        juce::AudioBuffer<float> second(1, 2000);
        std::fill_n(second.getWritePointer(0), second.getNumSamples(), 0.5f);
        juce::AudioBuffer<float> output(1, 512);

        audition.play(first, rate, rate, 0, 2000);
        output.clear();
        audition.mixIntoBuffer(output, 512, rate);
        expect(output.getSample(0, 300) == 0.25f,
               "note audition first request was not audible");

        audition.stop();
        output.clear();
        audition.mixIntoBuffer(output, 512, rate);
        expect(output.getMagnitude(0, 0, 512) == 0.0f,
               "note audition stop left the clip audible");

        audition.play(second, rate, rate, 0, 2000);
        output.clear();
        audition.mixIntoBuffer(output, 512, rate);
        expect(output.getSample(0, 300) == 0.5f,
               "note audition request after stop was not audible");

        audition.play(first, rate, rate, 0, 2000);
        output.clear();
        audition.mixIntoBuffer(output, 300, rate);
        expect(output.getSample(0, 250) == 0.25f,
               "note audition replacement setup failed");
        audition.play(second, rate, rate, 0, 2000);
        output.clear();
        audition.mixIntoBuffer(output, 512, rate);
        expect(output.getSample(0, 250) == 0.5f && output.getSample(0, 300) == 0.5f,
               "note audition new request did not replace the playing clip");

        audition.play(first, rate, rate, 0, 2000);
        audition.play(second, rate, rate, 0, 2000);
        output.clear();
        audition.mixIntoBuffer(output, 512, rate);
        expect(output.getSample(0, 300) == 0.5f,
               "note audition stale pending request was mixed");

        audition.stop();
        audition.play(first, rate, rate, 0, 2000);
        output.clear();
        audition.mixIntoBuffer(output, 512, rate);
        expect(output.getSample(0, 300) == 0.25f,
               "note audition request after stop was silenced by the stop generation");
    }
}
} // namespace

int main()
{
    runNoteAuditionTests();
    runSharedSrcCancellationContract();
    runResampleOracleContract();

    auto source = makeSineSource(8000);

    // A positive origin shifts frames later. Zero-origin lookup skips frame 9,
    // the most recent frame at the requested start.
    const auto positive = render(source, 0.0049, 9, 0.10, 0.14);
    expect(!positive.empty(), "positive origin includes boundary frame 9");
    // The snippet is expressed at the output rate; the requested rate is the
    // only rate contract, so the length follows the output-rate projection.
    const auto upsampled = render(source, 0.0049, 9, 0.10, 0.14, 160, kSampleRate, 32000.0);
    expect(!upsampled.empty()
               && static_cast<int64_t>(upsampled.size())
                      == OpenTune::TimeCoordinate::sampleRateProject(
                             static_cast<int64_t>(positive.size()), kSampleRate, 32000.0),
           "cross-rate preview length follows the output-rate projection");

    // A negative origin shifts frames earlier. Zero-origin lookup includes an
    // extra frame before the start and mistakes its voicing for in-range F0.
    expect(render(source, -0.0049, 10, 0.106, 0.14).empty(),
           "negative origin excludes out-of-range frame 10");

    expect(!render(source, 0.0049, 14, 0.10, 0.135).empty(),
           "extended preview includes frame 14");
    expect(!render(source, 0, 10, 0.10, 0.14).empty(),
           "zero origin includes frame 10 at the start");
    expect(render(source, 0, 10, 0.10, 0.14, 0).empty(), "zero F0 hop returns empty");
    expect(render(source, 0, 10, 0.10, 0.14, 160, 0).empty(), "zero F0 rate returns empty");

    // End the source at 0.135 s so the minimum preview length cannot extend
    // the shift window. Frame 14 is covered only by the extra end frame.
    source.setSize(1, 2160, true);
    expect(!render(source, 0.0049, 14, 0.10, 0.135).empty(),
           "source-clamped preview includes the extra end frame 14");

    // The F0 track spans [0, 64 × 10 ms) = 0.64 s. A start at the track end
    // has no covering frame; the last frame must not stand in for it.
    const auto longSource = makeSineSource(16000);
    expect(render(longSource, 0, 63, 0.64, 0.70).empty(),
           "start past the F0 track end has no covering frame");

    // Returned preview PCM is already at the target output rate; no callback-time
    // conversion is needed.
    {
        constexpr double sourceRate = 44100.0;
        constexpr double outputRate = 48000.0;
        juce::AudioBuffer<float> previewSource(1, 44100);
        for (int i = 0; i < previewSource.getNumSamples(); ++i) {
            const double phase = juce::MathConstants<double>::twoPi * 200.0 * i / sourceRate;
            previewSource.setSample(0, i, static_cast<float>(0.3 * std::sin(phase)));
        }
        std::array<float, 100> f0{};
        f0[5] = 200.0f;
        const auto preview = OpenTune::renderNotePitchPreview(
            previewSource, sourceRate, 0.0, 1.0, 300.0f, outputRate,
            f0.data(), static_cast<int>(f0.size()), 441, sourceRate, 0.0);
        const auto expectedSamples = static_cast<size_t>(
            OpenTune::TimeCoordinate::sampleRateProject(44100, sourceRate, outputRate));
        expect(preview.size() == expectedSamples,
               "target-rate preview PCM length must equal projected output samples");
        expect(!preview.empty()
                   && std::any_of(preview.begin(), preview.end(),
                                  [](float sample) { return sample != 0.0f; }),
               "target-rate preview PCM must contain non-zero samples");
    }

    using Probe = OpenTune::AuditionRealtimeTestAccess;
    for (const bool playing : {false, true}) {
        Probe{}.firstBlock(playing);
        Probe{}.latestWins(playing);
    }
    Probe{}.fadeBoundary(96000.0, 960);
    Probe{}.fadeBoundary(192000.0, 1920);
    Probe{}.localBlocks();
    Probe{}.localRateChange();
    Probe{}.localPreparedSampleRateRule();
    Probe{}.stopRestart();
    Probe{}.abandonedGrants();
    Probe{}.leaseHandoff();
    Probe{}.rateChangeWithdrawsPendingPublication();
    Probe{}.rateChangeKeepsVoiceSlot();
    for (const bool switchRoute : {false, true}) {
        Probe{}.revokeDuringClaim(switchRoute, false);
        Probe{}.revokeDuringClaim(switchRoute, true);
    }
    Probe{}.lateRelease();
    Probe{}.latePublication();

    std::printf("NotePitchAuditionTests: %d failures\n", g_failures);
    return g_failures;
}
