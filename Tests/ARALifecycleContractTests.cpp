#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_events/juce_events.h>
#include <ARA_Library/Dispatch/ARAHostDispatch.h>
#include "../Source/PluginProcessor.h"
#include "../Source/ARA/AraContentArchive.h"
#include "../Source/ARA/OpenTuneDocumentController.h"
#include "../Source/ARA/OpenTuneEditorRenderer.h"
#include "../Source/ARA/OpenTunePlaybackRenderer.h"
#include "../Source/Render/ContentRenderService.h"
#include "../Source/DSP/ResamplingManager.h"
#include "../Source/Render/RenderChunkPlanner.h"
#include "../Source/Runtime/ProcessF0Runtime.h"
#include "../Source/Runtime/ProcessRenderRuntime.h"
#include "../Source/Utils/RealtimeSnapshot.h"
#include "../Source/Utils/SilentGapDetector.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include "ArchiveLegacyXmlFixture.h"
#include "LifecycleTestTrace.h"
#include "LifecycleWatchdog.h"
#include "TestAccess.h"

extern const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory();

namespace OpenTuneTest {
bool runExternalEditReturnServerTest();
bool runExternalEditReturnNotifyTest();
bool runExternalEditRetryOnRequestTest();
}

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#elif JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD
namespace juce::detail
{
// Pinned JUCE 8.0.12 dispatcher, matching ProcessRenderRuntime's platform split.
bool dispatchNextMessageOnSystemQueue(bool returnIfNoPendingMessages);
}
#endif

namespace OpenTune
{
struct F0ExtractionServiceTestAccess
{
    static std::unique_ptr<F0ExtractionService> createAraFace(size_t maxQueueSize)
    {
        return std::unique_ptr<F0ExtractionService>(new F0ExtractionService(maxQueueSize));
    }
};

struct OpenTunePlaybackRendererTestAccess
{
    using Renderer = OpenTunePlaybackRenderer;

    // Plays the publisher role: one burst of publishes between two blocks.
    static void publishPlanBurst(Renderer& renderer, int count, double planSampleRate)
    {
        for (int index = 0; index < count; ++index)
        {
            auto next = std::make_shared<Renderer::RenderPlan>();
            next->targetSampleRate = planSampleRate;
            next->sourceViewsPrepared = false;
            renderer.planPublication_.publish(std::move(next));
        }
    }

    // Plays the render-thread role: claims the newest plan for one block.
    static const Renderer::RenderPlan* claimPlanForBlock(Renderer& renderer)
    {
        return renderer.planPublication_.claimForBlock();
    }

    static bool latestPlanMatches(Renderer& renderer,
                                  double sampleRate,
                                  const std::vector<juce::ARAPlaybackRegion*>& playbackRegions)
    {
        const auto* latest = renderer.planPublication_.claimForBlock();
        if (latest == nullptr || latest->targetSampleRate != sampleRate)
            return false;

        const auto projections = renderer.documentController_->getPlaybackRegionProjectionsFor(playbackRegions);
        if (projections.size() != playbackRegions.size() || latest->items.size() != projections.size())
            return false;

        for (const auto& region : projections)
            if (region.regionId == 0 || std::none_of(latest->items.begin(), latest->items.end(),
                                                     [&](const auto& item) { return item->regionId == region.regionId; }))
                return false;

        return true;
    }
};

struct OpenTuneDocumentControllerTestAccess
{
    using RenderSignal = OpenTune::OpenTuneDocumentController::RenderSignal;

    static bool auditionDetached(const OpenTuneDocumentController& controller)
    {
        return controller.notePitchAudition_.suppressionView().phase.load(std::memory_order_acquire) == 0;
    }

    static NotePitchAudition& audition(OpenTuneDocumentController& controller)
    {
        return controller.notePitchAudition_;
    }

    static bool collectionQueued(const OpenTuneDocumentController& controller)
    {
        return controller.isUpdatePending();
    }

    static const AudioSource* findSource(OpenTuneDocumentController& controller,
                                         juce::ARAAudioSource* source)
    {
        return controller.findAudioSource(source);
    }

    static const AudioModification* findModification(OpenTuneDocumentController& controller,
                                                     juce::ARAAudioModification* modification)
    {
        return controller.findAudioModification(modification);
    }

    static bool hostTransportRetriesRejectedPost()
    {
        bool scheduled = false;
        int attempts = 0;
        const auto post = [&attempts] {
            return ++attempts > 1 && juce::MessageManager::callAsync([] {});
        };
        const auto request = [&] {
            return OpenTuneDocumentController::scheduleHostTransportFlush(scheduled, post);
        };

        return !request() && !scheduled && attempts == 1
            && request() && scheduled && attempts == 2
            && request() && attempts == 2;
    }

    // The single render-signal entry: synchronous on the message thread, one
    // cross-thread delivery from any other thread.
    static void dispatchRenderSignal(OpenTune::OpenTuneDocumentController& controller,
                                     OpenTune::ContentKey key,
                                     RenderSignal signal,
                                     uint64_t renderGeneration = 0)
    {
        OpenTune::OpenTuneDocumentController::dispatchRenderSignal(
            controller.documentReception_, controller.renderTerminalRelay_,
            key, signal, renderGeneration);
    }

    // Worker-thread entry: one cross-thread delivery that a destroyed document
    // must fence.
    static void postRenderSignal(OpenTune::OpenTuneDocumentController& controller,
                                 OpenTune::ContentKey key,
                                 RenderSignal signal)
    {
        std::thread worker([&controller, key, signal] {
            dispatchRenderSignal(controller, key, signal);
        });
        worker.join();
    }

    // Deterministic source-read drain: waits for the worker, then drains its
    // mailbox directly on the message thread without pumping MessageManager,
    // so queued F0 completions are not dispatched early.
    static void flushSourceReads(OpenTuneDocumentController& controller)
    {
        do
        {
            controller.sourceWorker_->waitForIdleForTest();
            controller.drainSourceReadResults();
        } while (!controller.sourceReadJobs_.empty());
    }

    static void waitForSourceReadIdle(OpenTuneDocumentController& controller)
    {
        controller.sourceWorker_->waitForIdleForTest();
    }

    static bool sourceReadsPending(const OpenTuneDocumentController& controller)
    {
        return !controller.sourceReadJobs_.empty();
    }

    static bool sourceReadWakePosted(const OpenTuneDocumentController& controller)
    {
        return controller.sourceReadMailbox_->wakePosted.load(std::memory_order_acquire);
    }

    static void enqueueSourceReadResultForTest(
        const std::shared_ptr<AraSourceReadMailbox>& mailbox, AraSourceReadJobResult result)
    {
        OpenTuneDocumentController::enqueueSourceReadResult(mailbox, std::move(result));
    }

    static std::optional<AraSourceReadJobResult> executeSourceReadJobForTest(
        OpenTuneDocumentController& controller, AraSourceReadJob job)
    {
        return controller.sourceWorker_->execute(job);
    }

    static bool sourceReadCancelRequested(const OpenTuneDocumentController& controller)
    {
        auto* worker = controller.sourceWorker_.get();
        if (worker == nullptr)
            return false;
        std::lock_guard<std::mutex> lock(worker->mutex_);
        return worker->executingCancel_ != nullptr
            && worker->executingCancel_->load(std::memory_order_acquire);
    }

    // Real completion path: hands the document one render job exactly as the
    // installed lease would.
    static void processDocumentRenderJob(
        const std::shared_ptr<OpenTune::ContentRenderService>& contentRenderService,
        OpenTune::RenderJob& job,
        OpenTune::OpenTuneDocumentController& controller)
    {
        OpenTune::OpenTuneDocumentController::processDocumentRenderJob(
            contentRenderService, job, controller.documentReception_,
            controller.renderTerminalRelay_);
    }
};

struct AuditionRealtimeTestAccess
{
    static bool stagePitch(NotePitchAudition& audition, float value)
    {
        // The request has no source. Replace just the worker's DSP step.
        NotePitchAudition::Request work;
        {
            std::lock_guard lock(audition.controlMutex_);
            audition.hasPending_ = false;
            audition.stopRequested_.store(false);
            work.generation = audition.routeGeneration_;
            work.serial = audition.serial_;
        }
        audition.publish(work, std::vector<float>(2048, value));
        return work.generation != 0
            && NotePitchAudition::unpackGen(audition.ready_.load()) == work.generation;
    }

    static uint64_t stopThrough(const NotePitchAudition& audition)
    {
        return audition.stopThrough_.load();
    }

    static int voiceCount(const NotePitchAudition& audition)
    {
        return static_cast<int>(std::count_if(std::begin(audition.voices_), std::end(audition.voices_),
                                              [](const auto& voice) { return voice.active(); }));
    }

    static bool sharesEngine(const OpenTuneEditorRenderer& editor, const NotePitchAudition& audition)
    {
        return &editor.audition_ == &audition && audition.slots_.size() == 4;
    }

    static uint64_t grant(const OpenTuneEditorRenderer& editor)
    {
        return editor.auditionGrant_.load();
    }
};

struct PluginProcessorARALifecycleTestAccess
{
    static NotePitchAudition* localAudition(OpenTuneAudioProcessor& processor)
    {
        return processor.localNotePitchAudition_.get();
    }

    static bool hasCaptureSession(const OpenTuneAudioProcessor& processor)
    {
        return processor.getCaptureSession() != nullptr;
    }

    static uint64_t session(const OpenTuneAudioProcessor& processor)
    {
        return processor.notePitchAuditionSessionId_;
    }

    static AuditionRoute* auditionRoute(OpenTuneAudioProcessor& processor)
    {
        return processor.auditionRoute_.load(std::memory_order_acquire);
    }

    static void mixDocumentAuditions(OpenTuneAudioProcessor& processor,
                                     juce::AudioBuffer<float>& buffer, double sampleRate)
    {
        processor.mixDocumentAuditions(buffer, buffer.getNumSamples(), sampleRate);
    }
};
}

namespace
{
struct HostAudioAccess final : ARA::Host::AudioAccessControllerInterface
{
    static constexpr ARA::ARASamplePosition pcmSampleCount = 48000;

    HostAudioAccess() : messageThread(std::this_thread::get_id()) {}

    std::atomic<int> readCalls{0};
    std::atomic<int> messageThreadReads{0};
    std::atomic<int> readThreadChanges{0};
    std::atomic<int> destroyCalls{0};
    std::atomic<bool> insideRead{false};
    std::atomic<bool> destroyedWhileReading{false};
    std::thread::id messageThread;

    void blockReadsUntilReleased()
    {
        std::lock_guard<std::mutex> lock(readGateMutex);
        blockReads = true;
        releaseReads = false;
        readEntered = false;
    }

    void releaseBlockedRead()
    {
        std::lock_guard<std::mutex> lock(readGateMutex);
        releaseReads = true;
        readGateCv.notify_all();
    }

    void resetBlockingReads()
    {
        std::lock_guard<std::mutex> lock(readGateMutex);
        blockReads = false;
        releaseReads = false;
        readEntered = false;
        readGateCv.notify_all();
    }

    void resetDestroyProbe()
    {
        destroyCalls.store(0);
        destroyedWhileReading.store(false);
    }

    bool waitForReadEntered()
    {
        std::unique_lock<std::mutex> lock(readGateMutex);
        readGateCv.wait(lock, [this] { return readEntered; });
        return readEntered;
    }

    ARA::ARAAudioReaderHostRef createAudioReaderForSource(ARA::ARAAudioSourceHostRef,
                                                           bool) noexcept override
    {
        return reinterpret_cast<ARA::ARAAudioReaderHostRef>(this);
    }

    bool readAudioSamples(ARA::ARAAudioReaderHostRef, ARA::ARASamplePosition samplePosition,
                          ARA::ARASampleCount samplesPerChannel, void* const buffers[]) noexcept override
    {
        ++readCalls;
        const auto currentThread = std::this_thread::get_id();
        {
            std::lock_guard<std::mutex> lock(readThreadMutex);
            if (!hasReadThread)
            {
                firstReadThread = currentThread;
                hasReadThread = true;
            }
            else if (firstReadThread != currentThread)
            {
                ++readThreadChanges;
            }
        }
        if (currentThread == messageThread)
            ++messageThreadReads;

        insideRead.store(true, std::memory_order_release);
        {
            std::unique_lock<std::mutex> lock(readGateMutex);
            readEntered = true;
            readGateCv.notify_all();
            if (blockReads)
                readGateCv.wait(lock, [this] { return releaseReads; });
        }

        const auto sampleCount = static_cast<ARA::ARASamplePosition>(samplesPerChannel);
        const bool inRange = samplePosition >= 0 && samplePosition + sampleCount <= pcmSampleCount;
        if (inRange)
            std::fill_n(static_cast<float*>(buffers[0]), static_cast<size_t>(samplesPerChannel), 0.25f);
        insideRead.store(false, std::memory_order_release);
        return inRange;
    }

    void destroyAudioReader(ARA::ARAAudioReaderHostRef) noexcept override
    {
        ++destroyCalls;
        if (insideRead.load(std::memory_order_acquire))
            destroyedWhileReading.store(true, std::memory_order_release);
    }

private:
    std::mutex readThreadMutex;
    std::thread::id firstReadThread;
    bool hasReadThread{false};
    std::mutex readGateMutex;
    std::condition_variable readGateCv;
    bool blockReads{false};
    bool releaseReads{false};
    bool readEntered{false};
};

struct HostArchiving final : ARA::Host::ArchivingControllerInterface
{
    struct ReadSpan
    {
        ARA::ARASize offset{0};
        ARA::ARASize count{0};
    };

    juce::MemoryBlock bytes;
    ARA::ARAPersistentID archiveId{};
    std::atomic<uint64_t> bytesRead{0};
    std::vector<ReadSpan> readSpans;

    ARA::ARASize getArchiveSize(ARA::ARAArchiveReaderHostRef) noexcept override { return bytes.getSize(); }
    bool readBytesFromArchive(ARA::ARAArchiveReaderHostRef, ARA::ARASize offset,
                              ARA::ARASize count, ARA::ARAByte destination[]) noexcept override
    {
        bytesRead.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
        if (count > 0)
            readSpans.push_back({offset, count});
        bytes.copyTo(destination, static_cast<int>(offset), count);
        return true;
    }
    bool writeBytesToArchive(ARA::ARAArchiveWriterHostRef, ARA::ARASize offset,
                             ARA::ARASize count, const ARA::ARAByte source[]) noexcept override
    {
        bytes.ensureSize(offset + count);
        bytes.copyFrom(source, static_cast<int>(offset), count);
        return true;
    }
    void notifyDocumentArchivingProgress(float) noexcept override {}
    void notifyDocumentUnarchivingProgress(float) noexcept override {}
    ARA::ARAPersistentID getDocumentArchiveID(ARA::ARAArchiveReaderHostRef) noexcept override
    {
        return archiveId;
    }
};

// Legacy render-plan oracle: verbatim HEAD implementation kept in Tests only.
// Production code must never reference these symbols.
using LegacyRenderItem = OpenTune::OpenTunePlaybackRenderer::PlaybackRegionRenderItem;

bool legacyRenderItemBefore(const LegacyRenderItem& lhs,
                            const LegacyRenderItem& rhs) noexcept
{
    if (lhs.startInPlaybackTime != rhs.startInPlaybackTime)
        return lhs.startInPlaybackTime < rhs.startInPlaybackTime;
    if (lhs.endInPlaybackTime != rhs.endInPlaybackTime)
        return lhs.endInPlaybackTime < rhs.endInPlaybackTime;
    if (lhs.startInModificationTime != rhs.startInModificationTime)
        return lhs.startInModificationTime < rhs.startInModificationTime;
    if (lhs.endInModificationTime != rhs.endInModificationTime)
        return lhs.endInModificationTime < rhs.endInModificationTime;
    return lhs.regionId < rhs.regionId;
}

bool legacySameContinuityProvenance(const OpenTune::PlaybackReadSource& lhs,
                                    const OpenTune::PlaybackReadSource& rhs) noexcept
{
    // Full native identity: buffer, sampling rate, source grid origin, revision.
    if (!(lhs.nativeSource == rhs.nativeSource))
        return false;

    if (lhs.contentSnapshot == nullptr || rhs.contentSnapshot == nullptr
        || lhs.contentSnapshot->timeGrid == nullptr || rhs.contentSnapshot->timeGrid == nullptr)
        return false;

    const bool lhsIdentity = lhs.contentSnapshot->timeGrid->isIdentity();
    const bool rhsIdentity = rhs.contentSnapshot->timeGrid->isIdentity();
    if (lhsIdentity != rhsIdentity)
        return false;

    // Identity content maps source time directly, so the same native PCM is
    // enough for slices from different modifications to share their fixed D.
    if (lhsIdentity)
        return true;

    // Non-identity Stage2 output grids are content-local. Only one output
    // domain may share a mapping; different content origins stay independent.
    const auto& lhsWindow = lhs.contentSnapshot->sourceWindow;
    const auto& rhsWindow = rhs.contentSnapshot->sourceWindow;
    return lhs.contentKey == rhs.contentKey
        && lhs.contentSnapshot->timeGrid == rhs.contentSnapshot->timeGrid
        && lhsWindow.sourceStartSeconds == rhsWindow.sourceStartSeconds
        && lhsWindow.sourceEndSeconds == rhsWindow.sourceEndSeconds;
}

void legacyAssignContinuityAndPlacements(std::vector<LegacyRenderItem>& items,
                                         double targetSampleRate)
{
    std::sort(items.begin(), items.end(), legacyRenderItemBefore);
    for (size_t index = 0; index < items.size(); ++index)
    {
        auto& item = items[index];
        bool inheritedFromPredecessor = false;

        // Other regions may overlap between a slice and its predecessor, so the
        // predecessor is the nearest earlier item with matching provenance and
        // exact shared playback/modification boundaries.
        for (size_t earlier = index; earlier > 0; --earlier)
        {
            const auto& predecessor = items[earlier - 1];
            if (!legacySameContinuityProvenance(predecessor.source, item.source)
                || predecessor.endInPlaybackTime != item.startInPlaybackTime
                || predecessor.endInModificationTime != item.startInModificationTime)
                continue;

            // A warped source boundary can move within the shared Stage2
            // output domain. Its output anchor must also meet the actual
            // playback boundary under the predecessor's translation.
            if (!item.source.contentSnapshot->timeGrid->isIdentity()
                && predecessor.startInPlaybackTime
                    + (item.placementAnchorSeconds - predecessor.placementAnchorSeconds)
                    != item.startInPlaybackTime)
                continue;

            item.placement = OpenTune::PlaybackSampleGeometry::makeContiguousSlice(
                predecessor.placement,
                item.startInPlaybackTime,
                item.endInPlaybackTime);
            inheritedFromPredecessor = true;
            break;
        }

        if (inheritedFromPredecessor)
            continue;

        item.placement = OpenTune::PlaybackSampleGeometry::makePlacement(
            targetSampleRate,
            item.startInPlaybackTime,
            item.endInPlaybackTime,
            item.placementAnchorSeconds);
    }
}

bool legacyRenderItemFieldsEqual(const LegacyRenderItem& lhs,
                                 const LegacyRenderItem& rhs)
{
    return lhs.regionId == rhs.regionId
        && lhs.startInPlaybackTime == rhs.startInPlaybackTime
        && lhs.endInPlaybackTime == rhs.endInPlaybackTime
        && lhs.startInModificationTime == rhs.startInModificationTime
        && lhs.endInModificationTime == rhs.endInModificationTime
        && lhs.placementAnchorSeconds == rhs.placementAnchorSeconds
        && lhs.semanticAnchorSeconds == rhs.semanticAnchorSeconds
        && lhs.placement.playbackRate == rhs.placement.playbackRate
        && lhs.placement.offsetSamples == rhs.placement.offsetSamples
        && lhs.placement.playbackBeginSample == rhs.placement.playbackBeginSample
        && lhs.placement.playbackEndSample == rhs.placement.playbackEndSample
        && lhs.source.contentKey == rhs.source.contentKey
        && lhs.source.contentSnapshot == rhs.source.contentSnapshot
        && lhs.source.renderCache == rhs.source.renderCache
        && lhs.source.nativeSource == rhs.source.nativeSource
        && lhs.source.canonicalBuffer == rhs.source.canonicalBuffer
        && lhs.source.canonicalSampleRate == rhs.source.canonicalSampleRate
        && lhs.source.firstCanonicalSample == rhs.source.firstCanonicalSample
        && lhs.source.timeStretchCache == rhs.source.timeStretchCache
        && lhs.source.preparedDry.sampleRate == rhs.source.preparedDry.sampleRate
        && lhs.source.preparedDry.buffer == rhs.source.preparedDry.buffer
        && lhs.source.preparedDry.firstPreparedSample == rhs.source.preparedDry.firstPreparedSample;
}

bool legacyRenderPlanMatches(const OpenTune::OpenTunePlaybackRenderer::RenderPlan& plan)
{
    std::vector<LegacyRenderItem> actual;
    actual.reserve(plan.items.size());
    for (const auto& handle : plan.items)
        actual.push_back(*handle);
    auto expected = actual;
    legacyAssignContinuityAndPlacements(expected, plan.targetSampleRate);
    if (expected.size() != actual.size())
        return false;
    for (size_t index = 0; index < actual.size(); ++index)
        if (!legacyRenderItemFieldsEqual(actual[index], expected[index]))
            return false;
    return true;
}

// Legacy synchronous birth oracle: verbatim control flow of the pre-worker
// message-thread birth conversion. Tests only; production must not reach it.
struct LegacySynchronousBirthResult
{
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer;
    int64_t firstCanonicalSample{0};
    std::vector<OpenTune::SilentGap> silentGaps;
    std::vector<float> channel0;
};

LegacySynchronousBirthResult legacySynchronousBirthOracle(
    const std::shared_ptr<const juce::AudioBuffer<float>>& nativeSourceBuffer,
    double sourceSampleRate,
    const OpenTune::SourceWindow& sourceWindow,
    bool analysisRequested)
{
    LegacySynchronousBirthResult result;
    constexpr int64_t firstSourceSample = 0;
    const int numChannels = nativeSourceBuffer->getNumChannels();
    const double canonicalRate = OpenTune::TimeCoordinate::kRenderSampleRate;
    const int64_t firstCanonicalSample =
        OpenTune::TimeCoordinate::secondsToSamplesNearest(sourceWindow.sourceStartSeconds, canonicalRate);
    const int64_t canonicalEndSample = (std::max)(firstCanonicalSample + 1,
        OpenTune::TimeCoordinate::secondsToSamplesNearest(sourceWindow.sourceEndSeconds, canonicalRate));
    const int64_t canonicalLength = canonicalEndSample - firstCanonicalSample;
    result.firstCanonicalSample = firstCanonicalSample;

    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer;
    if (sourceSampleRate == canonicalRate)
    {
        const int64_t localStart = firstCanonicalSample - firstSourceSample;
        const int64_t available = nativeSourceBuffer->getNumSamples() - localStart;
        const int64_t copyLength = (std::min)(canonicalLength, available);
        if (localStart == 0 && copyLength == nativeSourceBuffer->getNumSamples())
        {
            canonicalBuffer = nativeSourceBuffer;
        }
        else
        {
            juce::AudioBuffer<float> sliced(numChannels, static_cast<int>(copyLength));
            for (int ch = 0; ch < numChannels; ++ch)
                sliced.copyFrom(ch, 0, *nativeSourceBuffer,
                                ch % nativeSourceBuffer->getNumChannels(),
                                static_cast<int>(localStart),
                                static_cast<int>(copyLength));
            canonicalBuffer = std::make_shared<const juce::AudioBuffer<float>>(std::move(sliced));
        }
    }
    else
    {
        OpenTune::ResamplingManager resamplingManager;
        juce::AudioBuffer<float> converted(numChannels, static_cast<int>(canonicalLength));
        for (int ch = 0; ch < numChannels; ++ch)
        {
            auto resampledData = resamplingManager.resampleRange(
                nativeSourceBuffer->getReadPointer(ch),
                static_cast<size_t>(nativeSourceBuffer->getNumSamples()),
                sourceSampleRate,
                canonicalRate,
                firstSourceSample,
                firstCanonicalSample,
                static_cast<int>(canonicalLength));
            const int toCopy = juce::jmin(static_cast<int>(canonicalLength),
                                          static_cast<int>(resampledData.size()));
            converted.copyFrom(ch, 0, resampledData.data(), toCopy);
        }
        canonicalBuffer = std::make_shared<const juce::AudioBuffer<float>>(std::move(converted));
    }
    result.canonicalBuffer = canonicalBuffer;

    if (analysisRequested)
    {
        const int f0Samples = canonicalBuffer->getNumSamples();
        const float* ch0Read = canonicalBuffer->getReadPointer(0);
        result.channel0.assign(ch0Read, ch0Read + f0Samples);
    }
    if (analysisRequested)
        result.silentGaps = OpenTune::SilentGapDetector::detectAllGapsAdaptive(*canonicalBuffer);
    return result;
}

bool check (bool value, const char* name)
{
    if (! value)
        std::fprintf (stderr, "{\"event\":\"ara_lifecycle_contract\",\"result\":\"failure\",\"reason\":\"%s\"}\n", name);
    return value;
}

// Drains every queued message without terminating the dispatch loop: stopDispatchLoop
// is one-shot per MessageManager and would block every later posted callback.
void pumpMessageQueue()
{
   #if JUCE_MAC || JUCE_IOS
    for (;;)
    {
        const auto runResult = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
        if (runResult == kCFRunLoopRunTimedOut || runResult == kCFRunLoopRunFinished)
            break;
    }
   #elif JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD
    while (juce::detail::dispatchNextMessageOnSystemQueue(true))
    {
    }
   #else
    jassertfalse;
   #endif
}

int pumpMessageQueueCount()
{
    int dispatched = 0;
   #if JUCE_MAC || JUCE_IOS
    for (;;)
    {
        const auto runResult = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.0, true);
        if (runResult == kCFRunLoopRunTimedOut || runResult == kCFRunLoopRunFinished)
            break;
        ++dispatched;
    }
   #elif JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD
    while (juce::detail::dispatchNextMessageOnSystemQueue(true))
        ++dispatched;
   #else
    jassertfalse;
   #endif
    return dispatched;
}

