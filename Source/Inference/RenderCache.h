#pragma once

#include <juce_core/juce_core.h>
#include <juce_audio_basics/juce_audio_basics.h>
#include <vector>
#include <map>
#include <set>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

#include "../Content/NativePcmSource.h"
#include "Utils/PlaybackSampleGeometry.h"
#include "Utils/TimeCoordinate.h"
#include "Utils/RealtimeSnapshot.h"
#include "../DSP/ResamplingManager.h"

namespace OpenTune {

class ChunkCompletionTransaction;

class RenderCache {
public:
    static constexpr size_t kDefaultRenderCachePcmLimitBytes = static_cast<size_t>(6) * 1024 * 1024 * 1024;
    static constexpr double kSampleRate = TimeCoordinate::kRenderSampleRate;

    struct Chunk {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        std::shared_ptr<const std::vector<float>> audio;

        enum class Status : uint8_t {
            Idle,    // 无待处理渲染需求
            Pending, // 有待渲染需求，等 Worker 拉取
            Running, // 正在渲染中
            Blank,   // 空白区域（无有效F0），无需渲染
            Failed   // 显式失败：后端推理错误，需重试才能再次运行
        };
        Status status{Status::Idle};

        uint64_t desiredRevision{0};    // 目标版本（用户最新编辑产生）
        uint64_t runningRevision{0};   // 当前正在运行的 revision（在 Pending→Running 时记录）
        uint64_t publishedRevision{0};  // 已成功发布的版本
        uint64_t lastRequestedContentRevision{0}; // 当前 snapshot 可见的内容版本
        uint64_t audioRevision{0}; // 此 chunk PCM 的内容版本
    };

    // 调度状态管理 API
    struct PlannedChunk {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
    };
    // 以完整计划原子重建 chunks_/pendingChunks_，返回当前需要物理排队的
    // Stage1 chunk 身份。contentRevision 来自 EditableContentSnapshot：同几何且
    // 同内容版本时跳过 desiredRevision 递增。
    struct ReconcileResult {
        bool stateChanged{false};
    };
    ReconcileResult reconcileFullPlanAndRequest(
        const std::vector<PlannedChunk>& fullPlan,
        const std::vector<PlaybackSampleGeometry::SampleSpan>& requestRanges,
        uint64_t contentRevision);

    struct PendingJob {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        uint64_t targetRevision{0};
    };
    // 仅领取指定 startSample 的 pending chunk，并原子地转为 Running。
    bool claimPendingJob(const PendingJob& expectedJob);
    std::vector<PendingJob> getPendingJobs() const;
    struct RunningChunkSnapshot {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        uint64_t runningRevision{0};
        uint64_t lastRequestedContentRevision{0};
    };
    bool getRunningChunk(int64_t startSample, RunningChunkSnapshot& out) const;

    enum class ChunkRenderResult : uint8_t {
        Published,
        Stale,
        InvalidInput,
        MemoryLimitExceeded
    };

    /** completeChunkRenderFailure 的匹配身份：
     *  ClaimedChunk —— 作业已经 claim，chunk 处于 Running 且 runningRevision 匹配；
     *  RejectedBeforeClaim —— 作业从未 claim，chunk 仍为 Pending 且 desiredRevision 匹配。 */
    enum class FailureMatch : uint8_t {
        ClaimedChunk,
        RejectedBeforeClaim
    };

    // 完成入口：一次 cache 写事务贯穿候选构建、短提交与 prepared 收尾。
    // audio 为空 optional 表示 Blank 完成。prepare 只复核并构建候选（不写 chunk）；
    // commit 在域锁内复核资格并发布 canonical；finish 在域锁外做 prepared 收尾与收集。
    [[nodiscard]] ChunkCompletionTransaction prepareChunkCompletion(
        int64_t startSample, int64_t endSampleExclusive, uint64_t revision,
        std::optional<std::vector<float>> audio);

    bool completeChunkRenderFailure(int64_t startSample, uint64_t revision,
                                    FailureMatch match = FailureMatch::ClaimedChunk);
    bool markFailureNotificationForContentRevision(uint64_t contentRevision);

    struct ChunkStats {
        int idle{0};
        int pending{0};
        int running{0};
        int blank{0};
        int failed{0};
        int total() const { return idle + pending + running + blank + failed; }
        bool hasActiveWork() const { return pending > 0 || running > 0; }
    };
    ChunkStats getChunkStats() const;

    struct StateSnapshot {
        ChunkStats chunkStats;
        bool hasPublishedAudio{false};
        bool hasNonBlankChunks{false};
        bool canonicalSettled{false};
        uint64_t renderGeneration{0}; // Content-level cycle; distinct from per-chunk desiredRevision.
    };
    StateSnapshot getStateSnapshot() const;

