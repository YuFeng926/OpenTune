#include "RenderCache.h"
#include "../DSP/ResamplingManager.h"
#include "Utils/AppLogger.h"
#include "Utils/PlaybackSampleGeometry.h"
#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>

namespace OpenTune {

namespace {

uint64_t nextRenderGeneration() noexcept
{
    static std::atomic<uint64_t> generation{0};
    return generation.fetch_add(1, std::memory_order_relaxed) + 1;
}

double projectRenderSeconds(int64_t sample) {
    return TimeCoordinate::samplesToSeconds(sample, RenderCache::kSampleRate);
}

bool reserveRenderCacheBytes(size_t bytes) noexcept
{
    // This counter covers only canonical/prepared PCM.  Other caches use the
    // legacy aggregate counter but do not consume this budget.
    auto& current = RenderCache::renderCacheCurrentBytes();
    const size_t limit = RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire);
    size_t observed = current.load(std::memory_order_relaxed);
    for (;;) {
        if (bytes > limit || observed > limit - bytes)
            return false;
        if (current.compare_exchange_weak(observed, observed + bytes,
                                          std::memory_order_acq_rel,
                                          std::memory_order_relaxed))
            return true;
    }
}

void releaseRenderCacheBytes(size_t bytes) noexcept
{
    RenderCache::renderCacheCurrentBytes().fetch_sub(bytes, std::memory_order_acq_rel);
}

std::shared_ptr<const std::vector<float>> makeTrackedPcm(
    std::vector<float>&& audio, size_t preReservedBytes = 0)
{
    if (audio.empty()) {
        if (preReservedBytes > 0)
            releaseRenderCacheBytes(preReservedBytes);
        return {};
    }

    // The allocation owner, rather than each snapshot, owns the accounting.
    // Canonical/prepared aliases therefore consume the budget only once, while
    // retired snapshots keep the allocation charged until their last reference.
    const size_t requestedBytes = audio.capacity() * sizeof(float);
    size_t reservedBytes = preReservedBytes;
    if (reservedBytes == 0) {
        if (!reserveRenderCacheBytes(requestedBytes))
            return {};
        reservedBytes = requestedBytes;
    } else if (requestedBytes > reservedBytes) {
        const size_t extraBytes = requestedBytes - reservedBytes;
        if (!reserveRenderCacheBytes(extraBytes)) {
            releaseRenderCacheBytes(reservedBytes);
            return {};
        }
        reservedBytes += extraBytes;
    } else if (requestedBytes < reservedBytes) {
        releaseRenderCacheBytes(reservedBytes - requestedBytes);
        reservedBytes = requestedBytes;
    }

    std::vector<float>* raw = nullptr;
    try {
        raw = new std::vector<float>(std::move(audio));
    } catch (...) {
        releaseRenderCacheBytes(reservedBytes);
        throw;
    }

    // shared_ptr invokes its deleter if allocating the control block fails.
    return std::shared_ptr<const std::vector<float>>(
        raw, [reservedBytes](const std::vector<float>* value) {
            delete value;
            releaseRenderCacheBytes(reservedBytes);
        });
}

// 升序遍历 canonical chunk 与 target support 求交：cursor 是单调游标，
// 停在不早于 support.begin 的首个候选；每次调用只走真实相交的 chunk。
template <typename Iterator, typename Visitor>
void forEachChunkIntersectingSupport(Iterator& cursor, Iterator end,
                                     int64_t firstCanonicalSample,
                                     const PlaybackSampleGeometry::SampleSpan& support,
                                     Visitor&& visit)
{
    while (cursor != end && firstCanonicalSample + cursor->endSampleExclusive <= support.begin)
        ++cursor;
    for (auto it = cursor; it != end; ++it) {
        if (firstCanonicalSample + it->startSample >= support.end)
            break;
        visit(*it);
    }
}

template <typename Iterator>
Iterator firstChunkIntersectingSupport(Iterator begin, Iterator end, int64_t firstCanonicalSample,
                                       const PlaybackSampleGeometry::SampleSpan& support)
{
    return std::lower_bound(begin, end, support.begin,
        [firstCanonicalSample](const auto& chunk, int64_t globalBegin) {
            return firstCanonicalSample + chunk.endSampleExclusive <= globalBegin;
        });
}

} // namespace

template <typename Visitor>
void RenderCache::forEachPreparedEditDependency(const PublishedRenderSnapshot& canonicalSnapshot,
                                                const PreparedSourceKey& source,
                                                const PlaybackSampleGeometry::SampleSpan& support,
                                                Visitor&& visitor) const
{
    auto cursor = firstChunkIntersectingSupport(
        canonicalSnapshot.chunks.begin(), canonicalSnapshot.chunks.end(),
        source.firstCanonicalSample, support);
    forEachChunkIntersectingSupport(cursor, canonicalSnapshot.chunks.end(),
                                    source.firstCanonicalSample, support,
        [&](const PublishedChunk& edit) {
            if (!edit.audio || edit.audio->empty())
                return;
            visitor(PreparedEditDependency{edit.audio, edit.startSample,
                                           edit.endSampleExclusive, edit.audioRevision});
        });
}

std::atomic<size_t>& RenderCache::renderCachePcmLimitBytes() {
    static std::atomic<size_t> value{kDefaultRenderCachePcmLimitBytes};
    return value;
}

std::atomic<size_t>& RenderCache::globalCacheCurrentBytes() {
    static std::atomic<size_t> value{0};
    return value;
}

std::atomic<size_t>& RenderCache::renderCacheCurrentBytes() {
    static std::atomic<size_t> value{0};
    return value;
}

RenderCache::RenderCache() {
    publishedSnapshot_.publish(std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
        std::make_shared<PublishedRenderSnapshot>(), {}, {}, true}));
}

RenderCache::~RenderCache() = default;

bool RenderCache::markFailureNotificationForContentRevision(uint64_t contentRevision)
{
    const juce::SpinLock::ScopedLockType guard(lock_);
    if (hasNotifiedFailureContentRevision_
        && notifiedFailureContentRevision_ >= contentRevision)
        return false;
    notifiedFailureContentRevision_ = contentRevision;
    hasNotifiedFailureContentRevision_ = true;
    return true;
}

