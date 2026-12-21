#pragma once

#include "../Content/EditableContentSnapshot.h"
#include "../Inference/VocoderInferenceService.h"
#include "../Render/ContentRenderService.h"
#include <condition_variable>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace OpenTune {

class ProcessRenderRuntime
{
public:
    enum class ControlResult : uint8_t { Changed, Unchanged, Failed };
    using ControlCompletion = std::function<void(ControlResult, juce::String)>;

    /** Vocoder 域状态机：control worker 是唯一写者，vocoderMutex_ 保护。 */
    enum class VocoderState : uint8_t { NotLoaded, Loading, Ready, Failed };

    struct CompletionGate
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool closed{false};
        int activeCallbacks{0};
        std::unordered_map<std::thread::id, int> activeCallbackThreads;

        bool tryEnter() noexcept
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (closed)
                return false;
            ++activeCallbacks;
            ++activeCallbackThreads[std::this_thread::get_id()];
            return true;
        }

        void leave() noexcept
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                --activeCallbacks;
                const auto threadIt = activeCallbackThreads.find(std::this_thread::get_id());
                if (threadIt != activeCallbackThreads.end()) {
                    if (--threadIt->second == 0)
                        activeCallbackThreads.erase(threadIt);
                }
            }
            cv.notify_all();
        }

        void closeAndWait() noexcept
        {
            std::unique_lock<std::mutex> lock(mutex);
            closed = true;
            if (activeCallbackThreads.count(std::this_thread::get_id()) != 0)
                std::terminate();
            cv.wait(lock, [this] { return activeCallbacks == 0; });
        }

    };

    struct CompletionCallbackLease
    {
        // A null gate admits unconditionally: the owner then fences its own
        // teardown through the reception token it hands to its callbacks.
        explicit CompletionCallbackLease(std::shared_ptr<CompletionGate> gate) noexcept
            : gate_(std::move(gate)), entered_(gate_ == nullptr || gate_->tryEnter()) {}

        CompletionCallbackLease(const CompletionCallbackLease&) = delete;
        CompletionCallbackLease& operator=(const CompletionCallbackLease&) = delete;
        CompletionCallbackLease(CompletionCallbackLease&&) = delete;
        CompletionCallbackLease& operator=(CompletionCallbackLease&&) = delete;

        ~CompletionCallbackLease()
        {
            if (entered_ && gate_ != nullptr)
                gate_->leave();
        }

        explicit operator bool() const noexcept { return entered_; }

        std::shared_ptr<CompletionGate> gate_;
        bool entered_{false};
    };

    struct CompletionContext
    {
        std::shared_ptr<CompletionGate> gate;
        std::function<void(ContentKey,
                           std::shared_ptr<const EditableContentSnapshot>,
                           std::shared_ptr<const juce::AudioBuffer<float>>,
                           double)> chunkSettled;
        std::function<void(ContentKey, const juce::String&)> chunkFailed;
        // Application-level failure notification uses the same lifecycle gate.
        uint64_t contentRevision{0};
        std::function<void(ContentKey, uint64_t, const juce::String&,
                           std::shared_ptr<RenderCache>)> applicationFailure;
        std::shared_ptr<RenderCache> renderCache;
    };

    struct ControlTransaction
    {
        std::shared_ptr<ContentRenderService> crs;
        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<bool> finishing{false};
        std::atomic<bool> acked{false};
    };

    static ProcessRenderRuntime& getInstance();
    // Posts an application-level render failure notification. Safe to call from
    // a render worker thread; the completion gate suppresses teardown cancellation.
    static void notifyApplicationRenderFailure(ContentKey key,
                                                uint64_t contentRevision,
                                                const juce::String& reason,
                                                std::shared_ptr<RenderCache> renderCache,
                                                std::shared_ptr<CompletionGate> gate);
    // The notification body itself. Message thread only, no re-queue: an owner
    // that fences teardown with a reception token calls this inside its own
    // dispatch so the liveness check and the dialog share one dispatch point.
    static void displayApplicationRenderFailure(ContentKey key,
                                                uint64_t contentRevision,
                                                const juce::String& reason,
                                                std::shared_ptr<RenderCache> renderCache);
    void retainOwner();
    void releaseOwner() noexcept;

    /**
     * Final close. Standalone and VST3 call these from their exit lanes and
     * never reopen the runtime afterwards.
     *
     * shutdownAsync closes command acceptance, appends the single Stop behind
     * every accepted command, and returns. The control worker executes all
     * accepted commands, retires Domain/DML inside its own execution right,
     * then posts one message completion; that callback waits for the worker
     * exit predicate, unlocks, joins and cleans up before invoking completion.
     *
     * shutdownAndJoin uses the same Stop path without a message completion;
     * it waits on the mutex-paired worker-exit predicate, unlocks, joins, then
     * drains every accepted async delivery while the module is still loaded.
     * It returns after those messages have run or the message queue has
     * destroyed them, and rejects later posts.
     */
    void shutdownAsync(std::function<void()> completion);
    void shutdownAndJoin();

    // Both overloads return whether the message was accepted. The settling
    // overload receives true on message-thread dispatch and false on rejection
    // or queue destruction. False is value-side cleanup and may run off-thread.
    static bool postAsyncCallback(std::function<void()> callback);
    static bool postAsyncCallback(std::function<void(bool dispatched)> settle);

    // Registered by ContentRenderService along its execution lease attach and
    // detach. A successful shared backend change notifies every registered
    // service once on the message thread.
    void registerBackendChangeListener(std::weak_ptr<ContentRenderService> service);
    void unregisterBackendChangeListener(ContentRenderService* service);

    void processChunkRenderJob(std::shared_ptr<ContentRenderService> crs,
                               RenderJob& job,
                               CompletionContext completion);

    /**
     * 异步推理后端重置 API（UI 线程调用）：向进程寿命 control worker 投递命令并立即返回。
     * worker 串行执行 Session 销毁、AccelerationDetector resetAndDetect 和 Session 重建。
     * 返回 true 表示命令已接受；completion 经 MessageManager::callAsync 投递回消息线程。
     */
    bool resetInferenceBackend(bool forceCpu,
                               std::shared_ptr<ContentRenderService> crs,
                               ControlCompletion completion,
                               std::shared_ptr<CompletionGate> completionGate);
    void resetVocoder(std::shared_ptr<ContentRenderService> crs,
                      ControlCompletion completion);
    /**
     * Vocoder 查询入口。全部访问都经 vocoderMutex_：control worker 是域的唯一
     * owner，worker 线程只在持有 vocoderRunMutex_ 的区间内借用裸指针。
     */
    bool isVocoderReady() const noexcept;
    bool isVocoderReconfiguring() const noexcept;

    // lane 撤租：在 vocoderMutex_ 内推进该 CRS 的租约代际后再广播，与域等待者
    // 的谓词共用同一把锁，杜绝「谓词读旧值 → 计数推进并广播 → 进入 wait」的
    // 丢失唤醒窗口。
    void advanceLeaseLane(std::atomic<uint64_t>& epoch);

    // 退出前置：中止本 lane 的在途 vocoder Run，取得执行权后清除中止标志。
    // 其它 lane 正在 Run 时不中止，避免误伤共享域上的他人产物。
    void abortInFlightVocoderRun(const ContentRenderService* lane);

