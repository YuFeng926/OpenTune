#include "RenderCacheRegistry.h"

namespace OpenTune {

std::shared_ptr<RenderCache> RenderCacheRegistry::getOrCreate(ContentKey key)
{
    {
        const juce::ScopedReadLock readLock(lock_);
        auto it = caches_.find(key);
        if (it != caches_.end())
            return it->second;
    }

    auto cache = std::make_shared<RenderCache>();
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

std::vector<std::shared_ptr<RenderCache>> RenderCacheRegistry::getCaches() const
{
    const juce::ScopedReadLock readLock(lock_);
    std::vector<std::shared_ptr<RenderCache>> caches;
    caches.reserve(caches_.size());
    for (const auto& entry : caches_)
        if (entry.second)
            caches.push_back(entry.second);
    return caches;
}

bool RenderCacheRegistry::collectPlaybackSnapshots()
{
    bool pending = false;
    for (const auto& cache : getCaches())
        pending |= cache->collectPlaybackSnapshots();
    return pending;
}

} // namespace OpenTune
