#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#endif

#include "NotePitchAudition.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <utility>

#include "CDSPResampler.h"
#include "../DSP/PhaseVocoderPitchShifter.h"
#include "../Utils/TimeCoordinate.h"

namespace OpenTune {
namespace {

constexpr float kPreviewGain = 0.7f;
constexpr double kMinPreviewSeconds = 0.3;
constexpr double kFadeSeconds = 0.01;
constexpr int kResampleInputBlockSamples = 4096;

std::vector<float> resampleMono(const float* input, size_t inputLength,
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
        TimeCoordinate::sampleRateProject(static_cast<int64_t>(inputLength),
                                          static_cast<double>(inputSR),
                                          static_cast<double>(targetSR)),
        static_cast<int64_t>(std::numeric_limits<int>::max())));
    if (outputLength <= 0)
        outputLength = 1;

    r8b::CDSPResampler24 resampler(
        static_cast<double>(inputSR), static_cast<double>(targetSR),
        kResampleInputBlockSamples);
    std::vector<double> inputBlock(static_cast<size_t>(kResampleInputBlockSamples));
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
            : kResampleInputBlockSamples;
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

} // namespace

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
    const std::atomic<bool>* stopRequested)
{
    NotePitchPreview preview;
    const auto cancelled = [stopRequested]() {
        return stopRequested != nullptr
            && stopRequested->load(std::memory_order_relaxed);
    };

    if (cancelled())
        return preview;
    if (targetHz <= 0.0f)
        return preview;
    if (outputSampleRate <= 0.0 || sourceSampleRate <= 0.0)
        return preview;
    if (!(endSeconds > startSeconds) || startSeconds < 0.0)
        return preview;
    if (source.getNumSamples() <= 0)
        return preview;
    if (originalF0 == nullptr || numOriginalF0Frames <= 0
        || originalF0HopSize <= 0 || !(originalF0SampleRate > 0.0))
        return preview;

    const int64_t sourceNumSamples = source.getNumSamples();
    const double sourceDuration = TimeCoordinate::samplesToSeconds(
        sourceNumSamples, sourceSampleRate);

    // Preview length: max(note duration, 0.3s), no upper cap, clamped to source.
    double previewStart = std::max(0.0, startSeconds);
    double previewEnd = std::min(endSeconds, sourceDuration);
    previewEnd = std::max(previewEnd,
        std::min(previewStart + kMinPreviewSeconds, sourceDuration));
    if (!(previewEnd > previewStart))
        return preview;

    const int64_t startSample = TimeCoordinate::secondsToSamplesFloor(
        previewStart, sourceSampleRate);
    const int64_t endSample = std::min(
        TimeCoordinate::secondsToSamplesCeil(previewEnd, sourceSampleRate),
        sourceNumSamples);
    const int64_t outputCount = endSample - startSample;
    if (outputCount <= 0)
        return preview;

    // Target curve has the full source F0 length. Frames outside the preview
    // range copy originalF0 (neutral) so phase replay starts close to the
    // window; frames covering the actual start/end control the shifted range.
    std::vector<float> targetF0;
    targetF0.reserve(static_cast<size_t>(numOriginalF0Frames));
    for (int i = 0; i < numOriginalF0Frames; ++i)
    {
        if ((i & 0xFFF) == 0 && cancelled())
            return preview;
        targetF0.push_back(originalF0[static_cast<size_t>(i)]);
    }
    const double shiftStartSeconds = TimeCoordinate::samplesToSeconds(
        startSample, sourceSampleRate);
    const double shiftEndSeconds = TimeCoordinate::samplesToSeconds(
        endSample, sourceSampleRate);
    // F0 帧网格是 origin + k × step，帧归属判定走 TimeCoordinate 的索引谓词，
    // 与 F0Timeline::frameAtOrBefore / exclusiveFrameAt 是同一判据。夹取到
    // [0, numOriginalF0Frames]：起点越过 F0 轨道末端时窗口为空，末端多覆盖一帧。
    const double secondsPerF0Frame = TimeCoordinate::secondsPerFrameFor(
        originalF0HopSize, originalF0SampleRate);
    const int firstFrame = static_cast<int>(std::clamp<int64_t>(
        TimeCoordinate::stepIndexAtOrBefore(shiftStartSeconds, secondsPerF0Frame,
                                            originalF0OriginSeconds),
        0, numOriginalF0Frames));
    const int lastFrame = static_cast<int>(std::clamp<int64_t>(
        TimeCoordinate::stepIndexAtOrAfter(shiftEndSeconds, secondsPerF0Frame,
                                           originalF0OriginSeconds) + 1,
        0, numOriginalF0Frames));
    bool hasVoicedFrame = false;
    for (int i = firstFrame; i < lastFrame; ++i)
    {
        if (((i - firstFrame) & 0xFFF) == 0 && cancelled())
            return preview;
        if (originalF0[static_cast<size_t>(i)] > 0.0f)
        {
            targetF0[static_cast<size_t>(i)] = targetHz;
            hasVoicedFrame = true;
        }
        else
        {
            targetF0[static_cast<size_t>(i)] = 0.0f;
        }
    }
    if (!hasVoicedFrame)
        return preview; // Never play unshifted audio as a "preview".

    if (cancelled())
        return preview;

    PhaseVocoderPitchShifter shifter(sourceSampleRate);
    std::vector<float> shifted = shifter.render(
        source.getReadPointer(0),
        static_cast<int>(sourceNumSamples),
        static_cast<int>(startSample),
        static_cast<int>(outputCount),
        originalF0,
        targetF0.data(),
        numOriginalF0Frames,
        secondsPerF0Frame,
        originalF0OriginSeconds,
        stopRequested);
    if (shifted.size() != static_cast<size_t>(outputCount))
        return preview;

    if (cancelled())
        return preview;

    // Resample only the returned preview to the output rate.
    std::vector<float> output = (outputSampleRate == sourceSampleRate)
        ? std::move(shifted)
        : resampleMono(shifted.data(), shifted.size(),
            static_cast<int>(sourceSampleRate),
            static_cast<int>(outputSampleRate), stopRequested);
    if (output.empty() || cancelled())
        return preview;

    // Fixed gain + 10 ms half-cosine fade in/out. If the snippet is too short
    // for two fades, use half the length per fade.
    const int numSamples = static_cast<int>(output.size());
    const int fadeSamples = static_cast<int>(
        TimeCoordinate::secondsToSamplesExact(kFadeSeconds, outputSampleRate));
    const int halfFade = numSamples / 2;
    const int fadeLen = std::max(1, std::min(fadeSamples, halfFade));
    for (int i = 0; i < numSamples; ++i) {
        if ((i & 0xFFF) == 0 && cancelled())
            return preview;
        float env = 1.0f;
        if (i < fadeLen) {
            const double t = static_cast<double>(i) / fadeLen; // 0..1
            env = static_cast<float>(0.5 - 0.5 * std::cos(t * juce::MathConstants<double>::pi));
        } else if (i >= numSamples - fadeLen) {
            const double t = static_cast<double>(numSamples - 1 - i) / fadeLen;
            env = static_cast<float>(0.5 - 0.5 * std::cos(t * juce::MathConstants<double>::pi));
        }
        output[static_cast<size_t>(i)] *= kPreviewGain * env;
    }

    preview.mono = std::move(output);
    preview.sampleRate = outputSampleRate;
    return preview;
}

