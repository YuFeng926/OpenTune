#pragma once

#include "CaptureSegment.h"
#include "../../Content/ContentKey.h"
#include "../../Content/EditableContentSnapshot.h"
#include "../../Render/PlaybackReadSource.h"
#include "../../Utils/PlaybackSampleGeometry.h"
#include "../../Utils/RealtimeSnapshot.h"

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_core/juce_core.h>

#include <atomic>
#include <functional>
#include <optional>
#include <memory>
#include <string>
#include <mutex>
#include <utility>
#include <vector>

namespace OpenTune::Capture {

/** Aggregated session state derived from segment states.
 *  Failed segments are intentionally ignored — they do not block next capture. */
enum class SessionState : int
{
    Idle = 0,         // no Capturing / Processing segment exists (Edited segments may exist)
    HasCapturing,     // some segment is in Capturing state
    HasProcessing     // some segment is in Processing state (no Capturing)
};

/** Snapshot of one segment for GUI consumption (returned by listSegments). */
struct SegmentInfo
{
    double T_start = 0.0;
    double durationSeconds = 0.0;
    ContentKey contentKey;
};

/**
 * Audio-thread-callable: replace a sub-range of buffer with rendered audio
 * from the given segment. Implementation:
 *   - clear [destStart, destStart+numSamples)
 *   - read the frozen PlaybackReadSource carried by the published view
 *
 * readStartSample is the absolute relative sample offset into the segment's
 * rendered content (in targetSampleRate units). CaptureSession computes the
 * block/segment overlap and passes only the intersecting sub-range.
 * outputStartSeconds is the content-local output-time anchor of the first
 * replacement sample (fixed geometry), used by automation evaluation.
 * The source and geometry are frozen together in the same published entry.
 */
using ReplaceWithRenderedFn = std::function<void(juce::AudioBuffer<float>& buffer,
                                                  int destStart,
                                                  int numSamples,
                                                  const PlaybackReadSource& source,
                                                  int64_t readStartSample,
                                                  double outputStartSeconds,
                                                  double targetSampleRate)>;

/** Message-thread: resolve the current published PlaybackReadSource at the
 *  requested target sample rate for freezing into the replacement entry.
 *  Called while building the published view only. */
using GetPlaybackReadSourceFn = std::function<bool(ContentKey, double targetSampleRate,
                                                   PlaybackReadSource&)>;

/** Message-thread compaction sink: tell the processor to retire segment content. */
using RetireSegmentFn = std::function<void(ContentKey segmentContentKey)>;

/** Message-thread re-render trigger for an existing segment content (no new clip created).
 *  Used by CapturePersistence::deserialize to repopulate RenderCache after restore — the
 *  vocoder output is not in standard state, so it must be re-synthesized from the restored
 *  audio + pitchCurve. tick() promotes Processing → Edited via F0 state check. */
using RefreshSegmentFn = std::function<void(ContentKey segmentContentKey)>;

/** Publish PlaybackReadSource to ContentRenderService with segment.id as ContentKey. */
using PublishPlaybackSourceFn = std::function<void(
    const ContentKey& key, std::shared_ptr<const EditableContentSnapshot> snapshot)>;

/** Enqueue a full-content render to rebuild render cache from restored owner truth.
 *  Called by CapturePersistence::deserialize immediately after CRS publish;
 *  does not re-run F0 analysis — uses the already-restored pitch curve. */
using RequestFullRenderFn = std::function<void(ContentKey)>;

/** Bundle of processor-side callbacks injected at CaptureSession construction. */
struct ProcessorBindings
{
    ReplaceWithRenderedFn replaceWithRendered;
    RetireSegmentFn retireSegment;
    RefreshSegmentFn refreshSegment;
    PublishPlaybackSourceFn publishPlaybackSource;
    RequestFullRenderFn requestFullRender;
    GetPlaybackReadSourceFn getPlaybackReadSource;
    /** 片段视图发布（消息线程）后置 Capture 离散位；编辑器心跳消费。 */
    std::function<void()> notifySegmentsPublished;
    /** Ask the processor to run tick() on the message thread. Called from the audio
     *  thread on the first latch transition (after the writer bit is released) and
     *  from stopCapture() on a successful transition; the bound callback must be
     *  lock-free, allocation-free and non-blocking. */
    std::function<void()> requestAdvance;
};

/**
 * Read-only view of segments published to the audio thread.
 * The view owns the segment references; audio code only uses the raw pointers.
 * Replacement entries freeze the PlaybackReadSource and its fixed geometry in
 * the same publication, so a callback never re-resolves a source from another
 * coordinate domain.
 */
struct SegmentsView
{
    struct Replacement
    {
        PlaybackSampleGeometry::Placement placement;
        double outputAnchorSeconds{0.0};
        PlaybackReadSource source;
    };

