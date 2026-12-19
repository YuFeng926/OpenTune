#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_events/juce_events.h>
#include <ARA_Library/Dispatch/ARAHostDispatch.h>
#include "../Source/PluginProcessor.h"
#include "../Source/ARA/AraContentArchive.h"
#include "../Source/ARA/OpenTuneDocumentController.h"
#include "../Source/ARA/OpenTuneEditorRenderer.h"
#include "../Source/ARA/OpenTunePlaybackRenderer.h"
#include "../Source/Render/ContentRenderService.h"
#include "../Source/Render/RenderChunkPlanner.h"
#include "../Source/Runtime/ProcessF0Runtime.h"
#include "../Source/Runtime/ProcessRenderRuntime.h"
#include "../Source/Utils/RealtimeSnapshot.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include "LifecycleTestTrace.h"
#include "LifecycleWatchdog.h"
#include "TestAccess.h"

extern const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory();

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

    static bool sourcesPreparedAtRate(const std::vector<Renderer::PlaybackRegionRenderItem>& items,
                                      double sampleRate)
    {
        return Renderer::sourcesPreparedAtRate(items, sampleRate);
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
                                                     [&](const auto& item) { return item.regionId == region.regionId; }))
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
    static bool stagePitch(NotePitchAudition& audition, float value, double sampleRate)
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
        audition.publish(work, {std::vector<float>(2048, value), sampleRate});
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

    static bool timerRunning(const OpenTuneAudioProcessor& processor)
    {
        return processor.isTimerRunning();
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

    ARA::ARAAudioReaderHostRef createAudioReaderForSource(ARA::ARAAudioSourceHostRef,
                                                           bool) noexcept override
    {
        return reinterpret_cast<ARA::ARAAudioReaderHostRef>(this);
    }

    bool readAudioSamples(ARA::ARAAudioReaderHostRef, ARA::ARASamplePosition samplePosition,
                          ARA::ARASampleCount samplesPerChannel, void* const buffers[]) noexcept override
    {
        const auto sampleCount = static_cast<ARA::ARASamplePosition>(samplesPerChannel);
        if (samplePosition < 0 || samplePosition + sampleCount > pcmSampleCount)
            return false;

        std::fill_n(static_cast<float*>(buffers[0]), static_cast<size_t>(samplesPerChannel), 0.25f);
        return true;
    }

    void destroyAudioReader(ARA::ARAAudioReaderHostRef) noexcept override {}
};

struct HostArchiving final : ARA::Host::ArchivingControllerInterface
{
    juce::MemoryBlock bytes;
    ARA::ARAPersistentID archiveId{};

