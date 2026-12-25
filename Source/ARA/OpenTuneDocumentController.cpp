#include "OpenTuneDocumentController.h"

#include "AraContentArchive.h"
#include "OpenTuneEditorRenderer.h"
#include "OpenTunePlaybackRenderer.h"

#include "../Utils/NoteAudition.h"
#include "../Utils/PianoKeyAudition.h"

#include "../Runtime/ProcessF0Runtime.h"
#include "../Runtime/ProcessRenderRuntime.h"
#include "../DSP/F0KeyDetector.h"
#include "../Utils/TimeCoordinate.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include "../Utils/PitchCurve.h"
#include "../Inference/RenderCache.h"
#include "../Utils/SourceWindow.h"
#include "../Utils/AppLogger.h"
#include "../Content/ContentEditCommands.h"
#include "../Content/ContentSnapshotProjection.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <utility>

#if JUCE_MAC
 #include <CoreFoundation/CoreFoundation.h>
#endif

namespace OpenTune {

namespace {

constexpr int kContentPayloadArchiveMagic = 0x4F544143;
constexpr int kMinBinaryArchiveRecordBytes = 2 * sizeof(int32_t);
constexpr int kMinLegacyArchiveRecordBytes = 2; // two NUL-terminated strings

juce::String araDiagnostic(const OpenTuneDocumentController* controller)
{
    return "ARA-DIAG: dc=" + juce::String::toHexString(reinterpret_cast<uintptr_t>(controller)) + " ";
}

void requireMessageThread(const OpenTuneDocumentController* controller, const char* context) noexcept
{
    if (juce::MessageManager::existsAndIsCurrentThread())
        return;

    AppLogger::logNoThrow(araDiagnostic(controller) + context + " off message thread; ownership contract violated");
    std::terminate();
}

juce::String f0Diagnostic(const OpenTuneDocumentController* controller,
                         const juce::String& modificationId, uint64_t birthRevision)
{
    return araDiagnostic(controller) + "modification=" + modificationId.quoted()
        + " birth=" + juce::String(static_cast<juce::int64>(birthRevision)) + " ";
}

// clone hook 深拷贝项目 content：经 snapshot 投影复制值字段和可编辑真相，
// 可变 PitchCurve 由 contentStateFromSnapshot 重建独立实例（不共享），
// TimeGridSnapshot/分析标量按现有 const 快照语义共享。
// 产物是新 ContentState：contentRevision 从默认 1 开始，不继承源运行时 revision。
ContentState cloneModificationContent(const ContentState& source)
{
    ContentState copy = contentStateFromSnapshot(makeContentSnapshot(source));
    const bool hasCompletedOriginalF0 =
        source.analysis.originalF0State == OriginalF0State::Ready
        && source.analysis.pitchCurve != nullptr
        && source.analysis.pitchCurve->hasOriginalF0Data();

    if (!hasCompletedOriginalF0)
        copy.analysis.clearOriginalAnalysis();

    return copy;
}

} // namespace

struct OpenTuneDocumentController::HostTransportRelayState
{
    explicit HostTransportRelayState(OpenTuneDocumentController& document) : owner(document) {}

    void revoke() noexcept
    {
        alive = false;
#if JUCE_MAC
        if (auto timer = std::exchange(pendingFlush, nullptr))
        {
            CFRunLoopTimerInvalidate(timer);
            CFRelease(timer);
        }
#endif
    }

    OpenTuneDocumentController& owner;
    bool alive = true;
    bool flushScheduled = false;
    double pendingSeekSeconds = 0.0;
    bool pendingRestartIfPlaying = false;
#if JUCE_MAC
    CFRunLoopTimerRef pendingFlush = nullptr;
#endif
};

namespace {

bool isWindowsCubase12Host()
{
#if JUCE_WINDOWS
    if (!juce::PluginHostType{}.isCubase())
        return false;

    const auto hostPath = juce::PluginHostType::getHostPath();
    return hostPath.isNotEmpty() && isCubase12MajorVersion(juce::File(hostPath).getVersion());
#else
    return false;
#endif
}

#if JUCE_MAC
void transportFlushTimerFired(CFRunLoopTimerRef, void* info)
{
    auto flush = std::move(*static_cast<std::function<void()>*>(info));
    flush();
}

bool deferTransportFlush(CFRunLoopTimerRef& pendingFlush, std::function<void()> fn)
{
    // Mouse tracking runs in kCFRunLoopCommonModes. Logic drops playback-controller
    // calls made from that mode, so the flush waits for the default mode.
    auto* holder = new std::function<void()>(std::move(fn));
    CFRunLoopTimerContext context {};
    context.info = holder;
    context.release = [](const void* info) { delete static_cast<const std::function<void()>*>(info); };
    pendingFlush = CFRunLoopTimerCreate(
        kCFAllocatorDefault,
        CFAbsoluteTimeGetCurrent(),
        0,
        0,
        0,
        transportFlushTimerFired,
        &context);
    if (pendingFlush == nullptr)
    {
        // No timer, no flush: emitting from the mouse-tracking run-loop mode is
        // exactly what Logic drops, so the caller reports the rejection instead.
        delete holder;
        return false;
    }

    CFRunLoopAddTimer(CFRunLoopGetMain(), pendingFlush, kCFRunLoopDefaultMode);
    return true;
}
#endif

template <typename Member>
bool playbackMemberCallable(const ARA::ARAPlaybackControllerInterface* iface,
                            bool fieldPresent,
                            Member member) noexcept
{
    if (!fieldPresent)
        return false;
    return iface->*member != nullptr;
}

bool editorRendererOwnsRegion(juce::ARAEditorRenderer* renderer,
                              juce::ARAPlaybackRegion* region) noexcept
{
    if (renderer == nullptr || region == nullptr)
        return false;

    const auto& direct = renderer->getPlaybackRegions<juce::ARAPlaybackRegion>();
    if (std::find(direct.begin(), direct.end(), region) != direct.end())
        return true;

    // 精确判据：region 当前所属 sequence 是否归该 renderer。归属是 renderer →
    // sequence 的关系，直接命中即结论，无需再展开 sequence 内的 region 列表
    //（那是随 region 规模增长的扫描）。
    auto* sequence = region->getRegionSequence<juce::ARARegionSequence>();
    if (sequence == nullptr)
        return false;

    const auto& owned = renderer->getRegionSequences<juce::ARARegionSequence>();
    return std::find(owned.begin(), owned.end(), sequence) != owned.end();
}

} // namespace

OpenTuneDocumentController::OpenTuneDocumentController(const ARA::PlugIn::PlugInEntry* entry,
                                                        const ARA::ARADocumentControllerHostInstance* instance)
    : ARADocumentControllerSpecialisation(entry, instance)
    , appPreferences_({}, [this](auto scheme) { audioEditingSchemeChanged(scheme); })
    , contentRenderService_(std::make_shared<ContentRenderService>())
    , transportRelay_(std::make_shared<HostTransportRelayState>(*this))
    , renderTerminalRelay_(std::make_shared<RenderTerminalRelay>())
{
    sharedPlayHeadState_.allowStartupPreRollHold = isWindowsCubase12Host();
    sourceReadMailbox_ = std::make_shared<AraSourceReadMailbox>();
    sourceReadMailbox_->controller.store(this, std::memory_order_release);
    sourceWorker_ = std::make_unique<AraSourceWorker>(
        [mailbox = sourceReadMailbox_](AraSourceReadJobResult result)
        {
            enqueueSourceReadResult(mailbox, std::move(result));
        });
    ProcessRenderRuntime::getInstance().retainOwner();
    installDocumentRenderExecution();
    f0Flights_.sink = std::make_shared<AraF0DocumentFlights::CompletionSink>(
        [this](const std::vector<F0TaskId>& ids, const AraF0Result& result) {
            AraF0DocumentFlights::Receivers receivers;
            for (auto id : ids)
                receivers.merge(f0Flights_.take(id));
            for (const auto& receiver : receivers)
                commitF0Completion(receiver.second, result);
        });
    AppLogger::logNoThrow(araDiagnostic(this) + "DocumentController created");
}

OpenTuneDocumentController::~OpenTuneDocumentController()
{
    cancelPendingUpdate();
    // DC/ARA model ownership、F0 completion 和 DC destruction 均在消息线程串行执行。
    requireMessageThread(this, "~OpenTuneDocumentController");
    notePitchAudition_.shutdown();
    documentReception_->controller.store(nullptr, std::memory_order_release);
    sourceReadMailbox_->controller.store(nullptr, std::memory_order_release);
    AppLogger::logNoThrow(araDiagnostic(this) + "DocumentController destructor begin");
    revokeDocumentF0();
    transportRelay_->revoke();
    renderTerminalRelay_->clear();
    auditionRoute_.keyboardAudition.store(nullptr, std::memory_order_release);
    auditionRoute_.pianoKeyAudition.store(nullptr, std::memory_order_release);
    auditionRoute_.keyboardMixer.store(nullptr, std::memory_order_release);
    // Fence and stop the source worker before any reader lease or model member
    // is torn down; no source worker read can outlive this point.
    cancelAllSourceReads();
    if (sourceWorker_)
    {
        sourceWorker_->shutdown();
        sourceWorker_.reset();
    }

    // 停止渲染服务：detach execution lease（清 lease、失败收敛排队 job，
    // 等待同步回调和异步 completion 全部归还）。
    if (contentRenderService_)
        contentRenderService_->detachExecutionLease(contentRenderService_.get());

    if (contentRenderService_)
        contentRenderService_->clearAll();

    ProcessRenderRuntime::getInstance().releaseOwner();
    AppLogger::logNoThrow(araDiagnostic(this) + "DocumentController destructor end");
}

void OpenTuneDocumentController::willDestroyDocument(juce::ARADocument*)
{
    requireMessageThread(this, "willDestroyDocument");
    notePitchAudition_.close();
    // Revoke the document reception once: render callbacks the runtime still
    // holds resolve it on the message thread and drop late deliveries.
    documentReception_->controller.store(nullptr, std::memory_order_release);
    sourceReadMailbox_->controller.store(nullptr, std::memory_order_release);
    // Same instant, same fence for the fan-out: subscribers stop receiving
    // signals even when the roles outlive the document.
    renderTerminalRelay_->clear();
    cancelAllSourceReads();
    revokeDocumentF0();
    transportRelay_->revoke();
    AppLogger::logNoThrow(araDiagnostic(this) + "willDestroyDocument");
}

std::optional<SourceWindow> OpenTuneDocumentController::resolveArchivedSourceWindow(
    const AraContentArchive::ArchivedSourceWindow& archivedWindow,
    const juce::ARAAudioSource& parentSource,
    const AudioSource& source,
    const ARA::ARARestoreObjectsFilter* hostFilter)
{
    auto parentId = juce::String(parentSource.getPersistentID());
    if (hostFilter != nullptr)
    {
        for (ARA::ARASize i = 0; i < hostFilter->audioSourceIDsCount; ++i)
        {
            if (archivedWindow.sourcePersistentId != hostFilter->audioSourceArchiveIDs[i])
                continue;

            const auto currentId = juce::String::fromUTF8(hostFilter->audioSourceCurrentIDs != nullptr
                ? hostFilter->audioSourceCurrentIDs[i] : hostFilter->audioSourceArchiveIDs[i]);
            if (currentId != parentId)
                return std::nullopt;
            parentId = currentId;
            break;
        }
    }

    const SourceWindow window{0, std::move(parentId),
                              archivedWindow.startSeconds, archivedWindow.endSeconds};
    const auto& shape = source.getShape();
    const auto sourceDuration = shape.durationSeconds();
    if (!std::isfinite(sourceDuration) || window.sourceStartSeconds < 0.0
        || window.sourceEndSeconds > sourceDuration + 1.0e-6)
        return std::nullopt;

    // The archived seconds stay authoritative. These addresses only validate the readable span.
    const auto windowStartSample = TimeCoordinate::secondsToSamplesNearest(
        window.sourceStartSeconds, shape.sourceSampleRate);
    const auto windowEndSample = TimeCoordinate::secondsToSamplesNearest(
        window.sourceEndSeconds, shape.sourceSampleRate);
    if (windowStartSample < 0 || windowStartSample >= windowEndSample
        || windowEndSample > shape.numSamples)
        return std::nullopt;

    return window;
}

const ContentRenderService* OpenTuneDocumentController::getContentRenderService() const noexcept
{
    return contentRenderService_.get();
}

std::shared_ptr<ContentRenderService> OpenTuneDocumentController::getContentRenderServiceShared() const noexcept
{
    return contentRenderService_;
}

uint64_t OpenTuneDocumentController::requestNotePitchAudition(
    juce::ARAPlaybackRegion* region, PlaybackReadSource source,
    double startSeconds, double endSeconds, float targetHz)
{
    JUCE_ASSERT_MESSAGE_THREAD
    const auto* placement = region != nullptr ? findPlaybackRegion(region) : nullptr;
    if (placement == nullptr)
        return 0;

    const auto& renderers = getDocumentController()->getEditorRenderers<OpenTuneEditorRenderer>();
    for (auto* renderer : renderers)
    {
        const double rate = renderer->preparedSampleRate_.load(std::memory_order_acquire);
        if (rate <= 0.0 || !editorRendererOwnsRegion(renderer, region))
            continue;

        // A concurrent release can reject this owner after the rate check.
        const auto token = notePitchAudition_.requestForRoute(
            renderer->auditionGrant_, placement->regionId,
            renderer == renderers.back() ? std::move(source) : source,
            startSeconds, endSeconds, targetHz, renderer->preparedSampleRate_);
        if (token != 0)
            return token;
    }

    // Only the requesting window can cancel its previous session on failure.
    return 0;
}

void OpenTuneDocumentController::stopNotePitchAudition(uint64_t sessionId)
{
    JUCE_ASSERT_MESSAGE_THREAD
    notePitchAudition_.stopSession(sessionId);
}

void OpenTuneDocumentController::revokeAuditionIfOwnerLostTarget(juce::ARAPlaybackRegion* changedRegion)
{
    JUCE_ASSERT_MESSAGE_THREAD
    const auto view = notePitchAudition_.suppressionView();
    const auto activeGen = view.phase.load(std::memory_order_acquire) >> 1;
    if (activeGen == 0)
        return;

    const auto activeRegionId = view.target.load(std::memory_order_acquire);

    // 只有“归属可能缩减”的事件才需要核验：事件携带的 region 不是当前活动目标
    // 时不可能影响该归属，直接返回，避免创建/迁移无关 region 变成全量核验。
    if (changedRegion != nullptr)
    {
        const auto* changed = findPlaybackRegion(changedRegion);
        if (changed == nullptr || changed->regionId != activeRegionId)
            return;
    }

    juce::ARAPlaybackRegion* activeRegion = nullptr;
    if (const auto it = playbackRegionsById_.find(activeRegionId); it != playbackRegionsById_.end())
        activeRegion = it->second;

    OpenTuneEditorRenderer* owner = nullptr;
    for (auto* renderer : getDocumentController()->getEditorRenderers<OpenTuneEditorRenderer>())
    {
        if (renderer->auditionGrant_.load(std::memory_order_acquire) == activeGen)
        {
            owner = renderer;
            break;
        }
    }

    if (owner != nullptr && activeRegion != nullptr && editorRendererOwnsRegion(owner, activeRegion))
        return;

    notePitchAudition_.revokeAll();
}

void OpenTuneDocumentController::setKeyboardAuditionSource(std::shared_ptr<NoteAudition> source)
{
    JUCE_ASSERT_MESSAGE_THREAD
    if (source != nullptr)
        keyboardAuditionSources_.push_back(std::move(source));

    // Retained by keyboardAuditionSources_ for the document lifetime: an audio
    // callback that already loaded the pointer can finish without a lock.
    // Ownership of keyboardMixer is never reset here: the first editor renderer
    // to process a realtime block claims it and keeps mixing every later source
    // from either keyboard source, so two renderers can never mix the same
    // source concurrently. Ownership is released only by the owning renderer's
    // destructor.
    auditionRoute_.keyboardAudition.store(
        keyboardAuditionSources_.empty() ? nullptr : keyboardAuditionSources_.back().get(),
        std::memory_order_release);
}

void OpenTuneDocumentController::setPianoKeyAuditionSource(std::shared_ptr<PianoKeyAudition> source)
{
    JUCE_ASSERT_MESSAGE_THREAD
    if (source != nullptr)
        pianoKeyAuditionSources_.push_back(std::move(source));

    // Retained by pianoKeyAuditionSources_ for the document lifetime: an audio
    // callback that already loaded the pointer can finish without a lock.
    // keyboardMixer is shared with the NoteAudition source and its claim is
    // never reset here; ownership is released only by the owning renderer's
    // destructor.
    auditionRoute_.pianoKeyAudition.store(
        pianoKeyAuditionSources_.empty() ? nullptr : pianoKeyAuditionSources_.back().get(),
        std::memory_order_release);
}

double OpenTuneDocumentController::getKeyboardAuditionSampleRate()
{
    JUCE_ASSERT_MESSAGE_THREAD
    const auto* mixer = auditionRoute_.keyboardMixer.load(std::memory_order_acquire);
    double rate = 0.0;
    for (auto* renderer : getDocumentController()->getEditorRenderers<OpenTuneEditorRenderer>())
    {
        const double prepared = renderer->preparedSampleRate_.load(std::memory_order_acquire);
        if (renderer == mixer)
            return prepared > 0.0 ? prepared : 0.0;
        if (mixer != nullptr)
            continue;
        if (!(prepared > 0.0))
            continue;
        if (rate > 0.0 && prepared != rate)
            return 0.0;
        rate = prepared;
    }
    return rate;
}

OpenTuneDocumentController::RenderTerminalSubscription
OpenTuneDocumentController::subscribeRenderTerminalCallback(RenderTerminalCallback callback)
{
    JUCE_ASSERT_MESSAGE_THREAD
    return renderTerminalRelay_->subscribe(std::move(callback));
}

void OpenTuneDocumentController::unsubscribeRenderTerminalCallback(RenderTerminalSubscription subscription)
{
    JUCE_ASSERT_MESSAGE_THREAD
    renderTerminalRelay_->unsubscribe(subscription);
}

OpenTuneDocumentController::RenderTerminalRelay::Subscription
OpenTuneDocumentController::RenderTerminalRelay::subscribe(RenderTerminalCallback next)
{
    JUCE_ASSERT_MESSAGE_THREAD
    const auto subscription = nextSubscription++;
    callbacks.emplace(subscription, std::move(next));
    return subscription;
}

void OpenTuneDocumentController::RenderTerminalRelay::unsubscribe(Subscription subscription)
{
    JUCE_ASSERT_MESSAGE_THREAD
    callbacks.erase(subscription);
}

void OpenTuneDocumentController::RenderTerminalRelay::clear()
{
    JUCE_ASSERT_MESSAGE_THREAD
    callbacks.clear();
    lastCompletedRenderGeneration.clear();
}

void OpenTuneDocumentController::RenderTerminalRelay::forgetContent(ContentKey key)
{
    JUCE_ASSERT_MESSAGE_THREAD
    lastCompletedRenderGeneration.erase(key);
}

void OpenTuneDocumentController::RenderTerminalRelay::invoke(
    ContentKey key, RenderSignal signal, uint64_t renderGeneration)
{
    JUCE_ASSERT_MESSAGE_THREAD
    if (callbacks.empty())
        return;
    // A multi-chunk render queues one settled signal per chunk; every queued
    // signal observes a fully settled cache by the time it runs. Claim the
    // success once per key+render generation so only one Completed reaches the
    // editor for the same render generation.
    if (signal == RenderSignal::Completed)
    {
        const auto it = lastCompletedRenderGeneration.find(key);
        if (it != lastCompletedRenderGeneration.end() && it->second == renderGeneration)
            return;
        lastCompletedRenderGeneration[key] = renderGeneration;
    }

    std::vector<Subscription> pending;
    pending.reserve(callbacks.size());
    for (const auto& subscription : callbacks)
        pending.push_back(subscription.first);

    // Snapshot the ids, then copy each callback right before its call: a
    // callback that unsubscribes itself (or another id) is honored for the rest
    // of this round, and a callback that clears the relay leaves nothing to call.
    for (const auto subscription : pending)
    {
        const auto it = callbacks.find(subscription);
        if (it == callbacks.end())
            continue;
        if (auto callback = it->second)
            callback(key, signal);
    }
}

bool OpenTuneDocumentController::PlaybackRegionProjection::isPlaybackRenderable() const noexcept
{
    return contentKey.isValid()
        && endInPlaybackTime > startInPlaybackTime
        && endInModificationTime > startInModificationTime
        && durationInPlaybackTime == durationInModificationTime;
}

std::vector<OpenTuneDocumentController::PlaybackRegionProjection>
OpenTuneDocumentController::getPlaybackRegionProjectionsFor(
    const std::vector<juce::ARAPlaybackRegion*>& playbackRegions) const
{
    std::vector<PlaybackRegionProjection> projections;
    projections.reserve(playbackRegions.size());

    for (auto* playbackRegion : playbackRegions)
    {
        const auto* region = findPlaybackRegion(playbackRegion);
        if (region != nullptr && region->hasValidPlacement())
            projections.push_back(makeProjection(*region));
    }

    return projections;
}

std::vector<OpenTuneDocumentController::PlaybackRegionProjection>
OpenTuneDocumentController::getPlaybackRegionProjectionsForContentKey(const ContentKey& key) const
{
    std::vector<PlaybackRegionProjection> projections;
    const auto it = playbackRegionsByContentKey_.find(key);
    if (it == playbackRegionsByContentKey_.end())
        return projections;

    projections.reserve(it->second.size());
    for (auto* playbackRegion : it->second)
    {
        const auto* region = findPlaybackRegion(playbackRegion);
        if (region != nullptr && region->hasValidPlacement())
            projections.push_back(makeProjection(*region));
    }
    return projections;
}

int OpenTuneDocumentController::requestReadAudioForPlaybackRegion(
    juce::ARAPlaybackRegion* playbackRegion)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (playbackRegion == nullptr)
        return -1;