RenderCache::SnapshotOwner RenderCache::playbackOwner() {
    const std::lock_guard<std::mutex> guard(snapshotTransactionMutex_);
    publishedSnapshot_.collect();
    return publishedSnapshot_.latestOwner();
}

bool RenderCache::isPreparedRateReady(double targetSr) const noexcept
{
    const auto playback = publishedSnapshot_.read();
    if (!playback) return false;
    const auto it = playback->prepared.find(targetSr);
    return it != playback->prepared.end() && it->second.ready;
}

RenderCache::CanonicalOwner RenderCache::buildCanonicalSnapshotFor(const Chunk* projected) const {
    auto snapshot = std::make_shared<PublishedRenderSnapshot>();
    snapshot->chunks.reserve(chunks_.size());
    for (const auto& [key, chunk] : chunks_) {
        const Chunk& candidate = projected->startSample == key ? *projected : chunk;
        if (candidate.publishedRevision == 0 || candidate.audio == nullptr
            || candidate.audio->empty())
            continue;
        PublishedChunk pc;
        pc.startSample = candidate.startSample;
        pc.endSampleExclusive = candidate.endSampleExclusive;
        pc.audio = candidate.audio;
        pc.audioRevision = candidate.audioRevision;
        snapshot->chunks.push_back(pc);
    }
    // 结算时所有 chunk 共享同一个整内容版本；快照版本取正在结算的 chunk 所携带的请求版本。
    snapshot->contentRevision = projected->lastRequestedContentRevision;
    return snapshot;
}

bool RenderCache::PreparedSourceKey::operator==(const PreparedSourceKey& other) const noexcept
{
    return canonicalBuffer == other.canonicalBuffer
        && firstCanonicalSample == other.firstCanonicalSample
        && nativeSource == other.nativeSource;
}

bool RenderCache::PreparedEditDependency::operator==(const PreparedEditDependency& other) const noexcept
{
    return audio == other.audio
        && startSample == other.startSample
        && endSampleExclusive == other.endSampleExclusive
        && audioRevision == other.audioRevision;
}

bool RenderCache::PreparedDependencies::operator==(const PreparedDependencies& other) const noexcept
{
    return source == other.source && edits == other.edits;
}

void RenderCache::setCanonicalSource(
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer,
    int64_t firstCanonicalSample,
    NativePcmSource nativeSource,
    bool prepareOutput)
{
    const PreparedSourceKey source{std::move(canonicalBuffer), firstCanonicalSample,
                                   std::move(nativeSource)};
    for (;;) {
        const auto base = playbackOwner();
        bool allReady = true;
        for (const auto& [rate, view] : base->prepared) {
            juce::ignoreUnused(rate);
            allReady = allReady && view.ready;
        }
        if (base->source == source && base->prepareOutput == prepareOutput && allReady)
            return;
        // Rebuild every existing rate view from the new source. A failed view
        // keeps its previous audible prepared snapshot and is marked not ready
        // so same-rate preparation retries the build.
        std::map<double, PreparedRateView> views;
        for (const auto& [rate, view] : base->prepared) {
            auto prepared = buildPrepared(base->canonical, view.prepared, source, rate, prepareOutput);
            if (prepared)
                views.emplace(rate, PreparedRateView{std::move(prepared), true});
            else
                views.emplace(rate, PreparedRateView{view.prepared, false});
        }
        auto next = std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
            base->canonical, std::move(views), source, prepareOutput});
        const std::lock_guard<std::mutex> guard(snapshotTransactionMutex_);
        if (publishedSnapshot_.latestOwner() != base)
            continue;
        publishedSnapshot_.publish(std::move(next));
        return;
    }
}

// Fetches canonical-rate PCM for a global canonical range that lies outside the
// cropped canonical storage by resampling the retained native source. Only the
// actual native source boundaries zero-extend; the canonical crop boundary
// itself is filled with real PCM.
bool RenderCache::appendCanonicalContextFromNative(std::vector<float>& context,
                                                   const NativePcmSource& nativeSource,
                                                   int64_t globalBegin,
                                                   int64_t globalEnd)
{
    const auto* nativeBuffer = nativeSource.buffer.get();
    if (nativeBuffer == nullptr
        || !(nativeSource.sampleRate > 0.0)
        || nativeBuffer->getNumChannels() <= 0
        || nativeBuffer->getNumSamples() <= 0) {
        AppLogger::error("RenderCache: missing or invalid native PCM for prepared SRC halo");
        return false;
    }

    const int64_t outputLength = globalEnd - globalBegin;
    if (outputLength > static_cast<int64_t>(std::numeric_limits<int>::max())) {
        AppLogger::error("RenderCache: prepared SRC halo exceeds the resampler range");
        return false;
    }

    const auto halo = preparedResampler_.resampleRange(
        nativeBuffer->getReadPointer(0), nativeBuffer->getNumSamples(),
        nativeSource.sampleRate, kSampleRate,
        nativeSource.firstSourceSample, globalBegin, static_cast<int>(outputLength));
    context.insert(context.end(), halo.begin(), halo.end());
    return true;
}

#if defined(OPENTUNE_RENDER_COMMIT_TEST_HOOKS)
void recordRenderCommitSrcHook() noexcept;
void recordRenderCommitCandidatePcmHook(const float* pcm) noexcept;
#endif

