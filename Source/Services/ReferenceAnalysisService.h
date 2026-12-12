#pragma once

#include "../Content/ContentKey.h"
#include "../DSP/ReferenceFeatures.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace OpenTune {

class ReferenceAnalysisService {
public:
    struct AnalysisJobKey {
        ContentKey contentKey;
        int64_t inputFingerprint{0};
        uint64_t contentEpoch{0};

        bool operator==(const AnalysisJobKey& rhs) const noexcept
        {
            return contentKey == rhs.contentKey
                && inputFingerprint == rhs.inputFingerprint
                && contentEpoch == rhs.contentEpoch;
        }
    };

    using AnalysisFunc = std::function<ReferenceFeatureSet(
        const AnalysisJobKey& jobKey)>;
    using CompletionFunc = std::function<void(
        const AnalysisJobKey& jobKey, const ReferenceFeatureSet& result)>;

    ReferenceAnalysisService();
    ~ReferenceAnalysisService();

    /// 相同的活跃请求共享一次分析，每份提交各自在消息线程收到一次终态。
    /// 同一 ContentKey 只保留最新 pending job，被覆盖的请求以 Failed 结束。
    void submitAnalysis(ContentKey key, int64_t inputFingerprint,
                        AnalysisFunc analysis, CompletionFunc completion, uint64_t contentEpoch = 0);

    /// 停止接收请求，等待活跃分析结束，再以 Failed 收口所有未执行的请求。
    /// 消息线程关闭时同步排空全部终态；其他线程关闭时在消息循环活跃的前提下，
    /// 由持有共享状态的消息线程回调排空，交付不依赖 service 的生命周期。
    void shutdown();

private:
    struct ReferenceJob {
        AnalysisJobKey key;
        AnalysisFunc analysis;
        CompletionFunc completion;
    };

    struct SharedState {
        struct CompletedBatch {
            AnalysisJobKey key;
            ReferenceFeatureSet result;
            std::vector<CompletionFunc> completions;
        };

        std::mutex mutex;
        std::condition_variable cv;
        std::map<ContentKey, ReferenceJob> pendingJobs;
        std::optional<AnalysisJobKey> activeJob;
        std::vector<CompletionFunc> activeCompletions;
        std::deque<CompletedBatch> completedQueue;
        bool running{true};
    };

    std::shared_ptr<SharedState> state_;
    std::mutex shutdownMutex_;
    std::thread worker_;

    static void enqueueCompletion(std::shared_ptr<SharedState> state, const AnalysisJobKey& key,
                                  ReferenceFeatureSet result, std::vector<CompletionFunc> completions);
    static void scheduleDrain(std::shared_ptr<SharedState> state);
    static void drainCompleted(std::shared_ptr<SharedState> state);
    static void workerLoop(std::shared_ptr<SharedState> state);
};

} // namespace OpenTune