    if (findPlaybackRegion(playbackRegion) == nullptr)
        return -1;

    auto* modification = findAudioModification(playbackRegion->getAudioModification());
    if (modification == nullptr || !modification->hasContentState())
        return -1;

    auto* source = findAudioSource(modification->audioModification->getAudioSource());
    if (source == nullptr || !source->getShape().isValid())
    {
        const auto reason = source == nullptr
            ? std::string("ARA Read could not resolve its audio source")
            : "ARA Read audio source shape is invalid (channels="
                + std::to_string(source->getShape().numChannels) + ", samples="
                + std::to_string(source->getShape().numSamples) + ", sampleRate="
                + std::to_string(source->getShape().sourceSampleRate) + ")";
        failBirth(*modification, reason);
        return -1;
    }
    if (source->getAraAudioSource()->isDeactivatedForUndoHistory()
        || modification->audioModification->isDeactivatedForUndoHistory())
        return -1;

    const auto currentStamp = makeF0InputStamp(*source, *modification);

    const bool hasValidF0 = modification->hasReadyOriginalF0();
    const bool sameStamp = modification->originalF0InputStamp == currentStamp;
    const auto task = f0Flights_.taskForReceiver(modification->wrapperGeneration);
    const bool hasLiveReceiver = task.value != 0
        && ProcessF0Runtime::getInstance().araAnalysisQueue()->isActive(task);
    if (modification->birthState == AudioModificationBirthState::Materializing
        || (sameStamp && (hasLiveReceiver || (hasValidF0 && modification->birthState == AudioModificationBirthState::Ready))))
    {
        AppLogger::log(f0Diagnostic(this, modification->persistentId, modification->birthRevision)
            + "read_audio_same_input");
        return 0;
    }

    if (!source->canReadSamples())
    {
        const bool wasPending = modification->analysisContinuationPending;
        modification->birthState = AudioModificationBirthState::WaitingForSource;
        modification->analysisContinuationPending = true;
        if (!wasPending && modification->audioModification != nullptr)
            modification->audioModification->notifyContentChanged(
                juce::ARAContentUpdateScopes::tuningIsAffected(), true);
        publishContentChange(modification->contentKey());
        return -1;
    }

    modification->birthState = AudioModificationBirthState::WaitingForSource;
    modification->analysisContinuationPending = true;
    resumePendingSourceReads(source);
    if (modification->birthState == AudioModificationBirthState::Failed)
    {
        publishContentChange(modification->contentKey());
        return -1;
    }
    return 1;
}

void OpenTuneDocumentController::collectPlaybackSnapshots()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (contentRenderService_ != nullptr && contentRenderService_->collectPlaybackSnapshots())
        triggerAsyncUpdate();
}

void OpenTuneDocumentController::handleAsyncUpdate()
{
    // Retry once; any remaining readers defer reclamation to the next change.
    if (contentRenderService_ != nullptr)
        contentRenderService_->collectPlaybackSnapshots();
}

void OpenTuneDocumentController::didUpdateRegionSequenceProperties(juce::ARARegionSequence* regionSequence)
{
    // RegionSequence 属性（颜色）变化：projection 每次从 SDK 对象实时读取
    // getEffectiveColor，无需 wrapper 缓存同步；只发布 presentation。
    juce::ignoreUnused(regionSequence);
    publishPresentationChange();
}

void OpenTuneDocumentController::willBeginEditing(juce::ARADocument* document)
{
    juce::ignoreUnused(document);
    // Editing transactions never nest (ARAPlug.cpp:1031 rejects a second
    // begin), so one flag marks the whole transaction.
    editingTransaction_ = true;
}

void OpenTuneDocumentController::didEndEditing(juce::ARADocument* document)
{
    juce::ignoreUnused(document);
    initializePendingNoteTopologies();
    resumePendingSourceReads(nullptr);
    editingTransaction_ = false;
    publishLayoutChange();
}

void OpenTuneDocumentController::didUpdateAudioModificationProperties(juce::ARAAudioModification* audioModification)
{
    // 唯一 identity binding 点：doCreateAudioModification hook 只按 host pointer
    // 注册 DTO，persistentID 在其返回后由 SDK updateProperties 写入。
    auto& modification = *findAudioModification(audioModification);
    const bool created = modification.persistentId.isEmpty();
    const auto previousPersistentId = modification.persistentId;
    const auto previousContentKey = modification.contentKey();
    modification.updateIdentity(audioModification);
    bindAudioModificationIdentity(modification, previousPersistentId);
    rebindAudioModificationIndex(modification, previousPersistentId, previousContentKey);
    auto* parent = audioModification->getAudioSource();
    if (created)
        AppLogger::log(araDiagnostic(this) + "createAudioModification persistentID="
            + modification.persistentId.quoted() + " source=" + juce::String(parent->getPersistentID()).quoted());
    else if (previousPersistentId != modification.persistentId)
        AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
            + "rebind_audio_modification previous=" + previousPersistentId.quoted()
            + " contentId=" + juce::String(static_cast<juce::int64>(modification.contentIdentity.objectId)));
    if (auto* source = findAudioSource(parent))
        modification.attachSource(*source);
    if (created)
        modification.registerNoteTopologyInitialization(
            AudioEditingScheme::usesNotesPrimaryScheme(appPreferences_.getAudioEditingScheme()));
    // Note: source birth is prepared lazily by resumePendingSourceReads, not here

    publishContentChange(modification.contentKey());
}

void OpenTuneDocumentController::willDeactivateAudioModificationForUndoHistory(
    juce::ARAAudioModification* audioModification, bool deactivate)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& modification = *findAudioModification(audioModification);
    AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
        + "deactivateAudioModificationForUndoHistory edge="
        + (deactivate ? "active->inactive reason=ModificationUndo" : "inactive->active"));
    if (deactivate)
        suspendF0Reception(modification);
}

void OpenTuneDocumentController::didDeactivateAudioModificationForUndoHistory(
    juce::ARAAudioModification* audioModification, bool deactivate)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (deactivate)
        return;
    auto& modification = *findAudioModification(audioModification);
    auto* source = findAudioSource(modification.audioModification->getAudioSource());
    if (source == nullptr || !source->canReadSamples()
        || getDocumentController() == nullptr
        || getDocumentController()->isHostEditingDocument())
        return;
    if (resumePendingSourceReads(source))
        publishLayoutChange();
}

void OpenTuneDocumentController::willDestroyAudioModification(juce::ARAAudioModification* audioModification)
{
    auto& modification = *findAudioModification(audioModification);
    AppLogger::log(araDiagnostic(this) + "destroyAudioModification persistentID="
        + modification.persistentId.quoted() + " reason=Orphaned");
    revokeF0Reception(modification);
    removeCRSArtifactsForModification(modification);
    renderTerminalRelay_->forgetContent(modification.contentKey());

    // The host has already destroyed the associated playback regions (their
    // removal notifications emptied the key index). Drop the key's index entry
    // without touching possibly destroyed region handles.
    // Keep the persistent ID to ContentKey mapping for a future wrapper.
    const auto contentKey = modification.contentKey();
    if (contentKey.isValid())
        playbackRegionsByContentKey_.erase(contentKey);
    unindexAudioModification(modification);
    audioModifications_.remove_if([audioModification](const AudioModification& m)
                                  {
                                      return m.audioModification == audioModification;
                                  });

    publishContentChange(contentKey);
}