bool runPlaybackRendererLifecycleRegression(ARA::ARADocumentControllerRef documentControllerRef,
                                            ARA::Host::DocumentController& hostDocumentController,
                                            ARA::ARAAudioSourceRef audioSource,
                                            ARA::ARAPlaybackRegionRef playbackRegionRef,
                                            ARA::ARAAudioModificationRef modification,
                                            ARA::ARAPlaybackRegionProperties regionProperties,
                                            ARA::ARARegionSequenceProperties sequenceProperties)
{
    constexpr double initialSampleRate = 48000.0;
    constexpr double switchedSampleRate = 44100.0;
    constexpr int blockSize = 256;
    bool passed = true;
    const auto expect = [&passed](bool condition, const char* name)
    {
        passed = check(condition, name) && passed;
        return condition;
    };

    auto firstProcessor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
    auto secondProcessor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
    const auto playbackRole = static_cast<ARA::ARAPlugInInstanceRoleFlags>(ARA::kARAPlaybackRendererRole);
    const auto playbackAndEditorRole = static_cast<ARA::ARAPlugInInstanceRoleFlags>(
        ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole);
    const auto* firstInstance = firstProcessor->bindToARA(documentControllerRef,
                                                         playbackAndEditorRole,
                                                         playbackAndEditorRole);
    using ProcessorAccess = OpenTune::PluginProcessorARALifecycleTestAccess;
    using PitchAccess = OpenTune::AuditionRealtimeTestAccess;
    {
        constexpr double rate = 44100.0;
        constexpr int samples = 64;
        auto processor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        processor->setRateAndBufferSizeDetails(rate, samples);
        processor->prepareToPlay(rate, samples);
        expect(processor->getKeyboardAuditionSampleRate() == rate,
               "unbound_keyboard_audition_rate_did_not_use_device_rate");
        auto* local = ProcessorAccess::localAudition(*processor);
        if (!expect(local != nullptr, "unbound_processor_missing_local_audition"))
            return false;
        juce::AudioBuffer<float> audio(2, samples);
        juce::MidiBuffer midi;
        const auto processDry = [&](float expected) {
            for (int ch = 0; ch < audio.getNumChannels(); ++ch)
                std::fill_n(audio.getWritePointer(ch), samples, 0.2f);
            processor->processBlock(audio, midi);
            for (int ch = 0; ch < audio.getNumChannels(); ++ch) {
                const auto* pcm = audio.getReadPointer(ch);
                if (!std::all_of(pcm, pcm + samples, [expected](float sample) { return sample == expected; }))
                    return false;
            }
            return true;
        };
        std::atomic<double> localRate{rate};
        expect(local->requestLocal({}, 0, 1, 440.0f, localRate) != 0
                   && PitchAccess::stagePitch(*local, 0.5f),
               "local_processor_preview_not_published");
        processor->setNonRealtime(true);
        expect(processDry(0.2f) && PitchAccess::voiceCount(*local) == 0, "offline_block_consumed_local_preview");
        processor->setNonRealtime(false);
        expect(processDry(0.5f), "local_first_realtime_block_mixed_dry_and_preview");
        processor->releaseResources();
        expect(local->suppressionView().phase == 0, "local_release_did_not_revoke_preview");
        processor->prepareToPlay(rate, samples);
        expect(processDry(0.2f) && PitchAccess::voiceCount(*local) == 0, "same_rate_reprepare_kept_local_tail");
        processor->releaseResources();
    }
    {
        auto processor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        processor->prepareToPlay(initialSampleRate, blockSize);
        expect(ProcessorAccess::hasCaptureSession(*processor), "unbound_capture_session_missing");
        processor->releaseResources();
        if (!expect(processor->bindToARA(documentControllerRef, playbackRole, playbackRole) != nullptr,
                    "late_timer_binding_failed"))
            return false;
        expect(!ProcessorAccess::hasCaptureSession(*processor), "prepare_then_bind_left_capture_session");
    }
    {
        auto processor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        if (!expect(processor->bindToARA(documentControllerRef, playbackRole, playbackRole) != nullptr,
                    "early_timer_binding_failed"))
            return false;
        processor->prepareToPlay(initialSampleRate, blockSize);
        expect(!ProcessorAccess::hasCaptureSession(*processor), "bind_then_prepare_created_ara_capture_session");
        processor->releaseResources();
    }

    const auto* secondInstance = secondProcessor->bindToARA(documentControllerRef,
                                                           playbackAndEditorRole, playbackAndEditorRole);
    if (!expect(firstInstance != nullptr && secondInstance != nullptr,
                "renderer_plugin_binding_failed"))
        return false;
    expect(ProcessorAccess::localAudition(*firstProcessor) == nullptr
               && ProcessorAccess::localAudition(*secondProcessor) == nullptr,
           "ara_bound_processor_kept_local_audition_engine");

    auto* firstRenderer = firstProcessor->getPlaybackRenderer<OpenTune::OpenTunePlaybackRenderer>();
    auto* secondRenderer = secondProcessor->getPlaybackRenderer<OpenTune::OpenTunePlaybackRenderer>();
    auto* controller = firstProcessor->getDocumentController();
    if (!expect(firstRenderer != nullptr && secondRenderer != nullptr && controller != nullptr,
                "renderer_public_api_unavailable"))
        return false;
    if (!expect(secondProcessor->getDocumentController() == controller,
                "renderers_do_not_share_document_controller"))
        return false;

    if (!expect(firstInstance->playbackRendererInterface != nullptr
                    && secondInstance->playbackRendererInterface != nullptr,
                "renderer_host_interface_unavailable"))
        return false;

    firstInstance->playbackRendererInterface->addPlaybackRegion(
        firstInstance->playbackRendererRef, playbackRegionRef);
    secondInstance->playbackRendererInterface->addPlaybackRegion(
        secondInstance->playbackRendererRef, playbackRegionRef);

    const auto prepare = [=](auto& renderer, double sampleRate)
    {
        renderer.prepareToPlay(sampleRate, blockSize, 1,
                               juce::AudioProcessor::ProcessingPrecision::singlePrecision,
                               juce::ARARenderer::AlwaysNonRealtime::no);
    };

    // Message-thread projection pump: each renderer consumes its pending
    // sample rate and republishes the plan (production runs it from the async
    // update the off-message-thread prepare posted).
    const auto pumpRenderPlans = [&]
    {
        firstRenderer->applyPendingSampleRateUpdate();
        secondRenderer->applyPendingSampleRateUpdate();
    };

    std::thread firstPrepare([&] { prepare(*firstRenderer, initialSampleRate); });
    std::thread secondPrepare([&] { prepare(*secondRenderer, initialSampleRate); });
    firstPrepare.join();
    secondPrepare.join();
    pumpRenderPlans();

    hostDocumentController.enableAudioSourceSamplesAccess(audioSource, true);
    auto* playbackRegion = ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(playbackRegionRef);
    expect(playbackRegion != nullptr
               && controller->requestReadAudioForPlaybackRegion(playbackRegion) == 1,
           "fixed_pcm_playback_source_creation_failed");
    OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(*controller);
    pumpRenderPlans();

    juce::AudioPlayHead::PositionInfo positionInfo;
    positionInfo.setTimeInSamples(0);
    positionInfo.setIsPlaying(true);
    const auto expectAudible = [&](OpenTune::OpenTunePlaybackRenderer& renderer,
                                   const char* name,
                                   bool checkFixedPcm)
    {
        juce::AudioBuffer<float> output(1, blockSize);
        const bool processed = renderer.processBlock(
            output, juce::AudioProcessor::Realtime::yes, positionInfo);
        const bool hasPcm = output.getMagnitude(0, 0, output.getNumSamples()) > 0.1f;
        const bool pcmMatches = !checkFixedPcm
            || std::abs(output.getSample(0, 0) - 0.25f) < 0.000001f;
        return expect(processed && hasPcm && pcmMatches, name);
    };
    const auto expectSilent = [&](OpenTune::OpenTunePlaybackRenderer& renderer, const char* name)
    {
        juce::AudioBuffer<float> output(1, blockSize);
        output.clear();
        const bool processed = renderer.processBlock(
            output, juce::AudioProcessor::Realtime::yes, positionInfo);
        return expect(processed && output.getMagnitude(0, 0, output.getNumSamples()) == 0.0f, name);
    };

    expectAudible(*firstRenderer, "same_rate_first_renderer_pcm_missing", true);
    expectAudible(*secondRenderer, "same_rate_second_renderer_pcm_missing", true);

    using Realtime = juce::AudioProcessor::Realtime;
    auto& firstEditor = static_cast<OpenTune::OpenTuneEditorRenderer&>(*firstProcessor->getEditorRenderer());
    auto& secondEditor = static_cast<OpenTune::OpenTuneEditorRenderer&>(*secondProcessor->getEditorRenderer());
    auto& audition = OpenTune::OpenTuneDocumentControllerTestAccess::audition(*controller);
    const auto suppression = audition.suppressionView();
    const auto stopThrough = [&] { return PitchAccess::stopThrough(audition); };
    const auto firstPlacement = controller->getPlaybackRegionProjectionsFor({playbackRegion});
    if (!expect(firstPlacement.size() == 1 && firstPlacement.front().regionId != 0,
                "first_region_missing_identity"))
        return false;
    const auto firstId = firstPlacement.front().regionId;
    expect(PitchAccess::sharesEngine(firstEditor, audition) && PitchAccess::sharesEngine(secondEditor, audition),
           "editors_do_not_share_document_engine_and_slots");
    const auto request = [&](juce::ARAPlaybackRegion* region) {
        // Stage deterministic PCM instead of depending on an asynchronous F0 analysis.
        return controller->requestNotePitchAudition(region, {}, 0.0, 1.0, 440.0f);
    };
    const auto mix = [&](OpenTune::OpenTuneEditorRenderer& editor, int size,
                         Realtime realtime = Realtime::yes) {
        juce::AudioBuffer<float> output(1, size);
        output.clear();
        editor.processBlock(output, realtime, positionInfo);
        return output.getMagnitude(0, 0, size);
    };
    const auto startFirst = [&] {
        const auto id = request(playbackRegion);
        expect(id != 0 && PitchAccess::stagePitch(audition, 0.4f),
               "first_preview_publication_failed");
        expectAudible(*firstRenderer, "playing_first_dry_block_suppressed_early", false);
        expect(mix(firstEditor, blockSize) == 0.0f && suppression.suppressedRegion() == firstId,
               "playing_first_block_must_arm_suppression_without_preview");
        expectSilent(*firstRenderer, "playing_second_dry_block_not_suppressed");
        expect(mix(firstEditor, 1) == 0.4f && suppression.suppressedRegion() == firstId,
               "note_pitch_target_voice_not_started");
        return id;
    };
    const auto expectFade = [&] {
        expect(mix(firstEditor, 128) > 0.0f && PitchAccess::voiceCount(audition) == 1
                   && suppression.suppressedRegion() == firstId,
               "stop_cleared_target_before_audio_fade_completed");
        expectSilent(*firstRenderer, "playback_resumed_during_note_pitch_fade");
        expect(mix(firstEditor, 352) > 0.0f && PitchAccess::voiceCount(audition) == 0
                   && !suppression.suppressedRegion(),
               "note_pitch_fade_did_not_clear_its_target");
        expectAudible(*firstRenderer, "playback_did_not_resume_after_note_pitch_stop", true);
    };

    expect(request(playbackRegion) == 0, "missing_editor_accepted_request");
    firstInstance->editorRendererInterface->addPlaybackRegion(
        firstInstance->editorRendererRef, playbackRegionRef);
    expect(request(playbackRegion) == 0, "unprepared_editor_accepted_request");
    prepare(firstEditor, initialSampleRate);
    expect(request(playbackRegion) != 0
               && PitchAccess::stagePitch(audition, 0.4f),
           "pending_preview_setup_failed");
    firstInstance->editorRendererInterface->removePlaybackRegion(
        firstInstance->editorRendererRef, playbackRegionRef);
    expect(suppression.phase == 0 && mix(firstEditor, 128) == 0.0f && !suppression.suppressedRegion(),
           "removed_pending_region_was_published");
    firstInstance->editorRendererInterface->addPlaybackRegion(
        firstInstance->editorRendererRef, playbackRegionRef);
    const auto session = startFirst();
    expectSilent(*firstRenderer, "note_pitch_target_region_not_suppressed");
    juce::AudioBuffer<float> offline(1, blockSize);
    firstRenderer->processBlock(offline, Realtime::no, positionInfo);
    expect(std::abs(offline.getSample(0, 0) - 0.25f) < 0.000001f
               && mix(firstEditor, 2048, Realtime::no) == 0.0f
               && suppression.suppressedRegion() == firstId, "offline_render_consumed_or_suppressed_preview");
    controller->stopNotePitchAudition(session);
    expectFade();

    positionInfo.setIsPlaying(false);
    expect(request(playbackRegion) != 0 && PitchAccess::stagePitch(audition, 0.4f)
               && mix(firstEditor, blockSize) == 0.4f && suppression.suppressedRegion() == firstId,
           "stopped_host_first_block_not_audible");
    positionInfo.setIsPlaying(true);
    prepare(firstEditor, switchedSampleRate);
    expect(suppression.phase == 0 && !PitchAccess::grant(firstEditor) && mix(firstEditor, 128) == 0.0f,
           "editor_rate_change_kept_old_grant_or_audio");
    expectAudible(*firstRenderer, "editor_rate_change_did_not_restore_playback", true);
    prepare(firstEditor, initialSampleRate);
    const auto retrySession = startFirst();
    expect(request(nullptr) == 0, "invalid_region_accepted_request");
    controller->stopNotePitchAudition(retrySession);
    expectFade();
    startFirst();
    expect(mix(firstEditor, 2048) > 0.0f && !suppression.suppressedRegion(),
           "natural_completion_kept_suppression");
    expectAudible(*firstRenderer, "natural_completion_did_not_restore_playback", true);

    startFirst();
    firstEditor.releaseResources();
    expect(suppression.phase == 0 && mix(firstEditor, 128) == 0.0f && request(playbackRegion) == 0,
           "released_renderer_kept_suppression_or_accepted_request");
    expectAudible(*firstRenderer, "release_did_not_restore_playback", true);
    prepare(firstEditor, initialSampleRate);
    expect(mix(firstEditor, 128) == 0.0f && !suppression.suppressedRegion(), "reprepare_replayed_old_tail");

    hostDocumentController.beginEditing();
    // Identical content and time, but one placement per playback renderer.
    regionProperties.startInPlaybackTime = 0.0;
    const auto otherRef = hostDocumentController.createPlaybackRegion(modification, nullptr, &regionProperties);
    hostDocumentController.endEditing();
    auto* other = ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(otherRef);
    const auto placements = controller->getPlaybackRegionProjectionsFor({playbackRegion, other});
    if (!expect(placements.size() == 2 && placements.front().contentKey == placements.back().contentKey,
                "same_content_placement_setup_failed"))
        return false;
    const auto otherId = placements.back().regionId;
    expect(placements.front().regionId == firstId && otherId > firstId, "region_ids_not_monotonic");
    secondInstance->playbackRendererInterface->removePlaybackRegion(
        secondInstance->playbackRendererRef, playbackRegionRef);
    secondInstance->playbackRendererInterface->addPlaybackRegion(
        secondInstance->playbackRendererRef, otherRef);
    expectAudible(*secondRenderer, "second_placement_not_renderable", true);

    // A second request is still outstanding. An unrelated property update must
    // not fade the first generation while the new one is being built.
    startFirst();
    expect(request(playbackRegion) != 0, "same_region_retry_failed");
    controller->didUpdatePlaybackRegionProperties(other);
    expect(mix(firstEditor, 512) > 0.0f && suppression.suppressedRegion() == firstId
               && mix(firstEditor, 1) == 0.4f, "unrelated_update_stopped_previous_generation");
    expectSilent(*firstRenderer, "unrelated_update_released_suppression");

    // 属性更新不是归属事件：宿主真实路径（beginEditing → updatePlaybackRegionProperties
    // → endEditing）改无关 region 与活动 region 自身的属性，都不得撤销试听。这里只改
    // 纯元数据字段 name，以免惊动固定 PCM 夹具；回调路径与改时长完全相同。
    {
        const auto updateGrant = PitchAccess::grant(firstEditor);
        hostDocumentController.beginEditing();
        regionProperties.name = "unrelated-region-rename";
        hostDocumentController.updatePlaybackRegionProperties(otherRef, &regionProperties);
        regionProperties.name = "target-region-rename";
        hostDocumentController.updatePlaybackRegionProperties(playbackRegionRef, &regionProperties);
        hostDocumentController.endEditing();
        expect(updateGrant != 0 && PitchAccess::grant(firstEditor) == updateGrant
                   && suppression.suppressedRegion() == firstId && mix(firstEditor, 1) == 0.4f,
               "host_property_update_revoked_audition");
    }

    expect(PitchAccess::stagePitch(audition, 0.6f)
               && mix(firstEditor, 240) > 0.6f && PitchAccess::voiceCount(audition) == 2
               && suppression.suppressedRegion() == firstId, "same_region_crossfade_not_immediate");
    expectSilent(*firstRenderer, "same_region_crossfade_restored_dry_audio");
    expect(mix(firstEditor, 240) > 0.6f && PitchAccess::voiceCount(audition) == 1
               && mix(firstEditor, 1) == 0.6f && suppression.suppressedRegion() == firstId,
           "same_region_crossfade_not_complete_at_10ms");

    firstInstance->editorRendererInterface->addPlaybackRegion(firstInstance->editorRendererRef, otherRef);
    const auto switchedSession = request(other);
    expect(switchedSession != 0 && !suppression.suppressedRegion(), "target_switch_kept_suppression");
    expectAudible(*firstRenderer, "target_switch_did_not_restore_previous_region", true);
    expect(PitchAccess::stagePitch(audition, 0.6f)
               && mix(firstEditor, 128) == 0.0f && suppression.suppressedRegion() == otherId
               && mix(firstEditor, 128) == 0.6f && PitchAccess::voiceCount(audition) == 1,
           "same_renderer_new_target_kept_old_tail");
    expectSilent(*secondRenderer, "new_placement_dry_audio_not_suppressed");
    expectAudible(*firstRenderer, "new_placement_suppressed_old_region", true);
    controller->stopNotePitchAudition(switchedSession);
    mix(firstEditor, 512);

    startFirst();
    expect(request(other) != 0 && PitchAccess::stagePitch(audition, 0.6f),
           "same_renderer_replacement_setup_failed");
    firstInstance->editorRendererInterface->removePlaybackRegion(
        firstInstance->editorRendererRef, playbackRegionRef);
    expect(!suppression.suppressedRegion() && mix(firstEditor, 128) == 0.0f
               && mix(firstEditor, 512) == 0.6f && suppression.suppressedRegion() == otherId,
           "removing_old_region_cancelled_newer_target");
    firstInstance->editorRendererInterface->removePlaybackRegion(firstInstance->editorRendererRef, otherRef);
    expect(suppression.phase == 0 && mix(firstEditor, 512) == 0.0f, "removed_target_left_tail");
    expectAudible(*secondRenderer, "removed_target_kept_dry_muted", true);
    firstInstance->editorRendererInterface->addPlaybackRegion(
        firstInstance->editorRendererRef, playbackRegionRef);

    secondInstance->editorRendererInterface->addPlaybackRegion(secondInstance->editorRendererRef, otherRef);
    prepare(secondEditor, switchedSampleRate);
    const auto oldSession = startFirst();
    const auto newSession = request(other);
    expect(newSession > oldSession && !PitchAccess::grant(firstEditor) && PitchAccess::grant(secondEditor)
               && PitchAccess::stagePitch(audition, 0.6f),
           "second_editor_did_not_accept_its_region");
    expect(!suppression.suppressedRegion() && mix(firstEditor, 128) == 0.0f
               && mix(secondEditor, 128) == 0.0f && suppression.suppressedRegion() == otherId,
           "editor_switch_did_not_hard_revoke");
    expectAudible(*firstRenderer, "editor_switch_kept_previous_region_muted", true);
    expectSilent(*secondRenderer, "editor_switch_did_not_suppress_new_target");
    juce::AudioBuffer<float> oldPcm(1, blockSize), newPcm(1, blockSize);
    oldPcm.clear();
    newPcm.clear();
    juce::WaitableEvent startMix(true);
    std::thread oldMix([&] { startMix.wait(); firstEditor.processBlock(oldPcm, Realtime::yes, positionInfo); });
    std::thread newMix([&] { startMix.wait(); secondEditor.processBlock(newPcm, Realtime::yes, positionInfo); });
    startMix.signal();
    oldMix.join();
    newMix.join();
    expect(oldPcm.getMagnitude(0, 0, blockSize) == 0.0f && newPcm.getMagnitude(0, 0, blockSize) == 0.6f
               && PitchAccess::voiceCount(audition) == 1 && suppression.suppressedRegion() == otherId,
           "parallel_editors_shared_voices_or_suppression");
    expectAudible(*firstRenderer, "other_placement_suppressed_first_region", true);
    const auto stopBefore = stopThrough();
    controller->stopNotePitchAudition(oldSession);
    expect(stopThrough() == stopBefore && mix(secondEditor, 128) == 0.6f, "late_stop_killed_new_window");
    secondInstance->editorRendererInterface->removePlaybackRegion(secondInstance->editorRendererRef, otherRef);
    expect(suppression.phase == 0 && stopThrough() == stopBefore && mix(secondEditor, 512) == 0.0f,
           "editor_region_removal_did_not_revoke_suppression");
    expectAudible(*secondRenderer, "editor_region_removal_did_not_restore_playback", true);

    const auto key = placements.front().contentKey;
    auto& prefs = controller->getAppPreferences();
    const bool previewEnabled = prefs.getNoteTransposePreviewEnabled();
    prefs.setNoteTransposePreviewEnabled(true);
    firstProcessor->setNotePitchAuditionTargetRegion(playbackRegion);
    firstProcessor->auditionNotePitch(key, 0.0, 1.0, 440.0f);
    const auto windowSession = ProcessorAccess::session(*firstProcessor);
    const auto beforePlacementChange = stopThrough();
    firstProcessor->setNotePitchAuditionTargetRegion(playbackRegion);
    expect(windowSession != 0 && ProcessorAccess::session(*firstProcessor) == windowSession,
           "stable_placement_cancelled_audition");
    firstProcessor->setNotePitchAuditionTargetRegion(other);
    expect(ProcessorAccess::session(*firstProcessor) == 0
               && stopThrough() > beforePlacementChange,
           "same_content_new_placement_kept_old_session");
    firstProcessor->setNotePitchAuditionTargetRegion(playbackRegion);
    firstProcessor->auditionNotePitch(key, 0.0, 1.0, 440.0f);
    secondProcessor->setNotePitchAuditionTargetRegion(playbackRegion);
    secondProcessor->auditionNotePitch(key, 0.0, 1.0, 440.0f);
    const auto beforeClose = stopThrough();
    firstProcessor->setNotePitchAuditionTargetRegion(nullptr);
    expect(ProcessorAccess::session(*secondProcessor) > windowSession
               && stopThrough() == beforeClose,
           "old_window_teardown_stopped_new_session_on_same_renderer");
    firstProcessor->setNotePitchAuditionTargetRegion(other);
    firstProcessor->auditionNotePitch(key, 0.0, 1.0, 440.0f);
    expect(ProcessorAccess::session(*firstProcessor) == 0
               && stopThrough() == beforeClose,
           "unowned_region_request_stopped_other_window");
    secondProcessor->stopNotePitchAudition();
    expect(stopThrough() > beforeClose,
           "failed_request_revoked_other_window_token");
    prefs.setNoteTransposePreviewEnabled(previewEnabled);

    const auto sequence = regionProperties.regionSequenceRef;
    secondInstance->editorRendererInterface->addRegionSequence(secondInstance->editorRendererRef, sequence);
    const auto startOther = [&](uint64_t regionId) {
        expect(request(other) != 0 && PitchAccess::stagePitch(audition, 0.6f)
                   && mix(secondEditor, 128) == 0.0f && suppression.suppressedRegion() == regionId
                   && mix(secondEditor, 1) == 0.6f,
               "sequence_owner_did_not_start_audition");
        expectSilent(*secondRenderer, "sequence_owner_did_not_suppress_playback");
    };
    startOther(otherId);
    secondInstance->editorRendererInterface->removeRegionSequence(secondInstance->editorRendererRef, sequence);
    expect(suppression.phase == 0 && mix(secondEditor, 128) == 0.0f, "sequence_removal_kept_suppression");
    expectAudible(*secondRenderer, "sequence_removal_did_not_restore_playback", true);
    secondInstance->editorRendererInterface->addRegionSequence(secondInstance->editorRendererRef, sequence);
    startOther(otherId);
    const auto beforeMove = stopThrough();
    hostDocumentController.beginEditing();
    sequenceProperties.orderIndex = 1;
    const auto destination = hostDocumentController.createRegionSequence(nullptr, &sequenceProperties);
    regionProperties.regionSequenceRef = destination;
    hostDocumentController.updatePlaybackRegionProperties(otherRef, &regionProperties);
    hostDocumentController.endEditing();
    expect(suppression.phase == 0 && stopThrough() == beforeMove && mix(secondEditor, 128) == 0.0f
               && request(other) == 0, "moving_region_out_of_sequence_kept_audition");
    expectAudible(*secondRenderer, "sequence_move_did_not_restore_playback", true);
    hostDocumentController.beginEditing();
    regionProperties.regionSequenceRef = sequence;
    hostDocumentController.updatePlaybackRegionProperties(otherRef, &regionProperties);
    hostDocumentController.destroyRegionSequence(destination);
    hostDocumentController.endEditing();
    startOther(otherId);

    // 归属判据必须是精确的“该 region 的 sequence 归此 renderer”，而不是“任何
    // 变更都撤销”：活动目标移到同一 renderer 拥有的另一条 sequence 仍归其所有，
    // 移回原 sequence、再摘掉已不包含该 region 的第二条 sequence，试听都不变。
    hostDocumentController.beginEditing();
    sequenceProperties.orderIndex = 2;
    const auto secondOwnedSequence = hostDocumentController.createRegionSequence(nullptr, &sequenceProperties);
    hostDocumentController.endEditing();
    if (!expect(secondOwnedSequence != nullptr, "second_owned_sequence_create_failed"))
        return false;
    secondInstance->editorRendererInterface->addRegionSequence(secondInstance->editorRendererRef,
                                                               secondOwnedSequence);
    const auto sequenceOwnershipGrant = PitchAccess::grant(secondEditor);
    if (!expect(sequenceOwnershipGrant != 0, "sequence_move_baseline_grant_missing"))
        return false;

    hostDocumentController.beginEditing();
    regionProperties.regionSequenceRef = secondOwnedSequence;
    hostDocumentController.updatePlaybackRegionProperties(otherRef, &regionProperties);
    hostDocumentController.endEditing();
    expect(PitchAccess::grant(secondEditor) == sequenceOwnershipGrant
               && suppression.suppressedRegion() == otherId && mix(secondEditor, 1) == 0.6f,
           "same_owner_sequence_move_revoked_audition");
    expectSilent(*secondRenderer, "same_owner_sequence_move_restored_dry_audio");

    hostDocumentController.beginEditing();
    regionProperties.regionSequenceRef = sequence;
    hostDocumentController.updatePlaybackRegionProperties(otherRef, &regionProperties);
    hostDocumentController.endEditing();
    expect(PitchAccess::grant(secondEditor) == sequenceOwnershipGrant
               && suppression.suppressedRegion() == otherId && mix(secondEditor, 1) == 0.6f,
           "same_owner_sequence_move_back_revoked_audition");

    secondInstance->editorRendererInterface->removeRegionSequence(secondInstance->editorRendererRef,
                                                                  secondOwnedSequence);
    expect(PitchAccess::grant(secondEditor) == sequenceOwnershipGrant
               && suppression.suppressedRegion() == otherId && mix(secondEditor, 1) == 0.6f,
           "uninvolved_sequence_removal_revoked_audition");
    expectSilent(*secondRenderer, "uninvolved_sequence_removal_restored_dry_audio");
    hostDocumentController.beginEditing();
    hostDocumentController.destroyRegionSequence(secondOwnedSequence);
    hostDocumentController.endEditing();

    // Re-create the document wrapper at exactly the same SDK address, without
    // depending on the allocator to recycle an object after host destruction.
    hostDocumentController.beginEditing();
    controller->willDestroyPlaybackRegion(other);
    expect(suppression.phase == 0 && mix(secondEditor, 128) == 0.0f, "wrapper_removal_left_a_tail");
    expectAudible(*secondRenderer, "old_plan_muted_after_wrapper_removal", true);
    controller->didUpdatePlaybackRegionProperties(other);
    hostDocumentController.endEditing();
    const auto rebuilt = controller->getPlaybackRegionProjectionsFor({other});
    if (!expect(rebuilt.size() == 1 && rebuilt.front().playbackRegion == other
                    && rebuilt.front().regionId > otherId, "same_address_reused_region_id"))
        return false;
    const auto rebuiltId = rebuilt.front().regionId;
    startOther(rebuiltId);
    audition.revokeRegion(otherId);
    expect(suppression.suppressedRegion() == rebuiltId && mix(secondEditor, 128) == 0.6f,
           "stale_region_revoke_cancelled_rebuilt_region");
    expectSilent(*secondRenderer, "rebuilt_region_not_suppressed_after_stale_revoke");

    const auto beforeDestroy = stopThrough();
    secondInstance->playbackRendererInterface->removePlaybackRegion(secondInstance->playbackRendererRef, otherRef);
    secondInstance->playbackRendererInterface->addPlaybackRegion(secondInstance->playbackRendererRef, playbackRegionRef);
    hostDocumentController.beginEditing();
    hostDocumentController.destroyPlaybackRegion(otherRef);
    hostDocumentController.endEditing();
    expect(suppression.phase == 0 && stopThrough() == beforeDestroy && mix(secondEditor, 512) == 0.0f,
           "region_destruction_left_audition_live");
    expectAudible(*secondRenderer, "region_destruction_left_surviving_placement_muted", true);
    secondInstance->editorRendererInterface->removeRegionSequence(secondInstance->editorRendererRef, sequence);

    std::thread firstRelease([&] { firstRenderer->releaseResources(); });
    std::thread secondRelease([&] { secondRenderer->releaseResources(); });
    firstRelease.join();
    secondRelease.join();

    std::thread firstRateChange([&] { prepare(*firstRenderer, switchedSampleRate); });
    firstRateChange.join();
    expectSilent(*firstRenderer, "renderer_rate_change_was_not_silent_before_update");

    // Both renderers prepare at their own rates before either pending plan is
    // projected: per-rate prepared views coexist and neither rate silences the other.
    std::thread secondReprepare([&] { prepare(*secondRenderer, initialSampleRate); });
    secondReprepare.join();
    firstRenderer->applyPendingSampleRateUpdate();
    expectAudible(*firstRenderer, "renderer_pcm_missing_after_rate_update", false);
    secondRenderer->applyPendingSampleRateUpdate();
    expectAudible(*secondRenderer, "second_renderer_pcm_missing_at_48k", true);
    expectAudible(*firstRenderer, "first_renderer_muted_by_other_renderer_prepare", false);

    // 44.1k dry is shared by (native identity, rate): switching back must reuse it.
    using RendererAccess = OpenTune::OpenTunePlaybackRendererTestAccess;
    const auto* switchedPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
    if (!expect(switchedPlan != nullptr && !switchedPlan->items.empty()
                    && switchedPlan->targetSampleRate == switchedSampleRate
                    && switchedPlan->sourceViewsPrepared
                    && switchedPlan->items.front()->source.preparedDry.sampleRate
                        == switchedSampleRate,
                "rate_plan_missing"))
        return false;
    const std::weak_ptr<const juce::AudioBuffer<float>> dry44 =
        switchedPlan->items.front()->source.preparedDry.buffer;
    prepare(*firstRenderer, initialSampleRate);
    expectAudible(*firstRenderer, "first_renderer_pcm_missing_at_48k", true);
    expectAudible(*secondRenderer, "second_renderer_muted_by_48k_prepare", true);

    std::thread secondRateChange([&] { prepare(*secondRenderer, switchedSampleRate); });
    secondRateChange.join();
    expectSilent(*secondRenderer, "second_renderer_rate_change_not_silent_before_update");
    secondRenderer->applyPendingSampleRateUpdate();
    expectAudible(*secondRenderer, "second_renderer_pcm_missing_after_rate_update", false);
    expectAudible(*firstRenderer, "first_renderer_muted_by_switched_second_renderer", true);

    prepare(*firstRenderer, switchedSampleRate);
    const auto* finalSwitchedPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
    expect(finalSwitchedPlan != nullptr && !finalSwitchedPlan->items.empty()
               && finalSwitchedPlan->sourceViewsPrepared
               && !dry44.expired()
               && finalSwitchedPlan->items.front()->source.preparedDry.buffer == dry44.lock(),
           "same_identity_rate_dry_not_reused");
    expectAudible(*firstRenderer, "message_thread_prepare_did_not_publish_ready_plan", false);

    // The SDK role set is the single topology source: a region remove drops it
    // from the published plan, a re-add restores it.
    const std::vector<juce::ARAPlaybackRegion*> postAddTopology{playbackRegion};
    const std::vector<juce::ARAPlaybackRegion*> postRemoveTopology;
    firstInstance->playbackRendererInterface->removePlaybackRegion(
        firstInstance->playbackRendererRef, playbackRegionRef);
    expect(OpenTune::OpenTunePlaybackRendererTestAccess::latestPlanMatches(
               *firstRenderer, switchedSampleRate, postRemoveTopology),
           "region_remove_did_not_drop_playback_region_topology");
    expectSilent(*firstRenderer, "removed_region_still_rendered");

    firstInstance->playbackRendererInterface->addPlaybackRegion(
        firstInstance->playbackRendererRef, playbackRegionRef);
    expect(OpenTune::OpenTunePlaybackRendererTestAccess::latestPlanMatches(
               *firstRenderer, switchedSampleRate, postAddTopology),
           "region_add_did_not_publish_playback_region_topology");
    expectAudible(*firstRenderer, "re_added_region_did_not_render", false);

    // Gate 1: without a publication the reader claims one version for every
    // block, so consecutive blocks render identical PCM.
    {
        juce::AudioBuffer<float> reference(1, blockSize);
        secondRenderer->processBlock(reference,
                                      juce::AudioProcessor::Realtime::yes,
                                      positionInfo);
        const bool referenceAudible =
            reference.getMagnitude(0, 0, reference.getNumSamples()) > 0.1f;
        bool stable = expect(referenceAudible, "unpublished_plan_was_not_renderable");
        for (int block = 0; block < 8; ++block)
        {
            juce::AudioBuffer<float> output(1, blockSize);
            secondRenderer->processBlock(output,
                                          juce::AudioProcessor::Realtime::yes,
                                          positionInfo);
            stable = expect(std::equal(reference.getReadPointer(0),
                                       reference.getReadPointer(0) + blockSize,
                                       output.getReadPointer(0)),
                            "block_without_publication_changed_pcm")
                && stable;
        }
        juce::ignoreUnused(stable);
    }

    // Gate 2: an old block holds one version; 16 publishes plus the document plan
    // arrive while it is held; the next block renders the final layout.
    expectAudible(*secondRenderer, "burst_gate_held_block_was_not_renderable", false);
    OpenTune::OpenTunePlaybackRendererTestAccess::publishPlanBurst(
        *secondRenderer, 16, switchedSampleRate);
    secondRenderer->refreshRenderPlanFromDocument();
    expectAudible(*secondRenderer, "burst_recycled_the_final_published_plan", false);
    expect(OpenTune::OpenTunePlaybackRendererTestAccess::latestPlanMatches(
               *secondRenderer, switchedSampleRate, postAddTopology),
           "burst_gate_final_layout_mismatch");

    secondRenderer->refreshRenderPlanFromDocument();
    OpenTune::OpenTunePlaybackRendererTestAccess::publishPlanBurst(
        *secondRenderer, 16, switchedSampleRate);
    expectSilent(*secondRenderer, "block_entry_claimed_a_stale_published_plan");
    secondRenderer->refreshRenderPlanFromDocument();

    // W4: an editing transaction publishes the final state once — the inner
    // change keeps the current plan version, the transaction end publishes.
    {
        const auto contentKey = controller->getPlaybackRegionProjectionsFor({playbackRegion})
                                    .front().contentKey;
        const auto* beforeTransaction =
            OpenTune::OpenTunePlaybackRendererTestAccess::claimPlanForBlock(*firstRenderer);
        hostDocumentController.beginEditing();
        controller->republishPlaybackSourceForModification(contentKey);
        expect(OpenTune::OpenTunePlaybackRendererTestAccess::claimPlanForBlock(*firstRenderer)
                   == beforeTransaction,
               "transaction_inner_change_published_a_plan");
        hostDocumentController.endEditing();
        expect(OpenTune::OpenTunePlaybackRendererTestAccess::claimPlanForBlock(*firstRenderer)
                   != beforeTransaction,
               "transaction_end_did_not_publish_a_plan");
    }

    // A2: content-only publication refreshes only the affected key's item in
    // place (regionId/placement/snapshot kept per key); presentation-only
    // changes keep the plan version; layout changes still rebuild fully.
    {
        const auto samePlacement = [](const OpenTune::PlaybackSampleGeometry::Placement& lhs,
                                      const OpenTune::PlaybackSampleGeometry::Placement& rhs) {
            return lhs.playbackRate == rhs.playbackRate
                && lhs.offsetSamples == rhs.offsetSamples
                && lhs.playbackBeginSample == rhs.playbackBeginSample
                && lhs.playbackEndSample == rhs.playbackEndSample;
        };
        ARA::ARAAudioModificationProperties incrementalModificationProperties {};
        incrementalModificationProperties.structSize = sizeof(incrementalModificationProperties);
        incrementalModificationProperties.persistentID = "modification-incremental-content";
        ARA::ARAPlaybackRegionProperties incrementalRegionProperties = regionProperties;
        incrementalRegionProperties.startInModificationTime = 0.0;
        incrementalRegionProperties.durationInModificationTime = 1.0;
        incrementalRegionProperties.startInPlaybackTime = 2.0;
        incrementalRegionProperties.durationInPlaybackTime = 1.0;
        ARA::ARAPlaybackRegionProperties afterRegionProperties = regionProperties;
        afterRegionProperties.startInModificationTime = 0.0;
        afterRegionProperties.durationInModificationTime = 1.0;
        afterRegionProperties.startInPlaybackTime = 4.0;
        afterRegionProperties.durationInPlaybackTime = 1.0;
        hostDocumentController.beginEditing();
        const auto incrementalModification = hostDocumentController.createAudioModification(
            audioSource, nullptr, &incrementalModificationProperties);
        const auto incrementalRegionRef = incrementalModification != nullptr
            ? hostDocumentController.createPlaybackRegion(
                incrementalModification, nullptr, &incrementalRegionProperties)
            : nullptr;
        const auto afterRegionRef = hostDocumentController.createPlaybackRegion(
            modification, nullptr, &afterRegionProperties);
        hostDocumentController.endEditing();
        if (!expect(incrementalModification != nullptr && incrementalRegionRef != nullptr
                        && afterRegionRef != nullptr,
                    "incremental_content_setup_failed"))
            return false;
        auto* incrementalRegion = ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(incrementalRegionRef);
        auto* afterRegion = ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(afterRegionRef);
        const auto afterProjection =
            controller->getPlaybackRegionProjectionsFor({afterRegion})[0];
        const auto afterId = afterProjection.regionId;
        const auto afterKey = afterProjection.contentKey;

        firstInstance->playbackRendererInterface->addPlaybackRegion(
            firstInstance->playbackRendererRef, incrementalRegionRef);
        firstInstance->playbackRendererInterface->addPlaybackRegion(
            firstInstance->playbackRendererRef, afterRegionRef);
        const auto* beforeReadPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
        const auto* beforeReadSecondPlan = RendererAccess::claimPlanForBlock(*secondRenderer);
        expect(beforeReadPlan != nullptr && beforeReadPlan->items.size() == 2
                   && beforeReadPlan->items[0]->regionId == firstId
                   && beforeReadPlan->items[1]->regionId == afterId,
               "incremental_content_pre_read_plan_mismatch");
        if (!expect(controller->requestReadAudioForPlaybackRegion(incrementalRegion) == 1,
                    "incremental_content_read_failed"))
            return false;
        OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(*controller);
        const auto projections = controller->getPlaybackRegionProjectionsFor({playbackRegion, incrementalRegion});
        if (!expect(projections.size() == 2
                        && projections.front().contentKey != projections.back().contentKey,
                    "incremental_content_key_setup_failed"))
            return false;
        const auto baseKey = projections.front().contentKey;
        const auto incrementalKey = projections.back().contentKey;
        const auto incrementalId = projections.back().regionId;
        const auto keyProjections = controller->getPlaybackRegionProjectionsForContentKey(incrementalKey);
        expect(keyProjections.size() == 1 && keyProjections.front().regionId == incrementalId
                   && keyProjections.front().contentKey == incrementalKey,
               "content_key_region_lookup_mismatch");

        const auto* beforePlan = RendererAccess::claimPlanForBlock(*firstRenderer);
        const auto* beforeSecondPlan = RendererAccess::claimPlanForBlock(*secondRenderer);
        if (!expect(beforePlan != nullptr && beforeSecondPlan != nullptr
                        && beforePlan != beforeReadPlan
                        && beforeSecondPlan == beforeReadSecondPlan
                        && beforePlan->items.size() == 3
                        && beforePlan->items[0]->regionId == firstId
                        && beforePlan->items[1]->regionId == incrementalId
                        && beforePlan->items[2]->regionId == afterId
                        && beforePlan->items[0]->source.contentKey == baseKey
                        && beforePlan->items[1]->source.contentKey == incrementalKey
                        && beforePlan->items[2]->source.contentKey == afterKey
                        && beforePlan->targetSampleRate == switchedSampleRate
                        && beforeSecondPlan->items.size() == 1
                        && beforeSecondPlan->items[0]->regionId == firstId,
                    "incremental_content_initial_plan_mismatch"))
            return false;
        const auto beforeBaseHandle = beforePlan->items[0];
        const auto beforeIncrementalHandle = beforePlan->items[1];
        const auto beforeAfterHandle = beforePlan->items[2];
        const bool beforeSourceViewsPrepared = beforePlan->sourceViewsPrepared;
        const auto beforeBaseItem = *beforeBaseHandle;
        const auto beforeIncrementalItem = *beforeIncrementalHandle;
        const auto beforeAfterItem = *beforeAfterHandle;

        controller->applyContentToModification(incrementalKey, std::vector<OpenTune::Note>{}, nullptr);
        controller->republishPlaybackSourceForModification(incrementalKey);
        const auto* afterPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
        if (!expect(afterPlan != nullptr && afterPlan != beforePlan
                        && afterPlan->items.size() == 3
                        && afterPlan->items[0]->regionId == firstId
                        && afterPlan->items[1]->regionId == incrementalId
                        && afterPlan->items[2]->regionId == afterId,
                    "content_change_did_not_refresh_incremental_plan"))
            return false;
        expect(RendererAccess::claimPlanForBlock(*secondRenderer) == beforeSecondPlan,
               "content_change_rebuilt_unaffected_renderer_plan");
        expect(afterPlan->items[0]->source.contentSnapshot == beforeBaseItem.source.contentSnapshot
                   && samePlacement(afterPlan->items[0]->placement, beforeBaseItem.placement)
                   && afterPlan->items[0]->startInPlaybackTime == beforeBaseItem.startInPlaybackTime
                   && afterPlan->items[0]->endInPlaybackTime == beforeBaseItem.endInPlaybackTime
                   && afterPlan->items[0]->startInModificationTime == beforeBaseItem.startInModificationTime
                   && afterPlan->items[0]->endInModificationTime == beforeBaseItem.endInModificationTime
                   && afterPlan->items[1]->source.contentSnapshot != nullptr
                   && afterPlan->items[1]->source.contentSnapshot != beforeIncrementalItem.source.contentSnapshot
                   && afterPlan->items[1]->source.contentSnapshot->contentRevision
                        > beforeIncrementalItem.source.contentSnapshot->contentRevision
                   && samePlacement(afterPlan->items[1]->placement, beforeIncrementalItem.placement)
                   && afterPlan->items[1]->startInPlaybackTime == beforeIncrementalItem.startInPlaybackTime
                   && afterPlan->items[1]->endInPlaybackTime == beforeIncrementalItem.endInPlaybackTime
                   && afterPlan->items[2]->source.contentSnapshot == beforeAfterItem.source.contentSnapshot
                   && samePlacement(afterPlan->items[2]->placement, beforeAfterItem.placement),
               "content_change_item_update_mismatch");
        expect(afterPlan->items[0].get() == beforeBaseHandle.get()
                   && afterPlan->items[1].get() != beforeIncrementalHandle.get()
                   && afterPlan->items[2].get() == beforeAfterHandle.get(),
               "content_change_item_handle_reuse_mismatch");
        expect(std::is_sorted(afterPlan->items.begin(), afterPlan->items.end(),
                              [](const auto& lhs, const auto& rhs) {
                                  return legacyRenderItemBefore(*lhs, *rhs);
                              }),
               "incremental_content_plan_not_ordered");
        expect(legacyRenderPlanMatches(*afterPlan),
               "incremental_content_plan_oracle_mismatch");
        expect(afterPlan->sourceViewsPrepared == beforeSourceViewsPrepared,
               "incremental_content_source_view_readiness_changed");

        positionInfo.setTimeInSamples(0);
        expectAudible(*firstRenderer, "incremental_content_base_item_lost_pcm", false);
        positionInfo.setTimeInSamples(2 * static_cast<int64_t>(switchedSampleRate));
        expectAudible(*firstRenderer, "incremental_content_refreshed_item_missing_pcm", false);
        positionInfo.setTimeInSamples(0);

        const auto* beforePresentationPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
        controller->didUpdateRegionSequenceProperties(nullptr);
        controller->applyOriginalF0StateToModification(incrementalKey, OpenTune::OriginalF0State::Extracting);
        expect(RendererAccess::claimPlanForBlock(*firstRenderer) == beforePresentationPlan,
               "presentation_only_change_replaced_plan");

        firstInstance->playbackRendererInterface->removePlaybackRegion(
            firstInstance->playbackRendererRef, incrementalRegionRef);
        hostDocumentController.beginEditing();
        hostDocumentController.destroyPlaybackRegion(incrementalRegionRef);
        hostDocumentController.destroyAudioModification(incrementalModification);
        hostDocumentController.endEditing();
        const auto* afterRemovalPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
        expect(afterRemovalPlan != nullptr && afterRemovalPlan->items.size() == 2
                   && afterRemovalPlan->items[0]->regionId == firstId
                   && afterRemovalPlan->items[1]->regionId == afterId
                   && controller->getPlaybackRegionProjectionsForContentKey(incrementalKey).empty()
                   && controller->getPlaybackRegionProjectionsFor({playbackRegion}).size() == 1,
               "layout_change_did_not_rebuild_full_plan");

        firstInstance->playbackRendererInterface->removePlaybackRegion(
            firstInstance->playbackRendererRef, afterRegionRef);
        hostDocumentController.beginEditing();
        hostDocumentController.destroyPlaybackRegion(afterRegionRef);
        hostDocumentController.endEditing();
    }

    // A2 slice chain: refreshing a key rebuilds its slice item and recomputes
    // the chain successor through the shared index; the successor placement
    // still matches the legacy oracle and its handle is reused when unchanged.
    {
        ARA::ARAAudioModificationProperties chainAProperties {};
        chainAProperties.structSize = sizeof(chainAProperties);
        chainAProperties.persistentID = "modification-chain-a";
        auto chainBProperties = chainAProperties;
        chainBProperties.persistentID = "modification-chain-b";
        ARA::ARAPlaybackRegionProperties chainARegionProperties = regionProperties;
        chainARegionProperties.startInModificationTime = 0.0;
        chainARegionProperties.durationInModificationTime = 0.5;
        chainARegionProperties.startInPlaybackTime = 6.0;
        chainARegionProperties.durationInPlaybackTime = 0.5;
        ARA::ARAPlaybackRegionProperties chainBRegionProperties = regionProperties;
        chainBRegionProperties.startInModificationTime = 0.5;
        chainBRegionProperties.durationInModificationTime = 0.5;
        chainBRegionProperties.startInPlaybackTime = 6.5;
        chainBRegionProperties.durationInPlaybackTime = 0.5;

        hostDocumentController.beginEditing();
        const auto chainAModification = hostDocumentController.createAudioModification(
            audioSource, nullptr, &chainAProperties);
        const auto chainARegionRef = chainAModification != nullptr
            ? hostDocumentController.createPlaybackRegion(
                chainAModification, nullptr, &chainARegionProperties)
            : nullptr;
        hostDocumentController.endEditing();
        if (!expect(chainAModification != nullptr && chainARegionRef != nullptr,
                    "slice_chain_setup_a_failed"))
            return false;
        auto* chainARegion = ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(chainARegionRef);
        firstInstance->playbackRendererInterface->addPlaybackRegion(
            firstInstance->playbackRendererRef, chainARegionRef);
        if (!expect(controller->requestReadAudioForPlaybackRegion(chainARegion) == 1,
                    "slice_chain_read_a_failed"))
            return false;
        OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(*controller);

        hostDocumentController.beginEditing();
        const auto chainBModification = hostDocumentController.createAudioModification(
            audioSource, nullptr, &chainBProperties);
        const auto chainBRegionRef = chainBModification != nullptr
            ? hostDocumentController.createPlaybackRegion(
                chainBModification, nullptr, &chainBRegionProperties)
            : nullptr;
        hostDocumentController.endEditing();
        if (!expect(chainBModification != nullptr && chainBRegionRef != nullptr,
                    "slice_chain_setup_b_failed"))
            return false;
        auto* chainBRegion = ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(chainBRegionRef);
        firstInstance->playbackRendererInterface->addPlaybackRegion(
            firstInstance->playbackRendererRef, chainBRegionRef);
        if (!expect(controller->requestReadAudioForPlaybackRegion(chainBRegion) == 1,
                    "slice_chain_read_b_failed"))
            return false;
        OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(*controller);

        const auto chainAKey =
            controller->getPlaybackRegionProjectionsFor({chainARegion})[0].contentKey;
        const auto chainBKey =
            controller->getPlaybackRegionProjectionsFor({chainBRegion})[0].contentKey;
        const auto chainAId =
            controller->getPlaybackRegionProjectionsFor({chainARegion})[0].regionId;
        const auto chainBId =
            controller->getPlaybackRegionProjectionsFor({chainBRegion})[0].regionId;
        expect(chainAKey != chainBKey, "slice_chain_keys_not_independent");

        const auto* beforeChainPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
        if (!expect(beforeChainPlan != nullptr && beforeChainPlan->items.size() == 3
                        && beforeChainPlan->items[0]->regionId == firstId
                        && beforeChainPlan->items[1]->regionId == chainAId
                        && beforeChainPlan->items[2]->regionId == chainBId
                        && legacyRenderPlanMatches(*beforeChainPlan),
                    "slice_chain_initial_plan_mismatch"))
            return false;
        const auto beforeChainAHandle = beforeChainPlan->items[1];
        const auto beforeChainBHandle = beforeChainPlan->items[2];
        const auto beforeChainBItem = *beforeChainBHandle;
        const bool beforeChainPlacementMatches = beforeChainBItem.placement.offsetSamples
            == beforeChainAHandle->placement.offsetSamples;
        expect(beforeChainPlacementMatches, "slice_chain_successor_not_contiguous");

        controller->applyContentToModification(chainAKey, std::vector<OpenTune::Note>{}, nullptr);
        controller->republishPlaybackSourceForModification(chainAKey);
        const auto* afterChainPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
        if (!expect(afterChainPlan != nullptr && afterChainPlan->items.size() == 3
                        && afterChainPlan->items[0]->regionId == firstId
                        && afterChainPlan->items[1]->regionId == chainAId
                        && afterChainPlan->items[2]->regionId == chainBId,
                    "slice_chain_refresh_changed_topology"))
            return false;
        expect(afterChainPlan->items[1].get() != beforeChainAHandle.get(),
               "slice_chain_affected_handle_not_rebuilt");
        expect(afterChainPlan->items[2].get() == beforeChainBHandle.get(),
               "slice_chain_successor_handle_not_reused");
        expect(afterChainPlan->items[2]->placement.offsetSamples
                   == afterChainPlan->items[1]->placement.offsetSamples,
               "slice_chain_successor_placement_mismatch");
        expect(legacyRenderItemFieldsEqual(*afterChainPlan->items[2], beforeChainBItem)
                   && legacyRenderPlanMatches(*afterChainPlan),
               "slice_chain_successor_oracle_mismatch");

        firstInstance->playbackRendererInterface->removePlaybackRegion(
            firstInstance->playbackRendererRef, chainARegionRef);
        firstInstance->playbackRendererInterface->removePlaybackRegion(
            firstInstance->playbackRendererRef, chainBRegionRef);
        hostDocumentController.beginEditing();
        hostDocumentController.destroyPlaybackRegion(chainARegionRef);
        hostDocumentController.destroyPlaybackRegion(chainBRegionRef);
        hostDocumentController.destroyAudioModification(chainAModification);
        hostDocumentController.destroyAudioModification(chainBModification);
        hostDocumentController.endEditing();
    }

    // W4 + N6, message-thread signals: a listener that unsubscribes inside its
    // callback gets no further signal while the other subscriber keeps
    // receiving them, a same-generation completion lands once, and a real
    // failure arrives as its own signal.
    {
        const OpenTune::ContentKey unsubscribeKey{OpenTune::DomainKind::ARAAudioModification, 9101, 0};
        const OpenTune::ContentKey dedupKey{OpenTune::DomainKind::ARAAudioModification, 9103, 0};
        using RenderSignal = OpenTune::OpenTuneDocumentController::RenderSignal;
        int selfCalls = 0;
        int otherCalls = 0;
        int completedCalls = 0;
        int failureCalls = 0;
        int workCalls = 0;
        OpenTune::OpenTuneDocumentController::RenderTerminalSubscription selfSubscription = 0;
        selfSubscription = controller->subscribeRenderTerminalCallback(
            [&](OpenTune::ContentKey, RenderSignal) {
                ++selfCalls;
                controller->unsubscribeRenderTerminalCallback(selfSubscription);
            });
        const auto otherSubscription = controller->subscribeRenderTerminalCallback(
            [&](OpenTune::ContentKey, RenderSignal) { ++otherCalls; });
        const auto dedupSubscription = controller->subscribeRenderTerminalCallback(
            [&](OpenTune::ContentKey delivered, RenderSignal signal) {
                if (delivered != dedupKey)
                    return;
                if (signal == RenderSignal::Completed)
                    ++completedCalls;
                else if (signal == RenderSignal::Failed)
                    ++failureCalls;
                else
                    ++workCalls;
            });

        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, unsubscribeKey, RenderSignal::Failed);
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, unsubscribeKey, RenderSignal::Failed);
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, dedupKey, RenderSignal::WorkChanged);
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, dedupKey, RenderSignal::Completed, 7);
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, dedupKey, RenderSignal::Completed, 7);
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, dedupKey, RenderSignal::Failed);

        expect(selfCalls == 1 && otherCalls == 5,
               "signal_dispatch_kept_a_self_unsubscribed_listener");
        expect(completedCalls == 1 && failureCalls == 1 && workCalls == 1,
               "render_signal_work_state_or_deduplication_broken");
        controller->unsubscribeRenderTerminalCallback(otherSubscription);
        controller->unsubscribeRenderTerminalCallback(dedupSubscription);
    }

    // REAPER splits roles across instances: the editor view (playback + view roles)
    // publishes the piano-key source, and the separate editor-renderer instance mixes
    // it while the transport is paused.
    {
        auto& route = *controller->getAuditionRoute();
        auto viewProcessor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        auto editorProcessor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        const auto allRoles = static_cast<ARA::ARAPlugInInstanceRoleFlags>(
            ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole);
        const auto viewRoles = static_cast<ARA::ARAPlugInInstanceRoleFlags>(
            ARA::kARAPlaybackRendererRole | ARA::kARAEditorViewRole);
        const auto editorRoles =
            static_cast<ARA::ARAPlugInInstanceRoleFlags>(ARA::kARAEditorRendererRole);
        viewProcessor->setRateAndBufferSizeDetails(initialSampleRate, blockSize);
        editorProcessor->setRateAndBufferSizeDetails(initialSampleRate, blockSize);
        // A role that is unknown is created as well (ARAPlug.cpp:2758-2764), so the
        // unassigned role must be declared known.
        const auto* viewBound = viewProcessor->bindToARA(documentControllerRef, allRoles, viewRoles);
        const auto* editorBound =
            editorProcessor->bindToARA(documentControllerRef, allRoles, editorRoles);
        if (expect(viewBound != nullptr && editorBound != nullptr
                       && viewProcessor->isEditorView() && !viewProcessor->isEditorRenderer()
                       && editorProcessor->isEditorRenderer() && !editorProcessor->isEditorView(),
                   "piano_role_split_binding_failed"))
        {
            expect(route.pianoKeyAudition.load(std::memory_order_acquire)
                       == &viewProcessor->getPianoKeyAudition(),
                   "view_instance_did_not_publish_piano_key_source");
            expect(&viewProcessor->getPianoKeyAudition() != &editorProcessor->getPianoKeyAudition(),
                   "role_split_instances_unexpectedly_share_piano_engine");
            viewProcessor->prepareToPlay(initialSampleRate, blockSize);
            editorProcessor->prepareToPlay(initialSampleRate, blockSize);

            juce::MidiBuffer midi;
            viewProcessor->getPianoKeyAudition().noteOn(60);
            float peak = 0.0f;
            for (int block = 0; block < 20 && peak <= 0.1f; ++block)
            {
                juce::AudioBuffer<float> editorOut(1, blockSize);
                editorOut.clear();
                editorProcessor->processBlock(editorOut, midi);
                peak = juce::jmax(peak, editorOut.getMagnitude(0, 0, blockSize));
            }
            expect(peak > 0.1f, "paused_piano_key_audition_not_mixed_by_editor_renderer");
            expect(route.keyboardMixer.load(std::memory_order_acquire)
                       == static_cast<juce::ARAEditorRenderer*>(editorProcessor->getEditorRenderer()),
                   "editor_instance_did_not_claim_the_piano_mix");

            // The view instance is a playback renderer too; it must not advance the
            // shared piano source a second time.
            juce::AudioBuffer<float> viewOut(1, blockSize);
            viewOut.clear();
            viewProcessor->processBlock(viewOut, midi);
            expect(viewOut.getMagnitude(0, 0, blockSize) == 0.0f,
                   "view_instance_mixed_the_shared_piano_source");
        }
        viewProcessor.reset();
        expect(route.pianoKeyAudition.load(std::memory_order_acquire) == nullptr,
               "view_teardown_kept_the_piano_source_published");
        editorProcessor.reset();
        expect(route.keyboardMixer.load(std::memory_order_acquire) == nullptr,
               "piano_mixer_claim_survived_editor_instance_teardown");
    }

    // Unbound (non-ARA) routing: the local piano engine still mixes into processBlock.
    {
        auto processor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        processor->setRateAndBufferSizeDetails(initialSampleRate, 8192);
        processor->prepareToPlay(initialSampleRate, 8192);
        juce::MidiBuffer midi;
        processor->getPianoKeyAudition().noteOn(60);
        juce::AudioBuffer<float> output(1, 8192);
        output.clear();
        processor->processBlock(output, midi);
        expect(output.getMagnitude(0, 0, 8192) > 0.1f,
               "unbound_processor_did_not_mix_local_piano_audition");
    }

    // Keyboard audition output-rate ownership: before any mixer claim all
    // prepared editor renderers must agree; a claimed mixer alone owns the rate.
    {
        auto& route = *controller->getAuditionRoute();
        expect(route.keyboardMixer.load(std::memory_order_acquire) == nullptr,
               "keyboard_mixer_claimed_before_any_audio");
        firstEditor.releaseResources();
        secondEditor.releaseResources();
        expect(controller->getKeyboardAuditionSampleRate() == 0.0
                   && firstProcessor->getKeyboardAuditionSampleRate() == 0.0
                   && secondProcessor->getKeyboardAuditionSampleRate() == 0.0,
               "keyboard_rate_without_prepared_editor_was_not_zero");

        prepare(firstEditor, initialSampleRate);
        expect(controller->getKeyboardAuditionSampleRate() == initialSampleRate
                   && firstProcessor->getKeyboardAuditionSampleRate() == initialSampleRate
                   && secondProcessor->getKeyboardAuditionSampleRate() == initialSampleRate,
               "keyboard_rate_without_mixer_ignored_single_prepared_editor");

        prepare(secondEditor, initialSampleRate);
        expect(controller->getKeyboardAuditionSampleRate() == initialSampleRate
                   && firstProcessor->getKeyboardAuditionSampleRate() == initialSampleRate,
               "keyboard_rate_without_mixer_ignored_agreed_editors");

        prepare(secondEditor, switchedSampleRate);
        expect(controller->getKeyboardAuditionSampleRate() == 0.0
                   && firstProcessor->getKeyboardAuditionSampleRate() == 0.0
                   && secondProcessor->getKeyboardAuditionSampleRate() == 0.0,
               "keyboard_rate_without_mixer_predicted_conflicting_rates");
    }

    // A view-only instance borrows the keyboard audition route.
    {
        auto viewProcessor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        const auto allRoles = static_cast<ARA::ARAPlugInInstanceRoleFlags>(
            ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole);
        const auto editorViewRole =
            static_cast<ARA::ARAPlugInInstanceRoleFlags>(ARA::kARAEditorViewRole);
        const auto* viewInstance = viewProcessor->bindToARA(documentControllerRef,
                                                            allRoles, editorViewRole);
        auto* viewRoute = controller->getAuditionRoute();
        if (expect(viewInstance != nullptr && viewProcessor->isEditorView()
                       && !viewProcessor->isEditorRenderer(),
                   "view_only_instance_binding_failed"))
            expect(OpenTune::PluginProcessorARALifecycleTestAccess::auditionRoute(*viewProcessor)
                       == viewRoute,
                   "view_only_instance_did_not_borrow_the_audition_route");
        expect(viewRoute->keyboardAudition.load(std::memory_order_acquire) != nullptr,
               "view_only_keyboard_source_not_published");
        expect(viewProcessor->getSampleRate() == 0.0,
               "view_only_processor_unexpectedly_prepared");
        expect(viewProcessor->getKeyboardAuditionSampleRate() == 0.0,
               "view_only_keyboard_rate_predicted_ambiguous_rate");

        // Real audio-thread ownership claim: the second editor renderer claims
        // keyboardMixer first while both renderers are prepared at different
        // rates; only then does the view resolve the claimed mixer's rate.
        {
            juce::AudioBuffer<float> scratch(1, 64);
            scratch.clear();
            OpenTune::PluginProcessorARALifecycleTestAccess::mixDocumentAuditions(
                *secondProcessor, scratch, switchedSampleRate);
        }
        expect(viewRoute->keyboardMixer.load(std::memory_order_acquire)
                   == static_cast<juce::ARAEditorRenderer*>(&secondEditor),
               "second_audio_mixer_did_not_claim_keyboard_mix");
        expect(viewProcessor->getKeyboardAuditionSampleRate() == switchedSampleRate
                   && controller->getKeyboardAuditionSampleRate() == switchedSampleRate,
               "view_only_keyboard_rate_ignored_claimed_second_mixer");
        secondEditor.releaseResources();
        expect(viewProcessor->getKeyboardAuditionSampleRate() == 0.0
                   && controller->getKeyboardAuditionSampleRate() == 0.0,
               "keyboard_rate_fell_back_from_unprepared_mixer");
        prepare(secondEditor, switchedSampleRate);
        expect(viewProcessor->getKeyboardAuditionSampleRate() == switchedSampleRate
                   && controller->getKeyboardAuditionSampleRate() == switchedSampleRate,
               "keyboard_rate_not_restored_after_mixer_reprepare");

        // 渲染工作态订阅：每个信号都置 RenderWork 脏位（不依赖预听 sink），
        // 仅 Completed/Failed 按既有 (key, completed) 契约转发给预听。
        using RenderSignal = OpenTune::OpenTuneDocumentController::RenderSignal;
        const OpenTune::ContentKey viewKey{OpenTune::DomainKind::ARAAudioModification, 9301, 0};
        const auto renderWorkBit = static_cast<std::uint32_t>(
            OpenTune::OpenTuneAudioProcessor::EditorDiscrete::RenderWork);
        viewProcessor->consumeEditorDiscreteDirty();
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, viewKey, RenderSignal::WorkChanged);
        expect((viewProcessor->consumeEditorDiscreteDirty() & renderWorkBit) != 0,
               "render_work_signal_without_terminal_sink_did_not_mark_dirty");

        int terminalCalls = 0;
        bool terminalCompleted = true;
        OpenTune::ContentKey terminalKey{};
        viewProcessor->setRenderTerminalCallback(
            [&](OpenTune::ContentKey key, bool completed) {
                ++terminalCalls;
                terminalCompleted = completed;
                terminalKey = key;
            });
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, viewKey, RenderSignal::WorkChanged);
        expect((viewProcessor->consumeEditorDiscreteDirty() & renderWorkBit) != 0,
               "render_work_signal_did_not_mark_dirty_with_a_terminal_sink");
        expect(terminalCalls == 0, "render_work_signal_was_forwarded_as_a_terminal");

        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, viewKey, RenderSignal::Completed, 3);
        expect(terminalCalls == 1 && terminalCompleted && terminalKey == viewKey,
               "render_completion_was_not_forwarded_to_the_terminal_sink");
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, viewKey, RenderSignal::Failed);
        expect(terminalCalls == 2 && !terminalCompleted,
               "render_failure_was_not_forwarded_to_the_terminal_sink");

        viewProcessor.reset();
        expect(viewRoute->keyboardAudition.load(std::memory_order_acquire) == nullptr,
               "view_only_teardown_kept_the_keyboard_source_published");
    }

    const auto lastSession = startFirst();
    firstInstance->playbackRendererInterface->removePlaybackRegion(
        firstInstance->playbackRendererRef, playbackRegionRef);
    secondInstance->playbackRendererInterface->removePlaybackRegion(
        secondInstance->playbackRendererRef, playbackRegionRef);
    secondProcessor.reset();
    expect(suppression.suppressedRegion() == firstId, "inactive_renderer_destroyed_active_suppression");
    firstProcessor.reset();
    expect(!suppression.suppressedRegion()
               && OpenTune::OpenTuneDocumentControllerTestAccess::auditionDetached(*controller),
           "active_renderer_destruction_left_a_dangling_session");
    controller->stopNotePitchAudition(lastSession);
    expect(controller->getPlaybackRegionProjectionsFor({playbackRegion}).size() == 1,
           "document_lost_region_after_instance_destruction");
    return passed;
}

