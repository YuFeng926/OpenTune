#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_events/juce_events.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <map>
#include <optional>
#include <list>
#include <vector>
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>

#include "AudioModification.h"
#include "AudioSource.h"
#include "AraSourceWorker.h"
#include "AraContentArchive.h"
#include "../Audio/NotePitchAudition.h"
#include "../Render/ContentRenderService.h"
#include "../Runtime/ProcessRenderRuntime.h"
#include "../Services/F0ExtractionService.h"
#include "../Content/ContentKey.h"
#include "../Content/OriginalF0FailureEvent.h"
#include "../Utils/AppPreferences.h"
#include "../Utils/Note.h"
#include "../Utils/PlaybackSampleGeometry.h"
#include "../Utils/PlayHeadState.h"
#include "PlaybackRegion.h"

namespace OpenTune {

class OpenTuneEditorRenderer;
class NoteAudition;
class PianoKeyAudition;
struct RenderJob;
struct NoteGeneratorParams;

// Both keyboard sources are shared. Their single mixer is claimed with a CAS.
struct AuditionRoute
{
    std::atomic<NoteAudition*> keyboardAudition{nullptr};
    std::atomic<PianoKeyAudition*> pianoKeyAudition{nullptr};
    std::atomic<juce::ARAEditorRenderer*> keyboardMixer{nullptr};
};

class OpenTuneDocumentController : public juce::ARADocumentControllerSpecialisation,
                                   private juce::AsyncUpdater
{
public:
    struct PlaybackRegionProjection
    {
        juce::ARAPlaybackRegion* playbackRegion{nullptr};
        uint64_t regionId{0};
        std::optional<juce::Colour> displayColour;
        double startInPlaybackTime{0.0};
        double endInPlaybackTime{0.0};
        double startInModificationTime{0.0};
        double endInModificationTime{0.0};
        double durationInPlaybackTime{0.0};
        double durationInModificationTime{0.0};

        ContentKey contentKey;

        bool isPlaybackRenderable() const noexcept;
    };

    OpenTuneDocumentController(const ARA::PlugIn::PlugInEntry* entry,
                               const ARA::ARADocumentControllerHostInstance* instance);

    ~OpenTuneDocumentController() override;

    AppPreferences& getAppPreferences() noexcept { return appPreferences_; }
    juce::ChangeBroadcaster& presentationChanges() noexcept { return presentationChanges_; }
    bool generateNotesOnly(ContentKey key, const NoteGeneratorParams& params);

    const ContentRenderService* getContentRenderService() const noexcept;
    std::shared_ptr<ContentRenderService> getContentRenderServiceShared() const noexcept;
    // ARA mutation/render API — processor 通过这些 API 请求 ARA 渲染
    void requestModificationRenderRanges(
        ContentKey key,
        const std::vector<NoteRangeSeconds>& affectedRanges,
        std::shared_ptr<const EditableContentSnapshot> snapshot);
    void requestFullModificationRender(
        ContentKey key,
        std::shared_ptr<const EditableContentSnapshot> snapshot = nullptr);
    void invalidateAllModificationCaches();
    // ============================================================
    // 编辑器只读内容访问器（通过 ContentKey 路由到 AudioModification + CRS）
    // ARA 模式下编辑器不经过 content owner，直接读 AudioModification.content
    // ============================================================

    /** 从 CRS 读取音频 buffer */
    std::shared_ptr<const juce::AudioBuffer<float>> readAudioBuffer(ContentKey key) const;

    /** 从 AudioModification.content.analysis 读取不可变 pitch curve 快照 */
    std::shared_ptr<const PitchCurveSnapshot> readPitchCurve(ContentKey key) const;

    /** 读取 OriginalF0 状态 */
    OriginalF0State readOriginalF0State(ContentKey key) const;
    std::string readOriginalF0FailureReason(ContentKey key) const;
    std::deque<OriginalF0FailureEvent> takeOriginalF0FailureEvents();

    /** 读取调性检测结果 */
    DetectedKey readDetectedKey(ContentKey key) const;

    /** 读取音高移调设置 */
    PitchShiftSettings readPitchShift(ContentKey key) const;

    /** Phase 4: 返回 EditableContentSnapshot — 唯一的跨域 snapshot 类型 */
    std::shared_ptr<const EditableContentSnapshot> readContentSnapshot(ContentKey key) const;

    std::vector<PlaybackRegionProjection> getPlaybackRegionProjectionsFor(
        const std::vector<juce::ARAPlaybackRegion*>& playbackRegions) const;
    // 内容键 → 该键的全部 region 投影（O(1) 索引）；renderer 增量刷新按 key 取用。
    std::vector<PlaybackRegionProjection> getPlaybackRegionProjectionsForContentKey(
        const ContentKey& key) const;
    // 用户 Read 入口：只读取当前内容范围内的首个 PlaybackRegion。
    // archive 恢复且已有有效 F0 的内容由 resumePendingSourceReads 自动读取，无需此入口。
    int requestReadAudioForPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion);
    void collectPlaybackSnapshots();

