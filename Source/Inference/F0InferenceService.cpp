#include "F0InferenceService.h"
#include "ModelFactory.h"
#include "FCPEExtractor.h"
#include "../DSP/ResamplingManager.h"
#include "../Utils/AccelerationDetector.h"
#include "../Utils/AppLogger.h"
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <condition_variable>
#include <mutex>

namespace OpenTune {

class F0InferenceService::Impl {
public:
    Impl(std::shared_ptr<Ort::Env> env) : env_(std::move(env)) {
        resamplingManager_ = std::make_shared<ResamplingManager>();
    }

    // initialize() 只保存配置并做文件存在性检查，不创建 ONNX session。
    bool initialize(const std::string& modelDir, F0ModelType initialModel, std::string* errorMessage) {
        std::lock_guard<std::mutex> lock(extractorMutex_);

        if (initialized_.load(std::memory_order_acquire))
            return true;

        if (!ModelFactory::isModelAvailable(initialModel, modelDir)) {
            if (errorMessage != nullptr)
                *errorMessage = "F0 model file not found: " + ModelFactory::getModelPath(initialModel, modelDir);
            AppLogger::error("[F0InferenceService] F0 model not available: "
                + juce::String(ModelFactory::getModelPath(initialModel, modelDir)));
            return false;
        }

        modelDir_ = modelDir;
        currentModelType_ = initialModel;
        initialized_.store(true, std::memory_order_release);

        AppLogger::info("[F0InferenceService] Configured with FCPE model (session created on demand)");
        return true;
    }

    F0ExtractionConfigSnapshot snapshotExtractionConfig() const
    {
        std::lock_guard<std::mutex> lock(extractorMutex_);
        F0ExtractionConfigSnapshot config;
        config.modelType = currentModelType_;
        config.modelDirectory = modelDir_;
        config.backend = AccelerationDetector::getInstance().getSelection();
        config.selectionRevision = selectionRevision_;
        if (cpuFallbackSticky_)
        {
            config.backend.backend = AccelerationDetector::AccelBackend::CPU;
            config.backend.dmlAdapterIndex = 0;
        }
        return config;
    }