    ARA::ARASize getArchiveSize(ARA::ARAArchiveReaderHostRef) noexcept override { return bytes.getSize(); }
    bool readBytesFromArchive(ARA::ARAArchiveReaderHostRef, ARA::ARASize offset,
                              ARA::ARASize count, ARA::ARAByte destination[]) noexcept override
    {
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

bool check (bool value, const char* name)
{
    if (! value)
        std::fprintf (stderr, "{\"event\":\"ara_lifecycle_contract\",\"result\":\"failure\",\"reason\":\"%s\"}\n", name);
    return value;
}

// Drains the queued render terminal deliveries: the stopper lands behind them.
void pumpMessageQueue()
{
    // Let the AsyncUpdater posted by a settlement run before stopping.
    juce::MessageManager::callAsync([] {
        juce::MessageManager::callAsync([] { juce::MessageManager::getInstance()->stopDispatchLoop(); });
    });
    juce::MessageManager::getInstance()->runDispatchLoop();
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
        expect(local->requestLocal({}, 0, 1, 440.0f, rate) != 0 && PitchAccess::stagePitch(*local, 0.5f, rate),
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
        expect(ProcessorAccess::timerRunning(*processor), "unbound_capture_timer_missing");
        processor->releaseResources();
        if (!expect(processor->bindToARA(documentControllerRef, playbackRole, playbackRole) != nullptr,
                    "late_timer_binding_failed"))
            return false;
        expect(!ProcessorAccess::timerRunning(*processor), "prepare_then_bind_left_capture_timer_running");
    }
    {
        auto processor = std::make_unique<OpenTune::OpenTuneAudioProcessor>();
        if (!expect(processor->bindToARA(documentControllerRef, playbackRole, playbackRole) != nullptr,
                    "early_timer_binding_failed"))
            return false;
        processor->prepareToPlay(initialSampleRate, blockSize);
        expect(!ProcessorAccess::timerRunning(*processor), "bind_then_prepare_started_ara_timer");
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
        expect(id != 0 && PitchAccess::stagePitch(audition, 0.4f, initialSampleRate),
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
               && PitchAccess::stagePitch(audition, 0.4f, initialSampleRate),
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
    expect(request(playbackRegion) != 0 && PitchAccess::stagePitch(audition, 0.4f, initialSampleRate)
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

    expect(PitchAccess::stagePitch(audition, 0.6f, initialSampleRate)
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
    expect(PitchAccess::stagePitch(audition, 0.6f, initialSampleRate)
               && mix(firstEditor, 128) == 0.0f && suppression.suppressedRegion() == otherId
               && mix(firstEditor, 128) == 0.6f && PitchAccess::voiceCount(audition) == 1,
           "same_renderer_new_target_kept_old_tail");
    expectSilent(*secondRenderer, "new_placement_dry_audio_not_suppressed");
    expectAudible(*firstRenderer, "new_placement_suppressed_old_region", true);
    controller->stopNotePitchAudition(switchedSession);
    mix(firstEditor, 512);

    startFirst();
    expect(request(other) != 0 && PitchAccess::stagePitch(audition, 0.6f, initialSampleRate),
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
               && PitchAccess::stagePitch(audition, 0.6f, switchedSampleRate),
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
        expect(request(other) != 0 && PitchAccess::stagePitch(audition, 0.6f, switchedSampleRate)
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

    // A second renderer can prepare before the first pending plan is projected.
    // Its request must not leave the first renderer with a permanently stale
    // prepared source view. The second request is coalesced by the rate change
    // below before that renderer's message-thread projection is consumed.
    std::thread secondReprepare([&] { prepare(*secondRenderer, initialSampleRate); });
    secondReprepare.join();
    firstRenderer->applyPendingSampleRateUpdate();
    expectAudible(*firstRenderer, "renderer_pcm_missing_after_rate_update", false);

    // Only the first renderer has claimed this rate. Move its plan from the
    // reader slot through the middle slot to the next slot to be overwritten.
    using RendererAccess = OpenTune::OpenTunePlaybackRendererTestAccess;
    const auto* switchedPlan = RendererAccess::claimPlanForBlock(*firstRenderer);
    if (!expect(switchedPlan != nullptr && !switchedPlan->items.empty(), "rate_plan_missing"))
        return false;
    const std::weak_ptr<const juce::AudioBuffer<float>> oldDry =
        switchedPlan->items.front().source.preparedDry.buffer;
    prepare(*firstRenderer, initialSampleRate);
    RendererAccess::claimPlanForBlock(*firstRenderer);
    prepare(*firstRenderer, initialSampleRate);
    expect(!oldDry.expired(), "prepared_dry_not_retained_by_plan_slot");
    prepare(*firstRenderer, switchedSampleRate);
    expect(oldDry.expired(), "overwritten_plan_slot_retained_prepared_dry");

    std::thread secondRateChange([&] { prepare(*secondRenderer, switchedSampleRate); });
    secondRateChange.join();
    expectSilent(*secondRenderer, "second_renderer_rate_change_not_silent_before_update");
    secondRenderer->applyPendingSampleRateUpdate();
    expectAudible(*secondRenderer, "second_renderer_pcm_missing_after_rate_update", false);

    prepare(*firstRenderer, switchedSampleRate);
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

    // ARA 夹具预置真实 canonical chunk：当前 44100 目标率的下一次准备必须
    // 从 canonical PCM 分配新的目标率 PCM，预算注入才能让 96000 准备真实失败。
    {
        const auto projections = controller->getPlaybackRegionProjectionsFor({playbackRegion});
        if (!expect(!projections.empty(), "rate_failure_fixture_projection_missing"))
            return false;
        const auto contentKey = projections.front().contentKey;
        const auto contentSnapshot = controller->readContentSnapshot(contentKey);
        const auto documentService = controller->getContentRenderServiceShared();
        auto renderCache = std::shared_ptr<OpenTune::RenderCache>{};
        if (documentService != nullptr)
            renderCache = documentService->getRenderCache(contentKey);
        if (!expect(contentSnapshot != nullptr && contentSnapshot->audioBuffer != nullptr
                        && renderCache != nullptr,
                    "rate_failure_fixture_missing"))
            return false;

        documentService->pauseRenderWorker();
        const int64_t canonicalLength = contentSnapshot->audioBuffer->getNumSamples();
        const uint64_t contentRevision = contentSnapshot->contentRevision;
        renderCache->reconcileFullPlanAndRequest(
            {{0, canonicalLength}}, {{0, canonicalLength}}, contentRevision);
        const auto jobs = renderCache->getPendingJobs();
        bool completed = true;
        for (const auto& job : jobs)
        {
            if (!completed)
                break;
            completed = renderCache->claimPendingJob(job);
            if (!completed)
                break;
            auto transaction = renderCache->prepareChunkCompletion(
                job.startSample, job.endSampleExclusive, job.targetRevision,
                std::vector<float>(
                    static_cast<size_t>(job.endSampleExclusive - job.startSample), 0.25f));
            const bool committedChunk = transaction.commit();
            const auto outcome = transaction.finish();
            completed = committedChunk
                && outcome == OpenTune::RenderCache::ChunkRenderResult::Published;
        }
        documentService->resumeRenderWorker();
        if (!expect(completed && renderCache->getChunkStats().idle > 0,
                    "rate_failure_fixture_chunk_failed"))
            return false;
        firstRenderer->refreshRenderPlanFromDocument();
        expectAudible(*firstRenderer, "rate_failure_fixture_plan_not_audible", false);
    }

    // 目标率准备失败必须保留已提交旧率/旧计划：host 率已切到 96000，但 CRS 预算
    // 拒绝新 prepared 分配，计划与可听状态仍停留在 44100。
    {
        constexpr double failedSampleRate = 96000.0;
        const size_t previousLimit =
            OpenTune::RenderCache::renderCachePcmLimitBytes().load(std::memory_order_acquire);
        struct LimitRestore {
            size_t previous;
            ~LimitRestore() {
                OpenTune::RenderCache::renderCachePcmLimitBytes().store(
                    previous, std::memory_order_release);
            }
        } restore{previousLimit};
        OpenTune::RenderCache::renderCachePcmLimitBytes().store(
            OpenTune::RenderCache::renderCacheCurrentBytes().load(std::memory_order_acquire),
            std::memory_order_release);

        const auto* planBeforeFailure =
            OpenTune::OpenTunePlaybackRendererTestAccess::claimPlanForBlock(*firstRenderer);
        prepare(*firstRenderer, failedSampleRate);
        expect(OpenTune::OpenTunePlaybackRendererTestAccess::claimPlanForBlock(*firstRenderer)
                   == planBeforeFailure,
               "failed_rate_prepare_replaced_plan");
        expectSilent(*firstRenderer, "failed_rate_prepare_kept_audible_old_rate_plan");
        expect(RendererAccess::latestPlanMatches(
                   *firstRenderer, switchedSampleRate, postAddTopology),
               "failed_rate_prepare_replaced_committed_plan_rate");

        // 拓扑/文档刷新只能使用已提交计划率，不能偷用 hostSampleRate_。
        firstRenderer->refreshRenderPlanFromDocument();
        expect(RendererAccess::latestPlanMatches(
                   *firstRenderer, switchedSampleRate, postAddTopology),
               "refresh_after_failed_rate_did_not_use_committed_rate");
        expectSilent(*firstRenderer, "refresh_after_failed_rate_rendered_at_host_rate");

        OpenTune::RenderCache::renderCachePcmLimitBytes().store(
            previousLimit, std::memory_order_release);
        prepare(*firstRenderer, failedSampleRate);
        expect(RendererAccess::latestPlanMatches(
                   *firstRenderer, failedSampleRate, postAddTopology),
               "rate_retry_did_not_publish_target_plan");
        expectAudible(*firstRenderer, "rate_retry_did_not_render_target_rate", false);

        prepare(*firstRenderer, switchedSampleRate);
        expectAudible(*firstRenderer, "rate_restore_after_retry_did_not_render", false);
    }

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

// 渲染器就绪检查按 identity/伸缩分支分别验证；不依赖完整 ARA 生命周期。
bool runRendererSourceViewsPreparedContract()
{
    using namespace OpenTune;
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    bool ok = true;

    // identity：仅 preparedDry.buffer + sampleRate 决定就绪。
    {
        auto snapshot = std::make_shared<EditableContentSnapshot>();
        snapshot->contentRevision = 1;
        snapshot->timeGrid = TimeGridSnapshot::makeIdentity(1.0);
        OpenTunePlaybackRenderer::PlaybackRegionRenderItem item;
        item.regionId = 1;
        item.source.contentKey = ContentKey{DomainKind::StandaloneClip, 9201, 0};
        item.source.contentSnapshot = snapshot;
        item.source.preparedDry.sampleRate = 48000.0;
        item.source.preparedDry.buffer = std::make_shared<juce::AudioBuffer<float>>(1, 64);
        std::vector<OpenTunePlaybackRenderer::PlaybackRegionRenderItem> items{item};
        ok = ok && check(OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 48000.0),
                         "identity_prepared_dry_not_ready_at_rate");
        ok = ok && check(!OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 44100.0),
                         "identity_prepared_dry_ready_at_wrong_rate");
        items.front().source.preparedDry.buffer =
            std::make_shared<juce::AudioBuffer<float>>(2, 0);
        ok = ok && check(!OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 48000.0),
                         "identity_zero_samples_dry_ready");
        items.front().source.preparedDry.buffer.reset();
        ok = ok && check(!OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 48000.0),
                         "identity_missing_dry_buffer_ready");
        items.front().source.preparedDry.buffer =
            std::make_shared<juce::AudioBuffer<float>>(1, 64);
        items.front().source.contentSnapshot.reset();
        ok = ok && check(!OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 48000.0),
                         "identity_null_snapshot_ready");
        auto nullGrid = std::make_shared<EditableContentSnapshot>();
        nullGrid->timeGrid.reset();
        items.front().source.contentSnapshot = std::move(nullGrid);
        ok = ok && check(!OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 48000.0),
                         "identity_null_timegrid_ready");
    }

    // 非 identity：TimeStretchCache 同 revision/目标率就绪才算就绪。
    {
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
        const ContentKey key{DomainKind::StandaloneClip, 9202, 0};
        constexpr uint64_t contentRevision = 7;
        constexpr uint64_t timeGridRevision = 3;
        auto snapshot = std::make_shared<EditableContentSnapshot>();
        snapshot->timeGrid = warpedGrid;
        snapshot->contentRevision = contentRevision;
        snapshot->timeGridRevision = timeGridRevision;

        TimeStretchCache cache;
        const uint32_t generation = cache.beginBuild(key);
        cache.store(key, std::vector<float>(512, 1.0f), contentRevision, timeGridRevision,
                    44100.0, generation, 0);

        OpenTunePlaybackRenderer::PlaybackRegionRenderItem item;
        item.regionId = 2;
        item.source.contentKey = key;
        item.source.contentSnapshot = snapshot;
        item.source.timeStretchCache = &cache;
        std::vector<OpenTunePlaybackRenderer::PlaybackRegionRenderItem> items{item};
        ok = ok && check(warpedGrid != nullptr && !warpedGrid->isIdentity(),
                         "renderer_nonidentity_grid_setup_failed");
        ok = ok && check(OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 44100.0),
                         "nonidentity_cache_not_ready_at_prepared_rate");
        ok = ok && check(!OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 48000.0),
                         "nonidentity_cache_ready_at_wrong_rate");
        auto changedRevision = std::make_shared<EditableContentSnapshot>();
        changedRevision->timeGrid = warpedGrid;
        changedRevision->contentRevision = contentRevision + 1;
        changedRevision->timeGridRevision = timeGridRevision;
        items.front().source.contentSnapshot = changedRevision;
        ok = ok && check(!OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 44100.0),
                         "nonidentity_stale_content_revision_ready");
        items.front().source.contentSnapshot = snapshot;
        items.front().source.timeStretchCache = nullptr;
        ok = ok && check(!OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate(items, 44100.0),
                         "nonidentity_missing_cache_ready");
        items.front().source.timeStretchCache = &cache;
        ok = ok && check(OpenTunePlaybackRendererTestAccess::sourcesPreparedAtRate({}, 44100.0),
                         "empty_items_ready");
    }