void OpenTuneDocumentController::didUpdatePlaybackRegionProperties(juce::ARAPlaybackRegion* playbackRegion)
{
    // 属性更新不是归属事件：归属只随 region 的 sequence 归属、或其 owner
    // renderer 摘除而缩减，分别由 didAddPlaybackRegionToRegionSequence 与
    // OpenTuneEditorRenderer 的移除回调核验。
    ensurePlaybackRegion(playbackRegion);
    publishLayoutChange();
}

void OpenTuneDocumentController::willDestroyPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion)
{
    removePlaybackRegion(playbackRegion);
    publishLayoutChange();
}

void OpenTuneDocumentController::didAddPlaybackRegionToRegionSequence(
    juce::ARARegionSequence* /*regionSequence*/,
    juce::ARAPlaybackRegion* playbackRegion)
{
    // 换 sequence 的最终事实（模型已迁移）：归属核验的唯一新增入口。
    revokeAuditionIfOwnerLostTarget(playbackRegion);
}

void OpenTuneDocumentController::didAddAudioSourceToDocument(juce::ARADocument* /*document*/, juce::ARAAudioSource* audioSource)
{
    const auto& source = ensureAudioSource(audioSource);
    AppLogger::log(araDiagnostic(this) + "createAudioSource persistentID="
        + source.getIdentity().persistentId.quoted());
}

void OpenTuneDocumentController::didUpdateAudioSourceProperties(juce::ARAAudioSource* audioSource)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& source = ensureAudioSource(audioSource);
    const auto previousPersistentId = source.getIdentity().persistentId;
    const auto previousShape = source.getShape();
    source.updateFrom(audioSource);
    if (previousPersistentId != source.getIdentity().persistentId)
        AppLogger::log(araDiagnostic(this) + "rebind_audio_source previous="
            + previousPersistentId.quoted() + " current=" + source.getIdentity().persistentId.quoted());
    if (!(source.getShape() == previousShape))
    {
        AppLogger::log(araDiagnostic(this) + "audio_source_shape_changed source="
            + source.getIdentity().persistentId.quoted()
            + " sampleRate=" + juce::String(previousShape.sourceSampleRate) + "->"
            + juce::String(source.getShape().sourceSampleRate)
            + " channels=" + juce::String(previousShape.numChannels) + "->"
            + juce::String(source.getShape().numChannels)
            + " samples=" + juce::String(previousShape.numSamples) + "->"
            + juce::String(source.getShape().numSamples));
        cancelSourceReads(source);
        invalidateAudioSourceContent(source);
    }
    for (auto& modification : audioModifications_)
        if (modification.audioModification != nullptr && modification.audioModification->getAudioSource() == audioSource)
            modification.attachSource(source);

    publishContentChangeForSource(audioSource);
}

void OpenTuneDocumentController::doUpdateAudioSourceContent(juce::ARAAudioSource* audioSource,
                                                            juce::ARAContentUpdateScopes scopeFlags)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (scopeFlags.affectSamples())
    {
        auto& source = *findAudioSource(audioSource);
        AppLogger::log(araDiagnostic(this) + "audio_source_samples_changed source="
            + source.getIdentity().persistentId.quoted() + " reason=SamplesChanged");
        cancelSourceReads(source);
        invalidateAudioSourceContent(source);
    }

    publishContentChangeForSource(audioSource);
}

void OpenTuneDocumentController::invalidateAudioSourceContent(AudioSource& source)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    source.incrementContentVersion();
    abortSourceF0(source, AraF0Abort::SamplesChanged);
    for (auto& modification : audioModifications_)
    {
        if (modification.hasContentState()
            && modification.audioModification->getAudioSource() == source.getAraAudioSource())
        {
            removeCRSArtifactsForModification(modification);
            modification.clearOriginalAnalysis();
        }
    }
}

void OpenTuneDocumentController::willEnableAudioSourceSamplesAccess(juce::ARAAudioSource* audioSource,
                                                                    bool enable)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& source = *findAudioSource(audioSource);
    // ARA dispatches this hook only when the requested value differs from the current one.
    AppLogger::log(araDiagnostic(this) + "enableAudioSourceSamplesAccess source="
        + source.getIdentity().persistentId.quoted()
        + (enable ? " edge=false->true" : " edge=true->false reason=SamplesDisabled"));
    if (enable)
        return;

    cancelSourceReads(source);
    abortSourceF0(source, AraF0Abort::SamplesDisabled);
    source.clearReaderLease();
}

void OpenTuneDocumentController::didEnableAudioSourceSamplesAccess(juce::ARAAudioSource* audioSource,
                                                                     bool enable)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (enable && !audioSource->isDeactivatedForUndoHistory())
    {
        auto& source = *findAudioSource(audioSource);
        source.createReaderLease();
        // Inside an edit, didEndEditing resumes the completed graph.
        if (!getDocumentController()->isHostEditingDocument())
            resumePendingSourceReads(&source);
    }

    publishLayoutChange();
}

void OpenTuneDocumentController::willDeactivateAudioSourceForUndoHistory(juce::ARAAudioSource* audioSource,
                                                                        bool deactivate)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& source = *findAudioSource(audioSource);
    AppLogger::log(araDiagnostic(this) + "deactivateAudioSourceForUndoHistory source="
        + source.getIdentity().persistentId.quoted()
        + (deactivate ? " edge=active->inactive reason=SourceUndo" : " edge=inactive->active"));
    if (!deactivate)
        return;

    cancelSourceReads(source);
    abortSourceF0(source, AraF0Abort::SourceUndo);
    source.clearReaderLease();
}

void OpenTuneDocumentController::didDeactivateAudioSourceForUndoHistory(juce::ARAAudioSource* audioSource,
                                                                       bool deactivate)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    // The host can retain its sample grant across undo/redo. Restore the reader here.
    if (deactivate || !audioSource->isSampleAccessEnabled())
        return;

    auto& source = *findAudioSource(audioSource);
    source.createReaderLease();
    if (!getDocumentController()->isHostEditingDocument())
        resumePendingSourceReads(&source);
}

void OpenTuneDocumentController::willDestroyAudioSource(juce::ARAAudioSource* audioSource)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto& destroyedSource = *findAudioSource(audioSource);
    AppLogger::log(araDiagnostic(this) + "destroyAudioSource persistentID="
        + destroyedSource.getIdentity().persistentId.quoted() + " reason=Orphaned");
    cancelSourceReads(destroyedSource);
    abortSourceF0(destroyedSource, AraF0Abort::Orphaned);
    // All modifications have already been destroyed. Erasing the source destroys its reader.
    audioSources_.erase(std::remove_if(audioSources_.begin(), audioSources_.end(),
                                       [audioSource](const AudioSource& source)
                                       {
                                           return source.matches(audioSource);
                                       }),
                        audioSources_.end());

    publishPresentationChange();
}

bool OpenTuneDocumentController::doRestoreObjectsFromStream(juce::ARAInputStream& input,
                                                             const juce::ARARestoreObjectsFilter* filter)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto logPrefix = araDiagnostic(this) + "doRestoreObjectsFromStream";
    const auto* hostFilter = filter->getHostFilter();
    AppLogger::log(logPrefix + " begin documentData="
        + (filter->shouldRestoreDocumentData() ? "true" : "false")
        + " filter=" + (hostFilter != nullptr ? "explicit" : "full"));
    const auto logMapping = [&](const char* object, const juce::String& archiveId, const juce::String& currentId) {
        AppLogger::log(logPrefix + " filter_object=" + object
            + " archive=" + archiveId.quoted() + " current=" + currentId.quoted());
    };
    if (hostFilter != nullptr)
    {
        const auto logMappings = [&](const char* object, ARA::ARASize count,
                                     const ARA::ARAPersistentID* archiveIds,
                                     const ARA::ARAPersistentID* currentIds) {
            AppLogger::log(logPrefix + " filter_object=" + object
                + " count=" + juce::String(static_cast<juce::uint64>(count)));
            for (ARA::ARASize i = 0; i < count; ++i)
                logMapping(object, juce::String::fromUTF8(archiveIds[i]),
                    juce::String::fromUTF8(currentIds != nullptr ? currentIds[i] : archiveIds[i]));
        };
        logMappings("source", hostFilter->audioSourceIDsCount,
                    hostFilter->audioSourceArchiveIDs, hostFilter->audioSourceCurrentIDs);
        logMappings("modification", hostFilter->audioModificationIDsCount,
                    hostFilter->audioModificationArchiveIDs, hostFilter->audioModificationCurrentIDs);
    }
    else
    {
        for (const auto* source : getDocument()->getAudioSources())
        {
            const auto sourceId = juce::String(source->getPersistentID());
            logMapping("source", sourceId, sourceId);
            for (const auto* modification : source->getAudioModifications())
            {
                const auto id = juce::String(modification->getPersistentID());
                logMapping("modification", id, id);
            }
        }
    }

    const auto finish = [&](bool ok, size_t applied, const juce::String& detail) {
        AppLogger::log(logPrefix + " end result=" + (ok ? "true" : "false")
            + " applied=" + juce::String(static_cast<juce::uint64>(applied)) + detail);
        if (ok && applied == 0)
            AppLogger::log(logPrefix + " restore_true_zero_applied");
        return ok;
    };

    const int magic = input.readInt();
    const int version = input.readInt();
    const int bindingCount = input.readInt();
    if (input.failed() || input.getPosition() != 3 * sizeof(int32_t))
        return finish(false, 0, " reason=archive_header_read");
    if (magic != kContentPayloadArchiveMagic)
        return finish(false, 0, " reason=archive_magic");
    if (version < AraContentArchive::kVersionMin || version > AraContentArchive::kVersion)
        return finish(false, 0, " reason=archive_version version=" + juce::String(version));
    const int64_t remainingBytes = input.getTotalLength() - input.getPosition();
    const int64_t minRecordBytes = version >= AraContentArchive::kVersion
        ? kMinBinaryArchiveRecordBytes : kMinLegacyArchiveRecordBytes;
    if (bindingCount < 0
        || static_cast<int64_t>(bindingCount) > remainingBytes / minRecordBytes)
        return finish(false, 0, " reason=archive_record_count records=" + juce::String(bindingCount));
    AppLogger::log(logPrefix + " version=" + juce::String(version) + " records=" + juce::String(bindingCount));

    struct PendingRestore
    {
        AudioModification& target;
        const AudioSource& source;
        AraContentArchive::RestoredModificationContent restored;
    };
    std::vector<PendingRestore> pending;
    const auto findTarget = [&](const juce::String& archivedId) -> AudioModification*
    {
        auto* araTarget = filter->getAudioModificationToRestoreStateWithID<juce::ARAAudioModification>(
            archivedId.toRawUTF8());
        return araTarget != nullptr ? findAudioModification(araTarget) : nullptr;
    };
    for (int i = 0; i < bindingCount; ++i)
    {
        const auto recordStart = input.getPosition();
        if (version >= AraContentArchive::kVersion)
        {
            const int idLength = input.readInt();
            if (input.failed() || input.getPosition() != recordStart + static_cast<int64_t>(sizeof(int32_t))
                || idLength <= 0
                || static_cast<int64_t>(idLength)
                    > input.getTotalLength() - input.getPosition())
                return finish(false, 0, " record=" + juce::String(i)
                    + " decode=failed reason=archive_record_id_length");
            juce::MemoryBlock idBytes(static_cast<size_t>(idLength));
            if (input.read(idBytes.getData(), idLength) != idLength || input.failed())
                return finish(false, 0, " record=" + juce::String(i)
                    + " decode=failed reason=archive_record_id_read");
            const auto archivedId = juce::String::fromUTF8(
                static_cast<const char*>(idBytes.getData()), idLength);
            auto record = " record=" + juce::String(i) + " archive=" + archivedId.quoted();
            const int payloadLength = input.readInt();
            if (input.failed() || input.getPosition() != recordStart
                    + static_cast<int64_t>(sizeof(int32_t)) + idLength
                    + static_cast<int64_t>(sizeof(int32_t))
                || payloadLength < 0
                || static_cast<int64_t>(payloadLength)
                    > input.getTotalLength() - input.getPosition())
                return finish(false, 0, record
                    + " decode=failed reason=archive_record_payload_length");
            const auto payloadStart = input.getPosition();

            // Unmatched records are skipped by position: their payload is never
            // read or decoded.
            auto* target = findTarget(archivedId);
            if (target == nullptr)
            {
                AppLogger::log(logPrefix + record + " decode=skipped_no_target");
                input.setPosition(payloadStart + payloadLength);
                continue;
            }

            juce::MemoryBlock payload(static_cast<size_t>(payloadLength));
            if (input.read(payload.getData(), payloadLength) != payloadLength || input.failed())
                return finish(false, 0, record + " decode=failed reason=archive_record_payload_read");
            auto decodedPayload = AraContentArchive::restoreAudioModificationContentBinary(payload);
            if (!decodedPayload.has_value())
                return finish(false, 0, record + " decode=failed reason=modification_payload");

            auto* parent = target->audioModification->getAudioSource();
            record += " current=" + target->persistentId.quoted()
                + " parent=" + juce::String(parent->getPersistentID()).quoted();
            const auto* source = findAudioSource(parent);
            if (source == nullptr)
                return finish(false, 0, record + " decode=failed reason=missing_live_parent");
            auto sourceWindow = resolveArchivedSourceWindow(
                decodedPayload->window, *parent, *source, hostFilter);
            if (!sourceWindow.has_value())
                return finish(false, 0, record + " decode=failed reason=source_window_or_parent_mapping");
            decodedPayload->content.sourceWindow = std::move(*sourceWindow);
            AppLogger::log(logPrefix + record + " decode=ok analysis_state="
                + juce::String(static_cast<int>(decodedPayload->content.analysis.originalF0State))
                + " continuation=" + (decodedPayload->analysisContinuationPending ? "true" : "false"));
            pending.push_back({*target, *source, AraContentArchive::RestoredModificationContent{
                std::move(decodedPayload->content),
                decodedPayload->analysisContinuationPending,
                std::move(decodedPayload->originalF0InputStamp)}});
        }
        else
        {
            const auto archivedId = input.readString();
            const auto xmlString = input.readString();
            auto record = " record=" + juce::String(i) + " archive=" + archivedId.quoted();
            const auto reject = [&](const char* reason) {
                return finish(false, 0, record + " decode=failed reason=" + reason);
            };
            if (input.failed()
                || input.getPosition() - recordStart != static_cast<juce::int64>(archivedId.getNumBytesAsUTF8() + xmlString.getNumBytesAsUTF8() + 2))
                return reject("archive_record_read");

            auto* target = findTarget(archivedId);
            if (target == nullptr)
            {
                AppLogger::log(logPrefix + record + " decode=skipped_no_target");
                continue;
            }

            auto* parent = target->audioModification->getAudioSource();
            record += " current=" + target->persistentId.quoted()
                + " parent=" + juce::String(parent->getPersistentID()).quoted();
            const auto* source = findAudioSource(parent);
            if (source == nullptr)
                return reject("missing_live_parent");
            const auto xml = juce::XmlDocument::parse(xmlString);
            if (xml == nullptr || !xml->hasTagName("AudioModificationContent"))
                return reject("modification_xml");
            const auto archivedWindow = AraContentArchive::readArchivedSourceWindow(*xml, version);
            if (!archivedWindow.has_value())
                return reject("source_window_or_parent_mapping");
            auto sourceWindow = resolveArchivedSourceWindow(*archivedWindow, *parent, *source, hostFilter);
            if (!sourceWindow.has_value())
                return reject("source_window_or_parent_mapping");
            auto restored = AraContentArchive::restoreAudioModificationContent(
                *xml, std::move(*sourceWindow), version);
            if (!restored.has_value())
                return reject("modification_content");
            AppLogger::log(logPrefix + record + " decode=ok analysis_state="
                + juce::String(static_cast<int>(restored->content.analysis.originalF0State))
                + " continuation=" + (restored->analysisContinuationPending ? "true" : "false"));
            pending.push_back({*target, *source, std::move(*restored)});
        }
    }

    if (input.failed() || input.getPosition() != input.getTotalLength())
        return finish(false, 0, " reason=archive_trailing_bytes");

    const bool notesPrimary = AudioEditingScheme::usesNotesPrimaryScheme(appPreferences_.getAudioEditingScheme());
    for (auto& entry : pending)
    {
        auto& target = entry.target;
        AppLogger::log(f0Diagnostic(this, target.persistentId, target.birthRevision)
            + "revoke_reception reason=RestoreReplacement");
        revokeF0Reception(target);
        removeCRSArtifactsForModification(target);
        target.adoptRestoredContent(std::move(entry.restored.content));
        target.birthState = AudioModificationBirthState::WaitingForSource;
        target.analysisContinuationPending = entry.restored.analysisContinuationPending;
        target.registerNoteTopologyInitialization(notesPrimary);
        target.originalF0InputStamp.reset();
        target.attachSource(entry.source);
        // Archived F0 is adopted only when its recorded input stamp still
        // matches the live parent source. This is the single decision that reads
        // the archived alias; everything after it runs on the object-based
        // runtime stamp. A mismatch (or a stamp-less older archive) keeps the
        // user's edits, clears the stale analysis and re-enters analysis once
        // through the pending continuation.
        const auto inputStamp = makeF0InputStamp(entry.source, target);
        if (target.hasReadyOriginalF0())
        {
            if (entry.restored.originalF0InputStamp
                && *entry.restored.originalF0InputStamp
                    == makeArchiveComparableStamp(inputStamp, entry.source))
            {
                AppLogger::log(f0Diagnostic(this, target.persistentId, target.birthRevision)
                    + "restore_adopted_archive_f0 stamp="
                    + entry.source.getIdentity().persistentId.quoted());
                target.originalF0InputStamp = inputStamp;
            }
            else
            {
                AppLogger::log(f0Diagnostic(this, target.persistentId, target.birthRevision)
                    + "restore_stamp_mismatch clear_original_analysis reason=RestoreStampMismatch");
                target.clearOriginalAnalysis();
                target.analysisContinuationPending = true;
            }
        }
    }

    // The host initiated the restore. Publish the completed batch to internal views only.
    if (!pending.empty())
        publishLayoutChange();
    return finish(true, pending.size(), {});
}