bool runUndispatchedCompletionRegression()
{
    int dispatched = 0;
    int discarded = 0;
    {
        juce::ScopedJuceInitialiser_GUI juceInitialiser;
        if (!check(OpenTune::ProcessRenderRuntime::postAsyncCallback([&](bool ran) {
                if (ran)
                    ++dispatched;
                else
                    ++discarded;
            }), "undispatched_completion_post_failed"))
            return false;
    }
    return check(dispatched == 0 && discarded == 1,
                 "undispatched_completion_not_released_once");
}

// 渲染工作态信号的真实完成路径：processDocumentRenderJob 的 chunk 结算在消息
// 线程直接发布——每次结算一次 WorkChanged，canonical settled 时同一次投递再发
// Completed；失败只发 Failed。快照是可确定性发布 Raw 音频的边界身份快照，不依赖
// 推理后端；提交门用真实 submitRenderRequest 验证“仅状态变化才上报”。
bool runRenderWorkSignalRegression(OpenTune::OpenTuneDocumentController& controller)
{
    using RenderSignal = OpenTune::OpenTuneDocumentController::RenderSignal;
    bool passed = true;
    const auto expect = [&passed](bool condition, const char* name)
    {
        passed = check(condition, name) && passed;
        return condition;
    };

    const int64_t hopSize = OpenTune::RenderChunkPlanner::kRenderHopSize;
    const double sampleRate = OpenTune::RenderCache::kSampleRate;

    // 边界身份快照：F0 与 Note 逐跳覆盖全内容 → 决策走 Raw，不需要推理后端。
    const auto makeSnapshot = [](int64_t contentSamples, uint64_t contentRevision)
    {
        const auto hops = static_cast<size_t>(contentSamples
            / OpenTune::RenderChunkPlanner::kRenderHopSize);
        auto snapshot = std::make_shared<OpenTune::EditableContentSnapshot>();
        snapshot->contentRevision = contentRevision;
        snapshot->timeGrid = OpenTune::TimeGridSnapshot::makeIdentity(1.0);
        snapshot->pitchCurve = std::make_shared<const OpenTune::PitchCurveSnapshot>(
            std::vector<float>(hops, 220.0f), std::vector<float>(hops, 1.0f),
            std::vector<OpenTune::PitchCorrectionSegment>{},
            OpenTune::RenderChunkPlanner::kRenderHopSize,
            OpenTune::RenderCache::kSampleRate);
        for (size_t hop = 0; hop < hops; ++hop)
        {
            OpenTune::Note note;
            note.startTime = static_cast<double>(hop * OpenTune::RenderChunkPlanner::kRenderHopSize)
                / OpenTune::RenderCache::kSampleRate;
            note.endTime = static_cast<double>((hop + 1) * OpenTune::RenderChunkPlanner::kRenderHopSize)
                / OpenTune::RenderCache::kSampleRate;
            note.pitch = 220.0f;
            note.originalPitch = 220.0f;
            snapshot->notes.push_back(note);
        }
        return snapshot;
    };

    const auto makeJob = [](const OpenTune::ContentKey& key,
                            const std::shared_ptr<OpenTune::RenderCache>& cache,
                            std::shared_ptr<const OpenTune::EditableContentSnapshot> snapshot,
                            std::shared_ptr<const juce::AudioBuffer<float>> audio,
                            const OpenTune::RenderCache::PendingJob& chunk)
    {
        OpenTune::RenderJob job;
        job.kind = OpenTune::RenderJob::Kind::Stage1Render;
        job.contentKey = key;
        job.renderCache = cache;
        job.contentSnapshot = std::move(snapshot);
        job.contentRevision = job.contentSnapshot->contentRevision;
        job.audioBuffer = std::move(audio);
        job.audioSampleRate = OpenTune::RenderCache::kSampleRate;
        job.startSample = chunk.startSample;
        job.endSampleExclusive = chunk.endSampleExclusive;
        job.targetRevision = chunk.targetRevision;
        return job;
    };

    const OpenTune::ContentKey settledKey{OpenTune::DomainKind::ARAAudioModification, 9201, 0};
    const OpenTune::ContentKey failedKey{OpenTune::DomainKind::ARAAudioModification, 9202, 0};
    std::vector<std::pair<OpenTune::ContentKey, RenderSignal>> signals;
    const auto subscription = controller.subscribeRenderTerminalCallback(
        [&signals](OpenTune::ContentKey key, RenderSignal signal)
        {
            signals.emplace_back(key, signal);
        });
    const auto signalsFor = [&signals](const OpenTune::ContentKey& key)
    {
        std::vector<RenderSignal> out;
        for (const auto& entry : signals)
            if (entry.first == key)
                out.push_back(entry.second);
        return out;
    };

    auto service = std::make_shared<OpenTune::ContentRenderService>();

    // 两跳批次 + 一次失败：两次独立结算各发一次 WorkChanged，canonical settled
    // 追加 Completed（同代际只到一次），失败只发 Failed。三次投递在同一个泵里送达：
    // JUCE 的 stopDispatchLoop 每个 MessageManager 只能用一次（此后 post 一律失败），
    // 所以本进程把所有投递排好队再泵一次。
    std::shared_ptr<OpenTune::RenderCache> settledCache;
    {
        const int64_t contentSamples = hopSize * 2;
        settledCache = service->getOrCreateRenderCache(settledKey);
        const auto snapshot = makeSnapshot(contentSamples, 1);
        const auto reconcile = settledCache->reconcileFullPlanAndRequest(
            {{0, hopSize}, {hopSize, contentSamples}},
            {{0, contentSamples}}, snapshot->contentRevision);
        const auto pending = settledCache->getPendingJobs();
        if (expect(reconcile.stateChanged && pending.size() == 2,
                   "render_signal_setup_failed"))
        {
            auto audio = std::make_shared<juce::AudioBuffer<float>>(
                1, static_cast<int>(contentSamples));
            audio->clear();
            for (const auto& chunk : pending)
            {
                if (!expect(settledCache->claimPendingJob(chunk), "render_signal_claim_failed"))
                    break;
                auto job = makeJob(settledKey, settledCache, snapshot, audio, chunk);
                OpenTune::OpenTuneDocumentControllerTestAccess::processDocumentRenderJob(
                    service, job, controller);
            }
        }
    }

    // 失败：claim 声明的范围超出音频 → 只有 Failed，没有 WorkChanged。
    {
        auto cache = service->getOrCreateRenderCache(failedKey);
        const auto snapshot = makeSnapshot(hopSize, 1);
        cache->reconcileFullPlanAndRequest({{0, hopSize}}, {{0, hopSize}},
                                           snapshot->contentRevision);
        const auto pending = cache->getPendingJobs();
        if (expect(pending.size() == 1, "render_failure_setup_failed"))
        {
            // 应用级失败对话框在本用例被预先认领：只观察 Failed 信号，不弹窗。
            cache->markFailureNotificationForContentRevision(snapshot->contentRevision);
            expect(cache->claimPendingJob(pending.front()), "render_failure_claim_failed");
            auto shortAudio = std::make_shared<juce::AudioBuffer<float>>(1, 500);
            shortAudio->clear();
            auto job = makeJob(failedKey, cache, snapshot, shortAudio, pending.front());
            OpenTune::OpenTuneDocumentControllerTestAccess::processDocumentRenderJob(
                service, job, controller);
        }
    }

    // 订阅者在自己的 WorkChanged 回调里推进缓存代际：结算回调必须在派发之前取
    // 快照，否则 Completed 会被新一代的未结算状态吞掉（旧顺序下为 0 次 Completed）。
    const OpenTune::ContentKey advanceKey{OpenTune::DomainKind::ARAAudioModification, 9204, 0};
    std::shared_ptr<OpenTune::RenderCache> advanceCache;
    bool advanceDone = false;
    {
        advanceCache = service->getOrCreateRenderCache(advanceKey);
        const auto snapshot = makeSnapshot(hopSize, 1);
        advanceCache->reconcileFullPlanAndRequest({{0, hopSize}}, {{0, hopSize}},
                                                  snapshot->contentRevision);
        const auto pending = advanceCache->getPendingJobs();
        if (expect(pending.size() == 1, "render_advance_setup_failed"))
        {
            expect(advanceCache->claimPendingJob(pending.front()), "render_advance_claim_failed");
            auto audio = std::make_shared<juce::AudioBuffer<float>>(1, static_cast<int>(hopSize));
            audio->clear();
            auto job = makeJob(advanceKey, advanceCache, snapshot, audio, pending.front());
            OpenTune::OpenTuneDocumentControllerTestAccess::processDocumentRenderJob(
                service, job, controller);
        }
    }
    const auto advanceSubscription = controller.subscribeRenderTerminalCallback(
        [&advanceCache, &advanceKey, &advanceDone, hopSize](OpenTune::ContentKey key,
                                                            RenderSignal signal)
        {
            if (advanceDone || key != advanceKey || signal != RenderSignal::WorkChanged)
                return;
            advanceDone = true;
            // 新一代工作：同计划 + 新内容 revision → Pending，canonicalSettled 归零。
            advanceCache->reconcileFullPlanAndRequest({{0, hopSize}}, {{0, hopSize}}, 2);
        });

    // Keep the old cache generation borrowed until after the settlement retry.
    const auto documentService = controller.getContentRenderServiceShared();
    using CacheAccess = OpenTune::RenderCacheLifecycleTestAccess;
    using ControllerAccess = OpenTune::OpenTuneDocumentControllerTestAccess;
    const auto documentCache = documentService->getOrCreateRenderCache(settledKey);
    auto pinned = CacheAccess::readPlayback(*documentCache);
    for (double rate : {48000.0, 44100.0, 48000.0, 44100.0, 96000.0})
        documentService->preparePlaybackSampleRate(rate);
    expect(!ControllerAccess::collectionQueued(controller), "retry_queued_before_settlement");

    {
        const OpenTune::ContentKey keptKey{OpenTune::DomainKind::ARAAudioModification, 9205, 0};
        const auto publishClip = [&](OpenTune::ContentKey key) {
            OpenTune::PlaybackReadSource source;
            source.contentSnapshot = makeSnapshot(hopSize, 1);
            source.renderCache = documentService->getOrCreateRenderCache(key);
            auto pcm = std::make_shared<juce::AudioBuffer<float>>(1, static_cast<int>(hopSize));
            pcm->clear();
            source.nativeSource = OpenTune::NativePcmSource{pcm, sampleRate, 0, 1};
            source.canonicalBuffer = pcm;
            source.canonicalSampleRate = sampleRate;
            documentService->publishPlaybackSource(key, std::move(source));
        };
        const auto cacheBytes = [] {
            return OpenTune::RenderCache::globalCacheCurrentBytes().load(std::memory_order_relaxed);
        };
        publishClip(keptKey);
        publishClip(settledKey);

        // Freeze both views at 96k before removal: the surviving clip must not pin its neighbour.
        auto removed = std::make_shared<OpenTune::PlaybackReadSource>();
        auto kept = std::make_shared<OpenTune::PlaybackReadSource>();
        constexpr double preparedRate = 96000.0;
        bool ready = documentService->getPlaybackReadSourceForRate(keptKey, preparedRate, *kept)
            && kept->preparedDry.buffer != nullptr
            && kept->preparedDry.buffer != kept->nativeSource.buffer;
        const auto keptBytes = cacheBytes();
        ready = ready
            && documentService->getPlaybackReadSourceForRate(settledKey, preparedRate, *removed)
            && removed->preparedDry.buffer
            && removed->preparedDry.buffer != removed->nativeSource.buffer
            && removed->preparedDry.buffer != kept->preparedDry.buffer;
        const std::weak_ptr<const juce::AudioBuffer<float>> removedDry = removed->preparedDry.buffer;
        OpenTune::RealtimeSnapshot<OpenTune::PlaybackReadSource> playback;
        playback.publish(std::move(removed));
        documentService->removePlaybackSource(settledKey);
        if (expect(ready, "independent_prepared_clips_missing"))
        {
            const auto samples = playback.latestOwner()->preparedDry.buffer->getNumSamples();
            const auto dryBytes = static_cast<size_t>(samples) * sizeof(float);
            expect(!removedDry.expired() && dryBytes > 0 && cacheBytes() == keptBytes + dryBytes,
                   "removed_clip_dry_released_before_snapshot_switch");
            playback.publish(std::move(kept));
            const auto playing = playback.read();
            expect(playing && playing->contentKey == keptKey && playing->preparedDry.buffer
                       && removedDry.expired() && cacheBytes() == keptBytes,
                   "surviving_clip_retained_removed_dry_or_bytes");
        }
        documentService->removePlaybackSource(keptKey);

    }
    bool queuedAtSettlement = false;
    const auto probe = controller.subscribeRenderTerminalCallback(
        [&](OpenTune::ContentKey key, RenderSignal signal) {
            if (key == settledKey && signal == RenderSignal::WorkChanged)
                queuedAtSettlement |= ControllerAccess::collectionQueued(controller);
        });
    pumpMessageQueue();
    controller.unsubscribeRenderTerminalCallback(probe);
    expect(queuedAtSettlement && !ControllerAccess::collectionQueued(controller),
           "settlement_did_not_run_one_shot_collection");
    pinned = {};
    const auto latest = CacheAccess::readPlayback(*documentCache);
    const auto latest96000 = latest->prepared.find(96000.0);
    expect(latest && latest->prepared.size() == 3
               && latest96000 != latest->prepared.end() && latest96000->second.ready
               && latest96000->second.prepared->chunks.empty(),
           "fifth_generation_stale_after_retry");

    {
        const auto settledSignals = signalsFor(settledKey);        const auto stats = settledCache->getChunkStats();
        expect(stats.pending == 0 && stats.running == 0,
               "render_settlement_did_not_settle_the_plan");
        const auto workChanges = std::count(settledSignals.begin(), settledSignals.end(),
                                            RenderSignal::WorkChanged);
        const auto completions = std::count(settledSignals.begin(), settledSignals.end(),
                                            RenderSignal::Completed);
        expect(workChanges == 2 && completions == 1
                   && settledSignals.size() == 3,
               "render_settlement_signals_mismatch");
    }

    {
        const auto failedSignals = signalsFor(failedKey);
        expect(failedSignals.size() == 1 && failedSignals.front() == RenderSignal::Failed,
               "render_failure_signal_missing");
    }

    {
        const auto advanceSignals = signalsFor(advanceKey);
        const auto workChanges = std::count(advanceSignals.begin(), advanceSignals.end(),
                                            RenderSignal::WorkChanged);
        const auto completions = std::count(advanceSignals.begin(), advanceSignals.end(),
                                            RenderSignal::Completed);
        expect(advanceDone && workChanges == 1 && completions == 1,
               "render_completion_lost_its_settled_generation");
    }
    controller.unsubscribeRenderTerminalCallback(advanceSubscription);

    // 提交门：只有 reconcile 真的改变工作态才上报（空计划/同计划不上报）。
    {
        auto submitService = std::make_shared<OpenTune::ContentRenderService>();
        int owner = 0;
        submitService->attachExecutionLease({&owner, submitService.get(),
                                             [](OpenTune::RenderJob&) {}});
        const OpenTune::ContentKey requestKey{OpenTune::DomainKind::ARAAudioModification, 9203, 0};
        auto audio = std::make_shared<juce::AudioBuffer<float>>(1, static_cast<int>(hopSize));
        audio->clear();
        OpenTune::PlaybackReadSource source;
        source.contentKey = requestKey;
        source.canonicalBuffer = audio;
        source.canonicalSampleRate = sampleRate;
        const std::vector<OpenTune::PlaybackSampleGeometry::SampleSpan> ranges{{0, hopSize}};

        const auto snapshot = makeSnapshot(hopSize, 1);
        expect(submitService->submitRenderRequest(requestKey, source, snapshot, ranges, true),
               "render_request_entry_missed_its_state_change");
        expect(!submitService->submitRenderRequest(requestKey, source, snapshot, ranges, true),
               "render_request_entry_reported_a_noop_as_a_change");
        expect(submitService->submitRenderRequest(
                   requestKey, source, makeSnapshot(hopSize, 2), ranges, true),
               "render_request_entry_missed_a_content_revision_change");
        submitService->detachExecutionLease(&owner);
    }

    controller.unsubscribeRenderTerminalCallback(subscription);
    return passed;
}

