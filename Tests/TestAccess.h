#pragma once

#include "../Source/Render/ContentRenderService.h"
#include "../Source/Render/RenderChunkPlanner.h"
#include "../Source/Runtime/ProcessRenderRuntime.h"
#include <cstdint>
#include <memory>

namespace OpenTune
{
struct RenderCacheLifecycleTestAccess
{
    static auto readCanonical(RenderCache& cache)
    {
        return cache.publishedSnapshot_.read();
    }

    static auto readPrepared(RenderCache& cache)
    {
        return cache.preparedSnapshot_.read();
    }
};

// Shared test-only access to ProcessRenderRuntime internals. Both
// RenderRuntimeLifecycleTests and ARALifecycleContractTests include this so the
// ProcessRenderRuntime friend struct has exactly one definition.
struct ProcessRenderRuntimeTestAccess
{
    static int ownerCount(ProcessRenderRuntime& runtime)
    {
        return runtime.ownerCount();
    }

    static bool isControlWorkerJoinable(ProcessRenderRuntime& runtime)
    {
        return runtime.isControlWorkerJoinable();
    }

    static void processChunk(ProcessRenderRuntime& runtime,
                             const std::shared_ptr<ContentRenderService>& crs,
                             RenderJob& job,
                             juce::String* failureReason = nullptr)
    {
        ProcessRenderRuntime::CompletionContext completion;
        if (failureReason != nullptr)
        {
            // applicationFailure 同步回调，测试无需驱动消息循环即可读到失败文本。
            completion.applicationFailure = [failureReason](
                ContentKey, uint64_t, const juce::String& reason,
                std::shared_ptr<RenderCache>) {
                *failureReason = reason;
            };
        }
        runtime.processChunkRenderJob(crs, job, std::move(completion));
    }
};
}