// Builds one continuous canonical input context for the exact filter support of
// a target chunk: canonical PCM base, native halo across canonical crop
// boundaries, then every intersecting published edited chunk overlaid.
std::vector<float> RenderCache::resampleCanonicalRange(
    const PublishedRenderSnapshot& canonicalSnapshot,
    const PreparedSourceKey& source,
    const PlaybackSampleGeometry::SampleSpan& support,
    int64_t targetBegin,
    int outputLength,
    double targetSampleRate)
{
    const auto* canonicalBuffer = source.canonicalBuffer.get();
    const int64_t canonicalSamples = canonicalBuffer != nullptr ? canonicalBuffer->getNumSamples() : 0;
    const int64_t canonicalGlobalEnd = source.firstCanonicalSample + canonicalSamples;
    const int64_t copyBegin = std::max(support.begin, source.firstCanonicalSample);
    const int64_t copyEnd = std::min(support.end, canonicalGlobalEnd);

    const auto inputLength = static_cast<size_t>(support.end - support.begin);
    std::vector<float> context;
    context.reserve(inputLength);
    if (support.begin < source.firstCanonicalSample
        && !appendCanonicalContextFromNative(context, source.nativeSource, support.begin,
            std::min(support.end, source.firstCanonicalSample)))
        return {};

    if (copyEnd > copyBegin) {
        if (canonicalBuffer->getNumChannels() <= 0) {
            AppLogger::error("RenderCache: canonical PCM has no channels for prepared SRC");
            return {};
        }
        const auto* canonical = canonicalBuffer->getReadPointer(0);
        context.insert(context.end(), canonical + (copyBegin - source.firstCanonicalSample),
                       canonical + (copyEnd - source.firstCanonicalSample));
    }

    if (support.end > canonicalGlobalEnd
        && !appendCanonicalContextFromNative(context, source.nativeSource,
            std::max(support.begin, canonicalGlobalEnd), support.end))
        return {};

    jassertquiet(context.size() == inputLength);
    auto editCursor = firstChunkIntersectingSupport(
        canonicalSnapshot.chunks.begin(), canonicalSnapshot.chunks.end(),
        source.firstCanonicalSample, support);
    forEachChunkIntersectingSupport(editCursor, canonicalSnapshot.chunks.end(),
                                    source.firstCanonicalSample, support,
        [&](const PublishedChunk& edit) {
            if (!edit.audio || edit.audio->empty())
                return;
            const int64_t editGlobalBegin = source.firstCanonicalSample + edit.startSample;
            const int64_t editGlobalEnd = source.firstCanonicalSample + edit.endSampleExclusive;
            const int64_t overlapBegin = std::max(editGlobalBegin, support.begin);
            const int64_t overlapEnd = std::min(editGlobalEnd, support.end);
            if (overlapEnd <= overlapBegin)
                return;
            const int64_t sourceOffset = overlapBegin - editGlobalBegin;
            const int64_t sourceLength = static_cast<int64_t>(edit.audio->size());
            if (sourceOffset < 0 || sourceOffset >= sourceLength)
                return;
            const size_t copyCount = static_cast<size_t>(std::min(
                overlapEnd - overlapBegin, sourceLength - sourceOffset));
            std::copy_n(edit.audio->data() + sourceOffset, copyCount,
                        context.data() + static_cast<size_t>(overlapBegin - support.begin));
        });

#if defined(OPENTUNE_RENDER_COMMIT_TEST_HOOKS)
    recordRenderCommitSrcHook();
#endif
    return preparedResampler_.resampleRange(
        context.data(), context.size(), kSampleRate, targetSampleRate,
        support.begin, targetBegin, outputLength);
}

RenderCache::PreparedOwner RenderCache::buildPrepared(
    const CanonicalOwner& canonicalSnapshot, const PreparedOwner& oldPrepared,
    const PreparedSourceKey& source, double targetSr, bool prepareOutput)
{
    auto preparedSnapshot = std::make_shared<PublishedPreparedSnapshot>();
    if (prepareOutput) {
        // Only a non-alias build can use the resampler. No cache writer lock here.
        const bool aliasCanonical = targetSr == kSampleRate;
        std::unique_lock<std::mutex> buildGuard(preparedBuildMutex_, std::defer_lock);
        std::map<int64_t, const PublishedPreparedChunk*> previous;
        if (targetSr > 0.0 && !aliasCanonical && !canonicalSnapshot->chunks.empty()) {
            buildGuard.lock();
            if (oldPrepared != nullptr) {
                for (const auto& chunk : oldPrepared->chunks)
                    previous.emplace(chunk.startSample, &chunk);
            }
        }

        if (targetSr > 0.0 && !canonicalSnapshot->chunks.empty()) {
            preparedSnapshot->chunks.reserve(canonicalSnapshot->chunks.size());

            for (const auto& chunk : canonicalSnapshot->chunks) {
                if (!chunk.audio || chunk.audio->empty()) continue;

                // Canonical chunk indices stay content-local; the global canonical
                // origin maps them onto the playback grid with one fixed phase.
                const int64_t globalBegin = source.firstCanonicalSample + chunk.startSample;
                const int64_t globalEnd = source.firstCanonicalSample + chunk.endSampleExclusive;

                PublishedPreparedChunk pc;
                if (aliasCanonical) {
                    pc.startSample = globalBegin;
                    pc.endSampleExclusive = globalEnd;
                } else {
                    pc.startSample = PlaybackSampleGeometry::projectRenderBoundary(globalBegin, kSampleRate, targetSr);
                    pc.endSampleExclusive = PlaybackSampleGeometry::projectRenderBoundary(globalEnd, kSampleRate, targetSr);
                }
                if (pc.endSampleExclusive <= pc.startSample)
                    continue;

                // Real FIR support of the continuous canonical signal for this
                // target chunk. Performance depends on the chunk and its filter
                // support, never on the total source length. The support only
                // depends on this chunk's target bounds and the rates, so a
                // previous prepared chunk with identical bounds already holds
                // the bit-identical support; skip rebuilding an r8b plan for it.
                auto prevIt = previous.find(pc.startSample);
                const bool sameChunkBounds = prevIt != previous.end()
                    && prevIt->second->endSampleExclusive == pc.endSampleExclusive;
                const auto support = sameChunkBounds
                    ? prevIt->second->support
                    : preparedResampler_.requiredInputRange(
                        kSampleRate, targetSr, pc.startSample, pc.endSampleExclusive);
                if (support.empty())
                    continue;

                PreparedDependencies dependencies;
                dependencies.source = source;
                forEachPreparedEditDependency(*canonicalSnapshot, source, support,
                    [&](const PreparedEditDependency& edit) {
                        dependencies.edits.push_back(edit);
                    });
                pc.support = support;

                if (aliasCanonical) {
                    pc.audio = chunk.audio;
                    pc.dependencies = std::move(dependencies);
                    preparedSnapshot->chunks.push_back(std::move(pc));
                    continue;
                }

                const int64_t outputLength64 = pc.endSampleExclusive - pc.startSample;
                if (outputLength64 > static_cast<int64_t>(std::numeric_limits<int>::max()))
                    continue;
                const int outputLength = static_cast<int>(outputLength64);

                // Reuse only when every value dependency of this target chunk is
                // unchanged: canonical input identity/origin, native halo
                // identity, and each intersecting edited chunk's PCM/range/version.
                if (sameChunkBounds && prevIt->second->audio
                    && prevIt->second->dependencies == dependencies)
                {
                    pc.audio = prevIt->second->audio;
                    pc.dependencies = std::move(dependencies);
                    preparedSnapshot->chunks.push_back(std::move(pc));
                    continue;
                }

                const size_t reservedBytes = static_cast<size_t>(outputLength) * sizeof(float);
                if (!reserveRenderCacheBytes(reservedBytes))
                    return {};

                std::vector<float> resampled;
                try {
                    resampled = resampleCanonicalRange(
                        *canonicalSnapshot, source, support, pc.startSample, outputLength, targetSr);
                } catch (...) {
                    releaseRenderCacheBytes(reservedBytes);
                    throw;
                }

                pc.audio = makeTrackedPcm(std::move(resampled), reservedBytes);
                if (!pc.audio)
                    return {};
                pc.dependencies = std::move(dependencies);

                preparedSnapshot->chunks.push_back(std::move(pc));
            }
        }
    }
    // 视图级唯一写点：该视图全部 chunk 共享同一冻结整内容版本。
    preparedSnapshot->frozenRevision = canonicalSnapshot->contentRevision;
    return preparedSnapshot;
}

