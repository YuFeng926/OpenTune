#include "../Source/Render/ContentRenderService.h"
#include "../Source/Render/RenderChunkPlanner.h"
#include "../Source/Render/Stage2TimeStretchRebuilder.h"
#include "../Source/Inference/SoundTouchStretcher.h"
#include "../Source/Inference/TimeStretchCache.h"
#include "../Source/Inference/VocoderInferenceService.h"
#include "../Source/Runtime/ProcessRenderRuntime.h"
#include "TestAccess.h"
#include "LifecycleTestTrace.h"
#include "LifecycleWatchdog.h"
#include "../Source/Utils/PlaybackSampleGeometry.h"
#include <juce_events/juce_events.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <vector>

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
    // 建立真实源；不走 prepare 的裸 cache 块保持现状（结算走 preparedSampleRate_
    // == 0 的别名路径）。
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
                std::vector<float> rebuiltAudio(256, 2.0f);
                passed = passed && runChunkCompletion(
                                         cache, 0, 256, std::move(rebuiltAudio),
                                         rebuiltJob.front().targetRevision)
                    == OpenTune::RenderCache::ChunkRenderResult::MemoryLimitExceeded;
                // 恢复字段：claim 回到 Running（原 revision 可精确结算一次），
                // 旧 canonical 与旧 prepared 保持可听输出（prepared 全范围逐样本不变）。
                const auto rejectedStats = cache.getChunkStats();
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
                passed = passed && rejectedStats.running == 1 && rejectedStats.idle == 0
                    && rejectedStats.blank == 0
                    && canonical.getSample(0, 0) == 1.0f
                    && preparedUnchanged
                    && cache.completeChunkRenderFailure(0, rebuiltJob.front().targetRevision)
                    && !cache.completeChunkRenderFailure(0, rebuiltJob.front().targetRevision)
                    && cache.getChunkStats().failed == 1
                    && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                        == preparedBytes;
            }
        }
    }

    passed = passed
        && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline;

    // Blank 完成的 prepared 预算拒绝：先用 Audio 完成建立旧 canonical 与旧 prepared，
    // 再把同一 chunk 重新 claim 为 Blank 并让 prepared 重建预算失败，验证回滚。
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
            == OpenTune::RenderCache::ChunkRenderResult::MemoryLimitExceeded;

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
        const auto rejectedStats = cache.getChunkStats();
        passed = passed && rejectedStats.running == 1 && rejectedStats.idle == 1
            && rejectedStats.blank == 0
            && canonical.getSample(0, 0) == 1.0f
            && canonical.getSample(0, 256) == 2.0f
            && preparedUnchanged
            && OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire)
                == beforeBlankBytes;
        // 恢复后的 claim 只能被精确结算一次。
        passed = passed && cache.completeChunkRenderFailure(blankJob.startSample,
                                                            blankJob.targetRevision)
            && !cache.completeChunkRenderFailure(blankJob.startSample, blankJob.targetRevision)
            && cache.getChunkStats().failed == 1;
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
            probe.oldPreparedPcm = playback->prepared->chunks.front().audio->data();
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
                                    && playback->prepared->chunks.size() == 1
                                    && playback->canonical->chunks.front().contentRevision == (probe.committed ? 2 : 1)
                                    && playback->prepared->chunks.front().sourceRevision == (probe.committed ? 2 : 1)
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
        if (!checkRenderContract(Access::readPlayback(*cache)->prepared->sampleRate == 96000.0
                                  && held->prepared->sampleRate == OpenTune::RenderCache::kSampleRate,
                                 "active_reader_blocked_latest_snapshot"))
            return false;
        const bool first = service.collectPlaybackSnapshots();
        const bool retry = service.collectPlaybackSnapshots();
        if (!checkRenderContract(first && retry, "pinned_snapshot_not_retained_across_both_sweeps"))
            return false;
    }
    return checkRenderContract(Access::readPlayback(*cache)->prepared->sampleRate == 96000.0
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
        ok = ok && cache.getChunkStats().running == 0 && held->canonical->chunks.size() == 2
            && held->prepared->chunks.size() == 2 && held->canonical->chunks.front().contentRevision == 1
            && held->prepared->chunks.front().sourceRevision == 1 && held->prepared->sampleRate == 48000.0;
        if (change == replaceClaim || change == clearCache) {
            const auto now = Access::readPlayback(cache);
            ok = ok && result == Result::Stale && RenderCache::renderCacheCurrentBytes().load() == before
                && (change == replaceClaim ? (cache.getChunkStats().pending == 1 && now.get() == held.get())
                                           : (cache.getChunkStats().total() == 0 && now->canonical->chunks.empty()
                                              && now->prepared->chunks.empty()));
        } else if (change == shrinkPlan) {
            const auto now = Access::readPlayback(cache);
            ok = ok && result == Result::Published && cache.isCanonicalSettled() && cache.getChunkStats().idle == 1
                && now->canonical->chunks.size() == 1 && now->prepared->chunks.size() == 1
                && now->canonical->chunks.front().startSample == 256
                && now->prepared->chunks.front().startSample == held->prepared->chunks.back().startSample
                && now->prepared->chunks.front().sourceRevision == 2;
        } else {
            if (change == editNeighbor)
                ok = ok && Access::readPlayback(cache).get() == held.get() && cache.getChunkStats().idle == 1
                    && complete(cache, jobs.front(), 3.0f);
            const auto now = Access::readPlayback(cache);
            const uint64_t revision = change == switchRate ? 2 : 3;
            ok = ok && result == Result::Published && cache.isCanonicalSettled()
                && now->canonical->chunks.size() == 2 && now->prepared->chunks.size() == 2
                && now->prepared->sampleRate == (change == switchRate ? RenderCache::kSampleRate : 48000.0)
                && now->canonical->chunks.front().audio->front() == 2.0f
                && now->canonical->chunks.back().audio->front() == (change == switchRate ? 1.0f : 3.0f);
            for (size_t i = 0; ok && i < 2; ++i)
                ok = now->canonical->chunks[i].contentRevision == revision
                    && now->prepared->chunks[i].sourceRevision == revision;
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
                ok = ok && expected->prepared->chunks.size() == 2;
                for (size_t i = 0; ok && i < 2; ++i)
                    ok = *now->prepared->chunks[i].audio == *expected->prepared->chunks[i].audio;
            }
        }
        if (!checkRenderContract(ok, "src_race_mixed_generation_or_lost_claim"))
            return false;
    }

    // The second cache has no native halo, so a non-alias rate build must fail
    // without ever replacing the first cache's published root.
    {
        RenderCacheRegistry registry;
        auto first = registry.getOrCreate({DomainKind::StandaloneClip, 931, 0});
        auto second = registry.getOrCreate({DomainKind::StandaloneClip, 932, 0});
        first->setCanonicalSource(pcm, 0, native, true);
        for (const auto& cache : {first, second}) {
            cache->reconcileFullPlanAndRequest({{0, 256}}, {{0, 256}}, 1);
            const auto jobs = cache->getPendingJobs();
            if (!checkRenderContract(jobs.size() == 1 && complete(*cache, jobs.front(), 1.0f), "registry_src_setup"))
                return false;
        }
        const auto held = Access::readPlayback(*first);
        const auto before = RenderCache::renderCacheCurrentBytes().load();
        if (!checkRenderContract(!registry.preparePlaybackSampleRate(48000.0)
                                 && Access::readPlayback(*first).get() == held.get()
                                 && Access::readPlayback(*second)->prepared->sampleRate == RenderCache::kSampleRate
                                 && RenderCache::renderCacheCurrentBytes().load() == before,
                                 "registry_published_before_all_candidates_ready"))
            return false;

        // First reuses its prepared PCM, so the SRC hook fires on the second cache.
        second->setCanonicalSource(pcm, 0, native, true);
        if (!checkRenderContract(first->prepareForPlaybackSampleRate(48000.0), "registry_first_rate_setup"))
            return false;
        const auto original = Access::readPlayback(*first);
        RenderCommitProbe pause;
        bool switched = false;
        std::thread writer([&] {
            pauseAtSrc = &pause;
            switched = registry.preparePlaybackSampleRate(48000.0);
        });
        pause.candidateReady.wait();
        const bool unchanged = Access::readPlayback(*first).get() == original.get()
            && Access::readPlayback(*second)->prepared->sampleRate == RenderCache::kSampleRate;
        pause.resume.signal();
        writer.join();
        if (!checkRenderContract(unchanged && switched
                                 && Access::readPlayback(*second)->prepared->sampleRate == 48000.0,
                                 "registry_first_root_changed_during_second_src"))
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
                && playback->preparedReady
                && playback->prepared->chunks.empty();
        }
        const auto canonicalBytes =
            RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        ok = ok && canonicalBytes > baseline
            && cache.prepareForPlaybackSampleRate(48000.0)
            && cache.prepareForPlaybackSampleRate(48000.0);
        {
            const auto playback = Access::readPlayback(cache);
            ok = ok && playback->prepared->sampleRate == 48000.0
                && playback->prepared->chunks.empty()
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
            ok = ok && playback->prepareOutput
                && playback->preparedReady
                && playback->prepared->sampleRate == 48000.0
                && playback->prepared->chunks.size() == 2;
        }
        const auto preparedBytes =
            RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        ok = ok && preparedBytes > canonicalBytes;

        cache.setCanonicalSource(pcm, 0, native, false);
        cache.collectPlaybackSnapshots();
        {
            const auto playback = Access::readPlayback(cache);
            ok = ok && !playback->prepareOutput
                && playback->preparedReady
                && playback->prepared->sampleRate == 48000.0
                && playback->prepared->chunks.empty()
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
                && registry.preparePlaybackSampleRate(48000.0);
            {
                const auto playback = Access::readPlayback(*cache);
                ok = ok && playback->prepared->sampleRate == 48000.0
                    && playback->prepared->chunks.size() == 1;
            }
            const auto held = Access::readPlayback(*cache).get();
            const auto bytes =
                RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
            ok = ok && registry.preparePlaybackSampleRate(48000.0)
                && Access::readPlayback(*cache).get() == held
                && RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == bytes;
            if (!checkRenderContract(ok, "registry_same_rate_republished"))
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

        PlaybackReadSource identityOut;
        PlaybackReadSource warpedOut;
        const bool got = service.getPlaybackReadSource(identityKey, identityOut)
            && service.getPlaybackReadSource(warpedKey, warpedOut);
        bool ok = checkRenderContract(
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
        ok = identityPlayback->prepareOutput && !warpedPlayback->prepareOutput
            && identityPlayback->preparedReady && warpedPlayback->preparedReady
            && identityPlayback->prepared->sampleRate == TimeCoordinate::kRenderSampleRate
            && warpedPlayback->prepared->chunks.empty();
        if (!checkRenderContract(ok, "publisher_cache_prepare_output_not_propagated"))
            return false;
    }

    return checkRenderContract(
        RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "non_identity_pcm_not_reclaimed");
}

