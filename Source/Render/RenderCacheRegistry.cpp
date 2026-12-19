#include "RenderCacheRegistry.h"
#include <algorithm>
#include <cmath>

namespace OpenTune {

std::shared_ptr<RenderCache> RenderCacheRegistry::getOrCreate(ContentKey key)
{
    const std::lock_guard<std::mutex> prepareGuard(prepareMutex_);
    {
        const juce::ScopedReadLock readLock(lock_);
        auto it = caches_.find(key);
        if (it != caches_.end())
            return it->second;
    }

    auto cache = std::make_shared<RenderCache>();
    double targetSr = 0.0;
    {
        const juce::ScopedReadLock readLock(lock_);
        targetSr = currentTargetRate_;
    }

    if (targetSr > 0.0) {
        if (!cache->prepareForPlaybackSampleRate(targetSr))
            return nullptr;
    }

    const juce::ScopedWriteLock writeLock(lock_);
    auto [it, inserted] = caches_.try_emplace(key, cache);
    if (!inserted)
        return it->second;
    return cache;
}

std::shared_ptr<RenderCache> RenderCacheRegistry::get(ContentKey key) const
{
    const juce::ScopedReadLock readLock(lock_);
    auto it = caches_.find(key);
    return (it != caches_.end()) ? it->second : nullptr;
}

void RenderCacheRegistry::remove(ContentKey key)
{
    std::shared_ptr<RenderCache> cache;
    {
        const juce::ScopedWriteLock writeLock(lock_);
        const auto it = caches_.find(key);
        if (it == caches_.end())
            return;
        cache = std::move(it->second);
        caches_.erase(it);
    }
    cache->clear();
}

void RenderCacheRegistry::clear()
{
    std::map<ContentKey, std::shared_ptr<RenderCache>> cachesToClear;
    {
        const juce::ScopedWriteLock writeLock(lock_);
        cachesToClear.swap(caches_);
    }
    for (auto& entry : cachesToClear)
        entry.second->clear();
}

bool RenderCacheRegistry::collectPlaybackSnapshots()
{
    std::vector<std::shared_ptr<RenderCache>> caches;
    {
        const juce::ScopedReadLock readLock(lock_);
        caches.reserve(caches_.size());
        for (const auto& [key, cache] : caches_) {
            juce::ignoreUnused(key);
            if (cache)
                caches.push_back(cache);
        }
    }

    bool pending = false;
    for (const auto& cache : caches)
        pending |= cache->collectPlaybackSnapshots();
    return pending;
}

bool RenderCacheRegistry::preparePlaybackSampleRate(double targetSr)
{
    if (!(targetSr > 0.0) || !std::isfinite(targetSr)) return false;

    const std::lock_guard<std::mutex> prepareGuard(prepareMutex_);
    struct PreparedChange {
        std::shared_ptr<RenderCache> cache;
        RenderCache::SnapshotOwner base, candidate;
    };
    std::vector<PreparedChange> changes;
    {
        const juce::ScopedReadLock readLock(lock_);
        changes.reserve(caches_.size());
        for (const auto& entry : caches_)
            changes.push_back({entry.second, {}, {}});
    }

    for (;;) {
        for (auto& change : changes) {
            auto current = change.cache->playbackOwner();
            if (current == change.base)
                continue;
            change.base = std::move(current);
            change.candidate.reset();
            change.candidate = change.cache->buildRateCandidate(change.base, targetSr);
            if (!change.candidate)
                return false;
        }

        // Lock in ContentKey order only after all SRC work. No cache is changed
        // until every input still matches and every publication has a free slot.
        std::vector<std::unique_lock<std::mutex>> writers;
        writers.reserve(changes.size());
        for (const auto& change : changes)
            writers.emplace_back(change.cache->snapshotTransactionMutex_);
        if (std::any_of(changes.begin(), changes.end(), [](const auto& change) {
                return change.base != change.cache->publishedSnapshot_.latestOwner();
            }))
            continue;
        for (const auto& change : changes)
            if (change.candidate != change.base)
                change.cache->publishedSnapshot_.ensureFreeSlots(1);
        for (auto& change : changes) {
            if (change.candidate == change.base)
                continue;
            auto& snapshot = change.cache->publishedSnapshot_;
            snapshot.publishNoReclaim(std::move(change.candidate));
            snapshot.collect();
        }
        const juce::ScopedWriteLock writeLock(lock_);
        currentTargetRate_ = targetSr;
        return true;
    }
}

} // namespace OpenTune
