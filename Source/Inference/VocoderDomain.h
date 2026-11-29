#pragma once

#include <juce_core/juce_core.h>
#include <onnxruntime_cxx_api.h>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>
#include "../Utils/Error.h"
#include "VocoderInterface.h"

namespace Ort { struct Env; }

namespace OpenTune {

class VocoderInferenceService;

/**
 * VocoderDomain — 进程级 vocoder 所有者：推理服务 + 单次 Run 的 RunOptions。
 *
 * 线程契约：initialize/shutdown/terminateRun 由 control worker 的退役序列与退出
 * 前置调用，均在持有 ProcessRenderRuntime::vocoderMutex_ 时；synthesize 只由持有
 * ProcessRenderRuntime::vocoderRunMutex_ 的线程调用。RunOptions 在 initialize 成功
 * 后创建（其构造要求 ORT API 已初始化），terminateRun 的中止标志在域被销毁前一直
 * 有效，unsetTerminate 在取执行权后清除它，使域可以继续服务后续 Run。
 */
class VocoderDomain {
public:
    VocoderDomain(std::shared_ptr<Ort::Env> env);
    ~VocoderDomain();

    bool initialize(const std::string& modelPath, std::string* errorMessage = nullptr);
    void shutdown();
    Result<std::vector<float>> synthesize(const std::vector<float>& f0,
                                          const std::vector<float>& uv,
                                          const float* conditioning,
                                          size_t conditioningSize);
    void terminateRun();
    // 清除 terminateRun 置的中止标志：调用方必须已取得执行权，确保没有在途 Run。
    void unsetTerminate();
    int getConditioningBins() const;
    VocoderConditioningType getConditioningType() const;
    float getFMax() const;
    MelFilterbankSpec getMelFilterbankSpec() const;
    float getMelLogEps() const;
    bool needsHighFrequencyOriginal() const;

private:
    std::unique_ptr<VocoderInferenceService> inferenceService_;
    std::unique_ptr<Ort::RunOptions> runOptions_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(VocoderDomain)
};

} // namespace OpenTune
