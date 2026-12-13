#pragma once

/**
 * PlayHeadState — canonical transport truth shared across UI and audio threads.
 *
 * Originally inlined in PluginProcessor.h. Extracted here to serve as the
 * single definition shared by both per-processor local state and
 * document-level shared state (OpenTuneDocumentController).
 *
 * PlayHeadPresentationProjection — seqlock-based smooth projection anchor.
 * Audio thread publishes anchors; UI thread reads snapshots and projects.
 *
 * One publish entry: publish() and tryPublish() both write the four anchor
 * fields through writeAnchorFields(). Two writer eligibilities are kept:
 *   - publish():    single writer (ordinary host block with time, Standalone
 *                   local path); writes unconditionally.
 *   - tryPublish(): multi-writer CAS for ARA realtime editor renderers sharing
 *                   one PlayHeadState; rejects stale epochs and lost races.
 * Duplicate observations of the same canonical time are de-duplicated by the
 * caller (timeChanged), not by the projection.
 */

#include <atomic>
#include <cstdint>
#include <optional>
#include <juce_audio_processors/juce_audio_processors.h>

#include "PendingSeekPolicy.h"
#include "TimeCoordinate.h"

namespace OpenTune {

static_assert(std::atomic<double>::is_always_lock_free);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

// ============================================================================
// PlayHeadPresentationProjection — single/multi-writer seqlock projection
// ============================================================================
//
// Audio thread is the regular writer. UI thread reads snapshots.
// sequence=0 means no anchor published yet; odd means writer inside; even means valid.
//
// projectAt(nowClockSeconds) = min(horizon, anchorPosition + max(0, nowClock - anchorClock))
// The horizon is the end of the committed audio block; UI never paints beyond it.
//
// Anchor fields are std::atomic to avoid UB from concurrent reads under the seqlock,
// and are written only by writeAnchorFields(). Field accesses use memory_order_relaxed;
// ordering between field stores/loads and the seqlock sequence is provided by the
// sequence acquire loads.
struct PlayHeadPresentationProjection
{
    // seqlock sequence (even=valid snapshot, odd=writer active, 0=never published)
    std::atomic<uint64_t> sequence{0};

    std::atomic<double>   anchorPositionSeconds{0.0};
    std::atomic<double>   anchorClockSeconds{0.0};
    std::atomic<double>   horizonPositionSeconds{0.0};
    std::atomic<uint64_t> anchorEpoch{0};

    struct Snapshot
    {
        double anchorPosition = 0.0;
        double anchorClock    = 0.0;
        double horizon        = 0.0;
        uint64_t epoch        = 0;
        bool     valid        = false;

        double projectAt(double nowClockSeconds) const
        {
            if (!valid) return 0.0;
            const double elapsed = nowClockSeconds - anchorClock;
            if (elapsed <= 0.0) return anchorPosition;
            const double projected = anchorPosition + elapsed;
            return (projected > horizon) ? horizon : projected;
        }
    };

    // Seqlock reader with two acquire sequence loads. sequence==0 (never published)
    // returns invalid Snapshot immediately; odd sequence (writer inside) retries.
    Snapshot load() const
    {
        for (;;)
        {
            const uint64_t seq0 = sequence.load(std::memory_order_acquire);
            if (seq0 == 0)
                return {};
            if (seq0 & 1)
                continue;

            Snapshot snap;
            snap.anchorPosition = anchorPositionSeconds.load(std::memory_order_relaxed);
            snap.anchorClock    = anchorClockSeconds.load(std::memory_order_relaxed);
            snap.horizon        = horizonPositionSeconds.load(std::memory_order_relaxed);
            snap.epoch          = anchorEpoch.load(std::memory_order_relaxed);

            // 字段读与 seq1 之间存在 acquire fence：保证 payload 读不被重排到验证
            // 之后，否则跨核可能混读两个提交的字段。
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint64_t seq1 = sequence.load(std::memory_order_acquire);
            if (seq0 == seq1)
            {
                snap.valid = true;
                return snap;
            }
        }
    }

    // Single-writer publish: fetch_add acq_rel enters odd phase; fetch_add release
    // commits even phase and makes field stores visible to readers.
    // Use only from codepaths that guarantee a single writer.
    void publish(double positionSec, double nowClockSec, double horizonSec, uint64_t epoch)
    {
        sequence.fetch_add(1, std::memory_order_acq_rel);  // enter write (odd)
        std::atomic_thread_fence(std::memory_order_release);  // odd 对读者可见后才写字段
        writeAnchorFields(positionSec, nowClockSec, horizonSec, epoch);
        sequence.fetch_add(1, std::memory_order_release);  // commit (even)
    }