// prepared 构建失败后保留旧 prepared 时必须标记 preparedReady=false，同率准备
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
            ok = ok && !playback->prepareOutput && playback->preparedReady
                && playback->prepared->sampleRate == 48000.0
                && playback->prepared->chunks.empty();
        }

        // 编辑 chunk0：canonical 更新，非 identity 仍不需要 prepared 输出。
        cache.reconcileFullPlanAndRequest({{0, 256}, {256, 512}}, {{0, 256}}, 2);
        ok = ok && completeAt(cache, 0, 256, 3.0f);
        {
            const auto playback = Access::readPlayback(cache);
            ok = ok && !playback->prepareOutput && playback->preparedReady
                && playback->canonical->chunks.size() == 2
                && playback->canonical->chunks.front().audio->front() == 3.0f
                && playback->canonical->chunks.back().audio->front() == 2.0f
                && playback->prepared->chunks.empty();
        }

        // 同率切到 identity 但 PCM 预算不足：保留旧 prepared，标记未就绪。
        const auto bytesBeforeSwitch =
            RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
        limit.store(bytesBeforeSwitch, std::memory_order_release);
        cache.setCanonicalSource(pcm, 0, native, true);
        {
            const auto playback = Access::readPlayback(cache);
            ok = ok && playback->prepareOutput && !playback->preparedReady
                && playback->prepared->sampleRate == 48000.0
                && playback->prepared->chunks.empty()
                && playback->canonical->chunks.size() == 2;
        }

        // 预算仍不足时同率 prepare 必须返回失败且不得假装成功。
        {
            const auto before = Access::readPlayback(cache);
            ok = ok && !cache.prepareForPlaybackSampleRate(48000.0)
                && !before->preparedReady
                && Access::readPlayback(cache).get() == before.get();
        }

        // 撤掉预算后同率 prepare 必须真正重试并成功，编辑进入 prepared。
        limit.store(restore.previous, std::memory_order_release);
        ok = ok && cache.prepareForPlaybackSampleRate(48000.0);
        {
            const auto playback = Access::readPlayback(cache);
            ok = ok && playback->preparedReady
                && playback->prepared->sampleRate == 48000.0
                && playback->prepared->chunks.size() == 2;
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

        // 不可表示的目标投影必须以失败返回并保留旧目标率 prepared；
        // 非有限目标率同样不得进入 prepared。
        {
            const auto beforeInvalid = Access::readPlayback(cache);
            const double hugeTarget =
                (static_cast<double>((std::numeric_limits<int>::max)()) + 1024.0)
                * RenderCache::kSampleRate;
            ok = ok && !cache.prepareForPlaybackSampleRate(hugeTarget)
                && Access::readPlayback(cache).get() == beforeInvalid.get()
                && beforeInvalid->prepared->sampleRate == 48000.0
                && beforeInvalid->preparedReady
                && !cache.prepareForPlaybackSampleRate(
                    std::numeric_limits<double>::infinity())
                && Access::readPlayback(cache).get() == beforeInvalid.get();
        }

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

// CRS 目标率准备：成功才更新 publisher dry；失败保留旧 dry，恢复预算后重试成功。
bool runPlaybackRatePreparedDryContract()
{
    using namespace OpenTune;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    struct LimitRestore {
        size_t previous;
        ~LimitRestore() {
            RenderCache::renderCachePcmLimitBytes().store(previous, std::memory_order_release);
        }
    } restore{RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire)};
    auto& limit = RenderCache::renderCachePcmLimitBytes();

    {
        ContentRenderService service;
        const ContentKey key{DomainKind::StandaloneClip, 946, 0};
        auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 512);
        for (int i = 0; i < pcm->getNumSamples(); ++i)
            pcm->setSample(0, i, 1.0f);
        const NativePcmSource native{pcm, 44100.0, 0, 1};
        auto cache = service.getOrCreateRenderCache(key);
        if (!checkRenderContract(cache != nullptr, "playback_rate_dry_cache_missing"))
            return false;
        cache->setCanonicalSource(pcm, 0, native, true);
        cache->reconcileFullPlanAndRequest({{0, 512}}, {{0, 512}}, 1);
        const auto jobs = cache->getPendingJobs();
        bool completed = jobs.size() == 1;
        if (completed) {
            const auto& job = jobs.front();
            completed = cache->claimPendingJob(job)
                && runChunkCompletion(
                       *cache, job.startSample, job.endSampleExclusive,
                       std::vector<float>(
                           static_cast<size_t>(job.endSampleExclusive - job.startSample), 1.0f),
                       job.targetRevision) == RenderCache::ChunkRenderResult::Published;
        }
        if (!checkRenderContract(completed, "playback_rate_dry_setup_failed"))
            return false;

        service.publishPlaybackSource(
            key, makePlaybackReadSource(key, makeBoundaryIdentitySnapshot(), native, pcm,
                                        44100.0, 0, cache, service.getTimeStretchCache()));
        if (!checkRenderContract(service.preparePlaybackSampleRate(44100.0),
                                 "playback_rate_initial_44100_failed"))
            return false;
        PlaybackReadSource published;
        if (!checkRenderContract(service.getPlaybackReadSource(key, published)
                                     && published.preparedDry.buffer != nullptr
                                     && published.preparedDry.sampleRate == 44100.0,
                                 "playback_rate_initial_dry_not_44100"))
            return false;
        const auto initialDryBuffer = published.preparedDry.buffer;
        if (!checkRenderContract(service.preparePlaybackSampleRate(44100.0)
                                     && service.getPlaybackReadSource(key, published)
                                     && published.preparedDry.buffer == initialDryBuffer,
                                 "playback_rate_same_rate_must_reuse_dry"))
            return false;

        limit.store(RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire),
                    std::memory_order_release);
        if (!checkRenderContract(!service.preparePlaybackSampleRate(48000.0),
                                 "playback_rate_budget_failure_must_return_false"))
            return false;
        PlaybackReadSource afterFailure;
        if (!checkRenderContract(service.getPlaybackReadSource(key, afterFailure)
                                     && afterFailure.preparedDry.buffer != nullptr
                                     && afterFailure.preparedDry.sampleRate == 44100.0,
                                 "playback_rate_failure_replaced_old_dry"))
            return false;

        limit.store(restore.previous, std::memory_order_release);
        if (!checkRenderContract(service.preparePlaybackSampleRate(48000.0),
                                 "playback_rate_retry_must_succeed"))
            return false;
        PlaybackReadSource afterSuccess;
        if (!checkRenderContract(service.getPlaybackReadSource(key, afterSuccess)
                                     && afterSuccess.preparedDry.buffer != nullptr
                                     && afterSuccess.preparedDry.sampleRate == 48000.0,
                                 "playback_rate_success_dry_not_48000"))
            return false;
    }

    {
        // Isolate identity dry projection: this source has no canonical chunks
        // and no Stage2 entries, so only PlaybackSourcePublisher can reject it.
        ContentRenderService service;
        const ContentKey key{DomainKind::StandaloneClip, 945, 0};
        auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 1);
        pcm->setSample(0, 0, 0.5f);
        const NativePcmSource native{pcm, 44100.0, 0, 1};
        auto cache = service.getOrCreateRenderCache(key);
        if (!checkRenderContract(cache != nullptr, "playback_rate_identity_cache_missing"))
            return false;
        cache->setCanonicalSource(pcm, 0, native, true);
        service.publishPlaybackSource(
            key, makePlaybackReadSource(key, makeBoundaryIdentitySnapshot(), native, pcm,
                                        44100.0, 0, cache, service.getTimeStretchCache()));
        if (!checkRenderContract(service.preparePlaybackSampleRate(44100.0),
                                 "playback_rate_identity_initial_44100_failed"))
            return false;

        const double hugeTarget =
            (static_cast<double>((std::numeric_limits<int>::max)()) + 1024.0) * 44100.0;
        if (!checkRenderContract(!service.preparePlaybackSampleRate(hugeTarget),
                                 "playback_rate_identity_huge_target_accepted"))
            return false;
        PlaybackReadSource afterFailure;
        if (!checkRenderContract(service.getPlaybackReadSource(key, afterFailure)
                                     && afterFailure.preparedDry.buffer != nullptr
                                     && afterFailure.preparedDry.sampleRate == 44100.0,
                                 "playback_rate_identity_failure_lost_old_dry"))
            return false;
        if (!checkRenderContract(service.preparePlaybackSampleRate(48000.0),
                                 "playback_rate_identity_retry_failed"))
            return false;
        PlaybackReadSource afterRetry;
        if (!checkRenderContract(service.getPlaybackReadSource(key, afterRetry)
                                     && afterRetry.preparedDry.buffer != nullptr
                                     && afterRetry.preparedDry.sampleRate == 48000.0
                                     && afterRetry.preparedDry.buffer->getNumSamples() == 1,
                                 "playback_rate_identity_retry_dry_not_48000"))
            return false;
    }

    {
        // Two identity slices of the same immutable native PCM share one
        // target-rate dry buffer in a single preparation transaction.
        ContentRenderService service;
        const ContentKey firstKey{DomainKind::StandaloneClip, 960, 0};
        const ContentKey secondKey{DomainKind::StandaloneClip, 961, 0};
        auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 512);
        for (int i = 0; i < pcm->getNumSamples(); ++i)
            pcm->setSample(0, i, 0.25f);
        const NativePcmSource native{pcm, 44100.0, 0, 1};
        auto firstCache = service.getOrCreateRenderCache(firstKey);
        auto secondCache = service.getOrCreateRenderCache(secondKey);
        if (!checkRenderContract(firstCache != nullptr && secondCache != nullptr,
                                 "playback_rate_shared_dry_cache_missing"))
            return false;
        firstCache->setCanonicalSource(pcm, 0, native, true);
        secondCache->setCanonicalSource(pcm, 0, native, true);
        service.publishPlaybackSource(
            firstKey, makePlaybackReadSource(firstKey, makeBoundaryIdentitySnapshot(), native,
                                             pcm, 44100.0, 0, firstCache,
                                             service.getTimeStretchCache()));
        service.publishPlaybackSource(
            secondKey, makePlaybackReadSource(secondKey, makeBoundaryIdentitySnapshot(), native,
                                              pcm, 44100.0, 0, secondCache,
                                              service.getTimeStretchCache()));
        if (!checkRenderContract(service.preparePlaybackSampleRate(48000.0),
                                 "playback_rate_shared_dry_prepare_failed"))
            return false;
        PlaybackReadSource first, second;
        if (!checkRenderContract(
                service.getPlaybackReadSource(firstKey, first)
                    && service.getPlaybackReadSource(secondKey, second)
                    && first.preparedDry.buffer != nullptr
                    && second.preparedDry.buffer != nullptr
                    && first.preparedDry.buffer == second.preparedDry.buffer,
                "playback_rate_shared_dry_not_reused"))
            return false;
    }

    return checkRenderContract(
        RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline,
        "playback_rate_dry_pcm_not_reclaimed");
}

