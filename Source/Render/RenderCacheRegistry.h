#pragma once

#include "../Content/ContentKey.h"
#include "../Inference/RenderCache.h"
#include <juce_core/juce_core.h>
#include <map>
#include <memory>
#include <vector>

namespace OpenTune {

/**
 * RenderCacheRegistry — RenderCache 生命周期管理。
 *
 * 按 ContentKey 管理 RenderCache 实例的创建、查找、删除。
 * 只负责 cache 生命周期；按采样率准备视图由持有者遍历 cache 各自完成。
 */
class RenderCacheRegistry
{
public:
    RenderCacheRegistry() = default;
    ~RenderCacheRegistry() = default;

    RenderCacheRegistry(const RenderCacheRegistry&) = delete;
    RenderCacheRegistry& operator=(const RenderCacheRegistry&) = delete;

    std::shared_ptr<RenderCache> getOrCreate(ContentKey key);
    std::shared_ptr<RenderCache> get(ContentKey key) const;
    void remove(ContentKey key);
    void clear();
    std::vector<std::shared_ptr<RenderCache>> getCaches() const;
    bool collectPlaybackSnapshots();

private:
    mutable juce::ReadWriteLock lock_;
    std::map<ContentKey, std::shared_ptr<RenderCache>> caches_;
};

} // namespace OpenTune