    // 是否处于 canonical settled：
    //  - chunks 非空
    //  - 无 Pending/Running chunk
    //  - 每个 chunk 若为 Blank 则已完成（runningRevision==0）
    //  - 仅存 Idle：每个 Idle chunk 须有非空 audio、publishedRevision>0、
    //    且 publishedRevision==desiredRevision
    //  - 失败时不标记 Idle 完成，原样返回 false
    bool isCanonicalSettled() const;

    RenderCache();
    ~RenderCache();

    // ============================================================
    // 准备方法：将 canonical chunk 重采样到目标播放采样率（使用自有 ResamplingManager）。
    // 调用方（ContentRenderService::preparePlaybackSampleRate）在设备/导出切换时调用。
    // ============================================================
    bool prepareForPlaybackSampleRate(double targetSr);
    // Installs the immutable canonical/native source context used by prepared
    // range SRC. Chunk start/end stay content-local; firstCanonicalSample maps
    // them onto the global canonical grid. Called by the parent CRS before the
    // playback source is published. Serialized by preparedBuildMutex_.
    void setCanonicalSource(std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer,
                            int64_t firstCanonicalSample,
                            NativePcmSource nativeSource);
    struct PreparedSnapshotRollback
    {
        std::shared_ptr<const void> snapshot;
        double sampleRate{0.0};
        bool valid{false};
    };
    PreparedSnapshotRollback capturePreparedSnapshot() const;
    // Restore an exact prepared snapshot without rebuilding or allocating.
    bool restorePreparedSnapshot(PreparedSnapshotRollback&& rollback);

    // 音频线程直接 copy prepared overlay（无插值）。只能读取已 prepared 的目标率数据。
    // 只复制 sourceRevision == expectedContentRevision 的 chunk：版本不匹配的
    // prepared 数据不得覆盖当前 dry。targetSampleRate 与 prepared 率按 double
    // 精确相等比较。
    void overlayPreparedAudio(juce::AudioBuffer<float>& destination,
                              int destStartSample,
                              int numSamples,
                              int64_t readStartSample,
                              double targetSampleRate,
                              uint64_t expectedContentRevision) const;

    // 非实时 canonical overlay（仅供 Stage2/export 等 44.1kHz 读取）。
    void overlayCanonicalAudio(juce::AudioBuffer<float>& destination,
                                int destStartSample,
                                int numSamples,
                                int64_t readStartSample) const;

    void clear();
    void collectPlaybackSnapshots();

private:
    struct PublishedChunk {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        std::shared_ptr<const std::vector<float>> audio;
        uint64_t contentRevision{0}; // 当前 snapshot 可见版本
        uint64_t audioRevision{0};   // 该 chunk PCM 的稳定版本
    };

    struct PublishedRenderSnapshot {
        std::vector<PublishedChunk> chunks;  // sorted by startSample ascending
    };

    // One canonical edit chunk intersecting a prepared chunk's real SRC
    // support. Identity plus version decides whether the prepared PCM can be
    // reused when a neighbour changes.
    struct PreparedEditDependency {
        std::shared_ptr<const std::vector<float>> audio;
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        uint64_t audioRevision{0};
    };

    // Everything a prepared chunk's PCM values depend on: the canonical input
    // identity/origin, the native halo outside cropped canonical storage, and
    // every intersecting edited chunk.
    struct PreparedDependencies {
        std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer;
        int64_t firstCanonicalSample{0};
        NativePcmSource nativeSource;
        std::vector<PreparedEditDependency> edits;

        bool operator==(const PreparedDependencies& other) const noexcept;
    };

    struct PublishedPreparedChunk {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        std::shared_ptr<const std::vector<float>> audio;
        uint64_t audioRevision{0};
        uint64_t sourceRevision{0};  // 当前 canonical chunk 可见的 contentRevision
        PreparedDependencies dependencies;
    };

    struct PublishedPreparedSnapshot {
        double sampleRate{0.0};
        std::vector<PublishedPreparedChunk> chunks;  // sorted by startSample ascending
    };

    friend class ChunkCompletionTransaction;

    using CanonicalOwner = std::shared_ptr<const PublishedRenderSnapshot>;
    using PreparedOwner = std::shared_ptr<const PublishedPreparedSnapshot>;

    mutable juce::SpinLock lock_;
    std::map<int64_t, Chunk> chunks_;
    std::set<int64_t> pendingChunks_;
    uint64_t renderGeneration_{0};
    uint64_t audioRevisionCounter_{0};
    // 全缓存单调的目标版本计数器：clear() 与 chunk 表重建都不复位，
    // 任何 chunk 的 desiredRevision 都从它取唯一值。
    uint64_t nextTargetRevision_{1};
    uint64_t notifiedFailureContentRevision_{0};
    bool hasNotifiedFailureContentRevision_{false};