    std::vector<CaptureSegment*> snapshot;
    std::vector<std::shared_ptr<CaptureSegment>> owners;
    // 与 snapshot 同索引、同序：nullopt 表示该 segment 没有可播放的发布替换。
    std::vector<std::optional<Replacement>> replacements;
};

/**
 * Capture session orchestrator.
 *
 * Created once per VST3 plugin instance. Recording is explicit: the plugin record
 * key starts a take, and the same key (or host transport stop) ends it.
 *
 * Thread model:
 *   - Audio thread calls processBlock() noexcept; never allocates, never locks.
 *   - Message thread calls everything else.
 *   - Communication via an atomically published SegmentsView. Audio readers are
 *     counted so retired views are destroyed only after the audio thread leaves.
 */
class CapturePersistence;  // friend for serialize/deserialize internal access

class CaptureSession
{
public:
    explicit CaptureSession(ProcessorBindings bindings);
    ~CaptureSession();

    friend class CapturePersistence;

    CaptureSession(const CaptureSession&) = delete;
    CaptureSession& operator=(const CaptureSession&) = delete;

    // ─── Lifecycle (message thread) ────────────────────────────────────────
    /**
     * Configure the session for the host's current bus layout.
     * @param sampleRate         Host audio sample rate.
     * @param maxBlockSize       Maximum samples per processBlock.
     * @param hostInputChannels  Declared host input bus channel count
     *                           (`AudioProcessor::getMainBusNumInputChannels()`).
     *                           Clamped internally to {1, 2}; this is the SOLE
     *                           determinant of capture layout per
     *                           channel-layout-policy spec.
     */
    void prepareToPlay(double sampleRate, int maxBlockSize, int hostInputChannels);
    void releaseResources();

    // ─── User actions (message thread) ─────────────────────────────────────
    /** Start a new take. Returns false if a Capturing or Pending segment already exists. */
    bool armNewCapture();

    /** End the active take (no-op if none Capturing). Finalize happens in tick(). */
    void stopCapture();

    // ─── Audio thread ──────────────────────────────────────────────────────
    /**
     * Process one audio block.
     *   - If any Edited segment covers hostAbsoluteSample → replace overlapping sub-range.
     *   - If a Capturing segment exists and isPlaying → write the block into its host window.
     *   - hostAbsoluteSample is the sole source of truth for audio positioning.
     *   - hostAbsoluteSample < 0 → early return (both replacement and capture skipped).
     */
    void processBlock(juce::AudioBuffer<float>& buffer,
                      int64_t hostAbsoluteSample,
                      double hostSampleRate,
                      bool isPlaying) noexcept;

    /** Message-thread tick driven by capture events (audio-thread latch wake,
     *  user stop, finalize/render completion). Ends takes on host stop or window
     *  exhaustion, finalizes Pending captures, drops span-exhausted takes, and
     *  reclaims retired segments. */
    void tick();

    // ─── Notification injection (message thread) ───────────────────────────

