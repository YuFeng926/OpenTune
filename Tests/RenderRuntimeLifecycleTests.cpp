#include "../Source/Render/ContentRenderService.h"
#include "../Source/Render/RenderChunkPlanner.h"
#include "../Source/Render/Stage2Request.h"
#include "../Source/Render/Stage2TimeStretchRebuilder.h"
#include "../Source/Inference/TimeStretchCache.h"
#include "../Source/Inference/VocoderInferenceService.h"
#include "../Source/Runtime/ProcessRenderRuntime.h"
#include "../Source/Utils/PlaybackAudioReader.h"
#include "TestAccess.h"
#include "LifecycleTestTrace.h"
#include "LifecycleWatchdog.h"
#include "../Source/Utils/PlaybackSampleGeometry.h"
#include <juce_events/juce_events.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <vector>

namespace OpenTune
{
// 测试专用队列观测：生产代码不引用本测试符号，friend 声明只开放队列/索引读取。
struct RenderWorkerQueueTestAccess
{
    template <typename Visitor>
    static void forEachQueued(RenderWorker& worker, Visitor&& visitor)
    {
        std::lock_guard<std::mutex> lk(worker.mutex_);
        for (const auto& job : worker.queue_)
            visitor(job);
    }

    static bool indexesEmpty(RenderWorker& worker)
    {
        std::lock_guard<std::mutex> lk(worker.mutex_);
        return worker.stage1Index_.empty() && worker.stage2Index_.empty();
    }

    static bool stage1IndexEmpty(RenderWorker& worker)
    {
        std::lock_guard<std::mutex> lk(worker.mutex_);
        return worker.stage1Index_.empty();
    }

    static bool stage2InFlightEmpty(RenderWorker& worker)
    {
        std::lock_guard<std::mutex> lk(worker.mutex_);
        return worker.stage2InFlight_.empty();
    }
};
}

void* operator new(std::size_t size)
{
    void* ptr = std::malloc(size == 0 ? 1 : size);
    if (!ptr)
        throw std::bad_alloc{};
    if (auto* probe = OpenTune::RenderCommitProbe::active)
        probe->allocations += probe->inDomainLock;
    return ptr;
}

void operator delete(void* ptr) noexcept
{
    if (auto* probe = OpenTune::RenderCommitProbe::active; probe && ptr != nullptr) {
        probe->lockedDeletes += probe->inDomainLock;
        if (ptr == probe->oldPreparedPcm) {
            ++probe->releasedOldPrepared;
            probe->oldPreparedPcm = nullptr;
        }
        if (ptr == probe->oldCanonicalPcm) {
            ++probe->releasedOldCanonical;
            probe->oldCanonicalPcm = nullptr;
        }
        if (ptr == probe->candidatePcm) {
            ++probe->releasedCandidate;
            probe->candidatePcm = nullptr;
        }
    }
    std::free(ptr);
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete[](void* ptr) noexcept { ::operator delete(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { ::operator delete(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { ::operator delete(ptr); }

static thread_local OpenTune::RenderCommitProbe* pauseAtSrc = nullptr;

void OpenTune::recordRenderCommitSrcHook() noexcept
{
    if (auto* pause = pauseAtSrc) {
        pauseAtSrc = nullptr;
        pause->candidateReady.signal();
        pause->resume.wait();
    }
    if (auto* probe = OpenTune::RenderCommitProbe::active) {
        ++probe->srcCalls;
        probe->lockedSrcCalls += probe->inDomainLock;
    }
}

void OpenTune::recordRenderCommitCandidatePcmHook(const float* pcm) noexcept
{
    if (auto* probe = OpenTune::RenderCommitProbe::active)
        probe->candidatePcm = pcm;
}

void OpenTune::RenderCommitProbe::installDomain(ProcessRenderRuntime& runtime)
{
    auto domain = std::make_unique<VocoderInferenceService>(nullptr);
    std::lock_guard lock(runtime.vocoderMutex_);
    runtime.vocoderDomain_ = std::move(domain);
    runtime.vocoderState_ = ProcessRenderRuntime::VocoderState::Ready;
    ++runtime.vocoderEpoch_;
}

uint64_t OpenTune::RenderCommitProbe::retire(ProcessRenderRuntime& runtime)
{
    runtime.retireVocoderDomain();
    std::lock_guard lock(runtime.vocoderMutex_);
    return runtime.vocoderEpoch_;
}

namespace
{
bool checkRenderContract(bool value, const char* reason)
{
    if (! value)
        std::fprintf(stderr, "{\"event\":\"render_cache_contract\",\"result\":\"failure\",\"reason\":\"%s\"}\n", reason);
    return value;
}

OpenTune::RenderCache::ChunkRenderResult runChunkCompletion(
    OpenTune::RenderCache& cache,
    int64_t startSample,
    int64_t endSampleExclusive,
    std::optional<std::vector<float>> audio,
    uint64_t revision)
{
    auto transaction = cache.prepareChunkCompletion(
        startSample, endSampleExclusive, revision, std::move(audio));
    transaction.commit();
    return transaction.finish();
}

bool runRenderCacheCompletionContract()
{
    OpenTune::RenderCache cache;
    const std::vector<float> audio(256, 1.0f);

    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
    auto jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1, "success_pending_setup_failed"))
        return false;
    const auto pendingRevision = jobs.front().targetRevision;
    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
    jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1
                                  && jobs.front().targetRevision == pendingRevision
                                  && cache.claimPendingJob(jobs.front()),
                              "duplicate_full_plan_lost_pending_claim"))
        return false;
    if (! checkRenderContract(runChunkCompletion(cache, 0, 256, std::vector<float>(audio),
                                                  jobs.front().targetRevision)
                                  == OpenTune::RenderCache::ChunkRenderResult::Published,
                              "success_completion_failed")
        || ! checkRenderContract(cache.getChunkStats().idle == 1, "success_state_not_idle"))
        return false;

    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 2);
    jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1 && cache.claimPendingJob(jobs.front()), "old_revision_claim_failed"))
        return false;
    if (! checkRenderContract(runChunkCompletion(cache, 0, 256, std::vector<float>(audio),
                                                  jobs.front().targetRevision - 1)
                                  == OpenTune::RenderCache::ChunkRenderResult::Stale,
                              "old_revision_accepted")
        || ! checkRenderContract(cache.getChunkStats().running == 1, "old_revision_changed_state")
        || ! checkRenderContract(runChunkCompletion(cache, 0, 256, std::vector<float>(audio),
                                                     jobs.front().targetRevision)
                                  == OpenTune::RenderCache::ChunkRenderResult::Published,
                                 "current_revision_completion_failed")
        || ! checkRenderContract(cache.getChunkStats().idle == 1, "current_revision_state_not_idle"))
        return false;

    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 3);
    jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1 && cache.claimPendingJob(jobs.front()), "failure_claim_failed"))
        return false;
    const auto failureRevision = jobs.front().targetRevision;
    if (! checkRenderContract(cache.completeChunkRenderFailure(0, failureRevision), "first_failure_not_accepted")
        || ! checkRenderContract(! cache.completeChunkRenderFailure(0, failureRevision), "repeated_failure_accepted")
        || ! checkRenderContract(cache.getChunkStats().failed == 1, "failure_state_not_failed"))
        return false;

    cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 4);
    jobs = cache.getPendingJobs();
    if (! checkRenderContract(jobs.size() == 1 && cache.claimPendingJob(jobs.front()), "blank_claim_failed"))
        return false;
    const auto blankRevision = jobs.front().targetRevision;
    if (! checkRenderContract(
            runChunkCompletion(cache, 0, 256, std::nullopt, blankRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Published,
            "first_blank_not_accepted")
        || ! checkRenderContract(
            runChunkCompletion(cache, 0, 256, std::nullopt, blankRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Stale,
            "repeated_blank_accepted")
        || ! checkRenderContract(cache.getChunkStats().blank == 1, "blank_state_not_blank"))
        return false;

    return checkRenderContract(cache.isCanonicalSettled(), "completion_contract_not_settled");
}

bool runVocoderInferenceErrorMappingContract()
{
    const std::string ortTermination =
        "Exiting due to terminate flag being set to true.";
    const auto cancelledError = OpenTune::VocoderInferenceService::mapInferenceException(
        ortTermination);
    if (!checkRenderContract(cancelledError.code == OpenTune::ErrorCode::OperationCancelled,
                             "ort_termination_not_cancelled")
        || !checkRenderContract(cancelledError.message == ortTermination,
                                "ort_termination_reason_lost"))
        return false;

    const auto failedError = OpenTune::VocoderInferenceService::mapInferenceException(
        "DirectML device execution failed");
    return checkRenderContract(failedError.code == OpenTune::ErrorCode::ModelInferenceFailed,
                               "ordinary_error_classified_cancelled")
        && checkRenderContract(failedError.message == "DirectML device execution failed",
                               "ordinary_error_reason_lost");
}

bool runTimeStretchCacheInvalidationContract()
{
    const size_t baseline = OpenTune::RenderCache::globalCacheCurrentBytes().load(
        std::memory_order_acquire);
    OpenTune::TimeStretchCache cache;
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 924, 0};
    const uint32_t oldGeneration = cache.beginBuild(key);
    cache.invalidate(key);
    cache.store(key, std::vector<float>(256, 1.0f), 1, 1, 44100.0, oldGeneration);

    juce::AudioBuffer<float> destination(1, 256);
    destination.clear();
    const int readSamples = cache.sliceCanonicalForOutputRange(
        key, 1, 1, 0, destination, 0, 256);
    return checkRenderContract(
        readSamples == 0
            && OpenTune::RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire)
                == baseline,
        "invalidated_time_stretch_build_was_published");
}

bool runTimeStretchCacheMultiRateContract()
{
    using namespace OpenTune;
    const auto baseline = RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire);
    const ContentKey key{DomainKind::StandaloneClip, 925, 0};
    std::vector<float> audio(512);
    for (size_t i = 0; i < audio.size(); ++i)
        audio[i] = 0.1f + 0.25f * std::sin(0.1f * static_cast<float>(i));
    const auto slice = [&](TimeStretchCache& cache, double rate, int count,
                           std::vector<float>& out) {
        juce::AudioBuffer<float> destination(1, count);
        destination.clear();
        const int got = cache.sliceForOutputRange(key, 5, 7, 0, destination, 0, count, rate);
        out.assign(destination.getReadPointer(0), destination.getReadPointer(0) + count);
        return got;
    };
    bool ok = false;
    {
        TimeStretchCache multi;
        const uint32_t generation = multi.beginBuild(key);
        multi.store(key, audio, 5, 7, 44100.0, generation);
        multi.prepareForPlaybackSampleRate(48000.0);
        multi.prepareForPlaybackSampleRate(44100.0);
        multi.prepareForPlaybackSampleRate(48000.0);

        TimeStretchCache reference48;
        reference48.prepareForPlaybackSampleRate(48000.0);
        const uint32_t referenceGeneration = reference48.beginBuild(key);
        reference48.store(key, audio, 5, 7, 44100.0, referenceGeneration);

        const int samples48 = static_cast<int>(TimeCoordinate::roundHalfUpToInt64(
            static_cast<double>(audio.size()) * 48000.0 / 44100.0));
        std::vector<float> multi48, referenceOut48, multi44;
        const int gotMulti48 = slice(multi, 48000.0, samples48, multi48);
        const int gotReference48 = slice(reference48, 48000.0, samples48, referenceOut48);
        const int gotMulti44 = slice(multi, 44100.0, static_cast<int>(audio.size()), multi44);
        ok = gotMulti48 == samples48 && gotReference48 == samples48
            && gotMulti44 == static_cast<int>(audio.size())
            && multi48 == referenceOut48 && multi44 == audio;
    }
    return checkRenderContract(
        ok && RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "time_stretch_cache_multi_rate_contract");
}

bool runPublisherPreparedDryRateContract()
{
    using namespace OpenTune;
    const auto baseline = RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire);
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 512);
    pcm->clear();
    const NativePcmSource native{pcm, 44100.0, 0, 1};
    ContentRenderService service;
    const ContentKey firstKey{DomainKind::StandaloneClip, 951, 0};
    const ContentKey secondKey{DomainKind::StandaloneClip, 952, 0};
    auto snapshot = std::make_shared<EditableContentSnapshot>();
    snapshot->contentRevision = 1;
    snapshot->timeGrid = TimeGridSnapshot::makeIdentity(1.0);
    const auto publish = [&](ContentKey key) {
        PlaybackReadSource source;
        source.contentSnapshot = snapshot;
        source.renderCache = service.getOrCreateRenderCache(key);
        source.nativeSource = native;
        source.canonicalBuffer = pcm;
        source.canonicalSampleRate = 44100.0;
        source.firstCanonicalSample = 0;
        service.publishPlaybackSource(key, source);
    };
    publish(firstKey);
    publish(secondKey);

    bool ok = false;
    size_t sharedBytes = baseline;
    {
        PlaybackReadSource raw;
        PlaybackReadSource first48, second48, first441;
        ok = service.getPlaybackReadSource(firstKey, raw)
            && !raw.preparedDry.buffer && raw.preparedDry.sampleRate == 0.0
            && service.getPlaybackReadSourceForRate(firstKey, 48000.0, first48)
            && service.getPlaybackReadSourceForRate(secondKey, 48000.0, second48)
            && service.getPlaybackReadSourceForRate(firstKey, 44100.0, first441)
            && first48.preparedDry.buffer != nullptr
            && first48.preparedDry.sampleRate == 48000.0
            && first48.preparedDry.buffer == second48.preparedDry.buffer
            && first441.preparedDry.buffer == native.buffer
            && first441.preparedDry.buffer != first48.preparedDry.buffer;
        sharedBytes = RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire);
        ok = ok && sharedBytes > baseline;
        service.removePlaybackSource(firstKey);
        ok = ok && RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire)
                == sharedBytes;
        service.removePlaybackSource(secondKey);
        ok = ok && RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire)
                == sharedBytes;
    }
    ok = ok && RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire) == baseline;
    return checkRenderContract(ok, "publisher_rate_dry_share_and_release_contract");
}

bool runMultiRateRenderCacheContract()
{
    using namespace OpenTune;
    using Access = RenderCacheLifecycleTestAccess;
    using Result = RenderCache::ChunkRenderResult;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 512);
    for (int i = 0; i < pcm->getNumSamples(); ++i)
        pcm->setSample(0, i, 0.125f + 0.001f * static_cast<float>(i));
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};
    const std::vector<RenderCache::PlannedChunk> plan{{0, 256}, {256, 512}};
    const auto build = [&](std::initializer_list<double> rates) {
        auto cache = std::make_shared<RenderCache>();
        cache->setCanonicalSource(pcm, 0, native, true);
        cache->reconcileFullPlanAndRequest(plan, {{0, 512}}, 1);
        const auto jobs = cache->getPendingJobs();
        bool prepared = jobs.size() == 2;
        for (size_t i = 0; prepared && i < jobs.size(); ++i) {
            prepared = cache->claimPendingJob(jobs[i])
                && runChunkCompletion(*cache, jobs[i].startSample, jobs[i].endSampleExclusive,
                                      std::vector<float>(256, i == 0 ? 1.0f : 2.0f),
                                      jobs[i].targetRevision) == Result::Published;
        }
        for (double rate : rates)
            prepared = prepared && cache->prepareForPlaybackSampleRate(rate);
        return prepared ? cache : nullptr;
    };
    bool ok = false;
    {
        auto multi = build({48000.0, RenderCache::kSampleRate});
        auto only48 = build({48000.0});
        auto only44 = build({RenderCache::kSampleRate});
        ok = multi != nullptr && only48 != nullptr && only44 != nullptr;
        if (ok) {
            const auto multiPlayback = Access::readPlayback(*multi);
            const auto ref48 = Access::readPlayback(*only48);
            const auto ref44 = Access::readPlayback(*only44);
            const auto multi48 = multiPlayback->prepared.find(48000.0);
            const auto multi44 = multiPlayback->prepared.find(RenderCache::kSampleRate);
            const auto r48 = ref48->prepared.find(48000.0);
            const auto r44 = ref44->prepared.find(RenderCache::kSampleRate);
            ok = multiPlayback->prepared.size() == 2
                && multi48 != multiPlayback->prepared.end() && multi48->second.ready
                && multi44 != multiPlayback->prepared.end() && multi44->second.ready
                && r48 != ref48->prepared.end() && r48->second.ready
                && r44 != ref44->prepared.end() && r44->second.ready
                && multi48->second.prepared->chunks.size() == 2
                && multi44->second.prepared->chunks.size() == 2
                && r48->second.prepared->chunks.size() == 2
                && r44->second.prepared->chunks.size() == 2;
            for (size_t i = 0; ok && i < 2; ++i) {
                ok = *multi48->second.prepared->chunks[i].audio
                        == *r48->second.prepared->chunks[i].audio
                    && *multi44->second.prepared->chunks[i].audio
                        == *r44->second.prepared->chunks[i].audio;
            }
            const auto* held = multiPlayback.get();
            ok = ok && multi->prepareForPlaybackSampleRate(48000.0)
                && multi->prepareForPlaybackSampleRate(RenderCache::kSampleRate)
                && Access::readPlayback(*multi).get() == held
                && multi->isPreparedRateReady(48000.0)
                && multi->isPreparedRateReady(RenderCache::kSampleRate);
        }
    }
    return checkRenderContract(
        ok && RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "multi_rate_prepared_views_contract");
}
}

