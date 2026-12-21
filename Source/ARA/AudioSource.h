#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include <cstdint>
#include <memory>

namespace OpenTune {

struct AraSourceIdentity
{
    juce::ARAAudioSource* audioSource{nullptr};
    juce::String persistentId;
};

struct AraSourceShape
{
    double sourceSampleRate{0.0};
    int numChannels{0};
    int64_t numSamples{0};

    double durationSeconds() const noexcept;
    bool isValid() const noexcept;
    bool operator==(const AraSourceShape& other) const noexcept
    {
        return sourceSampleRate == other.sourceSampleRate
            && numChannels == other.numChannels
            && numSamples == other.numSamples;
    }
};

class AudioSource
{
public:
    void updateFrom(juce::ARAAudioSource* audioSource);

    bool matches(juce::ARAAudioSource* audioSource) const noexcept;
    bool canReadSamples() const noexcept;

    // Message-thread only. The DC creates and clears the lease in ARA source management callbacks.
    // Lease transitions only advance readerLeaseGeneration_; contentVersion_ follows actual PCM changes.
    void createReaderLease();
    void clearReaderLease() noexcept;
    // Message thread only, for constructing a source read job. The reader is
    // used solely by the source worker while its lease exists; cancellation
    // fences the worker's read call before the lease is cleared.
    const ARA::PlugIn::HostAudioReader* getReaderLease() const noexcept { return readerLease_.get(); }

    // Full native PCM cache keyed by content version and source shape.
    // Message thread only; null when no cache matches the live source.
    std::shared_ptr<const juce::AudioBuffer<float>> getNativePcm() const noexcept;
    void cacheNativePcm(std::shared_ptr<const juce::AudioBuffer<float>> pcm) noexcept;

    const AraSourceIdentity& getIdentity() const noexcept { return identity_; }
    const AraSourceShape& getShape() const noexcept { return shape_; }
    juce::ARAAudioSource* getAraAudioSource() const noexcept { return identity_.audioSource; }

    // Actual PCM content version: only sample-content updates advance it. It is the F0
    // input stamp field and content audioRevision; permission/undo edges never touch it.
    uint64_t getContentVersion() const noexcept { return contentVersion_; }
    void incrementContentVersion() noexcept
    {
        ++contentVersion_;
        nativePcm_ = nullptr;
    }
    // Reader lease validity across asynchronous reads; never part of F0 stamps or audioRevision.
    uint64_t getReaderLeaseGeneration() const noexcept { return readerLeaseGeneration_; }

private:
    AraSourceIdentity identity_;
    AraSourceShape shape_;
    std::unique_ptr<ARA::PlugIn::HostAudioReader> readerLease_;
    std::shared_ptr<const juce::AudioBuffer<float>> nativePcm_;
    AraSourceShape nativePcmShape_;
    uint64_t nativePcmContentVersion_{0};
    uint64_t contentVersion_{0};
    uint64_t readerLeaseGeneration_{0};
};

} // namespace OpenTune