    Result<std::vector<float>> extractF0(
        const float* audio,
        size_t length,
        int sampleRate,
        std::shared_ptr<F0RunOwnerState> ownerState,
        const F0ExtractionConfigSnapshot* requestedConfig = nullptr,
        const F0ModelVersion* requestedModel = nullptr,
        int* actualHopSize = nullptr,
        int* actualSampleRate = nullptr,
        std::string* actualBackend = nullptr)
    {
        // 同一 Session 只允许一次 Run。已取消的 waiter 不占用执行槽位。
        auto lease = std::make_shared<RunLease>();
        lease->ownerState = std::move(ownerState);
        {
            std::unique_lock<std::mutex> runLock(runMutex_);
            if (lease->ownerState->closed.load(std::memory_order_acquire)) {
                return Result<std::vector<float>>::failure(
                    ErrorCode::OperationCancelled, "F0InferenceService owner closed");
            }
            pendingLeases_.push_back(lease);
            runCv_.wait(runLock, [&] { return !activeLease_ || lease->cancelled; });
            pendingLeases_.erase(std::find(pendingLeases_.begin(), pendingLeases_.end(), lease));
            if (lease->cancelled) {
                return Result<std::vector<float>>::failure(
                    ErrorCode::OperationCancelled, "F0InferenceService run cancelled");
            }
            // UnsetTerminate 与 terminateActiveRun 的 SetTerminate 受同一把锁保护。
            runOptions_.UnsetTerminate();
            activeLease_ = lease;
        }

        // 失败或失效的 extractor 在工作线程上先析构，再放行下一个 lease。
        const juce::ScopeGuard releaseRun{[this] {
            {
                std::lock_guard<std::mutex> lock(runMutex_);
                activeLease_.reset();
            }
            runCv_.notify_all();
        }};

        if (!initialized_.load(std::memory_order_acquire)) {
            return Result<std::vector<float>>::failure(
                ErrorCode::NotInitialized, "F0InferenceService not configured");
        }

        const auto currentConfig = snapshotExtractionConfig();
        const auto& config = requestedConfig != nullptr ? *requestedConfig : currentConfig;
        const auto model = requestedModel != nullptr ? *requestedModel
            : ModelFactory::resolveF0ModelVersion(config.modelType, config.modelDirectory);

        // 普通请求已解析磁盘版本；ARA 持有提交时的版本，命中前须复核同一文件。
        // 未命中仍由工厂按原请求加载并报告文件缺失或版本变化。
        auto extractor = std::move(extractor_);
        if (!extractor || !sameConfig(extractorConfig_, config) || !(extractorModel_ == model)
            || (requestedModel != nullptr && (!model.file.existsAsFile()
                || model.file.getSize() != model.bytes || model.file.getLastModificationTime() != model.writeTime))) {
            extractor.reset();
            auto created = ModelFactory::createF0Extractor(
                config.modelType, model, *env_, resamplingManager_, config.backend);
            if (!created) {
                AppLogger::error("[F0InferenceService] Failed to create F0 extractor: "
                    + juce::String(created.error().fullMessage()));
                return Result<std::vector<float>>::failure(created.error());
            }
            extractor = std::move(created).value();
            extractorConfig_ = config;
            extractorModel_ = model;
        }

        auto* fcpe = dynamic_cast<FCPEExtractor*>(extractor.get());
        const auto backendInUse = [&] {
            return fcpe != nullptr && !fcpe->isGpuActive()
                ? AccelerationDetector::AccelBackend::CPU : config.backend.backend;
        };
        if (actualBackend != nullptr)
            *actualBackend = AccelerationDetector::backendName(backendInUse());

        const int hopSize = extractor->getHopSize();
        const int targetSampleRate = extractor->getTargetSampleRate();
        if (actualHopSize != nullptr)
            *actualHopSize = hopSize;
        if (actualSampleRate != nullptr)
            *actualSampleRate = targetSampleRate;
        {
            std::lock_guard<std::mutex> lock(extractorMutex_);
            f0HopSize_ = hopSize;
            f0SampleRate_ = targetSampleRate;
        }
        if (hopSize <= 0 || targetSampleRate <= 0) {
            return Result<std::vector<float>>::failure(
                ErrorCode::InvalidParameter,
                "F0 extractor returned invalid coordinates (hopSize="
                    + std::to_string(hopSize) + ", sampleRate="
                    + std::to_string(targetSampleRate) + ")");
        }

        extractor->setConfidenceThreshold(config.confidence);
        extractor->setF0Min(config.f0Min);
        extractor->setF0Max(config.f0Max);

        // 回调只属于本次 Run。DML 失败即切换后续请求，即使 CPU 重试被拒绝或抛错。
        const juce::ScopeGuard finishRetry{[this, fcpe] {
            if (fcpe == nullptr)
                return;
            fcpe->setCpuRetryAuthorize({});
            if (fcpe->didDmlRunFail()) {
                std::lock_guard<std::mutex> lock(extractorMutex_);
                if (!cpuFallbackSticky_) {
                    cpuFallbackSticky_ = true;
                    ++selectionRevision_;
                }
            }
        }};

        try {
            if (fcpe != nullptr) {
                fcpe->setCpuRetryAuthorize([this, lease] {
                    std::lock_guard<std::mutex> lock(runMutex_);
                    return activeLease_ == lease
                        && !lease->ownerState->closed.load(std::memory_order_acquire);
                });
            }
            auto f0 = extractor->extractF0(audio, length, sampleRate, runOptions_);
            const auto backend = backendInUse();
            if (actualBackend != nullptr)
                *actualBackend = AccelerationDetector::backendName(backend);

            // ARA 可按旧快照执行，但只保留与当前配置和实际后端一致的实例。
            if (backend == config.backend.backend && sameConfig(config, snapshotExtractionConfig())) {
                std::lock_guard<std::mutex> lock(runMutex_);
                if (!lease->ownerState->closed.load(std::memory_order_acquire))
                    extractor_ = std::move(extractor);
            }
            return Result<std::vector<float>>::success(std::move(f0));
        } catch (const FCPEExtractor::RetryCancelled&) {
            AppLogger::warn("[F0InferenceService] F0 run cancelled before CPU retry");
            return Result<std::vector<float>>::failure(
                ErrorCode::OperationCancelled, "F0 run terminated before CPU retry");
        } catch (const Ort::Exception& e) {
            // 仅 ONNX 标准的 SetTerminate() 消息映射为取消，其它异常保留原始诊断。
            constexpr char kTerminateMessage[] = "Exiting due to terminate flag being set to true.";
            if (std::string(e.what()).find(kTerminateMessage) != std::string::npos) {
                AppLogger::warn("[F0InferenceService] F0 run terminated via RunOptions");
                return Result<std::vector<float>>::failure(
                    ErrorCode::OperationCancelled, "F0 run terminated: " + std::string(e.what()));
            }
            AppLogger::error("[F0InferenceService] ORT exception during F0 extraction: "
                + juce::String(e.what()));
            return Result<std::vector<float>>::failure(
                ErrorCode::ModelInferenceFailed, "F0 inference ORT exception: " + std::string(e.what()));
        } catch (const std::exception& e) {
            AppLogger::error("[F0InferenceService] Exception during F0 extraction: "
                + juce::String(e.what()));
            return Result<std::vector<float>>::failure(
                ErrorCode::ModelInferenceFailed, "F0 inference threw std::exception: " + std::string(e.what()));
        } catch (...) {
            AppLogger::error("[F0InferenceService] Exception during F0 extraction: unknown exception");
            return Result<std::vector<float>>::failure(
                ErrorCode::ModelInferenceFailed, "F0 inference threw an unknown exception");
        }
    }