bool OpenTuneDocumentController::doStoreObjectsToStream(juce::ARAOutputStream& output,
                                                          const juce::ARAStoreObjectsFilter* filter)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto logPrefix = araDiagnostic(this) + "doStoreObjectsToStream";
    const auto& sources = filter->getAudioSourcesToStore();
    const auto& modifications = filter->getAudioModificationsToStore();
    juce::StringArray sourceIds, modificationIds;
    for (const auto* source : sources)
        sourceIds.add(juce::String(source->getPersistentID()).quoted());

    std::vector<const AudioModification*> bindings;
    bindings.reserve(modifications.size());
    for (auto* araMod : modifications)
    {
        const auto id = juce::String(araMod->getPersistentID());
        modificationIds.add(id.quoted());
        const auto* modification = findAudioModification(id);
        if (modification != nullptr && modification->hasContentState())
            bindings.push_back(modification);
    }
    AppLogger::log(logPrefix + " documentData=" + (filter->shouldStoreDocumentData() ? "true" : "false")
        + " source_count=" + juce::String(sourceIds.size()) + " sources=[" + sourceIds.joinIntoString(", ") + "]"
        + " modification_count=" + juce::String(modificationIds.size()) + " modifications=["
        + modificationIds.joinIntoString(", ") + "] records="
        + juce::String(static_cast<juce::uint64>(bindings.size())));

    if (bindings.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        return false;
    bool ok = output.writeInt(kContentPayloadArchiveMagic);
    ok = output.writeInt(AraContentArchive::kVersion) && ok;
    ok = output.writeInt(static_cast<int>(bindings.size())) && ok;

    for (const auto* modification : bindings)
    {
        const auto idLength = modification->persistentId.getNumBytesAsUTF8();
        if (modification->persistentId.isEmpty()
            || idLength > static_cast<size_t>(std::numeric_limits<int>::max()))
            return false;

        // The archived stamp names the source the archived analysis belongs to:
        // the live alias at save time plus the runtime input identity.
        std::optional<AraContentArchive::ArchivedF0InputStamp> archivedStamp;
        if (const auto* source = findAudioSource(modification->audioModification->getAudioSource());
            source != nullptr && modification->originalF0InputStamp.has_value())
            archivedStamp = makeArchiveComparableStamp(*modification->originalF0InputStamp, *source);

        juce::MemoryBlock payload;
        if (!AraContentArchive::serializeAudioModificationContentBinary(
                *modification->content,
                modification->analysisContinuationPending,
                archivedStamp,
                payload)
            || payload.getSize() > static_cast<size_t>(std::numeric_limits<int>::max()))
            return false;

        ok = output.writeInt(static_cast<int>(idLength)) && ok;
        ok = output.write(modification->persistentId.toRawUTF8(), idLength) && ok;
        ok = output.writeInt(static_cast<int>(payload.getSize())) && ok;
        ok = output.write(payload.getData(), payload.getSize()) && ok;
    }

    return ok;
}

juce::ARAAudioModification* OpenTuneDocumentController::doCreateAudioModification(
    juce::ARAAudioSource* audioSource,
    ARA::ARAAudioModificationHostRef hostRef,
    const juce::ARAAudioModification* optionalModificationToClone)
{
    auto* modification = new juce::ARAAudioModification(audioSource, hostRef, optionalModificationToClone);

    // SDK 在本 hook 返回后才 updateProperties（写入新 persistentID）并调用
    // didUpdateAudioModificationProperties。此处只按 host pointer 注册 DTO：
    // identity binding 由 didUpdate 唯一负责，clone 内容不得依赖 persistent ID。
    AudioModification dto;
    dto.audioModification = modification;
    dto.wrapperGeneration = nextWrapperGeneration_++;

    if (optionalModificationToClone != nullptr)
    {
        auto* sourceDto = findAudioModification(
            const_cast<juce::ARAAudioModification*>(optionalModificationToClone));
        if (sourceDto != nullptr && sourceDto->hasContentState())
        {
            // 深拷贝项目 content，不读 PCM、不启动 F0、不通知 host。
            dto.content = cloneModificationContent(*sourceDto->content);
            dto.birthState = AudioModificationBirthState::WaitingForSource;
            dto.originalF0InputStamp = sourceDto->originalF0InputStamp;
        }
    }

    audioModifications_.push_back(std::move(dto));
    indexAudioModification(audioModifications_.back());
    return modification;
}

juce::ARAPlaybackRenderer* OpenTuneDocumentController::doCreatePlaybackRenderer()
{
    auto* renderer = new OpenTunePlaybackRenderer(getDocumentController(), this,
                                                   notePitchAudition_.suppressionView());
    renderer->refreshRenderPlanFromDocument();
    return renderer;
}

juce::ARAEditorRenderer* OpenTuneDocumentController::doCreateEditorRenderer()
{
    return new OpenTuneEditorRenderer(getDocumentController(), *this, notePitchAudition_);
}

juce::ARAEditorView* OpenTuneDocumentController::doCreateEditorView()
{
    return new juce::ARAEditorView(getDocumentController());
}

AudioSource* OpenTuneDocumentController::findAudioSource(juce::ARAAudioSource* audioSource)
{
    const auto it = std::find_if(audioSources_.begin(), audioSources_.end(),
                                 [audioSource](const AudioSource& source)
                                 {
                                     return source.matches(audioSource);
                                 });
    return it != audioSources_.end() ? &*it : nullptr;
}

AudioSource& OpenTuneDocumentController::ensureAudioSource(juce::ARAAudioSource* audioSource)
{
    if (auto* existing = findAudioSource(audioSource))
        return *existing;

    AudioSource source;
    source.updateFrom(audioSource);
    audioSources_.push_back(std::move(source));
    return audioSources_.back();
}

AudioModification* OpenTuneDocumentController::findAudioModification(const juce::String& persistentId)
{
    if (persistentId.isEmpty())
        return nullptr;
    const auto it = audioModificationsByPersistentId_.find(persistentId);
    return it != audioModificationsByPersistentId_.end() ? it->second : nullptr;
}

void OpenTuneDocumentController::indexAudioModification(AudioModification& modification)
{
    if (modification.audioModification != nullptr)
        audioModificationsByHandle_[modification.audioModification] = &modification;
    if (modification.persistentId.isNotEmpty())
        audioModificationsByPersistentId_[modification.persistentId] = &modification;
    if (modification.contentKey().isValid())
        audioModificationsByContentKey_[modification.contentKey()] = &modification;
}

void OpenTuneDocumentController::unindexAudioModification(AudioModification& modification)
{
    if (modification.audioModification != nullptr)
    {
        const auto handleIt = audioModificationsByHandle_.find(modification.audioModification);
        if (handleIt != audioModificationsByHandle_.end() && handleIt->second == &modification)
            audioModificationsByHandle_.erase(handleIt);
    }
    if (modification.persistentId.isNotEmpty())
    {
        const auto idIt = audioModificationsByPersistentId_.find(modification.persistentId);
        if (idIt != audioModificationsByPersistentId_.end() && idIt->second == &modification)
            audioModificationsByPersistentId_.erase(idIt);
    }
    const auto key = modification.contentKey();
    if (key.isValid())
    {
        const auto keyIt = audioModificationsByContentKey_.find(key);
        if (keyIt != audioModificationsByContentKey_.end() && keyIt->second == &modification)
            audioModificationsByContentKey_.erase(keyIt);
    }
}

void OpenTuneDocumentController::rebindAudioModificationIndex(
    AudioModification& modification,
    const juce::String& previousPersistentId,
    const ContentKey& previousContentKey)
{
    if (modification.audioModification != nullptr)
        audioModificationsByHandle_[modification.audioModification] = &modification;

    if (previousPersistentId.isNotEmpty() && previousPersistentId != modification.persistentId)
    {
        const auto idIt = audioModificationsByPersistentId_.find(previousPersistentId);
        if (idIt != audioModificationsByPersistentId_.end() && idIt->second == &modification)
            audioModificationsByPersistentId_.erase(idIt);
    }
    if (modification.persistentId.isNotEmpty())
        audioModificationsByPersistentId_[modification.persistentId] = &modification;

    const auto currentContentKey = modification.contentKey();
    if (previousContentKey == currentContentKey)
        return;

    if (previousContentKey.isValid())
    {
        const auto keyIt = audioModificationsByContentKey_.find(previousContentKey);
        if (keyIt != audioModificationsByContentKey_.end() && keyIt->second == &modification)
            audioModificationsByContentKey_.erase(keyIt);
    }
    if (currentContentKey.isValid())
        audioModificationsByContentKey_[currentContentKey] = &modification;

    if (previousContentKey.isValid())
    {
        const auto moved = takePlaybackRegionsForContentKey(modification, previousContentKey);
        if (currentContentKey.isValid())
            for (auto* playbackRegion : moved)
                indexPlaybackRegionForContent(playbackRegion, currentContentKey);
        return;
    }

    // First binding: regions may already be registered while the identity was empty.
    if (currentContentKey.isValid())
        for (const auto& entry : playbackRegions_)
            if (entry.first->getAudioModification() == modification.audioModification)
                indexPlaybackRegionForContent(entry.first, currentContentKey);
}

ContentKey OpenTuneDocumentController::makeAudioModificationContentKey(const juce::String& persistentId)
{
    if (persistentId.isEmpty())
        return {};

    const auto existingId = araObjectIdsByPersistentId_.find(persistentId);
    if (existingId != araObjectIdsByPersistentId_.end())
        return {DomainKind::ARAAudioModification, existingId->second, 0};

    uint64_t objectId = static_cast<uint64_t>(persistentId.hashCode64());
    if (objectId == 0)
        objectId = 1469598103934665603ULL;

    while (true)
    {
        const auto existingPersistentId = araPersistentIdsByObjectId_.find(objectId);
        if (existingPersistentId == araPersistentIdsByObjectId_.end()
            || existingPersistentId->second == persistentId)
            break;

        objectId = objectId * 1099511628211ULL + 1469598103934665603ULL;
        if (objectId == 0)
            objectId = 1;
    }

    araPersistentIdsByObjectId_[objectId] = persistentId;
    araObjectIdsByPersistentId_[persistentId] = objectId;
    return {DomainKind::ARAAudioModification, objectId, 0};
}

void OpenTuneDocumentController::bindAudioModificationIdentity(AudioModification& modification,
                                                               const juce::String& previousPersistentId)
{
    if (!modification.contentIdentity.isValid())
    {
        modification.contentIdentity = makeAudioModificationContentKey(modification.persistentId);
        return;
    }

    // Mint once. The host may rewrite a live object's persistentId inside the
    // document (ARAInterface.h updateAudioSourceProperties / …Modification…), so
    // the identity stays with the object and only the alias tables move.
    if (previousPersistentId == modification.persistentId)
        return;

    if (previousPersistentId.isNotEmpty())
        araObjectIdsByPersistentId_.erase(previousPersistentId);
    if (modification.persistentId.isNotEmpty())
    {
        // A destroyed wrapper keeps its alias → objectId record so a later wrapper
        // can inherit the identity. Once a live wrapper takes that alias over, the
        // dead record stops claiming it, keeping both tables consistent.
        const auto claimed = araObjectIdsByPersistentId_.find(modification.persistentId);
        if (claimed != araObjectIdsByPersistentId_.end()
            && claimed->second != modification.contentIdentity.objectId)
            araPersistentIdsByObjectId_.erase(claimed->second);
        araObjectIdsByPersistentId_[modification.persistentId] = modification.contentIdentity.objectId;
    }
    araPersistentIdsByObjectId_[modification.contentIdentity.objectId] = modification.persistentId;
}