// TimeStretchCache 就绪查询必须与 sliceForOutputRange 同判据：精确 revision/目标率、
// 非空 prepared；空 Stage2 输出永不就绪，切率后只认新目标率。
bool runTimeStretchCachePreparedQueryContract()
{
    using namespace OpenTune;
    TimeStretchCache cache;
    const ContentKey key{DomainKind::StandaloneClip, 947, 0};
    const ContentKey emptyKey{DomainKind::StandaloneClip, 948, 0};
    const ContentKey missingKey{DomainKind::StandaloneClip, 1999, 0};

    const uint32_t generation = cache.beginBuild(key);
    cache.store(key, std::vector<float>(512, 1.0f), 1, 2, 44100.0, generation, 0);
    bool ok = checkRenderContract(cache.isPreparedForPlayback(key, 1, 2, 44100.0),
                                  "time_stretch_prepared_query_missing_true");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(key, 9, 2, 44100.0),
                                   "time_stretch_query_content_revision_mismatch");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(key, 1, 9, 44100.0),
                                   "time_stretch_query_timegrid_revision_mismatch");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(key, 1, 2, 48000.0),
                                   "time_stretch_query_target_rate_mismatch");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(missingKey, 1, 2, 44100.0),
                                   "time_stretch_query_missing_key");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(key, 1, 2, 0.0),
                                   "time_stretch_query_nonpositive_rate");

    const uint32_t emptyGeneration = cache.beginBuild(emptyKey);
    cache.store(emptyKey, {}, 1, 1, 44100.0, emptyGeneration, 0);
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(emptyKey, 1, 1, 44100.0),
                                   "time_stretch_query_empty_prepared_ready");

    auto targetRateTx = cache.beginPlaybackSampleRatePrepare(48000.0);
    ok = ok && checkRenderContract(static_cast<bool>(targetRateTx),
                                   "time_stretch_query_target_rate_tx_invalid");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(key, 1, 2, 48000.0),
                                   "time_stretch_query_precommit_48000_ready");
    ok = ok && checkRenderContract(cache.isPreparedForPlayback(key, 1, 2, 44100.0),
                                   "time_stretch_query_precommit_44100_lost");
    if (targetRateTx)
        targetRateTx.commit();
    ok = ok && checkRenderContract(cache.isPreparedForPlayback(key, 1, 2, 48000.0),
                                   "time_stretch_query_after_target_rate_missing");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(key, 1, 2, 44100.0),
                                   "time_stretch_query_after_target_rate_stale");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(emptyKey, 1, 1, 44100.0),
                                   "time_stretch_query_empty_stale_rate_ready");
    ok = ok && checkRenderContract(!cache.isPreparedForPlayback(emptyKey, 1, 1, 48000.0),
                                   "time_stretch_query_empty_after_target_rate_ready");
    return checkRenderContract(ok, "time_stretch_prepared_query_contract");
}

