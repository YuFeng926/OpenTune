#include "TimeStretchCache.h"
#include "RenderCache.h"
#include "../DSP/ResamplingManager.h"
#include "../Utils/PlaybackSampleGeometry.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace OpenTune {

namespace {

std::shared_ptr<const std::vector<float>> makeTrackedPcm(std::vector<float>&& audio)
{
    auto* pcm = new std::vector<float>(std::move(audio));
    const size_t bytes = pcm->size() * sizeof(float);
    RenderCache::globalCacheCurrentBytes().fetch_add(bytes, std::memory_order_relaxed);

    return std::shared_ptr<const std::vector<float>>(
        pcm, [bytes](const std::vector<float>* value) {
            delete value;
            RenderCache::globalCacheCurrentBytes().fetch_sub(bytes, std::memory_order_relaxed);
        });
}

} // namespace

TimeStretchCache::TimeStretchCache() = default;
TimeStretchCache::~TimeStretchCache() { clear(); }

// Computes the target-grid length represented by one immutable entry.
// Returns false only when the geometry is invalid or not representable.
// Empty coverage (zero output samples) is a valid unready result.
static bool projectPreparedOutputLength(const TimeStretchCache::Entry& entry,
                                 double targetSr,
                                 int64_t& preparedBegin,
                                 int64_t& outputLength)
{
    if (!entry.canonicalAudio) return false;
    if (entry.canonicalAudio->size()
        > static_cast<size_t>(std::numeric_limits<int64_t>::max()))
        return false;

    const int64_t canonicalLength = static_cast<int64_t>(entry.canonicalAudio->size());
    const int64_t canonicalStart = entry.firstCanonicalOutputSample;
    if (canonicalStart > 0
        && canonicalLength > std::numeric_limits<int64_t>::max() - canonicalStart)
        return false;
    const int64_t canonicalEnd = canonicalStart + canonicalLength;

    // Same-rate preparation is the canonical PCM itself. Keep the integer
    // endpoint as the output address; only a rate change needs the binary64
    // boundary projection, which cannot represent every int64 endpoint.
    if (entry.sampleRate == targetSr) {
        preparedBegin = canonicalStart;
        outputLength = canonicalLength;
        return true;
    }

    int64_t preparedEnd = 0;
    if (!PlaybackSampleGeometry::tryProjectRenderBoundary(
            canonicalStart, entry.sampleRate, targetSr, preparedBegin)
        || !PlaybackSampleGeometry::tryProjectRenderBoundary(
            canonicalEnd, entry.sampleRate, targetSr, preparedEnd)
        || preparedEnd < preparedBegin)
        return false;

    const uint64_t projectedSpan =
        static_cast<uint64_t>(preparedEnd) - static_cast<uint64_t>(preparedBegin);
    if (projectedSpan > static_cast<uint64_t>(std::numeric_limits<int>::max()))
        return false;
    outputLength = static_cast<int64_t>(projectedSpan);
    return true;
}

// Rebuilds one entry's prepared PCM from the complete Stage2 output with the
// shared range SRC contract and the explicit output-domain origin.
bool TimeStretchCache::prepareEntry(Entry& entry, double targetSr)
{
    entry.preparedAudio.reset();
    entry.preparedSampleRate = 0.0;
    entry.firstPreparedOutputSample = entry.firstCanonicalOutputSample;
    if (!(targetSr > 0.0) || !std::isfinite(targetSr))
        return false;

    int64_t preparedBegin = 0;
    int64_t outputLength = 0;
    if (!projectPreparedOutputLength(entry, targetSr, preparedBegin, outputLength))
        return false;

    if (targetSr == entry.sampleRate) {
        entry.preparedAudio = entry.canonicalAudio;
        entry.preparedSampleRate = targetSr;
        return true;
    }
    if (outputLength == 0)
        return true;

    entry.preparedAudio = makeTrackedPcm(preparedResampler_.resampleRange(
        entry.canonicalAudio->data(), entry.canonicalAudio->size(),
        entry.sampleRate, targetSr,
        entry.firstCanonicalOutputSample, preparedBegin,
        static_cast<int>(outputLength)));
    entry.preparedSampleRate = targetSr;
    entry.firstPreparedOutputSample = preparedBegin;
    return true;
}

