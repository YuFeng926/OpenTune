#include "VocoderInferenceService.h"
#include "VocoderFactory.h"
#include "../Utils/AppLogger.h"
#include <onnxruntime_cxx_api.h>

namespace OpenTune {

Error VocoderInferenceService::mapInferenceException(const std::string& message)
{
    // ORT reports RunOptions::SetTerminate() with this status message.
    constexpr char terminationMessage[] = "Exiting due to terminate flag being set to true.";
    const auto code = message.find(terminationMessage) != std::string::npos
        ? ErrorCode::OperationCancelled
        : ErrorCode::ModelInferenceFailed;
    return Error{code, message};
}

class VocoderInferenceService::Impl {
public:
    Impl(std::shared_ptr<Ort::Env> env) : env_(std::move(env)) {}
    ~Impl() = default;

    bool initialize(const std::string& modelPath, std::string* errorMessage) {
        try {
            auto result = VocoderFactory::create(modelPath, *env_);

            if (!result.success()) {
                if (errorMessage != nullptr)
                    *errorMessage = result.errorMessage;
                AppLogger::error("[VocoderInferenceService] Failed to load vocoder: "
                    + juce::String(result.errorMessage));
                return false;
            }

            currentVocoder_ = std::move(result.vocoder);
            currentBackend_ = result.backend;
            initialized_.store(true, std::memory_order_release);

            const char* backendName = "CPU";
            if (currentBackend_ == VocoderBackend::DML) backendName = "DML";
            else if (currentBackend_ == VocoderBackend::CoreML) backendName = "CoreML";
            AppLogger::info("[VocoderInferenceService] Initialized with vocoder ("
                + juce::String(backendName) + ")");
            return true;

        } catch (const std::exception& e) {
            if (errorMessage != nullptr)
                *errorMessage = "Vocoder initialization threw std::exception: " + std::string(e.what());
            AppLogger::error("[VocoderInferenceService] Initialization error: " + juce::String(e.what()));
            return false;
        } catch (...) {
            if (errorMessage != nullptr)
                *errorMessage = "Vocoder initialization threw an unknown exception";
            AppLogger::error("[VocoderInferenceService] Initialization error: unknown exception");
            return false;
        }
    }

    void shutdown() {
        initialized_.store(false, std::memory_order_release);
        currentVocoder_.reset();
    }

    Result<std::vector<float>> synthesize(
        const std::vector<float>& f0,
        const std::vector<float>& uv,
        const float* conditioning,
        size_t conditioningSize,
        Ort::RunOptions& runOptions)
    {
        if (!initialized_.load(std::memory_order_acquire)) {
            return Result<std::vector<float>>::failure(
                ErrorCode::NotInitialized, "VocoderInferenceService not initialized");
        }

        try {
            auto audio = currentVocoder_->synthesize(f0, uv, conditioning, conditioningSize, runOptions);
            return Result<std::vector<float>>::success(audio);
        } catch (const std::exception& e) {
            return Result<std::vector<float>>::failure(
                VocoderInferenceService::mapInferenceException(e.what()));
        }
    }

    int getConditioningBins() const {
        return currentVocoder_ ? currentVocoder_->getConditioningBins() : 128;
    }

    VocoderConditioningType getConditioningType() const {
        return currentVocoder_ ? currentVocoder_->getConditioningType()
                               : VocoderConditioningType::LogMel;
    }

    float getFMax() const {
        return currentVocoder_ ? currentVocoder_->getFMax() : 16000.0f;
    }

    MelFilterbankSpec getMelFilterbankSpec() const {
        return currentVocoder_ ? currentVocoder_->getMelFilterbankSpec() : MelFilterbankSpec{};
    }

    float getMelLogEps() const {
        return currentVocoder_ ? currentVocoder_->getMelLogEps() : 1.0e-5f;
    }

    bool needsHighFrequencyOriginal() const {
        return currentVocoder_ && currentVocoder_->needsHighFrequencyOriginal();
    }

private:
    std::shared_ptr<Ort::Env> env_;
    std::unique_ptr<VocoderInterface> currentVocoder_;
    VocoderBackend currentBackend_ = VocoderBackend::CPU;
    std::atomic<bool> initialized_{false};
};

VocoderInferenceService::VocoderInferenceService(std::shared_ptr<Ort::Env> env)
    : pImpl_(std::make_unique<Impl>(std::move(env))) {}

VocoderInferenceService::~VocoderInferenceService() = default;

bool VocoderInferenceService::initialize(const std::string& modelPath, std::string* errorMessage) {
    return pImpl_->initialize(modelPath, errorMessage);
}

void VocoderInferenceService::shutdown() {
    pImpl_->shutdown();
}

Result<std::vector<float>> VocoderInferenceService::synthesize(
    const std::vector<float>& f0,
    const std::vector<float>& uv,
    const float* conditioning,
    size_t conditioningSize,
    Ort::RunOptions& runOptions)
{
    return pImpl_->synthesize(f0, uv, conditioning, conditioningSize, runOptions);
}

int VocoderInferenceService::getConditioningBins() const {
    return pImpl_->getConditioningBins();
}

VocoderConditioningType VocoderInferenceService::getConditioningType() const {
    return pImpl_->getConditioningType();
}

float VocoderInferenceService::getFMax() const {
    return pImpl_->getFMax();
}

MelFilterbankSpec VocoderInferenceService::getMelFilterbankSpec() const {
    return pImpl_->getMelFilterbankSpec();
}

float VocoderInferenceService::getMelLogEps() const {
    return pImpl_->getMelLogEps();
}

bool VocoderInferenceService::needsHighFrequencyOriginal() const {
    return pImpl_->needsHighFrequencyOriginal();
}

} // namespace OpenTune