    return check(ok, "renderer_source_views_prepared_contract");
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
        const auto keptBytes = cacheBytes();
        publishClip(settledKey);

        // Freeze both views before removal: the surviving clip must not pin its neighbour.
        auto removed = std::make_shared<OpenTune::PlaybackReadSource>();
        auto kept = std::make_shared<OpenTune::PlaybackReadSource>();
        const bool ready = documentService->getPlaybackReadSource(settledKey, *removed)
            && documentService->getPlaybackReadSource(keptKey, *kept)
            && removed->preparedDry.buffer && kept->preparedDry.buffer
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
    expect(latest && latest->prepared && latest->prepared->sampleRate == 96000.0,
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
                               const std::vector<juce::ARAPlaybackRegion*>& regions)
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

    host.beginEditing();
    const bool restored = host.restoreObjectsFromArchive(
        reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&archive), nullptr);
    const bool wasDeferred = !controller.readContentSnapshot(restoredKey)->noteTopologyInitialized;
    host.endEditing();
    if (!check(restored && wasDeferred, "note_topology_archive_batch_not_deferred"))
        return false;

    // The archive's Ready F0 carries no input stamp (the modifications were
    // filled through the API without a birth), so the restore clears the
    // stale analysis and arms the pending continuation instead of adopting.
    // User state survives: topology flags and archived notes stay untouched
    // and no PCM materializes without sample access.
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
    juce::String xml;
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
    if (magic != kContentArchiveMagicGolden || count < 0 || count > 64)
        return false;

    records.clear();
    for (int index = 0; index < count; ++index)
    {
        ContentArchiveRecord record;
        record.archivedId = input.readString();
        record.xml = input.readString();
        if (record.archivedId.isEmpty() || record.xml.isEmpty())
            return false;
        records.push_back(std::move(record));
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
        if (!expect(parseContentArchiveStream(archive.bytes, reboundVersion, reboundRecords),
                    "rebind_archive_parse_failed"))
            return false;

        const auto record = std::find_if(reboundRecords.begin(), reboundRecords.end(),
            [](const ContentArchiveRecord& candidate)
            {
                return candidate.archivedId == "restore-mod-1-renamed";
            });
        if (!expect(record != reboundRecords.end(), "rebind_archive_missing_record"))
            return false;

        const auto root = juce::XmlDocument::parse(record->xml);
        const auto* windowXml = root != nullptr ? root->getChildByName("SourceWindow") : nullptr;
        const auto* analysisXml = root != nullptr ? root->getChildByName("AnalysisState") : nullptr;
        expect(windowXml != nullptr
                   && windowXml->getStringAttribute("sourcePersistentId") == "restore-source-1-renamed"
                   && analysisXml != nullptr
                   && analysisXml->getStringAttribute("sourcePersistentId") == "restore-source-1-renamed",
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

juce::MemoryBlock buildContentArchiveStream(int version,
                                            const std::vector<ContentArchiveRecord>& records)
{
    juce::MemoryOutputStream output;
    output.writeInt(kContentArchiveMagicGolden);
    output.writeInt(version);
    output.writeInt(static_cast<int>(records.size()));
    for (const auto& record : records)
    {
        output.writeString(record.archivedId);
        output.writeString(record.xml);
    }
    return output.getMemoryBlock();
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
                                        ARA::ARARegionSequenceRef regionSequence)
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

    if (!expect(controller.requestReadAudioForPlaybackRegion(pendingRegions[0]) == 1
                    && controller.requestReadAudioForPlaybackRegion(readyRegions[0]) == 1,
                "content_archive_fixture_birth_failed"))
        return false;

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
    const std::vector<float> fixtureSegmentF0{440.0f, 442.5f, 445.0f, 447.5f,
                                              450.0f, 452.5f, 455.0f, 457.5f};

    OpenTune::PitchCorrectionSegment fixtureSegment;
    fixtureSegment.startFrame = 8;
    fixtureSegment.endFrame = 16;
    fixtureSegment.f0Data = fixtureSegmentF0;
    fixtureSegment.source = OpenTune::PitchCorrectionSegment::Source::HandDraw;

    auto fixtureCurve = std::make_shared<OpenTune::PitchCurve>();
    fixtureCurve->replaceOriginalAnalysis(fixtureF0, {}, 160, 16000.0);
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

    const juce::MemoryBlock v10Stream = storeFixtureStream();
    int storedVersion = 0;
    std::vector<ContentArchiveRecord> v10Records;
    if (!expect(!v10Stream.isEmpty()
                    && parseContentArchiveStream(v10Stream, storedVersion, v10Records)
                    && storedVersion == OpenTune::AraContentArchive::kVersion
                    && v10Records.size() == 2,
                "content_archive_stream_invalid"))
        return false;
    if (!expect(v10Records[0].archivedId == juce::String(pendingModificationId)
                    && v10Records[1].archivedId == juce::String(readyModificationId),
                "content_archive_stream_record_ids_mismatch"))
        return false;
    for (const auto& record : v10Records)
    {
        const auto root = juce::XmlDocument::parse(record.xml);
        expect(root != nullptr && root->hasTagName("AudioModificationContent"),
               "content_archive_stream_record_tag_mismatch");
    }

    // V10 shape: explicit source end, structured EQ, base F0, continuation flag
    // and - for the ready record - the input stamp.
    {
        const auto root = juce::XmlDocument::parse(v10Records[0].xml);
        const auto* sourceWindow = root != nullptr ? root->getChildByName("SourceWindow") : nullptr;
        const auto* editable = root != nullptr ? root->getChildByName("EditableContent") : nullptr;
        const auto* analysis = root != nullptr ? root->getChildByName("AnalysisState") : nullptr;
        const auto* note = editable != nullptr ? editable->getChildByName("Note") : nullptr;
        const auto* eq = note != nullptr ? note->getChildByName("EqSettings") : nullptr;
        const auto* correctionSegment =
            editable != nullptr ? editable->getChildByName("PitchCorrectionSegment") : nullptr;
        expect(sourceWindow != nullptr && sourceWindow->hasAttribute("endSeconds")
                   && !sourceWindow->hasAttribute("durationSeconds")
                   && eq != nullptr && eq->hasAttribute("active") && eq->getNumChildElements() == 5
                   && !eq->hasAttribute("lowCutFrequencyHz")
                   && correctionSegment != nullptr
                   && analysis != nullptr
                   && analysis->getIntAttribute("originalF0State")
                       == static_cast<int>(OpenTune::OriginalF0State::NotRequested)
                   && analysis->getStringAttribute("analysisContinuationPending") == "1"
                   && !analysis->hasAttribute("sourcePersistentId"),
               "content_archive_v10_pending_shape_mismatch");
    }
    {
        const auto root = juce::XmlDocument::parse(v10Records[1].xml);
        const auto* analysis = root != nullptr ? root->getChildByName("AnalysisState") : nullptr;
        expect(analysis != nullptr
                   && analysis->getIntAttribute("originalF0State")
                       == static_cast<int>(OpenTune::OriginalF0State::Ready)
                   && analysis->getStringAttribute("analysisContinuationPending") == "0"
                   && analysis->hasAttribute("sourcePersistentId")
                   && analysis->hasAttribute("sourceSampleGeneration")
                   && analysis->hasAttribute("sourceSampleRate")
                   && analysis->hasAttribute("numSamples")
                   && analysis->hasAttribute("numChannels"),
               "content_archive_v10_ready_stamp_shape_mismatch");
    }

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

    // V3-V10 fixture restore through the archive module: every version gate
    // resolves to the same user content.
    for (int version = 3; version <= OpenTune::AraContentArchive::kVersion; ++version)
    {
        std::vector<ContentArchiveRecord> versionRecords = v10Records;
        if (version < OpenTune::AraContentArchive::kVersion)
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
            const auto archivedWindow = OpenTune::AraContentArchive::readArchivedSourceWindow(*root, version);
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

            const auto& content = restored->content;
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
                return false;
            const auto& segments = curve->getCorrectionSegments();
            bool correctionOk = curve->getOriginalF0() == fixtureF0
                && curve->getHopSize() == 160
                && curve->getSampleRate() == 16000.0
                && curve->getErasedRanges().size() == 1
                && curve->getErasedRanges()[0].startFrame == 32
                && curve->getErasedRanges()[0].endFrameExclusive == 40
                && segments.size() == 1
                && segments[0].startFrame == 8
                && segments[0].endFrame == 16
                && segments[0].source == OpenTune::PitchCorrectionSegment::Source::HandDraw
                && segments[0].f0Data == fixtureSegmentF0;
            expect(correctionOk, "content_archive_restored_correction_layer_mismatch");

            expect(restored->analysisContinuationPending
                       && content.analysis.originalF0State == OpenTune::OriginalF0State::NotRequested,
                   "content_archive_continuation_marker_mismatch");
            expect(!restored->originalF0InputStamp.has_value(),
                   "content_archive_pending_stamp_unexpected");

            if (version == OpenTune::AraContentArchive::kVersion)
            {
                juce::XmlElement reserialized("AudioModificationContent");
                OpenTune::AraContentArchive::serializeAudioModificationContent(
                    content, restored->analysisContinuationPending,
                    restored->originalF0InputStamp, reserialized);
                expect(reserialized.toString() == versionRecords[0].xml,
                       "content_archive_v10_bytes_mismatch");
            }
        }

        {
            auto root = juce::XmlDocument::parse(versionRecords[1].xml);
            if (!expect(root != nullptr, "content_archive_ready_record_xml_invalid"))
                return false;
            const auto archivedWindow = OpenTune::AraContentArchive::readArchivedSourceWindow(*root, version);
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

            const auto curve = restored->content.analysis.pitchCurve != nullptr
                ? restored->content.analysis.pitchCurve->getSnapshot()
                : nullptr;
            expect(restored->content.notes.empty()
                       && restored->content.analysis.originalF0State == OpenTune::OriginalF0State::Ready
                       && !restored->analysisContinuationPending
                       && curve != nullptr && curve->getOriginalF0() == fixtureF0,
                   "content_archive_ready_content_mismatch");
            if (version >= OpenTune::AraContentArchive::kVersionF0Continuation)
            {
                expect(restored->originalF0InputStamp.has_value()
                           && restored->originalF0InputStamp->sourcePersistentId == juce::String(sourceId)
                           && restored->originalF0InputStamp->sourceSampleRate == 48000.0
                           && restored->originalF0InputStamp->numSamples == 9600
                           && restored->originalF0InputStamp->numChannels == 1
                           && std::abs(restored->originalF0InputStamp->sourceStartSeconds
                                       - archivedWindow->startSeconds) < 1.0e-12
                           && std::abs(restored->originalF0InputStamp->sourceEndSeconds
                                       - archivedWindow->endSeconds) < 1.0e-12,
                       "content_archive_ready_stamp_mismatch");
            }
            else
            {
                expect(!restored->originalF0InputStamp.has_value(),
                       "content_archive_legacy_stamp_not_empty");
            }

            if (version == OpenTune::AraContentArchive::kVersion)
            {
                juce::XmlElement reserialized("AudioModificationContent");
                OpenTune::AraContentArchive::serializeAudioModificationContent(
                    restored->content, restored->analysisContinuationPending,
                    restored->originalF0InputStamp, reserialized);
                expect(reserialized.toString() == versionRecords[1].xml,
                       "content_archive_v10_bytes_mismatch");
            }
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
        documentController.beginEditing();
        const bool restored = documentController.restoreObjectsFromArchive(
            reinterpret_cast<ARA::ARAArchiveReaderHostRef>(&archiving), &filter);
        pendingStateDuringRestore = controller.readOriginalF0State(pendingKey);
        readyStateDuringRestore = controller.readOriginalF0State(readyKey);
        documentController.endEditing();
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

    // Host path at V10: the restored continuation stays NotRequested and the
    // ready record adopts its archived F0 through the matching stamp.
    OpenTune::OriginalF0State pendingStateDuringRestore = OpenTune::OriginalF0State::Failed;
    OpenTune::OriginalF0State readyStateDuringRestore = OpenTune::OriginalF0State::Failed;
    if (!perturbFixture())
        return false;
    expect(applyRestore(v10Stream, 2, bothModificationIds,
                        pendingStateDuringRestore, readyStateDuringRestore),
           "content_archive_v10_host_restore_failed");
    expect(pendingStateDuringRestore == OpenTune::OriginalF0State::NotRequested
               && readyStateDuringRestore == OpenTune::OriginalF0State::Ready,
           "content_archive_v10_host_restore_state_mismatch");

    std::vector<ContentArchiveRecord> oneShotRecords;
    if (!expect(storeFixtureRecords(oneShotRecords), "content_archive_oneshot_store_failed"))
        return false;
    {
        const auto pendingRoot = juce::XmlDocument::parse(oneShotRecords[0].xml);
        const auto readyRoot = juce::XmlDocument::parse(oneShotRecords[1].xml);
        const auto* pendingAnalysis =
            pendingRoot != nullptr ? pendingRoot->getChildByName("AnalysisState") : nullptr;
        const auto* readyAnalysis =
            readyRoot != nullptr ? readyRoot->getChildByName("AnalysisState") : nullptr;
        expect(pendingAnalysis != nullptr
                   && pendingAnalysis->getStringAttribute("analysisContinuationPending") == "1"
                   && pendingAnalysis->getIntAttribute("originalF0State")
                       == static_cast<int>(OpenTune::OriginalF0State::NotRequested),
               "content_archive_v10_continuation_not_rearmed");
        expect(readyAnalysis != nullptr
                   && readyAnalysis->getStringAttribute("analysisContinuationPending") == "0"
                   && readyAnalysis->hasAttribute("sourcePersistentId"),
               "content_archive_v10_stamp_not_adopted");
    }

    // Legacy host path at V3: the Extracting migration arms the pending
    // continuation, and the stampless Ready record counts as a mismatch in the
    // existing apply loop (analysis cleared, re-analysis armed).
    std::vector<ContentArchiveRecord> legacyRecords = v10Records;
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
        const auto pendingRoot = juce::XmlDocument::parse(legacyRestoredRecords[0].xml);
        const auto readyRoot = juce::XmlDocument::parse(legacyRestoredRecords[1].xml);
        const auto* pendingAnalysis =
            pendingRoot != nullptr ? pendingRoot->getChildByName("AnalysisState") : nullptr;
        const auto* readyAnalysis =
            readyRoot != nullptr ? readyRoot->getChildByName("AnalysisState") : nullptr;
        expect(pendingAnalysis != nullptr
                   && pendingAnalysis->getStringAttribute("analysisContinuationPending") == "1"
                   && pendingAnalysis->getIntAttribute("originalF0State")
                       == static_cast<int>(OpenTune::OriginalF0State::NotRequested),
               "content_archive_legacy_continuation_not_rearmed");
        expect(readyAnalysis != nullptr
                   && readyAnalysis->getStringAttribute("analysisContinuationPending") == "1"
                   && !readyAnalysis->hasAttribute("sourcePersistentId"),
               "content_archive_legacy_stamp_mismatch_not_applied");
    }

    // Modification-only restore scope: a filter listing one modification
    // restores that record and leaves the other modification untouched.
    if (!perturbFixture())
        return false;
    std::vector<ContentArchiveRecord> pendingOnlyBaseline;
    if (!expect(storeFixtureRecords(pendingOnlyBaseline),
                "content_archive_pending_only_baseline_failed"))
        return false;
    const ARA::ARAPersistentID pendingOnlyIds[1]{pendingModificationId};
    expect(applyRestore(v10Stream, 1, pendingOnlyIds,
                        pendingStateDuringRestore, readyStateDuringRestore),
           "content_archive_pending_only_restore_failed");
    {
        const auto pendingSnapshot = controller.readContentSnapshot(pendingKey);
        expect(pendingSnapshot != nullptr && pendingSnapshot->notes.size() == fixtureNotes.size(),
               "content_archive_pending_only_restore_missing_notes");
        std::vector<ContentArchiveRecord> pendingOnlyAfter;
        if (!expect(storeFixtureRecords(pendingOnlyAfter),
                    "content_archive_pending_only_after_store_failed"))
            return false;
        expect(pendingOnlyAfter.size() == pendingOnlyBaseline.size()
                   && pendingOnlyAfter[1].xml == pendingOnlyBaseline[1].xml,
               "content_archive_pending_only_restore_touched_ready");
    }

    // Split restore: the same archive restored in two passes (pending, then
    // ready) converges to the one-shot result.
    const ARA::ARAPersistentID readyOnlyIds[1]{readyModificationId};
    expect(applyRestore(v10Stream, 1, readyOnlyIds,
                        pendingStateDuringRestore, readyStateDuringRestore),
           "content_archive_ready_only_restore_failed");
    expect(readyStateDuringRestore == OpenTune::OriginalF0State::Ready,
           "content_archive_ready_only_restore_state_mismatch");
    std::vector<ContentArchiveRecord> splitRecords;
    if (!expect(storeFixtureRecords(splitRecords), "content_archive_split_store_failed"))
        return false;
    expect(splitRecords[0].xml == oneShotRecords[0].xml
               && splitRecords[1].xml == oneShotRecords[1].xml,
           "content_archive_split_restore_diverged");

    // Corrupted record: one tampered record rejects the whole archive batch
    // before any record lands.
    if (!perturbFixture())
        return false;
    std::vector<ContentArchiveRecord> corruptedBaseline;
    if (!expect(storeFixtureRecords(corruptedBaseline),
                "content_archive_corrupted_baseline_failed"))
        return false;
    std::vector<ContentArchiveRecord> corruptedRecords = v10Records;
    {
        auto root = juce::XmlDocument::parse(corruptedRecords[1].xml);
        auto* editable = root != nullptr ? root->getChildByName("EditableContent") : nullptr;
        if (!expect(editable != nullptr, "content_archive_corruption_setup_failed"))
            return false;
        root->removeChildElement(editable, true);
        corruptedRecords[1].xml = root->toString();
    }
    const auto corruptedStream = buildContentArchiveStream(10, corruptedRecords);
    expect(!applyRestore(corruptedStream, 2, bothModificationIds,
                         pendingStateDuringRestore, readyStateDuringRestore),
           "content_archive_corrupted_record_not_rejected");
    {
        std::vector<ContentArchiveRecord> corruptedAfter;
        if (!expect(storeFixtureRecords(corruptedAfter),
                    "content_archive_corrupted_after_store_failed"))
            return false;
        const bool sameShape = corruptedAfter.size() == corruptedBaseline.size();
        expect(sameShape && corruptedAfter[0].xml == corruptedBaseline[0].xml,
               "content_archive_corrupted_record_landed_pending");
        expect(sameShape && corruptedAfter[1].xml == corruptedBaseline[1].xml,
               "content_archive_corrupted_record_landed_ready");
    }

    documentController.enableAudioSourceSamplesAccess(source, false);
    documentController.beginEditing();
    documentController.destroyPlaybackRegion(pendingRegion);
    documentController.destroyPlaybackRegion(readyRegion);
    documentController.destroyAudioModification(pendingModification);
    documentController.destroyAudioModification(readyModification);
    documentController.destroyAudioSource(source);
    documentController.endEditing();

    // ReferenceFeatures contract:
    // - archive version stays kVersion (10)
    // - status/inputFingerprint/onsetSeconds round-trip
    // - status Extracting is transient and is not persisted
    // - retired/unknown producer values discard the whole block without failing restore
    //   and without inspecting or validating fields inside the skipped block
    {
        expect(OpenTune::AraContentArchive::kVersion == 10,
               "content_archive_version_must_stay_10");

        OpenTune::ContentState standardContent;
        standardContent.notesRevision = 1;
        standardContent.pitchRevision = 2;
        standardContent.timeGridRevision = 3;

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

        standardContent.analysis.referenceFeatures.status = OpenTune::ReferenceFeatureStatus::Ready;
        standardContent.analysis.referenceFeatures.inputFingerprint = 123456789;
        standardContent.analysis.referenceFeatures.onsetSeconds = {0.25, 1.15};

        const OpenTune::SourceWindow restoreWindow{0, juce::String(sourceId), 0.0, 2.5};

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

        juce::XmlElement standardXml("AudioModificationContent");
        OpenTune::AraContentArchive::serializeAudioModificationContent(
            standardContent, false, std::nullopt, standardXml);

        const auto restoredStandard = OpenTune::AraContentArchive::restoreAudioModificationContent(
            standardXml, restoreWindow, OpenTune::AraContentArchive::kVersion);
        if (!expect(restoredStandard.has_value(), "reference_features_standard_auto_restore_failed"))
            return false;
        expect(restoredStandard->content.analysis.referenceFeatures.status
                       == OpenTune::ReferenceFeatureStatus::Ready
                   && restoredStandard->content.analysis.referenceFeatures.inputFingerprint == 123456789
                   && restoredStandard->content.analysis.referenceFeatures.onsetSeconds
                       == std::vector<double>({0.25, 1.15}),
               "reference_features_roundtrip_mismatch");

        // Write side: the transient Extracting marker never reaches the archive.
        {
            OpenTune::ContentState extractingContent(standardContent);
            extractingContent.analysis.referenceFeatures.status =
                OpenTune::ReferenceFeatureStatus::Extracting;
            juce::XmlElement extractingXml("AudioModificationContent");
            OpenTune::AraContentArchive::serializeAudioModificationContent(
                extractingContent, false, std::nullopt, extractingXml);
            auto* extractingAnalysis = extractingXml.getChildByName("AnalysisState");
            expect(extractingAnalysis != nullptr
                       && extractingAnalysis->getChildByName("ReferenceFeatures") == nullptr,
                   "reference_features_extracting_must_not_persist");
        }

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
                extractingXml, restoreWindow, OpenTune::AraContentArchive::kVersion);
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
            retiredProducerXml, restoreWindow, OpenTune::AraContentArchive::kVersion);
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
            unknownProducerInvalidStatusXml, restoreWindow, OpenTune::AraContentArchive::kVersion);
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
        const bool notesMatch = unkContent.notes.size() == stdContent.notes.size()
            && !unkContent.notes.empty()
            && unkContent.notes[0].startTime == stdContent.notes[0].startTime
            && unkContent.notes[0].endTime == stdContent.notes[0].endTime
            && unkContent.notes[0].pitch == stdContent.notes[0].pitch
            && unkContent.notes[0].originalPitch == stdContent.notes[0].originalPitch
            && unkContent.notes[0].pitchOffset == stdContent.notes[0].pitchOffset;
        const bool timeGridMatches = unkContent.timeGrid != nullptr
            && stdContent.timeGrid != nullptr
            && unkContent.timeGrid->totalDurationSeconds() == stdContent.timeGrid->totalDurationSeconds()
            && unkContent.timeGrid->isIdentity() == stdContent.timeGrid->isIdentity();
        const bool pitchCurveMatches = unkContent.analysis.pitchCurve != nullptr
            && stdContent.analysis.pitchCurve != nullptr
            && unkContent.analysis.pitchCurve->getHopSize() == stdContent.analysis.pitchCurve->getHopSize()
            && unkContent.analysis.pitchCurve->getSampleRate() == stdContent.analysis.pitchCurve->getSampleRate()
            && unkContent.analysis.pitchCurve->getSnapshot()->getOriginalF0()
                == stdContent.analysis.pitchCurve->getSnapshot()->getOriginalF0()
            && unkContent.analysis.pitchCurve->getSnapshot()->getOriginalEnergy()
                == stdContent.analysis.pitchCurve->getSnapshot()->getOriginalEnergy();
        expect(unkContent.notesRevision == stdContent.notesRevision
                   && unkContent.pitchRevision == stdContent.pitchRevision
                   && unkContent.timeGridRevision == stdContent.timeGridRevision
                   && unkContent.analysis.analysisRevision == stdContent.analysis.analysisRevision
                   && unkContent.analysis.originalF0State == stdContent.analysis.originalF0State
                   && notesMatch
                   && timeGridMatches
                   && pitchCurveMatches,
               "unknown_producer_must_preserve_other_archive_fields");
    }

    return passed;
}
}