bool runRenderCacheCapacityContract()
{
    auto& limit = OpenTune::RenderCache::renderCachePcmLimitBytes();
    const size_t oldLimit = limit.load(std::memory_order_acquire);
    const size_t baseline = OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    constexpr size_t expectedDefaultLimit = static_cast<size_t>(6) * 1024 * 1024 * 1024;
    bool passed = checkRenderContract(
        OpenTune::RenderCache::kDefaultRenderCachePcmLimitBytes == expectedDefaultLimit
            && oldLimit == expectedDefaultLimit,
        "default_pcm_budget_not_6_gib");

    const auto completeChunk = [](OpenTune::RenderCache& cache,
                                  int64_t startSample,
                                  int64_t endSampleExclusive,
                                  uint64_t contentRevision,
                                  float sample) {
        cache.reconcileFullPlanAndRequest(
            {{startSample, endSampleExclusive}}, {{startSample, endSampleExclusive}}, contentRevision);
        const auto jobs = cache.getPendingJobs();
        if (jobs.size() != 1 || !cache.claimPendingJob(jobs.front()))
            return false;
        return runChunkCompletion(
                   cache,
                   startSample,
                   endSampleExclusive,
                   std::vector<float>(static_cast<size_t>(endSampleExclusive - startSample), sample),
                   jobs.front().targetRevision)
            == OpenTune::RenderCache::ChunkRenderResult::Published;
    };

    // 生产顺序前置：publishPlaybackSource（setCanonicalSource）在任何 chunk 渲染
    // 之前把 canonical 源挂到 cache（PluginProcessor 与 ARA DocumentController 均
    // 先 republish 再入队）。prepare+settle 组合依赖该前置：无源时结算触发的
    // prepared rebuild 缺少 native PCM 而失败回滚。下面的 prepare 块按生产契约
    // 建立真实源；不走 prepare 的裸 cache 块保持现状（无 rate 视图，结算走别名路径）。
    auto canonicalPcm = std::make_shared<juce::AudioBuffer<float>>(1, 4096);
    for (int i = 0; i < canonicalPcm->getNumSamples(); ++i)
        canonicalPcm->setSample(0, i, 0.5f);
    auto nativePcm = std::make_shared<juce::AudioBuffer<float>>(1, 4096);
    for (int i = 0; i < nativePcm->getNumSamples(); ++i)
        nativePcm->setSample(0, i, 0.25f);
    OpenTune::NativePcmSource nativeSource;
    nativeSource.buffer = nativePcm;
    nativeSource.sampleRate = OpenTune::RenderCache::kSampleRate;
    nativeSource.firstSourceSample = 0;
    nativeSource.audioRevision = 1;

    {
        limit.store(baseline + 1024, std::memory_order_release);
        OpenTune::RenderCache cache;
        const std::vector<OpenTune::RenderCache::PlannedChunk> firstPlan{{0, 256}};
        cache.reconcileFullPlanAndRequest(firstPlan, {{0, 256}}, 1);
        const auto firstJob = cache.getPendingJobs();
        passed = passed && firstJob.size() == 1 && cache.claimPendingJob(firstJob.front());
        if (passed)
        {
            std::vector<float> firstAudio(256, 1.0f);
            passed = passed && runChunkCompletion(
                                     cache, 0, 256, std::move(firstAudio),
                                     firstJob.front().targetRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Published;
        }

        const std::vector<OpenTune::RenderCache::PlannedChunk> expandedPlan{{0, 256}, {256, 512}};
        cache.reconcileFullPlanAndRequest(expandedPlan, {{0, 512}}, 1);
        const auto secondJob = cache.getPendingJobs();
        passed = passed && secondJob.size() == 1 && cache.claimPendingJob(secondJob.front());
        if (passed)
        {
            std::vector<float> secondAudio(256, 2.0f);
            passed = passed && runChunkCompletion(
                                     cache, 256, 512, std::move(secondAudio),
                                     secondJob.front().targetRevision)
                == OpenTune::RenderCache::ChunkRenderResult::MemoryLimitExceeded;
            // canonical 预算拒绝发生在写 chunk 之前：claim 必须仍是 Running。
            const auto rejectedStats = cache.getChunkStats();
            passed = passed && rejectedStats.running == 1 && rejectedStats.idle == 1
                && rejectedStats.failed == 0;
            passed = passed && cache.completeChunkRenderFailure(
                secondJob.front().startSample, secondJob.front().targetRevision);
            const auto stats = cache.getChunkStats();
            passed = passed && stats.idle == 1 && stats.failed == 1;
        }
        passed = passed
            && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                == baseline + 1024;
    }

    passed = passed
        && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline;

    {
        limit.store(baseline + 8192, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.setCanonicalSource(canonicalPcm, 0, nativeSource, true);
        using OpenTune::TimeCoordinate::roundHalfUpToInt64;
        const int preparedSamples = static_cast<int>(roundHalfUpToInt64(
            static_cast<double>(256) * 48000.0 / OpenTune::RenderCache::kSampleRate));
        cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
        const auto job = cache.getPendingJobs();
        passed = passed && job.size() == 1 && cache.claimPendingJob(job.front());
        if (passed)
        {
            std::vector<float> audio(256, 1.0f);
            passed = passed && runChunkCompletion(
                                     cache, 0, 256, std::move(audio), job.front().targetRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Published;
            const bool prepared = cache.prepareForPlaybackSampleRate(48000.0);
            const size_t preparedBytes =
                OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
            juce::AudioBuffer<float> previousPrepared(1, preparedSamples);
            previousPrepared.clear();
            cache.overlayPreparedAudio(previousPrepared, 0, preparedSamples, 0, 48000, 1);
            bool previousPreparedNonZero = false;
            for (int i = 0; i < preparedSamples; ++i)
                previousPreparedNonZero = previousPreparedNonZero
                    || previousPrepared.getSample(0, i) != 0.0f;
            passed = passed && prepared && preparedBytes > baseline + 1024
                && previousPreparedNonZero;

            limit.store(preparedBytes, std::memory_order_release);
            const bool rejected = !cache.prepareForPlaybackSampleRate(32000.0);
            juce::AudioBuffer<float> destination(1, preparedSamples);
            destination.clear();
            cache.overlayPreparedAudio(destination, 0, preparedSamples, 0, 48000, 1);
            passed = passed
                && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                    == preparedBytes
                && rejected
                && destination.getSample(0, 0) != 0.0f;

            limit.store(preparedBytes + 1024, std::memory_order_release);
            cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 2);
            const auto rebuiltJob = cache.getPendingJobs();
            passed = passed && rebuiltJob.size() == 1 && cache.claimPendingJob(rebuiltJob.front());
            if (passed)
            {
                // canonical 结算不被 prepared 预算拒绝阻止；该 rate 视图保留旧 PCM 并标未就绪。
                std::vector<float> rebuiltAudio(256, 2.0f);
                passed = passed && runChunkCompletion(
                                         cache, 0, 256, std::move(rebuiltAudio),
                                         rebuiltJob.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published;
                const auto settledStats = cache.getChunkStats();
                juce::AudioBuffer<float> canonical(1, 256);
                canonical.clear();
                cache.overlayCanonicalAudio(canonical, 0, 256, 0);
                juce::AudioBuffer<float> preparedOverlay(1, preparedSamples);
                preparedOverlay.clear();
                cache.overlayPreparedAudio(preparedOverlay, 0, preparedSamples, 0, 48000, 1);
                bool preparedUnchanged = true;
                for (int i = 0; i < preparedSamples; ++i)
                    preparedUnchanged = preparedUnchanged
                        && preparedOverlay.getSample(0, i) == previousPrepared.getSample(0, i);
                passed = passed && settledStats.running == 0 && settledStats.idle == 1
                    && canonical.getSample(0, 0) == 2.0f
                    && preparedUnchanged
                    && !cache.isPreparedRateReady(48000.0)
                    // 旧 prepared 视图的 dependencies 仍持有旧 canonical chunk（1024B），
                    // 加上新 canonical chunk（1024B）：preparedBytes + 1024。
                    && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                        == preparedBytes + 1024;
                // 预算仍不足时同率 prepare 重试失败且不换 root；恢复预算后重建成功。
                const auto beforeRetry =
                    OpenTune::RenderCacheLifecycleTestAccess::readPlayback(cache).get();
                passed = passed && !cache.prepareForPlaybackSampleRate(48000.0)
                    && OpenTune::RenderCacheLifecycleTestAccess::readPlayback(cache).get()
                        == beforeRetry
                    && !cache.isPreparedRateReady(48000.0);
                limit.store(oldLimit, std::memory_order_release);
                passed = passed && cache.prepareForPlaybackSampleRate(48000.0)
                    && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                        == preparedBytes;
                {
                    const auto playback =
                        OpenTune::RenderCacheLifecycleTestAccess::readPlayback(cache);
                    const auto viewIt = playback->prepared.find(48000.0);
                    passed = passed && viewIt != playback->prepared.end()
                        && viewIt->second.ready
                        && viewIt->second.prepared->chunks.size() == 1
                        && viewIt->second.prepared->frozenRevision == 2;
                }
            }
        }
    }

    passed = passed
        && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline;

    // Blank 完成的 prepared 预算拒绝：先用 Audio 完成建立旧 canonical 与旧 prepared，
    // 再把同一 chunk 重新 claim 为 Blank；prepared 重建失败不阻止 canonical 结算，
    // 旧 prepared 视图保留并标未就绪（静音新代际而非只播干声）。
    {
        limit.store(baseline + 65536, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.setCanonicalSource(canonicalPcm, 0, nativeSource, true);
        using OpenTune::TimeCoordinate::roundHalfUpToInt64;
        const int preparedSamples = static_cast<int>(roundHalfUpToInt64(
            static_cast<double>(512) * 48000.0 / OpenTune::RenderCache::kSampleRate));
        const std::vector<OpenTune::RenderCache::PlannedChunk> plan{{0, 256}, {256, 512}};
        cache.reconcileFullPlanAndRequest(plan, {{0, 512}}, 1);
        auto jobs = cache.getPendingJobs();
        passed = passed && checkRenderContract(jobs.size() == 2, "blank_prepared_setup_failed");
        if (passed)
        {
            passed = passed && cache.claimPendingJob(jobs.front())
                && runChunkCompletion(cache, jobs.front().startSample,
                                      jobs.front().endSampleExclusive,
                                      std::vector<float>(256, 1.0f), jobs.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published
                && cache.claimPendingJob(jobs.back())
                && runChunkCompletion(cache, jobs.back().startSample,
                                      jobs.back().endSampleExclusive,
                                      std::vector<float>(256, 2.0f), jobs.back().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published
                && cache.prepareForPlaybackSampleRate(48000.0);
        }
        juce::AudioBuffer<float> previousPrepared(1, preparedSamples);
        previousPrepared.clear();
        bool previousPreparedNonZero = false;
        if (passed)
        {
            cache.overlayPreparedAudio(previousPrepared, 0, preparedSamples, 0, 48000, 1);
            for (int i = 0; i < preparedSamples; ++i)
                previousPreparedNonZero = previousPreparedNonZero
                    || previousPrepared.getSample(0, i) != 0.0f;
        }
        passed = passed && previousPreparedNonZero;

        // 新一代：同一计划，旧 audio 与旧可听快照保留，两个 chunk 重新入队。
        cache.reconcileFullPlanAndRequest(plan, {{0, 512}}, 2);
        auto nextJobs = cache.getPendingJobs();
        passed = passed && checkRenderContract(nextJobs.size() == 2,
                                              "blank_prepared_requeue_failed");
        const auto findJob = [](const std::vector<OpenTune::RenderCache::PendingJob>& list,
                                int64_t startSample) {
            for (const auto& job : list)
                if (job.startSample == startSample)
                    return job;
            return OpenTune::RenderCache::PendingJob{};
        };

        // 先把另一 chunk 结算到新代际，使 Blank 完成时 canonical 仍 settled 且非空，
        // 这样 prepared 重建必然需要新的预算。
        const auto settledJob = findJob(nextJobs, 256);
        passed = passed && cache.claimPendingJob(settledJob)
            && runChunkCompletion(cache, settledJob.startSample, settledJob.endSampleExclusive,
                                  std::vector<float>(256, 3.0f), settledJob.targetRevision)
                == OpenTune::RenderCache::ChunkRenderResult::Published;

        const auto blankJob = findJob(nextJobs, 0);
        passed = passed && cache.claimPendingJob(blankJob);
        const size_t beforeBlankBytes =
            OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        limit.store(beforeBlankBytes, std::memory_order_release);
        passed = passed && runChunkCompletion(cache, blankJob.startSample,
                                              blankJob.endSampleExclusive, std::nullopt,
                                              blankJob.targetRevision)
            == OpenTune::RenderCache::ChunkRenderResult::Published;

        juce::AudioBuffer<float> canonical(1, 512);
        canonical.clear();
        cache.overlayCanonicalAudio(canonical, 0, 512, 0);
        juce::AudioBuffer<float> preparedOverlay(1, preparedSamples);
        preparedOverlay.clear();
        cache.overlayPreparedAudio(preparedOverlay, 0, preparedSamples, 0, 48000, 1);
        bool preparedUnchanged = true;
        for (int i = 0; i < preparedSamples; ++i)
            preparedUnchanged = preparedUnchanged
                && preparedOverlay.getSample(0, i) == previousPrepared.getSample(0, i);
        const auto settledStats = cache.getChunkStats();
        passed = passed && settledStats.running == 0 && settledStats.blank == 1
            && settledStats.idle == 1
            && canonical.getSample(0, 0) == 0.0f
            && canonical.getSample(0, 256) == 3.0f
            && preparedUnchanged
            && !cache.isPreparedRateReady(48000.0);

        // 预算恢复后同率 prepare 按新 canonical 重建，仅保留有效 chunk。
        limit.store(oldLimit, std::memory_order_release);
        passed = passed && cache.prepareForPlaybackSampleRate(48000.0);
        {
            const auto playback =
                OpenTune::RenderCacheLifecycleTestAccess::readPlayback(cache);
            const auto viewIt = playback->prepared.find(48000.0);
            passed = passed && viewIt != playback->prepared.end() && viewIt->second.ready
                && viewIt->second.prepared->chunks.size() == 1
                && viewIt->second.prepared->frozenRevision == 2;
        }
    }

    passed = passed
        && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline;

    {
        limit.store(baseline + 32768, std::memory_order_release);
        OpenTune::RenderCacheRegistry registry;
        const OpenTune::ContentKey removedKey{OpenTune::DomainKind::StandaloneClip, 920, 0};
        auto removedCache = registry.getOrCreate(removedKey);
        passed = checkRenderContract(
            removedCache != nullptr && completeChunk(*removedCache, 0, 256, 1, 1.0f),
            "registry_remove_pcm_setup_failed") && passed;
        passed = checkRenderContract(
            OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                == baseline + 256 * sizeof(float),
            "registry_remove_pcm_not_tracked") && passed;
        registry.remove(removedKey);
        passed = checkRenderContract(
            registry.get(removedKey) == nullptr
                && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                    == baseline,
            "registry_remove_did_not_clear_pcm") && passed;

        const OpenTune::ContentKey firstClearKey{OpenTune::DomainKind::StandaloneClip, 921, 0};
        const OpenTune::ContentKey secondClearKey{OpenTune::DomainKind::StandaloneClip, 922, 0};
        auto firstCache = registry.getOrCreate(firstClearKey);
        auto secondCache = registry.getOrCreate(secondClearKey);
        passed = checkRenderContract(
            firstCache != nullptr && secondCache != nullptr
                && completeChunk(*firstCache, 0, 256, 1, 1.0f)
                && completeChunk(*secondCache, 0, 256, 1, 2.0f),
            "registry_clear_pcm_setup_failed") && passed;
        registry.clear();
        passed = checkRenderContract(
            registry.get(firstClearKey) == nullptr && registry.get(secondClearKey) == nullptr
                && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                    == baseline,
            "registry_clear_did_not_clear_pcm") && passed;

        const OpenTune::ContentKey staleKey{OpenTune::DomainKind::StandaloneClip, 923, 0};
        auto staleCache = registry.getOrCreate(staleKey);
        staleCache->reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
        const auto staleJobs = staleCache->getPendingJobs();
        const bool staleClaimed = staleJobs.size() == 1
            && staleCache->claimPendingJob(staleJobs.front());
        registry.remove(staleKey);
        passed = checkRenderContract(
            staleClaimed
                && runChunkCompletion(
                       *staleCache, 0, 256, std::vector<float>(256, 1.0f),
                       staleJobs.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Stale,
            "cleared_cache_accepted_claimed_completion") && passed;
    }
    passed = checkRenderContract(
        OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "registry_cleanup_counter_not_at_baseline") && passed;

    {
        limit.store(baseline + 65536, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.setCanonicalSource(canonicalPcm, 0, nativeSource, true);
        const std::vector<OpenTune::RenderCache::PlannedChunk> plan{{0, 256}, {256, 512}};
        cache.reconcileFullPlanAndRequest(plan, {{0, 512}}, 1);
        auto jobs = cache.getPendingJobs();
        bool ready = jobs.size() == 2;
        for (const auto& job : jobs)
        {
            ready = ready && cache.claimPendingJob(job);
            if (ready)
            {
                const float sample = job.startSample == 0 ? 1.0f : 2.0f;
                ready = runChunkCompletion(
                            cache,
                            job.startSample,
                            job.endSampleExclusive,
                            std::vector<float>(static_cast<size_t>(job.endSampleExclusive - job.startSample), sample),
                            job.targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published;
            }
        }
        ready = ready && cache.prepareForPlaybackSampleRate(48000.0);
        passed = checkRenderContract(ready, "local_edit_prepared_setup_failed") && passed;

        if (ready)
        {
            const size_t bytesBeforeEdit =
                OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
            using OpenTune::TimeCoordinate::roundHalfUpToInt64;
            const int64_t preparedFirstEnd = roundHalfUpToInt64(
                static_cast<double>(256) * 48000.0 / OpenTune::RenderCache::kSampleRate);
            const int64_t preparedPlanEnd = roundHalfUpToInt64(
                static_cast<double>(512) * 48000.0 / OpenTune::RenderCache::kSampleRate);
            const int64_t preparedChunkStart = preparedFirstEnd;
            // Both adjacent canonical chunks intersect the other chunk's real
            // FIR support, so the local edit invalidates and rebuilds both
            // prepared chunks. Their output lengths are Q(globalEnd) spans.
            const size_t changedChunkPcmBytes =
                static_cast<size_t>(preparedFirstEnd) * sizeof(float);
            const size_t neighborChunkPcmBytes =
                static_cast<size_t>(preparedPlanEnd - preparedFirstEnd) * sizeof(float);
            const size_t rebuildPeakBytes = bytesBeforeEdit + 256 * sizeof(float)
                + changedChunkPcmBytes + neighborChunkPcmBytes;
            limit.store(rebuildPeakBytes, std::memory_order_release);

            cache.reconcileFullPlanAndRequest(plan, {{0, 256}}, 2);
            jobs = cache.getPendingJobs();
            bool edited = jobs.size() == 1 && jobs.front().startSample == 0
                && cache.claimPendingJob(jobs.front());
            if (edited)
            {
                edited = runChunkCompletion(
                    cache, 0, 256, std::vector<float>(256, 3.0f), jobs.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::Published;
            }
            passed = checkRenderContract(
                edited, "local_edit_neighbor_prepared_rebuild_exceeded_budget") && passed;

            if (edited)
            {
                juce::AudioBuffer<float> unchangedChunk(1, 64);
                unchangedChunk.clear();
                cache.overlayPreparedAudio(
                    unchangedChunk, 0, 64, preparedChunkStart + 32, 48000, 2);
                passed = checkRenderContract(
                    unchangedChunk.getSample(0, 0) != 0.0f,
                    "neighbor_prepared_chunk_rejected_current_revision") && passed;
                cache.collectPlaybackSnapshots();
                // The rebuild peak includes both generations; collection leaves
                // the same canonical and prepared spans as before the edit.
                passed = checkRenderContract(
                    OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                        == bytesBeforeEdit,
                    "local_edit_collected_pcm_accounting_mismatch") && passed;
            }
        }
        cache.clear();
    }

    passed = checkRenderContract(
        OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "local_edit_cleanup_counter_not_at_baseline") && passed;
    limit.store(oldLimit, std::memory_order_release);
    return passed;
}

// 一次提交超过旧上限的计划；暂停期间更新 revision，排空后只应执行最新任务。
bool runLargePlanQueuedRevisionReplacementContract()
{
    using namespace OpenTune;
    constexpr int chunkCount = 1050;
    int owner = 0;
    int failureCount = 0;
    std::vector<uint64_t> executedRevisions;
    RenderWorker worker;
    worker.attachExecutionLease({&owner, nullptr, [&](RenderJob& job) {
        executedRevisions.push_back(job.targetRevision);
        runChunkCompletion(*job.renderCache, job.startSample, job.endSampleExclusive,
                           std::vector<float>{1.0f}, job.targetRevision);
    }, [&](const RenderJob&, const juce::String&) { ++failureCount; }});
    worker.pause();

    auto cache = std::make_shared<RenderCache>();
    std::vector<RenderCache::PlannedChunk> plan;
    for (int i = 0; i < chunkCount; ++i)
        plan.push_back({i, i + 1});
    const std::vector<PlaybackSampleGeometry::SampleSpan> ranges{{0, chunkCount}};
    RenderJob templateJob;
    templateJob.renderCache = cache;
    auto reconcile = [&](uint64_t revision) {
        auto snapshot = std::make_shared<EditableContentSnapshot>();
        snapshot->contentRevision = revision;
        templateJob.contentSnapshot = snapshot;
        templateJob.contentRevision = revision;
        worker.reconcileAndSyncStage1Queue(templateJob, [&] {
            cache->reconcileFullPlanAndRequest(plan, ranges, revision);
        });
    };
    reconcile(1);
    const auto firstPending = cache->getPendingJobs();
    const auto firstStats = cache->getChunkStats();
    if (!checkRenderContract(worker.queueDepth() == chunkCount && firstPending.size() == chunkCount
                                 && firstStats.pending == chunkCount && firstStats.failed == 0
                                 && failureCount == 0,
                             "large_plan_not_fully_queued"))
        return false;

    reconcile(2);
    const auto latestPending = cache->getPendingJobs();
    if (!checkRenderContract(worker.queueDepth() == chunkCount && latestPending.size() == chunkCount
                                 && cache->getChunkStats().failed == 0 && failureCount == 0,
                             "updated_large_plan_not_fully_queued"))
        return false;
    std::vector<uint64_t> expectedRevisions;
    for (std::size_t i = 0; i < latestPending.size(); ++i)
    {
        if (!checkRenderContract(latestPending[i].targetRevision != firstPending[i].targetRevision,
                                 "queued_chunk_revision_not_replaced"))
            return false;
        expectedRevisions.push_back(latestPending[i].targetRevision);
    }

    worker.resume();
    worker.drain();
    worker.detachExecutionLease(&owner);
    const auto settledStats = cache->getChunkStats();
    return checkRenderContract(executedRevisions == expectedRevisions
                                   && settledStats.idle == chunkCount && settledStats.failed == 0
                                   && cache->isCanonicalSettled() && failureCount == 0,
                               "large_plan_did_not_finish_latest_revisions");
}

bool runStage2QueuedReplacementContract()
{
    using namespace OpenTune;
    std::vector<RenderJob> executed;
    RenderWorker worker;
    worker.attachExecutionLease({&executed, nullptr, [&](RenderJob& job) { executed.push_back(job); }});
    worker.pause();

    const ContentKey first{DomainKind::StandaloneClip, 1, 0};
    const ContentKey second{DomainKind::StandaloneClip, 2, 0};
    auto submit = [&](ContentKey key, uint64_t revision) {
        auto snapshot = std::make_shared<EditableContentSnapshot>();
        snapshot->contentRevision = revision;
        RenderJob job;
        job.kind = RenderJob::Kind::Stage2Rebuild;
        job.contentKey = key;
        job.contentRevision = revision;
        job.contentSnapshot = snapshot;
        worker.enqueue(std::move(job));
        return snapshot;
    };
    for (uint64_t i = 1; i <= 1000; ++i)
        submit(first, i);
    if (!checkRenderContract(worker.queueDepth() == 1, "repeated_stage2_jobs_not_coalesced"))
        return false;
    const auto neighbor = submit(second, 1);
    const auto latest = submit(first, 1001);
    if (!checkRenderContract(worker.queueDepth() == 2, "stage2_jobs_not_keyed_by_content"))
        return false;

    worker.resume();
    worker.drain();
    return checkRenderContract(executed.size() == 2
                                   && executed[0].contentKey == first && executed[0].contentRevision == 1001
                                   && executed[0].contentSnapshot == latest
                                   && executed[1].contentKey == second && executed[1].contentSnapshot == neighbor,
                               "stage2_replacement_lost_latest_job_or_queue_position");
}

// 同一失败观察者：无效租约下的请求静默结算，实际执行抛异常才发出通知。
bool runRenderFailureNotificationContract()
{
    using namespace OpenTune;
    int owner = 0;
    int failureCount = 0;
    RenderWorker worker;
    RenderExecutionLease lease;
    lease.renderJobCallback = [](RenderJob&) { throw std::runtime_error("render test"); };
    lease.renderFailureCallback = [&](const RenderJob&, const juce::String&) { ++failureCount; };
    worker.attachExecutionLease(lease);
    RenderJob job;
    job.renderCache = std::make_shared<RenderCache>();
    auto reconcile = [&] {
        job.renderCache->reconcileFullPlanAndRequest({{0, 1}}, {{0, 1}}, 1);
    };
    worker.reconcileAndSyncStage1Queue(job, reconcile);
    const auto rejected = job.renderCache->getChunkStats();
    if (!checkRenderContract(worker.queueDepth() == 0 && rejected.pending == 0
                                 && rejected.running == 0 && rejected.failed == 1 && failureCount == 0,
                             "invalid_lease_not_settled_silently"))
        return false;

    reconcile();
    const auto pending = job.renderCache->getPendingJobs();
    if (!checkRenderContract(pending.size() == 1, "invalid_lease_direct_enqueue_setup_failed"))
        return false;
    job.startSample = pending.front().startSample;
    job.endSampleExclusive = pending.front().endSampleExclusive;
    job.targetRevision = pending.front().targetRevision;
    const bool accepted = worker.enqueue(job);
    const auto direct = job.renderCache->getChunkStats();
    if (!checkRenderContract(!accepted && worker.queueDepth() == 0 && direct.pending == 0
                                 && direct.running == 0 && direct.failed == 1 && failureCount == 0,
                             "invalid_lease_direct_enqueue_not_settled_silently"))
        return false;

    lease.owner = &owner;
    worker.attachExecutionLease(std::move(lease));
    worker.reconcileAndSyncStage1Queue(job, reconcile);
    worker.drain();
    worker.detachExecutionLease(&owner);
    return checkRenderContract(job.renderCache->getChunkStats().failed == 1 && failureCount == 1,
                               "render_exception_not_reported_once");
}

std::shared_ptr<OpenTune::EditableContentSnapshot> makeBoundaryIdentitySnapshot()
{
    auto snapshot = std::make_shared<OpenTune::EditableContentSnapshot>();
    snapshot->contentRevision = 1;
    snapshot->timeGrid = OpenTune::TimeGridSnapshot::makeIdentity(1.0);
    // F0 时轴恰好覆盖一个 render hop，并带一个与该 hop 完全相交的 active-EQ Note：
    // 决策走 Raw，发布必须原样使用 claim 的 [0, 512)。
    snapshot->pitchCurve = std::make_shared<const OpenTune::PitchCurveSnapshot>(
        std::vector<float>(1, 220.0f), std::vector<float>(1, 1.0f),
        std::vector<OpenTune::PitchCorrectionSegment>{},
        OpenTune::RenderChunkPlanner::kRenderHopSize,
        OpenTune::RenderCache::kSampleRate);
    OpenTune::Note eqNote;
    eqNote.startTime = 0.0;
    eqNote.endTime = static_cast<double>(OpenTune::RenderChunkPlanner::kRenderHopSize)
        / OpenTune::RenderCache::kSampleRate;
    eqNote.pitch = 220.0f;
    eqNote.originalPitch = 220.0f;
    eqNote.eq = OpenTune::EqSettings{};
    snapshot->notes.push_back(eqNote);
    return snapshot;
}

// claim [0, 512) 与 512 样本 PCM 完全对齐：边界身份成立时应发布 Raw 音频。
// HEAD 的 jlimit 裁剪会把发布范围裁成 [0, 500)，发布返回 Stale，chunk 留在
// Running（published==0 && running==1）。
bool runBoundaryIdentityPublishesRawContract()
{
    auto service = std::make_shared<OpenTune::ContentRenderService>();
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 905, 0};
    auto cache = service->getOrCreateRenderCache(key);
    cache->reconcileFullPlanAndRequest({{0, 512}}, {{0, 512}}, 1);
    const auto pending = cache->getPendingJobs();
    if (!checkRenderContract(pending.size() == 1, "boundary_identity_setup_failed"))
        return false;

    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 512);
    audio->clear();

    OpenTune::RenderJob job;
    job.kind = OpenTune::RenderJob::Kind::Stage1Render;
    job.contentKey = key;
    job.renderCache = cache;
    job.contentSnapshot = makeBoundaryIdentitySnapshot();
    job.contentRevision = job.contentSnapshot->contentRevision;
    job.audioBuffer = audio;
    job.audioSampleRate = 44100.0;
    job.startSample = pending.front().startSample;
    job.endSampleExclusive = pending.front().endSampleExclusive;
    job.targetRevision = pending.front().targetRevision;

    auto& runtime = OpenTune::ProcessRenderRuntime::getInstance();
    OpenTune::RenderWorker worker;
    int owner = 0;
    std::atomic<int> processed{0};
    worker.attachExecutionLease({&owner, service.get(), [&](OpenTune::RenderJob& claimed) {
        ++processed;
        OpenTune::ProcessRenderRuntimeTestAccess::processChunk(runtime, service, claimed);
    }});
    const bool accepted = worker.enqueue(std::move(job));
    worker.drain();
    worker.detachExecutionLease(&owner);

    const auto state = cache->getStateSnapshot();
    const auto stats = state.chunkStats;
    return checkRenderContract(accepted && processed.load() == 1,
                               "boundary_identity_not_processed")
        && checkRenderContract(stats.idle == 1 && stats.failed == 0 && stats.running == 0
                                   && state.canonicalSettled,
                               "boundary_identity_did_not_publish_raw");
}

// claim 声明 [0, 512) 而 PCM 只有 500 样本：边界冻结拒绝该 claim，失败必须按
// 原始 claim 身份结算，原因是边界身份校验，cache 中不残留 Running。
bool runClaimBeyondAudioSettlesFailureContract()
{
    auto service = std::make_shared<OpenTune::ContentRenderService>();
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 904, 0};
    auto cache = service->getOrCreateRenderCache(key);
    cache->reconcileFullPlanAndRequest({{0, 512}}, {{0, 512}}, 1);
    const auto pending = cache->getPendingJobs();
    if (!checkRenderContract(pending.size() == 1, "claim_beyond_audio_setup_failed"))
        return false;

    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 500);
    audio->clear();

    OpenTune::RenderJob job;
    job.kind = OpenTune::RenderJob::Kind::Stage1Render;
    job.contentKey = key;
    job.renderCache = cache;
    job.contentSnapshot = makeBoundaryIdentitySnapshot();
    job.contentRevision = job.contentSnapshot->contentRevision;
    job.audioBuffer = audio;
    job.audioSampleRate = 44100.0;
    job.startSample = pending.front().startSample;
    job.endSampleExclusive = pending.front().endSampleExclusive;
    job.targetRevision = pending.front().targetRevision;

    auto& runtime = OpenTune::ProcessRenderRuntime::getInstance();
    OpenTune::RenderWorker worker;
    int owner = 0;
    std::atomic<int> processed{0};
    juce::String failureReason;
    worker.attachExecutionLease({&owner, service.get(), [&](OpenTune::RenderJob& claimed) {
        ++processed;
        OpenTune::ProcessRenderRuntimeTestAccess::processChunk(runtime, service, claimed,
                                                               &failureReason);
    }});
    const bool accepted = worker.enqueue(std::move(job));
    worker.drain();
    worker.detachExecutionLease(&owner);

    const auto stats = cache->getChunkStats();
    return checkRenderContract(accepted && processed.load() == 1,
                               "claim_beyond_audio_not_processed")
        && checkRenderContract(stats.failed == 1 && stats.running == 0,
                               "claim_beyond_audio_left_running")
        && checkRenderContract(failureReason.startsWith("Render chunk boundaries could not be frozen"),
                               "claim_beyond_audio_reason_is_boundary_identity");
}

// 完成事务契约（cache 层）：候选在 commit 之前完成预算记账与 canonical 构建
// （用现有 renderCacheCurrentBytes 观测），commit 内不分配、不释放被替代 owner；
// reconcile 推进 cache 代际后，旧 revision 的完成被拒绝。本用例不涉及 vocoder
// 域锁、双 token 或 Silent 路径。
bool runChunkCompletionTransactionContract()
{
    auto& limit = OpenTune::RenderCache::renderCachePcmLimitBytes();
    const size_t oldLimit = limit.load(std::memory_order_acquire);
    const size_t baseline = OpenTune::RenderCache::renderCacheCurrentBytes().load(
        std::memory_order_acquire);
    bool passed = true;

    {
        limit.store(baseline + 65536, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
        auto jobs = cache.getPendingJobs();
        passed = passed && checkRenderContract(
            jobs.size() == 1 && cache.claimPendingJob(jobs.front()),
            "completion_transaction_setup_failed");
        if (passed)
        {
            auto transaction = cache.prepareChunkCompletion(
                0, 256, jobs.front().targetRevision,
                std::optional<std::vector<float>>(std::vector<float>(256, 1.0f)));
            const size_t afterPrepare = OpenTune::RenderCache::renderCacheCurrentBytes().load(
                std::memory_order_acquire);
            passed = passed && checkRenderContract(
                afterPrepare == baseline + 256 * sizeof(float)
                    && cache.getChunkStats().running == 1,
                "candidate_not_built_before_commit");
            passed = passed && checkRenderContract(transaction.commit(),
                                                   "completion_transaction_commit_rejected");
            passed = passed && checkRenderContract(
                OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                        == afterPrepare
                    && cache.getChunkStats().idle == 1,
                "commit_released_replaced_owner_or_skipped_chunk_write");
            passed = passed && checkRenderContract(
                transaction.finish() == OpenTune::RenderCache::ChunkRenderResult::Published,
                "completion_transaction_finish_not_published");
        }
        cache.clear();
    }

    // reconcile 推进 cache 代际后，旧 revision 的候选不得被接纳（不涉及 vocoder）。
    {
        limit.store(baseline + 65536, std::memory_order_release);
        OpenTune::RenderCache cache;
        cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
        auto jobs = cache.getPendingJobs();
        passed = passed && checkRenderContract(
            jobs.size() == 1 && cache.claimPendingJob(jobs.front()),
            "stale_revision_setup_failed");
        const uint64_t staleRevision = jobs.empty() ? 0 : jobs.front().targetRevision;
        cache.reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 2);
        bool commitRejected = false;
        OpenTune::RenderCache::ChunkRenderResult result =
            OpenTune::RenderCache::ChunkRenderResult::Published;
        {
            auto transaction = cache.prepareChunkCompletion(
                0, 256, staleRevision,
                std::optional<std::vector<float>>(std::vector<float>(256, 1.0f)));
            commitRejected = !transaction.commit();
            result = transaction.finish();
        }
        const auto stats = cache.getChunkStats();
        const auto pending = cache.getPendingJobs();
        passed = passed && checkRenderContract(
            commitRejected && result == OpenTune::RenderCache::ChunkRenderResult::Stale
                && stats.pending == 1 && stats.running == 0 && stats.idle == 0
                && pending.size() == 1 && pending.front().targetRevision != staleRevision,
            "stale_revision_was_accepted");
        cache.clear();
    }

    passed = passed && checkRenderContract(
        OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "completion_transaction_bytes_not_at_baseline");
    limit.store(oldLimit, std::memory_order_release);
    return passed;
}

struct CompletionCounts {
    int settled{}, failed{}, applicationFailures{};
};

bool runVocoderCommitInterleavings(CompletionCounts& accepted, CompletionCounts& silent)
{
    using namespace OpenTune;
    auto& runtime = ProcessRenderRuntime::getInstance();
    enum Order { commitFirst, retireFirst, laneFirst };
    int legalCommits = 0, retiredRejections = 0, acceptedAfterRetirement = 0;
    for (Order order : {commitFirst, retireFirst, laneFirst}) {
        auto service = std::make_shared<ContentRenderService>();
        const ContentKey key{DomainKind::StandaloneClip, 907, 0};
        auto cache = service->getOrCreateRenderCache(key);
        auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 512);
        audio->clear();
        NativePcmSource native;
        native.buffer = audio;
        native.sampleRate = RenderCache::kSampleRate;
        cache->setCanonicalSource(audio, 0, native, true);
        cache->reconcileFullPlanAndRequest({{0, 512}}, {{0, 512}}, 1);
        auto jobs = cache->getPendingJobs();
        if (!checkRenderContract(jobs.size() == 1 && cache->claimPendingJob(jobs.front())
                && runChunkCompletion(*cache, 0, 512, std::vector<float>(512, 0.25f),
                                      jobs.front().targetRevision) == RenderCache::ChunkRenderResult::Published
                && cache->prepareForPlaybackSampleRate(48000.0), "commit_previous_pcm_setup"))
            return false;

        RenderCommitProbe probe;
        {
            const auto playback = RenderCacheLifecycleTestAccess::readPlayback(*cache);
            probe.oldCanonicalPcm = playback->canonical->chunks.front().audio->data();
            probe.oldPreparedPcm =
                playback->prepared.at(48000.0).prepared->chunks.front().audio->data();
        }
        cache->reconcileFullPlanAndRequest({{0, 512}}, {{0, 512}}, 2);
        jobs = cache->getPendingJobs();
        if (!checkRenderContract(jobs.size() == 1 && cache->claimPendingJob(jobs.front()),
                                 "commit_candidate_claim"))
            return false;
        auto& counts = order == commitFirst ? accepted : silent;
        ProcessRenderRuntime::CompletionContext completion;
        completion.chunkSettled = [&counts](auto&&...) { ++counts.settled; };
        completion.chunkFailed = [&counts](auto&&...) { ++counts.failed; };
        completion.applicationFailure = [&counts](auto&&...) { ++counts.applicationFailures; };
        RenderJob job;
        job.contentKey = key;
        job.renderCache = cache;
        job.contentSnapshot = makeBoundaryIdentitySnapshot();
        job.contentRevision = 2;
        job.audioBuffer = audio;
        job.audioSampleRate = RenderCache::kSampleRate;
        job.endSampleExclusive = 512;
        job.targetRevision = jobs.front().targetRevision;
        int owner = 0;
        service->attachExecutionLease({&owner, service.get(), [](RenderJob&) {}});
        job.leaseEpochAtClaim = service->leaseEpoch();
        RenderCommitProbe::installDomain(runtime);
        std::thread worker([&] {
            RenderCommitProbe::active = &probe;
            runtime.processChunkRenderJob(service, job, std::move(completion));
            RenderCommitProbe::active = nullptr;
        });
        probe.candidateReady.wait();
        uint64_t retirement = 0;
        if (order == retireFirst) {
            retirement = RenderCommitProbe::retire(runtime);
            RenderCommitProbe::installDomain(runtime); // Ready again, only the epoch differs.
        } else if (order == laneFirst) {
            service->revokeExecutionLease(&owner);
        }
        probe.resume.signal();
        worker.join();
        RenderCommitProbe::retire(runtime);
        if (order != laneFirst)
            service->detachExecutionLease(&owner);

        const bool sameDomain = probe.candidateDomain == probe.currentDomain;
        const bool sameLane = probe.candidateLane == probe.currentLane;
        const auto stats = cache->getChunkStats();
        const auto playback = RenderCacheLifecycleTestAccess::readPlayback(*cache);
        legalCommits += probe.committed && sameDomain && sameLane;
        retiredRejections += !probe.committed && probe.candidateDomain < retirement;
        acceptedAfterRetirement += probe.committed && probe.candidateDomain < retirement;
        if (!checkRenderContract(sameDomain == (order != retireFirst) && sameLane == (order != laneFirst)
                && probe.committed == (order == commitFirst) && stats.running == 0
                && (probe.committed ? stats.idle == 1 : stats.failed == 1), "wrong_commit_interleaving")
            || !checkRenderContract(probe.srcCalls == 1 && playback->canonical->chunks.size() == 1
                                    && playback->prepared.count(48000.0) == 1
                                    && playback->prepared.at(48000.0).ready
                                    && playback->prepared.at(48000.0).prepared->chunks.size() == 1
                                    && playback->canonical->contentRevision == (probe.committed ? 2 : 1)
                                    && playback->prepared.at(48000.0).prepared->frozenRevision == (probe.committed ? 2 : 1)
                                    && (probe.committed
                                        ? (probe.releasedOldPrepared == 1 && probe.releasedOldCanonical == 1
                                           && probe.releasedCandidate == 0)
                                        : (probe.releasedCandidate == 1 && probe.releasedOldPrepared == 0
                                           && probe.releasedOldCanonical == 0)),
                                    "commit_probes_not_exercised")
            || !checkRenderContract(probe.allocations == 0 && probe.lockedSrcCalls == 0
                                    && probe.lockedDeletes == 0, "heavy_work_inside_domain_lock"))
            return false;
    }
    return checkRenderContract(legalCommits == 1 && retiredRejections == 1 && acceptedAfterRetirement == 0,
                               "retired_candidate_admission");
}

// RenderCache::clear() 自身的状态契约：清空后既不 settled，也不残留任何 Pending /
// Running chunk 或待渲染请求。「失效后是否排队重算」由 owner 决定（见
// OpenTuneAudioProcessor::invalidateAllContentCaches），不在 cache 层，本用例不涉及。
bool runClearDropsPcmWithoutQueueingContract()
{
    OpenTune::RenderCache cache;
    cache.reconcileFullPlanAndRequest({{0, 256}, {256, 512}}, {{0, 512}}, 1);
    const bool pendingBeforeClear = cache.getPendingJobs().size() == 2;
    cache.clear();
    const auto state = cache.getStateSnapshot();
    return checkRenderContract(pendingBeforeClear, "clear_setup_failed")
        && checkRenderContract(!state.canonicalSettled, "clear_left_canonical_settled")
        && checkRenderContract(cache.getPendingJobs().empty(), "clear_left_pending_requests")
        && checkRenderContract(state.chunkStats.pending == 0 && state.chunkStats.running == 0,
                               "clear_left_pending_or_running_chunks");
}

bool runPlaybackSnapshotRetirementContract()
{
    OpenTune::ContentRenderService service;
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 906, 0};
    auto cache = service.getOrCreateRenderCache(key);
    using Access = OpenTune::RenderCacheLifecycleTestAccess;
    {
        const auto held = Access::readPlayback(*cache);
        if (!checkRenderContract(!service.collectPlaybackSnapshots(), "idle_reader_requested_retry"))
            return false;
        for (double rate : {48000.0, 44100.0, 48000.0, 44100.0, 96000.0})
            service.preparePlaybackSampleRate(rate);
        {
            const auto latest = Access::readPlayback(*cache);
            if (!checkRenderContract(latest->prepared.size() == 3
                                         && latest->prepared.count(48000.0) == 1
                                         && latest->prepared.count(44100.0) == 1
                                         && latest->prepared.at(96000.0).ready
                                         && held->prepared.empty(),
                                     "active_reader_blocked_latest_snapshot"))
                return false;
        }
        const bool first = service.collectPlaybackSnapshots();
        const bool retry = service.collectPlaybackSnapshots();
        if (!checkRenderContract(first && retry, "pinned_snapshot_not_retained_across_both_sweeps"))
            return false;
    }
    const auto latest = Access::readPlayback(*cache);
    return checkRenderContract(latest->prepared.size() == 3
                                   && latest->prepared.at(96000.0).ready
                                   && !service.collectPlaybackSnapshots(),
                               "latest_snapshot_required_another_sweep");
}

// Hold the worker inside SRC while a second writer changes the claim or the
// published base. The lifecycle watchdog also catches a writer held across SRC.
bool runPlaybackBuildInterleavings()
{
    using namespace OpenTune;
    using Access = RenderCacheLifecycleTestAccess;
    using Result = RenderCache::ChunkRenderResult;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load();
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 512);
    pcm->clear();
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};
    const std::vector<RenderCache::PlannedChunk> plan{{0, 256}, {256, 512}};
    const auto complete = [](RenderCache& cache, RenderCache::PendingJob job, float value) {
        return cache.claimPendingJob(job)
            && runChunkCompletion(cache, job.startSample, job.endSampleExclusive,
                                  std::vector<float>(256, value), job.targetRevision) == Result::Published;
    };
    enum Change { replaceClaim, clearCache, editNeighbor, finishNeighbor, switchRate, shrinkPlan };
    for (auto change : {replaceClaim, clearCache, editNeighbor, finishNeighbor, switchRate, shrinkPlan}) {
        RenderCache cache;
        cache.setCanonicalSource(pcm, 0, native, true);
        cache.reconcileFullPlanAndRequest(plan, {{0, 512}}, 1);
        auto jobs = cache.getPendingJobs();
        if (!checkRenderContract(jobs.size() == 2 && complete(cache, jobs.front(), 1.0f)
                                 && complete(cache, jobs.back(), 1.0f)
                                 && cache.prepareForPlaybackSampleRate(48000.0), "src_race_setup"))
            return false;
        const auto held = Access::readPlayback(cache);
        const auto before = RenderCache::renderCacheCurrentBytes().load();
        const auto& span = change == shrinkPlan ? plan.back() : plan.front();
        cache.reconcileFullPlanAndRequest(plan, {{span.startSample, span.endSampleExclusive}}, 2);
        jobs = cache.getPendingJobs();
        if (!checkRenderContract(jobs.size() == 1 && cache.claimPendingJob(jobs.front()), "src_race_claim"))
            return false;
        RenderCommitProbe pause;
        Result result{};
        std::thread worker([&, job = jobs.front()] {
            pauseAtSrc = &pause;
            result = runChunkCompletion(cache, job.startSample, job.endSampleExclusive,
                                        std::vector<float>(256, 2.0f), job.targetRevision);
        });
        pause.candidateReady.wait();
        bool ok = cache.getChunkStats().running == 1 && Access::readPlayback(cache).get() == held.get();
        if (change == clearCache) {
            cache.clear();
        } else if (change == replaceClaim) {
            cache.reconcileFullPlanAndRequest(plan, {{0, 256}}, 3);
        } else if (change == switchRate) {
            ok = ok && cache.prepareForPlaybackSampleRate(RenderCache::kSampleRate);
        } else if (change == shrinkPlan) {
            const auto generation = cache.getStateSnapshot().renderGeneration;
            const auto shrink = cache.reconcileFullPlanAndRequest({plan.back()}, {{256, 512}}, 2);
            ok = ok && shrink.stateChanged && cache.getStateSnapshot().renderGeneration != generation;
        } else {
            cache.reconcileFullPlanAndRequest(plan, {{256, 512}}, 3);
            jobs = cache.getPendingJobs();
            ok = ok && jobs.size() == 1 && jobs.front().startSample == 256;
            if (change == finishNeighbor)
                ok = ok && complete(cache, jobs.front(), 3.0f);
        }
        pause.resume.signal();
        worker.join();
        const auto& heldRateView = held->prepared.at(48000.0);
        ok = ok && cache.getChunkStats().running == 0 && held->canonical->chunks.size() == 2
            && heldRateView.ready && heldRateView.prepared->chunks.size() == 2
            && held->canonical->contentRevision == 1
            && heldRateView.prepared->frozenRevision == 1;
        if (change == replaceClaim || change == clearCache) {
            const auto now = Access::readPlayback(cache);
            ok = ok && result == Result::Stale && RenderCache::renderCacheCurrentBytes().load() == before
                && (change == replaceClaim
                        ? (cache.getChunkStats().pending == 1 && now.get() == held.get())
                        : (cache.getChunkStats().total() == 0 && now->canonical->chunks.empty()
                           && now->prepared.count(48000.0) == 1
                           && now->prepared.at(48000.0).prepared->chunks.empty()));
        } else if (change == shrinkPlan) {
            const auto now = Access::readPlayback(cache);
            const auto viewIt = now->prepared.find(48000.0);
            ok = ok && result == Result::Published && cache.isCanonicalSettled()
                && cache.getChunkStats().idle == 1
                && now->prepared.size() == 1 && viewIt != now->prepared.end();
            if (ok) {
                const auto& view = viewIt->second;
                ok = view.ready
                    && now->canonical->chunks.size() == 1 && view.prepared->chunks.size() == 1
                    && now->canonical->chunks.front().startSample == 256
                    && view.prepared->chunks.front().startSample
                        == heldRateView.prepared->chunks.back().startSample
                    && view.prepared->frozenRevision == 2;
            }
        } else {
            if (change == editNeighbor)
                ok = ok && Access::readPlayback(cache).get() == held.get() && cache.getChunkStats().idle == 1
                    && complete(cache, jobs.front(), 3.0f);
            const auto now = Access::readPlayback(cache);
            const double expectedRate = change == switchRate ? RenderCache::kSampleRate : 48000.0;
            const auto viewIt = now->prepared.find(expectedRate);
            const uint64_t revision = change == switchRate ? 2 : 3;
            ok = ok && result == Result::Published && cache.isCanonicalSettled()
                && now->canonical->chunks.size() == 2
                && now->prepared.size() == (change == switchRate ? 2 : 1)
                && viewIt != now->prepared.end()
                && now->canonical->chunks.front().audio->front() == 2.0f
                && now->canonical->chunks.back().audio->front() == (change == switchRate ? 1.0f : 3.0f);
            if (ok) {
                const auto& view = viewIt->second;
                ok = view.ready && view.prepared->chunks.size() == 2
                    && now->canonical->contentRevision == revision
                    && view.prepared->frozenRevision == revision;
                if (ok && change != switchRate) {
                    // A serial render of the final plan must match every prepared sample,
                    // including the FIR support across the boundary between the edits.
                    RenderCache reference;
                    reference.setCanonicalSource(pcm, 0, native, true);
                    reference.reconcileFullPlanAndRequest(plan, {{0, 512}}, 3);
                    const auto expectedJobs = reference.getPendingJobs();
                    ok = expectedJobs.size() == 2 && complete(reference, expectedJobs.front(), 2.0f)
                        && complete(reference, expectedJobs.back(), 3.0f)
                        && reference.prepareForPlaybackSampleRate(48000.0);
                    const auto expected = Access::readPlayback(reference);
                    const auto expectedIt = expected->prepared.find(48000.0);
                    ok = ok && expectedIt != expected->prepared.end()
                        && expectedIt->second.ready
                        && expectedIt->second.prepared->chunks.size() == 2;
                    for (size_t i = 0; ok && i < 2; ++i)
                        ok = *view.prepared->chunks[i].audio
                            == *expectedIt->second.prepared->chunks[i].audio;
                }
            }
        }
        if (!checkRenderContract(ok, "src_race_mixed_generation_or_lost_claim"))
            return false;
    }

    // 多 rate 视图并存；某 cache 新 rate 构建失败不影响其他 cache/rate。
    {
        RenderCacheRegistry registry;
        auto first = registry.getOrCreate({DomainKind::StandaloneClip, 931, 0});
        auto second = registry.getOrCreate({DomainKind::StandaloneClip, 932, 0});
        first->setCanonicalSource(pcm, 0, native, true);
        for (const auto& cache : {first, second}) {
            cache->reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
            const auto jobs = cache->getPendingJobs();
            if (!checkRenderContract(jobs.size() == 1 && complete(*cache, jobs.front(), 1.0f),
                                     "registry_src_setup"))
                return false;
        }
        if (!checkRenderContract(first->prepareForPlaybackSampleRate(48000.0),
                                 "registry_first_rate_setup"))
            return false;
        const auto first48000 = Access::readPlayback(*first);
        const auto beforeFailedRate = RenderCache::renderCacheCurrentBytes().load();
        // second 缺少 native 源：48000 构建失败且不发布；first 的 48000 视图不受影响。
        if (!checkRenderContract(!second->prepareForPlaybackSampleRate(48000.0)
                                 && Access::readPlayback(*second)->prepared.empty()
                                 && Access::readPlayback(*first).get() == first48000.get()
                                 && RenderCache::renderCacheCurrentBytes().load() == beforeFailedRate
                                 && first->isPreparedRateReady(48000.0)
                                 && !second->isPreparedRateReady(48000.0),
                                 "rate_failure_leaked_across_caches"))
            return false;

        second->setCanonicalSource(pcm, 0, native, true);
        if (!checkRenderContract(second->prepareForPlaybackSampleRate(48000.0)
                                 && first->prepareForPlaybackSampleRate(RenderCache::kSampleRate)
                                 && second->prepareForPlaybackSampleRate(RenderCache::kSampleRate),
                                 "multi_rate_prepare_failed"))
            return false;
        const auto firstLatest = Access::readPlayback(*first);
        const auto secondLatest = Access::readPlayback(*second);
        const auto first48 = firstLatest->prepared.find(48000.0);
        const auto first44 = firstLatest->prepared.find(RenderCache::kSampleRate);
        const auto second48 = secondLatest->prepared.find(48000.0);
        const auto second44 = secondLatest->prepared.find(RenderCache::kSampleRate);
        const bool coexist = firstLatest->prepared.size() == 2
            && secondLatest->prepared.size() == 2
            && first48 != firstLatest->prepared.end() && first48->second.ready
            && first44 != firstLatest->prepared.end() && first44->second.ready
            && first48->second.prepared->chunks.size() == 1
            && first44->second.prepared->chunks.size() == 1
            && second48 != secondLatest->prepared.end() && second48->second.ready
            && second44 != secondLatest->prepared.end() && second44->second.ready;
        if (!checkRenderContract(coexist, "multi_rate_views_overwrote_each_other"))
            return false;
        const auto bytesAfterMultiRate = RenderCache::renderCacheCurrentBytes().load();
        if (!checkRenderContract(first->prepareForPlaybackSampleRate(48000.0)
                                 && Access::readPlayback(*first).get() == firstLatest.get()
                                 && RenderCache::renderCacheCurrentBytes().load() == bytesAfterMultiRate,
                                 "same_rate_prepare_republished"))
            return false;
    }
    return checkRenderContract(RenderCache::renderCacheCurrentBytes().load() == baseline,
                               "src_race_pcm_not_reclaimed");
}

// 非 identity 内容只读 Stage2 TimeStretchCache：不生成目标率 prepared PCM /
// preparedDry；同目标率不发布新快照，切回 identity 才按当前 canonical 重建。
bool runNonIdentityPreparedOutputContract()
{
    using namespace OpenTune;
    using Access = RenderCacheLifecycleTestAccess;
    using Result = RenderCache::ChunkRenderResult;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);

    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 512);
    for (int i = 0; i < pcm->getNumSamples(); ++i)
        pcm->setSample(0, i, 1.0f);
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};

    TimeHandle gridStart;
    gridStart.id = 1;
    gridStart.kind = HandleKind::ClipStart;
    TimeHandle gridOnset;
    gridOnset.id = 2;
    gridOnset.kind = HandleKind::OnsetVoiced;
    gridOnset.source_seconds = 0.25;
    gridOnset.output_seconds = 0.5;
    TimeHandle gridEnd;
    gridEnd.id = 3;
    gridEnd.kind = HandleKind::ClipEnd;
    gridEnd.source_seconds = 1.0;
    gridEnd.output_seconds = 1.0;
    auto warpedGrid = TimeGridSnapshot::makeFromHandles({gridStart, gridOnset, gridEnd});
    if (!checkRenderContract(warpedGrid != nullptr && !warpedGrid->isIdentity(),
                             "warped_grid_setup_failed"))
        return false;

    const std::vector<RenderCache::PlannedChunk> plan{{0, 256}, {256, 512}};
    const auto completeAll = [](RenderCache& cache,
                                const std::vector<RenderCache::PendingJob>& jobs) {
        for (const auto& job : jobs) {
            if (!cache.claimPendingJob(job))
                return false;
            if (runChunkCompletion(cache, job.startSample, job.endSampleExclusive,
                                   std::vector<float>(256, 1.0f), job.targetRevision)
                != Result::Published)
                return false;
        }
        return true;
    };

    {
        RenderCache cache;
        cache.setCanonicalSource(pcm, 0, native, false);
        cache.reconcileFullPlanAndRequest(plan, {{0, 512}}, 1);
        const auto jobs = cache.getPendingJobs();
        bool ok = checkRenderContract(jobs.size() == 2 && completeAll(cache, jobs),
                                      "non_identity_setup_failed");
        {
            const auto playback = Access::readPlayback(cache);
            ok = ok && playback->canonical->chunks.size() == 2
                && !playback->prepareOutput
                && playback->prepared.empty();
        }
        const auto canonicalBytes =
            RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        ok = ok && canonicalBytes > baseline
            && cache.prepareForPlaybackSampleRate(48000.0)
            && cache.prepareForPlaybackSampleRate(48000.0);
        {
            const auto playback = Access::readPlayback(cache);
            const auto it = playback->prepared.find(48000.0);
            ok = ok && playback->prepared.size() == 1 && it != playback->prepared.end()
                && it->second.ready && it->second.prepared->chunks.empty()
                && RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                    == canonicalBytes;
        }
        juce::AudioBuffer<float> canonical(1, 512);
        canonical.clear();
        cache.overlayCanonicalAudio(canonical, 0, 512, 0);
        ok = ok && canonical.getSample(0, 0) == 1.0f
            && canonical.getSample(0, 511) == 1.0f;

        const auto held = Access::readPlayback(cache).get();
        ok = ok && cache.prepareForPlaybackSampleRate(48000.0)
            && Access::readPlayback(cache).get() == held;
        // 同 source/同 prepareOutput 的重复发布不重建 prepared、不换 root。
        cache.setCanonicalSource(pcm, 0, native, false);
        ok = ok && Access::readPlayback(cache).get() == held;

        cache.setCanonicalSource(pcm, 0, native, true);
        {
            const auto playback = Access::readPlayback(cache);
            const auto it = playback->prepared.find(48000.0);
            ok = ok && playback->prepareOutput
                && playback->prepared.size() == 1 && it != playback->prepared.end()
                && it->second.ready && it->second.prepared->chunks.size() == 2;
        }
        const auto preparedBytes =
            RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        ok = ok && preparedBytes > canonicalBytes;

        cache.setCanonicalSource(pcm, 0, native, false);
        cache.collectPlaybackSnapshots();
        {
            const auto playback = Access::readPlayback(cache);
            const auto it = playback->prepared.find(48000.0);
            ok = ok && !playback->prepareOutput
                && it != playback->prepared.end() && it->second.ready
                && it->second.prepared->chunks.empty()
                && playback->canonical->chunks.size() == 2;
        }
        cache.collectPlaybackSnapshots();
        ok = ok && RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
            == canonicalBytes;
        if (!checkRenderContract(ok, "non_identity_prepared_output_contract"))
            return false;
        cache.clear();
    }

    {
        RenderCacheRegistry registry;
        const ContentKey key{DomainKind::StandaloneClip, 943, 0};
        auto cache = registry.getOrCreate(key);
        bool ok = checkRenderContract(cache != nullptr, "registry_same_rate_setup_failed");
        if (ok) {
            cache->setCanonicalSource(pcm, 0, native, true);
            cache->reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
            const auto jobs = cache->getPendingJobs();
            ok = jobs.size() == 1 && completeAll(*cache, jobs)
                && cache->prepareForPlaybackSampleRate(48000.0);
            {
                const auto playback = Access::readPlayback(*cache);
                const auto it = playback->prepared.find(48000.0);
                ok = ok && it != playback->prepared.end() && it->second.ready
                    && it->second.prepared->chunks.size() == 1;
            }
            const auto held = Access::readPlayback(*cache).get();
            const auto bytes =
                RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
            ok = ok && cache->prepareForPlaybackSampleRate(48000.0)
                && Access::readPlayback(*cache).get() == held
                && RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == bytes;
            if (!checkRenderContract(ok, "same_rate_prepare_republished"))
                return false;
            registry.remove(key);
        }
    }

    {
        ContentRenderService service;
        const ContentKey identityKey{DomainKind::StandaloneClip, 944, 0};
        const ContentKey warpedKey{DomainKind::StandaloneClip, 945, 0};
        const auto publish = [&](ContentKey key,
                                 std::shared_ptr<const EditableContentSnapshot> snapshot) {
            PlaybackReadSource source;
            source.contentSnapshot = std::move(snapshot);
            source.renderCache = service.getOrCreateRenderCache(key);
            source.nativeSource = native;
            source.canonicalBuffer = pcm;
            source.canonicalSampleRate = RenderCache::kSampleRate;
            service.publishPlaybackSource(key, std::move(source));
        };
        publish(identityKey, makeBoundaryIdentitySnapshot());
        auto warpedSnapshot = std::make_shared<EditableContentSnapshot>();
        warpedSnapshot->timeGrid = warpedGrid;
        publish(warpedKey, std::move(warpedSnapshot));

        PlaybackReadSource rawIdentity;
        PlaybackReadSource rawWarped;
        const bool gotRaw = service.getPlaybackReadSource(identityKey, rawIdentity)
            && service.getPlaybackReadSource(warpedKey, rawWarped);
        bool ok = checkRenderContract(
            gotRaw && !rawIdentity.preparedDry.buffer && rawIdentity.preparedDry.sampleRate == 0.0
                && !rawWarped.preparedDry.buffer && rawWarped.preparedDry.sampleRate == 0.0,
            "publisher_raw_source_filled_prepared_dry");
        if (!ok)
            return false;

        PlaybackReadSource identityOut;
        PlaybackReadSource warpedOut;
        const bool got = service.getPlaybackReadSourceForRate(
                              identityKey, TimeCoordinate::kRenderSampleRate, identityOut)
            && service.getPlaybackReadSourceForRate(
                              warpedKey, TimeCoordinate::kRenderSampleRate, warpedOut);
        ok = checkRenderContract(
            got && identityOut.preparedDry.buffer != nullptr
                && identityOut.preparedDry.sampleRate == TimeCoordinate::kRenderSampleRate
                && !warpedOut.preparedDry.buffer
                && warpedOut.preparedDry.sampleRate == 0.0
                && warpedOut.nativeSource == native,
            "publisher_prepared_dry_not_identity_gated");
        if (!ok)
            return false;
        const auto identityPlayback = Access::readPlayback(*identityOut.renderCache);
        const auto warpedPlayback = Access::readPlayback(*warpedOut.renderCache);
        const auto identityRate = identityPlayback->prepared.find(TimeCoordinate::kRenderSampleRate);
        ok = identityPlayback->prepareOutput && !warpedPlayback->prepareOutput
            && identityRate != identityPlayback->prepared.end() && identityRate->second.ready
            && warpedPlayback->prepared.empty();
        if (!checkRenderContract(ok, "publisher_cache_prepare_output_not_propagated"))
            return false;
    }

    return checkRenderContract(
        RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "non_identity_pcm_not_reclaimed");
}

