#include "RenderWorker.h"
#include "ContentRenderService.h"
#include "../Runtime/ProcessRenderRuntime.h"
#include "../Utils/AppLogger.h"
#include <algorithm>
#include <iterator>
#include <map>

namespace OpenTune {

RenderWorker::RenderWorker()
{
    thread_ = std::thread([this] { loop(); });
}

RenderWorker::~RenderWorker()
{
    stop();
}

void RenderWorker::stop()
{
    if (!thread_.joinable())
        return;

    if (thread_.get_id() == std::this_thread::get_id())
    {
        AppLogger::error("[RenderWorker] self-join rejected; hard failure");
        std::terminate();
    }

    stopping_.store(true);
    std::deque<RenderJob> discarded;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        discarded = std::move(queue_);
    }
    for (const auto& job : discarded)
        if (job.kind == RenderJob::Kind::Stage1Render && job.renderCache != nullptr)
            job.renderCache->completeChunkRenderFailure(
                job.startSample, job.targetRevision,
                RenderCache::FailureMatch::RejectedBeforeClaim);
    cv_.notify_all();
    thread_.join();
}

// ============================================================
// 执行租约
// ============================================================

void RenderWorker::attachExecutionLease(RenderExecutionLease lease)
{
    drain();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        lease_ = std::move(lease);
    }
    resume();
}

void RenderWorker::setStateChangedCallback(std::function<void()> callback)
{
    std::lock_guard<std::mutex> lock(mutex_);
    stateChangedCallback_ = std::move(callback);
}

void RenderWorker::notifyStateChanged() const
{
    std::function<void()> changed;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = stateChangedCallback_;
    }
    if (changed)
        changed();
}

void RenderWorker::revokeExecutionLease(void* owner)
{
    std::deque<RenderJob> discardedJobs;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (lease_.owner != owner)
            return;
        lease_ = RenderExecutionLease{};
        discardedJobs = std::move(queue_);
    }
    // 撤租：CRS 已推进自己的 lease epoch 并唤醒域等待者，在途 chunk 以 Silent
    // 结算后 inFlight_ 才能归零。
    cv_.notify_all();
    for (const auto& job : discardedJobs)
    {
        if (job.kind == RenderJob::Kind::Stage1Render && job.renderCache != nullptr)
            job.renderCache->completeChunkRenderFailure(
                job.startSample, job.targetRevision,
                RenderCache::FailureMatch::RejectedBeforeClaim);
    }
}

void RenderWorker::waitExecutionLeaseSettled()
{
    std::unique_lock<std::mutex> lk(mutex_);
    cv_.wait(lk, [this] { return inFlight_ == 0; });
}

void RenderWorker::detachExecutionLease(void* owner)
{
    revokeExecutionLease(owner);
    waitExecutionLeaseSettled();
}

void RenderWorker::notifyBackendChanged()
{
    std::function<void()> callback;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        callback = lease_.backendChangedCallback;
    }
    if (callback)
        callback();
}

// ============================================================
// 渲染队列
// ============================================================

void RenderWorker::reconcileAndSyncStage1Queue(const RenderJob& templateJob,
                                               const std::function<void()>& reconcile)
{
    std::vector<RenderWorker::RejectedStage1Job> rejectedJobs;
    RenderExecutionLease failureLease;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        // 与 worker loop 的 claim 共用同一临界区：reconcile 产生的 revision
        // 不可能被旧 queued job 在新 snapshot 同步前 claim。
        reconcile();
        syncStage1QueueLocked(templateJob, rejectedJobs);
        failureLease = lease_;
    }
    for (const auto& failure : rejectedJobs)
    {
        if (!templateJob.renderCache->completeChunkRenderFailure(
                failure.pending.startSample, failure.pending.targetRevision,
                RenderCache::FailureMatch::RejectedBeforeClaim))
            continue;
        if (failureLease.renderFailureCallback)
        {
            RenderJob failedJob = templateJob;
            failedJob.startSample = failure.pending.startSample;
            failedJob.endSampleExclusive = failure.pending.endSampleExclusive;
            failedJob.queuedChunkStartSample = failure.pending.startSample;
            failedJob.targetRevision = failure.pending.targetRevision;
            failureLease.renderFailureCallback(failedJob, failure.reason);
        }
    }
    cv_.notify_all();
}