// 目标率事务：不可表达的投影拒绝且保留旧目标率/prepared；零覆盖投影是成功切率
// 但内容未就绪，随后可继续切到能产出 prepared 的目标率。
bool runTimeStretchRateTransactionContract()
{
    using namespace OpenTune;
    using Cache = TimeStretchCache;
    bool ok = true;

    {
        Cache cache;
        const ContentKey key{DomainKind::StandaloneClip, 951, 0};
        const uint32_t generation = cache.beginBuild(key);
        cache.store(key, std::vector<float>(1, 0.5f), 3, 4, 44100.0, generation, 0);
        ok = checkRenderContract(cache.isPreparedForPlayback(key, 3, 4, 44100.0),
                                 "time_stretch_rate_tx_initial_44100_not_ready")
            && ok;
        const double hugeTarget =
            (static_cast<double>((std::numeric_limits<int>::max)()) + 1024.0) * 44100.0;
        const auto bytesBefore =
            RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire);
        auto invalid = cache.beginPlaybackSampleRatePrepare(hugeTarget);
        ok = checkRenderContract(!static_cast<bool>(invalid),
                                 "time_stretch_rate_tx_huge_target_accepted")
            && ok;
        ok = checkRenderContract(
                 RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire)
                     == bytesBefore,
                 "time_stretch_rate_tx_huge_target_allocated_pcm")
            && ok;
        ok = checkRenderContract(cache.isPreparedForPlayback(key, 3, 4, 44100.0),
                                 "time_stretch_rate_tx_huge_target_lost_44100")
            && ok;
        ok = checkRenderContract(!cache.isPreparedForPlayback(key, 3, 4, hugeTarget),
                                 "time_stretch_rate_tx_huge_target_ready")
            && ok;
    }

    {
        Cache cache;
        const ContentKey key{DomainKind::StandaloneClip, 955, 0};
        const uint32_t generation = cache.beginBuild(key);
        ok = checkRenderContract(cache.store(
                                     key, std::vector<float>(1, 0.5f), 7, 8,
                                     44100.0, generation, -1),
                                 "time_stretch_rate_tx_negative_origin_store_failed")
            && ok;
        const double hugeTarget =
            (static_cast<double>((std::numeric_limits<int>::max)()) + 1024.0) * 44100.0;
        const auto bytesBefore =
            RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire);
        auto invalid = cache.beginPlaybackSampleRatePrepare(hugeTarget);
        ok = checkRenderContract(!static_cast<bool>(invalid),
                                 "time_stretch_rate_tx_negative_origin_huge_accepted")
            && ok;
        ok = checkRenderContract(
                 RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire)
                     == bytesBefore,
                 "time_stretch_rate_tx_negative_origin_allocated_pcm")
            && ok;
        ok = checkRenderContract(cache.isPreparedForPlayback(key, 7, 8, 44100.0),
                                 "time_stretch_rate_tx_negative_origin_lost_44100")
            && ok;
    }

    {
        // Same-rate aliasing still validates the half-open endpoint.
        Cache cache;
        const ContentKey key{DomainKind::StandaloneClip, 958, 0};
        const uint32_t generation = cache.beginBuild(key);
        ok = checkRenderContract(
                 !cache.store(key, std::vector<float>(1, 0.5f), 9, 10, 44100.0,
                              generation, (std::numeric_limits<int64_t>::max)())
                     && !cache.isPreparedForPlayback(key, 9, 10, 44100.0),
                 "time_stretch_alias_endpoint_overflow_accepted")
            && ok;
    }

    {
        // Integer endpoints stay exact while the target rate aliases 44.1 kHz.
        Cache cache;
        const ContentKey key{DomainKind::StandaloneClip, 959, 0};
        const uint32_t generation = cache.beginBuild(key);
        const int64_t aliasStart = (std::numeric_limits<int64_t>::max)() - 1;
        ok = checkRenderContract(
                 cache.store(key, std::vector<float>(1, 0.25f), 9, 10, 44100.0,
                             generation, aliasStart)
                     && cache.isPreparedForPlayback(key, 9, 10, 44100.0),
                 "time_stretch_alias_large_integer_endpoint_rejected")
            && ok;
    }

    {
        Cache cache;
        const ContentKey key{DomainKind::StandaloneClip, 952, 0};
        const uint32_t generation = cache.beginBuild(key);
        cache.store(key, std::vector<float>(1, 0.5f), 5, 6, 44100.0, generation, 0);
        ok = checkRenderContract(cache.isPreparedForPlayback(key, 5, 6, 44100.0),
                                 "time_stretch_rate_tx_zero_initial_not_ready")
            && ok;

        auto zeroCoverageTx = cache.beginPlaybackSampleRatePrepare(8000.0);
        ok = checkRenderContract(static_cast<bool>(zeroCoverageTx),
                                 "time_stretch_rate_tx_zero_coverage_invalid")
            && ok;
        ok = checkRenderContract(cache.isPreparedForPlayback(key, 5, 6, 44100.0),
                                 "time_stretch_rate_tx_zero_precommit_lost_44100")
            && ok;
        ok = checkRenderContract(!cache.isPreparedForPlayback(key, 5, 6, 8000.0),
                                 "time_stretch_rate_tx_zero_precommit_ready_8000")
            && ok;
        if (zeroCoverageTx)
            zeroCoverageTx.commit();
        ok = checkRenderContract(!cache.isPreparedForPlayback(key, 5, 6, 8000.0),
                                 "time_stretch_rate_tx_zero_coverage_ready_8000")
            && ok;
        ok = checkRenderContract(!cache.isPreparedForPlayback(key, 5, 6, 44100.0),
                                 "time_stretch_rate_tx_zero_coverage_kept_44100")
            && ok;

        auto targetTx = cache.beginPlaybackSampleRatePrepare(48000.0);
        ok = checkRenderContract(static_cast<bool>(targetTx),
                                 "time_stretch_rate_tx_48000_invalid")
            && ok;
        if (targetTx)
            targetTx.commit();
        ok = checkRenderContract(cache.isPreparedForPlayback(key, 5, 6, 48000.0),
                                 "time_stretch_rate_tx_48000_not_ready")
            && ok;
        ok = checkRenderContract(!cache.isPreparedForPlayback(key, 5, 6, 8000.0),
                                 "time_stretch_rate_tx_48000_kept_8000")
            && ok;
    }

    return checkRenderContract(ok, "time_stretch_rate_transaction_contract");
}

