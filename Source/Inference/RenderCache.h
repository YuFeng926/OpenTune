#pragma once

#include <juce_core/juce_core.h>
#include <juce_audio_basics/juce_audio_basics.h>
#include <vector>
#include <map>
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
    // 以完整计划原子重建 chunks_，返回当前需要物理排队的 Stage1 chunk 身份。
    // pending 即 chunks_ 中 status==Pending 的子集，只维护这一份状态账本。
    // contentRevision 来自 EditableContentSnapshot：同几何且同内容版本时跳过
    // desiredRevision 递增。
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

    // prepare 在域锁外构建候选，重采样期间释放 cache 写锁。空 audio 表示 Blank。
    // commit 在域锁内一次发布 chunk 状态和完整快照，finish 在域锁外回收。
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
    // prepared 视图按目标播放采样率保存；每种 rate 独立持有不可变输出。
    // 调用方（ContentRenderService::preparePlaybackSampleRate）在设备/导出切换时调用。
    // 确保 targetSr 的视图存在且与当前 canonical/source 同步，不删除其他 rate 视图。
    // ============================================================
    bool prepareForPlaybackSampleRate(double targetSr);
    // 只读查询 targetSr 的 prepared 视图是否存在且有效（无锁读取已发布快照）。
    bool isPreparedRateReady(double targetSr) const noexcept;
    // Installs the immutable canonical/native source context used by prepared
    // range SRC, rebuilding every existing per-rate prepared view. Chunk
    // start/end stay content-local; firstCanonicalSample maps them onto the
    // global canonical grid. prepareOutput=false publishes empty target-rate
    // prepared snapshots and keeps canonical PCM for Stage2.
    void setCanonicalSource(std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer,
                            int64_t firstCanonicalSample,
                            NativePcmSource nativeSource,
                            bool prepareOutput);

    // 音频线程直接 copy prepared overlay（无插值）。只能读取已 prepared 的目标率数据。
    // 有效性只由 preparedChunkStillValid 判定：实际依赖键匹配，或未就绪视图按
    // expectedContentRevision 读取冻结旧版本。
    // targetSampleRate 与 prepared 率按 double 精确相等比较。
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
    bool collectPlaybackSnapshots();