    void terminateActiveRun(const std::shared_ptr<F0RunOwnerState>& ownerState) {
        // 持久关闭：state->closed 一旦置位永不恢复。与 lease 取消、SetTerminate
        // 全部在同一状态锁下：晚到的 extractF0 入场检查（同锁）必能看到 closed。
        std::lock_guard<std::mutex> lk(runMutex_);
        ownerState->closed.store(true, std::memory_order_release);
        for (auto& lease : pendingLeases_)
            if (lease->ownerState == ownerState)
                lease->cancelled = true;
        if (activeLease_ && activeLease_->ownerState == ownerState)
            runOptions_.SetTerminate();
        runCv_.notify_all();
    }

    // setF0Model() 只更新所选模型（检查文件存在），不创建 session。
    // 正在进行的 extractF0() 调用继续使用已快照的旧配置，
    // 下一次调用使用新模型；不同时存在新旧 session。
    bool setF0Model(F0ModelType type, std::string* errorMessage) {
        std::lock_guard<std::mutex> lock(extractorMutex_);

        if (type == currentModelType_)
            return true;

        if (!ModelFactory::isModelAvailable(type, modelDir_)) {
            if (errorMessage != nullptr)
                *errorMessage = "F0 model file not found: " + ModelFactory::getModelPath(type, modelDir_);
            AppLogger::error("[F0InferenceService] F0 model not available: "
                + juce::String(ModelFactory::getModelPath(type, modelDir_)));
            return false;
        }

        currentModelType_ = type;
        ++selectionRevision_;
        AppLogger::info("[F0InferenceService] Selected model: FCPE (session will be created on next extraction)");
        return true;
    }

    int getF0HopSize() const {
        std::lock_guard<std::mutex> lock(extractorMutex_);
        return f0HopSize_;
    }