// prepared 构建失败后保留旧 prepared 时必须标记该 rate 视图 ready=false，同率准备
// 必须重试而不是把失败状态当作成功；相同 source/模式的重复发布不换 root。
bool runPreparedFailureRetryContract()
{
    using namespace OpenTune;
    using Access = RenderCacheLifecycleTestAccess;
    using Result = RenderCache::ChunkRenderResult;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    struct LimitRestore {
        size_t previous;
        ~LimitRestore() {
            RenderCache::renderCachePcmLimitBytes().store(previous, std::memory_order_release);
        }
    } restore{RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire)};
    auto& limit = RenderCache::renderCachePcmLimitBytes();

    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 512);
    for (int i = 0; i < pcm->getNumSamples(); ++i)
        pcm->setSample(0, i, 1.0f);
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};

    const auto completeAt = [](RenderCache& cache, int64_t start, int64_t end, float value) {
        const auto jobs = cache.getPendingJobs();
        for (const auto& job : jobs) {
            if (job.startSample != start)
                continue;
            return cache.claimPendingJob(job)
                && runChunkCompletion(cache, start, end,
                                      std::vector<float>(static_cast<size_t>(end - start), value),
                                      job.targetRevision) == Result::Published;
        }
        return false;
    };

    bool ok = false;
    {
        RenderCache cache;
        cache.setCanonicalSource(pcm, 0, native, false);
        cache.reconcileFullPlanAndRequest({{0, 256}, {256, 512}}, {{0, 512}}, 1);
        ok = completeAt(cache, 0, 256, 1.0f) && completeAt(cache, 256, 512, 2.0f)
            && cache.prepareForPlaybackSampleRate(48000.0);
        {
            const auto playback = Access::readPlayback(cache);
            const auto it = playback->prepared.find(48000.0);
            ok = ok && !playback->prepareOutput
                && it != playback->prepared.end() && it->second.ready
                && it->second.prepared->chunks.empty();
        }

        // 编辑 chunk0：canonical 更新，非 identity 仍不需要 prepared 输出。
        cache.reconcileFullPlanAndRequest({{0, 256}, {256, 512}}, {{0, 256}}, 2);
        ok = ok && completeAt(cache, 0, 256, 3.0f);
        {
            const auto playback = Access::readPlayback(cache);
            const auto it = playback->prepared.find(48000.0);
            ok = ok && !playback->prepareOutput
                && it != playback->prepared.end() && it->second.ready
                && playback->canonical->chunks.size() == 2
                && playback->canonical->chunks.front().audio->front() == 3.0f
                && playback->canonical->chunks.back().audio->front() == 2.0f
                && it->second.prepared->chunks.empty();
        }

        // 同率切到 identity 但 PCM 预算不足：保留旧 prepared，标记未就绪。
        const auto bytesBeforeSwitch =
            RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        limit.store(bytesBeforeSwitch, std::memory_order_release);
        cache.setCanonicalSource(pcm, 0, native, true);
        {
            const auto playback = Access::readPlayback(cache);
            const auto it = playback->prepared.find(48000.0);
            ok = ok && playback->prepareOutput
                && it != playback->prepared.end() && !it->second.ready
                && it->second.prepared->chunks.empty()
                && playback->canonical->chunks.size() == 2;
        }

        // 预算仍不足时同率 prepare 必须返回失败且不得假装成功。
        {
            const auto before = Access::readPlayback(cache);
            const auto it = before->prepared.find(48000.0);
            ok = ok && !cache.prepareForPlaybackSampleRate(48000.0)
                && it != before->prepared.end() && !it->second.ready
                && Access::readPlayback(cache).get() == before.get();
        }

        // 撤掉预算后同率 prepare 必须真正重试并成功，编辑进入 prepared。
        limit.store(restore.previous, std::memory_order_release);
        ok = ok && cache.prepareForPlaybackSampleRate(48000.0);
        {
            const auto playback = Access::readPlayback(cache);
            const auto it = playback->prepared.find(48000.0);
            ok = ok && it != playback->prepared.end() && it->second.ready
                && it->second.prepared->chunks.size() == 2;
        }
        const int preparedSamples = static_cast<int>(TimeCoordinate::roundHalfUpToInt64(
            static_cast<double>(512) * 48000.0 / RenderCache::kSampleRate));
        juce::AudioBuffer<float> prepared(1, preparedSamples);
        prepared.clear();
        cache.overlayPreparedAudio(prepared, 0, preparedSamples, 0, 48000.0, 2);
        ok = ok && preparedSamples == 557
            && prepared.getSample(0, 100) > 2.5f
            && prepared.getSample(0, 400) > 1.5f
            && prepared.getSample(0, 400) < 2.5f;

        // 成功后的相同 source/模式重复发布不重建、不换 root、不增 PCM。
        const auto rebuiltRoot = Access::readPlayback(cache).get();
        const auto bytesAfterRebuild =
            RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        cache.setCanonicalSource(pcm, 0, native, true);
        ok = ok && Access::readPlayback(cache).get() == rebuiltRoot
            && RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                == bytesAfterRebuild;
    }

    return checkRenderContract(
        ok && RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "prepared_failure_retry_contract");
}