bool RenderCache::prepareForPlaybackSampleRate(double targetSr) {
    if (!(targetSr > 0.0)) return false;
    for (;;) {
        const auto base = playbackOwner();
        const auto it = base->prepared.find(targetSr);
        if (it != base->prepared.end() && it->second.ready)
            return true;
        const PreparedOwner oldPrepared = it != base->prepared.end() ? it->second.prepared : PreparedOwner{};
        auto prepared = buildPrepared(base->canonical, oldPrepared, base->source, targetSr,
                                      base->prepareOutput);
        if (!prepared)
            return false;
        auto views = base->prepared;
        views.insert_or_assign(targetSr, PreparedRateView{std::move(prepared), true});
        auto candidate = std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
            base->canonical, std::move(views), base->source, base->prepareOutput});
        const std::lock_guard<std::mutex> guard(snapshotTransactionMutex_);
        if (publishedSnapshot_.latestOwner() != base)
            continue;
        publishedSnapshot_.publish(std::move(candidate));
        return true;
    }
}

bool RenderCache::preparedChunkStillValid(const PlaybackSnapshot& playback,
                                          const PreparedRateView& view,
                                          const PublishedPreparedChunk& chunk,
                                          uint64_t expectedContentRevision) const noexcept
{
    if (chunk.audio == nullptr || chunk.audio->empty() || chunk.support.empty())
        return false;
    const auto* canonical = playback.canonical.get();
    if (canonical == nullptr)
        return false;

    const auto& deps = chunk.dependencies;
    bool keyMatches = deps.source == playback.source;
    if (keyMatches)
    {
        size_t index = 0;
        forEachPreparedEditDependency(*canonical, playback.source, chunk.support,
            [&](const PreparedEditDependency& edit) {
                if (!keyMatches)
                    return;
                if (index >= deps.edits.size() || !(deps.edits[index] == edit))
                {
                    keyMatches = false;
                    return;
                }
                ++index;
            });
        keyMatches = keyMatches && index == deps.edits.size();
    }
    if (keyMatches)
        return true;
    // 未就绪视图保留的是冻结旧版本：只允许持有该旧版本的请求按版本读取；
    // 同版本失败重试（expected == current）不得放行旧 prepared。
    return !view.ready
        && view.prepared->frozenRevision == expectedContentRevision
        && expectedContentRevision < canonical->contentRevision;
}

// ============================================================================
// overlayPreparedAudio — 音频线程直接从 prepared snapshot replace（非叠加）
// 快照身份匹配直接有效；否则按实际依赖键校验。
// ============================================================================

void RenderCache::overlayPreparedAudio(juce::AudioBuffer<float>& destination,
                                       int destStartSample,
                                       int numSamples,
                                       int64_t readStartSample,
                                       double targetSampleRate,
                                       uint64_t expectedContentRevision) const {
    if (targetSampleRate <= 0.0 || numSamples <= 0) return;

    const int destinationChannels = destination.getNumChannels();
    const int destinationSamples = destination.getNumSamples();
    if (destinationChannels <= 0 || destinationSamples <= 0) return;
    if (destStartSample < 0 || destStartSample >= destinationSamples) return;

    const int writableSamples = std::min(numSamples, destinationSamples - destStartSample);
    if (writableSamples <= 0) return;

    const auto playback = publishedSnapshot_.read();
    const auto rateIt = playback->prepared.find(targetSampleRate);
    if (rateIt == playback->prepared.end() || rateIt->second.prepared == nullptr) return;
    const auto* snap = rateIt->second.prepared.get();
    if (snap->chunks.empty()) return;

    const int64_t requestStart = readStartSample;
    const int64_t requestEnd = requestStart + writableSamples;

    auto it = std::upper_bound(snap->chunks.begin(), snap->chunks.end(), requestStart,
        [](int64_t sample, const PublishedPreparedChunk& chunk) {
            return sample < chunk.startSample;
        });
    if (it != snap->chunks.begin()) --it;

    for (; it != snap->chunks.end(); ++it) {
        const auto& chunk = *it;
        if (chunk.endSampleExclusive <= requestStart) continue;
        if (chunk.startSample >= requestEnd) break;

        auto isChunkValid = [&](const PublishedPreparedChunk& c) {
            return preparedChunkStillValid(*playback, rateIt->second, c, expectedContentRevision);
        };
        if (!isChunkValid(chunk)) continue;

        const int64_t overlapStart = std::max(requestStart, chunk.startSample);
        const int64_t overlapEnd = std::min(requestEnd, chunk.endSampleExclusive);
        if (overlapEnd <= overlapStart) continue;

        const int chunkSrcOffset = static_cast<int>(overlapStart - chunk.startSample);
        const int copyLen = static_cast<int>(overlapEnd - overlapStart);
        const int destOffset = destStartSample + static_cast<int>(overlapStart - requestStart);

        if (chunkSrcOffset < 0 || copyLen <= 0) continue;
        if (chunkSrcOffset + copyLen > static_cast<int>(chunk.audio->size())) continue;

        const bool needFadeLeft = it != snap->chunks.begin()
            && (std::prev(it)->endSampleExclusive != chunk.startSample
                || !isChunkValid(*std::prev(it)));
        const bool needFadeRight = std::next(it) != snap->chunks.end()
            && (std::next(it)->startSample != chunk.endSampleExclusive
                || !isChunkValid(*std::next(it)));

        const float* srcData = chunk.audio->data() + chunkSrcOffset;
        if (!needFadeLeft && !needFadeRight) {
            for (int ch = 0; ch < destinationChannels; ++ch) {
                float* dst = destination.getWritePointer(ch);
                for (int i = 0; i < copyLen; ++i)
                    dst[destOffset + i] = srcData[i];
            }
        } else {
            constexpr double kChunkBoundaryFadeSeconds = 0.008;
            const int64_t fadeSamples = std::max<int64_t>(
                1, TimeCoordinate::secondsToSamplesNearest(kChunkBoundaryFadeSeconds, targetSampleRate));
            for (int ch = 0; ch < destinationChannels; ++ch) {
                float* dst = destination.getWritePointer(ch);
                for (int i = 0; i < copyLen; ++i) {
                    const int64_t globalSample = overlapStart + i;
                    float wetMix = 1.0f;
                    if (needFadeLeft) {
                        const int64_t distFromStart = globalSample - chunk.startSample;
                        if (distFromStart < fadeSamples)
                            wetMix = std::min(wetMix, static_cast<float>(distFromStart) / static_cast<float>(fadeSamples));
                    }
                    if (needFadeRight) {
                        const int64_t distFromEnd = (chunk.endSampleExclusive - 1) - globalSample;
                        if (distFromEnd < fadeSamples)
                            wetMix = std::min(wetMix, static_cast<float>(distFromEnd) / static_cast<float>(fadeSamples));
                    }
                    dst[destOffset + i] = dst[destOffset + i] + (srcData[i] - dst[destOffset + i]) * wetMix;
                }
            }
        }
    }
}

