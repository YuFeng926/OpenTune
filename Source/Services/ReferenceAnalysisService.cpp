#include "ReferenceAnalysisService.h"

#include "../Utils/AppLogger.h"

#include <juce_events/juce_events.h>
#include <exception>

namespace OpenTune {

ReferenceAnalysisService::ReferenceAnalysisService()
{
    state_ = std::make_shared<SharedState>();
    // worker 捕获 shared state 而非 service this，由 shutdown() 负责 join。
    worker_ = std::thread([state = state_]() { workerLoop(state); });
}

ReferenceAnalysisService::~ReferenceAnalysisService()
{
    shutdown();
}

void ReferenceAnalysisService::shutdown()
{
    std::lock_guard<std::mutex> shutdownLock(shutdownMutex_);
    if (worker_.joinable() && worker_.get_id() == std::this_thread::get_id()) {
        AppLogger::error("[ReferenceAnalysisService] shutdown called from worker thread");
        jassertfalse;
        std::terminate();
    }
    std::map<ContentKey, ReferenceJob> discardedJobs;
    std::optional<ReferenceJob> discardedActiveJob;
    // 关闭 owner：清空 pending 与 active，唤醒并 join worker；活跃异步任务
    // 允许在 shutdown 期间完成（进程级共享 generator，永不 terminateRun）。
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        discardedJobs = std::move(state_->pendingJobs);
        discardedActiveJob = std::move(state_->activeJob);
        state_->running.store(false, std::memory_order_release);
    }
    state_->cv.notify_all();

    if (worker_.joinable()) {
        worker_.join();
    }
}

void ReferenceAnalysisService::submitAnalysis(ContentKey key,
                                               int64_t inputFingerprint,
                                               AnalysisFunc analysis,
                                               CompletionFunc completion)
{
    if (!key.isValid()) {
        AppLogger::warn("[ReferenceAnalysisService] submitAnalysis rejected: invalid contentKey");
        return;
    }
    if (!analysis || !completion) {
        AppLogger::warn("[ReferenceAnalysisService] submitAnalysis rejected: analysis/completion missing");
        return;
    }

    ReferenceJob jobKey;
    jobKey.key.contentKey = key;
    jobKey.key.inputFingerprint = inputFingerprint;
    jobKey.analysis = std::move(analysis);
    jobKey.completion = std::move(completion);

    bool notifyWorker = false;
    ReferenceJob discardedJob;
    std::map<ContentKey, ReferenceJob>::node_type discardedNode;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->running.load(std::memory_order_acquire)) {
            return;
        }
        if (state_->activeJob.has_value() && *state_->activeJob == jobKey) {
            return;
        }

        discardedNode = state_->pendingJobs.extract(key);
        if (!discardedNode.empty()) {
            discardedJob = std::move(discardedNode.mapped());
        }
        state_->pendingJobs.emplace(key, std::move(jobKey));
        notifyWorker = true;
    }
    if (notifyWorker) {
        state_->cv.notify_one();
    }
}

void ReferenceAnalysisService::workerLoop(std::shared_ptr<SharedState> state)
{
    while (true) {
        ReferenceJob job;
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait(lock, [&state]() {
                return !state->running.load(std::memory_order_acquire)
                    || !state->pendingJobs.empty();
            });

            if (!state->running.load(std::memory_order_acquire)) {
                break;
            }

            auto it = state->pendingJobs.begin();
            auto pendingNode = state->pendingJobs.extract(it);
            job = std::move(pendingNode.mapped());
            state->activeJob = job;
        }

        // 锁外执行同步 analysis：纯数据函数，不访问 owner。
        ReferenceFeatureSet result;
        try {
            if (job.analysis) {
                result = job.analysis(job.key);
            } else {
                result.status = ReferenceFeatureStatus::Failed;
            }
        } catch (...) {
            AppLogger::error("[ReferenceAnalysisService] Unknown exception during analysis for contentKey objId="
                + juce::String(static_cast<juce::int64>(job.key.contentKey.objectId)));
            result.status = ReferenceFeatureStatus::Failed;
        }

        result.inputFingerprint = job.key.inputFingerprint;
        if (result.status == ReferenceFeatureStatus::NotRequested) {
            result.status = ReferenceFeatureStatus::Failed;
        }

        std::optional<ReferenceJob> releasedActiveJob;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->activeJob.has_value() && state->activeJob->key == job.key) {
                releasedActiveJob = std::move(state->activeJob);
            }
            // 关闭后不再投递 completion（调用方 gate 也已关闭）。
            if (!state->running.load(std::memory_order_acquire)) {
                continue;
            }
        }

        const AnalysisJobKey key = job.key;
        auto completion = std::move(job.completion);
        auto notify = [key, result, completion]() mutable {
            completion(key, result);
        };

        // Completion 只经消息线程执行；owner 关闭后 gate 关闭，投递失败即丢弃。
        if (!juce::MessageManager::callAsync(std::move(notify))) {
            AppLogger::error("[ReferenceAnalysisService] completion could not be posted to the message thread");
        }
    }
}

} // namespace OpenTune