namespace
{
using namespace OpenTune;

// 旧实现 oracle：保留 1c57cb7f^ 的 RenderWorker 线性队列控制流（deque + 线性查找，
// Stage2 原位替换、Stage1 有序插入、remove_if reconcile、stable_partition discard、
// 取队首）。刻意不改为有序索引，也不拍平 if 链；只测队列语义，不含线程/锁。
class LegacyRenderQueueOracle
{
public:
    bool leaseValid{true};

    bool enqueue(RenderJob job)
    {
        bool accepted;
        {
            if (job.kind == RenderJob::Kind::Stage1Render)
            {
                jassert(job.renderCache != nullptr);
                if (job.renderCache == nullptr)
                    return false;
                if (std::any_of(queue_.begin(), queue_.end(), [&job](const RenderJob& queued) {
                    return queued.kind == RenderJob::Kind::Stage1Render
                        && queued.renderCache == job.renderCache
                        && queued.startSample == job.startSample;
                }))
                    return true;
            }
            accepted = enqueueLocked(std::move(job));
        }
        if (accepted)
        {
            // old notify_one(): no thread in oracle.
        }
        else if (job.kind == RenderJob::Kind::Stage1Render)
        {
            if (job.renderCache != nullptr)
                job.renderCache->completeChunkRenderFailure(
                    job.startSample, job.targetRevision,
                    RenderCache::FailureMatch::RejectedBeforeClaim);
        }
        return accepted;
    }

    bool enqueueLocked(RenderJob&& job)
    {
        if (!leaseValid)
            return false;
        if (job.kind == RenderJob::Kind::Stage2Rebuild)
        {
            const auto queued = std::find_if(queue_.begin(), queue_.end(), [&job](const RenderJob& item) {
                return item.kind == RenderJob::Kind::Stage2Rebuild
                    && item.contentKey == job.contentKey;
            });
            if (queued != queue_.end())
                *queued = std::move(job);
            else
                queue_.push_back(std::move(job));
            return true;
        }

        const auto* cache = job.renderCache.get();
        const auto insertIt = std::find_if(queue_.begin(), queue_.end(),
            [cache, &job](const RenderJob& queued) {
                return queued.kind == RenderJob::Kind::Stage1Render
                    && queued.renderCache.get() == cache
                    && queued.startSample > job.startSample;
            });
        queue_.insert(insertIt, std::move(job));
        return true;
    }

    void reconcileAndSync(const RenderJob& templateJob, const std::function<void()>& reconcile)
    {
        std::vector<RenderCache::PendingJob> rejectedJobs;
        reconcile();
        syncStage1QueueLocked(templateJob, rejectedJobs);
        for (const auto& pending : rejectedJobs)
            if (templateJob.renderCache != nullptr)
                templateJob.renderCache->completeChunkRenderFailure(
                    pending.startSample, pending.targetRevision,
                    RenderCache::FailureMatch::RejectedBeforeClaim);
    }