void RenderWorker::syncStage1QueueLocked(
    const RenderJob& templateJob,
    std::vector<RenderWorker::RejectedStage1Job>& rejectedJobs)
{
    jassert(templateJob.kind == RenderJob::Kind::Stage1Render);
    jassert(templateJob.renderCache != nullptr);

    const auto* cache = templateJob.renderCache.get();

    const auto pendingJobs = templateJob.renderCache->getPendingJobs();
    std::map<int64_t, RenderCache::PendingJob> desired;
    for (const auto& pending : pendingJobs)
        desired.emplace(pending.startSample, pending);

    queue_.erase(std::remove_if(queue_.begin(), queue_.end(),
        [cache, &desired](const RenderJob& queued) {
            if (queued.kind != RenderJob::Kind::Stage1Render || queued.renderCache.get() != cache)
                return false;
            const auto pending = desired.find(queued.queuedChunkStartSample);
            return pending == desired.end()
                || queued.startSample != pending->second.startSample
                || queued.endSampleExclusive != pending->second.endSampleExclusive
                || queued.targetRevision != pending->second.targetRevision;
        }), queue_.end());

    for (const auto& pending : pendingJobs)
    {
        const auto startSample = pending.startSample;
        const bool alreadyQueued = std::any_of(queue_.begin(), queue_.end(),
            [cache, &pending](const RenderJob& queued) {
                return queued.kind == RenderJob::Kind::Stage1Render
                    && queued.renderCache.get() == cache
                    && queued.queuedChunkStartSample == pending.startSample
                    && queued.startSample == pending.startSample
                    && queued.endSampleExclusive == pending.endSampleExclusive
                    && queued.targetRevision == pending.targetRevision;
            });
        if (alreadyQueued)
        {
            auto queuedIt = std::find_if(queue_.begin(), queue_.end(),
                [cache, startSample](const RenderJob& queued) {
                    return queued.kind == RenderJob::Kind::Stage1Render
                        && queued.renderCache.get() == cache
                        && queued.queuedChunkStartSample == startSample;
                });
            queuedIt->contentSnapshot = templateJob.contentSnapshot;
            queuedIt->contentRevision = templateJob.contentRevision;
            queuedIt->audioBuffer = templateJob.audioBuffer;
            queuedIt->audioSampleRate = templateJob.audioSampleRate;
            continue;
        }

        RenderJob queued = templateJob;
        queued.startSample = pending.startSample;
        queued.endSampleExclusive = pending.endSampleExclusive;
        queued.targetRevision = pending.targetRevision;
        queued.queuedChunkStartSample = startSample;
        if (!enqueueLocked(std::move(queued)))
        {
            const juce::String reason = !lease_.isValid()
                ? "RenderWorker rejected the chunk because its execution lease is unavailable"
                : queue_.size() >= RenderWorker::kMaxQueueDepth
                    ? "RenderWorker queue is full (capacity="
                        + juce::String(RenderWorker::kMaxQueueDepth) + ")"
                    : "RenderWorker rejected the chunk without exposing an internal cause";
            rejectedJobs.push_back({pending, reason});
        }
    }
}

void RenderWorker::discardStage1Queue(RenderCache* cache)
{
    std::deque<RenderJob> discarded;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = std::stable_partition(queue_.begin(), queue_.end(),
            [cache](const RenderJob& queued) {
                return !(queued.kind == RenderJob::Kind::Stage1Render
                    && queued.renderCache.get() == cache);
            });
        discarded.insert(discarded.end(), std::make_move_iterator(it),
                         std::make_move_iterator(queue_.end()));
        queue_.erase(it, queue_.end());
    }
    for (const auto& job : discarded)
        if (job.renderCache != nullptr)
            job.renderCache->completeChunkRenderFailure(
                job.startSample, job.targetRevision,
                RenderCache::FailureMatch::RejectedBeforeClaim);
    cv_.notify_all();
}