    // Multi-writer CAS publish for ARA realtime editor renderers. Only the
    // writer that advanced canonical time calls this; duplicate observations do
    // not publish. The stale-generation check happens after the writer gate is
    // taken, so a pre-check cannot race a newer anchor into being overwritten.
    // On CAS contention, skip; the writer for the newer transport generation, or
    // the next block, owns the anchor.
    bool tryPublish(double positionSec, double nowClockSec, double horizonSec, uint64_t epoch)
    {
        uint64_t expected = sequence.load(std::memory_order_relaxed);
        // Wait for even sequence (not writer-active) but never spin past 0
        // (never-published is fine to transition from).
        if (expected & 1)
            return false;  // writer active right now, skip

        if (!sequence.compare_exchange_strong(expected, expected + 1,
                                              std::memory_order_acq_rel,
                                              std::memory_order_relaxed))
            return false;  // lost race, skip this projection

        if (expected != 0 && epoch <= anchorEpoch.load(std::memory_order_relaxed))
        {
            // 每个代际只允许一个投影锚；重复 ARA renderer 不得覆盖同代锚。
            // 拒绝时只释放写者窗口，不写字段。
            sequence.fetch_add(1, std::memory_order_release);
            return false;
        }

        std::atomic_thread_fence(std::memory_order_release);  // odd 对读者可见后才写字段
        writeAnchorFields(positionSec, nowClockSec, horizonSec, epoch);

        sequence.fetch_add(1, std::memory_order_release);  // commit (even)
        return true;
    }

private:
    // The single implementation of the anchor field stores, shared by both
    // publish eligibilities above. Order is fixed: epoch last.
    void writeAnchorFields(double positionSec, double nowClockSec, double horizonSec, uint64_t epoch) noexcept
    {
        anchorPositionSeconds.store(positionSec, std::memory_order_relaxed);
        anchorClockSeconds.store(nowClockSec, std::memory_order_relaxed);
        horizonPositionSeconds.store(horizonSec, std::memory_order_relaxed);
        anchorEpoch.store(epoch, std::memory_order_relaxed);
    }
};

// 播放保持：同一块内宿主报回的块起点可能早于上一帧显示值（块量化余量），画面留在
// 上一帧。候选早于产出这一帧的块起点就是真实回退（定位、循环回卷），立即跟随。
// lastBlockStartSeconds < 0 表示上一帧画面不来自投影，不做保持。
struct PlayheadDisplayStep
{
    double seconds = 0.0;
    bool heldBackward = false;
};

inline PlayheadDisplayStep resolvePlayingPlayheadSeconds(double candidateSeconds,
                                                        double lastDisplayedSeconds,
                                                        double lastBlockStartSeconds) noexcept
{
    if (lastDisplayedSeconds < 0.0 || candidateSeconds >= lastDisplayedSeconds)
        return { candidateSeconds, false };
    if (lastBlockStartSeconds < 0.0 || candidateSeconds < lastBlockStartSeconds)
        return { candidateSeconds, false };
    return { lastDisplayedSeconds, true };
}

// 暂停保持：停播边沿把画面留在最后一帧真正画出的值，宿主停点只进走带状态。
// 停播观测的 canonical 仍等于这次停播的停点时，落后量是块量化余量，画面保持；
// canonical 已经跑到画面之前（UI 错过帧）或与停点不同（宿主另行定位），当帧跟随。
// relocated 表示停点身份已变，调用方据此重基准停点。
struct PlayheadHoldStep
{
    double seconds = 0.0;
    bool relocated = false;
};

inline PlayheadHoldStep resolvePausedPlayheadSeconds(double canonicalSeconds,
                                                     double heldSeconds,
                                                     double stoppedPositionSeconds) noexcept
{
    if (heldSeconds < 0.0)
        return { canonicalSeconds, false };
    if (canonicalSeconds == stoppedPositionSeconds && canonicalSeconds < heldSeconds)
        return { heldSeconds, false };
    return { canonicalSeconds, canonicalSeconds != stoppedPositionSeconds };
}

inline bool isCubase12MajorVersion(const juce::String& version) noexcept
{
    return version == "12" || version.startsWith("12.");
}

// ============================================================================
// PlayHeadState — processor-owned or DC-shared canonical transport truth
// ============================================================================
//
// Each OpenTuneAudioProcessor owns one PlayHeadState locally. In ARA mode,
// all ARA roles within the same document share a single PlayHeadState owned
// by the OpenTuneDocumentController. getPlayHeadState() routes accordingly.
//
// processBlock updates the PlayHeadState from host AudioPlayHead::PositionInfo
// exactly once per block. UI binds to a const, non-owning reference and reads
// atomics directly. ARA transport requests are single-direction
// HostPlaybackController requests and never write back here.
//
// presentationEpoch is a transport generation: it advances only when the
// canonical time changes or play state changes, not for duplicate observations
// of the same current time. The writer that advances time publishes an anchor
// tagged with that generation; duplicate realtime writers are no-ops. UI
// projection is valid when anchorEpoch == presentationEpoch; otherwise fall
// back to canonical time.
//
// isPlaying is still a release publication point for realtime gates that read it
// alone. Presentation, host observation and pause baselines read the coherent
// transport tuple instead (getTransportSnapshot): canonical time, play state,
// generation and the last stop point are committed together, so a reader can
// never combine an old canonical with a newer play state.
//
// update() contract:
//  1. nullopt: no-op. Do not clear fields or fake stopped.
//  2. valid PositionInfo: one observation is one logical commit of the canonical
//     tuple (time, playing, generation, last stop point). timeChanged and
//     playChanged each advance the generation once; duplicate observations of
//     the same time and play state are no-ops. committed=true for every
//     observation that owns the commit, including a duplicate one.
//  3. A competing writer (another ARA realtime editor renderer) that loses the
//     writer gate abandons the observation (committed=false) and publishes no
//     anchor; its next block retries. Audio threads never wait for the gate.
//
// reset() contract (only prepareToPlay/releaseResources call it on local state):
//  - clear isPlaying/isLooping; keep last time; bump presentationEpoch.
//  In shared (DC) mode, reset is NOT called from per-processor prepare/release.
//
// Standalone local transport has two commit entries beside update():
//  - mirrorLocalTransport(): device mirror at block boundary; commits the tuple
//    without advancing the generation (the mirror is not a transport change).
//  - commitLocalTransport(): user transport command echo; commits the tuple and
//    advances the generation (the command defines a new transport generation).
// Both go through the same coherent commit so the snapshot sequence can never be
// bypassed by a direct field store.
struct PlayHeadState
{
    // Set only during ARA document construction, before the state is shared.
    bool allowStartupPreRollHold { false };