    void syncStage1QueueLocked(const RenderJob& templateJob,
                               std::vector<RenderCache::PendingJob>& rejectedJobs)
    {
        jassert(templateJob.kind == RenderJob::Kind::Stage1Render);
        jassert(templateJob.renderCache != nullptr);

        const auto* cache = templateJob.renderCache.get();

        const auto pendingJobs = templateJob.renderCache->getPendingJobs();
        std::map<int64_t, RenderCache::PendingJob> desired;
        for (const auto& pending : pendingJobs)
            desired.emplace(pending.startSample, pending);

        std::shared_ptr<RenderJob::VocoderF0> vocoderF0;
        queue_.erase(std::remove_if(queue_.begin(), queue_.end(),
            [cache, &desired, &templateJob, &vocoderF0](const RenderJob& queued) {
                if (queued.kind != RenderJob::Kind::Stage1Render || queued.renderCache.get() != cache)
                    return false;
                if (queued.contentSnapshot == templateJob.contentSnapshot)
                    vocoderF0 = queued.vocoderF0;
                const auto pending = desired.find(queued.startSample);
                return pending == desired.end()
                    || queued.endSampleExclusive != pending->second.endSampleExclusive
                    || queued.targetRevision != pending->second.targetRevision;
            }), queue_.end());

        if (!vocoderF0 && pendingJobs.size() > 1)
            vocoderF0 = std::make_shared<RenderJob::VocoderF0>();
        for (const auto& pending : pendingJobs)
        {
            auto queuedIt = std::find_if(queue_.begin(), queue_.end(),
                [cache, &pending](const RenderJob& queued) {
                    return queued.kind == RenderJob::Kind::Stage1Render
                        && queued.renderCache.get() == cache
                        && queued.startSample == pending.startSample
                        && queued.endSampleExclusive == pending.endSampleExclusive
                        && queued.targetRevision == pending.targetRevision;
                });
            if (queuedIt != queue_.end())
            {
                queuedIt->contentSnapshot = templateJob.contentSnapshot;
                queuedIt->vocoderF0 = vocoderF0;
                queuedIt->contentRevision = templateJob.contentRevision;
                queuedIt->audioBuffer = templateJob.audioBuffer;
                queuedIt->audioSampleRate = templateJob.audioSampleRate;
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

    void discardStage1Queue(RenderCache* cache)
    {
        std::deque<RenderJob> discarded;
        auto it = std::stable_partition(queue_.begin(), queue_.end(),
            [cache](const RenderJob& queued) {
                return queued.kind != RenderJob::Kind::Stage1Render
                    || (cache != nullptr && queued.renderCache.get() != cache);
            });
        discarded.insert(discarded.end(), std::make_move_iterator(it),
                         std::make_move_iterator(queue_.end()));
        queue_.erase(it, queue_.end());
        for (const auto& job : discarded)
            if (job.renderCache != nullptr)
                job.renderCache->completeChunkRenderFailure(
                    job.startSample, job.targetRevision,
                    RenderCache::FailureMatch::RejectedBeforeClaim);
    }

    void revoke()
    {
        leaseValid = false;
        std::deque<RenderJob> discardedJobs = std::move(queue_);
        for (const auto& job : discardedJobs)
            if (job.kind == RenderJob::Kind::Stage1Render && job.renderCache != nullptr)
                job.renderCache->completeChunkRenderFailure(
                    job.startSample, job.targetRevision,
                    RenderCache::FailureMatch::RejectedBeforeClaim);
    }

    void stop()
    {
        std::deque<RenderJob> discarded = std::move(queue_);
        for (const auto& job : discarded)
            if (job.kind == RenderJob::Kind::Stage1Render && job.renderCache != nullptr)
                job.renderCache->completeChunkRenderFailure(
                    job.startSample, job.targetRevision,
                    RenderCache::FailureMatch::RejectedBeforeClaim);
    }

    bool takeFront(RenderJob& job)
    {
        if (queue_.empty())
            return false;
        job = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    const std::deque<RenderJob>& jobs() const { return queue_; }

private:
    std::deque<RenderJob> queue_;
};

struct QueueJobView
{
    RenderJob::Kind kind{RenderJob::Kind::Stage1Render};
    int cacheSlot{-1};
    int64_t startSample{0};
    int64_t endSampleExclusive{0};
    uint64_t contentRevision{0};
    uint64_t targetRevision{0};
    const OpenTune::EditableContentSnapshot* contentSnapshot{nullptr};
    const juce::AudioBuffer<float>* audioBuffer{nullptr};
    double audioSampleRate{0.0};
    int vocoderGroup{0};

    bool operator==(const QueueJobView& other) const
    {
        return kind == other.kind && cacheSlot == other.cacheSlot
            && startSample == other.startSample
            && endSampleExclusive == other.endSampleExclusive
            && contentRevision == other.contentRevision
            && targetRevision == other.targetRevision
            && contentSnapshot == other.contentSnapshot
            && audioBuffer == other.audioBuffer
            && audioSampleRate == other.audioSampleRate
            && vocoderGroup == other.vocoderGroup;
    }
};

std::vector<QueueJobView> collectQueueViews(
    const std::function<void(const std::function<void(const RenderJob&)>&)>& forEachJob,
    const std::vector<RenderCache*>& caches)
{
    std::vector<QueueJobView> views;
    std::map<const RenderJob::VocoderF0*, int> vocoderGroups;
    forEachJob([&](const RenderJob& job) {
        QueueJobView view;
        view.kind = job.kind;
        for (size_t i = 0; i < caches.size(); ++i)
            if (caches[i] == job.renderCache.get())
                view.cacheSlot = static_cast<int>(i);
        view.startSample = job.startSample;
        view.endSampleExclusive = job.endSampleExclusive;
        view.contentRevision = job.contentRevision;
        view.targetRevision = job.targetRevision;
        view.contentSnapshot = job.contentSnapshot.get();
        view.audioBuffer = job.audioBuffer.get();
        view.audioSampleRate = job.audioSampleRate;
        if (job.vocoderF0 != nullptr)
        {
            const int nextGroup = static_cast<int>(vocoderGroups.size()) + 1;
            const auto inserted = vocoderGroups.emplace(job.vocoderF0.get(), nextGroup);
            view.vocoderGroup = inserted.first->second;
        }
        views.push_back(view);
    });
    return views;
}

std::vector<QueueJobView> collectLegacyQueueViews(const LegacyRenderQueueOracle& oracle,
                                                  const std::vector<RenderCache*>& caches)
{
    return collectQueueViews([&](const auto& visit) {
        for (const auto& job : oracle.jobs())
            visit(job);
    }, caches);
}

bool sameCacheSettlement(RenderCache& prod, RenderCache& legacy)
{
    const auto prodStats = prod.getChunkStats();
    const auto legacyStats = legacy.getChunkStats();
    if (prodStats.idle != legacyStats.idle || prodStats.pending != legacyStats.pending
        || prodStats.running != legacyStats.running || prodStats.blank != legacyStats.blank
        || prodStats.failed != legacyStats.failed)
        return false;
    const auto prodPending = prod.getPendingJobs();
    const auto legacyPending = legacy.getPendingJobs();
    if (prodPending.size() != legacyPending.size())
        return false;
    for (size_t i = 0; i < prodPending.size(); ++i)
    {
        if (prodPending[i].startSample != legacyPending[i].startSample
            || prodPending[i].endSampleExclusive != legacyPending[i].endSampleExclusive
            || prodPending[i].targetRevision != legacyPending[i].targetRevision)
            return false;
    }
    return true;
}

RenderJob makeStage1Job(std::shared_ptr<RenderCache> cache,
                        const RenderCache::PendingJob& pending,
                        std::shared_ptr<const OpenTune::EditableContentSnapshot> snapshot,
                        uint64_t contentRevision)
{
    RenderJob job;
    job.kind = RenderJob::Kind::Stage1Render;
    job.renderCache = std::move(cache);
    job.contentSnapshot = std::move(snapshot);
    job.contentRevision = contentRevision;
    job.startSample = pending.startSample;
    job.endSampleExclusive = pending.endSampleExclusive;
    job.targetRevision = pending.targetRevision;
    return job;
}

RenderJob makeStage2Job(const OpenTune::ContentKey& key,
                        std::shared_ptr<const OpenTune::EditableContentSnapshot> snapshot,
                        uint64_t contentRevision,
                        std::shared_ptr<const juce::AudioBuffer<float>> audioBuffer = {})
{
    RenderJob job;
    job.kind = RenderJob::Kind::Stage2Rebuild;
    job.contentKey = key;
    job.contentSnapshot = std::move(snapshot);
    job.contentRevision = contentRevision;
    job.audioBuffer = std::move(audioBuffer);
    return job;
}

OpenTune::Stage2RequestIdentity stage2IdentityFromJob(const RenderJob& job)
{
    OpenTune::Stage2Request request;
    request.contentKey = job.contentKey;
    request.contentSnapshot = job.contentSnapshot;
    request.audioBuffer = job.audioBuffer;
    request.audioSampleRate = job.audioSampleRate;
    return OpenTune::stage2RequestIdentity(request);
}

} // namespace

// E6 oracle：逐步比较生产有序索引队列与旧线性队列参考实现：队列内容、Stage2 原位
// 替换、Stage1 有序插入、reconcile、discard(cache/nullptr)、revoke/stop 清空与失败结算身份。
bool runLegacyRenderQueueOracleContract()
{
    using namespace OpenTune;
    using Access = RenderWorkerQueueTestAccess;

    const auto compareQueues = [](RenderWorker& worker, const LegacyRenderQueueOracle& oracle,
                                  const std::vector<RenderCache*>& prodCaches,
                                  const std::vector<RenderCache*>& legacyCaches) {
        const auto prod = collectQueueViews([&](const auto& visit) {
            Access::forEachQueued(worker, visit);
        }, prodCaches);
        const auto legacy = collectLegacyQueueViews(oracle, legacyCaches);
        return prod == legacy;
    };

    const auto snapshot5 = std::make_shared<EditableContentSnapshot>();
    snapshot5->contentRevision = 5;
    auto snapshotSubset = [](std::shared_ptr<const EditableContentSnapshot> source,
                             uint64_t revision) {
        auto copy = std::make_shared<EditableContentSnapshot>(*source);
        copy->contentRevision = revision;
        return copy;
    };
    auto canonicalAudio = std::make_shared<juce::AudioBuffer<float>>(1, 64);
    canonicalAudio->clear();

    // Phase A: Stage1 有序插入 / Stage2 原位替换 / 重复 Stage1 忽略。
    {
        int owner = 0;
        std::vector<QueueJobView> executed;
        RenderWorker worker;
        worker.attachExecutionLease({&owner, nullptr, [&](RenderJob& job) {
            executed.push_back(QueueJobView{job.kind, -1, job.startSample,
                job.endSampleExclusive, job.contentRevision, job.targetRevision,
                job.contentSnapshot.get(), job.audioBuffer.get(), job.audioSampleRate, 0});
        }, [](const RenderJob&, const juce::String&) {}});
        worker.pause();
        LegacyRenderQueueOracle oracle;

        auto prodA = std::make_shared<RenderCache>();
        auto prodB = std::make_shared<RenderCache>();
        auto legacyA = std::make_shared<RenderCache>();
        auto legacyB = std::make_shared<RenderCache>();
        prodA->reconcileFullPlanAndRequest({{0, 64}, {64, 128}, {128, 192}}, {{0, 192}}, 1);
        prodB->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
        legacyA->reconcileFullPlanAndRequest({{0, 64}, {64, 128}, {128, 192}}, {{0, 192}}, 1);
        legacyB->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
        const auto prodPendingA = prodA->getPendingJobs();
        const auto prodPendingB = prodB->getPendingJobs();
        const auto legacyPendingA = legacyA->getPendingJobs();
        const auto legacyPendingB = legacyB->getPendingJobs();
        if (!checkRenderContract(prodPendingA.size() == 3 && prodPendingB.size() == 2
                                     && legacyPendingA.size() == 3 && legacyPendingB.size() == 2,
                                 "legacy_oracle_stage1_setup_failed"))
            return false;
        const ContentKey stage2Key{DomainKind::StandaloneClip, 77, 0};
        auto stage2First = makeStage2Job(stage2Key, snapshot5, 5, canonicalAudio);
        stage2First.audioSampleRate = 44100.0;
        auto stage2Replacement = makeStage2Job(stage2Key, snapshotSubset(snapshot5, 6), 6, canonicalAudio);
        stage2Replacement.audioSampleRate = 44100.0;

        bool ok = worker.enqueue(stage2First) && oracle.enqueue(stage2First);
        const auto prodCaches = std::vector<RenderCache*>{prodA.get(), prodB.get()};
        const auto legacyCaches = std::vector<RenderCache*>{legacyA.get(), legacyB.get()};
        ok = ok && compareQueues(worker, oracle, prodCaches, legacyCaches);
        ok = ok && worker.enqueue(makeStage1Job(prodA, prodPendingA[2], snapshot5, 1))
            && oracle.enqueue(makeStage1Job(legacyA, legacyPendingA[2], snapshot5, 1))
            && compareQueues(worker, oracle, prodCaches, legacyCaches);
        ok = ok && worker.enqueue(makeStage1Job(prodA, prodPendingA[0], snapshot5, 1))
            && oracle.enqueue(makeStage1Job(legacyA, legacyPendingA[0], snapshot5, 1))
            && compareQueues(worker, oracle, prodCaches, legacyCaches);
        ok = ok && worker.enqueue(makeStage1Job(prodB, prodPendingB[1], snapshot5, 1))
            && oracle.enqueue(makeStage1Job(legacyB, legacyPendingB[1], snapshot5, 1))
            && compareQueues(worker, oracle, prodCaches, legacyCaches);
        ok = ok && worker.enqueue(makeStage1Job(prodA, prodPendingA[0], snapshot5, 1))
            && oracle.enqueue(makeStage1Job(legacyA, legacyPendingA[0], snapshot5, 1))
            && compareQueues(worker, oracle, prodCaches, legacyCaches)
            && worker.queueDepth() == 4;
        // Stage2 同 key 不同 identity：两者均在原位置替换，不改变队列位置。
        ok = ok && worker.enqueue(stage2Replacement) && oracle.enqueue(stage2Replacement)
            && compareQueues(worker, oracle, prodCaches, legacyCaches);
        ok = ok && worker.enqueue(makeStage1Job(prodA, prodPendingA[1], snapshot5, 1))
            && oracle.enqueue(makeStage1Job(legacyA, legacyPendingA[1], snapshot5, 1))
            && compareQueues(worker, oracle, prodCaches, legacyCaches);
        if (!checkRenderContract(ok, "legacy_oracle_enqueue_steps_mismatch"))
            return false;

        worker.resume();
        worker.drain();
        worker.pause();
        std::vector<QueueJobView> legacyExecuted;
        RenderJob job;
        while (oracle.takeFront(job))
        {
            legacyExecuted.push_back(QueueJobView{job.kind, -1, job.startSample,
                job.endSampleExclusive, job.contentRevision, job.targetRevision,
                job.contentSnapshot.get(), job.audioBuffer.get(), job.audioSampleRate, 0});
        }
        bool executionMatches = executed.size() == legacyExecuted.size();
        for (size_t i = 0; executionMatches && i < executed.size(); ++i)
        {
            const auto& prod = executed[i];
            const auto& legacy = legacyExecuted[i];
            executionMatches = prod.kind == legacy.kind
                && prod.startSample == legacy.startSample
                && prod.contentRevision == legacy.contentRevision
                && prod.targetRevision == legacy.targetRevision
                && prod.contentSnapshot == legacy.contentSnapshot;
        }
        if (!checkRenderContract(executionMatches && executed.size() == 5,
                                 "legacy_oracle_take_order_mismatch"))
            return false;
        worker.detachExecutionLease(&owner);
    }

    // Phase B: reconcile 同步（保留/替换/淘汰排队项）与 Stage2 原位替换。
    {
        int owner = 0;
        RenderWorker worker;
        worker.attachExecutionLease({&owner, nullptr, [](RenderJob&) {},
                                    [](const RenderJob&, const juce::String&) {}});
        worker.pause();
        LegacyRenderQueueOracle oracle;
        auto prodC = std::make_shared<RenderCache>();
        auto legacyC = std::make_shared<RenderCache>();
        auto snapC5 = std::make_shared<EditableContentSnapshot>();
        snapC5->contentRevision = 5;
        auto snapC6 = std::make_shared<EditableContentSnapshot>();
        snapC6->contentRevision = 6;
        auto snapC7 = std::make_shared<EditableContentSnapshot>();
        snapC7->contentRevision = 7;
        prodC->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 5);
        legacyC->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 5);
        RenderJob prodTemplate = makeStage1Job(prodC, RenderCache::PendingJob{}, snapC5, 6);
        RenderJob legacyTemplate = makeStage1Job(legacyC, RenderCache::PendingJob{}, snapC5, 6);
        const ContentKey stage2Key{DomainKind::StandaloneClip, 78, 0};
        auto stage2Small = makeStage2Job(stage2Key, snapC5, 1);
        auto stage2Large = makeStage2Job(stage2Key, snapC7, 2);
        const auto prodCaches = std::vector<RenderCache*>{prodC.get()};
        const auto legacyCaches = std::vector<RenderCache*>{legacyC.get()};
        bool ok = worker.enqueue(stage2Small) && oracle.enqueue(stage2Small)
            && compareQueues(worker, oracle, prodCaches, legacyCaches);
        worker.reconcileAndSyncStage1Queue(prodTemplate, [&] {
            prodC->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 6);
        });
        oracle.reconcileAndSync(legacyTemplate, [&] {
            legacyC->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 6);
        });
        ok = ok && compareQueues(worker, oracle, prodCaches, legacyCaches)
            && worker.queueDepth() == 3;
        if (!checkRenderContract(ok, "legacy_oracle_reconcile_enqueue_mismatch"))
            return false;

        prodTemplate.contentSnapshot = snapC7;
        prodTemplate.contentRevision = 7;
        legacyTemplate.contentSnapshot = snapC7;
        legacyTemplate.contentRevision = 7;
        worker.reconcileAndSyncStage1Queue(prodTemplate, [&] {
            prodC->reconcileFullPlanAndRequest({{64, 128}}, {{64, 128}}, 7);
        });
        oracle.reconcileAndSync(legacyTemplate, [&] {
            legacyC->reconcileFullPlanAndRequest({{64, 128}}, {{64, 128}}, 7);
        });
        ok = compareQueues(worker, oracle, prodCaches, legacyCaches)
            && worker.queueDepth() == 2;
        if (!checkRenderContract(ok, "legacy_oracle_reconcile_shrink_mismatch"))
            return false;
        ok = worker.enqueue(stage2Large) && oracle.enqueue(stage2Large)
            && compareQueues(worker, oracle, prodCaches, legacyCaches);
        if (!checkRenderContract(ok, "legacy_oracle_stage2_after_sync_mismatch"))
            return false;
        worker.detachExecutionLease(&owner);
    }

    // Phase C: discard(cache) / discard(nullptr) 队列筛选与失败结算身份。
    {
        int owner = 0;
        RenderWorker worker;
        worker.attachExecutionLease({&owner, nullptr, [](RenderJob&) {},
                                    [](const RenderJob&, const juce::String&) {}});
        worker.pause();
        LegacyRenderQueueOracle oracle;
        auto prodA = std::make_shared<RenderCache>();
        auto prodB = std::make_shared<RenderCache>();
        auto legacyA = std::make_shared<RenderCache>();
        auto legacyB = std::make_shared<RenderCache>();
        prodA->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
        prodB->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
        legacyA->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
        legacyB->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
        auto snap1 = std::make_shared<EditableContentSnapshot>();
        snap1->contentRevision = 1;
        const auto prodPendingA = prodA->getPendingJobs();
        const auto prodPendingB = prodB->getPendingJobs();
        const auto legacyPendingA = legacyA->getPendingJobs();
        const auto legacyPendingB = legacyB->getPendingJobs();
        const ContentKey stage2Key{DomainKind::StandaloneClip, 79, 0};
        bool ok = true;
        for (size_t i = 0; i < prodPendingA.size(); ++i)
            ok = ok && worker.enqueue(makeStage1Job(prodA, prodPendingA[i], snap1, 1))
                && oracle.enqueue(makeStage1Job(legacyA, legacyPendingA[i], snap1, 1));
        for (size_t i = 0; i < prodPendingB.size(); ++i)
            ok = ok && worker.enqueue(makeStage1Job(prodB, prodPendingB[i], snap1, 1))
                && oracle.enqueue(makeStage1Job(legacyB, legacyPendingB[i], snap1, 1));
        ok = ok && worker.enqueue(makeStage2Job(stage2Key, snap1, 1))
            && oracle.enqueue(makeStage2Job(stage2Key, snap1, 1));
        const auto prodCaches = std::vector<RenderCache*>{prodA.get(), prodB.get()};
        const auto legacyCaches = std::vector<RenderCache*>{legacyA.get(), legacyB.get()};
        ok = ok && compareQueues(worker, oracle, prodCaches, legacyCaches)
            && worker.queueDepth() == 5;
        if (!checkRenderContract(ok, "legacy_oracle_discard_setup_failed"))
            return false;

        worker.discardStage1Queue(prodA.get());
        oracle.discardStage1Queue(legacyA.get());
        ok = compareQueues(worker, oracle, prodCaches, legacyCaches)
            && worker.queueDepth() == 3
            && sameCacheSettlement(*prodA, *legacyA)
            && sameCacheSettlement(*prodB, *legacyB)
            && prodA->getChunkStats().failed == 2;
        if (!checkRenderContract(ok, "legacy_oracle_discard_cache_mismatch"))
            return false;

        worker.discardStage1Queue(nullptr);
        oracle.discardStage1Queue(nullptr);
        ok = compareQueues(worker, oracle, prodCaches, legacyCaches)
            && worker.queueDepth() == 1
            && sameCacheSettlement(*prodA, *legacyA)
            && sameCacheSettlement(*prodB, *legacyB)
            && prodB->getChunkStats().failed == 2
            && Access::stage1IndexEmpty(worker);
        if (!checkRenderContract(ok, "legacy_oracle_discard_all_mismatch"))
            return false;
        worker.detachExecutionLease(&owner);
    }