void RenderWorker::discardAllStage1Queue()
{
    std::deque<RenderJob> discarded;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto it = std::stable_partition(queue_.begin(), queue_.end(),
            [](const RenderJob& queued) {
                return queued.kind != RenderJob::Kind::Stage1Render;
            });
        discarded.insert(discarded.end(), std::make_move_iterator(it),
                         std::make_move_iterator(queue_.end()));
        queue_.erase(it, queue_.end());
    }
    for (const auto& job : discarded)
        if (job.renderCache != nullptr)
            job.renderCache->completeChunkRenderFailure(
                job.startSample, job.targetRevision,
                RenderCache::FailureMatch::RejectedBeforeClaim);
    cv_.notify_all();
}

bool RenderWorker::enqueue(RenderJob job)
{
    std::shared_ptr<RenderCache> failureCache;
    int64_t failureStartSample = 0;
    uint64_t failureRevision = 0;
    bool accepted = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (job.kind == RenderJob::Kind::Stage1Render)
        {
            jassert(job.renderCache != nullptr && job.queuedChunkStartSample >= 0);
            if (job.renderCache == nullptr || job.queuedChunkStartSample < 0)
            {
                failureCache = job.renderCache;
                failureStartSample = job.startSample;
                failureRevision = job.targetRevision;
            }
            else
            {
                if (!lease_.isValid())
                {
                    failureCache = job.renderCache;
                    failureStartSample = job.startSample;
                    failureRevision = job.targetRevision;
                }
                else
                {
                    const auto* cache = job.renderCache.get();
                    const bool alreadyQueued = std::any_of(queue_.begin(), queue_.end(),
                        [cache, &job](const RenderJob& queued) {
                            return queued.kind == RenderJob::Kind::Stage1Render
                                && queued.renderCache.get() == cache
                                && queued.queuedChunkStartSample == job.queuedChunkStartSample;
                        });
                    if (alreadyQueued)
                        return true;
                }
            }
        }

        if (failureCache == nullptr)
        {
            if (job.kind == RenderJob::Kind::Stage1Render)
            {
                failureCache = job.renderCache;
                failureStartSample = job.startSample;
                failureRevision = job.targetRevision;
            }
            accepted = enqueueLocked(std::move(job));
            if (accepted)
                failureCache.reset();
        }
    }
    if (failureCache != nullptr)
        failureCache->completeChunkRenderFailure(
            failureStartSample, failureRevision,
            RenderCache::FailureMatch::RejectedBeforeClaim);
    if (!accepted)
        return false;
    cv_.notify_one();
    return true;
}

bool RenderWorker::enqueueLocked(RenderJob job)
{
    if (!lease_.isValid() || queue_.size() >= RenderWorker::kMaxQueueDepth)
        return false;
    if (job.kind != RenderJob::Kind::Stage1Render)
    {
        queue_.push_back(std::move(job));
        return true;
    }

    const auto* cache = job.renderCache.get();
    const auto insertIt = std::find_if(queue_.begin(), queue_.end(),
        [cache, &job](const RenderJob& queued) {
            return queued.kind == RenderJob::Kind::Stage1Render
                && queued.renderCache.get() == cache
                && queued.queuedChunkStartSample > job.queuedChunkStartSample;
        });
    queue_.insert(insertIt, std::move(job));
    return true;
}

// ============================================================
// 暂停 / 恢复 / 排空
// ============================================================

void RenderWorker::pause()
{
    std::unique_lock<std::mutex> lk(mutex_);
    paused_ = true;
    // 只等待正在执行的 chunk 结算（inFlight_ 归零）。inFlight_ 覆盖整个 chunk
    // 端到端：产出、per-note EQ 与缓存发布。
    // paused_ 保证等待期间不取新 job，resume() 再放行。
    cv_.wait(lk, [this] { return inFlight_ == 0; });
}

void RenderWorker::resume()
{
    {
        std::lock_guard<std::mutex> lk(mutex_);
        paused_ = false;
    }
    cv_.notify_all();
}