// 徽标入场只认 DC 的 reconcile 状态变化：处理器编辑提交 → 渲染请求 → 入场信号
// → 处理器 RenderWork 脏位。没有可用 F0 时 DC 在入口早退，处理器既不置位也
// 收不到信号。
bool runRenderEntryRegression(OpenTune::OpenTuneDocumentController& controller,
                              ARA::ARADocumentControllerRef documentControllerRef,
                              juce::ARAPlaybackRegion* region)
{
    const auto projections = controller.getPlaybackRegionProjectionsFor({region});
    if (!check(projections.size() == 1, "render_entry_region_projection_missing"))
        return false;

    const auto key = projections.front().contentKey;
    const auto makeF0 = [](float hz) {
        auto curve = std::make_shared<OpenTune::PitchCurve>();
        curve->replaceOriginalAnalysis(std::vector<float>(64, hz), {}, 160, 16000.0);
        return curve;
    };
    // 前置：该内容有可用 F0 且音频源已发布（与真实编辑前的状态一致），入场才会真正提交。
    controller.applyOriginalF0ToModification(key, makeF0(220.0f));
    const auto snapshot = controller.readContentSnapshot(key);
    if (!check(snapshot != nullptr && snapshot->hasUsableOriginalF0(),
               "render_entry_key_missing_usable_f0"))
        return false;
    if (!check(controller.readAudioBuffer(key) != nullptr, "render_entry_source_not_published"))
        return false;

    auto viewProcessor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
    const auto allRoles = static_cast<ARA::ARAPlugInInstanceRoleFlags>(
        ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole);
    const auto editorViewRole =
        static_cast<ARA::ARAPlugInInstanceRoleFlags>(ARA::kARAEditorViewRole);
    if (!check(viewProcessor->bindToARA(documentControllerRef, allRoles, editorViewRole) != nullptr
                   && viewProcessor->isEditorView(),
               "render_entry_view_binding_failed"))
        return false;

    using RenderSignal = OpenTune::OpenTuneDocumentController::RenderSignal;
    const auto renderWorkBit =
        static_cast<std::uint32_t>(OpenTune::OpenTuneAudioProcessor::EditorDiscrete::RenderWork);
    int workSignals = 0;
    const auto subscription = controller.subscribeRenderTerminalCallback(
        [&workSignals, key](OpenTune::ContentKey delivered, RenderSignal signal) {
            if (delivered == key && signal == RenderSignal::WorkChanged)
                ++workSignals;
        });

    OpenTune::PitchShiftEditState state;
    state.settings = snapshot->pitchShiftSettings;
    state.notes = snapshot->notes;
    if (snapshot->pitchCurve != nullptr)
        state.segments = snapshot->pitchCurve->getCorrectionSegments();

    viewProcessor->consumeEditorDiscreteDirty();
    workSignals = 0;
    bool passed = check(viewProcessor->applyContentPitchShiftState(key, state),
                        "render_entry_processor_commit_rejected");
    passed = check(workSignals == 1, "render_entry_did_not_publish_one_work_signal") && passed;
    passed = check((viewProcessor->consumeEditorDiscreteDirty() & renderWorkBit) != 0,
                   "render_entry_signal_did_not_mark_the_badge_dirty") && passed;

    // 无可用 F0：DC 在入口早退（reconcile 未发生），不产生任何入场事件。
    controller.applyOriginalF0ToModification(key, nullptr);
    viewProcessor->consumeEditorDiscreteDirty();
    workSignals = 0;
    controller.requestFullModificationRender(key, nullptr);
    passed = check(workSignals == 0, "f0_gate_still_published_a_work_signal") && passed;
    passed = check((viewProcessor->consumeEditorDiscreteDirty() & renderWorkBit) == 0,
                   "f0_gate_marked_the_badge_dirty") && passed;

    // 恢复 F0，后续按 archive 状态断言的阶段不受影响。
    controller.applyOriginalF0ToModification(key, makeF0(220.0f));

    controller.unsubscribeRenderTerminalCallback(subscription);
    viewProcessor.reset();
    return passed;
}

bool runNoteTopologyRegression(OpenTune::OpenTuneDocumentController& controller,
                               ARA::Host::DocumentController& host,
                               HostArchiving& archive,
                               const std::vector<juce::ARAPlaybackRegion*>& regions,
                               ARA::ARAAudioSourceRef source)
{
    using OpenTune::AudioEditingScheme::Scheme;
    const auto projections = controller.getPlaybackRegionProjectionsFor(regions);
    if (!check(projections.size() == 4, "note_topology_region_projections_missing"))
        return false;
    const auto restoredKey = projections[0].contentKey;
    const auto deletedKey = projections[1].contentKey;
    const auto unvoicedKey = projections[2].contentKey;
    const auto freshKey = projections[3].contentKey;
    const auto makeF0 = [](float hz) {
        auto curve = std::make_shared<OpenTune::PitchCurve>();
        curve->replaceOriginalAnalysis(std::vector<float>(64, hz), {}, 160, 16000.0);
        return curve;
    };

    auto& preferences = controller.getAppPreferences();
    preferences.setAudioEditingScheme(Scheme::CorrectedF0Primary);
    controller.applyOriginalF0ToModification(restoredKey, makeF0(220.0f));
    controller.applyOriginalF0ToModification(deletedKey, makeF0(220.0f));
    controller.applyContentToModification(deletedKey, std::vector<OpenTune::Note>{}, nullptr);
    bool passed = check(!controller.readContentSnapshot(restoredKey)->noteTopologyInitialized,
                        "corrected_f0_mode_initialized_topology");
    if (!check(host.storeObjectsToArchive(reinterpret_cast<ARA::ARAArchiveWriterHostRef>(&archive), nullptr),
               "note_topology_archive_write_failed"))
        return false;

    preferences.setAudioEditingScheme(Scheme::NotesPrimary);
    const auto onSwitch = controller.readContentSnapshot(restoredKey);
    passed = check(onSwitch->noteTopologyInitialized && !onSwitch->notes.empty(),
                   "scheme_change_did_not_initialize_ready_topology") && passed;

    // The archive's Ready F0 stamp was recorded before a real PCM content update:
    // the update advances the source content version, so restore clears the stale
    // analysis and arms the pending continuation instead of adopting. User state
    // survives: topology flags and archived notes stay untouched and no PCM
    // materializes without sample access.
    host.beginEditing();
    host.updateAudioSourceContent(source, nullptr, ARA::ContentUpdateScopes::samplesAreAffected());
    host.endEditing();

    host.beginEditing();
    const bool restored = host.restoreObjectsFromArchive(
        reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&archive), nullptr);
    const bool wasDeferred = !controller.readContentSnapshot(restoredKey)->noteTopologyInitialized;
    host.endEditing();
    if (!check(restored && wasDeferred, "note_topology_archive_batch_not_deferred"))
        return false;

    const auto onRestore = controller.readContentSnapshot(restoredKey);
    passed = check(onRestore->originalF0State == OpenTune::OriginalF0State::NotRequested
                       && onRestore->notes.empty()
                       && controller.readAudioBuffer(restoredKey) == nullptr,
                   "stampless_ready_archive_cleared_pending_reanalysis") && passed;
    const auto deleted = controller.readContentSnapshot(deletedKey);
    passed = check(deleted->noteTopologyInitialized && deleted->notes.empty(),
                   "restored_deleted_topology_regenerated") && passed;

    controller.applyOriginalF0ToModification(unvoicedKey, makeF0(0.0f));
    controller.applyOriginalF0ToModification(freshKey, makeF0(220.0f));
    const auto unvoiced = controller.readContentSnapshot(unvoicedKey);
    const auto fresh = controller.readContentSnapshot(freshKey);
    passed = check(unvoiced->noteTopologyInitialized && unvoiced->notes.empty()
                       && fresh->noteTopologyInitialized && !fresh->notes.empty(),
                   "ready_deliveries_did_not_initialize_each_modification") && passed;

    controller.applyOriginalF0ToModification(unvoicedKey, makeF0(220.0f));
    controller.applyOriginalF0ToModification(freshKey, makeF0(220.0f));
    preferences.setAudioEditingScheme(Scheme::CorrectedF0Primary);
    preferences.setAudioEditingScheme(Scheme::NotesPrimary);
    passed = check(controller.readContentSnapshot(unvoicedKey)->notesRevision == unvoiced->notesRevision
                       && controller.readContentSnapshot(freshKey)->notesRevision == fresh->notesRevision
                       && controller.readContentSnapshot(deletedKey)->notesRevision == deleted->notesRevision,
                   "initialized_topology_committed_twice") && passed;

    // The cleared analysis (pending continuation) has no original F0, so an
    // explicit note generation is rejected and the notes stay empty until the
    // re-analysis completes.
    const bool generated = controller.generateNotesOnly(deletedKey, {});
    passed = check(!generated
                       && controller.readContentSnapshot(deletedKey)->notes.empty(),
                   "explicit_generation_rejected_without_ready_f0") && passed;
    return passed;
}

struct ContentArchiveRecord
{
    juce::String archivedId;
    juce::String xml;          // v3-v10 XML fixture records
    juce::MemoryBlock payload; // v11 binary payload
};

// Independent golden of the archive magic: the fixture decoder must not be
// validated by the code it feeds.
constexpr int kContentArchiveMagicGolden = 0x4F544143;

bool parseContentArchiveStream(const juce::MemoryBlock& bytes,
                               int& version,
                               std::vector<ContentArchiveRecord>& records)
{
    juce::MemoryInputStream input(bytes, false);
    const int magic = input.readInt();
    version = input.readInt();
    const int count = input.readInt();
    if (magic != kContentArchiveMagicGolden
        || version < 3 || version > OpenTune::AraContentArchive::kVersion
        || count < 0 || input.getPosition() != 3 * static_cast<int64_t>(sizeof(int32_t)))
        return false;

    records.clear();
    if (version >= OpenTune::AraContentArchive::kVersion)
    {
        if (static_cast<int64_t>(count) > (input.getTotalLength() - input.getPosition())
                / static_cast<int64_t>(2 * sizeof(int32_t)))
            return false;
        records.reserve(static_cast<size_t>(count));
        for (int index = 0; index < count; ++index)
        {
            const auto recordStart = input.getPosition();
            if (input.getTotalLength() - recordStart < static_cast<int64_t>(2 * sizeof(int32_t)))
                return false;
            const int idLength = input.readInt();
            if (input.getPosition() != recordStart + static_cast<int64_t>(sizeof(int32_t))
                || idLength <= 0
                || static_cast<int64_t>(idLength) > input.getTotalLength() - input.getPosition())
                return false;
            juce::MemoryBlock idBytes(static_cast<size_t>(idLength));
            if (input.read(idBytes.getData(), idLength) != idLength
                || input.getTotalLength() - input.getPosition() < static_cast<int64_t>(sizeof(int32_t)))
                return false;
            const int payloadLength = input.readInt();
            if (payloadLength < 0
                || static_cast<int64_t>(payloadLength) > input.getTotalLength() - input.getPosition())
                return false;
            ContentArchiveRecord record;
            record.archivedId = juce::String::fromUTF8(
                static_cast<const char*>(idBytes.getData()), idLength);
            record.payload.setSize(static_cast<size_t>(payloadLength));
            if (input.read(record.payload.getData(), payloadLength) != payloadLength
                || record.archivedId.isEmpty())
                return false;
            records.push_back(std::move(record));
        }
    }
    else
    {
        for (int index = 0; index < count; ++index)
        {
            ContentArchiveRecord record;
            record.archivedId = input.readString();
            record.xml = input.readString();
            if (record.archivedId.isEmpty() || record.xml.isEmpty())
                return false;
            records.push_back(std::move(record));
        }
    }
    return input.getPosition() == input.getTotalLength();
}