    // Phase D: revoke 与 stop 清空队列/索引与失败结算身份。
    {
        const auto runClear = [&](bool useStop) {
            int owner = 0;
            RenderWorker worker;
            worker.attachExecutionLease({&owner, nullptr, [](RenderJob&) {},
                                        [](const RenderJob&, const juce::String&) {}});
            worker.pause();
            LegacyRenderQueueOracle oracle;
            auto prodCache = std::make_shared<RenderCache>();
            auto legacyCache = std::make_shared<RenderCache>();
            prodCache->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
            legacyCache->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
            auto snap = std::make_shared<EditableContentSnapshot>();
            snap->contentRevision = 1;
            const auto prodPending = prodCache->getPendingJobs();
            const auto legacyPending = legacyCache->getPendingJobs();
            bool ok = prodPending.size() == 2 && legacyPending.size() == 2;
            for (size_t i = 0; ok && i < prodPending.size(); ++i)
                ok = worker.enqueue(makeStage1Job(prodCache, prodPending[i], snap, 1))
                    && oracle.enqueue(makeStage1Job(legacyCache, legacyPending[i], snap, 1));
            const ContentKey stage2Key{DomainKind::StandaloneClip, 80, 0};
            ok = ok && worker.enqueue(makeStage2Job(stage2Key, snap, 1))
                && oracle.enqueue(makeStage2Job(stage2Key, snap, 1))
                && worker.queueDepth() == 3;
            if (!checkRenderContract(ok, "legacy_oracle_clear_setup_failed"))
                return false;
            if (useStop)
            {
                oracle.stop();
                worker.stop();
            }
            else
            {
                oracle.revoke();
                worker.revokeExecutionLease(&owner);
            }
            const auto prodCaches = std::vector<RenderCache*>{prodCache.get()};
            const auto legacyCaches = std::vector<RenderCache*>{legacyCache.get()};
            const bool cleared = compareQueues(worker, oracle, prodCaches, legacyCaches)
                && worker.queueDepth() == 0
                && Access::indexesEmpty(worker)
                && Access::stage2InFlightEmpty(worker)
                && sameCacheSettlement(*prodCache, *legacyCache)
                && prodCache->getChunkStats().failed == 2;
            if (!checkRenderContract(cleared, useStop
                                         ? "legacy_oracle_stop_clear_mismatch"
                                         : "legacy_oracle_revoke_clear_mismatch"))
                return false;
            return true;
        };
        if (!runClear(false) || !runClear(true))
            return false;
    }
    return true;
}

// 有序队列：Stage1 按 (cache, startSample) 有序插入与同步，Stage2 原位替换，
// 混合调度执行顺序与旧线性查找实现逐项一致。
bool runOrderedRenderQueueContract()
{
    using namespace OpenTune;
    struct Executed
    {
        RenderJob::Kind kind;
        const RenderCache* cache;
        int64_t startSample;
        uint64_t contentRevision;
    };
    int owner = 0;
    std::vector<Executed> executed;
    RenderWorker worker;
    worker.attachExecutionLease({&owner, nullptr, [&](RenderJob& job) {
        executed.push_back({job.kind, job.renderCache.get(), job.startSample, job.contentRevision});
        if (job.kind == RenderJob::Kind::Stage1Render && job.renderCache != nullptr)
            job.renderCache->completeChunkRenderFailure(job.startSample, job.targetRevision);
    }, [](const RenderJob&, const juce::String&) {}});
    worker.pause();

    const auto snapshot = std::make_shared<EditableContentSnapshot>();
    snapshot->contentRevision = 1;
    const auto makeStage1 = [&](std::shared_ptr<RenderCache> cache,
                                const RenderCache::PendingJob& pending) {
        RenderJob job;
        job.kind = RenderJob::Kind::Stage1Render;
        job.renderCache = std::move(cache);
        job.contentSnapshot = snapshot;
        job.contentRevision = 1;
        job.startSample = pending.startSample;
        job.endSampleExclusive = pending.endSampleExclusive;
        job.targetRevision = pending.targetRevision;
        return job;
    };
    const auto makeStage2 = [](const ContentKey& key, uint64_t revision) {
        RenderJob job;
        job.kind = RenderJob::Kind::Stage2Rebuild;
        job.contentKey = key;
        job.contentSnapshot = std::make_shared<EditableContentSnapshot>();
        job.contentRevision = revision;
        return job;
    };

    auto cacheA = std::make_shared<RenderCache>();
    cacheA->reconcileFullPlanAndRequest({{0, 64}, {64, 128}, {128, 192}}, {{0, 192}}, 1);
    auto cacheB = std::make_shared<RenderCache>();
    cacheB->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 1);
    const auto pendingA = cacheA->getPendingJobs();
    const auto pendingB = cacheB->getPendingJobs();
    if (!checkRenderContract(pendingA.size() == 3 && pendingB.size() == 2, "ordered_queue_setup"))
        return false;

    const ContentKey stage2Key{DomainKind::StandaloneClip, 77, 0};
    bool ok = worker.enqueue(makeStage2(stage2Key, 1))
        && worker.enqueue(makeStage1(cacheA, pendingA[2]))
        && worker.enqueue(makeStage1(cacheA, pendingA[0]))
        && worker.enqueue(makeStage1(cacheA, pendingA[1]))
        && worker.enqueue(makeStage1(cacheA, pendingA[1]))
        && worker.queueDepth() == 4
        && worker.enqueue(makeStage1(cacheB, pendingB[1]))
        && worker.enqueue(makeStage1(cacheB, pendingB[0]))
        && worker.enqueue(makeStage2(stage2Key, 2))
        && worker.queueDepth() == 6;
    if (!checkRenderContract(ok, "ordered_queue_enqueue_contract"))
        return false;

    worker.resume();
    worker.drain();
    worker.pause();
    const RenderJob::Kind s1 = RenderJob::Kind::Stage1Render;
    const RenderJob::Kind s2 = RenderJob::Kind::Stage2Rebuild;
    const std::vector<Executed> expectedFirst{
        {s2, nullptr, 0, 2},
        {s1, cacheA.get(), 0, 1},
        {s1, cacheA.get(), 64, 1},
        {s1, cacheA.get(), 128, 1},
        {s1, cacheB.get(), 0, 1},
        {s1, cacheB.get(), 64, 1}};
    if (!checkRenderContract(executed.size() == expectedFirst.size()
            && std::equal(executed.begin(), executed.end(), expectedFirst.begin(),
                [](const Executed& a, const Executed& b) {
                    return a.kind == b.kind && a.cache == b.cache
                        && a.startSample == b.startSample
                        && a.contentRevision == b.contentRevision;
                }),
            "ordered_queue_execution_order"))
        return false;

    // 场景二：reconcile 同步按 start 有序归并，保留 Stage2 邻接位置。
    executed.clear();
    const ContentKey stage2Key2{DomainKind::StandaloneClip, 78, 0};
    auto cacheC = std::make_shared<RenderCache>();
    auto snapC = std::make_shared<EditableContentSnapshot>();
    snapC->contentRevision = 6;
    RenderJob templateJob;
    templateJob.kind = RenderJob::Kind::Stage1Render;
    templateJob.renderCache = cacheC;
    templateJob.contentSnapshot = snapC;
    templateJob.contentRevision = 6;
    cacheC->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 5);
    ok = worker.enqueue(makeStage2(stage2Key2, 1));
    worker.reconcileAndSyncStage1Queue(templateJob, [&] {
        cacheC->reconcileFullPlanAndRequest({{0, 64}, {64, 128}}, {{0, 128}}, 6);
    });
    ok = ok && worker.queueDepth() == 3;
    if (!checkRenderContract(ok, "ordered_queue_sync_enqueue"))
        return false;

    auto snapC7 = std::make_shared<EditableContentSnapshot>();
    snapC7->contentRevision = 7;
    templateJob.contentSnapshot = snapC7;
    templateJob.contentRevision = 7;
    worker.reconcileAndSyncStage1Queue(templateJob, [&] {
        cacheC->reconcileFullPlanAndRequest({{64, 128}}, {{64, 128}}, 7);
    });
    ok = worker.queueDepth() == 2 && worker.enqueue(makeStage2(stage2Key2, 2));
    if (!checkRenderContract(ok, "ordered_queue_sync_shrink"))
        return false;

    worker.resume();
    worker.drain();
    const std::vector<Executed> expectedSecond{
        {s2, nullptr, 0, 2},
        {s1, cacheC.get(), 64, 7}};
    return checkRenderContract(executed.size() == expectedSecond.size()
            && std::equal(executed.begin(), executed.end(), expectedSecond.begin(),
                [](const Executed& a, const Executed& b) {
                    return a.kind == b.kind && a.cache == b.cache
                        && a.startSample == b.startSample
                        && a.contentRevision == b.contentRevision;
                }),
        "ordered_queue_sync_execution_order");
}

namespace OpenTune
{
namespace
{
// bbfe5280 旧实现：Result 构造前按 const 引用拷贝一次声码器输出。
Result<std::vector<float>> legacyVocoderResultCopiesAudio(const std::vector<float>& audio)
{
    return Result<std::vector<float>>::success(audio);
}

// bbfe5280 旧实现：发布缓冲先 clear 再 assign 逐样本拷贝裁剪结果。
// 保留旧控制流，仅供测试作 oracle，生产代码不可达。
bool legacyPreparePublishedAudioFromSynthesis(int64_t publishSampleCount,
                                              int64_t synthSampleCount,
                                              const std::vector<float>& synthesizedAudio,
                                              std::vector<float>& publishedAudio)
{
    publishedAudio.clear();

    if (publishSampleCount <= 0 || synthSampleCount <= 0)
        return false;

    if (synthesizedAudio.size() != static_cast<size_t>(synthSampleCount))
        return false;

    publishedAudio.assign(synthesizedAudio.begin(),
                          synthesizedAudio.begin() + static_cast<size_t>(publishSampleCount));
    return true;
}
} // namespace
} // namespace OpenTune

// E7：vocoder 输出经 Result 与发布缓冲只移动所有权；裁剪结果与 bbfe5280
// 旧复制路径（oracle）逐样本相等。
bool runVocoderPublishOwnershipContract()
{
    using namespace OpenTune;
    std::vector<float> synth(1024);
    for (size_t i = 0; i < synth.size(); ++i)
        synth[i] = 0.001f * static_cast<float>(i);
    const std::vector<float> expected(synth.begin(), synth.begin() + 1000);
    const float* synthData = synth.data();
    const std::vector<float> legacySynth(synth);
    // 旧路径拷贝构造 Result，源与结果各自保留一份数据。
    const auto legacyResult = legacyVocoderResultCopiesAudio(synth);
    auto result = Result<std::vector<float>>::success(std::move(synth));
    if (!checkRenderContract(result.ok() && result.value().data() == synthData,
                             "vocoder_result_copied_audio"))
        return false;
    if (!checkRenderContract(legacyResult.ok()
            && legacyResult.value() == result.value()
            && legacyResult.value().data() != result.value().data(),
            "vocoder_result_legacy_oracle_mismatch"))
        return false;

    std::vector<float> published;
    std::vector<float> legacyPublished;
    if (!checkRenderContract(
            testPreparePublishedAudioFromSynthesis(
                1000, 1024, std::move(result).value(), published),
            "vocoder_publish_slice_failed"))
        return false;
    if (!checkRenderContract(published.size() == expected.size()
            && std::equal(published.begin(), published.end(), expected.begin()),
            "vocoder_publish_samples_mismatch"))
        return false;
    if (!checkRenderContract(published.data() == synthData,
                             "vocoder_publish_slice_copied_audio"))
        return false;
    if (!checkRenderContract(
            legacyPreparePublishedAudioFromSynthesis(1000, 1024, legacySynth, legacyPublished)
                && legacyPublished == published,
            "vocoder_publish_slice_oracle_mismatch"))
        return false;

    std::vector<float> fullSynth(512, 0.375f);
    const float* fullData = fullSynth.data();
    std::vector<float> fullPublished;
    if (!checkRenderContract(
            testPreparePublishedAudioFromSynthesis(
                512, 512, std::move(fullSynth), fullPublished)
                && fullPublished.data() == fullData
                && std::all_of(fullPublished.begin(), fullPublished.end(),
                               [](float value) { return value == 0.375f; }),
            "vocoder_publish_move_not_exact"))
        return false;
    const std::vector<float> legacyFullSource(512, 0.375f);
    std::vector<float> legacyFullPublished;
    if (!checkRenderContract(
            legacyPreparePublishedAudioFromSynthesis(512, 512, legacyFullSource,
                                                     legacyFullPublished)
                && legacyFullPublished == fullPublished
                && legacyFullPublished.data() != legacyFullSource.data(),
            "vocoder_publish_full_oracle_mismatch"))
        return false;

    std::vector<float> wrong(7, 1.0f);
    std::vector<float> untouched(3, 0.25f);
    const float* wrongData = wrong.data();
    std::vector<float> legacyWrong(7, 1.0f);
    std::vector<float> legacyUntouched(3, 0.25f);
    if (!checkRenderContract(
            !testPreparePublishedAudioFromSynthesis(7, 8, std::move(wrong), untouched)
                && wrong.size() == 7 && wrong.data() == wrongData
                && std::all_of(wrong.begin(), wrong.end(),
                               [](float value) { return value == 1.0f; })
                && untouched.size() == 3 && untouched.front() == 0.25f,
            "vocoder_publish_invalid_length_accepted"))
        return false;
    return checkRenderContract(
        !legacyPreparePublishedAudioFromSynthesis(7, 8, legacyWrong, legacyUntouched),
        "vocoder_publish_invalid_length_oracle_mismatch");
}

// E1：Stage1 未结算时修改 TimeGrid，Stage2 请求保存一次；结算后按最新已发布
// 快照生成一次，发布源自带时间拉伸缓存，导出包含修音结果。
bool runStage2PendingTimeGridContract()
{
    using namespace OpenTune;
    using Result = RenderCache::ChunkRenderResult;
    const ContentKey key{DomainKind::StandaloneClip, 971, 0};
    constexpr int kSamples = 16384;
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, kSamples);
    for (int i = 0; i < kSamples; ++i)
        pcm->setSample(0, i, 0.5f);
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};
    const double durationSeconds =
        TimeCoordinate::samplesToSeconds(kSamples, RenderCache::kSampleRate);
    const auto identityGrid = TimeGridSnapshot::makeIdentity(durationSeconds);
    if (!checkRenderContract(identityGrid != nullptr, "e1_identity_grid_failed"))
        return false;

    std::vector<TimeHandle> handles = identityGrid->handles();
    TimeHandle warpHandle;
    warpHandle.id = 99;
    warpHandle.source_seconds = 0.15;
    warpHandle.output_seconds = 0.2;
    warpHandle.kind = HandleKind::UserAdded;
    handles.insert(handles.begin() + 1, warpHandle);
    const auto warpedGrid = TimeGridSnapshot::makeFromHandles(std::move(handles));
    if (!checkRenderContract(warpedGrid != nullptr && !warpedGrid->isIdentity(),
                             "e1_warped_grid_failed"))
        return false;

    const auto makeSnapshot = [&](std::shared_ptr<const TimeGridSnapshot> grid,
                                  uint64_t contentRevision,
                                  uint64_t timeGridRevision) {
        auto snapshot = std::make_shared<EditableContentSnapshot>();
        snapshot->audioBuffer = pcm;
        snapshot->audioSampleRate = RenderCache::kSampleRate;
        snapshot->audioRevision = 1;
        snapshot->nativeSource = native;
        snapshot->firstCanonicalSample = 0;
        snapshot->timeGrid = std::move(grid);
        snapshot->contentRevision = contentRevision;
        snapshot->timeGridRevision = timeGridRevision;
        return snapshot;
    };

    ContentRenderService service;
    auto cache = service.getOrCreateRenderCache(key);
    int owner = 0;
    std::atomic<int> stage2Runs{0};
    service.attachExecutionLease({&owner, nullptr, [&](RenderJob& job) {
        if (job.kind != RenderJob::Kind::Stage2Rebuild)
            return;
        stage2Runs.fetch_add(1);
        Stage2TimeStretchRebuilder::Request request;
        request.contentKey = job.contentKey;
        request.contentSnapshot = job.contentSnapshot;
        request.audioBuffer = job.audioBuffer;
        request.audioSampleRate = job.audioSampleRate;
        Stage2TimeStretchRebuilder::rebuild(service, request);
    }});

    PlaybackReadSource source;
    source.contentSnapshot = makeSnapshot(identityGrid, 1, 0);
    source.renderCache = cache;
    source.nativeSource = native;
    source.canonicalBuffer = pcm;
    source.canonicalSampleRate = RenderCache::kSampleRate;
    source.firstCanonicalSample = 0;
    service.publishPlaybackSource(key, source);

    PlaybackReadSource published;
    bool ok = service.getPlaybackReadSource(key, published)
        && published.timeStretchCache == &service.getTimeStretchCache();
    if (!checkRenderContract(ok, "e1_published_source_missing_stretch_cache"))
        return false;

    cache->reconcileFullPlanAndRequest({{0, kSamples}}, {{0, kSamples}}, 1);
    ok = !cache->isCanonicalSettled();
    if (!checkRenderContract(ok, "e1_stage1_not_pending"))
        return false;

    service.republishPlaybackSource(key, makeSnapshot(warpedGrid, 2, 1));
    service.getTimeStretchCache().invalidate(key);
    ok = service.enqueueStage2RebuildWhenCanonicalSettled(key);
    if (!checkRenderContract(ok && !cache->isCanonicalSettled()
                                 && stage2Runs.load() == 0
                                 && service.renderQueueDepth() == 0,
                             "e1_pending_request_not_saved"))
        return false;

    const auto jobs = cache->getPendingJobs();
    if (!checkRenderContract(jobs.size() == 1 && cache->claimPendingJob(jobs.front()),
                             "e1_stage1_claim_failed"))
        return false;
    const auto result = runChunkCompletion(*cache, 0, kSamples,
                                           std::vector<float>(kSamples, 1.0f),
                                           jobs.front().targetRevision);
    if (!checkRenderContract(result == Result::Published && cache->isCanonicalSettled(),
                             "e1_stage1_settle_failed"))
        return false;

    // 模拟最后一个 Stage1 chunk 的完成回调（消息线程同步入队）。
    ok = service.enqueueStage2RebuildWhenCanonicalSettled(key);
    service.drainRenderWorker();
    ok = ok && stage2Runs.load() == 1;
    if (!checkRenderContract(ok, "e1_stage2_not_generated_once"))
        return false;

    PlaybackReadSource readSource;
    ok = service.getPlaybackReadSource(key, readSource)
        && readSource.timeStretchCache == &service.getTimeStretchCache()
        && readSource.contentSnapshot->contentRevision == 2
        && readSource.contentSnapshot->timeGridRevision == 1;
    if (!checkRenderContract(ok, "e1_published_source_not_latest_timegrid"))
        return false;

    juce::AudioBuffer<float> exported(1, kSamples);
    exported.clear();
    const PlaybackReadRequest request(readSource, 0, TimeCoordinate::kRenderSampleRate,
                                      kSamples, 0.0);
    const int wrote = readExportPlaybackAudio(request, exported, 0);
    ok = wrote > 0 && exported.getMagnitude(0, 0, wrote) > 0.1f;
    if (!checkRenderContract(ok, "e1_export_missing_stage2_audio"))
        return false;

    service.detachExecutionLease(&owner);
    return true;
}

