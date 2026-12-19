#include "PlaybackSourcePublisher.h"
#include "../DSP/ResamplingManager.h"
#include "../Inference/RenderCache.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include <atomic>
#include <memory>
#include <utility>

namespace OpenTune {

void PlaybackSourcePublisher::setPlaybackSampleRate(double sr)
{
    if (sr <= 0.0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (sr == playbackSampleRate_)
        return;
    playbackSampleRate_ = sr;
    for (auto& entry : entries_)
        prepareSourceDryLocked(entry.second);
}

void PlaybackSourcePublisher::publish(ContentKey key, PlaybackReadSource source)
{
    source.contentKey = key;
    std::lock_guard<std::mutex> lock(mutex_);
    if (playbackSampleRate_ > 0.0)
        prepareSourceDryLocked(source);
    entries_.insert_or_assign(key, std::move(source));
}

bool PlaybackSourcePublisher::get(ContentKey key, PlaybackReadSource& out) const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) return false;
    out = it->second;
    return true;
}

void PlaybackSourcePublisher::remove(ContentKey key)
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.erase(key);
}

void PlaybackSourcePublisher::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

void PlaybackSourcePublisher::prepareSourceDryLocked(PlaybackReadSource& source) const
{
    // Non-identity playback reads only Stage2 TimeStretchCache output.
    if (!source.contentSnapshot->timeGrid->isIdentity()) {
        source.preparedDry = {};
        return;
    }
    const auto matches = [&](const PlaybackPreparedDry& dry) {
        return dry.buffer && dry.sampleRate == playbackSampleRate_
            && dry.nativeSource == source.nativeSource;
    };
    for (const auto& entry : entries_) {
        const auto& dry = entry.second.preparedDry;
        if (matches(dry)) {
            source.preparedDry = dry;
            return;
        }
    }
    if (!matches(source.preparedDry))
        source.preparedDry = prepareDry(source.nativeSource, playbackSampleRate_);
}

PlaybackPreparedDry PlaybackSourcePublisher::prepareDry(const NativePcmSource& native, double targetSr)
{
    jassert(native.buffer != nullptr && native.sampleRate > 0.0 && targetSr > 0.0);
    PlaybackPreparedDry dry;
    dry.sampleRate = targetSr;
    dry.nativeSource = native;
    if (targetSr == native.sampleRate) {
        dry.buffer = native.buffer;
        dry.firstPreparedSample = native.firstSourceSample;
        return dry;
    }

    dry.firstPreparedSample = PlaybackSampleGeometry::projectRenderBoundary(
        native.firstSourceSample, native.sampleRate, targetSr);
    const int64_t end = PlaybackSampleGeometry::projectRenderBoundary(
        native.firstSourceSample + native.buffer->getNumSamples(), native.sampleRate, targetSr);
    const int outputLength = static_cast<int>(end - dry.firstPreparedSample);
    const int channels = native.buffer->getNumChannels();
    auto* preparedBuf = new juce::AudioBuffer<float>(channels, outputLength);
    const size_t bytes = static_cast<size_t>(channels) * static_cast<size_t>(outputLength) * sizeof(float);
    if (bytes > 0)
        RenderCache::globalCacheCurrentBytes().fetch_add(bytes, std::memory_order_relaxed);
    dry.buffer.reset(preparedBuf, [bytes](const juce::AudioBuffer<float>* buffer) noexcept {
        delete buffer;
        if (bytes > 0)
            RenderCache::globalCacheCurrentBytes().fetch_sub(bytes, std::memory_order_relaxed);
    });
    if (outputLength <= 0)
        return dry;
    ResamplingManager resampler;
    for (int ch = 0; ch < channels; ++ch) {
        const auto resampled = resampler.resampleRange(
            native.buffer->getReadPointer(ch), native.buffer->getNumSamples(),
            native.sampleRate, targetSr, native.firstSourceSample,
            dry.firstPreparedSample, outputLength);
        preparedBuf->copyFrom(ch, 0, resampled.data(), outputLength);
    }
    return dry;
}

} // namespace OpenTune