const AudioModification* OpenTuneDocumentController::findAudioModification(juce::ARAAudioModification* audioModification) const
{
    const auto it = audioModificationsByHandle_.find(audioModification);
    return it != audioModificationsByHandle_.end() ? it->second : nullptr;
}

AudioModification* OpenTuneDocumentController::findAudioModification(juce::ARAAudioModification* audioModification)
{
    return const_cast<AudioModification*>(
        std::as_const(*this).findAudioModification(audioModification));
}

AudioModification* OpenTuneDocumentController::findAudioModificationByContentKey(const ContentKey& key)
{
    if (!key.isValid())
        return nullptr;
    const auto it = audioModificationsByContentKey_.find(key);
    return it != audioModificationsByContentKey_.end() ? it->second : nullptr;
}

const AudioModification* OpenTuneDocumentController::findAudioModificationByContentKey(const ContentKey& key) const
{
    if (!key.isValid())
        return nullptr;
    const auto it = audioModificationsByContentKey_.find(key);
    return it != audioModificationsByContentKey_.end() ? it->second : nullptr;
}

void OpenTuneDocumentController::indexPlaybackRegionForContent(juce::ARAPlaybackRegion* playbackRegion,
                                                               const ContentKey& key)
{
    if (!key.isValid() || playbackRegion == nullptr)
        return;
    auto& handles = playbackRegionsByContentKey_[key];
    if (std::find(handles.begin(), handles.end(), playbackRegion) == handles.end())
        handles.push_back(playbackRegion);
}

void OpenTuneDocumentController::unindexPlaybackRegionForContent(juce::ARAPlaybackRegion* playbackRegion,
                                                                 const ContentKey& key)
{
    if (!key.isValid() || playbackRegion == nullptr)
        return;
    const auto it = playbackRegionsByContentKey_.find(key);
    if (it == playbackRegionsByContentKey_.end())
        return;
    auto& handles = it->second;
    handles.erase(std::remove(handles.begin(), handles.end(), playbackRegion), handles.end());
    if (handles.empty())
        playbackRegionsByContentKey_.erase(it);
}

std::vector<juce::ARAPlaybackRegion*> OpenTuneDocumentController::takePlaybackRegionsForContentKey(
    const AudioModification& modification, const ContentKey& key)
{
    std::vector<juce::ARAPlaybackRegion*> detached;
    if (!key.isValid() || modification.audioModification == nullptr)
        return detached;
    const auto it = playbackRegionsByContentKey_.find(key);
    if (it == playbackRegionsByContentKey_.end())
        return detached;

    auto& handles = it->second;
    handles.erase(std::remove_if(handles.begin(), handles.end(), [&](juce::ARAPlaybackRegion* handle) {
        if (handle->getAudioModification() != modification.audioModification)
            return false;
        detached.push_back(handle);
        return true;
    }), handles.end());
    if (handles.empty())
        playbackRegionsByContentKey_.erase(it);
    return detached;
}

PlaybackRegion* OpenTuneDocumentController::findPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion)
{
    const auto it = playbackRegions_.find(playbackRegion);
    return it != playbackRegions_.end() ? &it->second : nullptr;
}

const PlaybackRegion* OpenTuneDocumentController::findPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion) const
{
    const auto it = playbackRegions_.find(playbackRegion);
    return it != playbackRegions_.end() ? &it->second : nullptr;
}

PlaybackRegion& OpenTuneDocumentController::ensurePlaybackRegion(juce::ARAPlaybackRegion* playbackRegion)
{
    if (const auto existing = playbackRegions_.find(playbackRegion); existing != playbackRegions_.end())
        return existing->second;

    PlaybackRegion region;
    region.playbackRegion = playbackRegion;
    region.regionId = nextPlaybackRegionId_++;
    auto it = playbackRegions_.emplace(playbackRegion, region).first;
    playbackRegionsById_.emplace(it->second.regionId, playbackRegion);
    if (const auto* modification = findAudioModification(playbackRegion->getAudioModification()))
        indexPlaybackRegionForContent(playbackRegion, modification->contentKey());
    return it->second;
}

OpenTuneDocumentController::PlaybackRegionProjection
OpenTuneDocumentController::makeProjection(const PlaybackRegion& placement) const
{
    PlaybackRegionProjection projection;

    auto* playbackRegion = placement.playbackRegion;
    if (playbackRegion == nullptr)
        return projection;

    projection.playbackRegion = playbackRegion;
    projection.regionId = placement.regionId;

    // 唯一读取点：DC 消息线程 projection/render plan 构建路径。
    // 音频线程/RenderWorker 只消费 projection 快照，不访问 SDK object。
    projection.startInPlaybackTime = playbackRegion->getStartInPlaybackTime();
    projection.endInPlaybackTime = playbackRegion->getEndInPlaybackTime();
    projection.startInModificationTime = playbackRegion->getStartInAudioModificationTime();
    projection.endInModificationTime = playbackRegion->getEndInAudioModificationTime();
    projection.durationInPlaybackTime = playbackRegion->getDurationInPlaybackTime();
    projection.durationInModificationTime = playbackRegion->getDurationInAudioModificationTime();

    // ARA 标准有效颜色：getEffectiveColor 回退链仅为 region 自身 color →
    // RegionSequence color（ARA_Library/PlugIn/ARAPlug.cpp:588-594），无 musical
    // context 一级。空值表示无颜色。ARAColor 为 0.0f~1.0f 的 RGB float，不透明
    // 投影为 alpha=1.0f 的 juce::Colour。
    if (const ARA::ARAColor* color = playbackRegion->getEffectiveColor())
        projection.displayColour = juce::Colour::fromFloatRGBA(color->r, color->g, color->b, 1.0f);
    else
        projection.displayColour = std::nullopt;

    // 归属走 region 持有的 modification 对象，不走别名：宿主改写 persistentId
    // 与属性回调到达之间没有窗口期。
    const auto* modification = findAudioModification(playbackRegion->getAudioModification());
    if (modification == nullptr)
        return projection;

    projection.contentKey = modification->contentKey();
    return projection;
}

void OpenTuneDocumentController::publishLayoutChange()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    // Inside an editing transaction the changes stay unpublished: the
    // transaction end publishes the final state once.
    if (editingTransaction_)
        return;

    presentationChanges_.sendChangeMessage();
    if (auto* araDocumentController = getDocumentController())
        for (auto* renderer : araDocumentController->getPlaybackRenderers<juce::ARAPlaybackRenderer>())
            static_cast<OpenTunePlaybackRenderer*>(renderer)->refreshRenderPlanFromDocument();
    collectPlaybackSnapshots();
}

void OpenTuneDocumentController::publishContentChange(ContentKey key)
{
    publishContentChanges({key});
}

void OpenTuneDocumentController::publishContentChanges(const std::vector<ContentKey>& keys)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (editingTransaction_)
        return;

    presentationChanges_.sendChangeMessage();
    std::vector<ContentKey> affectedKeys;
    affectedKeys.reserve(keys.size());
    for (const auto& key : keys)
    {
        if (!key.isValid())
            continue;
        if (std::find(affectedKeys.begin(), affectedKeys.end(), key) != affectedKeys.end())
            continue;
        affectedKeys.push_back(key);
    }
    if (auto* araDocumentController = getDocumentController())
        if (!affectedKeys.empty())
            for (auto* renderer : araDocumentController->getPlaybackRenderers<juce::ARAPlaybackRenderer>())
                static_cast<OpenTunePlaybackRenderer*>(renderer)->refreshRenderPlanForContent(affectedKeys);
    collectPlaybackSnapshots();
}

void OpenTuneDocumentController::publishContentChangeForSource(juce::ARAAudioSource* audioSource)
{
    std::vector<ContentKey> keys;
    for (const auto& modification : audioModifications_)
    {
        if (modification.audioModification == nullptr
            || modification.audioModification->getAudioSource() != audioSource)
            continue;
        const auto key = modification.contentKey();
        if (key.isValid())
            keys.push_back(key);
    }
    publishContentChanges(keys);
}

void OpenTuneDocumentController::publishPresentationChange()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (editingTransaction_)
        return;

    presentationChanges_.sendChangeMessage();
    collectPlaybackSnapshots();
}

bool OpenTuneDocumentController::publishPlaybackReadSourceForModification(
    AudioModification& modification,
    NativePcmSource nativeSource,
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer,
    int64_t firstCanonicalSample)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (contentRenderService_ == nullptr)
        return false;

    if (nativeSource.buffer == nullptr || canonicalBuffer == nullptr)
        return false;

    if (!modification.hasContentState())
        return false;

    const auto key = modification.contentKey();

    auto readSource = makePlaybackReadSource(
        key,
        modification.snapshotContent(),
        std::move(nativeSource),
        std::move(canonicalBuffer),
        TimeCoordinate::kRenderSampleRate,
        firstCanonicalSample,
        contentRenderService_->getOrCreateRenderCache(key),
        contentRenderService_->getTimeStretchCache());

    contentRenderService_->publishPlaybackSource(key, std::move(readSource));

    // The caller publishes the content change once when the birth completes.
    return true;
}

void OpenTuneDocumentController::audioEditingSchemeChanged(AudioEditingScheme::Scheme scheme)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    const bool notesPrimary = AudioEditingScheme::usesNotesPrimaryScheme(scheme);
    for (auto& modification : audioModifications_)
        modification.registerNoteTopologyInitialization(notesPrimary);

    if (notesPrimary && !getDocumentController()->isHostEditingDocument())
        initializePendingNoteTopologies();
    // Scheme switch re-registers (and may initialize) each modification's note
    // topology, so this is a model change: it publishes through the single
    // layout entry and refreshes the frozen render plans.
    publishLayoutChange();
}

void OpenTuneDocumentController::initializePendingNoteTopologies()
{
    for (auto& modification : audioModifications_)
        initializePendingNoteTopology(modification);
}

bool OpenTuneDocumentController::initializePendingNoteTopology(
    AudioModification& modification,
    juce::ARAContentUpdateScopes additionalScopes)
{
    if (!modification.noteTopologyInitPending
        || !modification.hasReadyOriginalF0()
        || modification.content->noteTopologyInitialized
        || modification.audioModification->isDeactivatedForUndoHistory()
        || modification.audioModification->getAudioSource()->isDeactivatedForUndoHistory())
        return false;

    return generateNotesOnly(modification, {}, additionalScopes);
}

bool OpenTuneDocumentController::generateNotesOnly(ContentKey key, const NoteGeneratorParams& params)
{
    jassert(juce::MessageManager::existsAndIsCurrentThread());
    auto* modification = findAudioModificationByContentKey(key);
    if (modification == nullptr || !modification->hasContentState()
        || !generateNotesOnly(*modification, params))
        return false;
    publishContentChange(key);
    return true;
}

bool OpenTuneDocumentController::generateNotesOnly(
    AudioModification& modification,
    const NoteGeneratorParams& params,
    juce::ARAContentUpdateScopes additionalScopes)
{
    const auto snapshot = modification.snapshotContent();
    const auto patch = ContentEditCommands::planGenerateNotesOnly(*snapshot, params);
    if (!patch)
        return false;

    applyContentToModificationWithScopes(
        modification.contentKey(),
        mergeNotesRange(snapshot->notes, patch->affectedRange, patch->afterNotesInRange),
        nullptr, additionalScopes);
    submitFullModificationRender(modification.contentKey(), nullptr);
    return true;
}

bool OpenTuneDocumentController::resumePendingSourceReads(const AudioSource* onlySource,
                                                           std::vector<ContentKey>* changed)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    bool enqueued = false;
    for (auto& source : audioSources_)
    {
        if (onlySource != nullptr && &source != onlySource)
            continue;
        auto* araSource = source.getAraAudioSource();
        if (araSource == nullptr || !source.canReadSamples()
            || araSource->isDeactivatedForUndoHistory())
            continue;
        if (sourceReadJobs_.find(araSource) != sourceReadJobs_.end())
            continue;

        const auto cachedNative = source.getNativePcm();
        const bool readNeeded = cachedNative == nullptr;
        AraSourceReadJob job;
        job.sourceObject = araSource;
        job.readerLeaseGeneration = source.getReaderLeaseGeneration();
        job.contentVersion = source.getContentVersion();
        job.shape = source.getShape();
        job.cancel = std::make_shared<std::atomic<bool>>(false);
        bool needsNative = false;

        for (auto& modification : audioModifications_)
        {
            if (modification.audioModification == nullptr
                || modification.audioModification->getAudioSource() != araSource
                || modification.audioModification->isDeactivatedForUndoHistory()
                || !modification.hasContentState())
                continue;
            const auto currentStamp = makeF0InputStamp(source, modification);
            if (modification.birthState == AudioModificationBirthState::WaitingForSource
                && (modification.analysisContinuationPending
                    || modification.hasReadyOriginalF0()))
            {
                if (!modification.analysisContinuationPending)
                {
                    if (modification.originalF0InputStamp != currentStamp)
                        continue;
                    bool hasMaterializableRegion = false;
                    if (const auto regions = playbackRegionsByContentKey_.find(modification.contentKey());
                        regions != playbackRegionsByContentKey_.end())
                    {
                        for (auto* playbackRegion : regions->second)
                        {
                            const auto* region = findPlaybackRegion(playbackRegion);
                            if (region != nullptr && region->hasValidPlacement())
                            {
                                hasMaterializableRegion = true;
                                break;
                            }
                        }
                    }
                    if (!hasMaterializableRegion)
                        continue;
                }
                auto task = prepareBirthTask(modification, source, currentStamp, readNeeded, changed);
                if (task.has_value())
                {
                    job.tasks.push_back(std::move(*task));
                    needsNative = true;
                }
            }
            else if (modification.birthState == AudioModificationBirthState::Ready
                     && modification.analysisContinuationPending
                     && modification.content->analysis.originalF0State == OriginalF0State::NotRequested
                     && modification.content->audioBuffer != nullptr)
            {
                if (modification.originalF0InputStamp == currentStamp)
                {
                    AraSourceReadTask task;
                    prepareF0ResumeTask(modification, currentStamp, task);
                    job.tasks.push_back(std::move(task));
                }
                else
                {
                    // The cached canonical buffer belongs to an older input stamp:
                    // a full birth re-reads it instead of re-stamping stale audio.
                    auto task = prepareBirthTask(modification, source, currentStamp, readNeeded, changed);
                    if (task.has_value())
                    {
                        job.tasks.push_back(std::move(*task));
                        needsNative = true;
                    }
                }
            }
        }

        if (job.tasks.empty())
            continue;
        if (needsNative)
        {
            if (cachedNative != nullptr)
                job.nativePcm = cachedNative;
            else
                job.reader = source.getReaderLease();
            jassert(job.nativePcm != nullptr || job.reader != nullptr);
        }

        job.jobId = nextSourceReadJobId_++;
        SourceReadTicket ticket;
        ticket.jobId = job.jobId;
        for (const auto& task : job.tasks)
        {
            ticket.taskKeys.push_back(task.contentKey);
            if (task.analysisOnly)
                ticket.analysisOnlyKeys.push_back(task.contentKey);
        }
        sourceReadJobs_[araSource] = std::move(ticket);
        sourceWorker_->submit(std::move(job));
        enqueued = true;
    }
    return enqueued;
}