// E1：Stage2 运行中同 key 按 identity 合并：同 identity 丢弃，不同 identity 只保留
// 最新一个待当前回调结束后再执行一次；回退到运行中 identity 清空 latest。
bool runStage2InFlightRequestCoalescingContract()
{
    using namespace OpenTune;
    using Result = RenderCache::ChunkRenderResult;
    const ContentKey keyBase{DomainKind::StandaloneClip, 980, 0};
    constexpr int kSamples = 16384;
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, kSamples);
    for (int i = 0; i < kSamples; ++i)
        pcm->setSample(0, i, 0.5f);
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};
    const double durationSeconds =
        TimeCoordinate::samplesToSeconds(kSamples, RenderCache::kSampleRate);
    const auto identityGrid = TimeGridSnapshot::makeIdentity(durationSeconds);
    if (!checkRenderContract(identityGrid != nullptr, "e1_inflight_identity_grid_failed"))
        return false;

    const auto makeWarpedGrid = [&](double onsetOutputSeconds) {
        std::vector<TimeHandle> handles = identityGrid->handles();
        TimeHandle warpHandle;
        warpHandle.id = 99;
        warpHandle.source_seconds = 0.15;
        warpHandle.output_seconds = onsetOutputSeconds;
        warpHandle.kind = HandleKind::UserAdded;
        handles.insert(handles.begin() + 1, warpHandle);
        return TimeGridSnapshot::makeFromHandles(std::move(handles));
    };
    const auto warpedGrid = makeWarpedGrid(0.2);
    if (!checkRenderContract(warpedGrid != nullptr && !warpedGrid->isIdentity(),
                             "e1_inflight_warped_grid_failed"))
        return false;

    const auto makeSnapshot = [&](std::shared_ptr<const TimeGridSnapshot> grid,
                                  uint64_t contentRevision,
                                  uint64_t timeGridRevision) {
        auto snapshot = std::make_shared<EditableContentSnapshot>();
        snapshot->audioBuffer = pcm;
        snapshot->audioSampleRate = RenderCache::kSampleRate;
        snapshot->audioRevision = 1;
        snapshot->nativeSource = native;
        snapshot->firstCanonicalSample = 0;
        snapshot->timeGrid = std::move(grid);
        snapshot->contentRevision = contentRevision;
        snapshot->timeGridRevision = timeGridRevision;
        return snapshot;
    };
    const auto publishAndSettle = [&](ContentRenderService& service, const ContentKey& key,
                                      std::shared_ptr<const EditableContentSnapshot> snapshot) {
        auto cache = service.getOrCreateRenderCache(key);
        PlaybackReadSource source;
        source.contentSnapshot = snapshot;
        source.renderCache = cache;
        source.nativeSource = native;
        source.canonicalBuffer = pcm;
        source.canonicalSampleRate = RenderCache::kSampleRate;
        source.firstCanonicalSample = 0;
        service.publishPlaybackSource(key, source);
        cache->reconcileFullPlanAndRequest({{0, kSamples}}, {{0, kSamples}},
                                           snapshot->contentRevision);
        const auto jobs = cache->getPendingJobs();
        if (jobs.size() != 1 || !cache->claimPendingJob(jobs.front())
            || runChunkCompletion(*cache, 0, kSamples, std::vector<float>(kSamples, 1.0f),
                                  jobs.front().targetRevision) != Result::Published
            || !cache->isCanonicalSettled())
            return false;
        return true;
    };

    struct Gate {
        std::mutex mutex;
        std::condition_variable cv;
        int entered{0};
        bool releaseFirst{false};
        std::vector<Stage2RequestIdentity> executed;
    };
    const auto waitEntered = [](Gate& gate, int expected) {
        std::unique_lock<std::mutex> lk(gate.mutex);
        return gate.cv.wait_for(lk, std::chrono::seconds(10),
                                [&] { return gate.entered >= expected; });
    };
    const auto releaseFirst = [](Gate& gate) {
        {
            std::lock_guard<std::mutex> lk(gate.mutex);
            gate.releaseFirst = true;
        }
        gate.cv.notify_all();
    };
    const auto executedIdentities = [](Gate& gate) {
        std::lock_guard<std::mutex> lk(gate.mutex);
        return gate.executed;
    };
    const auto attachGateLease = [](ContentRenderService& service, int& owner, Gate& gate) {
        service.attachExecutionLease({&owner, nullptr, [&](RenderJob& job) {
            if (job.kind != RenderJob::Kind::Stage2Rebuild)
                return;
            const auto identity = stage2IdentityFromJob(job);
            std::unique_lock<std::mutex> lk(gate.mutex);
            gate.executed.push_back(identity);
            const int run = ++gate.entered;
            gate.cv.notify_all();
            if (run == 1)
                gate.cv.wait(lk, [&] { return gate.releaseFirst; });
        }, [](const RenderJob&, const juce::String&) {}});
    };

    // 场景 1：运行中同源同 identity 请求被丢弃且清空 latest，只执行一次。
    {
        ContentRenderService service;
        const ContentKey key{keyBase.domainKind, 981, 0};
        Gate gate;
        int owner = 0;
        const auto snapshot = makeSnapshot(warpedGrid, 1, 1);
        if (!checkRenderContract(publishAndSettle(service, key, snapshot),
                                 "e1_inflight_same_source_setup_failed"))
            return false;
        attachGateLease(service, owner, gate);
        bool ok = service.enqueueStage2RebuildWhenCanonicalSettled(key)
            && waitEntered(gate, 1);
        const bool secondAccepted = service.enqueueStage2RebuildWhenCanonicalSettled(key);
        ok = ok && secondAccepted && service.renderQueueDepth() == 0;
        releaseFirst(gate);
        service.drainRenderWorker();
        const auto executed = executedIdentities(gate);
        ok = ok && executed.size() == 1 && executed.front().contentKey == key
            && executed.front().timeGridRevision == 1 && service.renderInFlight() == 0;
        service.detachExecutionLease(&owner);
        if (!checkRenderContract(ok, "e1_inflight_same_source_executed_twice"))
            return false;
    }

    // 场景 2：运行中 TimeGrid 多次更新，只再追加最新一次（B 被 C 覆盖）。
    {
        ContentRenderService service;
        const ContentKey key{keyBase.domainKind, 982, 0};
        Gate gate;
        int owner = 0;
        const auto snapshot = makeSnapshot(warpedGrid, 1, 1);
        if (!checkRenderContract(publishAndSettle(service, key, snapshot),
                                 "e1_inflight_latest_setup_failed"))
            return false;
        attachGateLease(service, owner, gate);
        bool ok = service.enqueueStage2RebuildWhenCanonicalSettled(key)
            && waitEntered(gate, 1);
        ok = ok && service.republishPlaybackSource(key, makeSnapshot(warpedGrid, 1, 2))
            && service.enqueueStage2RebuildWhenCanonicalSettled(key)
            && service.renderQueueDepth() == 0;
        ok = ok && service.republishPlaybackSource(key, makeSnapshot(warpedGrid, 1, 3))
            && service.enqueueStage2RebuildWhenCanonicalSettled(key)
            && service.renderQueueDepth() == 0;
        releaseFirst(gate);
        service.drainRenderWorker();
        const auto executed = executedIdentities(gate);
        ok = ok && executed.size() == 2
            && executed[0].timeGridRevision == 1 && executed[1].timeGridRevision == 3
            && executed[0].contentRevision == 1 && executed[1].contentRevision == 1
            && service.renderInFlight() == 0;
        service.detachExecutionLease(&owner);
        if (!checkRenderContract(ok, "e1_inflight_latest_not_coalesced"))
            return false;
    }

    // 场景 3：运行中先更新到不同 identity，再回退到运行中同一 identity：
    // 丢弃回退请求并清空 latest，不追加执行。
    {
        ContentRenderService service;
        const ContentKey key{keyBase.domainKind, 983, 0};
        Gate gate;
        int owner = 0;
        const auto snapshot = makeSnapshot(warpedGrid, 1, 1);
        if (!checkRenderContract(publishAndSettle(service, key, snapshot),
                                 "e1_inflight_rollback_setup_failed"))
            return false;
        attachGateLease(service, owner, gate);
        bool ok = service.enqueueStage2RebuildWhenCanonicalSettled(key)
            && waitEntered(gate, 1);
        ok = ok && service.republishPlaybackSource(key, makeSnapshot(warpedGrid, 1, 2))
            && service.enqueueStage2RebuildWhenCanonicalSettled(key);
        // 同版本同 revision 的新 snapshot 指针：identity 只按版本字段判断。
        ok = ok && service.republishPlaybackSource(key, makeSnapshot(warpedGrid, 1, 1))
            && service.enqueueStage2RebuildWhenCanonicalSettled(key)
            && service.renderQueueDepth() == 0;
        releaseFirst(gate);
        service.drainRenderWorker();
        const auto executed = executedIdentities(gate);
        ok = ok && executed.size() == 1 && executed.front().timeGridRevision == 1
            && service.renderInFlight() == 0;
        service.detachExecutionLease(&owner);
        if (!checkRenderContract(ok, "e1_inflight_rollback_appended"))
            return false;
    }
    return true;
}

namespace OpenTune
{
namespace
{
struct LegacyPreparedEditDependency
{
    std::shared_ptr<const std::vector<float>> audio;
    int64_t startSample{0};
    int64_t endSampleExclusive{0};
    uint64_t audioRevision{0};
};

// bbfe5280 RenderCache::buildPrepared 旧实现：全量遍历 canonical chunks 求与
// support 相交的 edit 依赖，保留旧控制流；仅供测试作 oracle，生产代码不可达。
template <typename CanonicalChunks, typename Source, typename Support>
std::vector<LegacyPreparedEditDependency> legacyCollectEditDependencies(
    const CanonicalChunks& chunks, const Source& source, const Support& support)
{
    std::vector<LegacyPreparedEditDependency> edits;
    for (const auto& edit : chunks) {
        if (!edit.audio || edit.audio->empty())
            continue;
        const int64_t editGlobalBegin = source.firstCanonicalSample + edit.startSample;
        const int64_t editGlobalEnd = source.firstCanonicalSample + edit.endSampleExclusive;
        if (editGlobalEnd <= support.begin || editGlobalBegin >= support.end)
            continue;
        edits.push_back(
            { edit.audio, edit.startSample, edit.endSampleExclusive, edit.audioRevision });
    }
    return edits;
}

template <typename ActualEdits>
bool legacyEditDependenciesEqual(const std::vector<LegacyPreparedEditDependency>& expected,
                                 const ActualEdits& actual)
{
    if (expected.size() != actual.size())
        return false;
    for (size_t i = 0; i < expected.size(); ++i) {
        const auto& lhs = expected[i];
        const auto& rhs = actual[i];
        if (lhs.audio != rhs.audio
            || lhs.startSample != rhs.startSample
            || lhs.endSampleExclusive != rhs.endSampleExclusive
            || lhs.audioRevision != rhs.audioRevision)
            return false;
    }
    return true;
}

template <typename Playback>
bool verifyPreparedDependenciesAgainstLegacyOracle(const Playback& playback, double targetSr,
                                                   const char* reason)
{
    const auto viewIt = playback->prepared.find(targetSr);
    if (!checkRenderContract(viewIt != playback->prepared.end() && viewIt->second.ready
            && viewIt->second.prepared != nullptr && playback->canonical != nullptr,
            reason))
        return false;
    ResamplingManager oracleResampler;
    for (const auto& chunk : viewIt->second.prepared->chunks) {
        const auto support = oracleResampler.requiredInputRange(
            RenderCache::kSampleRate, targetSr, chunk.startSample, chunk.endSampleExclusive);
        if (support.empty())
            continue;
        const auto expected = legacyCollectEditDependencies(
            playback->canonical->chunks, playback->source, support);
        if (!checkRenderContract(
                legacyEditDependenciesEqual(expected, chunk.dependencies.edits), reason))
            return false;
    }
    return true;
}

bool verifyPreparedDependenciesAgainstLegacyOracle(RenderCache& cache, double targetSr,
                                                   const char* reason)
{
    const auto playback = RenderCacheLifecycleTestAccess::readPlayback(cache);
    return verifyPreparedDependenciesAgainstLegacyOracle(playback, targetSr, reason);
}
} // namespace
} // namespace OpenTune

// E3：多 chunk 依赖求交结果与 bbfe5280 全量遍历 oracle 逐值相等；
// 远离编辑的 chunk 复用 PCM，编辑区 chunk 重建。
bool runPreparedDependencyIntersectionContract()
{
    using namespace OpenTune;
    using Access = RenderCacheLifecycleTestAccess;
    using Result = RenderCache::ChunkRenderResult;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    constexpr int kChunk = 256;
    constexpr int kChunks = 6;
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, kChunk * kChunks);
    for (int i = 0; i < pcm->getNumSamples(); ++i)
        pcm->setSample(0, i, 0.1f + static_cast<float>(i % 17) * 0.01f);
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};
    std::vector<RenderCache::PlannedChunk> plan;
    for (int i = 0; i < kChunks; ++i)
        plan.push_back({static_cast<int64_t>(i * kChunk),
                        static_cast<int64_t>((i + 1) * kChunk)});

    const auto settleAll = [kChunk](RenderCache& cache,
                                    const std::vector<RenderCache::PendingJob>& jobs,
                                    float editedValue) {
        for (const auto& job : jobs) {
            const auto index = job.startSample / kChunk;
            const float value = index == 2 ? editedValue : 1.0f + 0.1f * static_cast<float>(index);
            if (!cache.claimPendingJob(job)
                || runChunkCompletion(cache, job.startSample, job.endSampleExclusive,
                                      std::vector<float>(static_cast<size_t>(
                                          job.endSampleExclusive - job.startSample), value),
                                      job.targetRevision) != Result::Published)
                return false;
        }
        return true;
    };
    bool ok = false;
    {
        RenderCache cache;
        cache.setCanonicalSource(pcm, 0, native, true);
        cache.reconcileFullPlanAndRequest(plan, {{0, kChunk * kChunks}}, 1);
        ok = settleAll(cache, cache.getPendingJobs(), 2.0f)
            && cache.prepareForPlaybackSampleRate(48000.0);
        auto before = Access::readPlayback(cache);
        const auto beforeIt = before->prepared.find(48000.0);
        ok = ok && beforeIt != before->prepared.end() && beforeIt->second.ready
            && beforeIt->second.prepared->chunks.size() == kChunks;
        if (!checkRenderContract(ok, "e3_initial_prepare_failed"))
            return false;
        if (!verifyPreparedDependenciesAgainstLegacyOracle(before, 48000.0,
                                                           "e3_legacy_oracle_before_edit"))
            return false;
        const auto beforeChunks = beforeIt->second.prepared->chunks;

        cache.reconcileFullPlanAndRequest(plan, {{kChunk * 2, kChunk * 3}}, 2);
        const auto editJobs = cache.getPendingJobs();
        ok = editJobs.size() == 1 && editJobs.front().startSample == kChunk * 2
            && cache.claimPendingJob(editJobs.front())
            && runChunkCompletion(cache, kChunk * 2, kChunk * 3,
                                  std::vector<float>(kChunk, 9.0f),
                                  editJobs.front().targetRevision) == Result::Published
            && cache.isCanonicalSettled()
            && cache.prepareForPlaybackSampleRate(48000.0);
        if (!checkRenderContract(ok, "e3_edit_rebuild_failed"))
            return false;

        RenderCache reference;
        reference.setCanonicalSource(pcm, 0, native, true);
        reference.reconcileFullPlanAndRequest(plan, {{0, kChunk * kChunks}}, 2);
        ok = settleAll(reference, reference.getPendingJobs(), 9.0f)
            && reference.prepareForPlaybackSampleRate(48000.0);
        if (!checkRenderContract(ok, "e3_reference_build_failed"))
            return false;

        auto after = Access::readPlayback(cache);
        const auto afterIt = after->prepared.find(48000.0);
        auto expected = Access::readPlayback(reference);
        const auto expectedIt = expected->prepared.find(48000.0);
        ok = afterIt != after->prepared.end() && expectedIt != expected->prepared.end()
            && afterIt->second.prepared->chunks.size() == kChunks
            && expectedIt->second.prepared->chunks.size() == kChunks;
        for (int i = 0; ok && i < kChunks; ++i)
            ok = *afterIt->second.prepared->chunks[i].audio
                == *expectedIt->second.prepared->chunks[i].audio;
        if (!checkRenderContract(ok, "e3_prepared_values_changed"))
            return false;
        if (!verifyPreparedDependenciesAgainstLegacyOracle(after, 48000.0,
                                                           "e3_legacy_oracle_after_edit"))
            return false;
        // 尾块与编辑 chunk2 的 FIR 支撑不相交，保持原有 PCM 复用。
        ok = afterIt->second.prepared->chunks.back().audio
                    == beforeChunks.back().audio;
        if (!checkRenderContract(ok, "e3_back_chunk_not_reused"))
            return false;
    }

    // 多布局对拍：旧全量遍历 oracle 覆盖空 audio chunk（Blank）、相邻重复边界、
    // 支持区间横跨多 chunk、编辑 chunk 在支持外、首尾恰好相交、升/降采样率。
    struct BeforePreparedChunk
    {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        std::shared_ptr<const std::vector<float>> audio;
        std::vector<LegacyPreparedEditDependency> edits;
    };
    const auto runLegacyOracleLayout = [&](const std::vector<RenderCache::PlannedChunk>& layout,
                                           const std::vector<int64_t>& blankStarts,
                                           int64_t editedStart, float editedValue,
                                           const std::vector<double>& rates,
                                           bool requireSpanningSupport,
                                           bool checkExactBoundary,
                                           const char* reason) -> bool {
        RenderCache cache;
        cache.setCanonicalSource(pcm, 0, native, true);
        cache.reconcileFullPlanAndRequest(
            layout, {{layout.front().startSample, layout.back().endSampleExclusive}}, 1);
        for (const auto& job : cache.getPendingJobs()) {
            const bool blank = std::any_of(blankStarts.begin(), blankStarts.end(),
                [&](int64_t start) { return start == job.startSample; });
            std::optional<std::vector<float>> audio;
            if (!blank) {
                audio.emplace(static_cast<size_t>(job.endSampleExclusive - job.startSample),
                              1.0f + 0.001f * static_cast<float>(job.startSample % 97));
            }
            if (!cache.claimPendingJob(job)
                || runChunkCompletion(cache, job.startSample, job.endSampleExclusive,
                                      std::move(audio), job.targetRevision) != Result::Published)
                return checkRenderContract(false, reason);
        }
        if (!cache.isCanonicalSettled())
            return checkRenderContract(false, reason);

        std::map<double, std::vector<BeforePreparedChunk>> beforeChunks;
        ResamplingManager oracleResampler;
        size_t maxIntersectingEdits = 0;
        for (double rate : rates) {
            if (!cache.prepareForPlaybackSampleRate(rate)
                || !verifyPreparedDependenciesAgainstLegacyOracle(cache, rate, reason))
                return false;
            const auto playback = Access::readPlayback(cache);
            const auto viewIt = playback->prepared.find(rate);
            if (viewIt == playback->prepared.end() || !viewIt->second.ready)
                return checkRenderContract(false, reason);
            auto& recorded = beforeChunks[rate];
            for (const auto& chunk : viewIt->second.prepared->chunks) {
                const auto support = oracleResampler.requiredInputRange(
                    RenderCache::kSampleRate, rate, chunk.startSample, chunk.endSampleExclusive);
                BeforePreparedChunk entry;
                entry.startSample = chunk.startSample;
                entry.endSampleExclusive = chunk.endSampleExclusive;
                entry.audio = chunk.audio;
                entry.edits = legacyCollectEditDependencies(
                    playback->canonical->chunks, playback->source, support);
                if (entry.edits.size() > maxIntersectingEdits)
                    maxIntersectingEdits = entry.edits.size();
                recorded.push_back(std::move(entry));
            }
        }
        if (requireSpanningSupport && maxIntersectingEdits < 2)
            return checkRenderContract(false, "e3_support_not_spanning_chunks");

        const auto editedIt = std::find_if(layout.begin(), layout.end(),
            [&](const RenderCache::PlannedChunk& chunk) {
                return chunk.startSample == editedStart;
            });
        if (editedIt == layout.end())
            return checkRenderContract(false, reason);
        cache.reconcileFullPlanAndRequest(
            layout, {{editedIt->startSample, editedIt->endSampleExclusive}}, 2);
        const auto editJobs = cache.getPendingJobs();
        if (editJobs.size() != 1 || editJobs.front().startSample != editedStart
            || !cache.claimPendingJob(editJobs.front())
            || runChunkCompletion(cache, editJobs.front().startSample,
                                  editJobs.front().endSampleExclusive,
                                  std::vector<float>(static_cast<size_t>(
                                      editJobs.front().endSampleExclusive
                                          - editJobs.front().startSample), editedValue),
                                  editJobs.front().targetRevision) != Result::Published
            || !cache.isCanonicalSettled())
            return checkRenderContract(false, reason);

        for (double rate : rates) {
            if (!cache.prepareForPlaybackSampleRate(rate)
                || !verifyPreparedDependenciesAgainstLegacyOracle(cache, rate, reason))
                return false;
            const auto playback = Access::readPlayback(cache);
            const auto viewIt = playback->prepared.find(rate);
            if (viewIt == playback->prepared.end() || !viewIt->second.ready)
                return checkRenderContract(false, reason);
            const auto& recorded = beforeChunks[rate];
            if (recorded.size() != viewIt->second.prepared->chunks.size())
                return checkRenderContract(false, reason);
            int rebuilt = 0;
            for (const auto& chunk : viewIt->second.prepared->chunks) {
                const auto matched = std::find_if(recorded.begin(), recorded.end(),
                    [&](const BeforePreparedChunk& before) {
                        return before.startSample == chunk.startSample;
                    });
                if (matched == recorded.end())
                    return checkRenderContract(false, reason);
                const auto support = oracleResampler.requiredInputRange(
                    RenderCache::kSampleRate, rate, chunk.startSample, chunk.endSampleExclusive);
                const auto afterEdits = legacyCollectEditDependencies(
                    playback->canonical->chunks, playback->source, support);
                const bool expectReuse = matched->endSampleExclusive == chunk.endSampleExclusive
                    && matched->audio != nullptr
                    && legacyEditDependenciesEqual(matched->edits, afterEdits);
                if (expectReuse) {
                    if (chunk.audio != matched->audio)
                        return checkRenderContract(false, "e3_edit_reused_chunk_rebuilt");
                } else {
                    ++rebuilt;
                    if (chunk.audio == matched->audio)
                        return checkRenderContract(false, "e3_edit_changed_chunk_not_rebuilt");
                }
                if (checkExactBoundary && rate == 44100.0) {
                    if (chunk.startSample == editedStart) {
                        if (chunk.dependencies.edits.size() != 1
                            || chunk.dependencies.edits.front().startSample != editedStart)
                            return checkRenderContract(false, "e3_exact_boundary_self_missing");
                    } else if (chunk.startSample == editedStart - 256
                               || chunk.startSample == editedStart + 256) {
                        if (chunk.dependencies.edits.size() != 1
                            || chunk.dependencies.edits.front().startSample
                                != chunk.startSample)
                            return checkRenderContract(false, "e3_exact_boundary_edit_included");
                    }
                }
            }
            if (rebuilt == 0)
                return checkRenderContract(false, "e3_edit_no_chunk_rebuilt");
        }
        return true;
    };

    {
        // 6 chunk、空 audio chunk1、编辑 chunk3；相邻 chunk 共享边界（重复边界）。
        std::vector<RenderCache::PlannedChunk> layout;
        for (int i = 0; i < 6; ++i)
            layout.push_back({static_cast<int64_t>(i * 256),
                              static_cast<int64_t>((i + 1) * 256)});
        if (!runLegacyOracleLayout(layout, {256}, 256 * 3, 9.0f,
                                   {48000.0, 22050.0, 44100.0}, false, false,
                                   "e3_legacy_layout_multi_chunk_blank"))
            return false;
    }
    {
        // 32 采样小 chunk：FIR 支撑横跨多个 canonical chunk；升/降采样两种 rate。
        std::vector<RenderCache::PlannedChunk> layout;
        for (int i = 0; i < 16; ++i)
            layout.push_back({static_cast<int64_t>(i * 32),
                              static_cast<int64_t>((i + 1) * 32)});
        if (!runLegacyOracleLayout(layout, {}, 32 * 8, 9.0f, {48000.0, 22050.0},
                                   true, false, "e3_legacy_layout_spanning_support"))
            return false;
    }
    {
        // alias rate：support 端点与相邻编辑 chunk 边界恰好重合（首尾恰好相交）。
        std::vector<RenderCache::PlannedChunk> layout;
        for (int i = 0; i < 5; ++i)
            layout.push_back({static_cast<int64_t>(i * 256),
                              static_cast<int64_t>((i + 1) * 256)});
        if (!runLegacyOracleLayout(layout, {}, 512, 9.0f, {44100.0},
                                   false, true, "e3_legacy_layout_exact_boundary"))
            return false;
    }
    return checkRenderContract(
        RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "e3_pcm_not_reclaimed");
}