bool runDocumentScenario()
{
    if (!runUndispatchedCompletionRegression())
        return false;

    juce::ScopedJuceInitialiser_GUI juceInitialiser;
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
    const bool noteTopologyPassed = runNoteTopologyRegression(*controller, documentController, archiving, topologyProjections);
    const bool restoreStampPassed = runArchiveRestoreStampRegression(
        documentController, archiving, *controller, regionSequence);
    const bool contentArchivePassed = runContentArchiveVersionRegression(
        documentController, archiving, *controller, regionSequence);
    const bool renderWorkSignalPassed = runRenderWorkSignalRegression(*controller);
    documentController.enableAudioSourceSamplesAccess(source, true);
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
        && contentArchivePassed && renderWorkSignalPassed && renderEntryPassed
        && documentClosePassed;
    if (passed)
        std::fprintf (stdout, "{\"event\":\"ara_lifecycle_contract\",\"result\":\"success\",\"completionGate\":\"pumped\",\"wrapperGeneration\":\"recreated\",\"noteTopology\":\"initialized_once\",\"restoreStamp\":\"adopted_or_reanalyzed\",\"contentArchive\":\"v3_to_v10\"}\n");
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

    if (!runRendererSourceViewsPreparedContract())
        return 1;

    const auto runScenario = [argv](std::string scenario)
    {
        char* childArgv[2] = { argv[0], scenario.data() };
        return OpenTuneTest::run(2, childArgv, "ARALifecycleContractTests", runChild);
    };
    int result = 0;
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