// ============================================================================
// overlayCanonicalAudio — 非实时 canonical replace（仅供 Stage2/export）
// ============================================================================

void RenderCache::overlayCanonicalAudio(juce::AudioBuffer<float>& destination,
                                         int destStartSample,
                                         int numSamples,
                                         int64_t readStartSample) const {
    if (numSamples <= 0) return;

    const int destinationChannels = destination.getNumChannels();
    const int destinationSamples = destination.getNumSamples();
    if (destinationChannels <= 0 || destinationSamples <= 0) return;
    if (destStartSample < 0 || destStartSample >= destinationSamples) return;

    const int writableSamples = std::min(numSamples, destinationSamples - destStartSample);
    if (writableSamples <= 0) return;

    const auto playback = publishedSnapshot_.read();
    const auto* canonicalSnap = playback->canonical.get();
    if (canonicalSnap->chunks.empty()) return;

    const int64_t requestStart = readStartSample;
    const int64_t requestEnd = requestStart + writableSamples;

    auto it = std::upper_bound(canonicalSnap->chunks.begin(), canonicalSnap->chunks.end(), requestStart,
        [](int64_t sample, const PublishedChunk& chunk) {
            return sample < chunk.startSample;
        });
    if (it != canonicalSnap->chunks.begin()) --it;

    for (; it != canonicalSnap->chunks.end(); ++it) {
        const auto& chunk = *it;
        if (chunk.endSampleExclusive <= requestStart) continue;
        if (chunk.startSample >= requestEnd) break;
        if (!chunk.audio || chunk.audio->empty()) continue;

        const int64_t overlapStart = std::max(requestStart, chunk.startSample);
        const int64_t overlapEnd = std::min(requestEnd, chunk.endSampleExclusive);
        if (overlapEnd <= overlapStart) continue;

        const int chunkSrcOffset = static_cast<int>(overlapStart - chunk.startSample);
        const int copyLen = static_cast<int>(overlapEnd - overlapStart);
        const int destOffset = destStartSample + static_cast<int>(overlapStart - requestStart);

        if (chunkSrcOffset < 0 || copyLen <= 0) continue;
        if (chunkSrcOffset + copyLen > static_cast<int>(chunk.audio->size())) continue;

        const float* srcData = chunk.audio->data() + chunkSrcOffset;
        for (int ch = 0; ch < destinationChannels; ++ch) {
            float* dst = destination.getWritePointer(ch);
            for (int i = 0; i < copyLen; ++i) {
                dst[destOffset + i] = srcData[i];
            }
        }
    }
}

void RenderCache::clear() {
    std::map<int64_t, Chunk> chunksToRelease;
    const std::lock_guard<std::mutex> writer(snapshotTransactionMutex_);
    const auto& base = publishedSnapshot_.latestOwner();
    // 保留已准备的 rate 集合，各 rate 视图清空为空的 ready 快照；
    // 后续结算仍按这些 rate 重建 prepared。
    std::map<double, PreparedRateView> emptyViews;
    for (const auto& [rate, view] : base->prepared) {
        juce::ignoreUnused(view);
        // 空视图无 chunk，preparedChunkStillValid 不会读取其 frozenRevision（保持默认 0）。
        auto emptyPrepared = std::make_shared<PublishedPreparedSnapshot>();
        emptyViews.emplace(rate, PreparedRateView{std::move(emptyPrepared), true});
    }
    auto empty = std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
        std::make_shared<PublishedRenderSnapshot>(), std::move(emptyViews), base->source,
        base->prepareOutput});
    publishedSnapshot_.ensureFreeSlots(1);
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        chunksToRelease.swap(chunks_);
        publishedSnapshot_.publishNoReclaim(std::move(empty));
    }
    publishedSnapshot_.collect();
}

bool RenderCache::collectPlaybackSnapshots()
{
    const std::lock_guard<std::mutex> writer(snapshotTransactionMutex_);
    return !publishedSnapshot_.collect();
}

// ---------------------------------------------------------------------------
// 调度状态管理实现
// ---------------------------------------------------------------------------