std::optional<AraSourceReadTask> OpenTuneDocumentController::prepareBirthTask(
    AudioModification& modification,
    const AudioSource& source,
    const OriginalF0InputStamp& currentStamp,
    bool readNeeded,
    std::vector<ContentKey>* changed)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto& content = *modification.content;
    const bool alreadyHasF0 = modification.originalF0InputStamp == currentStamp
        && modification.hasReadyOriginalF0();
    modification.registerNoteTopologyInitialization(
        AudioEditingScheme::usesNotesPrimaryScheme(appPreferences_.getAudioEditingScheme()));
    AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
        + "revoke_reception reason=Birth");
    revokeF0Reception(modification);
    if (!alreadyHasF0)
    {
        removeCRSArtifactsForModification(modification);
        if (modification.originalF0InputStamp.has_value()
            && modification.originalF0InputStamp != currentStamp)
            AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
                + "clear_original_analysis reason=stamp_mismatch");
        modification.clearOriginalAnalysis();
    }

    const auto fail = [this, &modification, changed](std::string reason) -> std::optional<AraSourceReadTask>
    {
        failBirth(modification, std::move(reason));
        if (changed != nullptr)
            changed->push_back(modification.contentKey());
        return std::nullopt;
    };

    // The window carries the span this content was taken from; the source alias
    // inside it is an archive declaration, never a birth condition.
    if (content.sourceWindow.durationSeconds() <= 0.0)
        return fail("ARA source window has no span (persistentId="
            + content.sourceWindow.sourcePersistentId.toStdString()
            + ", startSeconds=" + std::to_string(content.sourceWindow.sourceStartSeconds)
            + ", endSeconds=" + std::to_string(content.sourceWindow.sourceEndSeconds) + ")");

    const auto& sourceShape = source.getShape();
    if (!sourceShape.isValid())
        return fail("ARA audio source shape is invalid (channels="
            + std::to_string(sourceShape.numChannels) + ", samples="
            + std::to_string(sourceShape.numSamples) + ", sampleRate="
            + std::to_string(sourceShape.sourceSampleRate) + ")");

    modification.originalF0InputStamp = currentStamp;
    modification.analysisContinuationPending = !alreadyHasF0;

    if (readNeeded && sourceShape.numSamples > static_cast<int64_t>(std::numeric_limits<int>::max()))
        return fail("ARA source is too large for a native PCM buffer (samples="
            + std::to_string(sourceShape.numSamples) + ")");

    const auto window = canonicalWindowForSeconds(
        content.sourceWindow.sourceStartSeconds, content.sourceWindow.sourceEndSeconds);
    if (window.canonicalLength > static_cast<int64_t>(std::numeric_limits<int>::max()))
        return fail("ARA source window exceeds canonical buffer capacity (firstCanonical="
            + std::to_string(window.firstCanonicalSample) + ", endCanonical="
            + std::to_string(window.canonicalEndSample) + ")");

    if (sourceShape.sourceSampleRate == TimeCoordinate::kRenderSampleRate)
    {
        const int64_t localStart = window.firstCanonicalSample;
        const int64_t available = sourceShape.numSamples - localStart;
        const int64_t copyLength = std::min(window.canonicalLength, available);
        if (copyLength <= 0)
            return fail("ARA source window lies outside the native PCM (localStart="
                + std::to_string(localStart) + ", nativeSamples="
                + std::to_string(sourceShape.numSamples) + ")");
    }

    modification.birthState = AudioModificationBirthState::Materializing;
    AraSourceReadTask task;
    task.contentKey = modification.contentKey();
    task.wrapperGeneration = modification.wrapperGeneration;
    task.birthRevision = modification.birthRevision;
    task.window = content.sourceWindow;
    task.analysisRequested = !alreadyHasF0;
    task.analysisOnly = false;
    task.stamp = currentStamp;
    return task;
}

void OpenTuneDocumentController::prepareF0ResumeTask(
    AudioModification& modification,
    const OriginalF0InputStamp& currentStamp,
    AraSourceReadTask& task)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    AppLogger::log(f0Diagnostic(this, modification.persistentId, modification.birthRevision)
        + "revoke_reception reason=F0Resume");
    revokeF0Reception(modification);
    modification.originalF0InputStamp = currentStamp;
    modification.birthState = AudioModificationBirthState::Materializing;
    task.contentKey = modification.contentKey();
    task.wrapperGeneration = modification.wrapperGeneration;
    task.birthRevision = modification.birthRevision;
    task.window = modification.content->sourceWindow;
    task.analysisRequested = false;
    task.analysisOnly = true;
    task.stamp = currentStamp;
    task.canonicalForAnalysis = modification.content->audioBuffer;
}

OriginalF0InputStamp OpenTuneDocumentController::makeF0InputStamp(const AudioSource& source, const AudioModification& modification)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    OriginalF0InputStamp stamp;
    stamp.sourceObject = source.getAraAudioSource();
    stamp.sourceContentVersion = source.getContentVersion();
    stamp.sourceSampleRate = source.getShape().sourceSampleRate;
    stamp.numSamples = source.getShape().numSamples;
    stamp.numChannels = source.getShape().numChannels;
    if (modification.hasContentState())
    {
        stamp.sourceStartSeconds = modification.content->sourceWindow.sourceStartSeconds;
        stamp.sourceEndSeconds = modification.content->sourceWindow.sourceEndSeconds;
    }
    return stamp;
}

AraContentArchive::ArchivedF0InputStamp OpenTuneDocumentController::makeArchiveComparableStamp(
    const OriginalF0InputStamp& input, const AudioSource& source)
{
    AraContentArchive::ArchivedF0InputStamp stamp;
    stamp.sourcePersistentId = source.getIdentity().persistentId;
    stamp.sourceContentVersion = input.sourceContentVersion;
    stamp.sourceStartSeconds = input.sourceStartSeconds;
    stamp.sourceEndSeconds = input.sourceEndSeconds;
    stamp.sourceSampleRate = input.sourceSampleRate;
    stamp.numSamples = input.numSamples;
    stamp.numChannels = input.numChannels;
    return stamp;
}

bool OpenTuneDocumentController::failBirth(AudioModification& modification, std::string reason)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    modification.birthState = AudioModificationBirthState::Failed;
    modification.applyOriginalF0State(OriginalF0State::Failed);
    applyOriginalF0FailureReasonToModification(modification.contentKey(), std::move(reason));
    return false;
}

void OpenTuneDocumentController::enqueueSourceReadResult(
    const std::shared_ptr<AraSourceReadMailbox>& mailbox, AraSourceReadJobResult result)
{
    {
        std::lock_guard<std::mutex> lock(mailbox->mutex);
        mailbox->results.push_back(std::move(result));
    }
    if (!mailbox->wakePosted.exchange(true, std::memory_order_acq_rel))
    {
        const bool posted = ProcessRenderRuntime::postAsyncCallback([mailbox]
        {
            mailbox->wakePosted.store(false, std::memory_order_release);
            if (auto* controller = mailbox->controller.load(std::memory_order_acquire))
                controller->drainSourceReadResults();
        });
        if (!posted)
            mailbox->wakePosted.store(false, std::memory_order_release);
    }
}

void OpenTuneDocumentController::drainSourceReadResults()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    std::deque<AraSourceReadJobResult> results;
    {
        std::lock_guard<std::mutex> lock(sourceReadMailbox_->mutex);
        results.swap(sourceReadMailbox_->results);
    }
    if (results.empty())
        return;

    std::vector<ContentKey> changed;
    std::vector<const AudioSource*> touchedSources;
    for (auto& result : results)
    {
        if (auto* source = findAudioSource(result.sourceObject);
            source != nullptr
            && std::find(touchedSources.begin(), touchedSources.end(), source) == touchedSources.end())
            touchedSources.push_back(source);
        applySourceReadResult(std::move(result), changed);
    }
    for (auto* source : touchedSources)
        resumePendingSourceReads(source, &changed);
    if (!changed.empty())
        publishContentChanges(changed);
}

void OpenTuneDocumentController::applySourceReadResult(AraSourceReadJobResult result,
                                                      std::vector<ContentKey>& changed)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto ticketIt = sourceReadJobs_.find(result.sourceObject);
    if (ticketIt == sourceReadJobs_.end() || ticketIt->second.jobId != result.jobId)
        return;
    const SourceReadTicket ticket = std::move(ticketIt->second);
    sourceReadJobs_.erase(ticketIt);

    auto* source = findAudioSource(result.sourceObject);
    if (source == nullptr
        || !(source->getShape() == result.shape)
        || source->getContentVersion() != result.contentVersion
        || source->getReaderLeaseGeneration() != result.readerLeaseGeneration
        || !source->canReadSamples())
    {
        if (source != nullptr)
            abandonSourceReadJob(result.sourceObject, ticket);
        return;
    }

    if (result.nativePcm != nullptr)
        source->cacheNativePcm(result.nativePcm);

    const auto canonicalRate = TimeCoordinate::kRenderSampleRate;
    for (auto& task : result.tasks)
    {
        auto* modification = findAudioModificationByContentKey(task.contentKey);
        if (modification == nullptr
            || modification->wrapperGeneration != task.wrapperGeneration
            || modification->birthRevision != task.birthRevision
            || modification->birthState != AudioModificationBirthState::Materializing
            || !modification->hasContentState())
            continue;

        if (!task.failure.empty())
        {
            failBirth(*modification, task.failure);
            changed.push_back(task.contentKey);
            continue;
        }

        if (task.analysisOnly)
        {
            modification->birthState = AudioModificationBirthState::Ready;
            modification->applyOriginalF0State(OriginalF0State::Extracting);
            if (modification->audioModification != nullptr)
                modification->audioModification->notifyContentChanged(
                    juce::ARAContentUpdateScopes::tuningIsAffected(), true);
            scheduleAsyncF0Extraction(*modification, std::move(task.pcm), task.stamp);
            changed.push_back(task.contentKey);
            continue;
        }

        NativePcmSource nativeSource;
        nativeSource.buffer = result.nativePcm;
        nativeSource.sampleRate = result.shape.sourceSampleRate;
        nativeSource.firstSourceSample = 0;
        nativeSource.audioRevision = result.contentVersion;
        auto& content = *modification->content;
        content.nativeSource = nativeSource;
        content.audioBuffer = task.canonicalBuffer;
        content.sampleRate = canonicalRate;
        content.firstCanonicalSample = task.firstCanonicalSample;
        content.audioRevision = result.contentVersion;

        if (task.analysisRequested)
        {
            modification->submitSilentGaps(std::move(task.silentGaps));
            modification->applyOriginalF0State(OriginalF0State::Extracting);
            // Extracting itself is the owed-analysis marker; the continuation
            // flag only carries the debt across permission/undo interruption.
            modification->analysisContinuationPending = false;
        }

        if (!publishPlaybackReadSourceForModification(*modification,
                                                      nativeSource,
                                                      task.canonicalBuffer,
                                                      task.firstCanonicalSample))
        {
            failBirth(*modification, "ARA playback read source publication failed for contentKey="
                + std::to_string(modification->contentKey().objectId));
            changed.push_back(task.contentKey);
            continue;
        }

        modification->birthState = AudioModificationBirthState::Ready;
        if (modification->audioModification != nullptr)
            modification->audioModification->notifyContentChanged(
                juce::ARAContentUpdateScopes::samplesAreAffected()
                    + juce::ARAContentUpdateScopes::tuningIsAffected(),
                task.analysisRequested);

        if (task.analysisRequested)
            scheduleAsyncF0Extraction(*modification, std::move(task.pcm), task.stamp);
        else
            submitFullModificationRender(modification->contentKey(), nullptr);
        changed.push_back(task.contentKey);
    }

    abandonSourceReadJob(result.sourceObject, ticket);
}

void OpenTuneDocumentController::abandonSourceReadJob(juce::ARAAudioSource* sourceObject,
                                                     const SourceReadTicket& ticket)
{
    for (const auto& key : ticket.taskKeys)
    {
        auto* modification = findAudioModificationByContentKey(key);
        if (modification == nullptr || modification->audioModification == nullptr
            || modification->audioModification->getAudioSource() != sourceObject
            || modification->birthState != AudioModificationBirthState::Materializing)
            continue;
        const bool analysisOnly = std::find(ticket.analysisOnlyKeys.begin(),
                                            ticket.analysisOnlyKeys.end(),
                                            key)
            != ticket.analysisOnlyKeys.end();
        modification->birthState = analysisOnly
            ? AudioModificationBirthState::Ready
            : AudioModificationBirthState::WaitingForSource;
    }
}

void OpenTuneDocumentController::cancelSourceReads(const AudioSource& source)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* araSource = source.getAraAudioSource();
    if (araSource == nullptr)
        return;
    const auto ticketIt = sourceReadJobs_.find(araSource);
    if (ticketIt == sourceReadJobs_.end())
        return;
    const SourceReadTicket ticket = std::move(ticketIt->second);
    sourceReadJobs_.erase(ticketIt);
    if (sourceWorker_)
        sourceWorker_->cancelAndFence(araSource);
    abandonSourceReadJob(araSource, ticket);
}

void OpenTuneDocumentController::cancelAllSourceReads()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    std::vector<std::pair<juce::ARAAudioSource*, SourceReadTicket>> jobs;
    jobs.reserve(sourceReadJobs_.size());
    for (auto& entry : sourceReadJobs_)
        jobs.emplace_back(entry.first, std::move(entry.second));
    sourceReadJobs_.clear();
    if (sourceWorker_)
        sourceWorker_->cancelAllAndFence();
    for (auto& job : jobs)
        abandonSourceReadJob(job.first, job.second);
}

void OpenTuneDocumentController::abortSourceF0(const AudioSource& source, AraF0Abort reason)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const bool suspendReception = reason == AraF0Abort::SamplesDisabled
        || reason == AraF0Abort::SourceUndo;
    for (auto& modification : audioModifications_)
        if (modification.audioModification->getAudioSource() == source.getAraAudioSource())
        {
            if (suspendReception)
                modification.suspendAnalysisReception();
            else
                modification.revokeAnalysisReception();
        }

    // Look up tasks by source object identity; the host may have rebound the
    // source's persistentId while its flights were in flight.
    const auto sourceTasks = f0Flights_.revokeBySource.find(source.getAraAudioSource());
    if (sourceTasks == f0Flights_.revokeBySource.end())
        return;

    const std::set<F0TaskId> tasks = sourceTasks->second;
    for (auto id : tasks)
        f0Flights_.take(id);
    ProcessF0Runtime::getInstance().araAnalysisQueue()->abortTasks(tasks, reason);
}