    // Public atomics stay readable by realtime paths (projection publish, mirror
    // and standalone UI gates). They are written only inside a transport commit;
    // the coherent tuple below is the single read entry for presentation, host
    // observation and pause baselines.
    std::atomic<bool>    isPlaying { false };
    std::atomic<bool>    isLooping { false };
    std::atomic<double>  timeInSeconds { 0.0 };
    // 宿主当前停播事件的停点：真实播放→暂停那一次观测的 canonical 秒，
    // -1 = reset 之后尚未停播过。停播中 canonical 会继续变化（宿主另行定位），
    // 停点只在下降沿更新，UI 用它区分「同一个停播事件的块量化余量」与「新定位」。
    std::atomic<double> lastStoppedPositionSeconds { -1.0 };
    std::atomic<uint64_t> presentationEpoch { 0 };
    // Coherent tuple gate + version: even = stable, odd = commit in progress.
    std::atomic<uint64_t> transportSequence { 0 };

    PlayHeadPresentationProjection presentationProjection;

    // One consistent transport tuple. Readers take all fields from the same
    // commit; mixing a relaxed canonical with a later acquire isPlaying can
    // observe a stop point that never existed as a committed state.
    struct TransportSnapshot
    {
        double   canonicalSeconds = 0.0;
        double   lastStoppedPositionSeconds = -1.0;
        uint64_t presentationEpoch = 0;
        bool     isPlaying = false;
    };

