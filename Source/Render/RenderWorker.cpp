#include "RenderWorker.h"
#include "ContentRenderService.h"
#include "../Utils/AppLogger.h"
#include <algorithm>
#include <iterator>
#include <limits>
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
    Queue discarded;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        discarded = std::move(queue_);
        stage1Index_.clear();
        stage2Index_.clear();
    }
    // discarded 是唯一 owner，索引已随移出失效。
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
    Queue discardedJobs;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (lease_.owner != owner)
            return;
        lease_ = RenderExecutionLease{};
        discardedJobs = std::move(queue_);
        stage1Index_.clear();
        stage2Index_.clear();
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
    std::vector<RenderCache::PendingJob> rejectedJobs;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        // 与 worker loop 的 claim 共用同一临界区：reconcile 产生的 revision
        // 不可能被旧 queued job 在新 snapshot 同步前 claim。
        reconcile();
        syncStage1QueueLocked(templateJob, rejectedJobs);
    }
    for (const auto& pending : rejectedJobs)
        templateJob.renderCache->completeChunkRenderFailure(
            pending.startSample, pending.targetRevision,
            RenderCache::FailureMatch::RejectedBeforeClaim);
    cv_.notify_all();
}

void RenderWorker::syncStage1QueueLocked(
    const RenderJob& templateJob,
    std::vector<RenderCache::PendingJob>& rejectedJobs)
{
    jassert(templateJob.kind == RenderJob::Kind::Stage1Render);
    jassert(templateJob.renderCache != nullptr);

    RenderCache* cache = templateJob.renderCache.get();

    const auto pendingJobs = templateJob.renderCache->getPendingJobs();
    jassert(std::is_sorted(pendingJobs.begin(), pendingJobs.end(),
                           [](const RenderCache::PendingJob& a, const RenderCache::PendingJob& b) {
                               return a.startSample < b.startSample;
                           }));

    // 有序归并：cache 的 Stage1 队列项按 startSample 升序索引，pending 亦升序；
    // 单次扫描删除过期项并收集沿用结果，仅在仍有同一内容快照的排队块时沿用
    // 结果，重排 chunk 不改变 F0。
    std::shared_ptr<RenderJob::VocoderF0> vocoderF0;
    auto queuedIt = stage1Index_.lower_bound({cache, std::numeric_limits<int64_t>::min()});
    auto pendingIt = pendingJobs.begin();
    while (queuedIt != stage1Index_.end() && queuedIt->first.first == cache)
    {
        const int64_t startSample = queuedIt->first.second;
        while (pendingIt != pendingJobs.end() && pendingIt->startSample < startSample)
            ++pendingIt;

        const auto& queued = *queuedIt->second;
        if (queued.contentSnapshot == templateJob.contentSnapshot)
            vocoderF0 = queued.vocoderF0;

        const bool matches = pendingIt != pendingJobs.end()
            && pendingIt->startSample == startSample
            && queued.endSampleExclusive == pendingIt->endSampleExclusive
            && queued.targetRevision == pendingIt->targetRevision;
        if (matches)
        {
            ++pendingIt;
            ++queuedIt;
        }
        else
        {
            queue_.erase(queuedIt->second);
            queuedIt = stage1Index_.erase(queuedIt);
        }
    }

    if (!vocoderF0 && pendingJobs.size() > 1)
        vocoderF0 = std::make_shared<RenderJob::VocoderF0>();
    for (const auto& pending : pendingJobs)
    {
        const auto existing = stage1Index_.find({cache, pending.startSample});
        if (existing != stage1Index_.end())
        {
            auto& queuedJob = *existing->second;
            queuedJob.contentSnapshot = templateJob.contentSnapshot;
            queuedJob.vocoderF0 = vocoderF0;
            queuedJob.contentRevision = templateJob.contentRevision;
            queuedJob.audioBuffer = templateJob.audioBuffer;
            queuedJob.audioSampleRate = templateJob.audioSampleRate;
            continue;
        }

        RenderJob queued = templateJob;
        queued.vocoderF0 = vocoderF0;
        queued.startSample = pending.startSample;
        queued.endSampleExclusive = pending.endSampleExclusive;
        queued.targetRevision = pending.targetRevision;
        if (!enqueueLocked(std::move(queued)))
            rejectedJobs.push_back(pending);
    }
}

