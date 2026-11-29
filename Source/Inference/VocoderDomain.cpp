#include "VocoderDomain.h"
#include "VocoderInferenceService.h"
#include "../Utils/AppLogger.h"

namespace OpenTune {

VocoderDomain::VocoderDomain(std::shared_ptr<Ort::Env> env)
    : inferenceService_(std::make_unique<VocoderInferenceService>(std::move(env))) {}

VocoderDomain::~VocoderDomain() {
    shutdown();
}

bool VocoderDomain::initialize(const std::string& modelPath, std::string* errorMessage) {
    if (!inferenceService_->initialize(modelPath, errorMessage)) {
        AppLogger::error("[VocoderDomain] Failed to initialize inference service");
        return false;
    }

    // 模型加载已建立 ORT API：RunOptions 只属于初始化成功的域。
    runOptions_ = std::make_unique<Ort::RunOptions>();

    AppLogger::info("[VocoderDomain] Initialized successfully");
    return true;
}

void VocoderDomain::shutdown() {
    // 单一 shutdown 路径：推理服务释放 Session，域对象随 control worker 的销毁
    // 序列消失。
    runOptions_.reset();
    if (inferenceService_) {
        inferenceService_->shutdown();
    }
}

Result<std::vector<float>> VocoderDomain::synthesize(const std::vector<float>& f0,
                                                    const std::vector<float>& uv,
                                                    const float* conditioning,
                                                    size_t conditioningSize) {
    return inferenceService_->synthesize(f0, uv, conditioning, conditioningSize, *runOptions_);
}

void VocoderDomain::terminateRun() {
    // 只置终止标志，不等待在途 Run；域被销毁前该标志一直有效。
    if (runOptions_) {
        runOptions_->SetTerminate();
    }
}

void VocoderDomain::unsetTerminate() {
    // 调用方已取得执行权：此处没有在途 Run，清除中止使域恢复可用。
    if (runOptions_) {
        runOptions_->UnsetTerminate();
    }
}

int VocoderDomain::getConditioningBins() const {
    return inferenceService_ ? inferenceService_->getConditioningBins() : 0;
}

VocoderConditioningType VocoderDomain::getConditioningType() const {
    return inferenceService_ ? inferenceService_->getConditioningType()
                             : VocoderConditioningType::LogMel;
}

float VocoderDomain::getFMax() const {
    return inferenceService_ ? inferenceService_->getFMax() : 16000.0f;
}

MelFilterbankSpec VocoderDomain::getMelFilterbankSpec() const {
    return inferenceService_ ? inferenceService_->getMelFilterbankSpec() : MelFilterbankSpec{};
}

float VocoderDomain::getMelLogEps() const {
    return inferenceService_ ? inferenceService_->getMelLogEps() : 1.0e-5f;
}

bool VocoderDomain::needsHighFrequencyOriginal() const {
    return inferenceService_ && inferenceService_->needsHighFrequencyOriginal();
}

} // namespace OpenTune