    TransportSnapshot getTransportSnapshot() const
    {
        for (;;)
        {
            const uint64_t seq0 = transportSequence.load(std::memory_order_acquire);
            if (seq0 & 1)
                continue;  // writer inside its (few-store) critical section

            TransportSnapshot snap;
            snap.canonicalSeconds = timeInSeconds.load(std::memory_order_relaxed);
            snap.lastStoppedPositionSeconds = lastStoppedPositionSeconds.load(std::memory_order_relaxed);
            snap.presentationEpoch = presentationEpoch.load(std::memory_order_relaxed);
            snap.isPlaying = isPlaying.load(std::memory_order_relaxed);

            // 字段读与 seq1 之间存在 acquire fence：payload 读不得重排到验证之后，
            // 否则跨核可能混读两个提交的字段。
            std::atomic_thread_fence(std::memory_order_acquire);
            if (transportSequence.load(std::memory_order_acquire) == seq0)
                return snap;
        }
    }

    // Non-blocking anchor probe for the audio thread: does this transport
    // generation already own a complete projection anchor? A zero sequence means
    // never published; an odd sequence means a writer is inside. Only a stable
    // even window whose anchorEpoch matches counts (a fresh generation 0 has no
    // anchor, so epoch 0 must not be mistaken for one).
    bool hasAnchorForEpoch(uint64_t epoch) const noexcept
    {
        const uint64_t seq0 = presentationProjection.sequence.load(std::memory_order_acquire);
        if (seq0 == 0 || (seq0 & 1))
            return false;
        if (presentationProjection.anchorEpoch.load(std::memory_order_relaxed) != epoch)
            return false;
        std::atomic_thread_fence(std::memory_order_acquire);
        return presentationProjection.sequence.load(std::memory_order_acquire) == seq0;
    }

    // ---- position reads: presented projection vs canonical truth ----
    //
    // Presented read (getPresentedPositionAt / getPresentedPositionSeconds): UI
    // presentation, the command-acceptance freeze value and immediate echo, and
    // press-time locate. Canonical time, play state and the generation come from
    // one coherent transport commit, and the projection anchor is accepted only
    // for that commit's generation. Falls back to the tuple's canonical seconds
    // when paused or when no current-generation anchor exists.
    //
    // Canonical read (getCanonicalPositionSeconds): block-boundary truth for the
    // realtime anchor publish path (position equality check). Advances only at
    // commit points.

    double getPresentedPositionAt(double nowClockSeconds) const
    {
        return getPresentedSnapshot(nowClockSeconds).positionSeconds;
    }

    // 显示值与产出它的块起点一次读齐：两者必须来自同一份投影快照，否则「块内保持」
    // 的窗口与画面不同源。fromProjection 为假时块起点无效。transport 是产出这次
    // 呈现读数的那一份走带观测，调用方的宿主观测必须复用它，不能再读一次 tuple。
    struct PresentedSnapshot
    {
        double positionSeconds = 0.0;
        double blockStartSeconds = -1.0;
        bool fromProjection = false;
        TransportSnapshot transport;
        bool allowStartupPreRollHold = false;
    };

    PresentedSnapshot getPresentedSnapshot(double nowClockSeconds) const
    {
        PresentedSnapshot presented;
        presented.allowStartupPreRollHold = allowStartupPreRollHold;
        presented.transport = getTransportSnapshot();
        const TransportSnapshot& transport = presented.transport;

        if (!transport.isPlaying)
        {
            presented.positionSeconds = transport.canonicalSeconds;
            return presented;
        }

        const auto snap = presentationProjection.load();
        if (!snap.valid || snap.epoch != transport.presentationEpoch)
        {
            presented.positionSeconds = transport.canonicalSeconds;
            return presented;
        }

        presented.positionSeconds = snap.projectAt(nowClockSeconds);
        presented.blockStartSeconds = snap.anchorPosition;
        presented.fromProjection = true;
        return presented;
    }

    double getPresentedPositionSeconds() const
    {
        return getPresentedPositionAt(TimeCoordinate::monotonicSeconds());
    }

    double getCanonicalPositionSeconds() const
    {
        return timeInSeconds.load(std::memory_order_relaxed);
    }

    // ---- canonical-state update (audio thread only) ----
    //
    // Returns the transport generation and whether this call advanced canonical
    // time or changed play state. Either change advances the generation, so the
    // caller publishes a projection anchor for both: the first playing frame must
    // not fall back to canonical. Duplicate observations of the same current time
    // are idempotent: no epoch bump, no anchor.

