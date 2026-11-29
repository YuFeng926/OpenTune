#pragma once

#include <juce_core/juce_core.h>
#include <memory>
#include <string>
#include <vector>
#include "VocoderInterface.h"
#include "../Utils/Error.h"

namespace Ort { struct Env; struct RunOptions; }

namespace OpenTune {

/** Thread-safety: synthesize() is only called by the thread holding
 *  ProcessRenderRuntime::vocoderRunMutex_. initialize/shutdown must not race
 *  with synthesize. */
class VocoderInferenceService {
public:
    VocoderInferenceService(std::shared_ptr<Ort::Env> env);
    ~VocoderInferenceService();

    bool initialize(const std::string& modelPath, std::string* errorMessage = nullptr);
    void shutdown();

    Result<std::vector<float>> synthesize(
        const std::vector<float>& f0,
        const std::vector<float>& uv,
        const float* conditioning,
        size_t conditioningSize,
        Ort::RunOptions& runOptions);

    static Error mapInferenceException(const std::string& message);

    int getConditioningBins() const;
    VocoderConditioningType getConditioningType() const;
    float getFMax() const;
    MelFilterbankSpec getMelFilterbankSpec() const;
    float getMelLogEps() const;
    bool needsHighFrequencyOriginal() const;

private:
    class Impl;
    std::unique_ptr<Impl> pImpl_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(VocoderInferenceService)
};

} // namespace OpenTune
