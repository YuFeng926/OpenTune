#include "ReferenceAnalysisService.h"

#include "../Utils/AppLogger.h"

#include <juce_events/juce_events.h>
#include <exception>
#include <utility>

namespace OpenTune {

static void invokeCompletionSafely(const ReferenceAnalysisService::CompletionFunc& completion,
                                   const ReferenceAnalysisService::AnalysisJobKey& key,
                                   const ReferenceFeatureSet& result) noexcept
{
    try {
        completion(key, result);
    } catch (...) {
        try {
            AppLogger::logNoThrow("[ReferenceAnalysisService] completion threw for contentKey objId="
                + juce::String(static_cast<juce::int64>(key.contentKey.objectId)));
        } catch (...) {}
    }
}

void ReferenceAnalysisService::enqueueCompletion(std::shared_ptr<SharedState> state,
                                                 const AnalysisJobKey& key, ReferenceFeatureSet result,
                                                 std::vector<CompletionFunc> completions)
{
    result.inputFingerprint = key.inputFingerprint;
    if (!result.isReady())
        result.status = ReferenceFeatureStatus::Failed;

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->completedQueue.push_back({key, std::move(result), std::move(completions)});
    }
    scheduleDrain(std::move(state));
}

void ReferenceAnalysisService::scheduleDrain(std::shared_ptr<SharedState> state)
{
    if (juce::MessageManager::existsAndIsCurrentThread()) {
        drainCompleted(std::move(state));
        return;
    }

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->completedQueue.empty())
            return;
    }
    if (!juce::MessageManager::callAsync([state = std::move(state)]() mutable { drainCompleted(std::move(state)); }))
        AppLogger::logNoThrow("[ReferenceAnalysisService] failed to post completion drain");
}

void ReferenceAnalysisService::drainCompleted(std::shared_ptr<SharedState> state)
{
    if (!juce::MessageManager::existsAndIsCurrentThread())
        return;

    std::deque<SharedState::CompletedBatch> pending;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->completedQueue.empty())
                return;
            pending.swap(state->completedQueue);
        }
        for (const auto& batch : pending)
            for (const auto& completion : batch.completions)
                invokeCompletionSafely(completion, batch.key, batch.result);
        pending.clear();
    }
}

ReferenceAnalysisService::ReferenceAnalysisService()
    : state_(std::make_shared<SharedState>())
{
    worker_ = std::thread([state = state_] { workerLoop(state); });
}

ReferenceAnalysisService::~ReferenceAnalysisService()
{
    shutdown();
}

void ReferenceAnalysisService::shutdown()
{
    std::map<ContentKey, ReferenceJob> discardedJobs;
    {
        std::lock_guard<std::mutex> shutdownLock(shutdownMutex_);
        if (worker_.get_id() == std::this_thread::get_id()) {
            AppLogger::error("[ReferenceAnalysisService] shutdown called from worker thread");
            jassertfalse;
            std::terminate();
        }
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->running = false;
            discardedJobs.swap(state_->pendingJobs);
        }
        state_->cv.notify_one();
        if (worker_.joinable())
            worker_.join();

        if (!discardedJobs.empty()) {
            std::lock_guard<std::mutex> lock(state_->mutex);
            for (auto& [key, job] : discardedJobs) {
                auto& batch = state_->completedQueue.emplace_back();
                batch.key = job.key;
                batch.result.status = ReferenceFeatureStatus::Failed;
                batch.result.inputFingerprint = job.key.inputFingerprint;
                batch.completions.push_back(std::move(job.completion));
            }
        }
    }

    auto state = state_;
    scheduleDrain(std::move(state));
}

void ReferenceAnalysisService::submitAnalysis(ContentKey key,
                                               int64_t inputFingerprint,
                                               AnalysisFunc analysis,
                                               CompletionFunc completion,
                                               uint64_t contentEpoch)
{
    if (!completion) {
        AppLogger::warn("[ReferenceAnalysisService] submitAnalysis rejected: completion missing");
        return;
    }

    const AnalysisJobKey jobKey{key, inputFingerprint, contentEpoch};
    if (!key.isValid() || !analysis) {
        AppLogger::warn("[ReferenceAnalysisService] submitAnalysis rejected: invalid contentKey or missing analysis");
        enqueueCompletion(state_, jobKey, {}, {std::move(completion)});
        return;
    }

    std::unique_lock<std::mutex> lock(state_->mutex);
    if (!state_->running) {
        lock.unlock();
        enqueueCompletion(state_, jobKey, {}, {std::move(completion)});
        return;
    }
    if (state_->activeJob == jobKey) {
        state_->activeCompletions.push_back(std::move(completion));
        return;
    }

    auto discardedJob = state_->pendingJobs.extract(key);
    state_->pendingJobs.emplace(key, ReferenceJob{jobKey, std::move(analysis), std::move(completion)});
    lock.unlock();
    state_->cv.notify_one();
    if (!discardedJob.empty()) {
        auto& job = discardedJob.mapped();
        enqueueCompletion(state_, job.key, {}, {std::move(job.completion)});
    }
}

void ReferenceAnalysisService::workerLoop(std::shared_ptr<SharedState> state)
{
    while (true) {
        ReferenceJob job;
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait(lock, [&state] { return !state->running || !state->pendingJobs.empty(); });
            if (!state->running)
                break;

            auto pending = state->pendingJobs.extract(state->pendingJobs.begin());
            job = std::move(pending.mapped());
            state->activeJob = job.key;
            state->activeCompletions.push_back(std::move(job.completion));
        }

        ReferenceFeatureSet result;
        try {
            result = job.analysis(job.key);
        } catch (...) {
            AppLogger::error("[ReferenceAnalysisService] Unknown exception during analysis for contentKey objId="
                + juce::String(static_cast<juce::int64>(job.key.contentKey.objectId)));
        }

        std::vector<CompletionFunc> completions;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->activeJob.reset();
            completions.swap(state->activeCompletions);
        }
        enqueueCompletion(state, job.key, std::move(result), std::move(completions));
    }
}

} // namespace OpenTune