    struct UpdateResult
    {
        uint64_t epoch = 0;
        // 本次观测是否真正持有了走带提交：失败的竞争观测没有权限发布投影锚。
        // 成功取得写者门的重复观测 committed=true 但无变化，调用方据此可补锚。
        bool committed = false;
        bool timeChanged = false;
        bool playChanged = false;
    };

    UpdateResult update(const juce::Optional<juce::AudioPlayHead::PositionInfo>& info)
    {
        UpdateResult result;
        result.epoch = presentationEpoch.load(std::memory_order_acquire);

        if (!info.hasValue())
            return result;

        // 一份 host 观测 = 一个逻辑提交：时间、播放态、代际与停播基线同时生效。
        // 竞争（另一个 ARA realtime editor renderer 正在提交）直接放弃本次观测，
        // 由下一块的 host 观测继续；音频线程不等待也不自旋。
        if (!tryBeginTransportWrite())
        {
            result.epoch = presentationEpoch.load(std::memory_order_acquire);
            return result;
        }

        const auto& positionInfo = *info;
        const double previousCanonical = timeInSeconds.load(std::memory_order_relaxed);
        const bool previousPlaying = isPlaying.load(std::memory_order_relaxed);

        double canonical = previousCanonical;
        if (const auto timeSeconds = positionInfo.getTimeInSeconds())
            canonical = *timeSeconds;

        const bool playing = positionInfo.getIsPlaying();
        result.timeChanged = (canonical != previousCanonical);
        result.playChanged = (playing != previousPlaying);

        // 真实停播点随产生它的那次观测一起提交：UI 之后即使先看到暂停中的
        // 另一次定位，也能从快照里取回真正的停播点作为保持基线。
        const double lastStopped = stopBaselineForCommit(
            previousPlaying, playing, canonical,
            lastStoppedPositionSeconds.load(std::memory_order_relaxed));

        uint64_t epoch = presentationEpoch.load(std::memory_order_relaxed);
        if (result.timeChanged || result.playChanged)
            ++epoch;

        writeTransportFields(canonical, playing, epoch, lastStopped, positionInfo.getIsLooping());
        result.committed = true;
        result.epoch = epoch;
        return result;
    }

    // Standalone 设备镜像（音频块边界）：提交同一份 tuple，但不推进代际——镜像不是
    // 走带变化，投影锚保持有效。块首的控制快照在门内复核：控制命令在块首之后开始
    // （control sequence 变奇或变值）或走带代际已前进时，本块的旧位置/播放态作废。
    // 命令先标 control sequence 为奇，因此检查之后才开始的命令按线性顺序排在镜像
    // 之后并覆盖它；先完成的命令让旧镜像被拒绝。门争用或复核失败都不写字段。
    void mirrorLocalTransport(double canonicalSeconds, bool playing,
                              const std::atomic<uint64_t>& controlSequence,
                              uint64_t expectedControlSequence,
                              uint64_t expectedEpoch)
    {
        if (!tryBeginTransportWrite())
            return;

        const uint64_t controlNow = controlSequence.load(std::memory_order_acquire);
        if (controlNow != expectedControlSequence
            || (controlNow & 1u) != 0
            || presentationEpoch.load(std::memory_order_relaxed) != expectedEpoch)
        {
            endTransportWriteWithoutFields();
            return;
        }

        const bool previousPlaying = isPlaying.load(std::memory_order_relaxed);
        const double lastStopped = stopBaselineForCommit(
            previousPlaying, playing, canonicalSeconds,
            lastStoppedPositionSeconds.load(std::memory_order_relaxed));
        writeTransportFields(canonicalSeconds, playing, expectedEpoch, lastStopped);
    }

    // Standalone 命令回显（控制线程）：提交命令的呈现真相并推进代际。命令本体已在
    // control seqlock 中，音频消费后块尾镜像会发布同一组值，因此这里等待门不会丢命令。
    void commitLocalTransport(double canonicalSeconds, bool playing)
    {
        commitLocalTransportImpl(canonicalSeconds, playing, true);
    }

    // Seek 只改位置：播放态在门内沿用当前值，调用方门外的旧读数不会被写回。
    void commitLocalPosition(double canonicalSeconds)
    {
        commitLocalTransportImpl(canonicalSeconds, false, false);
    }

