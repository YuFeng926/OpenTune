#include "AudioSource.h"
#include "Utils/TimeCoordinate.h"

namespace OpenTune {

double AraSourceShape::durationSeconds() const noexcept
{
    return sourceSampleRate > 0.0
        ? TimeCoordinate::samplesToSeconds(numSamples, sourceSampleRate)
        : 0.0;
}

bool AraSourceShape::isValid() const noexcept
{
    return sourceSampleRate > 0.0 && numChannels > 0 && numSamples > 0;
}

void AudioSource::updateFrom(juce::ARAAudioSource* audioSource)
{
    identity_.audioSource = audioSource;
    identity_.persistentId = audioSource != nullptr
        ? juce::String(audioSource->getPersistentID())
        : juce::String();

    const auto previousShape = shape_;
    shape_ = {};
    if (audioSource != nullptr)
    {
        shape_.sourceSampleRate = audioSource->getSampleRate();
        shape_.numChannels = static_cast<int>(audioSource->getChannelCount());
        shape_.numSamples = static_cast<int64_t>(audioSource->getSampleCount());
    }
    if (!(shape_ == previousShape))
        nativePcm_ = nullptr;
}

bool AudioSource::matches(juce::ARAAudioSource* audioSource) const noexcept
{
    return identity_.audioSource == audioSource;
}

bool AudioSource::canReadSamples() const noexcept
{
    return readerLease_ != nullptr && shape_.isValid();
}

void AudioSource::createReaderLease()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    jassert(identity_.audioSource->isSampleAccessEnabled()
            && !identity_.audioSource->isDeactivatedForUndoHistory()
            && readerLease_ == nullptr);
    readerLease_ = std::make_unique<ARA::PlugIn::HostAudioReader>(identity_.audioSource);
    ++readerLeaseGeneration_;
}

void AudioSource::clearReaderLease() noexcept
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    readerLease_.reset();
    ++readerLeaseGeneration_;
}

std::shared_ptr<const juce::AudioBuffer<float>> AudioSource::getNativePcm() const noexcept
{
    if (nativePcm_ == nullptr
        || nativePcmContentVersion_ != contentVersion_
        || !(nativePcmShape_ == shape_))
        return nullptr;
    return nativePcm_;
}

void AudioSource::cacheNativePcm(std::shared_ptr<const juce::AudioBuffer<float>> pcm) noexcept
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    nativePcm_ = std::move(pcm);
    nativePcmShape_ = shape_;
    nativePcmContentVersion_ = contentVersion_;
}

} // namespace OpenTune