uint32_t TimeStretchCache::beginBuild(ContentKey key)
{
    if (!key.isValid()) return 0;

    std::lock_guard<std::mutex> lg(mutex_);
    readerMap_.collect();
    const uint32_t generation = ++nextBuildGeneration_;
    buildGenerationByKey_[key] = generation;
    return generation;
}

bool TimeStretchCache::store(ContentKey key,
                              std::vector<float> audio,
                              uint64_t contentRevision,
                              uint64_t timeGridRevision,
                              double sampleRate,
                              uint32_t buildGeneration,
                              int64_t firstCanonicalOutputSample)
{
    if (!key.isValid() || !(sampleRate > 0.0) || !std::isfinite(sampleRate))
        return false;

    std::lock_guard<std::mutex> lg(mutex_);
    readerMap_.collect();

    auto genIt = buildGenerationByKey_.find(key);
    if (genIt == buildGenerationByKey_.end() || genIt->second != buildGeneration)
        return false;

    auto entry = std::make_shared<Entry>();
    entry->canonicalAudio = makeTrackedPcm(std::move(audio));
    entry->contentRevision = contentRevision;
    entry->timeGridRevision = timeGridRevision;
    entry->sampleRate = sampleRate;
    entry->firstCanonicalOutputSample = firstCanonicalOutputSample;
    entry->published = true;
    if (!prepareEntry(*entry, targetSampleRate_))
        return false;

    entries_[key] = std::move(entry);
    publishReaderMapLocked();
    return true;
}

void TimeStretchCache::publishReaderMapLocked()
{
    readerMap_.publish(std::make_shared<const ReaderMap>(entries_));
    readerMap_.collect();
}

// ============================================================================
// Playback rate preparation — Stage2 writes stay out until commit or discard
// ============================================================================

TimeStretchCache::PlaybackRateTransaction::PlaybackRateTransaction(
    TimeStretchCache* owner,
    double targetSr,
    std::unique_lock<std::mutex>&& lock,
    std::map<ContentKey, std::shared_ptr<const Entry>>&& nextEntries,
    std::shared_ptr<const std::map<ContentKey, std::shared_ptr<const Entry>>>&&
        nextReaderMap)
    : owner_(owner),
      targetSr_(targetSr),
      lock_(std::move(lock)),
      nextEntries_(std::move(nextEntries)),
      nextReaderMap_(std::move(nextReaderMap))
{
}

TimeStretchCache::PlaybackRateTransaction TimeStretchCache::beginPlaybackSampleRatePrepare(
    double targetSr)
{
    if (!(targetSr > 0.0) || !std::isfinite(targetSr))
        return {};

    std::unique_lock<std::mutex> lock(mutex_);
    const bool targetChanged = targetSr != targetSampleRate_;
    std::vector<std::pair<ContentKey, std::shared_ptr<const Entry>>> replacements;

    for (const auto& [key, entry] : entries_) {
        if (!entry || !entry->published || !entry->canonicalAudio
            || entry->canonicalAudio->empty() || entry->sampleRate <= 0.0)
            continue;

        if (!targetChanged && entry->preparedSampleRate == targetSr
            && entry->preparedAudio && !entry->preparedAudio->empty())
            continue;

        auto candidate = std::make_shared<Entry>();
        candidate->canonicalAudio = entry->canonicalAudio;
        candidate->contentRevision = entry->contentRevision;
        candidate->timeGridRevision = entry->timeGridRevision;
        candidate->sampleRate = entry->sampleRate;
        candidate->firstCanonicalOutputSample = entry->firstCanonicalOutputSample;
        candidate->published = true;
        if (!prepareEntry(*candidate, targetSr))
            return {};

        if (!targetChanged && (!candidate->preparedAudio
                               || candidate->preparedAudio->empty()))
            continue;

        replacements.emplace_back(key, std::move(candidate));
    }

    if (replacements.empty())
        return PlaybackRateTransaction(this, targetSr, std::move(lock), {}, {});

    std::map<ContentKey, std::shared_ptr<const Entry>> nextEntries = entries_;
    for (auto& [key, entry] : replacements)
        nextEntries[key] = std::move(entry);
    auto nextReaderMap = std::make_shared<
        const std::map<ContentKey, std::shared_ptr<const Entry>>>(
        nextEntries);
    readerMap_.ensureFreeSlots(1);

    return PlaybackRateTransaction(this, targetSr, std::move(lock),
                                   std::move(nextEntries),
                                   std::move(nextReaderMap));
}