// E4：prepared 读取按实际依赖键校验。局部编辑未重新发布 prepared 时，未编辑
// chunk 继续播放已处理音频；编辑已发布但重建失败时，仅编辑及其依赖相邻 chunk
// 失效，远处未编辑 chunk 继续有效。
bool runPreparedDependencyValidityContract()
{
    using namespace OpenTune;
    using Access = RenderCacheLifecycleTestAccess;
    using Result = RenderCache::ChunkRenderResult;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    struct LimitRestore {
        size_t previous;
        ~LimitRestore() {
            RenderCache::renderCachePcmLimitBytes().store(previous, std::memory_order_release);
        }
    } restore{RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire)};
    auto& limit = RenderCache::renderCachePcmLimitBytes();

    constexpr int kChunks = 6;
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 256 * kChunks);
    for (int i = 0; i < pcm->getNumSamples(); ++i)
        pcm->setSample(0, i, 1.0f);
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};
    std::vector<RenderCache::PlannedChunk> plan;
    for (int i = 0; i < kChunks; ++i)
        plan.push_back({static_cast<int64_t>(i * 256), static_cast<int64_t>((i + 1) * 256)});
    const auto completeAt = [](RenderCache& cache, int64_t start, int64_t end, float value) {
        const auto jobs = cache.getPendingJobs();
        for (const auto& job : jobs) {
            if (job.startSample != start)
                continue;
            return cache.claimPendingJob(job)
                && runChunkCompletion(cache, start, end,
                                      std::vector<float>(static_cast<size_t>(end - start), value),
                                      job.targetRevision) == Result::Published;
        }
        return false;
    };
    bool ok = false;
    {
        RenderCache cache;
        cache.setCanonicalSource(pcm, 0, native, true);
        cache.reconcileFullPlanAndRequest(plan, {{0, 256 * kChunks}}, 1);
        ok = true;
        for (int i = 0; ok && i < kChunks; ++i)
            ok = completeAt(cache, i * 256, (i + 1) * 256,
                            i == 0 ? 2.0f : 1.0f + 0.1f * static_cast<float>(i));
        ok = ok && cache.prepareForPlaybackSampleRate(48000.0);
        if (!checkRenderContract(ok, "e4_setup_failed"))
            return false;

        // 局部编辑待 Stage1：播放源版本已是 2，prepared 仍是版本 1。
        cache.reconcileFullPlanAndRequest(plan, {{0, 256}}, 2);
        {
            auto published = Access::readPlayback(cache);
            const auto viewIt = published->prepared.find(48000.0);
            ok = viewIt != published->prepared.end() && viewIt->second.ready
                && viewIt->second.prepared->chunks.size() == kChunks;
            if (!checkRenderContract(ok, "e4_pending_prepared_missing"))
                return false;
            const auto& chunk = viewIt->second.prepared->chunks.back();
            const int samples = static_cast<int>(chunk.endSampleExclusive - chunk.startSample);
            juce::AudioBuffer<float> destination(1, samples);
            destination.clear();
            cache.overlayPreparedAudio(destination, 0, samples, chunk.startSample, 48000.0, 2);
            ok = destination.getMagnitude(0, 0, samples) > 0.5f;
            if (!checkRenderContract(ok, "e4_edited_pending_dropped_unedited_chunk"))
                return false;
        }

        // 编辑结算时只够分配新 canonical chunk，prepared 重建因预算失败：
        // canonical 前进到版本 2，旧 prepared 保留但 ready=false。
        limit.store(RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) + 1100,
                    std::memory_order_release);
        ok = completeAt(cache, 0, 256, 4.0f);
        {
            auto published = Access::readPlayback(cache);
            const auto viewIt = published->prepared.find(48000.0);
            ok = ok && published->canonical->chunks.size() == kChunks
                && published->canonical->chunks.front().audio->front() == 4.0f
                && viewIt != published->prepared.end() && !viewIt->second.ready
                && viewIt->second.prepared->chunks.size() == kChunks;
            if (!checkRenderContract(ok, "e4_failed_prepared_rebuild_setup_failed"))
                return false;
            const auto& chunks = viewIt->second.prepared->chunks;
            const int editedSamples =
                static_cast<int>(chunks[0].endSampleExclusive - chunks[0].startSample);
            const int keptSamples =
                static_cast<int>(chunks.back().endSampleExclusive - chunks.back().startSample);
            juce::AudioBuffer<float> editedDestination(1, editedSamples);
            juce::AudioBuffer<float> keptDestination(1, keptSamples);
            editedDestination.clear();
            keptDestination.clear();
            cache.overlayPreparedAudio(editedDestination, 0, editedSamples,
                                       chunks[0].startSample, 48000.0, 2);
            cache.overlayPreparedAudio(keptDestination, 0, keptSamples,
                                       chunks.back().startSample, 48000.0, 2);
            ok = editedDestination.getMagnitude(0, 0, editedSamples) == 0.0f
                && keptDestination.getMagnitude(0, 0, keptSamples) > 0.5f;
            if (!checkRenderContract(ok, "e4_dependency_key_not_used_on_read"))
                return false;
        }
    }
    return checkRenderContract(
        RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "e4_pcm_not_reclaimed");
}

// E4：prepared 读取校验唯一依赖键/冻结版本五分场景。
bool runPreparedValidityUnifiedKeyContract()
{
    using namespace OpenTune;
    using Access = RenderCacheLifecycleTestAccess;
    using Result = RenderCache::ChunkRenderResult;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    struct LimitRestore {
        size_t previous;
        ~LimitRestore() {
            RenderCache::renderCachePcmLimitBytes().store(previous, std::memory_order_release);
        }
    } restore{RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire)};
    auto& limit = RenderCache::renderCachePcmLimitBytes();

    constexpr int kChunks = 6;
    auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 256 * kChunks);
    for (int i = 0; i < pcm->getNumSamples(); ++i)
        pcm->setSample(0, i, 1.0f);
    const NativePcmSource native{pcm, RenderCache::kSampleRate, 0, 1};
    std::vector<RenderCache::PlannedChunk> plan;
    for (int i = 0; i < kChunks; ++i)
        plan.push_back({static_cast<int64_t>(i * 256), static_cast<int64_t>((i + 1) * 256)});
    const auto completeAt = [](RenderCache& cache, int64_t start, int64_t end, float value) {
        const auto jobs = cache.getPendingJobs();
        for (const auto& job : jobs) {
            if (job.startSample != start)
                continue;
            return cache.claimPendingJob(job)
                && runChunkCompletion(cache, start, end,
                                      std::vector<float>(static_cast<size_t>(end - start), value),
                                      job.targetRevision) == Result::Published;
        }
        return false;
    };
    bool ok = false;
    {
        RenderCache cache;
        cache.setCanonicalSource(pcm, 0, native, true);
        cache.reconcileFullPlanAndRequest(plan, {{0, 256 * kChunks}}, 1);
        ok = true;
        for (int i = 0; ok && i < kChunks; ++i)
            ok = completeAt(cache, i * 256, (i + 1) * 256, 1.0f + 0.1f * static_cast<float>(i));
        ok = ok && cache.prepareForPlaybackSampleRate(48000.0);
        if (!checkRenderContract(ok, "e4_unified_setup_failed"))
            return false;

        const auto overlayChunk = [&](RenderCache& target, const auto& chunk,
                                      uint64_t expectedRevision) {
            const int samples = static_cast<int>(chunk.endSampleExclusive - chunk.startSample);
            juce::AudioBuffer<float> destination(1, samples);
            destination.clear();
            target.overlayPreparedAudio(destination, 0, samples, chunk.startSample,
                                        48000.0, expectedRevision);
            return destination.getMagnitude(0, 0, samples) > 0.5f;
        };

        // 场景 1：局部编辑待 Stage1（canonical 仍为版本 1，prepared frozenRevision=1）；
        // expected=2 时未编辑远处 chunk 依赖键未变 → key match 有效。
        cache.reconcileFullPlanAndRequest(plan, {{0, 256}}, 2);
        {
            auto playback = Access::readPlayback(cache);
            const auto viewIt = playback->prepared.find(48000.0);
            ok = viewIt != playback->prepared.end() && viewIt->second.ready
                && playback->canonical->contentRevision == 1
                && viewIt->second.prepared->chunks.size() == kChunks
                && viewIt->second.prepared->frozenRevision == 1
                && overlayChunk(cache, viewIt->second.prepared->chunks.back(), 2);
            if (!checkRenderContract(ok, "e4_unified_key_match_across_revision"))
                return false;
        }

        // 场景 2/3/4：编辑结算使 canonical 前进到版本 2，prepared 重建因预算失败：
        // canonical 版本 2，旧 prepared 保留（frozenRevision=1，ready=false）。
        limit.store(RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) + 1100,
                    std::memory_order_release);
        ok = completeAt(cache, 0, 256, 4.0f);
        {
            auto playback = Access::readPlayback(cache);
            const auto viewIt = playback->prepared.find(48000.0);
            ok = ok && viewIt != playback->prepared.end() && !viewIt->second.ready
                && playback->canonical->contentRevision == 2
                && viewIt->second.prepared->chunks.size() == kChunks
                && viewIt->second.prepared->frozenRevision == 1;
            if (!checkRenderContract(ok, "e4_unified_failed_rebuild_setup"))
                return false;
            const auto& chunks = viewIt->second.prepared->chunks;
            // 场景 2：远处 chunk 依赖键仍匹配当前 canonical（未相交编辑 chunk）→ 有效。
            ok = overlayChunk(cache, chunks.back(), 2);
            if (!checkRenderContract(ok, "e4_unified_key_match_after_failed_rebuild"))
                return false;
            // 场景 3：编辑 chunk 依赖键不匹配，expected==current，view 未就绪：
            // 同版本不得按 frozenRevision 回退读取旧 prepared → 无效。
            ok = !overlayChunk(cache, chunks.front(), 2);
            if (!checkRenderContract(ok, "e4_unified_same_version_frozen_read_accepted"))
                return false;
            // 场景 4：冻结旧版本请求（expected=1 < current=2，frozenRevision=1，!ready）→ 有效。
            ok = overlayChunk(cache, chunks.front(), 1);
            if (!checkRenderContract(ok, "e4_unified_frozen_old_revision_rejected"))
                return false;
        }

        // 恢复预算并重建成功：prepared 前进到版本 2，编辑 chunk 按当前依赖键有效。
        limit.store(restore.previous, std::memory_order_release);
        ok = ok && cache.prepareForPlaybackSampleRate(48000.0);
        {
            auto playback = Access::readPlayback(cache);
            const auto viewIt = playback->prepared.find(48000.0);
            ok = ok && viewIt != playback->prepared.end() && viewIt->second.ready
                && viewIt->second.prepared->chunks.size() == kChunks
                && viewIt->second.prepared->frozenRevision == 2
                && overlayChunk(cache, viewIt->second.prepared->chunks.front(), 2);
            if (!checkRenderContract(ok, "e4_unified_rebuilt_key_match"))
                return false;
        }

        // 场景 5：prepared 在版本 2 就绪后 canonical 源身份变化且重建失败：view 保留
        // frozenRevision=2 的旧 prepared 标未就绪；expected==current==2 时依赖键不匹配，
        // expected < current 不成立，不得走冻结版本例外 → 无效。
        auto newPcm = std::make_shared<juce::AudioBuffer<float>>(1, 256 * kChunks);
        for (int i = 0; i < newPcm->getNumSamples(); ++i)
            newPcm->setSample(0, i, 0.25f);
        const NativePcmSource newNative{newPcm, RenderCache::kSampleRate, 0, 1};
        limit.store(RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire),
                    std::memory_order_release);
        cache.setCanonicalSource(newPcm, 0, newNative, true);
        {
            auto playback = Access::readPlayback(cache);
            const auto viewIt = playback->prepared.find(48000.0);
            ok = viewIt != playback->prepared.end() && !viewIt->second.ready
                && playback->canonical->contentRevision == 2
                && viewIt->second.prepared->chunks.size() == kChunks
                && viewIt->second.prepared->frozenRevision == 2
                && !overlayChunk(cache, viewIt->second.prepared->chunks.front(), 2)
                && !overlayChunk(cache, viewIt->second.prepared->chunks.back(), 2);
            if (!checkRenderContract(ok, "e4_unified_source_change_same_version_accepted"))
                return false;
        }
    }
    return checkRenderContract(
        RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "e4_unified_pcm_not_reclaimed");
}

int runChild(int argc, char** argv)
{
    juce::ignoreUnused(argc, argv);
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "process_begin", {
        {"watchdogMs", OpenTuneTest::jsonNumber(OpenTuneTest::lifecycleWatchdogApprovalTimeoutMs)}
    });
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    if (!runRenderCacheCapacityContract())
    {
        std::fprintf(stderr, "{\"event\":\"render_cache_capacity\",\"result\":\"failure\"}\n");
        return 1;
    }
    if (!runTimeStretchCacheInvalidationContract())
        return 1;
    if (!runTimeStretchCacheMultiRateContract())
        return 1;
    if (!runMultiRateRenderCacheContract())
        return 1;
    if (!runPublisherPreparedDryRateContract())
        return 1;
    if (!runChunkCompletionTransactionContract() || !runPlaybackBuildInterleavings())
        return 1;
    CompletionCounts acceptedCallbacks, silentCallbacks;
    if (!runVocoderCommitInterleavings(acceptedCallbacks, silentCallbacks))
        return 1;
    if (! runRenderCacheCompletionContract())
        return 1;
    if (!runVocoderInferenceErrorMappingContract())
        return 1;
    if (!runLargePlanQueuedRevisionReplacementContract() || !runStage2QueuedReplacementContract()
        || !runRenderFailureNotificationContract())
        return 1;
    if (!runOrderedRenderQueueContract() || !runLegacyRenderQueueOracleContract())
        return 1;
    if (!runVocoderPublishOwnershipContract())
        return 1;
    if (!runBoundaryIdentityPublishesRawContract())
        return 1;
    if (!runClaimBeyondAudioSettlesFailureContract())
        return 1;
    if (!runClearDropsPcmWithoutQueueingContract())
        return 1;
    if (!runPlaybackSnapshotRetirementContract())
        return 1;
    if (!runNonIdentityPreparedOutputContract())
        return 1;
    if (!runPreparedFailureRetryContract())
        return 1;
    if (!runStage2PendingTimeGridContract() || !runStage2InFlightRequestCoalescingContract()
        || !runPreparedDependencyIntersectionContract()
        || !runPreparedDependencyValidityContract()
        || !runPreparedValidityUnifiedKeyContract())
        return 1;
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "render_cache_capacity_passed", {
        {"renderCacheBytes", OpenTuneTest::jsonNumber(static_cast<long long>(
            OpenTune::RenderCache::renderCacheCurrentBytes()))}
    });
    auto service = std::make_shared<OpenTune::ContentRenderService>();
    const OpenTune::ContentKey key{OpenTune::DomainKind::StandaloneClip, 901, 0};
    auto cache = service->getOrCreateRenderCache(key);
    const auto snapshot = std::make_shared<OpenTune::EditableContentSnapshot>();
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 256);
    audio->clear();

    auto& runtime = OpenTune::ProcessRenderRuntime::getInstance();
    runtime.retainOwner();
    const auto completionGate = std::make_shared<OpenTune::ProcessRenderRuntime::CompletionGate>();
    std::atomic<int> settled{0};
    std::atomic<int> failed{0};
    std::atomic<int> applicationFailures{0};
    OpenTune::ContentKey failedContentKey;
    juce::String failureReason;
    const auto weakService = std::weak_ptr<OpenTune::ContentRenderService>(service);
    int owner = 0;
    service->attachExecutionLease({&owner, nullptr, [weakService, &runtime, completionGate, &settled,
                                            &failed, &applicationFailures, &failedContentKey,
                                            &failureReason](OpenTune::RenderJob& job) {
        OpenTuneTest::trace("RenderRuntimeLifecycleTests", "job_claim", {
            {"startSample", OpenTuneTest::jsonNumber(job.startSample)},
            {"endSampleExclusive", OpenTuneTest::jsonNumber(job.endSampleExclusive)},
            {"targetRevision", OpenTuneTest::jsonNumber(static_cast<long long>(job.targetRevision))}
        });
        auto strongService = weakService.lock();
        if (!strongService)
            return;
        OpenTune::ProcessRenderRuntime::CompletionContext completion;
        completion.gate = completionGate;
        completion.applicationFailure = [&applicationFailures](OpenTune::ContentKey,
                                                                uint64_t,
                                                                const juce::String&,
                                                                std::shared_ptr<OpenTune::RenderCache>) {
            applicationFailures.fetch_add(1, std::memory_order_relaxed);
        };
        completion.chunkSettled = [&settled](OpenTune::ContentKey,
                                               std::shared_ptr<const OpenTune::EditableContentSnapshot>,
                                               std::shared_ptr<const juce::AudioBuffer<float>>,
                                               double) {
            settled.fetch_add(1, std::memory_order_relaxed);
            OpenTuneTest::trace("RenderRuntimeLifecycleTests", "message_completion_settled");
        };
        completion.chunkFailed = [&failed, &failedContentKey, &failureReason](OpenTune::ContentKey key,
                                                            const juce::String& reason) {
            failed.fetch_add(1, std::memory_order_relaxed);
            failedContentKey = key;
            failureReason = reason;
            OpenTuneTest::trace("RenderRuntimeLifecycleTests", "message_completion_failed");
        };
        runtime.processChunkRenderJob(std::move(strongService), job, std::move(completion));
        OpenTuneTest::trace("RenderRuntimeLifecycleTests", "job_completion_posted");
    }});
    OpenTune::PlaybackReadSource initialSource;
    initialSource.contentKey = key;
    initialSource.contentSnapshot = snapshot;
    initialSource.renderCache = cache;
    initialSource.canonicalBuffer = audio;
    initialSource.canonicalSampleRate = 44100.0;
    service->pauseRenderWorker();
    service->submitRenderRequest(key, initialSource, snapshot, {{0, audio->getNumSamples()}},
                                 true);
    const auto pending = cache->getPendingJobs();
    const bool initialRenderPending = pending.size() == 1;
    service->resumeRenderWorker();

    service->drainRenderWorker();
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "render_drain_complete", {
        {"pendingChunks", OpenTuneTest::jsonNumber(static_cast<long long>(cache->getPendingJobs().size()))},
        {"canonicalSettled", cache->isCanonicalSettled() ? "true" : "false"},
        {"renderCacheBytes", OpenTuneTest::jsonNumber(static_cast<long long>(OpenTune::RenderCache::renderCacheCurrentBytes()))}
    });
    service->detachExecutionLease(&owner);
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "lease_detached");

    int resetCallbackCalls = 0;
    runtime.resetVocoder(nullptr, [&resetCallbackCalls](OpenTune::ProcessRenderRuntime::ControlResult,
                                                        juce::String) {
        ++resetCallbackCalls;
    });
    runtime.releaseOwner();
    const bool zeroOwnerWorkerAlive =
        OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime) == 0 && OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime);
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "zero_owner_runtime_persisted", {
        {"ownerCount", OpenTuneTest::jsonNumber(OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime))},
        {"renderQueueDepth", OpenTuneTest::jsonNumber(static_cast<long long>(service->renderQueueDepth()))},
        {"renderInFlight", OpenTuneTest::jsonNumber(service->renderInFlight())},
        {"controlWorkerJoinable", OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime) ? "true" : "false"}
    });

    runtime.retainOwner();
    runtime.releaseOwner();
    const bool ownerCycleStayedOpen =
        OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime) == 0 && OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime);
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "runtime_owner_cycle_complete", {
        {"ownerCount", OpenTuneTest::jsonNumber(OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime))},
        {"controlWorkerJoinable", OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime) ? "true" : "false"}
    });

    runtime.shutdownAndJoin();
    if (!checkRenderContract(acceptedCallbacks.settled == 1 && acceptedCallbacks.failed == 0
                             && acceptedCallbacks.applicationFailures == 0, "commit_callbacks_missing")
        || !checkRenderContract(silentCallbacks.settled == 0 && silentCallbacks.failed == 0
                                && silentCallbacks.applicationFailures == 0, "silent_commit_notified"))
        return 1;
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "runtime_shutdown_and_join_complete", {
        {"resetCallbackCalls", OpenTuneTest::jsonNumber(resetCallbackCalls)},
        {"ownerCount", OpenTuneTest::jsonNumber(OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime))},
        {"controlWorkerJoinable", OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime) ? "true" : "false"}
    });

    service.reset();
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "owner_destructor_complete");

    const auto finalStats = cache->getChunkStats();
    if (!initialRenderPending
        || !zeroOwnerWorkerAlive
        || !ownerCycleStayedOpen
        || resetCallbackCalls != 1
        || OpenTune::ProcessRenderRuntimeTestAccess::ownerCount(runtime) != 0
        || OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(runtime)
        || finalStats.pending != 0
        || finalStats.running != 0
        || (!cache->isCanonicalSettled() && failed.load(std::memory_order_relaxed) == 0)
        || (failed.load(std::memory_order_relaxed) != 0
            && (failureReason.isEmpty() || failedContentKey != key))
        || applicationFailures.load(std::memory_order_relaxed)
            != failed.load(std::memory_order_relaxed))
    {
        std::fprintf(stderr, "{\"event\":\"lifecycle_boundary\",\"result\":\"failure\"}\n");
        return 1;
    }
    std::printf("{\"event\":\"lifecycle_boundary\",\"result\":\"pass\"}\n");
    OpenTuneTest::trace("RenderRuntimeLifecycleTests", "process_end");
    return 0;
}

int main(int argc, char** argv)
{
    return OpenTuneTest::run(argc, argv, "RenderRuntimeLifecycleTests", runChild);
}