void RenderWorker::drain()
{
    // 完整合同：等待队列空且正在执行的 chunk 结算完成。
    // enqueue/worker 循环在状态变化后 notify，谓词等待无忙等。
    std::unique_lock<std::mutex> lk(mutex_);
    cv_.wait(lk, [this] { return queue_.empty() && inFlight_ == 0; });
}

std::size_t RenderWorker::queueDepth() const noexcept
{
    std::lock_guard<std::mutex> lk(mutex_);
    return queue_.size();
}

int RenderWorker::inFlight() const noexcept
{
    std::lock_guard<std::mutex> lk(mutex_);
    return inFlight_;
}

bool RenderWorker::isPaused() const noexcept
{
    std::lock_guard<std::mutex> lk(mutex_);
    return paused_;
}

bool RenderWorker::isJoinable() const noexcept
{
    std::lock_guard<std::mutex> lk(mutex_);
    return thread_.joinable();
}

// ============================================================
// 工作循环
// ============================================================

void RenderWorker::loop()
{
    while (!stopping_.load())
    {
        RenderJob job;
        RenderExecutionLease leaseCopy;
        bool hasJob = false;

        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait(lk, [this] {
                return stopping_.load() || (!paused_ && !queue_.empty());
            });

            if (stopping_.load())
                break;

            if (!paused_ && !queue_.empty())
            {
                job = std::move(queue_.front());
                queue_.pop_front();
                leaseCopy = lease_;
                // 领取瞬间确定 lane 代际：撤租后到达的旧 job 不得用新代际冒充发布资格。
                job.leaseEpochAtClaim = leaseCopy.crs != nullptr ? leaseCopy.crs->leaseEpoch() : 0;
                ++inFlight_;

                if (leaseCopy.isValid())
                {
                    if (job.kind == RenderJob::Kind::Stage1Render && job.renderCache != nullptr)
                    {
                        RenderCache::PendingJob expectedJob;
                        expectedJob.startSample = job.startSample;
                        expectedJob.endSampleExclusive = job.endSampleExclusive;
                        expectedJob.targetRevision = job.targetRevision;
                        if (job.renderCache->claimPendingJob(expectedJob))
                        {
                            hasJob = true;
                        }
                    }
                    else if (job.kind == RenderJob::Kind::Stage2Rebuild)
                    {
                        hasJob = true;
                    }
                }
            }
        }

        struct InFlightGuard final
        {
            RenderWorker& worker;
            ~InFlightGuard() noexcept
            {
                std::function<void()> changed;
                {
                    std::lock_guard<std::mutex> lk(worker.mutex_);
                    --worker.inFlight_;
                    changed = worker.stateChangedCallback_;
                }
                worker.cv_.notify_all();
                if (changed)
                    changed();
            }
        } guard{*this};

        if (hasJob)
        {
            try
            {
                leaseCopy.renderJobCallback(job);
            }
            catch (const std::exception& e)
            {
                AppLogger::error("[RenderWorker] render callback threw: " + juce::String(e.what()));
                if (job.kind == RenderJob::Kind::Stage1Render && job.renderCache != nullptr
                    && job.renderCache->completeChunkRenderFailure(job.startSample, job.targetRevision))
                {
                    bool leaseStillAttached = false;
                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        leaseStillAttached = !stopping_.load() && lease_.owner == leaseCopy.owner;
                    }
                    if (leaseStillAttached && leaseCopy.renderFailureCallback)
                        leaseCopy.renderFailureCallback(job,
                            "Render callback threw std::exception: " + juce::String(e.what()));
                }
            }
            catch (...)
            {
                AppLogger::error("[RenderWorker] render callback threw unknown exception");
                if (job.kind == RenderJob::Kind::Stage1Render && job.renderCache != nullptr
                    && job.renderCache->completeChunkRenderFailure(job.startSample, job.targetRevision))
                {
                    bool leaseStillAttached = false;
                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        leaseStillAttached = !stopping_.load() && lease_.owner == leaseCopy.owner;
                    }
                    if (leaseStillAttached && leaseCopy.renderFailureCallback)
                        leaseCopy.renderFailureCallback(job,
                            "Render callback threw an unknown exception");
                }
            }
        }
    }
}

} // namespace OpenTune