// Stage2 时间伸网格固定在 canonical 44.1k：真实 TDStretch 44.1→44.1 产出可切片，
// 48k 请求必须拒绝且不写入任何缓存条目。
bool runStage2CanonicalStretchContract()
{
    using namespace OpenTune;
    bool ok = true;
    {
        ContentRenderService service;
        const ContentKey key{DomainKind::StandaloneClip, 949, 0};
        auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 44100);
        for (int i = 0; i < pcm->getNumSamples(); ++i)
            pcm->setSample(0, i, 1.0f);
        const NativePcmSource native{pcm, 44100.0, 0, 1};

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
                                 "stage2_44100_grid_setup_failed"))
            return false;

        auto snapshot = std::make_shared<EditableContentSnapshot>();
        snapshot->timeGrid = warpedGrid;
        snapshot->contentRevision = 1;
        snapshot->timeGridRevision = 1;
        snapshot->audioRevision = 1;

        auto renderCache = service.getOrCreateRenderCache(key);
        if (!checkRenderContract(renderCache != nullptr, "stage2_44100_cache_setup_failed"))
            return false;
        service.publishPlaybackSource(
            key, makePlaybackReadSource(key, snapshot, native, pcm, 44100.0, 0,
                                        renderCache, service.getTimeStretchCache()));

        Stage2TimeStretchRebuilder::Request request{key, snapshot, pcm, 44100.0};
        if (!checkRenderContract(Stage2TimeStretchRebuilder::rebuild(service, request),
                                 "stage2_44100_rebuild_failed"))
            return false;
        auto& cache = service.getTimeStretchCache();
        ok = checkRenderContract(cache.isPreparedForPlayback(key, 1, 1, 44100.0),
                                 "stage2_44100_not_prepared_at_44100");
        juce::AudioBuffer<float> destination(1, 44100);
        destination.clear();
        const int copied = cache.sliceForOutputRange(key, 1, 1, 0, destination, 0, 44100, 44100.0);
        ok = ok && checkRenderContract(copied == 44100, "stage2_44100_slice_length");
        ok = ok && checkRenderContract(destination.getMagnitude(0, 0, 44100) > 0.1f,
                                       "stage2_44100_slice_silent");

        const ContentKey key48{DomainKind::StandaloneClip, 950, 0};
        auto pcm48 = std::make_shared<juce::AudioBuffer<float>>(1, 48000);
        for (int i = 0; i < pcm48->getNumSamples(); ++i)
            pcm48->setSample(0, i, 1.0f);
        const NativePcmSource native48{pcm48, 48000.0, 0, 1};
        TimeHandle grid48Start = gridStart;
        TimeHandle grid48Onset = gridOnset;
        TimeHandle grid48End = gridEnd;
        auto warpedGrid48 = TimeGridSnapshot::makeFromHandles({grid48Start, grid48Onset, grid48End});
        if (!checkRenderContract(warpedGrid48 != nullptr && !warpedGrid48->isIdentity(),
                                 "stage2_48k_grid_setup_failed"))
            return false;
        auto snapshot48 = std::make_shared<EditableContentSnapshot>();
        snapshot48->timeGrid = warpedGrid48;
        snapshot48->contentRevision = 2;
        snapshot48->timeGridRevision = 2;
        snapshot48->audioRevision = 2;
        auto renderCache48 = service.getOrCreateRenderCache(key48);
        if (!checkRenderContract(renderCache48 != nullptr, "stage2_48k_cache_setup_failed"))
            return false;
        service.publishPlaybackSource(
            key48, makePlaybackReadSource(key48, snapshot48, native48, pcm48, 48000.0, 0,
                                          renderCache48, cache));
        Stage2TimeStretchRebuilder::Request request48{key48, snapshot48, pcm48, 48000.0};
        PlaybackReadSource published48;
        ok = ok && checkRenderContract(
            service.getPlaybackReadSource(key48, published48)
                && published48.canonicalSampleRate == 48000.0
                && request48.audioSampleRate == published48.canonicalSampleRate,
            "stage2_non_canonical_fixture_rate_mismatch");
        ok = ok && checkRenderContract(!Stage2TimeStretchRebuilder::rebuild(service, request48),
                                       "stage2_non_canonical_rate_accepted");
        ok = ok && checkRenderContract(!cache.isPreparedForPlayback(key48, 2, 2, 44100.0),
                                       "stage2_non_canonical_wrote_44100_cache");
        ok = ok && checkRenderContract(!cache.isPreparedForPlayback(key48, 2, 2, 48000.0),
                                       "stage2_non_canonical_wrote_48000_cache");
    }
    {
        // The final segment also serves the zero-frame flush, so its tempo
        // must fit the engine's integer skip range. An extreme final segment
        // is rejected before TDStretch::setTempo() evaluates the cast.
        TimeHandle start;
        start.id = 1;
        start.kind = HandleKind::ClipStart;
        TimeHandle onset;
        onset.id = 2;
        onset.kind = HandleKind::OnsetVoiced;
        onset.source_seconds = 0.25;
        onset.output_seconds = 1.0 - 1.0e-10;
        TimeHandle end;
        end.id = 3;
        end.kind = HandleKind::ClipEnd;
        end.source_seconds = 1.0;
        end.output_seconds = 1.0;
        auto extremeGrid = TimeGridSnapshot::makeFromHandles({start, onset, end});
        ok = ok && checkRenderContract(extremeGrid != nullptr && !extremeGrid->isIdentity(),
                                       "stage2_extreme_grid_setup_failed");
        if (extremeGrid != nullptr) {
            SoundTouchStretcher stretcher(44100.0, 1);
            const auto schedule = stretcher.buildTempoScheduleFromTimeGrid(*extremeGrid);
            ok = ok && checkRenderContract(!stretcher.beginRebuild(schedule),
                                           "stage2_extreme_tempo_overflow_accepted");
        }
    }
    {
        // 1,000,000 tempo fits int skip but requires a TDStretch FIFO whose
        // 32-bit byte size overflows. Rejected before any PCM/FIFO allocation.
        TimeHandle start;
        start.id = 1;
        start.kind = HandleKind::ClipStart;
        TimeHandle onset;
        onset.id = 2;
        onset.kind = HandleKind::OnsetVoiced;
        onset.source_seconds = 0.5;
        onset.output_seconds = 0.9999995;
        TimeHandle end;
        end.id = 3;
        end.kind = HandleKind::ClipEnd;
        end.source_seconds = 1.0;
        end.output_seconds = 1.0;
        auto fifoGrid = TimeGridSnapshot::makeFromHandles({start, onset, end});
        ok = ok && checkRenderContract(fifoGrid != nullptr && !fifoGrid->isIdentity(),
                                       "stage2_fifo_grid_setup_failed");
        if (fifoGrid != nullptr) {
            SoundTouchStretcher stretcher(44100.0, 1);
            const auto schedule = stretcher.buildTempoScheduleFromTimeGrid(*fifoGrid);
            ok = ok && checkRenderContract(!stretcher.beginRebuild(schedule),
                                           "stage2_fifo_tempo_accepted");
        }
    }
    {
        // A rounded-zero input skip is legal: skipFract accumulates the
        // fractional skip over batches and the engine still consumes input.
        // The slow segment stays within the validated per-put output bound.
        TimeHandle start;
        start.id = 1;
        start.kind = HandleKind::ClipStart;
        TimeHandle onset;
        onset.id = 2;
        onset.kind = HandleKind::OnsetVoiced;
        onset.source_seconds = 0.16;
        onset.output_seconds = 1600.0;
        TimeHandle end;
        end.id = 3;
        end.kind = HandleKind::ClipEnd;
        end.source_seconds = 1601.0;
        end.output_seconds = 1601.0;
        auto zeroSkipGrid = TimeGridSnapshot::makeFromHandles({start, onset, end});
        ok = ok && checkRenderContract(zeroSkipGrid != nullptr && !zeroSkipGrid->isIdentity(),
                                       "stage2_zero_skip_grid_setup_failed");
        if (zeroSkipGrid != nullptr) {
            SoundTouchStretcher stretcher(44100.0, 1);
            const auto schedule = stretcher.buildTempoScheduleFromTimeGrid(*zeroSkipGrid);
            ok = ok && checkRenderContract(stretcher.beginRebuild(schedule),
                                           "stage2_zero_skip_tempo_rejected");
        }
    }
    {
        // A very slow segment consumes at most one sampleReq window per put,
        // so its fractional skip accumulator stays far below the 32-bit output
        // FIFO capacity even at this extreme beat rate.
        TimeHandle start;
        start.id = 1;
        start.kind = HandleKind::ClipStart;
        TimeHandle onset;
        onset.id = 2;
        onset.kind = HandleKind::OnsetVoiced;
        onset.source_seconds = 0.16;
        onset.output_seconds = 19203.5;
        TimeHandle end;
        end.id = 3;
        end.kind = HandleKind::ClipEnd;
        end.source_seconds = 19203.66;
        end.output_seconds = 19203.66;
        auto fractionalGrid = TimeGridSnapshot::makeFromHandles({start, onset, end});
        ok = ok && checkRenderContract(fractionalGrid != nullptr && !fractionalGrid->isIdentity(),
                                       "stage2_fractional_skip_grid_setup_failed");
        if (fractionalGrid != nullptr) {
            SoundTouchStretcher stretcher(44100.0, 1);
            const auto schedule = stretcher.buildTempoScheduleFromTimeGrid(*fractionalGrid);
            ok = ok && checkRenderContract(stretcher.beginRebuild(schedule),
                                           "stage2_fractional_skip_output_accepted");
        }
    }
    {
        // A short fast segment has a huge sampleReq but only receives its
        // source-span frames. The next segment is bounded by that reachable
        // carry, not by the fast segment's full sampleReq latency.
        TimeHandle start;
        start.id = 1;
        start.kind = HandleKind::ClipStart;
        TimeHandle onset;
        onset.id = 2;
        onset.kind = HandleKind::OnsetVoiced;
        onset.source_seconds = 0.16;
        onset.output_seconds = 0.000001;
        TimeHandle second;
        second.id = 3;
        second.kind = HandleKind::OnsetVoiced;
        second.source_seconds = 0.32;
        second.output_seconds = 1.0;
        TimeHandle end;
        end.id = 4;
        end.kind = HandleKind::ClipEnd;
        end.source_seconds = 2.0;
        end.output_seconds = 2.0;
        auto boundedCarryGrid = TimeGridSnapshot::makeFromHandles({start, onset, second, end});
        ok = ok && checkRenderContract(boundedCarryGrid != nullptr && !boundedCarryGrid->isIdentity(),
                                       "stage2_bounded_carry_grid_setup_failed");
        if (boundedCarryGrid != nullptr) {
            SoundTouchStretcher stretcher(44100.0, 1);
            const auto schedule = stretcher.buildTempoScheduleFromTimeGrid(*boundedCarryGrid);
            ok = ok && checkRenderContract(stretcher.beginRebuild(schedule),
                                           "stage2_bounded_carry_tempo_rejected");
        }
    }
    {
        // A fast segment leaves TDStretch lookahead in its input FIFO. Dropping
        // to an extremely slow segment makes the first bounded put consume that
        // lookahead at the new tempo and exceed the 32-bit output FIFO unless
        // the schedule is rejected before any FIFO allocation.
        TimeHandle start;
        start.id = 1;
        start.kind = HandleKind::ClipStart;
        TimeHandle onset;
        onset.id = 2;
        onset.kind = HandleKind::OnsetVoiced;
        onset.source_seconds = 12.0;
        onset.output_seconds = 0.001;
        TimeHandle second;
        second.id = 3;
        second.kind = HandleKind::OnsetVoiced;
        second.source_seconds = 12.16;
        second.output_seconds = 400.0;
        TimeHandle end;
        end.id = 4;
        end.kind = HandleKind::ClipEnd;
        end.source_seconds = 401.0;
        end.output_seconds = 401.0;
        auto mixedGrid = TimeGridSnapshot::makeFromHandles({start, onset, second, end});
        ok = ok && checkRenderContract(mixedGrid != nullptr && !mixedGrid->isIdentity(),
                                       "stage2_mixed_output_grid_setup_failed");
        if (mixedGrid != nullptr) {
            SoundTouchStretcher stretcher(44100.0, 1);
            const auto schedule = stretcher.buildTempoScheduleFromTimeGrid(*mixedGrid);
            ok = ok && checkRenderContract(!stretcher.beginRebuild(schedule),
                                           "stage2_mixed_output_tempo_accepted");
        }
    }
    return checkRenderContract(ok, "stage2_canonical_stretch_contract");
}