    void didUpdateRegionSequenceProperties(juce::ARARegionSequence* regionSequence) override;
    void willBeginEditing(juce::ARADocument* document) override;
    void didEndEditing(juce::ARADocument* document) override;
    void willDestroyDocument(juce::ARADocument* document) override;

    void didUpdateAudioModificationProperties(juce::ARAAudioModification* audioModification) override;
    void willDeactivateAudioModificationForUndoHistory(juce::ARAAudioModification* audioModification,
                                                       bool deactivate) override;
    void didDeactivateAudioModificationForUndoHistory(juce::ARAAudioModification* audioModification,
                                                      bool deactivate) override;
    void willDestroyAudioModification(juce::ARAAudioModification* audioModification) override;

    void didUpdatePlaybackRegionProperties(juce::ARAPlaybackRegion* playbackRegion) override;
    void willDestroyPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion) override;
    void didAddPlaybackRegionToRegionSequence(juce::ARARegionSequence* regionSequence,
                                              juce::ARAPlaybackRegion* playbackRegion) override;

    void didAddAudioSourceToDocument(juce::ARADocument* document, juce::ARAAudioSource* audioSource) override;
    void didUpdateAudioSourceProperties(juce::ARAAudioSource* audioSource) override;
    void doUpdateAudioSourceContent(juce::ARAAudioSource* audioSource,
                                    juce::ARAContentUpdateScopes scopeFlags) override;
    void willEnableAudioSourceSamplesAccess(juce::ARAAudioSource* audioSource,
                                            bool enable) override;
    void didEnableAudioSourceSamplesAccess(juce::ARAAudioSource* audioSource,
                                           bool enable) override;
    void willDeactivateAudioSourceForUndoHistory(juce::ARAAudioSource* audioSource,
                                                 bool deactivate) override;
    void didDeactivateAudioSourceForUndoHistory(juce::ARAAudioSource* audioSource,
                                                bool deactivate) override;

    void willDestroyAudioSource(juce::ARAAudioSource* audioSource) override;

    // Committed seek. On Logic, a seek issued while the host is playing is
    // flushed as stop, then position, then start. Other hosts get a position
    // request only. A gesture only records the request and the host call is
    // issued on the next message-loop turn, so true means queued, not executed.
    // false means rejected.
    bool requestCommitPlaybackPosition(double timeInSeconds);

protected:
    bool doRestoreObjectsFromStream(juce::ARAInputStream& input,
                                    const juce::ARARestoreObjectsFilter* filter) override;
    bool doStoreObjectsToStream(juce::ARAOutputStream& output,
                                const juce::ARAStoreObjectsFilter* filter) override;

    juce::ARAAudioModification* doCreateAudioModification(
        juce::ARAAudioSource* audioSource,
        ARA::ARAAudioModificationHostRef hostRef,
        const juce::ARAAudioModification* optionalModificationToClone) override;
    juce::ARAPlaybackRenderer* doCreatePlaybackRenderer() override;
    juce::ARAEditorRenderer* doCreateEditorRenderer() override;
    juce::ARAEditorView* doCreateEditorView() override;