    // reset() is only called from prepareToPlay/releaseResources for
    // per-processor local state. Clears play state, keeps the last time, drops the
    // previous stop baseline (-1: no real stop in this new session), and bumps
    // presentationEpoch so that any stale projection anchor is invalidated.
    void reset()
    {
        acquireTransportWrite();

        const double canonical = timeInSeconds.load(std::memory_order_relaxed);
        const uint64_t epoch = presentationEpoch.load(std::memory_order_relaxed) + 1;
        writeTransportFields(canonical, false, epoch, -1.0, false);
    }

private:
    // Writer gate and seqlock version in one word, same shape as tryPublish:
    // even = stable, odd = commit in progress. A competing writer fails the CAS
    // and yields; the commit's release write publishes the tuple to readers.
    bool tryBeginTransportWrite() noexcept
    {
        uint64_t expected = transportSequence.load(std::memory_order_relaxed);
        if (expected & 1)
            return false;
        return transportSequence.compare_exchange_strong(expected, expected + 1,
                                                        std::memory_order_acq_rel,
                                                        std::memory_order_relaxed);
    }

    // Control-thread entries (reset / command echo) may wait out the few-store
    // critical section; audio-thread writers never call this.
    void acquireTransportWrite() noexcept
    {
        while (!tryBeginTransportWrite())
        {
        }
    }

    // 放弃已取得的写者窗口而不写字段：只把 sequence 写回偶数。
    void endTransportWriteWithoutFields() noexcept
    {
        transportSequence.fetch_add(1, std::memory_order_release);
    }

    // 停播下降沿的唯一判定：真实播放→暂停才记录本次停点，其余提交沿用旧基线。
    static double stopBaselineForCommit(bool previousPlaying, bool playing,
                                        double canonicalSeconds, double previousStopped) noexcept
    {
        return (previousPlaying && !playing) ? canonicalSeconds : previousStopped;
    }

    void commitLocalTransportImpl(double canonicalSeconds, bool playing, bool setPlaying)
    {
        acquireTransportWrite();

        const bool previousPlaying = isPlaying.load(std::memory_order_relaxed);
        const bool committedPlaying = setPlaying ? playing : previousPlaying;
        const double lastStopped = stopBaselineForCommit(
            previousPlaying, committedPlaying, canonicalSeconds,
            lastStoppedPositionSeconds.load(std::memory_order_relaxed));
        const uint64_t epoch = presentationEpoch.load(std::memory_order_relaxed) + 1;
        writeTransportFields(canonicalSeconds, committedPlaying, epoch, lastStopped);
    }

    void writeTransportFields(double canonicalSeconds, bool playing, uint64_t epoch,
                              double lastStoppedSeconds,
                              std::optional<bool> looping = std::nullopt) noexcept
    {
        // odd 写者窗口对读者可见之后才写 payload：读者不会把本次字段与上一提交混读。
        std::atomic_thread_fence(std::memory_order_release);
        timeInSeconds.store(canonicalSeconds, std::memory_order_relaxed);
        lastStoppedPositionSeconds.store(lastStoppedSeconds, std::memory_order_relaxed);
        if (looping.has_value())
            isLooping.store(*looping, std::memory_order_release);
        isPlaying.store(playing, std::memory_order_release);
        presentationEpoch.store(epoch, std::memory_order_release);
        transportSequence.fetch_add(1, std::memory_order_release);  // commit (even)
    }
};

// 每个视图各持有一份，保持只影响画面，不改变宿主走带位置。
class PlayheadPresentationHold
{
public:
    double displayedSeconds() const noexcept { return displayedSeconds_; }

    double reset(double seconds, double blockStartSeconds = -1.0) noexcept
    {
        kind_ = HoldKind::None;
        holdReferenceSeconds_ = 0.0;
        suppressNextStartupPreRoll_ = false;
        paintedBlockStart_ = blockStartSeconds;
        return displayedSeconds_ = seconds;
    }

    void cancelPreRollHold() noexcept
    {
        if (kind_ == HoldKind::PreRoll)
        {
            kind_ = HoldKind::None;
            holdReferenceSeconds_ = 0.0;
        }
        suppressNextStartupPreRoll_ = true;
    }

