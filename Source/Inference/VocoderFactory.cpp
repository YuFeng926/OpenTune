#include "VocoderFactory.h"
#include "PCNSFHifiGANVocoder.h"
#include "OnnxRuntimeProviderCompat.h"
#ifdef _WIN32
#include "DmlVocoder.h"
#endif
#include "../Utils/AccelerationDetector.h"
#include "../Utils/AppLogger.h"
#include <exception>
#include <string>
#include <utility>

namespace OpenTune {

VocoderCreationResult VocoderFactory::create(
    const std::string& modelPath,
    Ort::Env& env)
{
    std::string backendFallbackError;
#ifdef _WIN32
    const auto backendSelection = AccelerationDetector::getInstance().getSelection();

    if (backendSelection.backend == AccelerationDetector::AccelBackend::DirectML) {
        const int adapterIndex = backendSelection.dmlAdapterIndex;

        AppLogger::info("[VocoderFactory] DML backend selected by GPU detector");
        AppLogger::info("[VocoderFactory]   adapterIndex=" + juce::String(adapterIndex));

        AppLogger::info("[VocoderFactory] Creating DML vocoder...");

        try {
            auto vocoder = std::make_unique<DmlVocoder>(modelPath, env, adapterIndex);

            AppLogger::info("[VocoderFactory] DML vocoder created successfully");

            const float fmax = vocoder->getFMax();
            const float nyquist = static_cast<float>(vocoder->getSampleRate()) * 0.5f;
            if (fmax > nyquist) {
                return VocoderCreationResult::failure(
                    "Vocoder config violates Nyquist: fmax=" + std::to_string(fmax)
                    + " > Nyquist=" + std::to_string(nyquist)
                    + " (sampleRate=" + std::to_string(vocoder->getSampleRate()) + ")");
            }
            AppLogger::info("[VocoderFactory] Vocoder config OK: fmax=" + juce::String(fmax)
                + ", sampleRate=" + juce::String(vocoder->getSampleRate())
                + " (Nyquist=" + juce::String(nyquist) + ")");

            return VocoderCreationResult::success(std::move(vocoder), VocoderBackend::DML);

        } catch (const std::exception& e) {
            backendFallbackError = "DirectML initialization failed: " + std::string(e.what());
            AppLogger::error("[VocoderFactory] DML vocoder creation FAILED: "
                + juce::String(e.what()));
            AppLogger::warn("[VocoderFactory] GPU DML initialization failed, switching to CPU vocoder");
            AccelerationDetector::getInstance().overrideBackend(AccelerationDetector::AccelBackend::CPU);
        }
    }
#endif
    
    try {
        Ort::SessionOptions sessionOptions;

        sessionOptions.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        sessionOptions.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        VocoderBackend selectedBackend = VocoderBackend::CPU;

#if defined(__APPLE__)
        // macOS 12 deliberately uses the NeuralNetwork Core ML format. Newer
        // systems use MLProgram with all available compute units.
        if (AccelerationDetector::getInstance().getSelection().backend
                == AccelerationDetector::AccelBackend::CoreML) {
            try {
                appendCoreMlExecutionProvider(sessionOptions);
                selectedBackend = VocoderBackend::CoreML;
                AppLogger::info("[VocoderFactory] Vocoder session: CoreML EP added ("
                    + juce::String(coreMlProviderDescription()) + ", computeUnits=ALL)");
            } catch (const std::exception& e) {
                backendFallbackError = "CoreML execution provider initialization failed: "
                    + std::string(e.what());
                AppLogger::warn(juce::String("[VocoderFactory] Failed to add CoreML EP for vocoder: ") + e.what());
                AppLogger::info("[VocoderFactory] Vocoder session: falling back to CPU");
                AccelerationDetector::getInstance().overrideBackend(AccelerationDetector::AccelBackend::CPU);
            }
        }
#endif

        if (selectedBackend == VocoderBackend::CPU) {
            AppLogger::info("[VocoderFactory] Creating CPU vocoder...");
        } else {
            AppLogger::info("[VocoderFactory] Creating CoreML vocoder...");
        }

        auto createSession = [&env, &modelPath](Ort::SessionOptions& options) {
#ifdef _WIN32
            juce::String jucePath(modelPath);
            auto wPath = jucePath.toWideCharPointer();
            return std::make_unique<Ort::Session>(env, wPath, options);
#else
            return std::make_unique<Ort::Session>(env, modelPath.c_str(), options);
#endif
        };

        std::unique_ptr<Ort::Session> session;
        try {
            session = createSession(sessionOptions);
        } catch (const std::exception& e) {
            if (selectedBackend != VocoderBackend::CoreML)
                throw;

            backendFallbackError = "CoreML session creation failed: " + std::string(e.what());
            AppLogger::warn(juce::String("[VocoderFactory] CoreML session creation failed: ") + e.what());
            AppLogger::info("[VocoderFactory] Retrying vocoder with CPU");
            AccelerationDetector::getInstance().overrideBackend(AccelerationDetector::AccelBackend::CPU);

            Ort::SessionOptions cpuOptions;
            cpuOptions.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
            cpuOptions.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            session = createSession(cpuOptions);
            selectedBackend = VocoderBackend::CPU;
        }
        
        auto vocoder = std::make_unique<PCNSFHifiGANVocoder>(std::move(session));

        const juce::String backendStr = (selectedBackend == VocoderBackend::CoreML) ? "CoreML" : "CPU";
        AppLogger::info("[VocoderFactory] " + backendStr + " vocoder created successfully");

        const float fmax = vocoder->getFMax();
        const float nyquist = static_cast<float>(vocoder->getSampleRate()) * 0.5f;
        if (fmax > nyquist) {
            return VocoderCreationResult::failure(
                "Vocoder config violates Nyquist: fmax=" + std::to_string(fmax)
                + " > Nyquist=" + std::to_string(nyquist)
                + " (sampleRate=" + std::to_string(vocoder->getSampleRate()) + ")");
        }
        AppLogger::info("[VocoderFactory] Vocoder config OK: fmax=" + juce::String(fmax)
            + ", sampleRate=" + juce::String(vocoder->getSampleRate())
            + " (Nyquist=" + juce::String(nyquist) + ")");

        return VocoderCreationResult::success(std::move(vocoder), selectedBackend);
        
    } catch (const std::exception& e) {
        const auto prefix = backendFallbackError.empty()
            ? std::string{}
            : backendFallbackError + "; ";
        return VocoderCreationResult::failure(
            prefix + "Vocoder creation failed: " + std::string(e.what()));
    }
}

} // namespace OpenTune