    mutable RealtimeSnapshot<PublishedRenderSnapshot> publishedSnapshot_;
    mutable RealtimeSnapshot<PublishedPreparedSnapshot> preparedSnapshot_;

    // Prepared rebuild state: serialized by preparedBuildMutex_ (non-audio thread).
    double preparedSampleRate_{0.0};
    ResamplingManager preparedResampler_;
    std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer_;
    int64_t firstCanonicalSample_{0};
    NativePcmSource nativeSource_;

    // Writer mutex serializes prepared rebuild + target rate update.
    mutable std::mutex preparedBuildMutex_;
    // Serializes canonical publish/rebuild/rollback transactions on writer threads.
    mutable std::mutex snapshotTransactionMutex_;

    // 以下 helper 均在 cache 写事务内调用；投影视图用于在写 chunk 之前判定 settled
    // 并构建候选 canonical 快照（lock_ 内只做本 chunk 视图替换，不写 chunk）。
    CanonicalOwner buildCanonicalSnapshotFor(const Chunk* projected) const;
    // 只做指针交换；不 collect、不分配（域锁内的提交路径不得回收受管对象）。
    void publishLocked(CanonicalOwner snapshot) noexcept;
    bool isCanonicalSettledLocked_(const Chunk* projected = nullptr) const;
    // 要求调用方已持 snapshotTransactionMutex_：canonical 收集取 lock_，
    // prepared 收集取 preparedBuildMutex_。
    void collectPlaybackSnapshotsLocked_();

    bool rebuildPrepared(double requestedSampleRate = -1.0);
    // Prepared range SRC helpers. Callable only while preparedBuildMutex_ is held.
    bool appendCanonicalContextFromNative(std::vector<float>& context,
                                          int64_t globalBegin,
                                          int64_t globalEnd);
    // An empty result reports a failed prepared SRC build.
    std::vector<float> resampleCanonicalRange(
        const PublishedRenderSnapshot& canonicalSnapshot,
        const PlaybackSampleGeometry::SampleSpan& support,
        int64_t targetBegin,
        int outputLength,
        double targetSampleRate);

public:
    static std::atomic<size_t>& renderCachePcmLimitBytes();
    static std::atomic<size_t>& globalCacheCurrentBytes();
    static std::atomic<size_t>& globalCachePeakBytes();
    static std::atomic<size_t>& renderCacheCurrentBytes();
    static std::atomic<size_t>& renderCachePeakBytes();
};

/** 一次 chunk 完成的 cache 写事务。
 *
 *  生命周期固定为 prepare（域外构建候选）→ commit（域锁内短提交）→ finish（域外
 *  收尾）；写事务期间其他 cache 写者被 snapshotTransactionMutex_ 排除。被替代的
 *  owner（旧 PCM、旧 canonical、旧 prepared）由事务保活到析构，域锁内不做回收。 */
class ChunkCompletionTransaction
{
public:
    ChunkCompletionTransaction(ChunkCompletionTransaction&&) noexcept = default;
    ChunkCompletionTransaction(const ChunkCompletionTransaction&) = delete;
    ChunkCompletionTransaction& operator=(const ChunkCompletionTransaction&) = delete;
    ChunkCompletionTransaction& operator=(ChunkCompletionTransaction&&) = delete;

    // 域锁内调用：复核 chunk 身份，写状态并发布候选 canonical，只做指针与标量写。
    bool commit() noexcept;

    // 域锁外调用：canonical 收集 → settled 时 rebuildPrepared → 失败回滚 → 尾收集。
    RenderCache::ChunkRenderResult finish();

private:
    friend class RenderCache;

    ChunkCompletionTransaction() = default;
    void rollbackPreparedFailure() noexcept;

    RenderCache* cache_{nullptr};
    std::unique_lock<std::mutex> writeTransaction_;
    RenderCache::ChunkRenderResult outcome_{RenderCache::ChunkRenderResult::Stale};
    int64_t startSample_{0};
    int64_t endSampleExclusive_{0};
    uint64_t revision_{0};
    bool audioCompletion_{false};
    bool commitReady_{false};
    bool committed_{false};
    bool settled_{false};
    // owner 均声明在 writeTransaction_ 之后：逆序析构保证先释放 owner、再解除写事务，
    // 等待该事务的写者不会看到尚未释放的旧预算（释放发生在域锁之外）。
    RenderCache::Chunk projectedChunk_;
    RenderCache::CanonicalOwner replacedCanonical_;
    RenderCache::PreparedOwner replacedPrepared_;
    RenderCache::CanonicalOwner canonicalCandidate_;
    std::shared_ptr<const std::vector<float>> newAudio_;
    std::shared_ptr<const std::vector<float>> replacedAudio_;
    uint64_t previousPublishedRevision_{0};
};

} // namespace OpenTune
