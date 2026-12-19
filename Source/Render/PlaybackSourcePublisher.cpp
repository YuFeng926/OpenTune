#include "PlaybackSourcePublisher.h"
#include "../DSP/ResamplingManager.h"
#include "../Inference/RenderCache.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include <atomic>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <utility>

namespace OpenTune {

namespace {

bool isIdentityReadSource(const PlaybackReadSource& source) noexcept
{
    return source.contentSnapshot != nullptr
        && source.contentSnapshot->timeGrid != nullptr
        && source.contentSnapshot->timeGrid->isIdentity();
}

struct NativeSourceKeyLess
{
    bool operator()(const NativePcmSource& lhs,
                    const NativePcmSource& rhs) const noexcept
    {
        if (lhs.buffer != rhs.buffer)
            return std::less<const juce::AudioBuffer<float>*>{}(
                lhs.buffer.get(), rhs.buffer.get());
        if (lhs.sampleRate != rhs.sampleRate)
            return lhs.sampleRate < rhs.sampleRate;
        if (lhs.firstSourceSample != rhs.firstSourceSample)
            return lhs.firstSourceSample < rhs.firstSourceSample;
        return lhs.audioRevision < rhs.audioRevision;
    }
};

} // namespace

PlaybackSourcePublisher::PlaybackSampleRateTransaction::PlaybackSampleRateTransaction(
    PlaybackSourcePublisher* owner,
    double targetSr,
    std::unique_lock<std::mutex>&& lock,
    std::vector<std::pair<ContentKey, PlaybackPreparedDry>>&& replacements)
    : owner_(owner),
      targetSr_(targetSr),
      lock_(std::move(lock)),
      replacements_(std::move(replacements))
{
}

void PlaybackSourcePublisher::PlaybackSampleRateTransaction::commit() noexcept
{
    if (owner_ == nullptr)
        return;

    for (auto& [key, dry] : replacements_) {
        const auto it = owner_->entries_.find(key);
        if (it != owner_->entries_.end())
            it->second.preparedDry = std::move(dry);
    }
    owner_->playbackSampleRate_ = targetSr_;
    owner_ = nullptr;
    lock_.unlock();
}

PlaybackSourcePublisher::PlaybackSampleRateTransaction
PlaybackSourcePublisher::beginPlaybackSampleRatePrepare(double targetSr)
{
    if (!(targetSr > 0.0) || !std::isfinite(targetSr))
        return {};

    std::unique_lock<std::mutex> lock(mutex_);

    const auto isUnchanged = [targetSr](const PlaybackReadSource& source,
                                        const PlaybackPreparedDry& existing,
                                        int64_t firstPreparedSample,
                                        int outputLength) {
        const int existingSamples =
            existing.buffer ? existing.buffer->getNumSamples() : 0;
        return existing.sampleRate == targetSr
            && existing.nativeSource == source.nativeSource
            && existing.firstPreparedSample == firstPreparedSample
            && existingSamples == outputLength
            && (outputLength == 0 || existing.buffer->getNumChannels() > 0);
    };

    // A same-rate, fully prepared pass must not allocate a native index. Check
    // readiness first, then index ready drys only when some identity entry
    // actually needs a new buffer.
    bool identityNeedsPrepare = false;
    bool needsDryClear = false;
    for (const auto& [key, source] : entries_) {
        juce::ignoreUnused(key);
        if (!isIdentityReadSource(source)) {
            if (source.preparedDry.buffer || source.preparedDry.sampleRate != 0.0)
                needsDryClear = true;
            continue;
        }

        int64_t firstPreparedSample = 0;
        int outputLength = 0;
        if (!projectDryGeometry(source.nativeSource, targetSr,
                                firstPreparedSample, outputLength))
            return {};
        if (!isUnchanged(source, source.preparedDry,
                         firstPreparedSample, outputLength))
            identityNeedsPrepare = true;
    }

    if (!identityNeedsPrepare && !needsDryClear) {
        return PlaybackSampleRateTransaction(
            this, targetSr, std::move(lock),
            std::vector<std::pair<ContentKey, PlaybackPreparedDry>>{});
    }

    std::vector<std::pair<ContentKey, PlaybackPreparedDry>> replacements;
    // One SRC per distinct native PCM extent in this transaction. Multiple
    // slices of the same immutable source share the target-rate buffer.
    std::map<NativePcmSource, PlaybackPreparedDry, NativeSourceKeyLess> dryByNative;

    if (identityNeedsPrepare) {
        // Index ready drys first so a candidate reuses any matching slice,
        // regardless of key order, before new candidate buffers are built.
        for (const auto& [key, source] : entries_) {
            juce::ignoreUnused(key);
            if (!isIdentityReadSource(source))
                continue;
            int64_t firstPreparedSample = 0;
            int outputLength = 0;
            if (!projectDryGeometry(source.nativeSource, targetSr,
                                    firstPreparedSample, outputLength))
                return {};
            if (outputLength > 0
                && isUnchanged(source, source.preparedDry,
                               firstPreparedSample, outputLength))
                dryByNative.emplace(source.nativeSource, source.preparedDry);
        }

        for (const auto& [key, source] : entries_) {
            if (!isIdentityReadSource(source))
                continue;
            int64_t firstPreparedSample = 0;
            int outputLength = 0;
            if (!projectDryGeometry(source.nativeSource, targetSr,
                                    firstPreparedSample, outputLength))
                return {};
            if (isUnchanged(source, source.preparedDry,
                            firstPreparedSample, outputLength))
                continue;

            if (outputLength > 0) {
                const auto shared = dryByNative.find(source.nativeSource);
                if (shared != dryByNative.end()) {
                    replacements.emplace_back(key, shared->second);
                    continue;
                }
            }

            PlaybackPreparedDry dry;
            if (!prepareDry(source.nativeSource, targetSr,
                            firstPreparedSample, outputLength, dry))
                return {};
            dry.firstPreparedSample = firstPreparedSample;
            if (outputLength > 0)
                dryByNative.emplace(source.nativeSource, dry);
            replacements.emplace_back(key, std::move(dry));
        }
    }

    if (needsDryClear) {
        for (const auto& [key, source] : entries_) {
            if (isIdentityReadSource(source))
                continue;
            if (source.preparedDry.buffer || source.preparedDry.sampleRate != 0.0)
                replacements.emplace_back(key, PlaybackPreparedDry{});
        }
    }

    return PlaybackSampleRateTransaction(this, targetSr, std::move(lock),
                                         std::move(replacements));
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
    if (!isIdentityReadSource(source)) {
        source.preparedDry = {};
        return;
    }
    const auto matches = [&](const PlaybackPreparedDry& dry) {
        return dry.buffer && dry.sampleRate == playbackSampleRate_
            && dry.nativeSource == source.nativeSource;
    };
    if (matches(source.preparedDry))
        return;
    for (const auto& entry : entries_) {
        const auto& dry = entry.second.preparedDry;
        if (matches(dry)) {
            source.preparedDry = dry;
            return;
        }
    }
    int64_t firstPreparedSample = 0;
    int outputLength = 0;
    PlaybackPreparedDry dry;
    if (projectDryGeometry(source.nativeSource, playbackSampleRate_,
                           firstPreparedSample, outputLength)
        && prepareDry(source.nativeSource, playbackSampleRate_,
                      firstPreparedSample, outputLength, dry))
        source.preparedDry = std::move(dry);
    else
        source.preparedDry = {};
}

bool PlaybackSourcePublisher::projectDryGeometry(const NativePcmSource& native,
                                                 double targetSr,
                                                 int64_t& firstPreparedSample,
                                                 int& outputLength) noexcept
{
    if (!(targetSr > 0.0) || !std::isfinite(targetSr))
        return false;
    firstPreparedSample = native.firstSourceSample;
    outputLength = 0;
    if (!native.buffer || native.buffer->getNumSamples() <= 0)
        return true;

    if (!(native.sampleRate > 0.0) || !std::isfinite(native.sampleRate)
        || native.buffer->getNumChannels() <= 0)
        return false;

    const int nativeSamples = native.buffer->getNumSamples();
    int64_t nativeEnd = 0;
    if (!PlaybackSampleGeometry::tryAddInt64(
            native.firstSourceSample, nativeSamples, nativeEnd))
        return false;

    if (targetSr == native.sampleRate) {
        firstPreparedSample = native.firstSourceSample;
        outputLength = nativeSamples;
        return true;
    }

    int64_t preparedEnd = 0;
    if (!PlaybackSampleGeometry::tryProjectRenderBoundary(
            native.firstSourceSample, native.sampleRate, targetSr, firstPreparedSample)
        || !PlaybackSampleGeometry::tryProjectRenderBoundary(
            nativeEnd, native.sampleRate, targetSr, preparedEnd)
        || preparedEnd < firstPreparedSample)
        return false;

    const uint64_t projectedLength =
        static_cast<uint64_t>(preparedEnd)
        - static_cast<uint64_t>(firstPreparedSample);
    if (projectedLength > static_cast<uint64_t>(std::numeric_limits<int>::max()))
        return false;
    outputLength = static_cast<int>(projectedLength);
    return true;
}

bool PlaybackSourcePublisher::prepareDry(const NativePcmSource& native,
                                         double targetSr,
                                         int64_t firstPreparedSample,
                                         int outputLength,
                                         PlaybackPreparedDry& out)
{
    out = {};
    if (!(targetSr > 0.0) || !std::isfinite(targetSr))
        return false;

    out.sampleRate = targetSr;
    out.nativeSource = native;
    out.firstPreparedSample = firstPreparedSample;
    if (outputLength <= 0)
        return true;

    if (targetSr == native.sampleRate) {
        out.buffer = native.buffer;
        return true;
    }

    const int channels = native.buffer->getNumChannels();
    auto* preparedBuf = new juce::AudioBuffer<float>(channels, outputLength);
    const size_t bytes = static_cast<size_t>(channels)
        * static_cast<size_t>(outputLength) * sizeof(float);
    if (bytes > 0)
        RenderCache::globalCacheCurrentBytes().fetch_add(bytes, std::memory_order_relaxed);
    out.buffer.reset(preparedBuf, [bytes](const juce::AudioBuffer<float>* buffer) noexcept {
        delete buffer;
        if (bytes > 0)
            RenderCache::globalCacheCurrentBytes().fetch_sub(bytes, std::memory_order_relaxed);
    });
    ResamplingManager resampler;
    for (int ch = 0; ch < channels; ++ch) {
        const auto resampled = resampler.resampleRange(
            native.buffer->getReadPointer(ch), native.buffer->getNumSamples(),
            native.sampleRate, targetSr, native.firstSourceSample,
            firstPreparedSample, outputLength);
        preparedBuf->copyFrom(ch, 0, resampled.data(), outputLength);
    }
    return true;
}

} // namespace OpenTune