// ============================================================================
// NotePitchAudition
// ============================================================================

NotePitchAudition::NotePitchAudition() : juce::Thread("NotePitchAudition")
{
}

NotePitchAudition::~NotePitchAudition()
{
    shutdown();
}

uint64_t NotePitchAudition::requestLocal(PlaybackReadSource source, double startSeconds,
                                         double endSeconds, float targetHz, double outputSampleRate)
{
    std::lock_guard lock(controlMutex_);
    return requestLocked(localGrant_, kLocalRegionId,
                         {std::move(source), startSeconds, endSeconds, targetHz, outputSampleRate});
}

uint64_t NotePitchAudition::requestForRoute(std::atomic<uint64_t>& grantSlot, uint64_t regionId,
                                            PlaybackReadSource source, double startSeconds,
                                            double endSeconds, float targetHz,
                                            const std::atomic<double>& preparedSampleRate)
{
    std::lock_guard lock(controlMutex_);
    return requestLocked(grantSlot, regionId,
                         {std::move(source), startSeconds, endSeconds, targetHz,
                          preparedSampleRate.load(std::memory_order_acquire)});
}

uint64_t NotePitchAudition::requestLocked(std::atomic<uint64_t>& grantSlot, uint64_t regionId,
                                          Request&& request)
{
    if (closed_ || request.outputSampleRate <= 0.0)
        return 0;

    request.serial = ++serial_;
    const bool sameRoute = routeGeneration_ != 0 && activeGrant_ == &grantSlot
        && activeTarget_ == regionId && activeSampleRate_ == request.outputSampleRate;
    if (sameRoute) {
        cancelPendingLocked();
    } else {
        revokeLocked();
        routeGeneration_ = request.serial;
        activeGrant_ = &grantSlot;
        activeTarget_ = regionId;
        activeSampleRate_ = request.outputSampleRate;
        target_.store(regionId, std::memory_order_release);
        grantSlot.store(routeGeneration_, std::memory_order_release);
        phase_.store(2 * routeGeneration_, std::memory_order_release);
    }

    request.generation = routeGeneration_;
    pending_ = std::move(request);
    hasPending_ = true;
    if (!isThreadRunning())
        startThread(juce::Thread::Priority::low);
    wakeup_.signal();
    return serial_;
}