    /** Called by render pipeline when CRS render cache is complete and ready for playback.
     *  Transitions segment from Processing to Edited and refreshes its frozen replacement
     *  source/geometry to the settled content revision. */
    void onRenderComplete(ContentKey segmentContentKey);
    /** Called by the render pipeline when the current chunk fails. Transitions the
     *  matching Processing segment to Failed; other segments are unaffected. */
    void onRenderFailed(ContentKey segmentContentKey, const juce::String& reason);

    /** Commit F0 extraction result to segment content. When state is Failed,
     *  transitions segment lifecycle to Failed (content preserved, not deleted). */
    bool commitSegmentF0Result(ContentKey segmentContentKey,
                               std::shared_ptr<PitchCurve> pitchCurve,
                               OriginalF0State state,
                               std::string failureReason = {});
    // 一次编辑提交：音符/曲线同进同出。
    bool applyContent(ContentKey segmentContentKey,
                      std::optional<std::vector<Note>> notes,
                      std::shared_ptr<PitchCurve> pitchCurve);
    // Volume envelope 编辑不触发神经渲染。
    bool applyVolumeEnvelope(ContentKey segmentContentKey, AutomationLane envelope);
    bool applyTimeGrid(ContentKey segmentContentKey, std::shared_ptr<const TimeGridSnapshot> grid);
    // 内容/TimeGrid 发布后重建已发布替换条目（冻结来源 + 固定几何，消息线程）。
    void refreshPublishedReplacementGeometry();
    bool applyDetectedKey(ContentKey segmentContentKey, const DetectedKey& detectedKey);
    bool applySilentGaps(ContentKey segmentContentKey, std::vector<SilentGap> silentGaps);
    bool applyPitchShiftState(ContentKey segmentContentKey, const PitchShiftEditState& state);

    /** Combined external-edit return commit (message thread). Applies notes, pitch
     *  curve (via applyOriginalF0 when usable, else applyPitchCurve), pitch-shift
     *  state (settings + notes + curve correction segments) and volume envelope to
     *  one segment content in a single mutableMutex_ critical section. No publish,
     *  no partial state on early exit: the segment/content lookup happens before
     *  any mutation. Returns false if the key has no valid Capture segment/content. */
    bool applyExternalEdit(ContentKey segmentContentKey,
                           std::vector<Note> notes,
                           std::shared_ptr<PitchCurve> pitchCurve,
                           AutomationLane envelope,
                           PitchShiftSettings pitchShift);

    // ─── Query (message thread) ────────────────────────────────────────────
    SessionState getGlobalState() const noexcept;

    /** Find segment by ContentKey. Message thread only; the returned pointer's
     *  lifetime is owned by the session and is valid until the segment is removed
     *  from mutableSegments_. */
    CaptureSegment* findSegmentByContentKey(const ContentKey& key) const;

    /** GUI snapshot (message thread). */
    std::vector<SegmentInfo> listSegments() const;
    std::vector<SegmentInfo> listEditedSegments() const;
    /** 当前显示片段 id（与 listEditedSegments 同一快照缓存使用，消息线程）。 */
    uint64_t getActiveDisplaySegmentId() const;

    // ─── Persistence (message thread) ──────────────────────────────────────
    juce::MemoryBlock serialize() const;
    bool deserialize(const juce::MemoryBlock& block);

    // ─── Test hooks ────────────────────────────────────────────────────────
    /** Test only: inject a fully-formed Edited segment for unit tests. */
    uint64_t testInjectEditedSegment(double T_start,
                                     double durationSeconds,
                                     uint64_t segmentId,
                                     std::shared_ptr<juce::AudioBuffer<float>> pcm,
                                     double sampleRate);

    /** Test only: inject a Processing segment with owner audio for lifecycle tests. */
    uint64_t testInjectProcessingSegment(double T_start,
                                         double durationSeconds,
                                         uint64_t segmentId,
                                         std::shared_ptr<juce::AudioBuffer<float>> pcm,
                                         double sampleRate);

    /** Test only: inject a fully-formed segment with explicit ContentState and state. */
    uint64_t testInjectSegment(OpenTune::ContentState state,
                               SegmentState segmentState,
                               double T_start,
                               double durationSeconds,
                               uint64_t segmentId,
                               double sampleRate);