bool runArchiveRestoreStampRegression(ARA::Host::DocumentController& documentController,
                                      HostArchiving& archive,
                                      OpenTune::OpenTuneDocumentController& controller,
                                      ARA::ARARegionSequenceRef regionSequence)
{
    using OpenTune::OriginalF0State;
    bool passed = true;
    const auto expect = [&passed](bool condition, const char* name)
    {
        passed = check(condition, name) && passed;
        return condition;
    };

    ARA::ARAAudioSourceProperties sourceProperties {};
    sourceProperties.structSize = sizeof (sourceProperties);
    sourceProperties.sampleCount = 9600;
    sourceProperties.sampleRate = 48000.0;
    sourceProperties.channelCount = 1;

    ARA::ARAAudioModificationProperties modificationProperties {};
    modificationProperties.structSize = sizeof (modificationProperties);

    ARA::ARAPlaybackRegionProperties regionProperties {};
    regionProperties.structSize = sizeof (regionProperties);
    regionProperties.regionSequenceRef = regionSequence;
    regionProperties.startInModificationTime = 0.0;
    regionProperties.durationInModificationTime = 0.2;
    regionProperties.startInPlaybackTime = 0.0;
    regionProperties.durationInPlaybackTime = 0.2;

    ARA::ARAPersistentID archiveSourceId = "restore-source-1";
    ARA::ARAPersistentID archiveModificationId = "restore-mod-1";
    ARA::ARAPersistentID pasteSourceId = "restore-source-2";
    ARA::ARAPersistentID pasteModificationId = "restore-mod-2";

    auto archiveSourceProps = sourceProperties;
    archiveSourceProps.persistentID = archiveSourceId;
    auto pasteSourceProps = sourceProperties;
    pasteSourceProps.persistentID = pasteSourceId;
    auto archiveModProps = modificationProperties;
    archiveModProps.persistentID = archiveModificationId;
    auto pasteModProps = modificationProperties;
    pasteModProps.persistentID = pasteModificationId;

    documentController.beginEditing();
    const auto archiveSource = documentController.createAudioSource(nullptr, &archiveSourceProps);
    const auto pasteSource = documentController.createAudioSource(nullptr, &pasteSourceProps);
    const auto archiveModification = documentController.createAudioModification(archiveSource, nullptr, &archiveModProps);
    const auto pasteModification = documentController.createAudioModification(pasteSource, nullptr, &pasteModProps);
    const auto archiveRegion = documentController.createPlaybackRegion(archiveModification, nullptr, &regionProperties);
    const auto pasteRegion = documentController.createPlaybackRegion(pasteModification, nullptr, &regionProperties);
    documentController.endEditing();
    if (!expect(archiveSource != nullptr && pasteSource != nullptr
                    && archiveModification != nullptr && pasteModification != nullptr
                    && archiveRegion != nullptr && pasteRegion != nullptr,
                "restore_stamp_graph_creation_failed"))
        return false;

    documentController.enableAudioSourceSamplesAccess(archiveSource, true);
    documentController.enableAudioSourceSamplesAccess(pasteSource, true);

    const std::vector<juce::ARAPlaybackRegion*> archiveRegionProjections{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(archiveRegion)};
    const std::vector<juce::ARAPlaybackRegion*> pasteRegionProjections{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(pasteRegion)};
    const auto archiveKey = controller.getPlaybackRegionProjectionsFor(archiveRegionProjections)[0].contentKey;
    const auto pasteKey = controller.getPlaybackRegionProjectionsFor(pasteRegionProjections)[0].contentKey;

    // User Read births the archive modification and records its input stamp.
    // The queued F0 completion stays undispatched and never reaches the state
    // under test; a restore-time revocation releases it without a commit.
    if (!expect(controller.requestReadAudioForPlaybackRegion(archiveRegionProjections[0]) == 1,
                "restore_stamp_read_birth_failed"))
        return false;
    OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);

    // Ready F0 plus user edits: a manual correction segment and an erased range.
    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->replaceOriginalAnalysis(std::vector<float>(64, 220.0f), {}, 160, 16000.0);
    OpenTune::PitchCorrectionSegment segment;
    segment.startFrame = 8;
    segment.endFrame = 16;
    segment.f0Data.assign(8, 440.0f);
    segment.source = OpenTune::PitchCorrectionSegment::Source::HandDraw;
    curve->replaceCorrectionSegments({segment});
    curve->replaceErasedRangesInRange(0, 64, {{32, 40}});
    if (!expect(controller.applyOriginalF0ToModification(archiveKey, curve),
                "restore_stamp_f0_apply_failed"))
        return false;

    const auto setupCurve = controller.readPitchCurve(archiveKey);
    expect(setupCurve != nullptr
               && setupCurve->getErasedRanges().size() == 1
               && setupCurve->getErasedRanges().front().startFrame == 32
               && setupCurve->getErasedRanges().front().endFrameExclusive == 40,
           "restore_stamp_setup_edits_missing");

    if (!expect(documentController.storeObjectsToArchive(
                    reinterpret_cast<ARA::ARAArchiveWriterHostRef>(&archive), nullptr),
                "restore_stamp_archive_write_failed"))
        return false;

    // Same-source restore: the archived stamp matches the live parent, so the
    // Ready F0 is adopted without a new F0 run (the state never leaves Ready).
    ARA::ARARestoreObjectsFilter sameSourceFilter {};
    sameSourceFilter.structSize = sizeof (sameSourceFilter);
    sameSourceFilter.audioSourceIDsCount = 1;
    sameSourceFilter.audioSourceArchiveIDs = &archiveSourceId;
    sameSourceFilter.audioModificationIDsCount = 1;
    sameSourceFilter.audioModificationArchiveIDs = &archiveModificationId;

    documentController.beginEditing();
    const bool sameSourceRestored = documentController.restoreObjectsFromArchive(
        reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&archive), &sameSourceFilter);
    documentController.endEditing();
    OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);

    const auto sameSourceState = controller.readOriginalF0State(archiveKey);
    const auto sameSourceCurve = controller.readPitchCurve(archiveKey);
    expect(sameSourceRestored && sameSourceState == OriginalF0State::Ready,
           "same_source_restore_lost_ready_f0");
    expect(controller.readAudioBuffer(archiveKey) != nullptr,
           "same_source_restore_did_not_materialize_pcm");
    expect(sameSourceCurve != nullptr
               && sameSourceCurve->getOriginalF0().size() == 64
               && sameSourceCurve->getOriginalF0()[0] == 220.0f
               && sameSourceCurve->getCorrectionSegments().size() == 1
               && sameSourceCurve->getCorrectionSegments().front().f0Data.size() == 8
               && sameSourceCurve->getErasedRanges().size() == 1
               && sameSourceCurve->getErasedRanges().front().startFrame == 32,
           "same_source_restore_edits_damaged");

    // Cross-source paste restore: the archived stamp carries the archive source
    // id, so it mismatches the paste target. The stale analysis clears, the
    // user's edits survive and exactly one re-analysis is requested.
    ARA::ARARestoreObjectsFilter crossSourceFilter {};
    crossSourceFilter.structSize = sizeof (crossSourceFilter);
    crossSourceFilter.audioSourceIDsCount = 1;
    crossSourceFilter.audioSourceArchiveIDs = &archiveSourceId;
    crossSourceFilter.audioSourceCurrentIDs = &pasteSourceId;
    crossSourceFilter.audioModificationIDsCount = 1;
    crossSourceFilter.audioModificationArchiveIDs = &archiveModificationId;
    crossSourceFilter.audioModificationCurrentIDs = &pasteModificationId;

    documentController.beginEditing();
    const bool crossSourceRestored = documentController.restoreObjectsFromArchive(
        reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&archive), &crossSourceFilter);
    documentController.endEditing();
    OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);

    const auto pasteState = controller.readOriginalF0State(pasteKey);
    const auto pasteCurve = controller.readPitchCurve(pasteKey);
    expect(crossSourceRestored && pasteState == OriginalF0State::Extracting,
           "stamp_mismatch_restore_did_not_request_one_reanalysis");
    expect(pasteCurve != nullptr
               && pasteCurve->getOriginalF0().empty()
               && pasteCurve->getCorrectionSegments().size() == 1
               && pasteCurve->getCorrectionSegments().front().f0Data.size() == 8
               && pasteCurve->getErasedRanges().size() == 1
               && pasteCurve->getErasedRanges().front().startFrame == 32,
           "stamp_mismatch_restore_user_edits_damaged");

    // The one re-analysis commit re-derives the original F0 while erased frames
    // stay zero (mirror of commitF0Completion's replaceOriginalAnalysis).
    auto completionCurve = OpenTune::PitchCurve::fromSnapshot(pasteCurve);
    completionCurve->replaceOriginalAnalysis(std::vector<float>(64, 180.0f), {}, 160, 16000.0);
    const auto completed = completionCurve->getSnapshot();
    expect(completed->getOriginalF0()[34] == 0.0f && completed->getOriginalF0()[0] == 180.0f,
           "reanalysis_erase_frames_not_zeroed");

    // Clone of a non-Ready modification keeps the correction layer and the
    // erased ranges without resurrecting the cleared original analysis.
    ARA::ARAAudioModificationProperties cloneModProps {};
    cloneModProps.structSize = sizeof (cloneModProps);
    cloneModProps.persistentID = "restore-mod-clone";
    documentController.beginEditing();
    const auto cloneModification = documentController.cloneAudioModification(
        pasteModification, nullptr, &cloneModProps);
    const auto cloneRegion = cloneModification != nullptr
        ? documentController.createPlaybackRegion(cloneModification, nullptr, &regionProperties)
        : nullptr;
    documentController.endEditing();
    if (!expect(cloneModification != nullptr && cloneRegion != nullptr,
                "restore_stamp_clone_creation_failed"))
        return false;

    const std::vector<juce::ARAPlaybackRegion*> cloneRegionProjections{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(cloneRegion)};
    const auto cloneKey = controller.getPlaybackRegionProjectionsFor(cloneRegionProjections)[0].contentKey;
    const auto cloneCurve = controller.readPitchCurve(cloneKey);
    expect(cloneCurve != nullptr
               && cloneCurve->getOriginalF0().empty()
               && cloneCurve->getCorrectionSegments().size() == 1
               && cloneCurve->getCorrectionSegments().front().f0Data.size() == 8
               && cloneCurve->getErasedRanges().size() == 1
               && cloneCurve->getErasedRanges().front().startFrame == 32,
           "clone_non_ready_lost_user_edits");

    // Host rebind: a host may legally rewrite a live ARA object's persistentId
    // inside the document. The content identity, the adopted archive F0, the
    // materialized PCM and the published read source belong to the objects, so a
    // plain play never re-analyses and the user Read short-circuits on the same
    // input.
    ARA::ARAPersistentID reboundSourceId = "restore-source-1-renamed";
    ARA::ARAPersistentID reboundModificationId = "restore-mod-1-renamed";
    auto reboundSourceProperties = archiveSourceProps;
    reboundSourceProperties.persistentID = reboundSourceId;
    auto reboundModificationProperties = archiveModProps;
    reboundModificationProperties.persistentID = reboundModificationId;

    documentController.beginEditing();
    documentController.updateAudioSourceProperties(archiveSource, &reboundSourceProperties);
    documentController.updateAudioModificationProperties(archiveModification, &reboundModificationProperties);
    documentController.endEditing();

    const auto reboundKey =
        controller.getPlaybackRegionProjectionsFor(archiveRegionProjections)[0].contentKey;
    const auto reboundState = controller.readOriginalF0State(reboundKey);
    const auto reboundCurve = controller.readPitchCurve(reboundKey);
    expect(reboundKey == archiveKey, "rebind_rewrote_content_key");
    expect(reboundState == OriginalF0State::Ready, "rebind_lost_ready_f0");
    expect(controller.readAudioBuffer(reboundKey) != nullptr, "rebind_dropped_materialized_pcm");
    expect(reboundCurve != nullptr
               && reboundCurve->getOriginalF0().size() == 64
               && reboundCurve->getCorrectionSegments().size() == 1
               && reboundCurve->getErasedRanges().size() == 1,
           "rebind_damaged_user_edits");
    expect(controller.requestReadAudioForPlaybackRegion(archiveRegionProjections[0]) == 0,
           "rebind_restarted_analysis");

    // The archive names the source the analysis is bound to: the live alias moved
    // by the rebind, in both the window declaration and the analysis stamp.
    {
        archive.bytes.reset();
        if (!expect(documentController.storeObjectsToArchive(
                        reinterpret_cast<ARA::ARAArchiveWriterHostRef>(&archive), nullptr),
                    "rebind_archive_write_failed"))
            return false;

        int reboundVersion = 0;
        std::vector<ContentArchiveRecord> reboundRecords;
        if (!expect(parseContentArchiveStream(archive.bytes, reboundVersion, reboundRecords)
                        && reboundVersion == OpenTune::AraContentArchive::kVersion,
                    "rebind_archive_parse_failed"))
            return false;

        const auto record = std::find_if(reboundRecords.begin(), reboundRecords.end(),
            [](const ContentArchiveRecord& candidate)
            {
                return candidate.archivedId == "restore-mod-1-renamed";
            });
        if (!expect(record != reboundRecords.end(), "rebind_archive_missing_record"))
            return false;

        const auto decoded =
            OpenTune::AraContentArchive::restoreAudioModificationContentBinary(record->payload);
        expect(decoded.has_value()
                   && decoded->window.sourcePersistentId == "restore-source-1-renamed"
                   && decoded->originalF0InputStamp.has_value()
                   && decoded->originalF0InputStamp->sourcePersistentId == "restore-source-1-renamed",
               "rebind_archive_declared_stale_source_alias");
    }

    // Reopening that stream adopts the analysis on a fresh wrapper: the declared
    // alias equals the live one, so no second F0 run is requested.
    ARA::ARAPersistentID reopenModificationId = "restore-mod-1-reopened";
    auto reopenModificationProperties = modificationProperties;
    reopenModificationProperties.persistentID = reopenModificationId;
    documentController.beginEditing();
    const auto reopenModification =
        documentController.createAudioModification(archiveSource, nullptr, &reopenModificationProperties);
    const auto reopenRegion = reopenModification != nullptr
        ? documentController.createPlaybackRegion(reopenModification, nullptr, &regionProperties)
        : nullptr;
    documentController.endEditing();
    if (!expect(reopenModification != nullptr && reopenRegion != nullptr, "rebind_reopen_create_failed"))
        return false;

    ARA::ARARestoreObjectsFilter reopenFilter {};
    reopenFilter.structSize = sizeof (reopenFilter);
    reopenFilter.audioSourceIDsCount = 1;
    reopenFilter.audioSourceArchiveIDs = &reboundSourceId;
    reopenFilter.audioSourceCurrentIDs = &reboundSourceId;
    reopenFilter.audioModificationIDsCount = 1;
    reopenFilter.audioModificationArchiveIDs = &reboundModificationId;
    reopenFilter.audioModificationCurrentIDs = &reopenModificationId;

    documentController.beginEditing();
    const bool reopenRestored = documentController.restoreObjectsFromArchive(
        reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&archive), &reopenFilter);
    documentController.endEditing();
    OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    if (!expect(reopenRestored, "rebind_reopen_restore_failed"))
        return false;

    const std::vector<juce::ARAPlaybackRegion*> reopenRegionProjections{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(reopenRegion)};
    const auto reopenKey = controller.getPlaybackRegionProjectionsFor(reopenRegionProjections)[0].contentKey;
    expect(controller.readOriginalF0State(reopenKey) == OriginalF0State::Ready,
           "rebind_reopen_reanalysed");
    expect(controller.readAudioBuffer(reopenKey) != nullptr,
           "rebind_reopen_not_materialized");

    documentController.enableAudioSourceSamplesAccess(archiveSource, false);
    documentController.enableAudioSourceSamplesAccess(pasteSource, false);
    documentController.beginEditing();
    documentController.destroyPlaybackRegion(archiveRegion);
    documentController.destroyPlaybackRegion(pasteRegion);
    documentController.destroyPlaybackRegion(cloneRegion);
    documentController.destroyPlaybackRegion(reopenRegion);
    documentController.destroyAudioModification(archiveModification);
    documentController.destroyAudioModification(pasteModification);
    documentController.destroyAudioModification(cloneModification);
    documentController.destroyAudioModification(reopenModification);
    documentController.destroyAudioSource(archiveSource);
    documentController.destroyAudioSource(pasteSource);
    documentController.endEditing();
    return passed;
}

bool runContentVersionRegression(ARA::Host::DocumentController& documentController,
                                 OpenTune::OpenTuneDocumentController& controller,
                                 ARA::ARARegionSequenceRef regionSequence,
                                 HostAudioAccess& audioAccess)
{
    using OpenTune::AudioModificationBirthState;
    using OpenTune::OriginalF0State;
    using OpenTuneDocumentControllerTestAccess = OpenTune::OpenTuneDocumentControllerTestAccess;
    bool passed = true;
    const auto expect = [&passed](bool condition, const char* name)
    {
        passed = check(condition, name) && passed;
        return condition;
    };
    audioAccess.resetBlockingReads();
    audioAccess.resetDestroyProbe();

    ARA::ARAAudioSourceProperties sourceProperties {};
    sourceProperties.structSize = sizeof(sourceProperties);
    sourceProperties.name = "a4-source";
    sourceProperties.persistentID = "a4-source-1";
    sourceProperties.sampleCount = HostAudioAccess::pcmSampleCount;
    sourceProperties.sampleRate = 48000.0;
    sourceProperties.channelCount = 1;

    ARA::ARAAudioModificationProperties modificationProperties {};
    modificationProperties.structSize = sizeof(modificationProperties);
    modificationProperties.persistentID = "a4-modification-1";
    auto secondModificationProperties = modificationProperties;
    secondModificationProperties.persistentID = "a4-modification-2";

    ARA::ARAPlaybackRegionProperties regionProperties {};
    regionProperties.structSize = sizeof(regionProperties);
    regionProperties.regionSequenceRef = regionSequence;
    regionProperties.startInModificationTime = 0.0;
    regionProperties.durationInModificationTime = 1.0;
    regionProperties.startInPlaybackTime = 0.0;
    regionProperties.durationInPlaybackTime = 1.0;

    documentController.beginEditing();
    const auto source = documentController.createAudioSource(nullptr, &sourceProperties);
    const auto modification = documentController.createAudioModification(source, nullptr, &modificationProperties);
    const auto secondModification =
        documentController.createAudioModification(source, nullptr, &secondModificationProperties);
    const auto region = documentController.createPlaybackRegion(modification, nullptr, &regionProperties);
    const auto secondRegion =
        documentController.createPlaybackRegion(secondModification, nullptr, &regionProperties);
    documentController.endEditing();
    if (!expect(source != nullptr && modification != nullptr && secondModification != nullptr
                    && region != nullptr && secondRegion != nullptr,
                "a4_graph_creation_failed"))
        return false;

    const std::vector<juce::ARAPlaybackRegion*> regionProjections{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(region)};
    const std::vector<juce::ARAPlaybackRegion*> secondRegionProjections{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(secondRegion)};
    const auto contentKey = controller.getPlaybackRegionProjectionsFor(regionProjections)[0].contentKey;
    const auto* sourceState = OpenTuneDocumentControllerTestAccess::findSource(
        controller, ARA::PlugIn::fromRef<juce::ARAAudioSource>(source));
    const auto* modificationState = OpenTuneDocumentControllerTestAccess::findModification(
        controller, ARA::PlugIn::fromRef<juce::ARAAudioModification>(modification));
    if (!expect(sourceState != nullptr && modificationState != nullptr
                    && modificationState->content.has_value(),
                "a4_state_lookup_failed"))
        return false;

    documentController.enableAudioSourceSamplesAccess(source, true);
    const int initialMessageReads = audioAccess.messageThreadReads.load();
    const int initialReads = audioAccess.readCalls.load();
    if (!expect(controller.requestReadAudioForPlaybackRegion(regionProjections[0]) == 1
                    && controller.requestReadAudioForPlaybackRegion(secondRegionProjections[0]) == 1,
                "a4_initial_read_failed"))
        return false;
    OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    expect(audioAccess.readCalls.load() - initialReads == 2
               && audioAccess.messageThreadReads.load() == initialMessageReads,
           "a4_initial_read_not_single_off_thread_full_source");
    if (!expect(sourceState->getContentVersion() == 0
                    && modificationState->content->audioRevision == 0
                    && modificationState->birthState == AudioModificationBirthState::Ready
                    && modificationState->content->analysis.originalF0State == OriginalF0State::Extracting,
                "a4_initial_birth_failed"))
        return false;
    const auto canonicalPcm = controller.readAudioBuffer(contentKey);
    // Same fill and conversion parameters as the old synchronous birth: the
    // asynchronous worker's canonical PCM must match value for value.
    constexpr int sourceSamples = 48000;
    const std::vector<float> sourceFill(static_cast<size_t>(sourceSamples), 0.25f);
    OpenTune::ResamplingManager referenceResampler;
    const auto expectedCanonical = referenceResampler.resampleRange(
        sourceFill.data(), sourceFill.size(), 48000.0, OpenTune::TimeCoordinate::kRenderSampleRate,
        0, 0, 44100);
    bool canonicalMatches = canonicalPcm != nullptr
        && canonicalPcm->getNumChannels() == 1
        && canonicalPcm->getNumSamples() == 44100
        && expectedCanonical.size() >= 44100;
    if (canonicalMatches)
    {
        const float* samples = canonicalPcm->getReadPointer(0);
        for (int index = 0; index < 44100; ++index)
        {
            if (samples[index] != expectedCanonical[static_cast<size_t>(index)])
            {
                canonicalMatches = false;
                break;
            }
        }
    }
    expect(canonicalMatches, "a4_initial_canonical_pcm_not_equal_to_sync_result");
    expect(canonicalPcm != nullptr
               && modificationState->content->analysis.silentGaps
                   == OpenTune::SilentGapDetector::detectAllGapsAdaptive(*canonicalPcm),
           "a4_initial_silent_gaps_changed");

    // Independent oracle: the pre-worker synchronous birth control flow kept
    // in Tests. Compare every worker output field value for value.
    juce::AudioBuffer<float> nativePcm(1, sourceSamples);
    std::copy(sourceFill.begin(), sourceFill.end(), nativePcm.getWritePointer(0));
    const auto nativeSourceBuffer =
        std::make_shared<const juce::AudioBuffer<float>>(std::move(nativePcm));
    const auto& sourceWindow = modificationState->content->sourceWindow;
    const auto birthOracle = legacySynchronousBirthOracle(
        nativeSourceBuffer, sourceState->getShape().sourceSampleRate, sourceWindow, true);

    OpenTune::AraSourceReadJob workerJob;
    workerJob.jobId = 1;
    workerJob.shape = sourceState->getShape();
    workerJob.contentVersion = sourceState->getContentVersion();
    workerJob.nativePcm = nativeSourceBuffer;
    workerJob.cancel = std::make_shared<std::atomic<bool>>(false);
    OpenTune::AraSourceReadTask workerTask;
    workerTask.contentKey = contentKey;
    workerTask.wrapperGeneration = modificationState->wrapperGeneration;
    workerTask.birthRevision = modificationState->birthRevision;
    workerTask.window = sourceWindow;
    workerTask.analysisRequested = true;
    workerJob.tasks.push_back(workerTask);
    const auto workerResult =
        OpenTuneDocumentControllerTestAccess::executeSourceReadJobForTest(controller, std::move(workerJob));
    if (!expect(workerResult.has_value() && workerResult->tasks.size() == 1
                    && workerResult->tasks.front().failure.empty(),
                "a4_worker_source_read_oracle_setup_failed"))
        return false;
    const auto& workerTaskResult = workerResult->tasks.front();
    bool workerCanonicalMatches = workerTaskResult.canonicalBuffer != nullptr
        && birthOracle.canonicalBuffer != nullptr
        && workerTaskResult.canonicalBuffer->getNumChannels()
            == birthOracle.canonicalBuffer->getNumChannels()
        && workerTaskResult.canonicalBuffer->getNumSamples()
            == birthOracle.canonicalBuffer->getNumSamples();
    if (workerCanonicalMatches)
    {
        for (int ch = 0; ch < workerTaskResult.canonicalBuffer->getNumChannels(); ++ch)
        {
            const float* actual = workerTaskResult.canonicalBuffer->getReadPointer(ch);
            const float* expected = birthOracle.canonicalBuffer->getReadPointer(ch);
            const int samples = workerTaskResult.canonicalBuffer->getNumSamples();
            if (!std::equal(actual, actual + samples, expected))
            {
                workerCanonicalMatches = false;
                break;
            }
        }
    }
    expect(workerCanonicalMatches, "a4_worker_canonical_buffer_not_equal_to_sync_oracle");
    expect(workerTaskResult.silentGaps.size() == birthOracle.silentGaps.size()
               && std::equal(workerTaskResult.silentGaps.begin(), workerTaskResult.silentGaps.end(),
                             birthOracle.silentGaps.begin(),
                             [](const OpenTune::SilentGap& x, const OpenTune::SilentGap& y) {
                                 return x == y;
                             }),
           "a4_worker_silent_gaps_not_equal_to_sync_oracle");
    expect(workerTaskResult.pcm.channel0 == birthOracle.channel0,
           "a4_worker_pcm_channel0_not_equal_to_sync_oracle");
    expect(workerTaskResult.firstCanonicalSample == birthOracle.firstCanonicalSample
               && modificationState->content->firstCanonicalSample
                   == birthOracle.firstCanonicalSample,
           "a4_worker_first_canonical_sample_not_equal_to_sync_oracle");
    bool materializedCanonicalMatches = canonicalPcm != nullptr
        && birthOracle.canonicalBuffer != nullptr
        && canonicalPcm->getNumChannels() == birthOracle.canonicalBuffer->getNumChannels()
        && canonicalPcm->getNumSamples() == birthOracle.canonicalBuffer->getNumSamples();
    if (materializedCanonicalMatches)
    {
        for (int ch = 0; ch < canonicalPcm->getNumChannels(); ++ch)
        {
            const float* actual = canonicalPcm->getReadPointer(ch);
            const float* expected = birthOracle.canonicalBuffer->getReadPointer(ch);
            const int samples = canonicalPcm->getNumSamples();
            if (!std::equal(actual, actual + samples, expected))
            {
                materializedCanonicalMatches = false;
                break;
            }
        }
    }
    expect(materializedCanonicalMatches
               && modificationState->content->analysis.silentGaps.size()
                   == birthOracle.silentGaps.size()
               && std::equal(modificationState->content->analysis.silentGaps.begin(),
                             modificationState->content->analysis.silentGaps.end(),
                             birthOracle.silentGaps.begin(),
                             [](const OpenTune::SilentGap& x, const OpenTune::SilentGap& y) {
                                 return x == y;
                             }),
           "a4_materialized_birth_not_equal_to_sync_oracle");

    auto curve = std::make_shared<OpenTune::PitchCurve>();
    curve->replaceOriginalAnalysis(std::vector<float>(64, 220.0f), {}, 160, 16000.0);
    if (!expect(controller.applyOriginalF0ToModification(contentKey, std::move(curve))
                    && modificationState->birthState == AudioModificationBirthState::Ready
                    && modificationState->hasReadyOriginalF0(),
                "a4_ready_f0_missing"))
        return false;

    const uint64_t readyVersion = sourceState->getContentVersion();
    const uint64_t readyAudioRevision = modificationState->content->audioRevision;
    const auto readyStamp = modificationState->originalF0InputStamp;

    // Permission close/reopen only changes the reader lease; content identity stays put.
    documentController.enableAudioSourceSamplesAccess(source, false);
    documentController.enableAudioSourceSamplesAccess(source, true);
    OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    expect(readyStamp.has_value()
               && sourceState->getContentVersion() == readyVersion
               && modificationState->content->audioRevision == readyAudioRevision
               && modificationState->originalF0InputStamp == readyStamp
               && controller.requestReadAudioForPlaybackRegion(regionProjections[0]) == 0,
           "a4_samples_access_cycle_changed_content_or_rebirthed");

    // Actual PCM content update advances the content version, clears analysis and forces a re-birth.
    documentController.beginEditing();
    documentController.updateAudioSourceContent(source, nullptr, ARA::ContentUpdateScopes::samplesAreAffected());
    documentController.endEditing();
    expect(sourceState->getContentVersion() == readyVersion + 1
               && modificationState->content->audioRevision == readyAudioRevision
               && modificationState->birthState == AudioModificationBirthState::WaitingForSource
               && modificationState->content->analysis.originalF0State == OriginalF0State::NotRequested
               && !modificationState->originalF0InputStamp.has_value(),
           "a4_content_update_did_not_invalidate_content");
    const int rebirthReads = audioAccess.readCalls.load();
    if (!expect(controller.requestReadAudioForPlaybackRegion(regionProjections[0]) == 1,
                "a4_content_update_read_failed"))
        return false;
    OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    if (!expect(modificationState->content->audioRevision == sourceState->getContentVersion()
                    && modificationState->birthState == AudioModificationBirthState::Ready
                    && modificationState->content->analysis.originalF0State == OriginalF0State::Extracting
                    && audioAccess.readCalls.load() - rebirthReads == 2
                    && audioAccess.messageThreadReads.load() == initialMessageReads,
                "a4_content_update_read_did_not_rebirth"))
        return false;

    const uint64_t rebornVersion = sourceState->getContentVersion();
    const uint64_t rebornAudioRevision = modificationState->content->audioRevision;
    // Closing access while F0 is Extracting normalizes the state and keeps the continuation flag.
    documentController.enableAudioSourceSamplesAccess(source, false);
    expect(sourceState->getContentVersion() == rebornVersion
               && modificationState->birthState == AudioModificationBirthState::Ready
               && modificationState->content->analysis.originalF0State == OriginalF0State::NotRequested
               && modificationState->analysisContinuationPending,
           "a4_extracting_suspend_lost_continuation");
    const int f0ResumeReads = audioAccess.readCalls.load();
    documentController.enableAudioSourceSamplesAccess(source, true);
    OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    expect(sourceState->getContentVersion() == rebornVersion
               && modificationState->content->audioRevision == rebornAudioRevision
               && modificationState->birthState == AudioModificationBirthState::Ready
               && modificationState->content->analysis.originalF0State == OriginalF0State::Extracting
               && modificationState->analysisContinuationPending
               && audioAccess.readCalls.load() == f0ResumeReads,
           "a4_reenable_dropped_continuation_or_bumped_version");

    // A real PCM shape change while access is disabled invalidates content like a
    // sample update: re-enabling must never resume F0 from the stale canonical buffer.
    documentController.enableAudioSourceSamplesAccess(source, false);
    expect(sourceState->getContentVersion() == rebornVersion
               && modificationState->birthState == AudioModificationBirthState::Ready
               && modificationState->analysisContinuationPending,
           "a4_shape_setup_suspend_failed");

    auto reshapedProperties = sourceProperties;
    reshapedProperties.sampleRate = 44100.0;
    documentController.beginEditing();
    documentController.updateAudioSourceProperties(source, &reshapedProperties);
    documentController.endEditing();
    expect(sourceState->getContentVersion() == rebornVersion + 1
               && modificationState->content->audioRevision == rebornAudioRevision
               && modificationState->birthState == AudioModificationBirthState::WaitingForSource
               && modificationState->content->analysis.originalF0State == OriginalF0State::NotRequested
               && !modificationState->originalF0InputStamp.has_value()
               && !modificationState->analysisContinuationPending,
           "a4_shape_change_did_not_invalidate_content");

    const int shapeReads = audioAccess.readCalls.load();
    documentController.enableAudioSourceSamplesAccess(source, true);
    OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    expect(audioAccess.readCalls.load() == shapeReads
               && modificationState->birthState == AudioModificationBirthState::WaitingForSource,
           "a4_shape_reenable_auto_reread_old_buffer");

    // Consume the wake callback left in the message queue by earlier direct
    // mailbox drains, so the next result must post its own wake.
    pumpMessageQueue();
    expect(!OpenTuneDocumentControllerTestAccess::sourceReadsPending(controller)
               && !OpenTuneDocumentControllerTestAccess::sourceReadWakePosted(controller),
           "a4_shape_setup_stale_wake_not_consumed");

    if (!expect(controller.requestReadAudioForPlaybackRegion(regionProjections[0]) == 1,
                "a4_shape_reread_failed"))
        return false;
    // Real wake path: the worker result reaches the mailbox and only the freshly
    // posted message-thread callback drains and materializes the model.
    OpenTuneDocumentControllerTestAccess::waitForSourceReadIdle(controller);
    expect(OpenTuneDocumentControllerTestAccess::sourceReadWakePosted(controller),
           "a4_shape_reread_did_not_post_fresh_wake");
    pumpMessageQueue();
    expect(!OpenTuneDocumentControllerTestAccess::sourceReadWakePosted(controller)
               && !OpenTuneDocumentControllerTestAccess::sourceReadsPending(controller)
               && modificationState->birthState == AudioModificationBirthState::Ready
               && modificationState->content->audioBuffer != nullptr
               && modificationState->content->audioRevision == sourceState->getContentVersion()
               && modificationState->content->nativeSource.sampleRate == 44100.0
               && audioAccess.readCalls.load() - shapeReads == 2
               && audioAccess.messageThreadReads.load() == initialMessageReads,
           "a4_shape_reread_not_materialized_from_new_shape");

    auto reshapedCurve = std::make_shared<OpenTune::PitchCurve>();
    reshapedCurve->replaceOriginalAnalysis(std::vector<float>(64, 220.0f), {}, 160, 16000.0);
    expect(controller.applyOriginalF0ToModification(contentKey, std::move(reshapedCurve))
               && modificationState->birthState == AudioModificationBirthState::Ready
               && modificationState->hasReadyOriginalF0()
               && !modificationState->analysisContinuationPending,
           "a4_shape_ready_f0_did_not_clear_continuation");

    const int settledReads = audioAccess.readCalls.load();
    documentController.enableAudioSourceSamplesAccess(source, false);
    documentController.enableAudioSourceSamplesAccess(source, true);
    OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    expect(audioAccess.readCalls.load() == settledReads
               && controller.requestReadAudioForPlaybackRegion(regionProjections[0]) == 0,
           "a4_shape_settled_access_cycle_rebirthed_or_read");

    // A real sample update followed by an in-flight host read: disabling access
    // fences the worker before the reader lease is destroyed.
    documentController.beginEditing();
    documentController.updateAudioSourceContent(source, nullptr, ARA::ContentUpdateScopes::samplesAreAffected());
    documentController.endEditing();
    audioAccess.resetBlockingReads();
    audioAccess.resetDestroyProbe();
    audioAccess.blockReadsUntilReleased();
    const int fenceReadsBefore = audioAccess.readCalls.load();
    if (!expect(controller.requestReadAudioForPlaybackRegion(regionProjections[0]) == 1,
                "a4_cancel_fence_read_failed"))
        return false;
    expect(audioAccess.waitForReadEntered(), "a4_cancel_fence_read_not_entered");
    std::thread releaser([&audioAccess, &controller] {
        while (!OpenTune::OpenTuneDocumentControllerTestAccess::sourceReadCancelRequested(controller))
            std::this_thread::yield();
        audioAccess.releaseBlockedRead();
    });
    documentController.enableAudioSourceSamplesAccess(source, false);
    expect(audioAccess.insideRead.load(std::memory_order_acquire) == false,
           "a4_cancel_fence_returned_before_read_exit");
    releaser.join();
    expect(audioAccess.destroyedWhileReading.load() == false
               && audioAccess.destroyCalls.load() > 0,
           "a4_cancel_fence_destroyed_reader_while_reading");
    audioAccess.resetBlockingReads();
    const int fenceReadsAfterCancel = audioAccess.readCalls.load();
    expect(fenceReadsAfterCancel > fenceReadsBefore,
           "a4_cancel_fence_read_not_in_flight");
    documentController.enableAudioSourceSamplesAccess(source, true);
    OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    expect(modificationState->birthState == AudioModificationBirthState::Ready
               && modificationState->content->audioRevision == sourceState->getContentVersion()
               && modificationState->content->audioBuffer != nullptr
               && audioAccess.readCalls.load() > fenceReadsAfterCancel,
           "a4_cancel_fence_resume_failed");

    expect(audioAccess.messageThreadReads.load() == 0
               && audioAccess.readThreadChanges.load() == 0,
           "a4_host_reads_not_single_worker_thread");

    documentController.enableAudioSourceSamplesAccess(source, false);
    documentController.beginEditing();
    documentController.destroyPlaybackRegion(region);
    documentController.destroyPlaybackRegion(secondRegion);
    documentController.destroyAudioModification(modification);
    documentController.destroyAudioModification(secondModification);
    documentController.destroyAudioSource(source);
    documentController.endEditing();
    return passed;
}