RenderCache::ReconcileResult RenderCache::reconcileFullPlanAndRequest(
    const std::vector<PlannedChunk>& fullPlan,
    const std::vector<PlaybackSampleGeometry::SampleSpan>& requestRanges,
    uint64_t contentRevision)
{
    jassert(!fullPlan.empty());
    jassert(!requestRanges.empty());
    jassert(contentRevision != 0);

    ReconcileResult result;
    bool geometryChanged = false;
    std::size_t pendingChunkCount = 0;
    std::map<int64_t, Chunk> oldChunksToRelease;
    std::vector<std::shared_ptr<const std::vector<float>>> audioReleases;

    {
        std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
        const juce::SpinLock::ScopedLockType guard(lock_);

        std::map<int64_t, Chunk> newChunks;
        oldChunksToRelease = std::move(chunks_);

        auto oldIt = oldChunksToRelease.begin();

        for (std::size_t i = 0; i < fullPlan.size(); ++i)
        {
            const PlannedChunk& planned = fullPlan[i];
            jassert(planned.endSampleExclusive > planned.startSample);
            if (i > 0)
                jassert(planned.startSample >= fullPlan[i - 1].endSampleExclusive);

            const int64_t startSample = planned.startSample;
            const int64_t endSampleExclusive = planned.endSampleExclusive;

            while (oldIt != oldChunksToRelease.end() && oldIt->first < startSample)
            {
                geometryChanged = true;
                ++oldIt;
            }

            Chunk newChunk;
            newChunk.startSample = planned.startSample;
            newChunk.endSampleExclusive = endSampleExclusive;

            const bool sameSpan = oldIt != oldChunksToRelease.end()
                && oldIt->first == startSample
                && oldIt->second.endSampleExclusive == endSampleExclusive;

            const PlaybackSampleGeometry::SampleSpan plannedSpan{startSample, endSampleExclusive};
            const bool intersectsRequest = std::any_of(
                requestRanges.begin(), requestRanges.end(), [&plannedSpan](const auto& requestRange) {
                    return !PlaybackSampleGeometry::intersect(plannedSpan, requestRange).empty();
                });

            if (sameSpan)
            {
                newChunk = oldIt->second;
                ++oldIt;

                const bool alreadySettled = (newChunk.status == Chunk::Status::Idle
                        && newChunk.publishedRevision > 0
                        && newChunk.publishedRevision == newChunk.desiredRevision)
                    || newChunk.status == Chunk::Status::Blank;

                // A local edit advances the content identity for the whole
                // published snapshot. Unaffected chunks remain valid audio,
                // including chunks that are still pending/running, because
                // their edit range is disjoint. Keep their eventual publish
                // label aligned with the snapshot carried by the queued job.
                if (!intersectsRequest)
                    newChunk.lastRequestedContentRevision = contentRevision;

                if (intersectsRequest)
                {
                    const bool contentUnchanged = contentRevision == newChunk.lastRequestedContentRevision;

                    // Same geometry + same contentRevision → no-op for
                    // Pending, Running, Blank, and successful Idle.
                    // Only Failed allows explicit same-version retry.
                    if (contentUnchanged && alreadySettled)
                    {
                        // no-op
                    }
                    else if (contentUnchanged && newChunk.status == Chunk::Status::Pending)
                    {
                        // Already queued for same revision: no-op
                    }
                    else if (contentUnchanged && newChunk.status == Chunk::Status::Running)
                    {
                        // Already executing for same revision: no-op
                    }
                    else if (contentUnchanged && newChunk.status == Chunk::Status::Failed)
                    {
                        // Same revision retry: re-queue
                        newChunk.desiredRevision = nextTargetRevision_++;
                        newChunk.status = Chunk::Status::Pending;
                        newChunk.runningRevision = 0;
                        newChunk.publishedRevision = 0;
                        audioReleases.push_back(std::move(newChunk.audio));
                        result.stateChanged = true;
                    }
                    else
                    {
                        newChunk.desiredRevision = nextTargetRevision_++;
                        newChunk.lastRequestedContentRevision = contentRevision;
                        newChunk.audioRevision = ++audioRevisionCounter_;
                        if (newChunk.status != Chunk::Status::Pending)
                        {
                            newChunk.status = Chunk::Status::Pending;
                            newChunk.runningRevision = 0;
                        }
                        result.stateChanged = true;
                    }
                }
            }
            else
            {
                geometryChanged = true;

                if (oldIt != oldChunksToRelease.end() && oldIt->first == startSample)
                    ++oldIt;

                newChunk.desiredRevision = nextTargetRevision_++;
                newChunk.status = Chunk::Status::Pending;
                newChunk.runningRevision = 0;
                newChunk.publishedRevision = 0;
                newChunk.audio = nullptr;
                newChunk.lastRequestedContentRevision = contentRevision;
                newChunk.audioRevision = ++audioRevisionCounter_;
                result.stateChanged = true;
            }

            if (newChunk.status == Chunk::Status::Pending)
                ++pendingChunkCount;
            newChunks.emplace(startSample, std::move(newChunk));
        }

        geometryChanged |= oldIt != oldChunksToRelease.end();
        result.stateChanged |= geometryChanged;
        chunks_ = std::move(newChunks);
        if (result.stateChanged)
            renderGeneration_ = nextRenderGeneration();
        // Do NOT publish or rebuild on geometry change: the old snapshot (or empty
        // initial) stays visible to the audio thread until all chunks are settled.
        // prepareChunkCompletion gates the canonical publish on isCanonicalSettled.
    }

    AppLogger::log("RenderCache::reconcileFullPlanAndRequest"
        " fullPlan=" + juce::String(static_cast<juce::int64>(fullPlan.size()))
        + " requestRangeCount=" + juce::String(static_cast<juce::int64>(requestRanges.size()))
        + " pendingChunks=" + juce::String(static_cast<juce::int64>(pendingChunkCount))
        + " stateChanged=" + juce::String(result.stateChanged ? 1 : 0)
        + " geometryChanged=" + juce::String(geometryChanged ? 1 : 0));

    return result;
}

bool RenderCache::claimPendingJob(const RenderCache::PendingJob& expectedJob) {
    bool claimed = false;
    {
        std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
        const juce::SpinLock::ScopedLockType guard(lock_);
        auto it = chunks_.find(expectedJob.startSample);
        if (it == chunks_.end()) {
            return false;
        }

        auto& chunk = it->second;
        if (chunk.startSample != expectedJob.startSample
            || chunk.endSampleExclusive != expectedJob.endSampleExclusive
            || chunk.desiredRevision != expectedJob.targetRevision
            || chunk.status != Chunk::Status::Pending) {
            return false;
        }

        chunk.status = Chunk::Status::Running;
        chunk.runningRevision = chunk.desiredRevision;
        claimed = true;
    }

    AppLogger::log("RenderCache::claimPendingJob start=" + juce::String(projectRenderSeconds(expectedJob.startSample), 3)
        + " startSample=" + juce::String(expectedJob.startSample)
        + " endSampleExclusive=" + juce::String(expectedJob.endSampleExclusive)
        + " revision=" + juce::String(static_cast<juce::int64>(expectedJob.targetRevision)));

    return claimed;
}