void OpenTuneDocumentController::revokeDocumentF0()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    f0Flights_.sink.reset();
    if (f0Flights_.flights.empty())
        return;

    std::set<F0TaskId> tasks;
    for (const auto& entry : f0Flights_.flights)
        tasks.insert(entry.first);
    f0Flights_.flights.clear();
    f0Flights_.revokeBySource.clear();
    ProcessF0Runtime::getInstance().araAnalysisQueue()->abortTasks(tasks, AraF0Abort::Orphaned);
}

void OpenTuneDocumentController::revokeF0Reception(AudioModification& modification)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    modification.revokeAnalysisReception();
    revokeF0Receiver(modification);
}

void OpenTuneDocumentController::suspendF0Reception(AudioModification& modification)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    modification.suspendAnalysisReception();
    revokeF0Receiver(modification);
}

void OpenTuneDocumentController::revokeF0Receiver(AudioModification& modification)
{
    if (!f0Flights_.flights.empty())
        ProcessF0Runtime::getInstance().araAnalysisQueue()->revokeReceiver(f0Flights_, modification.wrapperGeneration);
}

void OpenTuneDocumentController::removeCRSArtifactsForModification(const AudioModification& modification)
{
    if (contentRenderService_ == nullptr)
        return;

    const auto key = modification.contentKey();
    if (!key.isValid())
        return;

    contentRenderService_->removePlaybackSource(key);
    contentRenderService_->removeRenderCache(key);
}

void OpenTuneDocumentController::scheduleAsyncF0Extraction(
    AudioModification& modification, AraF0Pcm pcm, const OriginalF0InputStamp& stamp)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (!f0Flights_.sink)
        return;

    const auto logPrefix = f0Diagnostic(this, modification.persistentId, modification.birthRevision);
    AppLogger::log(logPrefix + "submit source="
        + juce::String(modification.audioModification->getAudioSource()->getPersistentID()).quoted());
    AraF0Submission submission{AraF0Admission::Closing, {}};
    if (auto* queue = ProcessF0Runtime::getInstance().araAnalysisQueue())
    {
        const AraF0LocalKey key{stamp, F0ExtractionService::snapshotAraConfig(pcm.sourceSampleRate)};
        submission = queue->submit(f0Flights_, key, std::move(pcm),
            {modification.contentKey(), modification.wrapperGeneration,
             modification.birthRevision, stamp});
        switch (submission.admission)
        {
            case AraF0Admission::Accepted:
            case AraF0Admission::Attached:
                f0Flights_.revokeBySource[modification.audioModification->getAudioSource()]
                    .insert(submission.taskId);
                break;
            case AraF0Admission::QueueFull:
            case AraF0Admission::InvalidInput:
            case AraF0Admission::Closing:
                break;
        }
    }
    AppLogger::log(logPrefix + "submit_result=" + juce::String(static_cast<int>(submission.admission))
        + " task=" + juce::String(static_cast<juce::uint64>(submission.taskId.value)));

    const char* reason;
    switch (submission.admission)
    {
        case AraF0Admission::Accepted:
        case AraF0Admission::Attached:
            return;
        case AraF0Admission::QueueFull:
            reason = "F0 extraction queue is full";
            break;
        case AraF0Admission::InvalidInput:
            reason = "F0 extraction submission was rejected: invalid input";
            break;
        case AraF0Admission::Closing:
            reason = "F0 extraction queue is closing";
            break;
    }
    modification.applyOriginalF0State(OriginalF0State::Failed);
    applyOriginalF0FailureReasonToModification(modification.contentKey(), reason);
}

void OpenTuneDocumentController::commitF0Completion(const AraF0Target& target, const AraF0Result& result)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    if (!f0Flights_.sink)
        return;

    auto* mod = findAudioModificationByContentKey(target.key);
    if (mod == nullptr)
    {
        AppLogger::log(araDiagnostic(this) + "commit_discarded reason=reception_revoked contentId="
            + juce::String(static_cast<juce::int64>(target.key.objectId)));
        return;
    }

    const auto logPrefix = f0Diagnostic(this, mod->persistentId, target.birthRevision);
    if (mod->wrapperGeneration != target.wrapperGeneration
        || mod->birthRevision != target.birthRevision
        || !mod->hasContentState()
        || mod->originalF0InputStamp != target.stamp)
    {
        AppLogger::log(logPrefix + "commit_discarded reason=reception_revoked");
        return;
    }

    auto* hostModification = mod->audioModification;
    auto* parent = hostModification->getAudioSource();
    const auto* source = findAudioSource(parent);
    if (source == nullptr || !source->canReadSamples()
        || parent->isDeactivatedForUndoHistory() || hostModification->isDeactivatedForUndoHistory()
        || makeF0InputStamp(*source, *mod) != target.stamp)
    {
        AppLogger::log(logPrefix + "commit_discarded reason=input_unavailable_or_changed");
        return;
    }

    AppLogger::log(logPrefix + "commit success=" + (result.errorMessage.empty() ? "true" : "false")
        + " frames=" + juce::String(static_cast<juce::uint64>(result.f0.size())));
    collectPlaybackSnapshots();
    if (!result.errorMessage.empty())
    {
        mod->applyOriginalF0State(OriginalF0State::Failed);
        applyOriginalF0FailureReasonToModification(target.key, result.errorMessage,
                                                   result.gpuInferenceFailed);
        AppLogger::error("ARA-F0: extraction failed reason=" + juce::String(result.errorMessage));
        return;
    }

    if (mod->content->analysis.detectedKey.origin != Origin::Manual)
    {
        F0KeyDetector detector;
        const auto detectedKey = detector.detect(result.f0, result.energy);
        if (detectedKey.origin != Origin::Unset)
            mod->applyDetectedKey(detectedKey);
    }

    std::shared_ptr<PitchCurve> pitchCurve;
    if (mod->content->analysis.pitchCurve != nullptr)
        pitchCurve = mod->content->analysis.pitchCurve->deriveCopy();
    else
        pitchCurve = std::make_shared<PitchCurve>();
    pitchCurve->replaceOriginalAnalysis(result.f0, result.energy, result.hopSize, result.f0SampleRate);
    applyOriginalF0ToModification(target.key, std::move(pitchCurve));
    AppLogger::log(logPrefix + "commit_applied");
}

// Per architecture: DC owns CRS and installs render execution lease.
// The lease is detached in destructor to prevent dangling callback.

void OpenTuneDocumentController::installDocumentRenderExecution()
{
    ContentRenderService::ExecutionLease lease;
    lease.owner = contentRenderService_.get();
    const std::weak_ptr<ContentRenderService> weakContentRenderService = contentRenderService_;
    const std::weak_ptr<DocumentReception> reception = documentReception_;
    const std::weak_ptr<RenderTerminalRelay> renderTerminalRelay = renderTerminalRelay_;
    lease.renderJobCallback = [weakContentRenderService, reception, renderTerminalRelay](RenderJob& job)
    {
        if (auto contentRenderService = weakContentRenderService.lock())
            OpenTuneDocumentController::processDocumentRenderJob(
                std::move(contentRenderService), job,
                reception, renderTerminalRelay);
    };
    lease.renderFailureCallback = [reception, renderTerminalRelay](const RenderJob& job, const juce::String& reason) {
        OpenTuneDocumentController::postApplicationRenderFailure(
            reception, job.contentKey, job.contentRevision,
            reason, job.renderCache);
        dispatchRenderSignal(reception, renderTerminalRelay, job.contentKey, RenderSignal::Failed);
    };
    lease.backendChangedCallback = [reception]() {
        const auto token = reception.lock();
        if (auto* controller = token ? token->controller.load(std::memory_order_acquire) : nullptr)
            controller->invalidateAllModificationCaches();
    };

    contentRenderService_->attachExecutionLease(std::move(lease));
}

void OpenTuneDocumentController::dispatchRenderSignal(
    const std::weak_ptr<DocumentReception>& reception,
    const std::weak_ptr<RenderTerminalRelay>& renderTerminalRelay,
    ContentKey key,
    RenderSignal signal,
    uint64_t renderGeneration)
{
    // ARA only guarantees that a host stays on one model thread; that thread is
    // not necessarily JUCE's message thread (didEndEditing reaches the entry
    // publish synchronously). Every off-thread entry takes exactly one
    // cross-thread delivery; anything already on the message thread fans out
    // inline with no extra hop.
    if (!juce::MessageManager::getInstance()->isThisTheMessageThread())
    {
        ProcessRenderRuntime::postAsyncCallback(
            [reception, renderTerminalRelay, key, signal, renderGeneration] {
                dispatchRenderSignal(reception, renderTerminalRelay, key, signal, renderGeneration);
            });
        return;
    }

    if (auto alive = reception.lock(); alive == nullptr
        || alive->controller.load(std::memory_order_acquire) == nullptr)
        return;
    if (auto terminalRelay = renderTerminalRelay.lock())
        terminalRelay->invoke(key, signal, renderGeneration);
}

void OpenTuneDocumentController::postApplicationRenderFailure(
    const std::weak_ptr<DocumentReception>& reception,
    ContentKey key,
    uint64_t contentRevision,
    const juce::String& reason,
    std::shared_ptr<RenderCache> renderCache)
{
    ProcessRenderRuntime::postAsyncCallback(
        [reception, key, contentRevision, reason,
         renderCache = std::move(renderCache)]() mutable
    {
        if (auto alive = reception.lock(); alive == nullptr
            || alive->controller.load(std::memory_order_acquire) == nullptr)
            return;
        ProcessRenderRuntime::displayApplicationRenderFailure(
            key, contentRevision, reason, std::move(renderCache));
    });
}

void OpenTuneDocumentController::processDocumentRenderJob(
    std::shared_ptr<ContentRenderService> contentRenderService,
    RenderJob& job,
    std::weak_ptr<DocumentReception> reception,
    std::weak_ptr<RenderTerminalRelay> renderTerminalRelay)
{
    if (job.renderCache == nullptr)
    {
        AppLogger::error("ARA-DIAG: render job dropped without cache");
        postApplicationRenderFailure(reception, job.contentKey, job.contentRevision,
                                     "ARA render job has no RenderCache", {});
        dispatchRenderSignal(reception, renderTerminalRelay, job.contentKey, RenderSignal::Failed);
        return;
    }

    if (!job.contentSnapshot)
    {
        AppLogger::error("ARA-DIAG: render job failed without content snapshot");
        if (job.renderCache->completeChunkRenderFailure(job.startSample, job.targetRevision))
            postApplicationRenderFailure(reception, job.contentKey, job.contentRevision,
                                         "Render job has no content snapshot", job.renderCache);
        dispatchRenderSignal(reception, renderTerminalRelay, job.contentKey, RenderSignal::Failed);
        return;
    }

    ProcessRenderRuntime::CompletionContext completion;
    completion.applicationFailure = [reception](
        ContentKey key, uint64_t contentRevision,
        const juce::String& reason, std::shared_ptr<RenderCache> renderCache) {
        postApplicationRenderFailure(reception, key, contentRevision,
                                     reason, std::move(renderCache));
    };
    const auto renderCache = job.renderCache;
    const auto contentKey = job.contentKey;
    completion.chunkSettled = [reception, renderTerminalRelay, renderCache, contentKey](
        ContentKey, std::shared_ptr<const EditableContentSnapshot>,
        std::shared_ptr<const juce::AudioBuffer<float>>, double) {
        const auto token = reception.lock();
        auto* controller = token ? token->controller.load(std::memory_order_acquire) : nullptr;
        if (controller == nullptr)
            return;
        controller->collectPlaybackSnapshots();

        // Take the settled state before fanning out: a subscriber may advance the
        // cache generation synchronously from its callback (the next edit), and
        // the Completed claim must name the generation this settlement finished.
        const auto state = renderCache->getStateSnapshot();
        dispatchRenderSignal(reception, renderTerminalRelay, contentKey, RenderSignal::WorkChanged);
        if (state.canonicalSettled)
            dispatchRenderSignal(reception, renderTerminalRelay, contentKey,
                                 RenderSignal::Completed, state.renderGeneration);
    };
    completion.chunkFailed = [reception, renderTerminalRelay](ContentKey key, const juce::String&) {
        dispatchRenderSignal(reception, renderTerminalRelay, key, RenderSignal::Failed);
    };
    ProcessRenderRuntime::getInstance().processChunkRenderJob(
        std::move(contentRenderService), job, std::move(completion));
}

std::shared_ptr<const EditableContentSnapshot> OpenTuneDocumentController::snapshotAudioModification(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState())
        return nullptr;

    // AudioModification adds the cached AudioSource shape to the common projection.
    return mod->snapshotContent();
}

void OpenTuneDocumentController::submitModificationRenderRanges(
    ContentKey key,
    const PlaybackReadSource& readSource,
    std::vector<PlaybackSampleGeometry::SampleSpan> requestRanges,
    std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    // 唯一的区间钳制点：canonical 样本域。
    const int64_t totalSamples = readSource.canonicalBuffer->getNumSamples();
    for (auto& range : requestRanges)
    {
        range.begin = juce::jlimit<int64_t>(0, totalSamples, range.begin);
        range.end = juce::jlimit<int64_t>(0, totalSamples, range.end);
    }
    requestRanges.erase(
        std::remove_if(requestRanges.begin(), requestRanges.end(),
                       [](const PlaybackSampleGeometry::SampleSpan& range) { return range.empty(); }),
        requestRanges.end());
    if (requestRanges.empty())
        return;

    if (!snapshot || !contentRenderService_->republishPlaybackSource(key, snapshot))
        return;

    if (!snapshot->hasUsableOriginalF0())
        return;

    // Dispatch WorkChanged only when reconciliation changes the work state.
    if (contentRenderService_->submitRenderRequest(
            key, readSource, std::move(snapshot), requestRanges,
            appPreferences_.getState().shared.lightPitchCorrectionEnabled))
        dispatchRenderSignal(documentReception_, renderTerminalRelay_, key, RenderSignal::WorkChanged);
}

void OpenTuneDocumentController::requestModificationRenderRanges(
    ContentKey key,
    const std::vector<NoteRangeSeconds>& affectedRanges,
    std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    if (contentRenderService_ != nullptr)
    {
        PlaybackReadSource readSource;
        if (contentRenderService_->resolveRenderSource(key, readSource))
        {
            std::vector<PlaybackSampleGeometry::SampleSpan> requestRanges;
            requestRanges.reserve(affectedRanges.size());
            for (const auto& range : affectedRanges)
            {
                const int64_t startSample =
                    TimeCoordinate::secondsToSamplesFloor(range.startSeconds, readSource.canonicalSampleRate);
                const int64_t endSample =
                    TimeCoordinate::secondsToSamplesCeil(range.endSeconds, readSource.canonicalSampleRate);
                if (endSample > startSample)
                    requestRanges.push_back({startSample, endSample});
            }
            submitModificationRenderRanges(
                key, readSource, std::move(requestRanges), std::move(snapshot));
        }
    }
    // 事务末尾唯一内容发布：republish 成功与否都不跳过文档发布。
    publishContentChange(key);
}