juce::MemoryBlock buildContentArchiveStream(int version,
                                            const std::vector<ContentArchiveRecord>& records)
{
    juce::MemoryOutputStream output;
    output.writeInt(kContentArchiveMagicGolden);
    output.writeInt(version);
    output.writeInt(static_cast<int>(records.size()));
    for (const auto& record : records)
    {
        if (version >= OpenTune::AraContentArchive::kVersion)
        {
            const auto idLength = record.archivedId.getNumBytesAsUTF8();
            output.writeInt(static_cast<int>(idLength));
            output.write(record.archivedId.toRawUTF8(), idLength);
            output.writeInt(static_cast<int>(record.payload.getSize()));
            output.write(record.payload.getData(), record.payload.getSize());
        }
        else
        {
            output.writeString(record.archivedId);
            output.writeString(record.xml);
        }
    }
    return output.getMemoryBlock();
}

bool patchArchiveInt32(juce::MemoryBlock& bytes, size_t offset, int value)
{
    if (offset + sizeof(int32_t) > bytes.getSize())
        return false;
    auto* data = static_cast<juce::uint8*>(bytes.getData()) + offset;
    const auto bits = static_cast<juce::uint32>(value);
    data[0] = static_cast<juce::uint8>(bits);
    data[1] = static_cast<juce::uint8>(bits >> 8);
    data[2] = static_cast<juce::uint8>(bits >> 16);
    data[3] = static_cast<juce::uint8>(bits >> 24);
    return true;
}

bool archivedNotesEqual(const std::vector<OpenTune::Note>& lhs,
                        const std::vector<OpenTune::Note>& rhs,
                        bool compareEq)
{
    if (lhs.size() != rhs.size())
        return false;
    for (size_t index = 0; index < lhs.size(); ++index)
    {
        const auto& a = lhs[index];
        const auto& b = rhs[index];
        if (a.startTime != b.startTime || a.endTime != b.endTime
            || a.pitch != b.pitch || a.originalPitch != b.originalPitch
            || a.pitchOffset != b.pitchOffset || a.retuneSpeed != b.retuneSpeed
            || a.pitchDriftScale != b.pitchDriftScale || a.vibratoDepth != b.vibratoDepth
            || a.vibratoRate != b.vibratoRate || a.outputGainDb != b.outputGainDb
            || a.isVoiced != b.isVoiced)
            return false;
        if (compareEq)
        {
            if (a.eq != b.eq)
                return false;
        }
        else if (a.eq.has_value())
            return false;
    }
    return true;
}

bool archivedCurveEqual(const std::shared_ptr<const OpenTune::PitchCurve>& lhs,
                        const std::shared_ptr<const OpenTune::PitchCurve>& rhs)
{
    if (lhs == nullptr || rhs == nullptr)
        return lhs == rhs;
    const auto a = lhs->getSnapshot();
    const auto b = rhs->getSnapshot();
    if (a->getHopSize() != b->getHopSize() || a->getSampleRate() != b->getSampleRate()
        || a->getOriginalF0() != b->getOriginalF0()
        || a->getOriginalEnergy() != b->getOriginalEnergy())
        return false;
    const auto& aErased = a->getErasedRanges();
    const auto& bErased = b->getErasedRanges();
    if (aErased.size() != bErased.size())
        return false;
    for (size_t index = 0; index < aErased.size(); ++index)
        if (aErased[index].startFrame != bErased[index].startFrame
            || aErased[index].endFrameExclusive != bErased[index].endFrameExclusive)
            return false;
    const auto& aSegments = a->getCorrectionSegments();
    const auto& bSegments = b->getCorrectionSegments();
    if (aSegments.size() != bSegments.size())
        return false;
    for (size_t index = 0; index < aSegments.size(); ++index)
    {
        const auto& x = aSegments[index];
        const auto& y = bSegments[index];
        if (x.startFrame != y.startFrame || x.endFrame != y.endFrame
            || x.source != y.source || x.f0Data != y.f0Data || x.baseF0Data != y.baseF0Data
            || x.parameterSnapshot.retuneSpeed != y.parameterSnapshot.retuneSpeed
            || x.parameterSnapshot.vibratoDepth != y.parameterSnapshot.vibratoDepth
            || x.parameterSnapshot.vibratoRate != y.parameterSnapshot.vibratoRate
            || x.parameterSnapshot.pitchDriftScale != y.parameterSnapshot.pitchDriftScale
            || x.parameterSnapshot.parametersAuthored != y.parameterSnapshot.parametersAuthored)
            return false;
    }
    return true;
}

bool archivedTimeGridEqual(const std::shared_ptr<const OpenTune::TimeGridSnapshot>& lhs,
                           const std::shared_ptr<const OpenTune::TimeGridSnapshot>& rhs)
{
    if (lhs == nullptr || rhs == nullptr)
        return lhs == rhs;
    const auto& a = lhs->handles();
    const auto& b = rhs->handles();
    if (a.size() != b.size() || lhs->isIdentity() != rhs->isIdentity())
        return false;
    for (size_t index = 0; index < a.size(); ++index)
        if (a[index].id != b[index].id
            || a[index].source_seconds != b[index].source_seconds
            || a[index].output_seconds != b[index].output_seconds
            || a[index].kind != b[index].kind
            || a[index].confidence != b[index].confidence)
            return false;
    return true;
}

bool archivedContentEqual(const OpenTune::ContentState& actual,
                          const OpenTune::ContentState& expected,
                          bool compareEq,
                          bool compareReferenceFeatures = true)
{
    if (actual.sourceWindow.sourcePersistentId != expected.sourceWindow.sourcePersistentId
        || actual.sourceWindow.sourceStartSeconds != expected.sourceWindow.sourceStartSeconds
        || actual.sourceWindow.sourceEndSeconds != expected.sourceWindow.sourceEndSeconds
        || actual.notesRevision != expected.notesRevision
        || actual.pitchRevision != expected.pitchRevision
        || actual.timeGridRevision != expected.timeGridRevision
        || actual.noteTopologyInitialized != expected.noteTopologyInitialized
        || !archivedNotesEqual(actual.notes, expected.notes, compareEq)
        || !(actual.volumeEnvelope == expected.volumeEnvelope)
        || !(actual.pitchShiftSettings == expected.pitchShiftSettings)
        || !archivedTimeGridEqual(actual.timeGrid, expected.timeGrid)
        || actual.analysis.analysisRevision != expected.analysis.analysisRevision
        || actual.analysis.originalF0State != expected.analysis.originalF0State
        || actual.analysis.detectedKey.root != expected.analysis.detectedKey.root
        || actual.analysis.detectedKey.scale != expected.analysis.detectedKey.scale
        || actual.analysis.detectedKey.confidence != expected.analysis.detectedKey.confidence
        || actual.analysis.detectedKey.origin != expected.analysis.detectedKey.origin
        || actual.analysis.silentGaps.size() != expected.analysis.silentGaps.size()
        || !std::equal(actual.analysis.silentGaps.begin(), actual.analysis.silentGaps.end(),
                       expected.analysis.silentGaps.begin(),
                       [](const OpenTune::SilentGap& x, const OpenTune::SilentGap& y) { return x == y; })
        || !archivedCurveEqual(actual.analysis.pitchCurve, expected.analysis.pitchCurve))
        return false;
    if (compareReferenceFeatures)
        return actual.analysis.referenceFeatures.status == expected.analysis.referenceFeatures.status
            && actual.analysis.referenceFeatures.inputFingerprint
                == expected.analysis.referenceFeatures.inputFingerprint
            && actual.analysis.referenceFeatures.onsetSeconds
                == expected.analysis.referenceFeatures.onsetSeconds;
    return true;
}

// Reshape a V10 record into the form a V<10 reader expects: no V9 explicit
// source end, no V5+ structured EQ, no V10 continuation attribute / input stamp.
bool downgradeContentArchiveRecordXml(juce::XmlElement& root, int version)
{
    auto* sourceWindow = root.getChildByName("SourceWindow");
    auto* editable = root.getChildByName("EditableContent");
    auto* analysis = root.getChildByName("AnalysisState");
    if (sourceWindow == nullptr || editable == nullptr || analysis == nullptr)
        return false;

    if (version < 9)
    {
        if (!sourceWindow->hasAttribute("endSeconds"))
            return false;
        const double startSeconds = sourceWindow->getDoubleAttribute("startSeconds");
        const double endSeconds = sourceWindow->getDoubleAttribute("endSeconds");
        sourceWindow->removeAttribute("endSeconds");
        sourceWindow->setAttribute("durationSeconds",
            juce::String(endSeconds - startSeconds, std::numeric_limits<double>::max_digits10 - 1, true));
    }

    for (auto* note : editable->getChildWithTagNameIterator("Note"))
    {
        auto* eq = note->getChildByName("EqSettings");
        if (eq == nullptr)
            continue;
        if (version < 5)
        {
            note->removeChildElement(eq, true);
            continue;
        }
        if (version >= 6)
            continue;

        // V5 legacy: the eight scalar fields the reader migrates back to five
        // fixed filters.
        double lowCutFrequencyHz = 0.0;
        double lowShelfFrequencyHz = 0.0;
        double lowShelfGainDb = 0.0;
        double peakFrequencyHz = 0.0;
        double peakGainDb = 0.0;
        double highShelfFrequencyHz = 0.0;
        double highShelfGainDb = 0.0;
        double highCutFrequencyHz = 0.0;
        for (auto* filter : eq->getChildWithTagNameIterator("Filter"))
        {
            const double frequencyHz = filter->getDoubleAttribute("frequencyHz");
            const double gainDb = filter->getDoubleAttribute("gainDb");
            switch (filter->getIntAttribute("type"))
            {
            case 0: lowCutFrequencyHz = frequencyHz; break;
            case 1: lowShelfFrequencyHz = frequencyHz; lowShelfGainDb = gainDb; break;
            case 2: peakFrequencyHz = frequencyHz; peakGainDb = gainDb; break;
            case 3: highShelfFrequencyHz = frequencyHz; highShelfGainDb = gainDb; break;
            case 4: highCutFrequencyHz = frequencyHz; break;
            default: return false;
            }
        }
        while (auto* filter = eq->getChildElement(0))
            eq->removeChildElement(filter, true);
        eq->setAttribute("lowCutFrequencyHz", lowCutFrequencyHz);
        eq->setAttribute("lowShelfFrequencyHz", lowShelfFrequencyHz);
        eq->setAttribute("lowShelfGainDb", lowShelfGainDb);
        eq->setAttribute("peakFrequencyHz", peakFrequencyHz);
        eq->setAttribute("peakGainDb", peakGainDb);
        eq->setAttribute("highShelfFrequencyHz", highShelfFrequencyHz);
        eq->setAttribute("highShelfGainDb", highShelfGainDb);
        eq->setAttribute("highCutFrequencyHz", highCutFrequencyHz);
    }

    const bool continuation = analysis->getStringAttribute("analysisContinuationPending") == "1";
    analysis->removeAttribute("analysisContinuationPending");
    if (continuation)
        analysis->setAttribute("originalF0State", static_cast<int>(OpenTune::OriginalF0State::Extracting));
    for (const char* attribute : {"sourcePersistentId", "sourceSampleGeneration", "sourceSampleRate",
                                  "numSamples", "numChannels"})
        analysis->removeAttribute(attribute);

    return true;
}

