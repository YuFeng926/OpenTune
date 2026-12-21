#include "PlaybackSourcePublisher.h"
#include "../DSP/ResamplingManager.h"
#include "../Inference/RenderCache.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include <atomic>
#include <memory>
#include <utility>

namespace OpenTune {

void PlaybackSourcePublisher::retainNativeLocked(const NativePcmSource& native)
{
    ++nativeSlots_.try_emplace(native).first->second.sourceRefs;
}

void PlaybackSourcePublisher::releaseNativeLocked(const NativePcmSource& native)
{
    const auto it = nativeSlots_.find(native);
    if (it == nativeSlots_.end()) return;
    if (--it->second.sourceRefs == 0)
        nativeSlots_.erase(it);
}

void PlaybackSourcePublisher::publish(ContentKey key, PlaybackReadSource source)
{
    source.contentKey = key;
    source.preparedDry = {};
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it != entries_.end()) {
        if (!(it->second.nativeSource == source.nativeSource)) {
            releaseNativeLocked(it->second.nativeSource);
            retainNativeLocked(source.nativeSource);
        }
        it->second = std::move(source);
        return;
    }
    retainNativeLocked(source.nativeSource);
    entries_.emplace(key, std::move(source));
}

bool PlaybackSourcePublisher::get(ContentKey key, PlaybackReadSource& out) const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) return false;
    out = it->second;
    return true;
}

bool PlaybackSourcePublisher::getForRate(ContentKey key, double targetSampleRate,
                                         PlaybackReadSource& out) const
{
    if (!(targetSampleRate > 0.0)) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) return false;

    PlaybackReadSource source = it->second;
    // Non-identity playback reads only Stage2 TimeStretchCache output.
    if (!source.contentSnapshot->timeGrid->isIdentity()) {
        source.preparedDry = {};
        out = std::move(source);
        return true;
    }
    const auto slotIt = nativeSlots_.find(source.nativeSource);
    jassert(slotIt != nativeSlots_.end());
    if (slotIt == nativeSlots_.end())
        return false;
    auto& byRate = slotIt->second.byRate;
    auto dryIt = byRate.find(targetSampleRate);
    if (dryIt == byRate.end())
        dryIt = byRate.emplace(targetSampleRate,
                               prepareDry(source.nativeSource, targetSampleRate)).first;
    source.preparedDry = dryIt->second;
    out = std::move(source);
    return true;
}

void PlaybackSourcePublisher::remove(ContentKey key)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) return;
    releaseNativeLocked(it->second.nativeSource);
    entries_.erase(it);
}

void PlaybackSourcePublisher::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
    nativeSlots_.clear();
}

PlaybackPreparedDry PlaybackSourcePublisher::prepareDry(const NativePcmSource& native, double targetSr)
{
    jassert(native.buffer != nullptr && native.sampleRate > 0.0 && targetSr > 0.0);
    PlaybackPreparedDry dry;
    dry.sampleRate = targetSr;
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
