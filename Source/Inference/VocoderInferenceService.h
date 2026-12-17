#pragma once

#include <juce_core/juce_core.h>
#include <memory>
#include <string>
#include <vector>
#include "VocoderInterface.h"
#include "../Utils/Error.h"

namespace Ort { struct Env; }

namespace OpenTune {

/** Owns the vocoder Session and its RunOptions. initialize must not race with
 *  synthesize. ProcessRenderRuntime creates the service outside its locks and
 *  publishes only initialized services. terminateRun is called under
 *  vocoderMutex_ and only sets the termination flag without waiting for Run.
 *  synthesize requires vocoderRunMutex_; unsetTerminate also requires
 *  vocoderMutex_ and clears the flag after execution ownership is acquired.
 *  RunOptions is created after model loading succeeds and is released before
 *  the Session, which is released before Env. */
class VocoderInferenceService {
public:
    VocoderInferenceService(std::shared_ptr<Ort::Env> env);
    ~VocoderInferenceService();

    bool initialize(const std::string& modelPath, std::string* errorMessage = nullptr);

    Result<std::vector<float>> synthesize(
        const std::vector<float>& f0,
        const std::vector<float>& uv,
        const float* conditioning,
        size_t conditioningSize);
    void terminateRun();
    void unsetTerminate();

    static Error mapInferenceException(const std::string& message);

    int getConditioningBins() const;
    VocoderConditioningType getConditioningType() const;
    float getFMax() const;

private:
    class Impl;
    std::unique_ptr<Impl> pImpl_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(VocoderInferenceService)
};

} // namespace OpenTune