bool runContentArchiveVersionRegression(ARA::Host::DocumentController& documentController,
                                        HostArchiving& archiving,
                                        OpenTune::OpenTuneDocumentController& controller,
                                        ARA::ARARegionSequenceRef regionSequence,
                                        HostAudioAccess& audioAccess)
{
    bool passed = true;
    const auto expect = [&passed](bool condition, const char* name)
    {
        passed = check(condition, name) && passed;
        return condition;
    };

    ARA::ARAPersistentID sourceId = "content-archive-source";
    ARA::ARAPersistentID pendingModificationId = "content-archive-pending";
    ARA::ARAPersistentID readyModificationId = "content-archive-ready";

    ARA::ARAAudioSourceProperties sourceProperties {};
    sourceProperties.structSize = sizeof (sourceProperties);
    sourceProperties.persistentID = sourceId;
    sourceProperties.sampleCount = 9600;
    sourceProperties.sampleRate = 48000.0;
    sourceProperties.channelCount = 1;

    ARA::ARAAudioModificationProperties pendingProperties {};
    pendingProperties.structSize = sizeof (pendingProperties);
    pendingProperties.persistentID = pendingModificationId;
    auto readyProperties = pendingProperties;
    readyProperties.persistentID = readyModificationId;

    ARA::ARAPlaybackRegionProperties regionProperties {};
    regionProperties.structSize = sizeof (regionProperties);
    regionProperties.regionSequenceRef = regionSequence;
    regionProperties.startInModificationTime = 0.0;
    regionProperties.durationInModificationTime = 0.2;
    regionProperties.startInPlaybackTime = 0.0;
    regionProperties.durationInPlaybackTime = 0.2;

    documentController.beginEditing();
    const auto source = documentController.createAudioSource(nullptr, &sourceProperties);
    const auto pendingModification =
        documentController.createAudioModification(source, nullptr, &pendingProperties);
    const auto readyModification =
        documentController.createAudioModification(source, nullptr, &readyProperties);
    const auto pendingRegion =
        documentController.createPlaybackRegion(pendingModification, nullptr, &regionProperties);
    const auto readyRegion =
        documentController.createPlaybackRegion(readyModification, nullptr, &regionProperties);
    documentController.endEditing();
    if (!expect(source != nullptr && pendingModification != nullptr && readyModification != nullptr
                    && pendingRegion != nullptr && readyRegion != nullptr,
                "content_archive_fixture_graph_failed"))
        return false;

    documentController.enableAudioSourceSamplesAccess(source, true);

    const std::vector<juce::ARAPlaybackRegion*> pendingRegions{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(pendingRegion)};
    const std::vector<juce::ARAPlaybackRegion*> readyRegions{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(readyRegion)};
    const auto pendingKey = controller.getPlaybackRegionProjectionsFor(pendingRegions)[0].contentKey;
    const auto readyKey = controller.getPlaybackRegionProjectionsFor(readyRegions)[0].contentKey;

    const int fixtureMessageReads = audioAccess.messageThreadReads.load();
    const int fixtureReads = audioAccess.readCalls.load();
    if (!expect(controller.requestReadAudioForPlaybackRegion(pendingRegions[0]) == 1
                    && controller.requestReadAudioForPlaybackRegion(readyRegions[0]) == 1,
                "content_archive_fixture_birth_failed"))
        return false;
    OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
    expect(audioAccess.readCalls.load() - fixtureReads == 1
               && audioAccess.messageThreadReads.load() == fixtureMessageReads,
           "content_archive_fixture_source_read_not_single_off_thread");

    // Canonical five-band EQ. The values match the V5 legacy migration exactly
    // so a V5 record restores to the same five bands.
    const auto canonicalEq = []
    {
        OpenTune::EqSettings eq;
        eq.active = true;
        eq.filters = {
            { OpenTune::EqFilterType::LowCut, 80.0f, 0.0f, 0.707f, 0 },
            { OpenTune::EqFilterType::LowShelf, 500.0f, 3.5f, 2.0f, 1 },
            { OpenTune::EqFilterType::Peak, 3000.0f, -2.5f, 2.0f, 2 },
            { OpenTune::EqFilterType::HighShelf, 8000.0f, 1.5f, 2.0f, 3 },
            { OpenTune::EqFilterType::HighCut, 12000.0f, 0.0f, 0.707f, 4 }
        };
        return eq;
    }();
    if (!expect(canonicalEq.isValid(), "content_archive_fixture_eq_invalid"))
        return false;

    std::vector<OpenTune::Note> fixtureNotes(2);
    fixtureNotes[0].startTime = 0.02;
    fixtureNotes[0].endTime = 0.06;
    fixtureNotes[0].pitch = 62.0f;
    fixtureNotes[0].originalPitch = 60.5f;
    fixtureNotes[0].pitchOffset = 1.5f;
    fixtureNotes[0].retuneSpeed = 0.35f;
    fixtureNotes[0].pitchDriftScale = 1.25f;
    fixtureNotes[0].vibratoDepth = 0.4f;
    fixtureNotes[0].vibratoRate = 5.5f;
    fixtureNotes[0].isVoiced = true;
    fixtureNotes[0].eq = canonicalEq;
    fixtureNotes[1].startTime = 0.1;
    fixtureNotes[1].endTime = 0.16;
    fixtureNotes[1].pitch = 58.0f;
    fixtureNotes[1].originalPitch = 57.0f;
    fixtureNotes[1].pitchOffset = 1.0f;
    fixtureNotes[1].retuneSpeed = 0.5f;
    fixtureNotes[1].pitchDriftScale = 0.9f;
    fixtureNotes[1].vibratoDepth = 0.2f;
    fixtureNotes[1].vibratoRate = 6.0f;
    fixtureNotes[1].isVoiced = false;

    constexpr float kFixtureGainDb = -1.5f;
    const auto fixtureEnvelope = OpenTune::AutomationLane::fromSnapshot({{0.0, kFixtureGainDb}});
    const std::vector<float> fixtureF0(64, 220.0f);
    std::vector<float> fixtureEnergy(64);
    for (size_t index = 0; index < fixtureEnergy.size(); ++index)
        fixtureEnergy[index] = 0.25f + static_cast<float>(index) * 0.0125f;
    const std::vector<float> fixtureSegmentF0{440.0f, 442.5f, 445.0f, 447.5f,
                                              450.0f, 452.5f, 455.0f, 457.5f};
    const std::vector<float> fixtureSegmentBaseF0{220.0f, 221.5f, 223.0f, 224.5f,
                                                  226.0f, 227.5f, 229.0f, 230.5f};

    OpenTune::PitchCorrectionSegment fixtureSegment;
    fixtureSegment.startFrame = 8;
    fixtureSegment.endFrame = 16;
    fixtureSegment.f0Data = fixtureSegmentF0;
    fixtureSegment.baseF0Data = fixtureSegmentBaseF0;
    fixtureSegment.source = OpenTune::PitchCorrectionSegment::Source::HandDraw;

    auto fixtureCurve = std::make_shared<OpenTune::PitchCurve>();
    fixtureCurve->replaceOriginalAnalysis(fixtureF0, fixtureEnergy, 160, 16000.0);
    fixtureCurve->replaceCorrectionSegments({fixtureSegment});
    fixtureCurve->replaceErasedRangesInRange(0, 64, {{32, 40}});

    // The pending record archives a continuation: notes + EQ, a hand-drawn
    // correction layer with base F0, an erased range, and Extracting as the
    // archived analysis state (written as NotRequested + continuation flag).
    // The ready record archives a Ready F0 with its input stamp. Topology is
    // initialized first so no note generation runs for the ready record.
    expect(controller.applyContentToModification(pendingKey, fixtureNotes, nullptr),
           "content_archive_fixture_notes_failed");
    expect(controller.applyVolumeEnvelopeToModification(pendingKey, fixtureEnvelope),
           "content_archive_fixture_envelope_failed");
    expect(controller.applyOriginalF0ToModification(pendingKey, fixtureCurve),
           "content_archive_fixture_f0_failed");
    expect(controller.applyOriginalF0StateToModification(pendingKey, OpenTune::OriginalF0State::Extracting),
           "content_archive_fixture_pending_failed");
    expect(controller.applyContentToModification(
               readyKey, std::vector<OpenTune::Note>{}, nullptr),
           "content_archive_fixture_ready_topology_failed");
    expect(controller.applyOriginalF0ToModification(readyKey, fixtureCurve),
           "content_archive_fixture_ready_f0_failed");

    // Modification-only store: the filter carries modification refs only, so
    // the stream holds exactly the two modification records.
    const std::vector<ARA::ARAAudioModificationRef> storeRefs{pendingModification, readyModification};
    ARA::ARAStoreObjectsFilter storeFilter {};
    storeFilter.structSize = sizeof (storeFilter);
    storeFilter.documentData = ARA::kARAFalse;
    storeFilter.audioModificationRefsCount = static_cast<ARA::ARASize>(storeRefs.size());
    storeFilter.audioModificationRefs = storeRefs.data();

    // The harness owns one archiving controller per host instance; archive
    // bytes always live in that instance's buffer.
    const auto storeFixtureStream = [&]
    {
        archiving.bytes.setSize(0);
        if (!documentController.storeObjectsToArchive(
                reinterpret_cast<ARA::ARAArchiveWriterHostRef>(&archiving), &storeFilter))
            return juce::MemoryBlock();
        return archiving.bytes;
    };

    const juce::MemoryBlock v11Stream = storeFixtureStream();
    int storedVersion = 0;
    std::vector<ContentArchiveRecord> v11Records;
    if (!expect(!v11Stream.isEmpty()
                    && parseContentArchiveStream(v11Stream, storedVersion, v11Records)
                    && storedVersion == OpenTune::AraContentArchive::kVersion
                    && v11Records.size() == 2,
                "content_archive_stream_invalid"))
        return false;
    if (!expect(v11Records[0].archivedId == juce::String(pendingModificationId)
                    && v11Records[1].archivedId == juce::String(readyModificationId),
                "content_archive_stream_record_ids_mismatch"))
        return false;

    auto v11Pending =
        OpenTune::AraContentArchive::restoreAudioModificationContentBinary(v11Records[0].payload);
    auto v11Ready =
        OpenTune::AraContentArchive::restoreAudioModificationContentBinary(v11Records[1].payload);
    if (!expect(v11Pending.has_value() && v11Ready.has_value(),
                "content_archive_v11_binary_decode_failed"))
        return false;
    const auto payloadWindow = [](const OpenTune::AraContentArchive::ArchivedSourceWindow& window)
    {
        return OpenTune::SourceWindow{0, window.sourcePersistentId,
                                      window.startSeconds, window.endSeconds};
    };
    v11Pending->content.sourceWindow = payloadWindow(v11Pending->window);
    v11Ready->content.sourceWindow = payloadWindow(v11Ready->window);
    expect(v11Pending->window.sourcePersistentId == juce::String(sourceId)
               && std::abs(v11Pending->window.startSeconds) < 1.0e-12
               && std::abs(v11Pending->window.endSeconds - 0.2) < 1.0e-12
               && v11Ready->window.sourcePersistentId == juce::String(sourceId),
           "content_archive_v11_source_window_mismatch");

    const auto expectRestoredNotes = [&](const std::vector<OpenTune::Note>& notes, int version)
    {
        bool ok = notes.size() == fixtureNotes.size();
        for (size_t index = 0; ok && index < notes.size(); ++index)
        {
            const auto& actual = notes[index];
            const auto& expected = fixtureNotes[index];
            ok = actual.startTime == expected.startTime
                && actual.endTime == expected.endTime
                && actual.pitch == expected.pitch
                && actual.originalPitch == expected.originalPitch
                && actual.pitchOffset == expected.pitchOffset
                && actual.retuneSpeed == expected.retuneSpeed
                && actual.pitchDriftScale == expected.pitchDriftScale
                && actual.vibratoDepth == expected.vibratoDepth
                && actual.vibratoRate == expected.vibratoRate
                && actual.isVoiced == expected.isVoiced
                && actual.outputGainDb == kFixtureGainDb;
            if (version >= 5 && expected.eq.has_value())
                ok = ok && actual.eq.has_value() && *actual.eq == canonicalEq;
            else
                ok = ok && !actual.eq.has_value();
        }
        return ok;
    };

    const auto expectPendingContent = [&](const OpenTune::ContentState& content,
                                          bool continuationPending,
                                          const std::optional<OpenTune::AraContentArchive::ArchivedF0InputStamp>& stamp,
                                          int version)
    {
        expect(expectRestoredNotes(content.notes, version),
               "content_archive_restored_notes_mismatch");
        expect(content.volumeEnvelope == fixtureEnvelope,
               "content_archive_restored_envelope_mismatch");
        expect(content.noteTopologyInitialized,
               "content_archive_restored_topology_mismatch");
        const auto curve = content.analysis.pitchCurve != nullptr
            ? content.analysis.pitchCurve->getSnapshot()
            : nullptr;
        if (!expect(curve != nullptr, "content_archive_restored_curve_missing"))
            return;
        const auto& segments = curve->getCorrectionSegments();
        const bool correctionOk = curve->getOriginalF0() == fixtureF0
            && curve->getOriginalEnergy() == fixtureEnergy
            && curve->getHopSize() == 160
            && curve->getSampleRate() == 16000.0
            && curve->getErasedRanges().size() == 1
            && curve->getErasedRanges()[0].startFrame == 32
            && curve->getErasedRanges()[0].endFrameExclusive == 40
            && segments.size() == 1
            && segments[0].startFrame == 8
            && segments[0].endFrame == 16
            && segments[0].source == OpenTune::PitchCorrectionSegment::Source::HandDraw
            && segments[0].f0Data == fixtureSegmentF0
            && segments[0].baseF0Data == fixtureSegmentBaseF0;
        expect(correctionOk, "content_archive_restored_correction_layer_mismatch");
        expect(continuationPending
                   && content.analysis.originalF0State == OpenTune::OriginalF0State::NotRequested,
               "content_archive_continuation_marker_mismatch");
        expect(!stamp.has_value(), "content_archive_pending_stamp_unexpected");
    };

    const auto expectReadyContent = [&](const OpenTune::ContentState& content,
                                        bool continuationPending,
                                        const std::optional<OpenTune::AraContentArchive::ArchivedF0InputStamp>& stamp,
                                        const OpenTune::AraContentArchive::ArchivedSourceWindow& window,
                                        int version)
    {
        const auto curve = content.analysis.pitchCurve != nullptr
            ? content.analysis.pitchCurve->getSnapshot()
            : nullptr;
        expect(content.notes.empty()
                   && content.analysis.originalF0State == OpenTune::OriginalF0State::Ready
                   && !continuationPending
                   && curve != nullptr && curve->getOriginalF0() == fixtureF0
                   && curve->getOriginalEnergy() == fixtureEnergy
                   && curve->getHopSize() == 160
                   && curve->getSampleRate() == 16000.0,
               "content_archive_ready_content_mismatch");
        if (version >= OpenTune::AraContentArchive::kVersionF0Continuation)
        {
            expect(stamp.has_value()
                       && stamp->sourcePersistentId == juce::String(sourceId)
                       && stamp->sourceContentVersion == 0
                       && stamp->sourceSampleRate == 48000.0
                       && stamp->numSamples == 9600
                       && stamp->numChannels == 1
                       && std::abs(stamp->sourceStartSeconds - window.startSeconds) < 1.0e-12
                       && std::abs(stamp->sourceEndSeconds - window.endSeconds) < 1.0e-12,
                   "content_archive_ready_stamp_mismatch");
        }
        else
        {
            expect(!stamp.has_value(), "content_archive_legacy_stamp_not_empty");
        }
    };

    expectPendingContent(v11Pending->content, v11Pending->analysisContinuationPending,
                         v11Pending->originalF0InputStamp,
                         OpenTune::AraContentArchive::kVersion);
    expectReadyContent(v11Ready->content, v11Ready->analysisContinuationPending,
                       v11Ready->originalF0InputStamp, v11Ready->window,
                       OpenTune::AraContentArchive::kVersion);

    // Legacy V10 XML fixture generated test-only from the V11 payloads; the
    // production archive module keeps only the XML read path.
    std::vector<ContentArchiveRecord> v10XmlRecords(2);
    {
        const auto writeV10Xml = [&](const ContentArchiveRecord& sourceRecord,
                                     const OpenTune::AraContentArchive::RestoredPayload& payload,
                                     ContentArchiveRecord& target)
        {
            target.archivedId = sourceRecord.archivedId;
            juce::XmlElement root("AudioModificationContent");
            OpenTune::AraContentArchiveLegacyFixture::serializeAudioModificationContentXml(
                payload.content, payload.analysisContinuationPending,
                payload.originalF0InputStamp, root);
            target.xml = root.toString();
        };
        writeV10Xml(v11Records[0], *v11Pending, v10XmlRecords[0]);
        writeV10Xml(v11Records[1], *v11Ready, v10XmlRecords[1]);
    }

    // V3-V10 legacy XML fixture restore: every version gate resolves to the
    // same user content as the V11 binary payload.
    for (int version = 3; version <= OpenTune::AraContentArchive::kVersionF0Continuation; ++version)
    {
        std::vector<ContentArchiveRecord> versionRecords = v10XmlRecords;
        if (version < OpenTune::AraContentArchive::kVersionF0Continuation)
        {
            bool downgradeOk = true;
            for (auto& record : versionRecords)
            {
                auto root = juce::XmlDocument::parse(record.xml);
                if (root == nullptr || !downgradeContentArchiveRecordXml(*root, version))
                {
                    downgradeOk = false;
                    break;
                }
                record.xml = root->toString();
            }
            if (!expect(downgradeOk, "content_archive_downgrade_failed"))
                return false;
        }

        {
            auto root = juce::XmlDocument::parse(versionRecords[0].xml);
            if (!expect(root != nullptr, "content_archive_pending_record_xml_invalid"))
                return false;
            const auto archivedWindow =
                OpenTune::AraContentArchive::readArchivedSourceWindow(*root, version);
            if (!expect(archivedWindow.has_value()
                            && archivedWindow->sourcePersistentId == juce::String(sourceId)
                            && std::abs(archivedWindow->startSeconds) < 1.0e-12
                            && std::abs(archivedWindow->endSeconds - 0.2) < 1.0e-12,
                        "content_archive_source_window_mismatch"))
                return false;
            auto restored = OpenTune::AraContentArchive::restoreAudioModificationContent(
                *root,
                OpenTune::SourceWindow{0, archivedWindow->sourcePersistentId,
                                       archivedWindow->startSeconds,
                                       archivedWindow->endSeconds},
                version);
            if (!expect(restored.has_value(), "content_archive_pending_restore_rejected"))
                return false;
            expect(archivedContentEqual(restored->content, v11Pending->content, version >= 5),
                   "content_archive_legacy_pending_content_mismatch");
            expectPendingContent(restored->content, restored->analysisContinuationPending,
                                 restored->originalF0InputStamp, version);
        }

        {
            auto root = juce::XmlDocument::parse(versionRecords[1].xml);
            if (!expect(root != nullptr, "content_archive_ready_record_xml_invalid"))
                return false;
            const auto archivedWindow =
                OpenTune::AraContentArchive::readArchivedSourceWindow(*root, version);
            if (!expect(archivedWindow.has_value(), "content_archive_source_window_missing"))
                return false;
            auto restored = OpenTune::AraContentArchive::restoreAudioModificationContent(
                *root,
                OpenTune::SourceWindow{0, archivedWindow->sourcePersistentId,
                                       archivedWindow->startSeconds,
                                       archivedWindow->endSeconds},
                version);
            if (!expect(restored.has_value(), "content_archive_ready_restore_rejected"))
                return false;
            expect(archivedContentEqual(restored->content, v11Ready->content, true),
                   "content_archive_legacy_ready_content_mismatch");
            expectReadyContent(restored->content, restored->analysisContinuationPending,
                               restored->originalF0InputStamp, *archivedWindow, version);
        }
    }

    const ARA::ARAPersistentID bothModificationIds[2]{pendingModificationId, readyModificationId};
    const auto applyRestore = [&](const juce::MemoryBlock& bytes,
                                  ARA::ARASize modificationCount,
                                  const ARA::ARAPersistentID* modificationIds,
                                  OpenTune::OriginalF0State& pendingStateDuringRestore,
                                  OpenTune::OriginalF0State& readyStateDuringRestore)
    {
        ARA::ARARestoreObjectsFilter filter {};
        filter.structSize = sizeof (filter);
        filter.documentData = ARA::kARAFalse;
        filter.audioSourceIDsCount = 1;
        filter.audioSourceArchiveIDs = &sourceId;
        filter.audioModificationIDsCount = modificationCount;
        filter.audioModificationArchiveIDs = modificationIds;
        archiving.bytes = bytes;
        const int readsBefore = audioAccess.readCalls.load();
        documentController.beginEditing();
        const bool restored = documentController.restoreObjectsFromArchive(
            reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&archiving), &filter);
        pendingStateDuringRestore = controller.readOriginalF0State(pendingKey);
        readyStateDuringRestore = controller.readOriginalF0State(readyKey);
        documentController.endEditing();
        OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(controller);
        expect(audioAccess.readCalls.load() == readsBefore,
               "content_archive_restore_reread_source");
        return restored;
    };

    const auto perturbFixture = [&]
    {
        return expect(controller.applyContentToModification(
                          pendingKey, std::vector<OpenTune::Note>{}, nullptr)
                          && controller.applyVolumeEnvelopeToModification(
                              pendingKey, OpenTune::AutomationLane{})
                          && controller.applyOriginalF0StateToModification(
                              pendingKey, OpenTune::OriginalF0State::NotRequested)
                          && controller.applyContentToModification(
                              readyKey, std::vector<OpenTune::Note>{}, nullptr)
                          && controller.applyOriginalF0StateToModification(
                              readyKey, OpenTune::OriginalF0State::NotRequested),
                      "content_archive_fixture_perturb_failed");
    };

    const auto storeFixtureRecords = [&](std::vector<ContentArchiveRecord>& records)
    {
        const auto stream = storeFixtureStream();
        int version = 0;
        return !stream.isEmpty()
            && parseContentArchiveStream(stream, version, records)
            && version == OpenTune::AraContentArchive::kVersion && records.size() == 2;
    };

    // Host path at V11: the restored continuation stays NotRequested and the
    // ready record adopts its archived F0 through the matching stamp.
    OpenTune::OriginalF0State pendingStateDuringRestore = OpenTune::OriginalF0State::Failed;
    OpenTune::OriginalF0State readyStateDuringRestore = OpenTune::OriginalF0State::Failed;
    if (!perturbFixture())
        return false;
    expect(applyRestore(v11Stream, 2, bothModificationIds,
                        pendingStateDuringRestore, readyStateDuringRestore),
           "content_archive_v11_host_restore_failed");
    expect(pendingStateDuringRestore == OpenTune::OriginalF0State::NotRequested
               && readyStateDuringRestore == OpenTune::OriginalF0State::Ready,
           "content_archive_v11_host_restore_state_mismatch");

    std::vector<ContentArchiveRecord> oneShotRecords;
    if (!expect(storeFixtureRecords(oneShotRecords), "content_archive_oneshot_store_failed"))
        return false;
    {
        const auto pendingPayload =
            OpenTune::AraContentArchive::restoreAudioModificationContentBinary(oneShotRecords[0].payload);
        const auto readyPayload =
            OpenTune::AraContentArchive::restoreAudioModificationContentBinary(oneShotRecords[1].payload);
        expect(pendingPayload.has_value()
                   && pendingPayload->analysisContinuationPending
                   && pendingPayload->content.analysis.originalF0State
                       == OpenTune::OriginalF0State::NotRequested,
               "content_archive_v11_continuation_not_rearmed");
        expect(readyPayload.has_value()
                   && !readyPayload->analysisContinuationPending
                   && readyPayload->originalF0InputStamp.has_value(),
               "content_archive_v11_stamp_not_adopted");
    }

    // Legacy host path at V3: the Extracting migration arms the pending
    // continuation, and the stampless Ready record counts as a mismatch in the
    // existing apply loop (analysis cleared, re-analysis armed).
    std::vector<ContentArchiveRecord> legacyRecords = v10XmlRecords;
    {
        bool downgradeOk = true;
        for (auto& record : legacyRecords)
        {
            auto root = juce::XmlDocument::parse(record.xml);
            if (root == nullptr || !downgradeContentArchiveRecordXml(*root, 3))
            {
                downgradeOk = false;
                break;
            }
            record.xml = root->toString();
        }
        if (!expect(downgradeOk, "content_archive_legacy_downgrade_failed"))
            return false;
    }
    const auto legacyStream = buildContentArchiveStream(3, legacyRecords);
    if (!perturbFixture())
        return false;
    expect(applyRestore(legacyStream, 2, bothModificationIds,
                        pendingStateDuringRestore, readyStateDuringRestore),
           "content_archive_legacy_host_restore_failed");
    expect(pendingStateDuringRestore == OpenTune::OriginalF0State::NotRequested,
           "content_archive_legacy_continuation_migration_mismatch");
    std::vector<ContentArchiveRecord> legacyRestoredRecords;
    if (!expect(storeFixtureRecords(legacyRestoredRecords),
                "content_archive_legacy_restore_store_failed"))
        return false;
    {
        const auto pendingPayload =
            OpenTune::AraContentArchive::restoreAudioModificationContentBinary(legacyRestoredRecords[0].payload);
        const auto readyPayload =
            OpenTune::AraContentArchive::restoreAudioModificationContentBinary(legacyRestoredRecords[1].payload);
        expect(pendingPayload.has_value()
                   && pendingPayload->analysisContinuationPending
                   && pendingPayload->content.analysis.originalF0State
                       == OpenTune::OriginalF0State::NotRequested,
               "content_archive_legacy_continuation_not_rearmed");
        expect(readyPayload.has_value()
                   && readyPayload->analysisContinuationPending
                   && !readyPayload->originalF0InputStamp.has_value(),
               "content_archive_legacy_stamp_mismatch_not_applied");
    }

    // Modification-only restore scope: a filter listing one modification
    // restores that record, skips the unmatched payload and leaves the other
    // modification untouched.
    if (!perturbFixture())
        return false;
    std::vector<ContentArchiveRecord> pendingOnlyBaseline;
    if (!expect(storeFixtureRecords(pendingOnlyBaseline),
                "content_archive_pending_only_baseline_failed"))
        return false;
    const ARA::ARAPersistentID pendingOnlyIds[1]{pendingModificationId};
    archiving.bytesRead.store(0);
    expect(applyRestore(v11Stream, 1, pendingOnlyIds,
                        pendingStateDuringRestore, readyStateDuringRestore),
           "content_archive_pending_only_restore_failed");
    const auto pendingOnlyBytesRead = archiving.bytesRead.load();
    expect(pendingOnlyBytesRead > 0
               && pendingOnlyBytesRead < static_cast<uint64_t>(v11Stream.getSize()),
           "content_archive_pending_only_read_whole_stream");
    {
        const auto pendingSnapshot = controller.readContentSnapshot(pendingKey);
        expect(pendingSnapshot != nullptr && pendingSnapshot->notes.size() == fixtureNotes.size(),
               "content_archive_pending_only_restore_missing_notes");
        std::vector<ContentArchiveRecord> pendingOnlyAfter;
        if (!expect(storeFixtureRecords(pendingOnlyAfter),
                    "content_archive_pending_only_after_store_failed"))
            return false;
        expect(pendingOnlyAfter.size() == pendingOnlyBaseline.size()
                   && pendingOnlyAfter[1].payload == pendingOnlyBaseline[1].payload,
               "content_archive_pending_only_restore_touched_ready");
    }

    // Split restore: the same archive restored in two passes (pending, then
    // ready) converges to the one-shot result.
    const ARA::ARAPersistentID readyOnlyIds[1]{readyModificationId};
    expect(applyRestore(v11Stream, 1, readyOnlyIds,
                        pendingStateDuringRestore, readyStateDuringRestore),
           "content_archive_ready_only_restore_failed");
    expect(readyStateDuringRestore == OpenTune::OriginalF0State::Ready,
           "content_archive_ready_only_restore_state_mismatch");
    std::vector<ContentArchiveRecord> splitRecords;
    if (!expect(storeFixtureRecords(splitRecords), "content_archive_split_store_failed"))
        return false;
    expect(splitRecords[0].payload == oneShotRecords[0].payload
               && splitRecords[1].payload == oneShotRecords[1].payload,
           "content_archive_split_restore_diverged");

    // Corrupted records: a tampered V11 payload, trailing/truncated bytes or a
    // mismatched record count rejects the whole batch before any record lands.
    if (!perturbFixture())
        return false;
    std::vector<ContentArchiveRecord> corruptedBaseline;
    if (!expect(storeFixtureRecords(corruptedBaseline),
                "content_archive_corrupted_baseline_failed"))
        return false;

    const auto expectRestoreRejected = [&](const juce::MemoryBlock& stream, const char* name)
    {
        return expect(!applyRestore(stream, 2, bothModificationIds,
                                    pendingStateDuringRestore, readyStateDuringRestore),
                      name);
    };

    std::vector<ContentArchiveRecord> truncatedPayloadRecords = v11Records;
    truncatedPayloadRecords[1].payload.setSize(truncatedPayloadRecords[1].payload.getSize() - 1);
    expectRestoreRejected(buildContentArchiveStream(OpenTune::AraContentArchive::kVersion,
                                                    truncatedPayloadRecords),
                          "content_archive_v11_truncated_payload_not_rejected");
    {
        auto trailing = v11Stream;
        trailing.append("\0", 1);
        expectRestoreRejected(trailing, "content_archive_v11_trailing_bytes_not_rejected");
    }
    {
        auto truncatedStream = v11Stream;
        truncatedStream.setSize(truncatedStream.getSize() - 5);
        expectRestoreRejected(truncatedStream, "content_archive_v11_truncated_stream_not_rejected");
    }
    {
        const auto secondRecordPayloadLengthOffset = [&](const juce::MemoryBlock& stream)
        {
            juce::MemoryInputStream input(stream, false);
            input.readInt();
            input.readInt();
            input.readInt();
            int64_t offset = -1;
            for (int record = 0; record < 2; ++record)
            {
                const int idLength = input.readInt();
                input.setPosition(input.getPosition() + idLength);
                offset = input.getPosition();
                const int payloadLength = input.readInt();
                input.setPosition(input.getPosition() + payloadLength);
            }
            return offset;
        };
        auto lengthCorrupted = v11Stream;
        const auto offset = secondRecordPayloadLengthOffset(lengthCorrupted);
        if (!expect(offset >= 0
                        && patchArchiveInt32(lengthCorrupted, static_cast<size_t>(offset),
                                             (std::numeric_limits<int>::max)()),
                    "content_archive_v11_length_corruption_setup_failed"))
            return false;
        expectRestoreRejected(lengthCorrupted,
                              "content_archive_v11_payload_length_not_rejected");
    }
    {
        auto countTooSmall = v11Stream;
        if (!expect(patchArchiveInt32(countTooSmall, static_cast<size_t>(2 * sizeof(int32_t)), 1),
                    "content_archive_v11_count_setup_failed"))
            return false;
        expectRestoreRejected(countTooSmall,
                              "content_archive_v11_small_record_count_not_rejected");
    }
    {
        auto countHuge = v11Stream;
        if (!expect(patchArchiveInt32(countHuge, static_cast<size_t>(2 * sizeof(int32_t)),
                                      (std::numeric_limits<int>::max)()),
                    "content_archive_v11_count_setup_failed"))
            return false;
        expectRestoreRejected(countHuge,
                              "content_archive_v11_huge_record_count_not_rejected");
    }
    // Legacy XML corruption: the v3-v10 reader still rejects malformed records.
    {
        auto legacyCorruptRecords = v10XmlRecords;
        auto root = juce::XmlDocument::parse(legacyCorruptRecords[1].xml);
        auto* editable = root != nullptr ? root->getChildByName("EditableContent") : nullptr;
        if (!expect(editable != nullptr, "content_archive_legacy_corruption_setup_failed"))
            return false;
        root->removeChildElement(editable, true);
        legacyCorruptRecords[1].xml = root->toString();
        const auto legacyCorruptStream = buildContentArchiveStream(
            OpenTune::AraContentArchive::kVersionF0Continuation, legacyCorruptRecords);
        expectRestoreRejected(legacyCorruptStream,
                              "content_archive_legacy_corrupted_record_not_rejected");
    }
    {
        std::vector<ContentArchiveRecord> corruptedAfter;
        if (!expect(storeFixtureRecords(corruptedAfter),
                    "content_archive_corrupted_after_store_failed"))
            return false;
        const bool sameShape = corruptedAfter.size() == corruptedBaseline.size();
        expect(sameShape && corruptedAfter[0].payload == corruptedBaseline[0].payload,
               "content_archive_corrupted_record_landed_pending");
        expect(sameShape && corruptedAfter[1].payload == corruptedBaseline[1].payload,
               "content_archive_corrupted_record_landed_ready");
    }

    // No 4096-record hard limit: a V11 stream with >4096 unmatched records
    // restores successfully and skips every unmatched payload.
    {
        constexpr int syntheticCount = 5000;
        std::vector<ContentArchiveRecord> syntheticRecords;
        syntheticRecords.reserve(syntheticCount);
        for (int index = 0; index < syntheticCount; ++index)
        {
            ContentArchiveRecord record;
            record.archivedId = "synthetic-unmatched-" + juce::String(index);
            record.payload.setSize(1);
            syntheticRecords.push_back(std::move(record));
        }
        const auto syntheticStream =
            buildContentArchiveStream(OpenTune::AraContentArchive::kVersion, syntheticRecords);
        ARA::ARARestoreObjectsFilter filter {};
        filter.structSize = sizeof(filter);
        filter.documentData = ARA::kARAFalse;
        archiving.bytes = syntheticStream;
        archiving.bytesRead.store(0);
        documentController.beginEditing();
        const bool syntheticRestored = documentController.restoreObjectsFromArchive(
            reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&archiving), &filter);
        documentController.endEditing();
        expect(syntheticRestored, "content_archive_v11_record_count_limit_still_enforced");
    }

    documentController.enableAudioSourceSamplesAccess(source, false);
    documentController.beginEditing();
    documentController.destroyPlaybackRegion(pendingRegion);
    documentController.destroyPlaybackRegion(readyRegion);
    documentController.destroyAudioModification(pendingModification);
    documentController.destroyAudioModification(readyModification);
    documentController.destroyAudioSource(source);
    documentController.endEditing();

    // Archive V11 binary payload contract:
    // - kVersion stays 11
    // - every archived field round-trips, including F0/energy/baseF0 arrays
    // - ReferenceFeatures status/inputFingerprint/onsetSeconds round-trip
    // - status Extracting is transient and is not persisted
    // - the binary producer is always StandardAuto; any other producer value rejects
    //   the payload (the legacy XML reader keeps discarding unknown producers)
    {
        expect(OpenTune::AraContentArchive::kVersion == 11,
               "content_archive_version_must_stay_11");

        OpenTune::ContentState standardContent;
        standardContent.notesRevision = 1;
        standardContent.pitchRevision = 2;
        standardContent.timeGridRevision = 3;
        standardContent.pitchShiftSettings.semitone = 2;
        standardContent.pitchShiftSettings.cents = -15;

        OpenTune::Note editableNote;
        editableNote.startTime = 0.25;
        editableNote.endTime = 0.75;
        editableNote.pitch = 64.0f;
        editableNote.originalPitch = 64.0f;
        editableNote.pitchOffset = 1.5f;
        standardContent.notes.push_back(editableNote);

        standardContent.analysis.analysisRevision = 9;
        standardContent.analysis.originalF0State = OpenTune::OriginalF0State::Ready;
        auto pitchCurve = std::make_shared<OpenTune::PitchCurve>();
        pitchCurve->replaceOriginalAnalysis(
            {440.0f, 442.0f}, {0.5f, 0.6f}, 512, 16000.0);
        standardContent.analysis.pitchCurve = std::move(pitchCurve);
        standardContent.analysis.detectedKey.root = OpenTune::Key::D;
        standardContent.analysis.detectedKey.scale = OpenTune::Scale::Minor;
        standardContent.analysis.detectedKey.confidence = 0.75f;
        standardContent.analysis.detectedKey.origin = OpenTune::Origin::Automatic;
        OpenTune::SilentGap standardGap;
        standardGap.startSample = 100;
        standardGap.endSampleExclusive = 200;
        standardGap.minLevel_dB = -40.0f;
        standardContent.analysis.silentGaps.push_back(standardGap);

        standardContent.analysis.referenceFeatures.status = OpenTune::ReferenceFeatureStatus::Ready;
        standardContent.analysis.referenceFeatures.inputFingerprint = 123456789;
        standardContent.analysis.referenceFeatures.onsetSeconds = {0.25, 1.15};

        const OpenTune::SourceWindow restoreWindow{0, juce::String(sourceId), 0.0, 2.5};
        standardContent.sourceWindow = restoreWindow;

        // Archive restore requires an identity TimeGrid whose total duration matches the
        // source window within 1e-6 (see restoreAudioModificationContent).
        {
            OpenTune::TimeHandle clipStart;
            clipStart.id = 1;
            clipStart.kind = OpenTune::HandleKind::ClipStart;
            OpenTune::TimeHandle clipEnd;
            clipEnd.id = 2;
            clipEnd.kind = OpenTune::HandleKind::ClipEnd;
            clipEnd.source_seconds = restoreWindow.durationSeconds();
            clipEnd.output_seconds = restoreWindow.durationSeconds();
            standardContent.timeGrid =
                OpenTune::TimeGridSnapshot::makeFromHandles({clipStart, clipEnd});
        }
        if (!expect(standardContent.timeGrid != nullptr,
                    "reference_features_time_grid_setup_failed"))
            return false;

        juce::MemoryBlock standardPayload;
        if (!expect(OpenTune::AraContentArchive::serializeAudioModificationContentBinary(
                        standardContent, false, std::nullopt, standardPayload),
                    "reference_features_binary_serialize_failed"))
            return false;
        auto restoredStandard =
            OpenTune::AraContentArchive::restoreAudioModificationContentBinary(standardPayload);
        if (!expect(restoredStandard.has_value(), "reference_features_standard_auto_restore_failed"))
            return false;
        restoredStandard->content.sourceWindow = restoreWindow;
        expect(restoredStandard->window.sourcePersistentId == restoreWindow.sourcePersistentId
                   && restoredStandard->window.startSeconds == restoreWindow.sourceStartSeconds
                   && restoredStandard->window.endSeconds == restoreWindow.sourceEndSeconds,
               "reference_features_source_window_roundtrip_mismatch");
        expect(restoredStandard->content.analysis.referenceFeatures.status
                       == OpenTune::ReferenceFeatureStatus::Ready
                   && restoredStandard->content.analysis.referenceFeatures.inputFingerprint == 123456789
                   && restoredStandard->content.analysis.referenceFeatures.onsetSeconds
                       == std::vector<double>({0.25, 1.15})
                   && !restoredStandard->analysisContinuationPending
                   && !restoredStandard->originalF0InputStamp.has_value(),
               "reference_features_roundtrip_mismatch");
        expect(archivedContentEqual(restoredStandard->content, standardContent, true),
               "content_archive_v11_roundtrip_mismatch");

        // Binary payload rejection: truncated payload, out-of-bounds length and
        // non-finite numeric arrays.
        {
            auto truncatedPayload = standardPayload;
            truncatedPayload.setSize(truncatedPayload.getSize() - 1);
            expect(!OpenTune::AraContentArchive::restoreAudioModificationContentBinary(
                        truncatedPayload).has_value(),
                   "content_archive_v11_truncated_payload_accepted");
            auto overlongPayload = standardPayload;
            if (!expect(patchArchiveInt32(overlongPayload, 0,
                                          (std::numeric_limits<int>::max)()),
                        "content_archive_v11_overlong_length_setup_failed"))
                return false;
            expect(!OpenTune::AraContentArchive::restoreAudioModificationContentBinary(
                        overlongPayload).has_value(),
                   "content_archive_v11_overlong_length_accepted");
            OpenTune::ContentState nonFiniteContent(standardContent);
            auto nonFiniteCurve = std::make_shared<OpenTune::PitchCurve>();
            nonFiniteCurve->replaceOriginalAnalysis(
                {440.0f, std::numeric_limits<float>::quiet_NaN()}, {0.5f, 0.6f}, 512, 16000.0);
            nonFiniteContent.analysis.pitchCurve = std::move(nonFiniteCurve);
            juce::MemoryBlock nonFinitePayload;
            if (!expect(OpenTune::AraContentArchive::serializeAudioModificationContentBinary(
                            nonFiniteContent, false, std::nullopt, nonFinitePayload),
                        "content_archive_v11_nonfinite_serialize_failed"))
                return false;
            expect(!OpenTune::AraContentArchive::restoreAudioModificationContentBinary(
                        nonFinitePayload).has_value(),
                   "content_archive_v11_nonfinite_array_accepted");
        }

        // Write side: the transient Extracting marker never reaches the payload.
        {
            OpenTune::ContentState extractingContent(standardContent);
            extractingContent.analysis.referenceFeatures.status =
                OpenTune::ReferenceFeatureStatus::Extracting;
            juce::MemoryBlock extractingPayload;
            if (!expect(OpenTune::AraContentArchive::serializeAudioModificationContentBinary(
                            extractingContent, false, std::nullopt, extractingPayload),
                        "reference_features_extracting_serialize_failed"))
                return false;
            const auto restoredExtracting =
                OpenTune::AraContentArchive::restoreAudioModificationContentBinary(extractingPayload);
            if (!expect(restoredExtracting.has_value(),
                        "reference_features_extracting_should_not_fail_restore"))
                return false;
            expect(restoredExtracting->content.analysis.referenceFeatures.status
                       == OpenTune::ReferenceFeatureStatus::NotRequested
                   && restoredExtracting->content.analysis.referenceFeatures.inputFingerprint == 0
                   && restoredExtracting->content.analysis.referenceFeatures.onsetSeconds.empty(),
                   "reference_features_extracting_must_not_persist");
        }

        // Legacy XML fixture from the test-only writer.
        juce::XmlElement standardXml("AudioModificationContent");
        OpenTune::AraContentArchiveLegacyFixture::serializeAudioModificationContentXml(
            standardContent, false, std::nullopt, standardXml);

        // Read side: an older archive that stored the transient state restores as NotRequested.
        {
            juce::XmlElement extractingXml(standardXml);
            auto* extractingAnalysis = extractingXml.getChildByName("AnalysisState");
            auto* extractingRf = extractingAnalysis != nullptr
                ? extractingAnalysis->getChildByName("ReferenceFeatures") : nullptr;
            if (!expect(extractingRf != nullptr, "reference_features_extracting_setup_failed"))
                return false;
            extractingRf->setAttribute("status",
                                       static_cast<int>(OpenTune::ReferenceFeatureStatus::Extracting));

            const auto restoredExtracting = OpenTune::AraContentArchive::restoreAudioModificationContent(
                extractingXml, restoreWindow, OpenTune::AraContentArchive::kVersionF0Continuation);
            if (!expect(restoredExtracting.has_value(),
                        "reference_features_extracting_should_not_fail_restore"))
                return false;
            expect(restoredExtracting->content.analysis.referenceFeatures.status
                       == OpenTune::ReferenceFeatureStatus::NotRequested,
                   "reference_features_legacy_extracting_must_restore_as_not_requested");
        }

        juce::XmlElement retiredProducerXml(standardXml);
        auto* retiredAnalysis = retiredProducerXml.getChildByName("AnalysisState");
        auto* retiredRf = retiredAnalysis != nullptr ? retiredAnalysis->getChildByName("ReferenceFeatures") : nullptr;
        if (!expect(retiredRf != nullptr, "reference_features_unknown_producer_test_setup_failed"))
            return false;
        retiredRf->setAttribute("producer", 2);
        retiredRf->setAttribute("analysisRevision", 9);

        const auto restoredRetired = OpenTune::AraContentArchive::restoreAudioModificationContent(
            retiredProducerXml, restoreWindow, OpenTune::AraContentArchive::kVersionF0Continuation);
        if (!expect(restoredRetired.has_value(), "unknown_producer_2_should_not_fail_restore"))
            return false;
        const auto& discardedRetired = restoredRetired->content.analysis.referenceFeatures;
        expect(discardedRetired.status == OpenTune::ReferenceFeatureStatus::NotRequested
                   && discardedRetired.inputFingerprint == 0
                   && discardedRetired.onsetSeconds.empty(),
               "unknown_producer_2_must_discard_to_default");

        juce::XmlElement unknownProducerInvalidStatusXml(standardXml);
        auto* unknownAnalysis = unknownProducerInvalidStatusXml.getChildByName("AnalysisState");
        auto* unknownRf = unknownAnalysis != nullptr ? unknownAnalysis->getChildByName("ReferenceFeatures") : nullptr;
        if (!expect(unknownRf != nullptr, "unknown_producer_invalid_status_setup_failed"))
            return false;
        unknownRf->setAttribute("producer", 77);
        unknownRf->setAttribute("status", 99);

        const auto restoredUnknown = OpenTune::AraContentArchive::restoreAudioModificationContent(
            unknownProducerInvalidStatusXml, restoreWindow, OpenTune::AraContentArchive::kVersionF0Continuation);
        if (!expect(restoredUnknown.has_value(),
                    "unknown_producer_77_with_out_of_range_status_should_not_fail_restore"))
            return false;

        const auto& discardedUnknown = restoredUnknown->content.analysis.referenceFeatures;
        expect(discardedUnknown.status == OpenTune::ReferenceFeatureStatus::NotRequested
                   && discardedUnknown.inputFingerprint == 0
                   && discardedUnknown.onsetSeconds.empty(),
               "unknown_producer_77_must_discard_to_default");

        const auto& stdContent = restoredStandard->content;
        const auto& unkContent = restoredUnknown->content;
        expect(archivedContentEqual(unkContent, stdContent, true, false),
               "unknown_producer_must_preserve_other_archive_fields");
    }

    return passed;
}

