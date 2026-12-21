#pragma once

#include "../Content/ContentKey.h"
#include "../Content/EditableContentSnapshot.h"
#include "PlaybackReadSource.h"
#include "RenderJob.h"
#include "PlaybackSourcePublisher.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include "RenderCacheRegistry.h"
#include "RenderWorker.h"
#include "StretcherPool.h"
#include "../Inference/RenderCache.h"
#include "../Inference/TimeStretchCache.h"
#include <juce_core/juce_core.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace OpenTune {

class SoundTouchStretcher;

/** Domain-neutral owner of derived render artifacts. */
class ContentRenderService : public std::enable_shared_from_this<ContentRenderService>
{
public:
    using ExecutionLease = RenderExecutionLease;

    /** Canonical Stage1 完整物化后，把一次 Stage2 重建放入现有 RenderWorker 队列。
        Stage2 只读 canonical PCM 做时值重建，不参与渲染路由。 */
    bool enqueueStage2RebuildWhenCanonicalSettled(
        ContentKey contentKey,
        std::shared_ptr<const EditableContentSnapshot> contentSnapshot,
        std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer,
        double audioSampleRate);

    ContentRenderService();
    ~ContentRenderService();

    ContentRenderService(const ContentRenderService&) = delete;
    ContentRenderService& operator=(const ContentRenderService&) = delete;

    void publishPlaybackSource(ContentKey key, PlaybackReadSource source);
    bool republishPlaybackSource(
        ContentKey key,
        std::shared_ptr<const EditableContentSnapshot> contentSnapshot);
    bool getPlaybackReadSource(ContentKey key, PlaybackReadSource& out) const;
    /** 按（源身份，目标采样率）取不可变读取视图：填该 rate 的 preparedDry，
        并确保该内容的 RenderCache 具有该 rate 的 prepared 视图。消息/控制线程调用。 */
    bool getPlaybackReadSourceForRate(ContentKey key, double targetSampleRate,
                                      PlaybackReadSource& out) const;
    /** 唯一 render 源解析：本地与 ARA owner 共用同一 canonical 判定。 */
    bool resolveRenderSource(ContentKey key, PlaybackReadSource& out) const;
    /** 唯一 Stage1 请求组装：source 由 owner 保存到入队之后。
        lightPitchEnabled 是入队瞬间的渲染参数快照，worker 侧不回读偏好。 */
    // 返回 reconcile 是否真的改变了工作态（徽标入场事件只认这一处来源）。
    bool submitRenderRequest(
        ContentKey key,
        const PlaybackReadSource& source,
        std::shared_ptr<const EditableContentSnapshot> snapshot,
        const std::vector<PlaybackSampleGeometry::SampleSpan>& ranges,
        bool lightPitchEnabled);
    void removePlaybackSource(ContentKey key);

    std::shared_ptr<RenderCache> getOrCreateRenderCache(ContentKey key);
    std::shared_ptr<RenderCache> getRenderCache(ContentKey key) const;
    void removeRenderCache(ContentKey key);

    void attachExecutionLease(ExecutionLease lease);
    /** 撤销执行准入：清 lease、清排队 job、推进 lease epoch 并唤醒域等待者；不等待在途。 */
    void revokeExecutionLease(void* owner);
    /** 等待在途 chunk 归零（inFlight_ == 0）。 */
    void waitExecutionLeaseSettled();
    /** revokeExecutionLease + waitExecutionLeaseSettled。 */
    void detachExecutionLease(void* owner);
    /** 本 CRS 的租约代际：attach/detach 各推进一次，域等待者据此放弃所属 lane 的发布资格。 */
    uint64_t leaseEpoch() const noexcept { return leaseEpoch_.load(std::memory_order_acquire); }
    void setStateChangedCallback(std::function<void()> callback);
    void notifyWorkStateChanged();
    // Message thread: forwards a shared backend change to the attached lease.
    void notifyBackendChanged();
    void pauseRenderWorker();
    void resumeRenderWorker();
    void drainRenderWorker();

    std::size_t renderQueueDepth() const noexcept;
    int renderInFlight() const noexcept;

    std::shared_ptr<SoundTouchStretcher> getStretcher(
        ContentKey key, double sampleRate, int channels);
    void removeStretcher(ContentKey key);

    TimeStretchCache& getTimeStretchCache() noexcept { return timeStretchCache_; }

    void clearAll();
    /** 确保所有 RenderCache 与 TimeStretchCache 存在 targetSr 的视图。 */
    void preparePlaybackSampleRate(double targetSr);
    // True if a cache still has retired snapshots after collection.
    bool collectPlaybackSnapshots();

private:
    // notes/silentGaps 从 job.contentSnapshot 读取，不复制、不额外传参。
    // 唯一入队原语；请求组装只在 submitRenderRequest。返回 reconcile 是否改变了工作态。
    bool enqueueRender(RenderJob job,
                       const std::vector<PlaybackSampleGeometry::SampleSpan>& requestRanges);

    std::atomic<uint64_t> leaseEpoch_{0};
    PlaybackSourcePublisher playbackSources_;
    RenderCacheRegistry renderCaches_;
    StretcherPool stretchers_;
    TimeStretchCache timeStretchCache_;
    RenderWorker renderWorker_;
    bool backendListenerRegistered_{false};
};

} // namespace OpenTune