private:
    void handleAsyncUpdate() override;

    // Single submission entry for every render-range request: clamps the spans
    // once against the resolved canonical buffer, republishes the source and
    // then submits. The request* entries only resolve the source and translate
    // their input into spans.
    void submitModificationRenderRanges(
        ContentKey key,
        const PlaybackReadSource& readSource,
        std::vector<PlaybackSampleGeometry::SampleSpan> requestRanges,
        std::shared_ptr<const EditableContentSnapshot> snapshot);
    void submitFullModificationRender(
        ContentKey key,
        std::shared_ptr<const EditableContentSnapshot> snapshot);
    bool applyContentToModificationWithScopes(
        const ContentKey& key,
        std::optional<std::vector<Note>> notes,
        std::shared_ptr<PitchCurve> curve,
        juce::ARAContentUpdateScopes additionalScopes);
    AppPreferences appPreferences_;
    juce::ChangeBroadcaster presentationChanges_;
    bool editingTransaction_{false};
    std::vector<AudioSource> audioSources_;
    std::list<AudioModification> audioModifications_;
    std::unordered_map<juce::ARAAudioModification*, AudioModification*> audioModificationsByHandle_;
    std::unordered_map<juce::String, AudioModification*> audioModificationsByPersistentId_;
    std::unordered_map<ContentKey, AudioModification*> audioModificationsByContentKey_;
    std::unordered_map<juce::ARAPlaybackRegion*, PlaybackRegion> playbackRegions_;
    std::unordered_map<uint64_t, juce::ARAPlaybackRegion*> playbackRegionsById_;
    std::unordered_map<ContentKey, std::vector<juce::ARAPlaybackRegion*>> playbackRegionsByContentKey_;
    uint64_t nextPlaybackRegionId_{1};
    std::map<uint64_t, juce::String> araPersistentIdsByObjectId_;
    std::map<juce::String, uint64_t> araObjectIdsByPersistentId_;

    std::shared_ptr<ContentRenderService> contentRenderService_;

    // True when the host is Logic and document-shared transport reports playing.
    bool logicHostIsPlaying() const noexcept;

    struct HostTransportRelayState;
    std::shared_ptr<HostTransportRelayState> transportRelay_;
    // Message thread only: only an accepted post coalesces subsequent seeks.
    template <typename Post>
    static bool scheduleHostTransportFlush(bool& flushScheduled, Post post)
    {
        if (!flushScheduled)
            flushScheduled = post();
        return flushScheduled;
    }
    bool postHostTransportFlush();
    bool flushHostTransport();
    auto resolveSeekablePlaybackController();

    AraF0DocumentFlights f0Flights_;
    std::deque<OriginalF0FailureEvent> pendingF0FailureEvents_;
    struct SourceReadTicket
    {
        uint64_t jobId{0};
        std::vector<ContentKey> taskKeys;
        std::vector<ContentKey> analysisOnlyKeys;
    };
    std::shared_ptr<AraSourceReadMailbox> sourceReadMailbox_;
    std::unique_ptr<AraSourceWorker> sourceWorker_;
    std::unordered_map<juce::ARAAudioSource*, SourceReadTicket> sourceReadJobs_;
    uint64_t nextSourceReadJobId_{1};
    // Only the message thread dereferences the controller. Revoke it at
    // document teardown, before a queued settlement can touch the controller.
    struct DocumentReception
    {
        explicit DocumentReception(OpenTuneDocumentController& owner) : controller(&owner) {}
        std::atomic<OpenTuneDocumentController*> controller;
    };
    std::shared_ptr<DocumentReception> documentReception_ = std::make_shared<DocumentReception>(*this);
    uint64_t nextWrapperGeneration_{1};

    // Document-level shared PlayHeadState: all ARA roles within this document
    // share one canonical transport truth. Realtime editor renderers publish;
    // playback renderers may be ahead and do not. UI reads via
    // getSharedPlayHeadState().
    PlayHeadState sharedPlayHeadState_;

    AudioSource* findAudioSource(juce::ARAAudioSource* audioSource);
    AudioSource& ensureAudioSource(juce::ARAAudioSource* audioSource);
    AudioModification* findAudioModification(const juce::String& persistentId);
    AudioModification* findAudioModification(juce::ARAAudioModification* audioModification);
    const AudioModification* findAudioModification(juce::ARAAudioModification* audioModification) const;
    void indexAudioModification(AudioModification& modification);
    void unindexAudioModification(AudioModification& modification);
    void rebindAudioModificationIndex(AudioModification& modification,
                                      const juce::String& previousPersistentId,
                                      const ContentKey& previousContentKey);
    void indexPlaybackRegionForContent(juce::ARAPlaybackRegion* playbackRegion, const ContentKey& key);
    void unindexPlaybackRegionForContent(juce::ARAPlaybackRegion* playbackRegion, const ContentKey& key);
    std::vector<juce::ARAPlaybackRegion*> takePlaybackRegionsForContentKey(
        const AudioModification& modification, const ContentKey& key);
    // Mints the content identity once per wrapper and afterwards only moves the
    // alias bookkeeping: a host may rewrite a live object's persistentId, and
    // every keyed artifact stays with the object.
    void bindAudioModificationIdentity(AudioModification& modification,
                                       const juce::String& previousPersistentId);
    ContentKey makeAudioModificationContentKey(const juce::String& persistentId);