std::vector<RenderCache::PendingJob> RenderCache::getPendingJobs() const
{
    const juce::SpinLock::ScopedLockType guard(lock_);
    std::vector<PendingJob> jobs;
    for (const auto& [startSample, chunk] : chunks_) {
        if (chunk.status == Chunk::Status::Pending)
            jobs.push_back({startSample, chunk.endSampleExclusive, chunk.desiredRevision});
    }
    return jobs;
}

ChunkCompletionTransaction RenderCache::prepareChunkCompletion(int64_t startSample,
                                                               int64_t endSampleExclusive,
                                                               uint64_t revision,
                                                               std::optional<std::vector<float>> audio) {
    ChunkCompletionTransaction tx;
    tx.cache_ = this;
    if (audio) {
        const auto& samples = *audio;
        if (samples.empty() || revision == 0 || endSampleExclusive <= startSample) {
            jassert(!samples.empty() && revision != 0 && endSampleExclusive > startSample);
            AppLogger::log("RenderCache::completeChunkRenderWithAudio INVALID_INPUT"
                " startSample=" + juce::String(startSample)
                + " audioEmpty=" + juce::String(samples.empty() ? 1 : 0)
                + " revision=" + juce::String(static_cast<juce::int64>(revision)));
            tx.outcome_ = ChunkRenderResult::InvalidInput;
            return tx;
        }
        const int64_t expectedSamples = endSampleExclusive - startSample;
        if (expectedSamples != static_cast<int64_t>(samples.size())) {
            jassert(expectedSamples == static_cast<int64_t>(samples.size()));
            AppLogger::log("RenderCache::completeChunkRenderWithAudio SAMPLE_SPAN_MISMATCH"
                " expected=" + juce::String(expectedSamples)
                + " actual=" + juce::String(static_cast<int64_t>(samples.size())));
            tx.outcome_ = ChunkRenderResult::InvalidInput;
            return tx;
        }
    }

    // Every chunk writer owns snapshotTransactionMutex_. Blank uses the claimed span.
    const auto claim = [&]() -> const Chunk* {
        const auto it = chunks_.find(startSample);
        if (it == chunks_.end() || it->second.status != Chunk::Status::Running
            || it->second.runningRevision != revision || it->second.desiredRevision != revision
            || (audio && it->second.endSampleExclusive != endSampleExclusive))
            return nullptr;
        return &it->second;
    };
    tx.writeTransaction_ = std::unique_lock<std::mutex>(snapshotTransactionMutex_);
    publishedSnapshot_.collect();
    auto& projected = tx.projectedChunk_;
    {
        const auto* current = claim();
        if (!current) {
            tx.writeTransaction_.unlock();
            return tx;
        }
        projected = *current;
    }
    projected.audio = audio ? makeTrackedPcm(std::move(*audio)) : nullptr;
    if (audio && !projected.audio) {
        tx.writeTransaction_.unlock();
        tx.outcome_ = ChunkRenderResult::MemoryLimitExceeded;
        return tx;
    }
#if defined(OPENTUNE_RENDER_COMMIT_TEST_HOOKS)
    if (projected.audio)
        recordRenderCommitCandidatePcmHook(projected.audio->data());
#endif
    projected.publishedRevision = audio ? revision : 0;
    projected.status = audio ? Chunk::Status::Idle : Chunk::Status::Blank;
    projected.runningRevision = 0;

    while (isCanonicalSettledLocked_(&projected)) {
        const auto generation = renderGeneration_;
        auto canonical = buildCanonicalSnapshotFor(&projected);
        auto base = publishedSnapshot_.latestOwner();
        tx.writeTransaction_.unlock();
        // Rebuild every existing rate view independently: a failed rate keeps its
        // previous view and is marked not ready without blocking settlement or
        // any other rate.
        std::map<double, PreparedRateView> views;
        for (const auto& [rate, view] : base->prepared) {
            auto prepared = buildPrepared(canonical, view.prepared, base->source, rate,
                                          base->prepareOutput);
            if (prepared)
                views.emplace(rate, PreparedRateView{std::move(prepared), true});
            else
                views.emplace(rate, PreparedRateView{view.prepared, false});
        }
        tx.candidate_ = std::make_shared<PlaybackSnapshot>(PlaybackSnapshot{
            std::move(canonical), std::move(views), base->source, base->prepareOutput});
        canonical.reset();
        tx.writeTransaction_.lock();

        const auto* current = claim();
        if (!current) {
            tx.writeTransaction_.unlock();
            return tx;
        }
        if (generation == renderGeneration_ && base == publishedSnapshot_.latestOwner()
            && current->lastRequestedContentRevision == projected.lastRequestedContentRevision) {
            // The slot table is writer-only. The matching base is still owned
            // by the current slot; releasing this local reference cannot reclaim it.
            publishedSnapshot_.ensureFreeSlots(1);
            tx.settled_ = true;
            break;
        }

        // Discard obsolete owners without the writer lock, then re-check the
        // claim after that gap. A disjoint edit may only have changed its label.
        tx.writeTransaction_.unlock();
        tx.candidate_.reset();
        base.reset();
        tx.writeTransaction_.lock();
        current = claim();
        if (!current) {
            tx.writeTransaction_.unlock();
            return tx;
        }
        projected.lastRequestedContentRevision = current->lastRequestedContentRevision;
    }
    tx.commitReady_ = true;
    return tx;
}

bool ChunkCompletionTransaction::commit() noexcept
{
    if (!commitReady_ || !writeTransaction_.owns_lock())
        return false;

    // The writer lock has been held continuously since the final claim check.
    // Exchange PCM so that even the last old reference survives the domain lock.
    const juce::SpinLock::ScopedLockType guard(cache_->lock_);
    auto& chunk = cache_->chunks_.find(projectedChunk_.startSample)->second;
    chunk.audio.swap(projectedChunk_.audio);
    chunk.publishedRevision = projectedChunk_.publishedRevision;
    chunk.status = projectedChunk_.status;
    chunk.runningRevision = 0;
    if (settled_) {
        auto next = std::move(candidate_);
        candidate_ = cache_->publishedSnapshot_.latestOwner();
        cache_->publishedSnapshot_.publishNoReclaim(std::move(next));
    }
    commitReady_ = false;
    outcome_ = RenderCache::ChunkRenderResult::Published;
    return true;
}