    int getF0SampleRate() const {
        std::lock_guard<std::mutex> lock(extractorMutex_);
        return f0SampleRate_;
    }

private:
    struct RunLease {
        std::shared_ptr<F0RunOwnerState> ownerState;
        bool cancelled{false};
    };

    std::shared_ptr<Ort::Env> env_;
    std::shared_ptr<ResamplingManager> resamplingManager_;
    bool cpuFallbackSticky_{false};
    F0ModelType currentModelType_{F0ModelType::FCPE};
    std::string modelDir_;
    mutable std::mutex extractorMutex_;   // guards config fields (no session)
    std::atomic<bool> initialized_{false};
    uint64_t selectionRevision_{0};
    int f0HopSize_{160};
    int f0SampleRate_{16000};

    // 仅活跃 lease 可以取用、替换或归还 extractor。配置锁不保护会话寿命。
    std::unique_ptr<IF0Extractor> extractor_;
    F0ExtractionConfigSnapshot extractorConfig_;
    F0ModelVersion extractorModel_;

    static bool sameConfig(const F0ExtractionConfigSnapshot& a, const F0ExtractionConfigSnapshot& b) {
        return a.modelType == b.modelType && a.modelDirectory == b.modelDirectory
            && a.confidence == b.confidence && a.f0Min == b.f0Min && a.f0Max == b.f0Max
            && a.selectionRevision == b.selectionRevision
            && a.backend.backend == b.backend.backend && a.backend.dmlAdapterIndex == b.backend.dmlAdapterIndex
            && a.backend.revision == b.backend.revision && a.backend.detected == b.backend.detected;
    }

    std::mutex runMutex_;
    std::condition_variable runCv_;
    std::shared_ptr<RunLease> activeLease_;
    std::vector<std::shared_ptr<RunLease>> pendingLeases_;
    Ort::RunOptions runOptions_;
};

F0InferenceService::F0InferenceService(std::shared_ptr<Ort::Env> env)
    : pImpl_(std::make_unique<Impl>(std::move(env))) {}

F0InferenceService::~F0InferenceService() = default;

bool F0InferenceService::initialize(const std::string& modelDir,
                                    F0ModelType initialModel,
                                    std::string* errorMessage) {
    return pImpl_->initialize(modelDir, initialModel, errorMessage);
}

Result<std::vector<float>> F0InferenceService::extractF0(
    const float* audio,
    size_t length,
    int sampleRate,
    std::shared_ptr<F0RunOwnerState> ownerState)
{
    return pImpl_->extractF0(audio, length, sampleRate, std::move(ownerState));
}

F0ExtractionConfigSnapshot F0InferenceService::snapshotExtractionConfig() const
{
    return pImpl_->snapshotExtractionConfig();
}

Result<std::vector<float>> F0InferenceService::extractF0ForAnalysis(
    const float* audio,
    size_t length,
    int sampleRate,
    std::shared_ptr<F0RunOwnerState> ownerState,
    const F0ExtractionConfigSnapshot& config,
    const F0ModelVersion& model,
    int& actualHopSize,
    int& actualSampleRate,
    std::string& actualBackend)
{
    return pImpl_->extractF0(audio, length, sampleRate, std::move(ownerState),
                             &config, &model, &actualHopSize, &actualSampleRate, &actualBackend);
}

void F0InferenceService::terminateActiveRun(const std::shared_ptr<F0RunOwnerState>& ownerState) {
    pImpl_->terminateActiveRun(ownerState);
}

bool F0InferenceService::setF0Model(F0ModelType type, std::string* errorMessage) {
    return pImpl_->setF0Model(type, errorMessage);
}

int F0InferenceService::getF0HopSize() const {
    return pImpl_->getF0HopSize();
}

int F0InferenceService::getF0SampleRate() const {
    return pImpl_->getF0SampleRate();
}

} // namespace OpenTune