private:
    friend struct ProcessRenderRuntimeTestAccess;
#if defined(OPENTUNE_RENDER_COMMIT_TEST_HOOKS)
    friend struct RenderCommitProbe;
#endif

    int ownerCount() const noexcept;
    bool isControlWorkerJoinable() const noexcept;

    ProcessRenderRuntime();
    ~ProcessRenderRuntime() = default;

    std::unique_ptr<VocoderInferenceService> createVocoderDomain(juce::String& errorMessage);

    // 域配置快照：只在 state == Ready 且 epoch 匹配时读取，杜绝跨域混用
    // （旧配置配新 domain 等）。
    struct VocoderConfig
    {
        int conditioningBins{0};
        VocoderConditioningType conditioningType{VocoderConditioningType::LogMel};
        float fMax{16000.0f};
    };

    // 不持 vocoderRunMutex_ 调用。谓词：域可用、关停、域不可用、或该 CRS 的
    // lease epoch 已推进。返回就绪时的 epoch；0 表示关停、域不可用或本 lane 已撤租。
    // 冷启动时由首个调用者在锁内置 Loading 并投递唯一的 EnsureVocoder。
    uint64_t waitVocoderReadyEpoch(const ContentRenderService* crs, uint64_t laneEpoch);
    juce::String vocoderFailureReason() const;
    bool acquireVocoderConfigForEpoch(uint64_t epoch, VocoderConfig& out) const;
    // 已持 vocoderMutex_ 的版本。
    bool isVocoderEpochCurrentLocked(uint64_t epoch) const noexcept;
    bool vocoderDomainReadyLocked() const noexcept;
    // 退役前缀：置 Loading + 广播 → terminateRun → 取执行权 → 销毁旧域。
    // Stop 与重建共用；返回时旧域已销毁且执行权已释放。
    void retireVocoderDomain();

    // ---- 进程寿命 control worker：推理后端重置的唯一执行者 ----
    struct ControlCommand
    {
        enum class Type : uint8_t
        {
            EnsureVocoder,
            ResetVocoder,
            ResetInferenceBackend,
            Stop
        };

        Type type{Type::EnsureVocoder};
        bool forceCpu{false};
        std::shared_ptr<ControlTransaction> transaction;
        ControlCompletion completion;
        std::shared_ptr<CompletionGate> completionGate;
        bool shutdownPostCompletion{false};
        uint64_t shutdownGeneration{0};
        // EnsureVocoder 置 Loading 时的域 epoch；投递被拒绝时据此结算那次 Loading，
        // 重新配置时据此证明冷启动身份（入队时的开关会过期）。
        uint64_t requestEpoch{0};
    };

    // 投递被拒绝时按 epoch 结算：只结束自己发起的那次 Loading，不劣化已 Ready 的域。
    void failRejectedControlCommand(const ControlCommand& command);

    // control worker 唯一重配入口：退役旧域 → 锁外创建 → 持执行权发布新域。
    ControlResult reconfigureVocoder(
        const ControlCommand& command,
        juce::String& errorMessage);

    void controlWorkerLoop();
    bool postControlCommand(ControlCommand command);
    void startControlWorker();
    // Requires shutdownMutex_. Closes acceptance, appends the single Stop
    // behind every accepted command and starts the worker when needed.
    void beginShutdownLocked(bool postCompletion);
    void completeAsyncShutdown(uint64_t generation);
    struct AsyncDelivery;
    bool postAsyncDelivery(std::function<void(bool)> settle);
    void drainAsyncDeliveries();
    void releaseRegisteredDeliveriesLocked() noexcept;
    void finishShutdown(uint64_t generation);