void TimeStretchCache::PlaybackRateTransaction::commit() noexcept
{
    if (owner_ == nullptr)
        return;

    owner_->targetSampleRate_ = targetSr_;
    if (nextReaderMap_) {
        owner_->entries_.swap(nextEntries_);
        owner_->readerMap_.publishNoReclaim(std::move(nextReaderMap_));
        owner_->readerMap_.collect();
    }

    owner_ = nullptr;
    lock_.unlock();
}

// ============================================================================
// sliceForOutputRange — 音频线程只读 prepared audio（无 canonical fallback）
// 版本 key = contentRevision + timeGridRevision
// ============================================================================

int TimeStretchCache::sliceForOutputRange(ContentKey key,
                                           uint64_t contentRevision,
                                           uint64_t timeGridRevision,
                                           int64_t readStartSample,
                                           juce::AudioBuffer<float>& destination,
                                           int destinationStartSample,
                                           int numSamples,
                                           double targetSampleRate) const
{
    if (numSamples <= 0 || targetSampleRate <= 0.0) return 0;
    if (destinationStartSample < 0) return 0;
    const int destinationChannels = destination.getNumChannels();
    const int destinationSamples  = destination.getNumSamples();
    if (destinationChannels <= 0 || destinationSamples <= 0) return 0;
    if (destinationStartSample >= destinationSamples) return 0;

    const int writableSamples = std::min(numSamples, destinationSamples - destinationStartSample);
    if (writableSamples <= 0) return 0;

    auto snap = readerMap_.read();
    if (!snap) return 0;
    const Entry* preparedEntry = findPreparedEntry(
        *snap, key, contentRevision, timeGridRevision, targetSampleRate);
    if (preparedEntry == nullptr) return 0;

    const auto& e = *preparedEntry;

    // Integer intersection on the explicit playback grid: a negative read start
    // keeps its valid suffix, and the leading clipped offset places the copied
    // PCM at its correct destination position.
    const auto span = PlaybackSampleGeometry::intersect(
        { readStartSample, readStartSample + writableSamples },
        { e.firstPreparedOutputSample,
          e.firstPreparedOutputSample
              + static_cast<int64_t>(e.preparedAudio->size()) });
    if (span.empty()) return 0;

    const int leading = static_cast<int>(span.begin - readStartSample);
    const int copied = static_cast<int>(span.end - span.begin);
    const int sourceOffset = static_cast<int>(span.begin - e.firstPreparedOutputSample);
    if (copied <= 0 || sourceOffset < 0) return 0;

    destination.clear(destinationStartSample, writableSamples);
    const float* source = e.preparedAudio->data() + sourceOffset;
    for (int ch = 0; ch < destinationChannels; ++ch) {
        destination.copyFrom(ch, destinationStartSample + leading, source, copied);
    }

    // Returned extent includes the clipped leading zero prefix.
    return leading + copied;
}

