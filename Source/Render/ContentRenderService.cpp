#include "ContentRenderService.h"

#include "RenderChunkPlanner.h"
#include "../Inference/SoundTouchStretcher.h"
#include "../Runtime/ProcessRenderRuntime.h"
#include "../Utils/TimeCoordinate.h"

namespace OpenTune {

ContentRenderService::ContentRenderService() = default;
ContentRenderService::~ContentRenderService()
{
    if (backendListenerRegistered_)
        ProcessRenderRuntime::getInstance().unregisterBackendChangeListener(this);
    collectPlaybackSnapshots();
}

bool ContentRenderService::enqueueStage2RebuildWhenCanonicalSettled(ContentKey contentKey)
{
    if (!contentKey.isValid())
        return false;

    auto renderCache = getRenderCache(contentKey);
    if (renderCache == nullptr)
        return false;

    if (!renderCache->isCanonicalSettled())
    {
        pendingStage2Keys_.insert(contentKey);
        return true;
    }
    return flushStage2RebuildRequest(contentKey);
}

bool ContentRenderService::flushStage2RebuildRequest(ContentKey contentKey)
{
    pendingStage2Keys_.erase(contentKey);

    PlaybackReadSource source;
    if (!getPlaybackReadSource(contentKey, source)
        || source.contentSnapshot == nullptr
        || source.contentSnapshot->timeGrid == nullptr
        || source.contentSnapshot->timeGrid->empty()
        || source.canonicalBuffer == nullptr
        || !(source.canonicalSampleRate > 0.0)
        || source.contentSnapshot->timeGrid->isIdentity())
        return false;

    RenderJob job;
    job.kind = RenderJob::Kind::Stage2Rebuild;
    job.contentKey = contentKey;
    job.contentRevision = source.contentSnapshot->contentRevision;
    job.contentSnapshot = std::move(source.contentSnapshot);
    job.audioBuffer = std::move(source.canonicalBuffer);
    job.audioSampleRate = source.canonicalSampleRate;
    return renderWorker_.enqueue(std::move(job));
}

void ContentRenderService::publishPlaybackSource(ContentKey key, PlaybackReadSource source)
{
    if (!key.isValid()
        || source.contentSnapshot == nullptr
        || source.contentSnapshot->timeGrid == nullptr
        || source.contentSnapshot->timeGrid->empty())
        return;
    source.renderCache->setCanonicalSource(
        source.canonicalBuffer, source.firstCanonicalSample, source.nativeSource,
        source.contentSnapshot->timeGrid->isIdentity());
    source.timeStretchCache = &timeStretchCache_;
    playbackSources_.publish(key, source);
}

bool ContentRenderService::republishPlaybackSource(
    ContentKey key,
    std::shared_ptr<const EditableContentSnapshot> contentSnapshot)
{
    if (!contentSnapshot)
        return false;

    PlaybackReadSource current;
    if (!getPlaybackReadSource(key, current)
        || !current.canonicalBuffer
        || current.canonicalSampleRate <= 0.0)
        return false;

    current.contentSnapshot = std::move(contentSnapshot);
    publishPlaybackSource(key, std::move(current));
    return true;
}

bool ContentRenderService::getPlaybackReadSource(ContentKey key, PlaybackReadSource& out) const
{
    return playbackSources_.get(key, out);
}

bool ContentRenderService::getPlaybackReadSourceForRate(
    ContentKey key, double targetSampleRate, PlaybackReadSource& out) const
{
    if (!playbackSources_.getForRate(key, targetSampleRate, out))
        return false;
    // Identity views only: on-demand rate view for content whose cache was
    // created after the last bulk preparePlaybackSampleRate. Return value means
    // the source resolved; readiness is reported by renderCache->isPreparedRateReady.
    if (out.contentSnapshot->timeGrid->isIdentity())
        out.renderCache->prepareForPlaybackSampleRate(targetSampleRate);
    return true;
}

bool ContentRenderService::resolveRenderSource(ContentKey key, PlaybackReadSource& out) const
{
    // 保留 canonical 判定的原始极性：rate > 0 对 NaN 不等价。
    if (!getPlaybackReadSource(key, out))
        return false;
    return out.canonicalBuffer != nullptr && !(out.canonicalSampleRate <= 0.0);
}

bool ContentRenderService::submitRenderRequest(
    ContentKey key,
    const PlaybackReadSource& source,
    std::shared_ptr<const EditableContentSnapshot> snapshot,
    const std::vector<PlaybackSampleGeometry::SampleSpan>& ranges,
    bool lightPitchEnabled)
{
    RenderJob job;
    job.contentKey = key;
    job.renderCache = getOrCreateRenderCache(key);
    job.audioBuffer = source.canonicalBuffer;
    job.audioSampleRate = source.canonicalSampleRate;
    job.contentSnapshot = std::move(snapshot);
    job.contentRevision = job.contentSnapshot->contentRevision;
    job.lightPitchEnabled = lightPitchEnabled;

    return enqueueRender(std::move(job), ranges);
}

void ContentRenderService::removePlaybackSource(ContentKey key)
{
    pendingStage2Keys_.erase(key);
    playbackSources_.remove(key);
}

std::shared_ptr<RenderCache> ContentRenderService::getOrCreateRenderCache(ContentKey key)
{
    return renderCaches_.getOrCreate(key);
}

std::shared_ptr<RenderCache> ContentRenderService::getRenderCache(ContentKey key) const
{
    return renderCaches_.get(key);
}

void ContentRenderService::removeRenderCache(ContentKey key)
{
    pendingStage2Keys_.erase(key);
    auto cache = renderCaches_.get(key);
    if (cache != nullptr)
        renderWorker_.discardStage1Queue(cache.get());
    renderCaches_.remove(key);
    collectPlaybackSnapshots();
}

bool ContentRenderService::collectPlaybackSnapshots()
{
    bool pending = renderCaches_.collectPlaybackSnapshots();
    pending |= timeStretchCache_.collectPlaybackSnapshots();
    return pending;
}

void ContentRenderService::attachExecutionLease(ExecutionLease lease)
{
    lease.crs = this;
    renderWorker_.attachExecutionLease(std::move(lease));
    // 先装 lease 再推进代际：安装之后产生的 job 才带新代际。
    ProcessRenderRuntime::getInstance().advanceLeaseLane(leaseEpoch_);
    if (auto service = weak_from_this().lock())
    {
        ProcessRenderRuntime::getInstance().registerBackendChangeListener(service);
        backendListenerRegistered_ = true;
    }
}

void ContentRenderService::revokeExecutionLease(void* owner)
{
    // 先关准入：worker 锁下清 lease 与队列，此后不可能再复制出新 token 的旧 lease。
    renderWorker_.revokeExecutionLease(owner);
    // 再推进 lane 代际并唤醒域等待者。
    ProcessRenderRuntime::getInstance().advanceLeaseLane(leaseEpoch_);
    if (backendListenerRegistered_)
    {
        ProcessRenderRuntime::getInstance().unregisterBackendChangeListener(this);
        backendListenerRegistered_ = false;
    }
}

void ContentRenderService::waitExecutionLeaseSettled()
{
    renderWorker_.waitExecutionLeaseSettled();
}

void ContentRenderService::detachExecutionLease(void* owner)
{
    revokeExecutionLease(owner);
    waitExecutionLeaseSettled();
}

void ContentRenderService::setStateChangedCallback(std::function<void()> callback)
{
    renderWorker_.setStateChangedCallback(std::move(callback));
}

void ContentRenderService::notifyWorkStateChanged()
{
    renderWorker_.notifyStateChanged();
}

void ContentRenderService::notifyBackendChanged()
{
    renderWorker_.notifyBackendChanged();
}

bool ContentRenderService::enqueueRender(
    RenderJob job,
    const std::vector<PlaybackSampleGeometry::SampleSpan>& requestRanges)
{
    if (job.renderCache == nullptr
        || job.contentSnapshot == nullptr
        || job.audioBuffer == nullptr
        || requestRanges.empty())
        return false;

    // 即时提取 active-EQ Note 的样本保护范围（只保留 start/end，不复制
    // EqSettings），仅本调用栈内读取，不存储。用现有 TimeCoordinate floor/ceil
    // 表达 Note 覆盖范围，无新取整策略。Stage1 输入已固定 44.1kHz（CRS 播放源
    // canonical），Note 边界统一按 RenderCache::kSampleRate 换算，无第二采样率轴。
    std::vector<RenderChunkPlanner::ProtectedRange> protectedRanges;
    for (const auto& note : job.contentSnapshot->notes)
    {
        if (!note.eq.has_value() || !note.eq->active)
            continue;
        const int64_t protectedStart = TimeCoordinate::secondsToSamplesFloor(
            note.startTime, RenderCache::kSampleRate);
        const int64_t protectedEnd = TimeCoordinate::secondsToSamplesCeil(
            note.endTime, RenderCache::kSampleRate);
        if (protectedEnd <= protectedStart)
            continue;
        protectedRanges.push_back({protectedStart, protectedEnd});
    }

    // 完整计划：请求 [0, contentSampleCount) 得到全内容 chunk 几何（升序无重叠）。
    // silentGaps 与 notes 同源，直接用 snapshot 真相。
    const int64_t contentSampleCount = job.audioBuffer->getNumSamples();
    const auto chunkRanges = RenderChunkPlanner::selectChunksIntersectingRange(
        contentSampleCount,
        job.contentSnapshot->silentGaps,
        protectedRanges,
        0,
        contentSampleCount,
        RenderChunkPlanner::kRenderHopSize);
    if (chunkRanges.empty())
        return false;

    std::vector<RenderCache::PlannedChunk> fullPlan;
    fullPlan.reserve(chunkRanges.size());
    for (const auto& range : chunkRanges)
        fullPlan.push_back({range.startSample, range.endSampleExclusive});

    // A new Stage1 batch supersedes every derived Stage2 result once, not per chunk.
    // Only invalidate when state actually changed — a no-op reconcile must not destroy
    // existing TimeStretchCache entries.
    // reconcile 与 queue sync 在 RenderWorker 同一临界区内完成：worker 不可能
    // 在两者之间 claim 旧 queued job 并拿到 reconcile 后的新 targetRevision。
    bool stateChanged = false;
    renderWorker_.reconcileAndSyncStage1Queue(job, [&]() {
        const auto reconcileResult = job.renderCache->reconcileFullPlanAndRequest(
            fullPlan,
            requestRanges,
            job.contentSnapshot->contentRevision);

        stateChanged = reconcileResult.stateChanged;
        if (reconcileResult.stateChanged)
            timeStretchCache_.invalidate(job.contentKey);
    });
    return stateChanged;
}

void ContentRenderService::pauseRenderWorker()
{
    renderWorker_.pause();
}

void ContentRenderService::resumeRenderWorker()
{
    renderWorker_.resume();
}

void ContentRenderService::drainRenderWorker()
{
    renderWorker_.drain();
    collectPlaybackSnapshots();
}

std::size_t ContentRenderService::renderQueueDepth() const noexcept
{
    return renderWorker_.queueDepth();
}

int ContentRenderService::renderInFlight() const noexcept
{
    return renderWorker_.inFlight();
}

std::shared_ptr<SoundTouchStretcher> ContentRenderService::getStretcher(
    ContentKey key, double sampleRate, int channels)
{
    return stretchers_.getOrCreate(key, sampleRate, channels);
}

void ContentRenderService::removeStretcher(ContentKey key)
{
    stretchers_.remove(key);
}

void ContentRenderService::clearAll()
{
    playbackSources_.clear();
    pendingStage2Keys_.clear();
    renderWorker_.discardStage1Queue(nullptr);
    renderCaches_.clear();
    stretchers_.clear();
    timeStretchCache_.clear();
    collectPlaybackSnapshots();
}

void ContentRenderService::preparePlaybackSampleRate(double targetSr)
{
    for (const auto& cache : renderCaches_.getCaches())
        cache->prepareForPlaybackSampleRate(targetSr);
    timeStretchCache_.prepareForPlaybackSampleRate(targetSr);
    collectPlaybackSnapshots();
}

} // namespace OpenTune