    /** Test only: snapshot internal mutable segments (read-only, message thread). */
    const std::vector<std::shared_ptr<CaptureSegment>>& testSegments() const { return mutableSegments_; }

    /** Test only: lock-protected (state, writerActive) snapshot for concurrency tests. */
    std::vector<std::pair<SegmentState, bool>> testStateSnapshot() const;

    /** Test only: number of view publications since construction. */
    uint64_t testPublishedViewCount() const noexcept { return publishedViewCount_; }

    /** Test only: hold a read lease on the current view. */
    RealtimeSnapshot<SegmentsView>::Read testHoldPublishedView() const
    {
        return publishedSegments_.read();
    }

    /** Test only: override the per-take span metadata capacity for the next armed
     *  takes (0 = production budget). Lets tests exercise span-budget exhaustion
     *  with a tiny capacity and observe the full reclaim lifecycle. */
    void testSetSpanCapacityOverride(int capacity) noexcept
    {
        testSpanCapacityOverride_.store(capacity, std::memory_order_release);
    }

private:
    /** Build a new immutable view from current mutableSegments_. mutableMutex_
     *  must NOT be held; the method locks it internally while constructing it. */
    void publishSegmentsView();

    /** True once all previous views have been reclaimed. */
    bool collectPublishedView();

    /** Finalize a Pending capture: merge spans, read the host window, publish segments. */
    bool finalizePendingCapture(CaptureSegment& pending);

    /** Trim/split pre-existing segments overlapped by the new segment host ranges N.
     *  newKeys are the keys published by this finalize; they are never trimmed.
     *  Message thread only; called at the end of a successful finalizePendingCapture. */
    void trimOverlappedSegments(const std::vector<std::pair<int64_t, int64_t>>& newRanges,
                                double newRangeRate,
                                const std::vector<ContentKey>& newKeys);

    /** Allocate the next monotonic id. */
    uint64_t nextId() noexcept;

    ProcessorBindings bindings_;

    /** 消息线程：置 Capture 离散位（与分段视图发布同一绑定，不重建音频视图）。 */
    void notifyCaptureDiscreteState() const;

    /** Wake the processor's event-driven advance (message thread or audio thread). */
    void requestAdvance() noexcept
    {
        if (bindings_.requestAdvance)
            bindings_.requestAdvance();
    }

    // Configured at prepareToPlay
    double currentSampleRate_ = 0.0;

    // Mutable owners (message thread).
    mutable std::mutex mutableMutex_;  // guards mutableSegments_, activeDisplaySegmentId_ + idCounter_
    std::vector<std::shared_ptr<CaptureSegment>> mutableSegments_;
    uint64_t activeDisplaySegmentId_ = 0;
    uint64_t idCounter_ = 0;

    // Audio reads the raw immutable view through a bounded, lock-free snapshot.
    RealtimeSnapshot<SegmentsView> publishedSegments_;

    // Removed keys wait for readers of earlier published views to exit.
    std::vector<ContentKey> pendingRetireKeys_;
    std::vector<ContentKey> requestedKeys_;
    uint64_t publishedViewCount_ = 0;

    // Audio-thread scratch (allocated in prepareToPlay; resized only on message thread).
    juce::AudioBuffer<float> dryScratch_;

    // Single source of truth for the capture channel layout. Set by prepareToPlay
    // from the host's declared input bus, snapshotted into each CaptureSegment at
    // arm time. Always 1 or 2 — see channel-layout-policy spec.
    std::atomic<int> captureChannels_ { 1 };

    // Test-only span capacity override for armed takes (0 = production budget).
    std::atomic<int> testSpanCapacityOverride_ { 0 };
    // Last host transport playing flag published by the audio thread. tick() uses it
    // to end a take that holds content once the host stops.
    std::atomic<bool> lastHostPlaying_ { false };
};

}  // namespace OpenTune::Capture