private:
    struct PublishedChunk {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        std::shared_ptr<const std::vector<float>> audio;
        uint64_t audioRevision{0};   // 该 chunk PCM 的稳定版本
    };

    struct PublishedRenderSnapshot {
        uint64_t contentRevision{0}; // 整内容唯一版本真值
        std::vector<PublishedChunk> chunks;  // sorted by startSample ascending
    };

    // Canonical input identity for prepared SRC: cropped canonical PCM identity/origin
    // and the native halo identity outside cropped canonical storage.
    struct PreparedSourceKey {
        std::shared_ptr<const juce::AudioBuffer<float>> canonicalBuffer;
        int64_t firstCanonicalSample{0};
        NativePcmSource nativeSource;

        bool operator==(const PreparedSourceKey& other) const noexcept;
    };

    // One canonical edit chunk intersecting a prepared chunk's real SRC
    // support. Identity plus version decides whether the prepared PCM can be
    // reused when a neighbour changes.
    struct PreparedEditDependency {
        std::shared_ptr<const std::vector<float>> audio;
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        uint64_t audioRevision{0};

        bool operator==(const PreparedEditDependency& other) const noexcept;
    };

    // Everything a prepared chunk's PCM values depend on: the canonical source
    // key and every intersecting edited chunk.
    struct PreparedDependencies {
        PreparedSourceKey source;
        std::vector<PreparedEditDependency> edits;

        bool operator==(const PreparedDependencies& other) const noexcept;
    };

    struct PublishedPreparedChunk {
        int64_t startSample{0};
        int64_t endSampleExclusive{0};
        std::shared_ptr<const std::vector<float>> audio;
        PreparedDependencies dependencies;
        PlaybackSampleGeometry::SampleSpan support;  // 该 chunk 的 canonical 输入支撑范围
    };

    struct PublishedPreparedSnapshot {
        std::vector<PublishedPreparedChunk> chunks;  // sorted by startSample ascending
        uint64_t frozenRevision{0};  // 该视图构建时冻结的整内容 contentRevision（视图级唯一真值）
    };

    using CanonicalOwner = std::shared_ptr<const PublishedRenderSnapshot>;
    using PreparedOwner = std::shared_ptr<const PublishedPreparedSnapshot>;

    struct PreparedRateView {
        PreparedOwner prepared;
        // 该 rate 视图是否已按当前 canonical/source/prepareOutput 重建成功。
        // 失败时保留旧 prepared 供已冻结且持有旧 contentRevision 的计划按版本读取；
        // 新计划必须依据 ready 决定是否可用（overlayPreparedAudio 以 version 过滤）。
        bool ready{true};
    };
    struct PlaybackSnapshot {
        CanonicalOwner canonical;
        std::map<double, PreparedRateView> prepared;
        PreparedSourceKey source;
        bool prepareOutput{true};
    };
    using SnapshotOwner = std::shared_ptr<const PlaybackSnapshot>;

    friend class ChunkCompletionTransaction;
    friend struct RenderCacheLifecycleTestAccess;


    mutable juce::SpinLock lock_;
    std::map<int64_t, Chunk> chunks_;
    uint64_t renderGeneration_{0};
    uint64_t audioRevisionCounter_{0};
    // 全缓存单调的目标版本计数器：clear() 与 chunk 表重建都不复位，
    // 任何 chunk 的 desiredRevision 都从它取唯一值。
    uint64_t nextTargetRevision_{1};
    uint64_t notifiedFailureContentRevision_{0};
    bool hasNotifiedFailureContentRevision_{false};

    RealtimeSnapshot<PlaybackSnapshot> publishedSnapshot_;
    ResamplingManager preparedResampler_;
    // SRC uses frozen inputs. Never nest this mutex with a cache write transaction.
    std::mutex preparedBuildMutex_;
    std::mutex snapshotTransactionMutex_;

    CanonicalOwner buildCanonicalSnapshotFor(const Chunk* projected) const;
    bool isCanonicalSettledLocked_(const Chunk* projected = nullptr) const;
    SnapshotOwner playbackOwner();
    PreparedOwner buildPrepared(const CanonicalOwner& canonicalSnapshot,
                                const PreparedOwner& oldPrepared,
                                const PreparedSourceKey& source,
                                double targetSr,
                                bool prepareOutput);
    // 唯一依赖交集遍历：升序遍历 canonical 中与 support 相交且非空的 edit chunk。
    template <typename Visitor>
    void forEachPreparedEditDependency(const PublishedRenderSnapshot& canonicalSnapshot,
                                       const PreparedSourceKey& source,
                                       const PlaybackSampleGeometry::SampleSpan& support,
                                       Visitor&& visitor) const;
    // 音频线程只读校验唯一判据：依赖键流式匹配，或未就绪视图按旧版本读取冻结快照。
    bool preparedChunkStillValid(const PlaybackSnapshot& playback,
                                 const PreparedRateView& view,
                                 const PublishedPreparedChunk& chunk,
                                 uint64_t expectedContentRevision) const noexcept;
    bool appendCanonicalContextFromNative(std::vector<float>& context,
                                          const NativePcmSource& nativeSource,
                                          int64_t globalBegin,
                                          int64_t globalEnd);
    // An empty result reports a failed prepared SRC build.
    std::vector<float> resampleCanonicalRange(
        const PublishedRenderSnapshot& canonicalSnapshot,
        const PreparedSourceKey& source,
        const PlaybackSampleGeometry::SampleSpan& support,
        int64_t targetBegin,
        int outputLength,
        double targetSampleRate);

public:
    static std::atomic<size_t>& renderCachePcmLimitBytes();
    static std::atomic<size_t>& globalCacheCurrentBytes();
    static std::atomic<size_t>& renderCacheCurrentBytes();
};

// prepare 释放写锁进行 SRC，复核成功后持锁至 finish 或取消。commit 只交换
// PCM、快照和标量。写锁最后声明，取消时先解锁再释放 owner。
class ChunkCompletionTransaction
{
public:
    ChunkCompletionTransaction(ChunkCompletionTransaction&&) noexcept = default;
    ChunkCompletionTransaction(const ChunkCompletionTransaction&) = delete;
    ChunkCompletionTransaction& operator=(const ChunkCompletionTransaction&) = delete;
    ChunkCompletionTransaction& operator=(ChunkCompletionTransaction&&) = delete;

    bool commit() noexcept;
    RenderCache::ChunkRenderResult finish();

private:
    friend class RenderCache;

    ChunkCompletionTransaction() = default;
    RenderCache* cache_{nullptr};
    RenderCache::ChunkRenderResult outcome_{RenderCache::ChunkRenderResult::Stale};
    RenderCache::Chunk projectedChunk_;
    RenderCache::SnapshotOwner candidate_;
    bool commitReady_{false};
    bool settled_{false};
    std::unique_lock<std::mutex> writeTransaction_;
};

} // namespace OpenTune