int TimeStretchCache::sliceCanonicalForOutputRange(ContentKey key,
                                                    uint64_t contentRevision,
                                                    uint64_t timeGridRevision,
                                                    int64_t readStartSample,
                                                    juce::AudioBuffer<float>& destination,
                                                    int destinationStartSample,
                                                    int numSamples) const
{
    if (numSamples <= 0 || destinationStartSample < 0)
        return 0;

    const int destinationChannels = destination.getNumChannels();
    const int destinationSamples = destination.getNumSamples();
    if (destinationChannels <= 0 || destinationSamples <= 0
        || destinationStartSample >= destinationSamples)
        return 0;

    const int writableSamples = std::min(numSamples, destinationSamples - destinationStartSample);
    if (writableSamples <= 0)
        return 0;

    auto snap = readerMap_.read();
    if (!snap)
        return 0;
    const auto it = snap->find(key);
    if (it == snap->end() || !it->second || !it->second->published)
        return 0;

    const auto& entry = *it->second;
    if (entry.contentRevision != contentRevision
        || entry.timeGridRevision != timeGridRevision
        || !entry.canonicalAudio || entry.canonicalAudio->empty())
        return 0;

    // Same integer intersection on the TimeGrid local canonical output grid.
    const auto span = PlaybackSampleGeometry::intersect(
        { readStartSample, readStartSample + writableSamples },
        { entry.firstCanonicalOutputSample,
          entry.firstCanonicalOutputSample
              + static_cast<int64_t>(entry.canonicalAudio->size()) });
    if (span.empty())
        return 0;

    const int leading = static_cast<int>(span.begin - readStartSample);
    const int copied = static_cast<int>(span.end - span.begin);
    const int sourceOffset = static_cast<int>(span.begin - entry.firstCanonicalOutputSample);
    if (copied <= 0 || sourceOffset < 0)
        return 0;

    destination.clear(destinationStartSample, writableSamples);
    const float* source = entry.canonicalAudio->data() + sourceOffset;
    for (int channel = 0; channel < destinationChannels; ++channel)
        destination.copyFrom(channel, destinationStartSample + leading, source, copied);

    // Returned extent includes the clipped leading zero prefix.
    return leading + copied;
}

const TimeStretchCache::Entry* TimeStretchCache::findPreparedEntry(
    const ReaderMap& entries,
    ContentKey key,
    uint64_t contentRevision,
    uint64_t timeGridRevision,
    double targetSampleRate) noexcept
{
    if (!(targetSampleRate > 0.0))
        return nullptr;

    const auto it = entries.find(key);
    if (it == entries.end() || !it->second || !it->second->published)
        return nullptr;

    const Entry& entry = *it->second;
    if (!entry.preparedAudio || entry.preparedAudio->empty())
        return nullptr;
    if (entry.contentRevision != contentRevision
        || entry.timeGridRevision != timeGridRevision)
        return nullptr;
    if (entry.preparedSampleRate != targetSampleRate)
        return nullptr;

    return &entry;
}

bool TimeStretchCache::isPreparedForPlayback(ContentKey key,
                                              uint64_t contentRevision,
                                              uint64_t timeGridRevision,
                                              double targetSampleRate) const noexcept
{
    const auto snap = readerMap_.read();
    if (!snap)
        return false;
    return findPreparedEntry(*snap, key, contentRevision, timeGridRevision, targetSampleRate)
        != nullptr;
}

void TimeStretchCache::invalidate(ContentKey key)
{
    std::lock_guard<std::mutex> lg(mutex_);
    readerMap_.collect();
    auto it = entries_.find(key);
    if (it != entries_.end() && it->second != nullptr)
        it->second = std::make_shared<Entry>();
    buildGenerationByKey_.erase(key);
    publishReaderMapLocked();
}

void TimeStretchCache::clear()
{
    std::lock_guard<std::mutex> lg(mutex_);
    readerMap_.collect();
    entries_.clear();
    buildGenerationByKey_.clear();
    readerMap_.clear();
    readerMap_.collect();
}

bool TimeStretchCache::collectPlaybackSnapshots()
{
    std::lock_guard<std::mutex> lg(mutex_);
    readerMap_.collect();
    return readerMap_.retiredCount() > 0;
}

} // namespace OpenTune