void NotePitchAudition::cancelPendingLocked()
{
    recycleReady(ready_.exchange(0, std::memory_order_acq_rel));
    stopRequested_.store(true, std::memory_order_release);
    pending_ = {};
    hasPending_ = false;
}

void NotePitchAudition::stopLocked()
{
    cancelPendingLocked();
    stopThrough_.store(serial_, std::memory_order_release);
}

void NotePitchAudition::stopSession(uint64_t sessionToken)
{
    std::lock_guard lock(controlMutex_);
    if (sessionToken != 0 && sessionToken == serial_ && routeGeneration_ != 0)
        stopLocked();
}

void NotePitchAudition::stopLocal()
{
    std::lock_guard lock(controlMutex_);
    if (routeGeneration_ != 0)
        stopLocked();
}

void NotePitchAudition::revokeLocked()
{
    phase_.store(0, std::memory_order_release);
    cancelPendingLocked();
    if (activeGrant_ != nullptr)
        activeGrant_->store(0, std::memory_order_release);
    routeGeneration_ = 0;
    activeTarget_ = 0;
    activeGrant_ = nullptr;
    activeSampleRate_ = 0.0;
}

void NotePitchAudition::updatePreparedSampleRate(std::atomic<uint64_t>& grantSlot,
                                                 std::atomic<double>& preparedSampleRate,
                                                 double sampleRate)
{
    std::lock_guard lock(controlMutex_);
    if (activeGrant_ == &grantSlot && (sampleRate <= 0.0 || sampleRate != activeSampleRate_))
        revokeLocked();
    preparedSampleRate.store(sampleRate, std::memory_order_release);
}

void NotePitchAudition::revokeRegion(uint64_t regionId)
{
    std::lock_guard lock(controlMutex_);
    if (routeGeneration_ != 0 && activeTarget_ == regionId)
        revokeLocked();
}

void NotePitchAudition::revokeAll()
{
    std::lock_guard lock(controlMutex_);
    revokeLocked();
}

void NotePitchAudition::close()
{
    std::lock_guard lock(controlMutex_);
    closed_ = true;
    revokeLocked();
}