// CRS 目标率准备失败必须整体不提交：Stage2 保持旧率旧条目、RenderCache 保持
// 旧率 prepared；预算恢复后重试成功才一起切到 96000。
bool runContentRenderServiceStage2RateFailureContract()
{
    using namespace OpenTune;
    const auto baseline = RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire);
    const auto globalBaseline =
        RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire);
    struct LimitRestore {
        size_t previous;
        ~LimitRestore() {
            RenderCache::renderCachePcmLimitBytes().store(previous, std::memory_order_release);
        }
    } restore{RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire)};
    auto& limit = RenderCache::renderCachePcmLimitBytes();
    bool ok = true;

    {
        ContentRenderService service;
        const ContentKey stage2Key{DomainKind::StandaloneClip, 953, 0};
        const ContentKey cacheKey{DomainKind::StandaloneClip, 954, 0};
        auto& stage2 = service.getTimeStretchCache();
        const uint32_t stage2Generation = stage2.beginBuild(stage2Key);
        ok = checkRenderContract(stage2.store(stage2Key, std::vector<float>(64, 0.5f), 11, 12,
                                              44100.0, stage2Generation, 0),
                                 "crs_stage2_initial_store_failed")
            && ok;
        ok = checkRenderContract(stage2.isPreparedForPlayback(stage2Key, 11, 12, 44100.0),
                                 "crs_stage2_initial_44100_not_ready")
            && ok;

        auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, 44100);
        for (int i = 0; i < pcm->getNumSamples(); ++i)
            pcm->setSample(0, i, 0.75f);
        const NativePcmSource native{pcm, 44100.0, 0, 1};
        auto cache = service.getOrCreateRenderCache(cacheKey);
        if (!checkRenderContract(cache != nullptr, "crs_stage2_render_cache_missing"))
            return false;
        cache->setCanonicalSource(pcm, 0, native, true);
        constexpr uint64_t renderRevision = 7;
        cache->reconcileFullPlanAndRequest({{0, 44100}}, {{0, 44100}}, renderRevision);
        const auto jobs = cache->getPendingJobs();
        bool completed = jobs.size() == 1;
        if (completed) {
            const auto& job = jobs.front();
            completed = cache->claimPendingJob(job)
                && runChunkCompletion(
                       *cache, job.startSample, job.endSampleExclusive,
                       std::vector<float>(
                           static_cast<size_t>(job.endSampleExclusive - job.startSample), 0.75f),
                       job.targetRevision) == RenderCache::ChunkRenderResult::Published;
        }
        if (!checkRenderContract(completed && cache->getChunkStats().idle > 0,
                                 "crs_stage2_render_chunk_not_completed"))
            return false;

        {
            juce::AudioBuffer<float> probe(1, 64);
            probe.clear();
            cache->overlayPreparedAudio(probe, 0, 64, 0, 44100.0, renderRevision);
            ok = checkRenderContract(probe.getSample(0, 0) == 0.75f,
                                     "crs_stage2_initial_44100_pcm_not_075")
                && ok;
        }

        limit.store(RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire),
                    std::memory_order_release);
        ok = checkRenderContract(!service.preparePlaybackSampleRate(96000.0),
                                 "crs_stage2_budget_failure_must_return_false")
            && ok;
        ok = checkRenderContract(stage2.isPreparedForPlayback(stage2Key, 11, 12, 44100.0),
                                 "crs_stage2_failure_lost_44100")
            && ok;
        ok = checkRenderContract(!stage2.isPreparedForPlayback(stage2Key, 11, 12, 96000.0),
                                 "crs_stage2_failure_left_96000_ready")
            && ok;
        {
            juce::AudioBuffer<float> probe(1, 64);
            probe.clear();
            const int copied = stage2.sliceForOutputRange(
                stage2Key, 11, 12, 0, probe, 0, 64, 44100.0);
            ok = checkRenderContract(
                     copied == 64 && std::abs(probe.getSample(0, 0) - 0.5f) < 1.0e-6f,
                     "crs_stage2_failure_changed_44100_stage2_pcm")
                && ok;
        }
        {
            // 失败后新存的条目按当前活动目标率准备，验证 Stage2 写端目标率
            // 没有被这次失败提前改写。
            const ContentKey livenessKey{DomainKind::StandaloneClip, 957, 0};
            const uint32_t generation = stage2.beginBuild(livenessKey);
            ok = checkRenderContract(
                     stage2.store(livenessKey, std::vector<float>(32, 0.25f), 13, 14,
                                  44100.0, generation, 0)
                         && stage2.isPreparedForPlayback(livenessKey, 13, 14, 44100.0)
                         && !stage2.isPreparedForPlayback(livenessKey, 13, 14, 96000.0),
                     "crs_stage2_failure_changed_writer_rate")
                && ok;
        }
        {
            juce::AudioBuffer<float> probe(1, 64);
            probe.clear();
            cache->overlayPreparedAudio(probe, 0, 64, 0, 44100.0, renderRevision);
            ok = checkRenderContract(probe.getSample(0, 0) == 0.75f,
                                     "crs_stage2_failure_changed_44100_pcm")
                && ok;
        }
        {
            juce::AudioBuffer<float> probe(1, 64);
            probe.clear();
            cache->overlayPreparedAudio(probe, 0, 64, 0, 96000.0, renderRevision);
            ok = checkRenderContract(probe.getMagnitude(0, 0, 64) == 0.0f,
                                     "crs_stage2_failure_exposed_96000_pcm")
                && ok;
        }

        limit.store(restore.previous, std::memory_order_release);
        ok = checkRenderContract(service.preparePlaybackSampleRate(96000.0),
                                 "crs_stage2_retry_96000_failed")
            && ok;
        ok = checkRenderContract(stage2.isPreparedForPlayback(stage2Key, 11, 12, 96000.0),
                                 "crs_stage2_retry_96000_not_ready")
            && ok;
        ok = checkRenderContract(!stage2.isPreparedForPlayback(stage2Key, 11, 12, 44100.0),
                                 "crs_stage2_retry_44100_still_ready")
            && ok;
        {
            juce::AudioBuffer<float> probe(1, 256);
            probe.clear();
            cache->overlayPreparedAudio(probe, 0, 256, 2048, 96000.0, renderRevision);
            ok = checkRenderContract(std::abs(probe.getSample(0, 0) - 0.75f) < 1.0e-3f,
                                     "crs_stage2_retry_96000_pcm_not_075")
                && ok;
        }
        {
            juce::AudioBuffer<float> probe(1, 64);
            probe.clear();
            cache->overlayPreparedAudio(probe, 0, 64, 0, 44100.0, renderRevision);
            ok = checkRenderContract(probe.getMagnitude(0, 0, 64) == 0.0f,
                                     "crs_stage2_retry_44100_still_readable")
                && ok;
        }
    }

    return checkRenderContract(
        ok && RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire) == baseline
            && RenderCache::globalCacheCurrentBytes().load(std::memory_order_acquire)
                == globalBaseline,
        "content_render_service_stage2_rate_failure_contract");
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
    if (!runPlaybackRatePreparedDryContract() || !runTimeStretchCachePreparedQueryContract()
        || !runStage2CanonicalStretchContract() || !runTimeStretchRateTransactionContract()
        || !runContentRenderServiceStage2RateFailureContract())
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
