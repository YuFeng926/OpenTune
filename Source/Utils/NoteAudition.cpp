#include "NoteAudition.h"

#include "../DSP/ResamplingManager.h"
#include "TimeCoordinate.h"

namespace OpenTune {

void NoteAudition::play(const juce::AudioBuffer<float>& source, double sourceSampleRate,
                        double outputSampleRate, int startSample, int numSamples)
{
    const int sourceLength = source.getNumSamples();
    const int sourceChannels = source.getNumChannels();
    if (sourceSampleRate <= 0.0 || outputSampleRate <= 0.0
        || sourceChannels <= 0 || sourceLength <= 0)
        return;

    startSample = juce::jlimit(0, sourceLength, startSample);
    numSamples = juce::jlimit(0, sourceLength - startSample, numSamples);
    numSamples = juce::jmin(
        numSamples, static_cast<int>(TimeCoordinate::secondsToSamples(kMaxDurationSeconds, sourceSampleRate)));
    if (numSamples <= 0)
        return;

    const uint64_t generation = controlGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    const int slotIndex = claimBuildSlot();
    jassert(slotIndex >= 0);
    if (slotIndex < 0)
        return;
    auto& slot = slots_[static_cast<size_t>(slotIndex)];
    auto& clip = slot.clip;

    // Prepare at the output sample rate on the message thread: downmix to mono,
    // convert the output rate, then apply 5 ms fades at that rate.
    clip.sampleRate = outputSampleRate;
    juce::AudioBuffer<float> mono(1, numSamples);
    mono.clear();
    const float channelGain = 1.0f / static_cast<float>(sourceChannels);
    for (int ch = 0; ch < sourceChannels; ++ch)
        mono.addFrom(0, 0, source, ch, startSample, numSamples, channelGain);

    if (sourceSampleRate != outputSampleRate) {
        ResamplingManager resampler;
        const auto resampled = resampler.resample(
            mono.getReadPointer(0), static_cast<size_t>(numSamples),
            sourceSampleRate, outputSampleRate);
        clip.mono.setSize(1, static_cast<int>(resampled.size()));
        clip.mono.copyFrom(0, 0, resampled.data(), static_cast<int>(resampled.size()));
    } else {
        clip.mono = std::move(mono);
    }

    const int clipLength = clip.mono.getNumSamples();
    const int fade = juce::jmin(
        clipLength / 2, static_cast<int>(TimeCoordinate::secondsToSamples(0.005, outputSampleRate)));
    if (fade > 0) {
        clip.mono.applyGainRamp(0, 0, fade, 0.0f, 1.0f);
        clip.mono.applyGainRamp(0, clipLength - fade, fade, 1.0f, 0.0f);
    }

    slot.generation = generation;

    for (auto& candidate : slots_) {
        uint8_t expected = static_cast<uint8_t>(SlotState::Pending);
        if (!candidate.state.compare_exchange_strong(
                expected, static_cast<uint8_t>(SlotState::Building),
                std::memory_order_acq_rel, std::memory_order_acquire))
            continue;
        candidate.clip = Clip{};
        candidate.state.store(static_cast<uint8_t>(SlotState::Free),
                              std::memory_order_release);
    }
    reclaimReturnedSlots();
    slot.state.store(static_cast<uint8_t>(SlotState::Pending), std::memory_order_release);
}

void NoteAudition::stop()
{
    const uint64_t generation = controlGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    stopGeneration_.store(generation, std::memory_order_release);

    for (auto& candidate : slots_) {
        uint8_t expected = static_cast<uint8_t>(SlotState::Pending);
        if (!candidate.state.compare_exchange_strong(
                expected, static_cast<uint8_t>(SlotState::Building),
                std::memory_order_acq_rel, std::memory_order_acquire))
            continue;
        candidate.clip = Clip{};
        candidate.state.store(static_cast<uint8_t>(SlotState::Free),
                              std::memory_order_release);
    }
    reclaimReturnedSlots();
}

int NoteAudition::claimBuildSlot() noexcept
{
    for (int i = 0; i < kSlotCount; ++i) {
        auto& state = slots_[static_cast<size_t>(i)].state;
        uint8_t expected = static_cast<uint8_t>(SlotState::Free);
        if (state.compare_exchange_strong(
                expected, static_cast<uint8_t>(SlotState::Building),
                std::memory_order_acq_rel, std::memory_order_acquire))
            return i;

        expected = static_cast<uint8_t>(SlotState::Returned);
        if (state.compare_exchange_strong(
                expected, static_cast<uint8_t>(SlotState::Building),
                std::memory_order_acq_rel, std::memory_order_acquire))
            return i;
    }

    for (int i = 0; i < kSlotCount; ++i) {
        auto& state = slots_[static_cast<size_t>(i)].state;
        uint8_t expected = static_cast<uint8_t>(SlotState::Pending);
        if (state.compare_exchange_strong(
                expected, static_cast<uint8_t>(SlotState::Building),
                std::memory_order_acq_rel, std::memory_order_acquire))
            return i;
    }

    return -1;
}

void NoteAudition::returnSlot(int slotIndex) noexcept
{
    slots_[static_cast<size_t>(slotIndex)].state.store(
        static_cast<uint8_t>(SlotState::Returned), std::memory_order_release);
}

void NoteAudition::reclaimReturnedSlots() noexcept
{
    for (auto& slot : slots_) {
        uint8_t expected = static_cast<uint8_t>(SlotState::Returned);
        if (!slot.state.compare_exchange_strong(
                expected, static_cast<uint8_t>(SlotState::Building),
                std::memory_order_acq_rel, std::memory_order_acquire))
            continue;
        slot.clip = Clip{};
        slot.state.store(static_cast<uint8_t>(SlotState::Free),
                         std::memory_order_release);
    }
}

void NoteAudition::mixIntoBuffer(juce::AudioBuffer<float>& output, int numSamples, double outputSampleRate)
{
    const uint64_t generation = controlGeneration_.load(std::memory_order_acquire);
    const uint64_t stopGeneration = stopGeneration_.load(std::memory_order_acquire);

    if (stopGeneration > appliedStopGeneration_ && stopGeneration == generation) {
        if (playingSlot_ >= 0)
            returnSlot(playingSlot_);
        playingSlot_ = -1;
        position_ = 0;
        appliedStopGeneration_ = stopGeneration;
    }

    int incomingSlot = -1;
    for (int i = 0; i < kSlotCount; ++i) {
        auto& slot = slots_[static_cast<size_t>(i)];
        uint8_t expected = static_cast<uint8_t>(SlotState::Pending);
        if (!slot.state.compare_exchange_strong(
                expected, static_cast<uint8_t>(SlotState::Playing),
                std::memory_order_acq_rel, std::memory_order_acquire))
            continue;

        if (slot.generation < generation) {
            returnSlot(i);
            continue;
        }
        if (slot.generation > generation) {
            slot.state.store(static_cast<uint8_t>(SlotState::Pending), std::memory_order_release);
            continue;
        }

        if (stopGeneration == generation && stopGeneration > appliedStopGeneration_) {
            returnSlot(i);
            continue;
        }
        if (incomingSlot < 0) {
            incomingSlot = i;
        } else {
            returnSlot(i);
        }
    }

    if (incomingSlot >= 0) {
        if (playingSlot_ >= 0)
            returnSlot(playingSlot_);
        playingSlot_ = incomingSlot;
        position_ = 0;
    }

    if (playingSlot_ < 0)
        return;

    const auto& clip = slots_[static_cast<size_t>(playingSlot_)].clip;
    if (clip.sampleRate != outputSampleRate) {
        returnSlot(playingSlot_);
        playingSlot_ = -1;
        position_ = 0;
        return;
    }

    const int clipLength = clip.mono.getNumSamples();
    if (position_ >= clipLength) {
        returnSlot(playingSlot_);
        playingSlot_ = -1;
        position_ = 0;
        return;
    }

    const int outChannels = output.getNumChannels();
    const int samplesToCopy = juce::jmin(numSamples, output.getNumSamples(), clipLength - position_);
    if (samplesToCopy > 0) {
        for (int ch = 0; ch < outChannels; ++ch)
            output.addFrom(ch, 0, clip.mono, 0, position_, samplesToCopy);
        position_ += samplesToCopy;
    }

    if (position_ >= clipLength) {
        returnSlot(playingSlot_);
        playingSlot_ = -1;
        position_ = 0;
    }
}

} // namespace OpenTune