#if defined(JucePlugin_Build_AU) && JucePlugin_Build_AU
    void shutdownLocked(std::unique_lock<std::mutex>& shutdownLock);
#endif
    void postBackendChangeNotification();
    void notifyBackendChangeListeners();
    static bool claimControlTransaction(const std::shared_ptr<ControlTransaction>& transaction) noexcept;
    static void completeClaimedControlTransaction(const std::shared_ptr<ControlTransaction>& transaction,
                                                  const char* reason) noexcept;
    static void finishControlTransaction(const std::shared_ptr<ControlTransaction>& transaction,
                                         const char* reason) noexcept;
    static void waitForControlTransactionAck(const std::shared_ptr<ControlTransaction>& transaction);

    std::thread controlWorker_;
    mutable std::mutex controlMutex_;
    std::condition_variable controlCv_;
    std::condition_variable workerExitCv_;
    std::deque<ControlCommand> controlQueue_;
    mutable std::mutex shutdownMutex_;
    bool ensureVocoderQueued_{false}; // controlMutex_ protected
    bool acceptingCommands_{true}; // controlMutex_ protected
    bool stopQueued_{false}; // controlMutex_ protected
    std::atomic<bool> shuttingDown_{false};
    std::atomic<uint64_t> shutdownGeneration_{0};
    bool workerExited_{false}; // shutdownMutex_ protected
    bool workerExitDispatchPosted_{false}; // shutdownMutex_ protected
    bool shutdownFinishStarted_{false}; // shutdownMutex_ protected
    bool shutdownFinished_{false}; // shutdownMutex_ protected
    std::function<void()> shutdownCompletion_; // shutdownMutex_ protected
    std::mutex asyncDeliveryMutex_;
    std::condition_variable asyncDeliveryCv_;
    bool asyncDeliveryClosed_{false}; // asyncDeliveryMutex_ protected
    int asyncPostingCount_{0}; // asyncDeliveryMutex_ protected
    int asyncOutstandingCount_{0}; // asyncDeliveryMutex_ protected
    // Accepted deliveries awaiting dispatch or value-side release.
    std::vector<AsyncDelivery*> asyncDeliveries_; // asyncDeliveryMutex_ protected
    int ownerCount_{0}; // shutdownMutex_ protected
    std::shared_ptr<ControlTransaction> activeTransaction_; // controlMutex_ protected
    std::mutex backendListenersMutex_;
    std::vector<std::weak_ptr<ContentRenderService>> backendListeners_; // backendListenersMutex_ protected

    // control worker 是域的唯一 owner；worker 线程只在持有 vocoderRunMutex_ 的
    // 区间内借用裸指针。锁序固定为 vocoderRunMutex_ → vocoderMutex_。
    std::unique_ptr<VocoderInferenceService> vocoderDomain_;
    // 当前占用 vocoderRunMutex_ 执行 Run 的 lane；退出前置据此只中止自己的 Run。
    std::atomic<const ContentRenderService*> activeRunLane_{nullptr};
    // iOS 模拟器不加载 hifigan：修音回放保持无声，域创建不记为失败。
    std::atomic<bool> vocoderOmitted_{false};
    // 域被 terminate 后为真（vocoderMutex_ 保护）：下一次准入在域锁内清除标记并
    // 调用 unsetTerminate，清除责任归真正使用 RunOptions 的线程。
    std::atomic<bool> vocoderRunTerminated_{false};
    mutable std::mutex vocoderMutex_;
    std::condition_variable domainCv_;
    VocoderState vocoderState_{VocoderState::NotLoaded}; // vocoderMutex_ 保护
    juce::String vocoderUnavailableReason_; // vocoderMutex_ 保护：空串表示无失败记录
    uint64_t vocoderEpoch_{0}; // vocoderMutex_ 保护：每次域跃迁自增
    std::mutex vocoderRunMutex_;

    static constexpr std::size_t kMaxControlQueueDepth = 100;

    ProcessRenderRuntime(const ProcessRenderRuntime&) = delete;
    ProcessRenderRuntime& operator=(const ProcessRenderRuntime&) = delete;
};

#if defined(OPENTUNE_RENDER_COMMIT_TEST_HOOKS)
struct RenderCommitProbe
{
    static inline thread_local RenderCommitProbe* active = nullptr;
    juce::WaitableEvent candidateReady, resume;
    uint64_t candidateDomain{}, candidateLane{}, currentDomain{}, currentLane{};
    bool committed{}, inDomainLock{};
    int allocations{}, srcCalls{}, lockedSrcCalls{}, lockedDeletes{};
    int releasedOldPrepared{}, releasedOldCanonical{}, releasedCandidate{};
    const float* oldPreparedPcm{};
    const float* oldCanonicalPcm{};
    const float* candidatePcm{};

    static void installDomain(ProcessRenderRuntime&);
    static uint64_t retire(ProcessRenderRuntime&);
};
void recordRenderCommitSrcHook() noexcept;
void recordRenderCommitCandidatePcmHook(const float* pcm) noexcept;
bool testPreparePublishedAudioFromSynthesis(int64_t publishSampleCount,
                                            int64_t synthSampleCount,
                                            std::vector<float>&& synthesizedAudio,
                                            std::vector<float>& publishedAudio);
#endif

} // namespace OpenTune