bool runSourceReadMailboxRegression()
{
    bool passed = true;
    const auto expect = [&passed](bool condition, const char* name)
    {
        passed = check(condition, name) && passed;
        return condition;
    };

    auto mailbox = std::make_shared<OpenTune::AraSourceReadMailbox>();
    const auto enqueue = [&mailbox](uint64_t jobId)
    {
        OpenTune::AraSourceReadJobResult result;
        result.jobId = jobId;
        OpenTune::OpenTuneDocumentControllerTestAccess::enqueueSourceReadResultForTest(
            mailbox, std::move(result));
    };

    // The mailbox size and wake state are public; the callback is dispatched by
    // the real message queue and counted through the pump.
    pumpMessageQueue();
    enqueue(1);
    enqueue(2);
    {
        std::lock_guard<std::mutex> lock(mailbox->mutex);
        expect(mailbox->results.size() == 2, "source_read_mailbox_results_missing");
    }
    expect(mailbox->wakePosted.load(std::memory_order_acquire),
           "source_read_mailbox_second_enqueue_dropped_wake_state");
    expect(pumpMessageQueueCount() == 1,
           "source_read_mailbox_second_enqueue_posted_extra_wake");
    expect(!mailbox->wakePosted.load(std::memory_order_acquire),
           "source_read_mailbox_wake_not_consumed");
    enqueue(3);
    expect(mailbox->wakePosted.load(std::memory_order_acquire),
           "source_read_mailbox_reenqueue_did_not_post_wake");
    expect(pumpMessageQueueCount() == 1,
           "source_read_mailbox_reenqueue_posted_wrong_wake_count");
    expect(!mailbox->wakePosted.load(std::memory_order_acquire),
           "source_read_mailbox_second_wake_not_consumed");
    {
        std::lock_guard<std::mutex> lock(mailbox->mutex);
        expect(mailbox->results.size() == 3, "source_read_mailbox_results_lost");
    }
    return passed;
}
}

bool runDocumentScenario()
{
    if (!runUndispatchedCompletionRegression())
        return false;

    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    if (!check(runSourceReadMailboxRegression(),
               "source_read_mailbox_single_wake_contract_failed"))
        return false;
    if (!check(OpenTune::OpenTuneDocumentControllerTestAccess::hostTransportRetriesRejectedPost(),
               "host_transport_rejected_post_must_allow_retry_then_coalesce"))
        return false;
    const auto* factory = createARAFactory();
    if (! check (factory != nullptr, "sdk_link_contract_unavailable"))
        return false;

    ARA::ARAInterfaceConfiguration configuration {};
    configuration.structSize = sizeof (configuration);
    configuration.desiredApiGeneration = factory->highestSupportedApiGeneration;
    configuration.assertFunctionAddress = nullptr;
    factory->initializeARAWithConfiguration (&configuration);

    HostAudioAccess audioAccess;
    HostArchiving archiving;
    archiving.archiveId = factory->documentArchiveID;
    ARA::Host::DocumentControllerHostInstance host(&audioAccess, &archiving);
    ARA::ARADocumentProperties documentProperties {};
    documentProperties.structSize = sizeof (documentProperties);
    documentProperties.name = "ARALifecycleContractTests";

    const auto* instance = factory->createDocumentControllerWithDocument (&host, &documentProperties);
    if (! check (instance != nullptr, "document_controller_create_failed"))
    {
        factory->uninitializeARA();
        return false;
    }

    ARA::Host::DocumentController documentController { instance };
    documentController.beginEditing();
    ARA::ARAMusicalContextProperties musicalContextProperties {};
    musicalContextProperties.structSize = sizeof (musicalContextProperties);
    musicalContextProperties.orderIndex = 0;
    const auto musicalContext = documentController.createMusicalContext (nullptr, &musicalContextProperties);
    if (! check (musicalContext != nullptr, "musical_context_create_failed"))
        return false;

    ARA::ARARegionSequenceProperties regionSequenceProperties {};
    regionSequenceProperties.structSize = sizeof (regionSequenceProperties);
    regionSequenceProperties.orderIndex = 0;
    regionSequenceProperties.musicalContextRef = musicalContext;
    const auto regionSequence = documentController.createRegionSequence (nullptr, &regionSequenceProperties);
    if (! check (regionSequence != nullptr, "region_sequence_create_failed"))
        return false;

    ARA::ARAAudioSourceProperties sourceProperties {};
    sourceProperties.structSize = sizeof (sourceProperties);
    sourceProperties.name = "source";
    sourceProperties.persistentID = "source-1";
    sourceProperties.sampleCount = 48000;
    sourceProperties.sampleRate = 48000.0;
    sourceProperties.channelCount = 1;

    const auto source = documentController.createAudioSource (nullptr, &sourceProperties);
    const auto sourceAgain = source;
    if (! check (source != nullptr && source == sourceAgain, "audio_source_wrapper_address_unstable"))
        return false;

    ARA::ARAAudioModificationProperties modificationProperties {};
    modificationProperties.structSize = sizeof (modificationProperties);
    modificationProperties.persistentID = "modification-1";
    const auto modification = documentController.createAudioModification (source, nullptr, &modificationProperties);
    if (! check (modification != nullptr, "audio_modification_create_failed"))
        return false;

    const auto stableModification = modification;
    std::vector<std::string> extraModificationIds;
    std::vector<std::remove_const_t<decltype(modification)>> extraModifications;
    extraModificationIds.reserve(32);
    extraModifications.reserve(32);
    for (int index = 0; index < 32; ++index)
    {
        extraModificationIds.push_back("modification-extra-" + std::to_string(index));
        auto extraProperties = modificationProperties;
        extraProperties.persistentID = extraModificationIds.back().c_str();
        const auto extra = documentController.createAudioModification(source, nullptr, &extraProperties);
        if (! check (extra != nullptr, "extra_audio_modification_create_failed"))
            return false;
        extraModifications.push_back(extra);
    }
    if (! check (modification == stableModification, "audio_modification_address_changed_while_alive"))
        return false;

    ARA::ARAPlaybackRegionProperties regionProperties {};
    regionProperties.structSize = sizeof (regionProperties);
    regionProperties.regionSequenceRef = regionSequence;
    regionProperties.startInModificationTime = 0.0;
    regionProperties.durationInModificationTime = 1.0;
    regionProperties.startInPlaybackTime = 0.0;
    regionProperties.durationInPlaybackTime = 1.0;
    const auto region = documentController.createPlaybackRegion (modification, nullptr, &regionProperties);
    documentController.endEditing();
    if (! check (region != nullptr, "playback_region_create_failed"))
        return false;

    const bool rendererLifecyclePassed = runPlaybackRendererLifecycleRegression(
        instance->documentControllerRef, documentController, source, region, modification,
        regionProperties, regionSequenceProperties);
    documentController.enableAudioSourceSamplesAccess(source, false);

    auto* controller = juce::ARADocumentControllerSpecialisation::getSpecialisedDocumentController<
        OpenTune::OpenTuneDocumentController>(
            ARA::PlugIn::fromRef<ARA::PlugIn::DocumentController>(instance->documentControllerRef));
    std::vector<ARA::ARAPlaybackRegionRef> topologyRegions;
    std::vector<juce::ARAPlaybackRegion*> topologyProjections{
        ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(region)};
    documentController.beginEditing();
    for (std::size_t i = 0; i < 3; ++i)
    {
        const auto extraRegion = documentController.createPlaybackRegion(extraModifications[i], nullptr, &regionProperties);
        topologyRegions.push_back(extraRegion);
        topologyProjections.push_back(ARA::PlugIn::fromRef<juce::ARAPlaybackRegion>(extraRegion));
    }
    documentController.endEditing();
    const bool noteTopologyPassed = runNoteTopologyRegression(
        *controller, documentController, archiving, topologyProjections, source);
    const bool restoreStampPassed = runArchiveRestoreStampRegression(
        documentController, archiving, *controller, regionSequence);
    const bool contentArchivePassed = runContentArchiveVersionRegression(
        documentController, archiving, *controller, regionSequence, audioAccess);
    const bool contentVersionPassed = runContentVersionRegression(
        documentController, *controller, regionSequence, audioAccess);
    const bool renderWorkSignalPassed = runRenderWorkSignalRegression(*controller);
    documentController.enableAudioSourceSamplesAccess(source, true);
    OpenTune::OpenTuneDocumentControllerTestAccess::flushSourceReads(*controller);
    const bool renderEntryPassed =
        runRenderEntryRegression(*controller, instance->documentControllerRef, topologyProjections[0]);
    documentController.enableAudioSourceSamplesAccess(source, false);

    documentController.beginEditing();
    for (auto extraRegion : topologyRegions)
        documentController.destroyPlaybackRegion(extraRegion);
    documentController.destroyPlaybackRegion (region);
    documentController.destroyAudioModification (modification);
    for (auto* extra : extraModifications)
        documentController.destroyAudioModification (extra);

    const auto rebuiltStableModification = documentController.createAudioModification(
        source, nullptr, &modificationProperties);
    if (! check (rebuiltStableModification != nullptr,
                 "audio_modification_rebuild_failed"))
        return false;
    documentController.destroyAudioModification (rebuiltStableModification);
    documentController.destroyAudioSource (source);
    documentController.destroyRegionSequence (regionSequence);
    documentController.destroyMusicalContext (musicalContext);

    const auto rebuiltSource = documentController.createAudioSource (nullptr, &sourceProperties);
    const auto rebuiltModification = documentController.createAudioModification (rebuiltSource, nullptr, &modificationProperties);
    if (! check (rebuiltSource != nullptr && rebuiltModification != nullptr,
                 "audio_model_rebuild_failed"))
        return false;

    documentController.endEditing();

    documentController.beginEditing();
    documentController.destroyAudioModification (rebuiltModification);
    documentController.destroyAudioSource (rebuiltSource);
    documentController.endEditing();

    // 文档同步关闭后角色仍存活，但订阅表在关闭瞬间清空：没有任何迟到的信号。
    bool documentClosePassed = true;
    {
        auto closeProcessor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        const auto allRoles = static_cast<ARA::ARAPlugInInstanceRoleFlags>(
            ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole);
        const auto editorViewRole =
            static_cast<ARA::ARAPlugInInstanceRoleFlags>(ARA::kARAEditorViewRole);
        closeProcessor->bindToARA(instance->documentControllerRef, allRoles, editorViewRole);
        using RenderSignal = OpenTune::OpenTuneDocumentController::RenderSignal;
        const OpenTune::ContentKey closedKey{OpenTune::DomainKind::ARAAudioModification, 9311, 0};
        int closedDeliveries = 0;
        controller->subscribeRenderTerminalCallback(
            [&closedDeliveries](OpenTune::ContentKey, RenderSignal) { ++closedDeliveries; });
        documentClosePassed = check(closeProcessor->isEditorView(), "closed_document_role_missing");
        controller->willDestroyDocument(nullptr);
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, closedKey, RenderSignal::WorkChanged);
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, closedKey, RenderSignal::Completed, 11);
        OpenTune::OpenTuneDocumentControllerTestAccess::dispatchRenderSignal(
            *controller, closedKey, RenderSignal::Failed);
        documentClosePassed =
            check(closedDeliveries == 0, "closed_document_still_delivered_a_render_signal")
            && documentClosePassed;
        closeProcessor.reset();
    }

    documentController.destroyDocumentController();
    factory->uninitializeARA();

    juce::Timer::callPendingTimersSynchronously();
    const bool passed = rendererLifecyclePassed && noteTopologyPassed && restoreStampPassed
        && contentArchivePassed && contentVersionPassed && renderWorkSignalPassed && renderEntryPassed
        && documentClosePassed;
    if (passed)
        std::fprintf (stdout, "{\"event\":\"ara_lifecycle_contract\",\"result\":\"success\",\"completionGate\":\"pumped\",\"wrapperGeneration\":\"recreated\",\"noteTopology\":\"initialized_once\",\"restoreStamp\":\"adopted_or_reanalyzed\",\"contentArchive\":\"v3_to_v11\"}\n");
    return passed;
}

// With the dispatcher closed, the first task is in the failure mailbox by the
// time the only worker starts the second. Keep it occupied while switching projects.
bool testCancelAllProcessorRequests(OpenTune::F0ExtractionService& service, std::atomic<int>& staleCalls)
{
    using Service = OpenTune::F0ExtractionService;
    const auto key = [](uint64_t id) {
        return OpenTune::F0RequestKey{OpenTune::ContentKey{OpenTune::DomainKind::StandaloneClip, id, 0}};
    };
    const auto stale = [&staleCalls](Service::Result&&) { ++staleCalls; };
    juce::WaitableEvent firstStarted, workerOccupied, replacementStarted;
    auto release = std::make_shared<juce::WaitableEvent>();
    if (service.submit(key(1), [&](const auto&) {
            firstStarted.signal();
            return Service::Result{};
        }, stale, stale) != Service::SubmitResult::Accepted)
        return false;
    firstStarted.wait();
    if (service.submit(key(2), [&, release](const auto&) {
            workerOccupied.signal();
            release->wait();
            return Service::Result{};
        }, stale, stale) != Service::SubmitResult::Accepted)
        return false;
    workerOccupied.wait();
    const auto queued = service.submit(key(3), [&](const auto&) {
        ++staleCalls;
        return Service::Result{};
    }, stale, stale);
    service.cancelAllProcessorRequests();
    const auto replacement = service.submit(key(3), [&](const auto&) {
        replacementStarted.signal();
        return Service::Result{};
    }, [](Service::Result&&) {});
    release->signal();
    if (replacement != Service::SubmitResult::Accepted)
        return false;
    replacementStarted.wait();
    return queued == Service::SubmitResult::Accepted;
}

bool runShutdownScenario()
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    auto& f0Runtime = OpenTune::ProcessF0Runtime::getInstance();
    auto& renderRuntime = OpenTune::ProcessRenderRuntime::getInstance();
    f0Runtime.shutdownAraAnalysisAndJoin();

    // Pump-shutdown convergence: a delivery queued without a running dispatch
    // loop is released on the value side exactly once by the non-message-thread
    // drain branch instead of waiting for a dispatcher forever. This phase runs
    // before the dispatch session below because stopDispatchLoop makes every
    // later post fail.
    int pendingReleased = 0;
    const bool pendingPosted = OpenTune::ProcessRenderRuntime::postAsyncCallback(
        [&pendingReleased](bool dispatched) {
            if (!dispatched)
                ++pendingReleased;
        });
    if (!check(pendingPosted, "pump_shutdown_pending_post_failed"))
        return false;
    std::thread shutdownJoin([&renderRuntime] { renderRuntime.shutdownAndJoin(); });
    shutdownJoin.join();
    if (!check(pendingReleased == 1, "pump_shutdown_pending_delivery_not_released_once"))
        return false;

    int rejected = 0;
    const bool postedAfterShutdown = OpenTune::ProcessRenderRuntime::postAsyncCallback([&](bool dispatched) {
        if (!dispatched)
            ++rejected;
    });
    const bool shutdownPassed = check(
        !OpenTune::ProcessRenderRuntimeTestAccess::isControlWorkerJoinable(renderRuntime)
            && !postedAfterShutdown && rejected == 1,
        "final_delivery_fence_not_closed");

    // ARA face: a dispatcher rejection releases the batch as a value without
    // ever invoking the document sink.
    bool araFacePassed = true;
    {
        OpenTune::AraF0DocumentFlights flights;
        std::atomic<int> sinkCalls{0};
        flights.sink = std::make_shared<OpenTune::AraF0DocumentFlights::CompletionSink>(
            [&sinkCalls](const std::vector<OpenTune::F0TaskId>&, const OpenTune::AraF0Result&) {
                ++sinkCalls;
            });

        auto araFace = OpenTune::F0ExtractionServiceTestAccess::createAraFace(4);
        // Standalone face: no ARA source object exists, so the stamp carries the
        // shape only and the object identity stays null.
        OpenTune::OriginalF0InputStamp stamp;
        stamp.sourceStartSeconds = 0.0;
        stamp.sourceEndSeconds = 0.2;
        stamp.sourceSampleRate = 48000.0;
        stamp.numSamples = 9600;
        stamp.numChannels = 1;
        const OpenTune::AraF0LocalKey local{stamp,
            OpenTune::F0ExtractionService::snapshotAraConfig(48000.0)};
        const OpenTune::AraF0Receiver receiver{
            OpenTune::ContentKey{OpenTune::DomainKind::ARAAudioModification, 7002, 0},
            1, 1, stamp};
        const auto submission = araFace->submit(flights, local,
            OpenTune::AraF0Pcm{std::vector<float>(9600, 0.25f), 48000.0, 1}, receiver);
        if (check(submission.admission == OpenTune::AraF0Admission::Accepted,
                  "ara_face_regression_submit_rejected"))
        {
            while (araFace->isActive(submission.taskId))
                std::this_thread::yield();
            araFacePassed = check(sinkCalls == 0, "ara_face_rejection_invoked_document_sink");
        }
        else
            araFacePassed = false;
    }

    // Processor face: a dispatcher rejection re-delivers the failed result
    // through the processor-private mailbox, settling waiting content as
    // Failed with its reason. The mailbox commit posts the loop-stop message,
    // so the message-dispatch assertion below rides the same dispatch session
    // and every queued message runs before the loop exits.
    bool mailboxPassed = true;
    std::atomic<bool> dispatcherRan{false};
    {
        std::atomic<int> staleCalls{0};
        OpenTune::F0ExtractionService processorFace(1, 1, {});
        if (!check(testCancelAllProcessorRequests(processorFace, staleCalls), "cancel_all_did_not_release_queued_slot"))
            return false;
        std::atomic<int> committed{0};
        std::atomic<int> mailboxDelivered{0};
        std::string mailboxReason;
        const auto submitResult = processorFace.submit(
            OpenTune::F0RequestKey{OpenTune::ContentKey{OpenTune::DomainKind::StandaloneClip, 7001, 0}},
            [](const std::shared_ptr<OpenTune::F0RunOwnerState>&) {
                OpenTune::F0ExtractionService::Result result;
                result.errorMessage = "dispatcher rejection regression";
                return result;
            },
            [&committed](OpenTune::F0ExtractionService::Result&&) { ++committed; },
            [&](OpenTune::F0ExtractionService::Result&& result) {
                mailboxReason = result.errorMessage;
                ++mailboxDelivered;
                juce::MessageManager::callAsync([] {
                    juce::MessageManager::getInstance()->stopDispatchLoop();
                });
            });
        if (check(submitResult == OpenTune::F0ExtractionService::SubmitResult::Accepted,
                  "processor_mailbox_regression_submit_rejected")
            && check(juce::MessageManager::callAsync([&dispatcherRan] {
                   dispatcherRan.store(true, std::memory_order_release);
               }), "message_dispatch_post_failed"))
        {
            juce::MessageManager::getInstance()->runDispatchLoop();
            mailboxPassed = check(mailboxDelivered == 1 && committed == 0 && staleCalls == 0
                                      && mailboxReason == "dispatcher rejection regression",
                                  "processor_mailbox_did_not_deliver_failed_result");
            mailboxPassed = check(dispatcherRan.load(std::memory_order_acquire),
                                  "message_dispatch_not_run") && mailboxPassed;
        }
        else
            mailboxPassed = false;
    }
    OpenTuneTest::trace("ARALifecycleContractTests", "message_dispatch_complete");

    const bool passed = shutdownPassed && mailboxPassed && araFacePassed;
    if (passed)
        std::fprintf (stdout, "{\"event\":\"ara_lifecycle_contract\",\"result\":\"success\",\"scenario\":\"shutdown\"}\n");
    return passed;
}

constexpr int offThreadDestroyExitCode = 42;

bool runControllerScenario(const std::string& scenario)
{
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    const auto* factory = createARAFactory();
    if (! check (factory != nullptr, "sdk_link_contract_unavailable"))
        return false;

    ARA::ARAInterfaceConfiguration configuration {};
    configuration.structSize = sizeof (configuration);
    configuration.desiredApiGeneration = factory->highestSupportedApiGeneration;
    configuration.assertFunctionAddress = nullptr;
    factory->initializeARAWithConfiguration (&configuration);

    HostAudioAccess audioAccess;
    HostArchiving archiving;
    archiving.archiveId = factory->documentArchiveID;
    ARA::Host::DocumentControllerHostInstance host(&audioAccess, &archiving);
    ARA::ARADocumentProperties documentProperties {};
    documentProperties.structSize = sizeof (documentProperties);
    documentProperties.name = "ARALifecycleContractTests-zero-role";

    const auto* instance = factory->createDocumentControllerWithDocument (&host, &documentProperties);
    if (! check (instance != nullptr, "document_controller_create_failed"))
    {
        factory->uninitializeARA();
        return false;
    }

    ARA::Host::DocumentController documentController { instance };
    const auto allRoles = static_cast<ARA::ARAPlugInInstanceRoleFlags>(
        ARA::kARAPlaybackRendererRole | ARA::kARAEditorRendererRole | ARA::kARAEditorViewRole);
    const auto expectTermination = [](auto destroy)
    {
        std::thread worker([&destroy] {
            std::set_terminate([] { std::_Exit(offThreadDestroyExitCode); });
            destroy();
            std::_Exit(1);
        });
        worker.join();
    };
    if (scenario == "off-thread-destroy")
    {
        auto* controller = juce::ARADocumentControllerSpecialisation::getSpecialisedDocumentController<
            OpenTune::OpenTuneDocumentController>(
                ARA::PlugIn::fromRef<ARA::PlugIn::DocumentController>(instance->documentControllerRef));
        expectTermination([controller] { controller->willDestroyDocument(nullptr); });
    }
    else if (scenario == "off-thread-destructor")
    {
        auto extension = std::make_unique<ARA::PlugIn::PlugInExtension>();
        extension->bindToARA(instance->documentControllerRef, allRoles, ARA::kARAEditorRendererRole);
        // Only the editor renderer retains the controller after message-thread document teardown.
        documentController.destroyDocumentController();
        expectTermination([&extension] { extension.reset(); });
    }

    std::unique_ptr<OpenTune::OpenTuneAudioProcessor> processor =
        std::make_unique<OpenTune::OpenTuneAudioProcessor>();
    const auto* boundInstance = processor->bindToARA(
        instance->documentControllerRef, allRoles, static_cast<ARA::ARAPlugInInstanceRoleFlags>(0));
    const bool bindingValid = check(
        boundInstance != nullptr && processor->isBoundToARA()
            && processor->getPlaybackRenderer() == nullptr
            && processor->getEditorRenderer() == nullptr
            && processor->getEditorView() == nullptr,
        "zero_role_binding_invalid");

    // W3: signals queued for a document that is then destroyed are dropped on
    // the message thread; the surviving document still delivers its own.
    auto* documentControllerRef = processor->getDocumentController();
    if (! check(documentControllerRef != nullptr, "zero_role_document_controller_missing"))
    {
        documentController.destroyDocumentController();
        processor.reset();
        factory->uninitializeARA();
        return false;
    }
    using RenderSignal = OpenTune::OpenTuneDocumentController::RenderSignal;
    const auto terminalKey = OpenTune::ContentKey{OpenTune::DomainKind::ARAAudioModification, 9102, 0};
    int closedDeliveryCalls = 0;
    documentControllerRef->subscribeRenderTerminalCallback(
        [&closedDeliveryCalls](OpenTune::ContentKey, RenderSignal) { ++closedDeliveryCalls; });
    OpenTune::OpenTuneDocumentControllerTestAccess::postRenderSignal(
        *documentControllerRef, terminalKey, RenderSignal::Completed);
    OpenTune::OpenTuneDocumentControllerTestAccess::postRenderSignal(
        *documentControllerRef, terminalKey, RenderSignal::Failed);

    // A second document keeps delivering its own terminals after the first dies.
    HostArchiving secondArchiving;
    secondArchiving.archiveId = factory->documentArchiveID;
    ARA::Host::DocumentControllerHostInstance secondHost(&audioAccess, &secondArchiving);
    ARA::ARADocumentProperties secondProperties {};
    secondProperties.structSize = sizeof (secondProperties);
    secondProperties.name = "ARALifecycleContractTests-zero-role-second";
    const auto* secondInstance =
        factory->createDocumentControllerWithDocument(&secondHost, &secondProperties);
    ARA::Host::DocumentController secondDocumentController{secondInstance};
    std::unique_ptr<OpenTune::OpenTuneAudioProcessor> secondProcessor =
        std::make_unique<OpenTune::OpenTuneAudioProcessor>();
    secondProcessor->bindToARA(secondInstance->documentControllerRef, allRoles,
                               static_cast<ARA::ARAPlugInInstanceRoleFlags>(0));
    auto* secondRef = secondProcessor->getDocumentController();
    int survivingDeliveryCalls = 0;
    secondRef->subscribeRenderTerminalCallback(
        [&survivingDeliveryCalls](OpenTune::ContentKey, RenderSignal) { ++survivingDeliveryCalls; });
    OpenTune::OpenTuneDocumentControllerTestAccess::postRenderSignal(
        *secondRef, terminalKey, RenderSignal::Failed);

    documentController.destroyDocumentController();
    processor.reset();
    pumpMessageQueue();
    const bool closedDeliveryFenced = check(closedDeliveryCalls == 0,
                                            "destroyed_document_delivered_a_queued_terminal");
    const bool survivingDocumentDelivers =
        check(survivingDeliveryCalls == 1,
              "surviving_document_stopped_delivering_terminals");

    secondDocumentController.destroyDocumentController();
    secondProcessor.reset();
    factory->uninitializeARA();

    const bool passed = bindingValid && closedDeliveryFenced && survivingDocumentDelivers;

    if (passed)
        std::fprintf (stdout, "{\"event\":\"ara_lifecycle_contract\",\"result\":\"success\",\"scenario\":\"zero-role\"}\n");
    return passed;
}

int runChild(int argc, char** argv)
{
    const std::string scenario = argc > 1 ? argv[1] : "document";
    OpenTuneTest::trace("ARALifecycleContractTests", "process_begin", {
        {"watchdogMs", OpenTuneTest::jsonNumber(OpenTuneTest::lifecycleWatchdogApprovalTimeoutMs)}
    });

    bool passed = false;
    if (scenario == "document")
        passed = runDocumentScenario();
    else if (scenario == "shutdown")
        passed = runShutdownScenario();
    else if (scenario == "zero-role" || scenario == "off-thread-destroy"
             || scenario == "off-thread-destructor")
        passed = runControllerScenario(scenario);
    else
        passed = check(false, "unknown_lifecycle_scenario");

    OpenTuneTest::trace("ARALifecycleContractTests", "process_end");
    return passed ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (OpenTuneTest::isLifecycleChildInvocation(argc, argv))
        return runChild(argc, argv);

    int result = 0;
    if (!OpenTuneTest::runExternalEditReturnServerTest())
        result = 1;
    if (!OpenTuneTest::runExternalEditReturnNotifyTest())
        result = 1;
    if (!OpenTuneTest::runExternalEditRetryOnRequestTest())
        result = 1;
    const auto runScenario = [argv](std::string scenario)
    {
        char* childArgv[2] = { argv[0], scenario.data() };
        return OpenTuneTest::run(2, childArgv, "ARALifecycleContractTests", runChild);
    };
    for (const char* scenario : {"document", "shutdown", "zero-role"})
    {
        const int code = runScenario(scenario);
        if (code != 0)
            result = code;
    }
#if defined(_WIN32) // Only the Windows watchdog isolates scenarios in child processes.
    if (!check(runScenario("off-thread-destroy") == offThreadDestroyExitCode,
               "off_thread_destroy_did_not_terminate"))
        return 1;
    if (!check(runScenario("off-thread-destructor") == offThreadDestroyExitCode,
               "off_thread_destructor_did_not_terminate"))
        return 1;
#endif
    return result;
}