void OpenTuneDocumentController::requestFullModificationRender(
    ContentKey key,
    std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    submitFullModificationRender(key, std::move(snapshot));
    publishContentChange(key);
}

void OpenTuneDocumentController::submitFullModificationRender(
    ContentKey key,
    std::shared_ptr<const EditableContentSnapshot> snapshot)
{
    if (contentRenderService_ == nullptr)
        return;
    if (!snapshot)
        snapshot = snapshotAudioModification(key);
    if (!snapshot)
        return;

    PlaybackReadSource readSource;
    if (contentRenderService_->resolveRenderSource(key, readSource))
    {
        submitModificationRenderRanges(
            key, readSource,
            std::vector<PlaybackSampleGeometry::SampleSpan>{
                {0, readSource.canonicalBuffer->getNumSamples()}},
            std::move(snapshot));
    }
}

// 失效 + 立即排队整段重算：重算完成前播放退回干声。两段各走一遍 modification 列表，
// 中间不交错，避免重算请求先于失效落地。
void OpenTuneDocumentController::invalidateAllModificationCaches()
{
    if (contentRenderService_ == nullptr)
        return;

    for (const auto& mod : audioModifications_)
    {
        if (!mod.isRenderable())
            continue;
        const auto key = mod.contentKey();
        if (!key.isValid())
            continue;
        if (auto cache = contentRenderService_->getRenderCache(key))
        {
            cache->clear();
            // clear() 本身不产生工作态事件；ARA 的渲染工作态只走 RenderSignal 中继
            // （editor 侧据此把 RenderWork 打脏），不补这一条徽章会停在旧进度。
            dispatchRenderSignal(documentReception_, renderTerminalRelay_, key,
                                 RenderSignal::WorkChanged);
        }
    }
    bool hasRenderRequests = false;
    for (const auto& mod : audioModifications_)
    {
        if (!mod.isRenderable())
            continue;
        submitFullModificationRender(mod.contentKey(), nullptr);
        hasRenderRequests = true;
    }
    if (hasRenderRequests)
        publishLayoutChange();
}

void OpenTuneDocumentController::removePlaybackRegion(juce::ARAPlaybackRegion* playbackRegion)
{
    const auto it = playbackRegions_.find(playbackRegion);
    if (it == playbackRegions_.end())
        return;

    const auto regionId = it->second.regionId;
    notePitchAudition_.revokeRegion(regionId);
    playbackRegionsById_.erase(regionId);
    if (const auto* modification = findAudioModification(playbackRegion->getAudioModification()))
        unindexPlaybackRegionForContent(playbackRegion, modification->contentKey());
    playbackRegions_.erase(it);
}

auto OpenTuneDocumentController::resolveSeekablePlaybackController()
{
    auto* dc = getDocumentController();
    auto* controller = dc != nullptr ? dc->getHostPlaybackController() : nullptr;
    struct SeekablePlaybackController
    {
        decltype(controller) playbackController;
        const ARA::ARAPlaybackControllerInterface* iface;
        const char* reason;
    };

    if (controller == nullptr)
        return SeekablePlaybackController{nullptr, nullptr, "no_controller"};

    const ARA::ARAPlaybackControllerInterface* iface = controller->getInterface();
    if (iface == nullptr)
        return SeekablePlaybackController{nullptr, nullptr, "no_interface"};

    if (!playbackMemberCallable(iface,
            ARA_IMPLEMENTS_FIELD(iface, ARAPlaybackControllerInterface, requestSetPlaybackPosition),
            &ARA::ARAPlaybackControllerInterface::requestSetPlaybackPosition))
        return SeekablePlaybackController{nullptr, nullptr, "missing_seek"};

    return SeekablePlaybackController{controller, iface, nullptr};
}

bool OpenTuneDocumentController::logicHostIsPlaying() const noexcept
{
    return juce::PluginHostType{}.isLogic()
        && sharedPlayHeadState_.isPlaying.load(std::memory_order_acquire);
}

bool OpenTuneDocumentController::requestCommitPlaybackPosition(double timeInSeconds)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto& relay = transportRelay_;
    if (!relay->alive || resolveSeekablePlaybackController().reason != nullptr)
        return false;

    relay->pendingSeekSeconds = timeInSeconds;
    relay->pendingRestartIfPlaying = logicHostIsPlaying();
    return scheduleHostTransportFlush(relay->flushScheduled, [this] { return postHostTransportFlush(); });
}

// 一次手势只记录一次请求，宿主调用放在消息循环下一拍发出，调用栈不嵌在鼠标事件里。
// 这是 REAPER / Cubase 播放中定位生效的前提：宿主在自己的事件循环里收到定位请求。
bool OpenTuneDocumentController::postHostTransportFlush()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
   #if JUCE_MAC
    // Logic 在 mouse tracking 模式（kCFRunLoopCommonModes）里丢弃播放控制调用，
    // flush 必须等到默认模式：CFRunLoopTimer 投递，仍走同一个 flushHostTransport()。
    return deferTransportFlush(transportRelay_->pendingFlush,
        [weak = std::weak_ptr<HostTransportRelayState>(transportRelay_)]
        {
            const auto relay = weak.lock();
            if (!relay)
                return;
            if (auto timer = std::exchange(relay->pendingFlush, nullptr))
            {
                CFRunLoopTimerInvalidate(timer);
                CFRelease(timer);
            }
            if (relay->alive)
                relay->owner.flushHostTransport();
        });
   #else
    const auto weak = std::weak_ptr<HostTransportRelayState>(transportRelay_);
    return juce::MessageManager::callAsync([weak]()
    {
        if (const auto relay = weak.lock(); relay && relay->alive)
            relay->owner.flushHostTransport();
    });
   #endif
}

bool OpenTuneDocumentController::flushHostTransport()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto& relay = transportRelay_;
    if (!relay->alive || !relay->flushScheduled)
        return false;

    const double seekSeconds = std::exchange(relay->pendingSeekSeconds, 0.0);
    const bool restartIfPlaying = std::exchange(relay->pendingRestartIfPlaying, false);
    relay->flushScheduled = false;

    const auto logResult = [seekSeconds, restartIfPlaying](bool emitted, const char* reason)
    {
        auto line = "ARA-TRANSPORT: host=" + juce::String(seekSeconds, 6)
            + " restart=" + juce::String(restartIfPlaying ? "true" : "false")
            + " emitted=" + juce::String(emitted ? "true" : "false");
        if (reason != nullptr)
            line += juce::String(" reason=") + reason;
        AppLogger::log(line);
        return emitted;
    };

    const auto [playbackController, iface, reason] = resolveSeekablePlaybackController();
    if (reason != nullptr)
        return logResult(false, reason);

    if (restartIfPlaying)
    {
        if (!playbackMemberCallable(iface,
                ARA_IMPLEMENTS_FIELD(iface, ARAPlaybackControllerInterface, requestStopPlayback),
                &ARA::ARAPlaybackControllerInterface::requestStopPlayback))
            return logResult(false, "missing_stop");
        if (!playbackMemberCallable(iface,
                ARA_IMPLEMENTS_FIELD(iface, ARAPlaybackControllerInterface, requestStartPlayback),
                &ARA::ARAPlaybackControllerInterface::requestStartPlayback))
            return logResult(false, "missing_start");

        playbackController->requestStopPlayback();
    }
    playbackController->requestSetPlaybackPosition(seekSeconds);
    if (restartIfPlaying)
        playbackController->requestStartPlayback();

    return logResult(true, nullptr);
}

// -----------------------------------------------------------------------
// 编辑器只读内容访问器实现
// -----------------------------------------------------------------------

std::shared_ptr<const juce::AudioBuffer<float>> OpenTuneDocumentController::readAudioBuffer(ContentKey key) const
{
    PlaybackReadSource crsSrc;
    if (contentRenderService_ != nullptr && contentRenderService_->getPlaybackReadSource(key, crsSrc) && crsSrc.canonicalBuffer != nullptr)
        return crsSrc.canonicalBuffer;
    return nullptr;
}

std::shared_ptr<const PitchCurveSnapshot> OpenTuneDocumentController::readPitchCurve(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return nullptr;
    return mod->content->analysis.pitchCurve != nullptr
        ? mod->content->analysis.pitchCurve->getSnapshot()
        : nullptr;
}

OriginalF0State OpenTuneDocumentController::readOriginalF0State(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return OriginalF0State::NotRequested;
    return mod->content->analysis.originalF0State;
}


DetectedKey OpenTuneDocumentController::readDetectedKey(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return {};
    return mod->content->analysis.detectedKey;
}

PitchShiftSettings OpenTuneDocumentController::readPitchShift(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return {};
    return mod->content->pitchShiftSettings;
}

std::shared_ptr<const EditableContentSnapshot>
OpenTuneDocumentController::readContentSnapshot(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return nullptr;
    return mod->snapshotContent();
}

// ARA mutation API implementations — Processor delegates ARA writes here

bool OpenTuneDocumentController::applyContentToModification(
    const ContentKey& key,
    std::optional<std::vector<Note>> notes,
    std::shared_ptr<PitchCurve> curve)
{
    return applyContentToModificationWithScopes(
        key, std::move(notes), std::move(curve),
        juce::ARAContentUpdateScopes::nothingIsAffected());
}

bool OpenTuneDocumentController::applyContentToModificationWithScopes(
    const ContentKey& key,
    std::optional<std::vector<Note>> notes,
    std::shared_ptr<PitchCurve> curve,
    juce::ARAContentUpdateScopes additionalScopes)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    if (!notes.has_value() && curve == nullptr) return false;

    const bool notesChanged = notes.has_value();
    const bool curveChanged = curve != nullptr;
    mod->applyContent(std::move(notes), std::move(curve));

    // 一次提交只发一次内容变更：scope 是本次实际改动域的并集。
    auto scopes = juce::ARAContentUpdateScopes::samplesAreAffected();
    if (notesChanged)
        scopes = scopes + juce::ARAContentUpdateScopes::notesAreAffected();
    if (curveChanged)
        scopes = scopes + juce::ARAContentUpdateScopes::tuningIsAffected();
    scopes = scopes + additionalScopes;
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(scopes, true);

    return true;
}

bool OpenTuneDocumentController::applyVolumeEnvelopeToModification(const ContentKey& key,
                                                                   AutomationLane envelope)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyVolumeEnvelope(envelope);

    // Notify ARA host of content change for cache/save state invalidation
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::samplesAreAffected(), true);

    return true;
}

void OpenTuneDocumentController::republishPlaybackSourceForModification(ContentKey key)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState())
        return;
    if (contentRenderService_ == nullptr)
        return;

    contentRenderService_->republishPlaybackSource(key, mod->snapshotContent());
    publishContentChange(key);
}

std::string OpenTuneDocumentController::readOriginalF0FailureReason(ContentKey key) const
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    const auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState())
        return {};
    return mod->content->analysis.originalF0FailureReason;
}

std::deque<OriginalF0FailureEvent>
OpenTuneDocumentController::takeOriginalF0FailureEvents()
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    std::deque<OriginalF0FailureEvent> events;
    events.swap(pendingF0FailureEvents_);
    return events;
}

bool OpenTuneDocumentController::applyOriginalF0ToModification(const ContentKey& key, std::shared_ptr<PitchCurve> curve)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyOriginalF0(std::move(curve));

    // 原始 F0 只是分析结果：冻结计划对分析结果仍有效，按 tuningIsAffected 事件同步。
    // 只有生成音符拓扑时才产生内容变更（内层只提交渲染与源快照，这里按 key 发布一次）。
    const bool generatedNotes = initializePendingNoteTopology(
        *mod, juce::ARAContentUpdateScopes::tuningIsAffected());
    if (generatedNotes)
    {
        publishContentChange(key);
        return true;
    }
    mod->audioModification->notifyContentChanged(
        juce::ARAContentUpdateScopes::tuningIsAffected(), true);
    publishPresentationChange();
    return true;
}

bool OpenTuneDocumentController::applyTimeGridToModification(const ContentKey& key, std::shared_ptr<const TimeGridSnapshot> grid)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState() || grid == nullptr || !grid->isIdentity()) return false;
    if (!mod->applyTimeGrid(std::move(grid)))
        return false;

    auto snapshot = mod->snapshotContent();
    contentRenderService_->republishPlaybackSource(key, snapshot);
    publishContentChange(key);

    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::timelineIsAffected(), true);

    return true;
}

bool OpenTuneDocumentController::applyPitchShiftStateToModification(const ContentKey& key,
                                                                     const PitchShiftEditState& state)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    if (!mod->applyPitchShiftState(state)) return false;
    
    // Notify ARA host of content change for cache/save state invalidation
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::samplesAreAffected()
                + juce::ARAContentUpdateScopes::notesAreAffected()
                + juce::ARAContentUpdateScopes::tuningIsAffected(),
            true);

    return true;
}

bool OpenTuneDocumentController::applyDetectedKeyToModification(const ContentKey& key, const DetectedKey& detectedKey)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyDetectedKey(detectedKey);
    
    // Notify ARA host of content change for cache/save state invalidation
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::harmoniesAreAffected(), true);
    
    publishPresentationChange();
    return true;
}

bool OpenTuneDocumentController::applyOriginalF0StateToModification(const ContentKey& key, const OriginalF0State& state)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyOriginalF0State(state);
    
    // Notify ARA host of content change for cache/save state invalidation
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::tuningIsAffected(), true);
    
    publishPresentationChange();
    return true;
}

bool OpenTuneDocumentController::applyOriginalF0FailureReasonToModification(
    const ContentKey& key, std::string reason, bool gpuInferenceFailed)
{
    jassert(juce::MessageManager::getInstance()->isThisTheMessageThread());
    auto* mod = findAudioModificationByContentKey(key);
    if (mod == nullptr || !mod->hasContentState()) return false;
    mod->applyOriginalF0FailureReason(std::move(reason));
    pendingF0FailureEvents_.push_back({key,
        juce::String(mod->content->analysis.originalF0FailureReason), gpuInferenceFailed});
    if (mod->audioModification != nullptr)
        mod->audioModification->notifyContentChanged(
            juce::ARAContentUpdateScopes::tuningIsAffected(), true);
    publishPresentationChange();
    return true;
}

} // namespace OpenTune

const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory()
{
    return juce::ARADocumentControllerSpecialisation::createARAFactory<OpenTune::OpenTuneDocumentController>();
}
