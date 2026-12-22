#pragma once

#include "RenderJob.h"
#include "Stage2Request.h"
#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace OpenTune {

class ContentRenderService;

/**
 * RenderExecutionLease — 渲染执行租约。
 * 
 * 处理器桥接短租约，RenderWorker 不长期持有 callback。
 * Worker 调用 callback 时传入完整的 RenderJob。
 * 析构时必须 detach，防止 dangling lambda。
 */
struct RenderExecutionLease
{
    void* owner{nullptr};
    // 租约所属 CRS：worker 在领取 job 的临界区内用它把 lane 代际写进 job。
    const ContentRenderService* crs{nullptr};
    std::function<void(RenderJob&)> renderJobCallback;
    std::function<void(const RenderJob&, const juce::String&)> renderFailureCallback;
    // Called on the message thread once per shared backend change. The owner
    // invalidates its derived content here; the lease is installed and removed
    // with attachExecutionLease/detachExecutionLease.
    std::function<void()> backendChangedCallback;

    bool isValid() const noexcept
    {
        return owner != nullptr && renderJobCallback != nullptr;
    }
};

/**
 * RenderWorker — 异步渲染队列和工作线程。
 * 
 * 管理带身份的 Stage1 chunk 队列、Stage2 队列、worker thread 生命周期和 execution lease。
 */
class RenderWorker
{
public:
    RenderWorker();
    ~RenderWorker();

    RenderWorker(const RenderWorker&) = delete;
    RenderWorker& operator=(const RenderWorker&) = delete;

    void attachExecutionLease(RenderExecutionLease lease);
    void setStateChangedCallback(std::function<void()> callback);
    void notifyStateChanged() const;
    /**
     * revokeExecutionLease — 撤销执行准入：清空 lease 与排队 job（按未 claim 身份
     * 结算失败）并唤醒等待者，不等待在途 chunk。
     */
    void revokeExecutionLease(void* owner);
    /**
     * waitExecutionLeaseSettled — 等待在途 chunk 归零（inFlight_ == 0）。
     * inFlight_ 覆盖整个 chunk 端到端：产出、per-note EQ 与缓存提交。
     */
    void waitExecutionLeaseSettled();
    /**
     * detachExecutionLease — revokeExecutionLease + waitExecutionLeaseSettled。
     * 析构路径不得用 drain()/pause() 编排：只通过本函数收敛。
     */
    void detachExecutionLease(void* owner);
    // Message thread: informs the current lease owner that shared backend state
    // changed. The callback copy is taken under the queue mutex; the call runs
    // outside it.
    void notifyBackendChanged();

    // Reconcile 缓存计划与物理 Stage1 队列的同步必须在同一队列锁临界区内完成：
    // worker loop 也在同一 mutex 下 claim，避免出现「旧 queued job + reconcile
    // 后新 targetRevision」的跨 revision 组合。reconcile 回调在锁内执行。
    void reconcileAndSyncStage1Queue(const RenderJob& templateJob,
                                     const std::function<void()>& reconcile);
    // cache 为空表示丢弃全部 Stage1 排队项（clearAll）；否则只丢弃该 cache 的项。
    void discardStage1Queue(RenderCache* cache);
    bool enqueue(RenderJob job);

    /**
     * pause() 暂停取新 job 并等待正在执行的 chunk 结算完成（inFlight_ == 0）。
     * inFlight_ 覆盖整个 chunk 端到端：产出、per-note EQ 与缓存提交。
     * drain() 完整合同：等待 queue_ 空且 inFlight_ == 0。
     * 析构路径不得使用 drain()/pause() 编排：只通过 detachExecutionLease() 收敛。
     */
    void pause();
    void resume();
    void drain();
    void stop();

    std::size_t queueDepth() const noexcept;
    int inFlight() const noexcept;

private:
    void loop();
    bool enqueueLocked(RenderJob&& job);
    // renderJobCallback 抛异常后的统一结算：记日志、按 revision 结算失败 chunk，
    // 租约仍匹配时通知 owner 的 renderFailureCallback。
    void settleRenderCallbackFailure(const RenderJob& job,
                                     const RenderExecutionLease& leaseCopy,
                                     const juce::String& logMessage,
                                     const juce::String& reason);

    // 物理 Stage1 队列与 cache pending chunk 集合同步。仅可在 mutex_ 持有时调用。
    // 每个 (RenderCache, chunk start) 身份只允许一个排队项。
    void syncStage1QueueLocked(const RenderJob& templateJob,
                               std::vector<RenderCache::PendingJob>& rejectedJobs);

    // 队列按调度顺序保存在 intrusive 链表里；stage1Index_ 按 (cache, startSample)
    // 有序索引 Stage1 项，stage2Index_ 按 contentKey 索引 Stage2 项，二者指向
    // queue_ 中同一批唯一节点。索引只作可重建定位，不持独立数据；增删入口唯一：
    // 插入经 insertStage1Locked / enqueueStage2Locked，删除经 takeQueueNodeLocked
    // （clearQueueLocked 循环调用它）。Node 删除与索引擦除在同一临界区、同一调用内完成。
    using Queue = std::list<RenderJob>;
    using QueueIt = Queue::iterator;
    void insertStage1Locked(RenderJob&& job);
    void enqueueStage2Locked(RenderJob&& job);
    RenderJob takeQueueNodeLocked(QueueIt node);
    void clearQueueLocked(std::vector<RenderJob>& discarded);

    // 运行中的 Stage2（worker 已领取但回调未完成）：同 key 的新请求按 identity 合并，
    // 不同 identity 只保留最新一个 latest，待当前回调结束后再入队。
    struct Stage2InFlight
    {
        Stage2RequestIdentity identity;
        std::optional<RenderJob> latest;
    };

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    Queue queue_;
    std::map<std::pair<RenderCache*, int64_t>, QueueIt> stage1Index_;
    std::map<ContentKey, QueueIt> stage2Index_;
    std::map<ContentKey, Stage2InFlight> stage2InFlight_;

    RenderExecutionLease lease_;

    std::thread thread_;
    std::atomic<bool> stopping_{false};
    bool paused_{false};
    int inFlight_{0};
    std::function<void()> stateChangedCallback_;

    friend struct RenderWorkerQueueTestAccess;
};

} // namespace OpenTune