void RenderWorker::discardStage1Queue(RenderCache* cache)
{
    Queue discarded;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        for (auto it = queue_.begin(); it != queue_.end();)
        {
            const bool remove = it->kind == RenderJob::Kind::Stage1Render
                && (cache == nullptr || it->renderCache.get() == cache);
            if (!remove)
            {
                ++it;
                continue;
            }
            stage1Index_.erase({it->renderCache.get(), it->startSample});
            discarded.push_back(std::move(*it));
            it = queue_.erase(it);
        }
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
    bool accepted;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (job.kind == RenderJob::Kind::Stage1Render)
        {
            jassert(job.renderCache != nullptr);
            if (job.renderCache == nullptr)
                return false;
            if (stage1Index_.find({job.renderCache.get(), job.startSample}) != stage1Index_.end())
                return true;
        }
        accepted = enqueueLocked(std::move(job));
    }
    if (accepted)
        cv_.notify_one();
    else if (job.kind == RenderJob::Kind::Stage1Render)
        job.renderCache->completeChunkRenderFailure(
            job.startSample, job.targetRevision, RenderCache::FailureMatch::RejectedBeforeClaim);
    return accepted;
}

bool RenderWorker::enqueueLocked(RenderJob&& job)
{
    if (!lease_.isValid())
        return false;
    if (job.kind == RenderJob::Kind::Stage2Rebuild)
    {
        enqueueStage2Locked(std::move(job));
        return true;
    }

    insertStage1Locked(std::move(job));
    return true;
}

void RenderWorker::insertStage1Locked(RenderJob&& job)
{
    auto* cache = job.renderCache.get();
    const int64_t startSample = job.startSample;
    const auto next = stage1Index_.upper_bound({cache, startSample});
    const auto position = (next != stage1Index_.end() && next->first.first == cache)
        ? next->second
        : queue_.end();
    const auto inserted = queue_.insert(position, std::move(job));
    stage1Index_.emplace(std::make_pair(cache, startSample), inserted);
}

void RenderWorker::enqueueStage2Locked(RenderJob&& job)
{
    const ContentKey key = job.contentKey;
    const auto queued = stage2Index_.find(key);
    if (queued != stage2Index_.end())
    {
        *queued->second = std::move(job);
        return;
    }
    queue_.push_back(std::move(job));
    stage2Index_.emplace(key, std::prev(queue_.end()));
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

void RenderWorker::settleRenderCallbackFailure(const RenderJob& job,
                                               const RenderExecutionLease& leaseCopy,
                                               const juce::String& logMessage,
                                               const juce::String& reason)
{
    AppLogger::error(logMessage);
    if (job.kind != RenderJob::Kind::Stage1Render || job.renderCache == nullptr)
        return;
    if (!job.renderCache->completeChunkRenderFailure(job.startSample, job.targetRevision))
        return;
    bool leaseStillAttached = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        leaseStillAttached = !stopping_.load() && lease_.owner == leaseCopy.owner;
    }
    if (leaseStillAttached && leaseCopy.renderFailureCallback)
        leaseCopy.renderFailureCallback(job, reason);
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
                const auto front = queue_.begin();
                if (front->kind == RenderJob::Kind::Stage1Render)
                    stage1Index_.erase({front->renderCache.get(), front->startSample});
                else
                    stage2Index_.erase(front->contentKey);
                job = std::move(*front);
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
                const juce::String what(e.what());
                settleRenderCallbackFailure(job, leaseCopy,
                    "[RenderWorker] render callback threw: " + what,
                    "Render callback threw std::exception: " + what);
            }
            catch (...)
            {
                settleRenderCallbackFailure(job, leaseCopy,
                    "[RenderWorker] render callback threw unknown exception",
                    "Render callback threw an unknown exception");
            }
        }
    }
}

} // namespace OpenTune