private:
    // Internal lookup — mutation API callers should use applyXxxToModification() instead
    AudioModification* findAudioModificationByContentKey(const ContentKey& key);
    const AudioModification* findAudioModificationByContentKey(const ContentKey& key) const;

public:
    // 文档级音符移调试听：UI 实例投递请求，拥有当前编辑 region 的 editor renderer 混音。
    uint64_t requestNotePitchAudition(juce::ARAPlaybackRegion* region, PlaybackReadSource source,
                                      double startSeconds, double endSeconds, float targetHz);
    void stopNotePitchAudition(uint64_t sessionId);

    // Keyboard auditions (clicked notes and piano keys). The editor view owns them, but
    // as an item FX in REAPER that instance is a playback renderer and gets no audio
    // blocks while stopped, so the realtime editor renderer of the document mixes them
    // instead.
    void setKeyboardAuditionSource(std::shared_ptr<NoteAudition> source);
    void setPianoKeyAuditionSource(std::shared_ptr<PianoKeyAudition> source);

    /** Message thread: keyboard audition output rate. A claimed mixer owns it;
     *  otherwise all prepared editor renderers must agree. */
    double getKeyboardAuditionSampleRate();

    // Message-thread render work-state notification. The editor consumes every
    // signal as one RenderWork heartbeat mark; Completed/Failed additionally
    // drive the post-edit audition.
    enum class RenderSignal : uint8_t
    {
        WorkChanged, // render work state moved (submit, chunk settled)
        Completed,   // canonical render settled; deduped once per key+render generation
        Failed       // render failed
    };
    using RenderTerminalCallback = std::function<void(ContentKey, RenderSignal)>;
    using RenderTerminalSubscription = uint64_t;
    RenderTerminalSubscription subscribeRenderTerminalCallback(RenderTerminalCallback callback);
    void unsubscribeRenderTerminalCallback(RenderTerminalSubscription subscription);

    /** Audio callbacks read this stable route; no controller API is touched there. */
    AuditionRoute* getAuditionRoute() noexcept { return &auditionRoute_; }

    /** Shared PlayHeadState for all ARA roles bound to this document. The
     *  realtime editor renderer publishes host transport here; UI binds to this. */
    const PlayHeadState& getSharedPlayHeadState() const noexcept { return sharedPlayHeadState_; }
    /** Message thread: stable address handed to the audio callback at bind. */
    PlayHeadState& getSharedPlayHeadStateForAudio() noexcept { return sharedPlayHeadState_; }

    // ARA mutation API — Processor delegates ARA writes here
    // 音符/曲线一次提交：应用两侧、一次 notify、一次 publish。
    bool applyContentToModification(const ContentKey& key,
                                    std::optional<std::vector<Note>> notes,
                                    std::shared_ptr<PitchCurve> curve);
    // Volume envelope 编辑不触发神经渲染。
    bool applyVolumeEnvelopeToModification(const ContentKey& key, AutomationLane envelope);
    // 无渲染 republish：从最新 owner snapshot 原子发布播放源。
    // 不 enqueue render、不失效 RenderCache。
    void republishPlaybackSourceForModification(ContentKey key);
    bool applyOriginalF0ToModification(const ContentKey& key, std::shared_ptr<PitchCurve> curve);
    bool applyTimeGridToModification(const ContentKey& key, std::shared_ptr<const TimeGridSnapshot> grid);
    bool applyPitchShiftStateToModification(const ContentKey& key, const PitchShiftEditState& state);
    bool applyDetectedKeyToModification(const ContentKey& key, const DetectedKey& detectedKey);
    bool applyOriginalF0StateToModification(const ContentKey& key, const OriginalF0State& state);
    bool applyOriginalF0FailureReasonToModification(const ContentKey& key, std::string reason,
                                                    bool gpuInferenceFailed = false);