    double step(const PlayHeadState::PresentedSnapshot& presented, bool playStateChanged = false) noexcept
    {
        const bool suppressStartup = suppressNextStartupPreRoll_;
        suppressNextStartupPreRoll_ = false;
        const auto& transport = presented.transport;
        if (!transport.isPlaying)
        {
            if (kind_ == HoldKind::PreRoll)
                return reset(transport.canonicalSeconds);

            if (playStateChanged)
            {
                kind_ = HoldKind::Stopped;
                holdReferenceSeconds_ = transport.lastStoppedPositionSeconds;
            }
            if (kind_ == HoldKind::Stopped)
            {
                const auto held = resolvePausedPlayheadSeconds(
                    transport.canonicalSeconds, displayedSeconds_, holdReferenceSeconds_);
                if (held.relocated)
                {
                    holdReferenceSeconds_ = transport.canonicalSeconds;
                    paintedBlockStart_ = -1.0;
                }
                return displayedSeconds_ = held.seconds;
            }
            return reset(transport.canonicalSeconds);
        }

        const double candidate = presented.positionSeconds;
        if (playStateChanged && presented.allowStartupPreRollHold)
        {
            if (suppressStartup)
                return reset(candidate, presented.blockStartSeconds);

            // 固定起播窗口下界，允许 Cubase 12 两个 editor renderer 交错带来的小幅回退。
            const double lowerBound = displayedSeconds_ - kMaxStartupPreRollSeconds;
            if (candidate >= displayedSeconds_ || candidate < lowerBound)
                return reset(candidate, presented.blockStartSeconds);

            kind_ = HoldKind::PreRoll;
            holdReferenceSeconds_ = lowerBound;
            paintedBlockStart_ = -1.0;
            return displayedSeconds_;
        }

        if (kind_ != HoldKind::None)
        {
            if (candidate >= displayedSeconds_ || candidate < holdReferenceSeconds_)
                return reset(candidate, presented.blockStartSeconds);
            return displayedSeconds_;
        }

        if (!presented.fromProjection)
            return reset(candidate);

        const auto playing = resolvePlayingPlayheadSeconds(
            candidate, displayedSeconds_, paintedBlockStart_);
        if (!playing.heldBackward)
            paintedBlockStart_ = presented.blockStartSeconds;
        return displayedSeconds_ = playing.seconds;
    }

private:
    static constexpr double kMaxStartupPreRollSeconds = 0.250;
    enum class HoldKind { None, Stopped, PreRoll };

    double displayedSeconds_ = 0.0;
    double paintedBlockStart_ = -1.0;
    HoldKind kind_ = HoldKind::None;
    double holdReferenceSeconds_ = 0.0;
    bool suppressNextStartupPreRoll_ = false;
};

// 停播态时间轴手势落点及其与起播预卷保持的帧级衔接。
struct PendingSeekState
{
    double targetSeconds = -1.0;
    double hostTimeAtGestureSeconds = 0.0;

    void onGesture(const PlayHeadState::TransportSnapshot& transport,
                   double targetTimeSeconds,
                   bool commit,
                   bool allowStartupPreRollHold,
                   PlayheadPresentationHold& hold) noexcept
    {
        if (!transport.isPlaying)
        {
            targetSeconds = targetTimeSeconds;
            hostTimeAtGestureSeconds = transport.canonicalSeconds;
        }
        else if (commit && allowStartupPreRollHold)
        {
            targetSeconds = -1.0;
            hold.cancelPreRollHold();
        }
    }
};

inline double stepPlayheadPresentation(PlayheadPresentationHold& hold,
                                       PendingSeekState& pendingSeek,
                                       const PlayHeadState::PresentedSnapshot& presented,
                                       bool playStateChanged) noexcept
{
    const auto& transport = presented.transport;
    if (pendingSeek.targetSeconds >= 0.0)
    {
        const double pendingTime = pendingSeek.targetSeconds;
        PendingSeekPolicy::Input input{
            { transport.canonicalSeconds, transport.isPlaying },
            pendingTime,
            pendingSeek.hostTimeAtGestureSeconds
        };
        const PendingSeekPolicy::Decision decision = PendingSeekPolicy::evaluate(input);
        if (decision.clearPending)
            pendingSeek.targetSeconds = -1.0;
        if (decision.clearPending && transport.isPlaying && playStateChanged && presented.allowStartupPreRollHold)
        {
            hold.reset(pendingTime);
            return hold.step(presented, true);
        }
        return hold.reset(
            decision.paintSeconds, decision.clearPending ? presented.blockStartSeconds : -1.0);
    }
    return hold.step(presented, playStateChanged);
}

} // namespace OpenTune