void NotePitchAudition::shutdown()
{
    {
        std::lock_guard lock(controlMutex_);
        closed_ = true;
        revokeLocked();
        if (shutDown_)
            return;
        shutDown_ = true;
    }
    signalThreadShouldExit();
    wakeup_.signal();
    waitForThreadToExit(-1);
    reclaimReturnedSlots();
}

uint64_t NotePitchAudition::SuppressionView::suppressedRegion() const noexcept
{
    const auto a = phase.load(std::memory_order_acquire);
    if ((a & 1u) == 0)
        return 0;
    const auto region = target.load(std::memory_order_acquire);
    const auto b = phase.load(std::memory_order_acquire);
    return a == b ? region : 0;
}

void NotePitchAudition::Voice::fadeOut(double outputSampleRate) noexcept
{
    if (slotIndex < 0 || fadeRemaining >= 0)
        return;
    fadeTotal = std::max(1, static_cast<int>(
        TimeCoordinate::secondsToSamplesExact(kFadeSeconds, outputSampleRate)));
    fadeRemaining = fadeTotal;
}

bool NotePitchAudition::isActive() const noexcept
{
    for (const auto& voice : voices_) {
        if (voice.active())
            return true;
    }
    return false;
}

bool NotePitchAudition::LocalBlock::isActive() const noexcept
{
    return owner_ != nullptr && owner_->isActive();
}

bool NotePitchAudition::LocalBlock::isContentActive(const ContentKey& key) const noexcept
{
    if (owner_ == nullptr)
        return false;
    for (const auto& voice : owner_->voices_) {
        if (voice.active()
            && owner_->slots_[static_cast<size_t>(voice.slotIndex)].snippet.contentKey == key)
            return true;
    }
    return false;
}

int NotePitchAudition::claimBuildSlot() noexcept
{
    for (int i = 0; i < kNumSlots; ++i) {
        const auto state = slots_[static_cast<size_t>(i)].state.load(std::memory_order_acquire);
        if (state == SlotState::Free || state == SlotState::Returned)
            return i;
    }
    return -1;
}

void NotePitchAudition::recycleReady(uint64_t packed) noexcept
{
    if (packed == 0)
        return;
    auto& slot = slots_[static_cast<size_t>(unpackSlot(packed))];
    slot.snippet = {};
    slot.state.store(SlotState::Free, std::memory_order_release);
}

void NotePitchAudition::returnSlot(int slotIndex) noexcept
{
    slots_[static_cast<size_t>(slotIndex)].state.store(SlotState::Returned, std::memory_order_release);
}

void NotePitchAudition::releaseVoice(Voice& voice) noexcept
{
    if (voice.slotIndex >= 0)
        returnSlot(voice.slotIndex);
    voice = {};
}

void NotePitchAudition::reclaimReturnedSlots() noexcept
{
    for (auto& slot : slots_) {
        if (slot.state.load(std::memory_order_acquire) == SlotState::Returned) {
            slot.snippet = {};
            slot.state.store(SlotState::Free, std::memory_order_release);
        }
    }
}

void NotePitchAudition::run()
{
    while (!threadShouldExit()) {
        Request request;
        {
            std::lock_guard lock(controlMutex_);
            reclaimReturnedSlots();
            if (hasPending_) {
                request = std::move(pending_);
                pending_ = {};
                hasPending_ = false;
                stopRequested_.store(false, std::memory_order_release);
            }
        }
        if (request.serial == 0) {
            wakeup_.wait();
            continue;
        }

        const auto& source = request.source;
        if (!source.hasAudio() || source.contentSnapshot == nullptr
            || source.contentSnapshot->pitchCurve == nullptr)
            continue;

        const auto& curve = *source.contentSnapshot->pitchCurve;
        const auto& track = curve.getOriginalF0();
        auto preview = renderNotePitchPreview(
            *source.canonicalBuffer, source.canonicalSampleRate,
            request.startSeconds, request.endSeconds, request.targetHz, request.outputSampleRate,
            track.data(), static_cast<int>(track.size()),
            curve.getHopSize(), curve.getSampleRate(), curve.getOriginSeconds(), &stopRequested_);
        if (!preview.mono.empty())
            publish(request, std::move(preview));
    }
}