private:
    PlaybackRegion* findPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion);
    const PlaybackRegion* findPlaybackRegion(juce::ARAPlaybackRegion* playbackRegion) const;
    PlaybackRegion& ensurePlaybackRegion(juce::ARAPlaybackRegion* playbackRegion);
    PlaybackRegionProjection makeProjection(const PlaybackRegion& region) const;
    // Host-binding half of the archive restore; the archive module owns format.
    // Maps the archived source alias to the live parent and validates the
    // readable span against its shape. Shared by the XML and binary paths.
    static std::optional<SourceWindow> resolveArchivedSourceWindow(
        const AraContentArchive::ArchivedSourceWindow& archivedWindow,
        const juce::ARAAudioSource& parentSource,
        const AudioSource& source,
        const ARA::ARARestoreObjectsFilter* hostFilter);
    // Single message-thread fan-out entries after a model change. All three
    // return early inside an editing transaction; didEndEditing publishes once.
    // Layout/topology changes: presentation broadcast, full render plan rebuild
    // for every playback renderer, then snapshot collection.
    void publishLayoutChange();
    // Content-only change of one key: presentation broadcast, incremental
    // render plan refresh of that key's items on every playback renderer, then
    // snapshot collection.
    void publishContentChange(ContentKey key);
    // One content publication covering several keys (source-level changes).
    void publishContentChanges(const std::vector<ContentKey>& keys);
    // Content publication for every modification attached to one audio source.
    void publishContentChangeForSource(juce::ARAAudioSource* audioSource);
    // Presentation/analysis-only change: broadcast and snapshot collection,
    // the frozen render plans stay untouched.
    void publishPresentationChange();
    bool publishPlaybackReadSourceForModification(
        AudioModification& modification,
        NativePcmSource nativeSource,
        std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer,
        int64_t firstCanonicalSample);
    void audioEditingSchemeChanged(AudioEditingScheme::Scheme scheme);
    void initializePendingNoteTopologies();
    bool initializePendingNoteTopology(
        AudioModification& modification,
        juce::ARAContentUpdateScopes additionalScopes =
            juce::ARAContentUpdateScopes::nothingIsAffected());
    bool generateNotesOnly(AudioModification& modification,
                           const NoteGeneratorParams& params,
                           juce::ARAContentUpdateScopes additionalScopes =
                               juce::ARAContentUpdateScopes::nothingIsAffected());
    // Single source-read chain, all message-thread except the worker execution:
    // resume prepares and submits jobs, the mailbox drains results back into the
    // model on the message thread, cancel fences the worker before any lease or
    // content change.
    bool resumePendingSourceReads(const AudioSource* onlySource,
                                  std::vector<ContentKey>* changed = nullptr);
    std::optional<AraSourceReadTask> prepareBirthTask(
        AudioModification& modification,
        const AudioSource& source,
        const OriginalF0InputStamp& currentStamp,
        bool readNeeded,
        std::vector<ContentKey>* changed);
    void prepareF0ResumeTask(AudioModification& modification,
                             const OriginalF0InputStamp& currentStamp,
                             AraSourceReadTask& task);
    void drainSourceReadResults();
    void applySourceReadResult(AraSourceReadJobResult result, std::vector<ContentKey>& changed);
    void cancelSourceReads(const AudioSource& source);
    void cancelAllSourceReads();
    void abandonSourceReadJob(juce::ARAAudioSource* sourceObject,
                              const SourceReadTicket& ticket);
    static void enqueueSourceReadResult(const std::shared_ptr<AraSourceReadMailbox>& mailbox,
                                        AraSourceReadJobResult result);
    bool failBirth(AudioModification& modification, std::string reason);
    // Content invalidation common to a real PCM update and an actual source shape
    // change: caller fences reads first. Advances the content version, cancels
    // analysis flights and clears every modification's original analysis.
    void invalidateAudioSourceContent(AudioSource& source);
    void abortSourceF0(const AudioSource& source, AraF0Abort reason);
    void revokeDocumentF0();
    void revokeF0Reception(AudioModification& modification);
    void suspendF0Reception(AudioModification& modification);
    void revokeF0Receiver(AudioModification& modification);
    void removeCRSArtifactsForModification(const AudioModification& modification);
    void scheduleAsyncF0Extraction(AudioModification& modification, AraF0Pcm pcm,
                                   const OriginalF0InputStamp& stamp);
    void commitF0Completion(const AraF0Target& target, const AraF0Result& result);
    static OriginalF0InputStamp makeF0InputStamp(const AudioSource& source, const AudioModification& modification);
    // Projects a runtime input identity onto the archive-side form, adding the
    // live alias. The archive keeps the string for the one restore-time decision;
    // runtime checks never use it.
    static AraContentArchive::ArchivedF0InputStamp makeArchiveComparableStamp(
        const OriginalF0InputStamp& input, const AudioSource& source);
    std::shared_ptr<const EditableContentSnapshot> snapshotAudioModification(ContentKey key) const;
    void installDocumentRenderExecution();
    struct RenderTerminalRelay;
    // Single render signal entry. On the message thread it fans out inline and
    // resolves the document reception and the relay before touching either; any
    // other thread (hosts only guarantee one ARA model thread) takes exactly one
    // cross-thread delivery into itself. Generation only feeds the Completed
    // dedupe and never reaches a subscription.
    static void dispatchRenderSignal(const std::weak_ptr<DocumentReception>& reception,
                                     const std::weak_ptr<RenderTerminalRelay>& renderTerminalRelay,
                                     ContentKey key,
                                     RenderSignal signal,
                                     uint64_t renderGeneration = 0);
    // Same fence for the application-level failure dialog: the liveness check and
    // the dialog share one dispatch point.
    static void postApplicationRenderFailure(const std::weak_ptr<DocumentReception>& reception,
                                             ContentKey key,
                                             uint64_t contentRevision,
                                             const juce::String& reason,
                                             std::shared_ptr<RenderCache> renderCache);
    static void processDocumentRenderJob(std::shared_ptr<ContentRenderService> contentRenderService,
                                         RenderJob& job,
                                         std::weak_ptr<DocumentReception> reception,
                                         std::weak_ptr<RenderTerminalRelay> renderTerminalRelay);
    void removePlaybackRegion(juce::ARAPlaybackRegion* playbackRegion);

    friend class OpenTuneEditorRenderer;
    // “归属可能缩减”事件的唯一核验入口：活动试听目标是否仍由持其 grant 的
    // editor renderer 拥有，判否即撤销。changedRegion 非空时只有它本身是当前
    // 活动目标才核验；nullptr 表示事件无法限定 region（整条 sequence 被摘除）。
    void revokeAuditionIfOwnerLostTarget(juce::ARAPlaybackRegion* changedRegion = nullptr);

    NotePitchAudition notePitchAudition_;

    AuditionRoute auditionRoute_;
    std::vector<std::shared_ptr<NoteAudition>> keyboardAuditionSources_;
    std::vector<std::shared_ptr<PianoKeyAudition>> pianoKeyAuditionSources_;

    // Render work-state signals are published and dispatched on the message
    // thread only; the relay snapshots its subscriptions independently of the
    // render completion copies the runtime holds.
    struct RenderTerminalRelay
    {
        using Subscription = RenderTerminalSubscription;

        std::map<Subscription, RenderTerminalCallback> callbacks;
        Subscription nextSubscription{1};
        // Success notifications are claimed once per key+render generation: a
        // multi-chunk render delivers one settled callback per chunk and every
        // queued callback observes the same fully settled cache.
        std::map<ContentKey, uint64_t> lastCompletedRenderGeneration;
        Subscription subscribe(RenderTerminalCallback next);
        void unsubscribe(Subscription subscription);
        void clear();
        /// Drops the Completed claim for one content: its key is gone, so a later
        /// content reusing the key must claim its own render generation.
        void forgetContent(ContentKey key);
        // renderGeneration only feeds the Completed claim; it is not part of the
        // subscription payload.
        void invoke(ContentKey key, RenderSignal signal, uint64_t renderGeneration = 0);
    };
    std::shared_ptr<RenderTerminalRelay> renderTerminalRelay_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(OpenTuneDocumentController)
    friend struct OpenTuneDocumentControllerTestAccess;
    friend struct AuditionRealtimeTestAccess;
};

const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory();

} // namespace OpenTune