RenderCache::ChunkRenderResult ChunkCompletionTransaction::finish()
{
    if (outcome_ != RenderCache::ChunkRenderResult::Published)
        return outcome_;

    // Only serialized writers may update the slot table. The transaction pins
    // the outgoing root through collection, then releases both owners unlocked.
    if (settled_)
        cache_->publishedSnapshot_.collect();
    writeTransaction_.unlock();
    candidate_.reset();
    projectedChunk_.audio.reset();
    const auto& chunk = projectedChunk_;
    if (chunk.status == RenderCache::Chunk::Status::Idle) {
        AppLogger::log("RenderCache::completeChunkRenderWithAudio "
            + juce::String(settled_ ? "PUBLISHED" : "SETTLED")
            + " start=" + juce::String(projectRenderSeconds(chunk.startSample), 3)
            + " revision=" + juce::String(static_cast<juce::int64>(chunk.desiredRevision)));
    } else {
        AppLogger::log("RenderCache::markChunkAsBlank start="
            + juce::String(projectRenderSeconds(chunk.startSample), 3)
            + " endSampleExclusive=" + juce::String(chunk.endSampleExclusive)
            + " revision=" + juce::String(static_cast<juce::int64>(chunk.desiredRevision)));
    }
    return outcome_;
}

bool RenderCache::completeChunkRenderFailure(int64_t startSample, uint64_t revision,
                                             FailureMatch match) {
    const double startSeconds = projectRenderSeconds(startSample);
    std::shared_ptr<const std::vector<float>> oldAudio;
    {
        std::lock_guard<std::mutex> transactionGuard(snapshotTransactionMutex_);
        publishedSnapshot_.collect();
        {
            const juce::SpinLock::ScopedLockType guard(lock_);
            auto it = chunks_.find(startSample);
            if (it == chunks_.end()) {
                AppLogger::log("RenderCache::completeChunkRenderFailure NOT_FOUND start=" + juce::String(startSeconds, 3));
                return false;
            }

            auto& chunk = it->second;

            const bool matched = match == FailureMatch::ClaimedChunk
                ? (chunk.status == RenderCache::Chunk::Status::Running && chunk.runningRevision == revision)
                : (chunk.status == Chunk::Status::Pending && chunk.desiredRevision == revision);
            if (!matched) {
                AppLogger::log("RenderCache::completeChunkRenderFailure STALE match="
                    + juce::String(match == FailureMatch::ClaimedChunk ? "claimed" : "rejected")
                    + " runningRevision=" + juce::String(static_cast<juce::int64>(chunk.runningRevision))
                    + " desired=" + juce::String(static_cast<juce::int64>(chunk.desiredRevision))
                    + " != completionRev=" + juce::String(static_cast<juce::int64>(revision))
                    + " -> ignore");
                return false;
            }

            oldAudio = std::move(chunk.audio);
            chunk.publishedRevision = 0;
            chunk.status = Chunk::Status::Failed;
            chunk.runningRevision = 0;
            // Do NOT publish on failure: the old snapshot (or empty) remains visible
            // to the audio thread. Failure keeps this chunk unsettled.

            AppLogger::log("RenderCache::completeChunkRenderFailure start=" + juce::String(startSeconds, 3)
                + " revision=" + juce::String(static_cast<juce::int64>(revision))
                + " desired=" + juce::String(static_cast<juce::int64>(chunk.desiredRevision)));
        }
    }
    return true;
}

RenderCache::ChunkStats RenderCache::getChunkStats() const {
    ChunkStats stats;
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        for (const auto& [key, chunk] : chunks_) {
            juce::ignoreUnused(key);
            switch (chunk.status) {
                case Chunk::Status::Idle: ++stats.idle; break;
                case Chunk::Status::Pending: ++stats.pending; break;
                case Chunk::Status::Running: ++stats.running; break;
                case Chunk::Status::Blank: ++stats.blank; break;
                case Chunk::Status::Failed: ++stats.failed; break;
            }
        }
    }
    return stats;
}

RenderCache::StateSnapshot RenderCache::getStateSnapshot() const {
    StateSnapshot snapshot;
    {
        const juce::SpinLock::ScopedLockType guard(lock_);
        snapshot.renderGeneration = renderGeneration_;
        snapshot.canonicalSettled = isCanonicalSettledLocked_();
        for (const auto& [key, chunk] : chunks_) {
            juce::ignoreUnused(key);

            switch (chunk.status) {
                case Chunk::Status::Idle: ++snapshot.chunkStats.idle; break;
                case Chunk::Status::Pending: ++snapshot.chunkStats.pending; break;
                case Chunk::Status::Running: ++snapshot.chunkStats.running; break;
                case Chunk::Status::Blank: ++snapshot.chunkStats.blank; break;
                case Chunk::Status::Failed: ++snapshot.chunkStats.failed; break;
            }
        }
    }
    return snapshot;
}

bool RenderCache::isCanonicalSettledLocked_(const Chunk* projected) const
{
    if (chunks_.empty())
        return false;

    for (const auto& [key, chunk] : chunks_)
    {
        const Chunk& candidate = projected != nullptr && projected->startSample == key
            ? *projected : chunk;
        if (candidate.status == Chunk::Status::Pending || candidate.status == Chunk::Status::Running)
            return false;

        if (candidate.status == Chunk::Status::Blank)
            continue;

        if (candidate.status == Chunk::Status::Failed)
            return false;

        if (candidate.status != Chunk::Status::Idle
            || candidate.audio == nullptr
            || candidate.audio->empty()
            || candidate.publishedRevision == 0
            || candidate.publishedRevision != candidate.desiredRevision)
        {
            return false;
        }
    }
    return true;
}

bool RenderCache::isCanonicalSettled() const
{
    const juce::SpinLock::ScopedLockType guard(lock_);
    return isCanonicalSettledLocked_();
}

} // namespace OpenTune