void NotePitchAudition::publish(const Request& request, NotePitchPreview preview)
{
    std::lock_guard lock(controlMutex_);
    if (closed_ || routeGeneration_ != request.generation || serial_ != request.serial
        || stopRequested_.load(std::memory_order_acquire))
        return;

    // Every new request withdrew the mailbox. At most two voices and one
    // in-flight audio claim can still own slots when this result is published.
    const int slotIndex = claimBuildSlot();
    jassert(slotIndex >= 0);
    auto& slot = slots_[static_cast<size_t>(slotIndex)];
    slot.snippet = {std::move(preview.mono), preview.sampleRate, request.source.contentKey};
    slot.generation = request.generation;
    slot.serial = request.serial;
    slot.state.store(SlotState::InUse, std::memory_order_release);
    ready_.store(packReady(request.generation, slotIndex), std::memory_order_release);
}

void NotePitchAudition::receiveReady(uint64_t grant, uint64_t stopThreshold,
                                      double outputSampleRate) noexcept
{
    auto packed = ready_.load(std::memory_order_acquire);
    if (packed == 0 || unpackGen(packed) != grant
        || !ready_.compare_exchange_strong(packed, 0, std::memory_order_acq_rel,
                                            std::memory_order_acquire))
        return;

    const int index = unpackSlot(packed);
    auto& slot = slots_[static_cast<size_t>(index)];
    if (slot.serial <= stopThreshold || slot.snippet.sampleRate != outputSampleRate) {
        returnSlot(index);
        return;
    }

    // The preview already has a 10 ms fade-in. Fade out the louder old voice.
    const auto priority = [](const Voice& voice) {
        return voice.slotIndex < 0 ? 0 : voice.fadeRemaining < 0 ? std::numeric_limits<int>::max() : voice.fadeRemaining;
    };
    const int incoming = priority(voices_[0]) <= priority(voices_[1]) ? 0 : 1;
    releaseVoice(voices_[incoming]);
    voices_[incoming] = {index, slot.generation, slot.serial};
    voices_[1 - incoming].fadeOut(outputSampleRate);
}

bool NotePitchAudition::prepareVoices(uint64_t grant, double outputSampleRate,
                                       bool hostIsPlaying) noexcept
{
    const auto phaseNow = phase_.load(std::memory_order_acquire);
    const auto current = phaseNow >> 1;
    for (auto& voice : voices_) {
        if (voice.generation != current)
            releaseVoice(voice);
    }
    if (current != grant || grant == 0)
        return false;

    const auto stopThreshold = stopThrough_.load(std::memory_order_acquire);
    for (auto& voice : voices_) {
        if (voice.slotIndex < 0)
            continue;
        if (slots_[static_cast<size_t>(voice.slotIndex)].snippet.sampleRate != outputSampleRate)
            releaseVoice(voice);
        else if (voice.serial <= stopThreshold)
            voice.fadeOut(outputSampleRate);
    }
    receiveReady(grant, stopThreshold, outputSampleRate);
#if defined(OPENTUNE_AUDITION_TEST_HOOKS)
    invokeTestHook(TestHookPoint::AfterReceiveReadyBeforePhaseCommit);
#endif

    const bool firstBlock = (phaseNow & 1u) == 0;
    if (firstBlock) {
        if (!isActive())
            return false;
        auto expected = 2 * grant;
        phase_.compare_exchange_strong(expected, expected + 1, std::memory_order_acq_rel,
                                       std::memory_order_acquire);
    }

    // A revoke can race a replacement claim even when suppression was already active.
    if (phase_.load(std::memory_order_acquire) != 2 * grant + 1) {
        for (auto& voice : voices_)
            releaseVoice(voice);
        return false;
    }
    // A playing host already rendered dry audio for the first block.
    return !firstBlock || !hostIsPlaying;
}

void NotePitchAudition::mixForGrant(uint64_t grant, juce::AudioBuffer<float>& output,
                                     int numSamples, double outputSampleRate,
                                     bool hostIsPlaying) noexcept
{
    if (grant == 0 || numSamples <= 0 || outputSampleRate <= 0.0)
        return;
    if ((phase_.load(std::memory_order_acquire) >> 1) != grant)
        return;
    if (mixing_.test_and_set(std::memory_order_acquire))
        return;
#if defined(OPENTUNE_AUDITION_TEST_HOOKS)
    invokeTestHook(TestHookPoint::AfterLeaseAcquired);
#endif
    if (prepareVoices(grant, outputSampleRate, hostIsPlaying))
        mixVoices(grant, output, numSamples);
#if defined(OPENTUNE_AUDITION_TEST_HOOKS)
    invokeTestHook(TestHookPoint::BeforeLeaseReleased);
#endif
    mixing_.clear(std::memory_order_release);
}

NotePitchAudition::LocalBlock NotePitchAudition::beginLocalBlock(double outputSampleRate) noexcept
{
    if (mixing_.test_and_set(std::memory_order_acquire))
        return {};
    prepareVoices(localGrant_.load(std::memory_order_acquire), outputSampleRate, false);
    return LocalBlock(*this);
}

NotePitchAudition::LocalBlock::LocalBlock(LocalBlock&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr))
{
}

NotePitchAudition::LocalBlock& NotePitchAudition::LocalBlock::operator=(LocalBlock&& other) noexcept
{
    release();
    owner_ = std::exchange(other.owner_, nullptr);
    return *this;
}

NotePitchAudition::LocalBlock::~LocalBlock() noexcept
{
    release();
}

void NotePitchAudition::LocalBlock::release() noexcept
{
    if (auto* owner = std::exchange(owner_, nullptr))
        owner->mixing_.clear(std::memory_order_release);
}

void NotePitchAudition::LocalBlock::mix(juce::AudioBuffer<float>& output, int numSamples,
                                       double outputSampleRate) noexcept
{
    if (owner_ == nullptr)
        return;

    const auto grant = owner_->localGrant_.load(std::memory_order_acquire);
    if (outputSampleRate > 0.0 && grant != 0
        && owner_->phase_.load(std::memory_order_acquire) == 2 * grant + 1)
        owner_->mixVoices(grant, output, numSamples);
    release();
}

void NotePitchAudition::mixVoices(uint64_t grant, juce::AudioBuffer<float>& output,
                                   int numSamples) noexcept
{
    for (auto& voice : voices_) {
        if (voice.slotIndex < 0)
            continue;
        const auto& mono = slots_[static_cast<size_t>(voice.slotIndex)].snippet.mono;
        const int totalSamples = static_cast<int>(mono.size());
        for (int i = 0; i < numSamples && voice.position < totalSamples; ++i) {
            float gain = 1.0f;
            if (voice.fadeRemaining >= 0) {
                if (voice.fadeRemaining == 0 || --voice.fadeRemaining == 0)
                    break;
                gain = static_cast<float>(voice.fadeRemaining) / static_cast<float>(voice.fadeTotal);
            }
            const float value = mono[static_cast<size_t>(voice.position++)] * gain;
            for (int ch = 0; ch < output.getNumChannels(); ++ch)
                output.addSample(ch, i, value);
        }
        if (voice.position >= totalSamples || voice.fadeRemaining == 0)
            releaseVoice(voice);
    }

    if (!isActive()) {
#if defined(OPENTUNE_AUDITION_TEST_HOOKS)
        invokeTestHook(TestHookPoint::BeforeFinalPhaseDemote);
#endif
        auto expected = 2 * grant + 1;
        phase_.compare_exchange_strong(expected, 2 * grant, std::memory_order_acq_rel,
                                        std::memory_order_acquire);
    }
}

} // namespace OpenTune
