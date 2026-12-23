#pragma once

#include "F0ExtractionService.h"
#include "../Content/EditableContentSnapshot.h"
#include "../Inference/F0InferenceService.h"
#include "../Utils/TimeCoordinate.h"
#include "../Utils/F0Timeline.h"

#include <cmath>
#include <vector>

namespace OpenTune {

/// Pure energy computation shared by ARA and Standalone paths.
/// Returns energy[f0.size()], voiced-gated RMS per F0 frame using ±10ms center-aligned window.
/// centerSample = round(frameIndex * hopSize / f0SampleRate * sourceSampleRate)
inline std::vector<float> computeFrameEnergy(
    const float* sourcePCM, int numSamples, int sourceSampleRate,
    const std::vector<float>& f0, int f0SampleRate, int hopSize)
{
    std::vector<float> energy(f0.size(), 0.0f);
    if (f0SampleRate <= 0 || hopSize <= 0 || sourceSampleRate <= 0 || numSamples <= 0)
        return energy;

    const int halfRmsWindowSamples = juce::jmax(
        1, static_cast<int>(TimeCoordinate::secondsToSamplesNearest(
               0.010, static_cast<double>(sourceSampleRate))));
    const int clampedF0SampleRate = juce::jmax(1, f0SampleRate);

    for (size_t i = 0; i < f0.size(); ++i) {
        if (!std::isfinite(f0[i]) || f0[i] <= 0.0f)
            continue;

        const int centerSample = juce::jlimit(
            0, numSamples - 1,
            static_cast<int>(TimeCoordinate::secondsToSamplesNearest(
                TimeCoordinate::framesToSeconds(static_cast<int>(i), hopSize,
                                                static_cast<double>(clampedF0SampleRate)),
                static_cast<double>(sourceSampleRate))));
        const int startSample = juce::jmax(0, centerSample - halfRmsWindowSamples);
        const int endSampleExclusive = juce::jmin(numSamples, centerSample + halfRmsWindowSamples);
        if (endSampleExclusive <= startSample)
            continue;

        double squareSum = 0.0;
        for (int sample = startSample; sample < endSampleExclusive; ++sample) {
            const float value = sourcePCM[sample];
            squareSum += static_cast<double>(value) * static_cast<double>(value);
        }
        const double meanSquare = squareSum / static_cast<double>(endSampleExclusive - startSample);
        energy[i] = juce::jlimit(0.0f, 1.0f, static_cast<float>(std::sqrt(meanSquare)));
    }
    return energy;
}

inline bool extractOriginalF0ForImportedClip(F0InferenceService& f0Service,
                                              const std::shared_ptr<F0RunOwnerState>& runOwnerState,
                                              const EditableContentSnapshot& snap,
                                              F0ExtractionService::Result& out,
                                              std::string& errorMessage)
{
    if (snap.audioBuffer == nullptr) {
        errorMessage = "Imported clip snapshot has no audio buffer";
        return false;
    }

    const int numSamples = snap.audioBuffer->getNumSamples();
    const int numChannels = snap.audioBuffer->getNumChannels();
    if (numSamples <= 0 || numChannels <= 0) {
        errorMessage = "Audio buffer has no usable samples or channels (samples="
            + std::to_string(numSamples) + ", channels=" + std::to_string(numChannels) + ")";
        return false;
    }

    constexpr double internalSampleRate = TimeCoordinate::kRenderSampleRate;
    out.audioDurationSeconds = TimeCoordinate::samplesToSeconds(numSamples, internalSampleRate);

    {
        int firstAudibleSample = -1;
        const float* probe = snap.audioBuffer->getReadPointer(0);
        for (int i = 0; i < numSamples; ++i) {
            if (std::abs(probe[i]) > 1.0e-4f) {
                firstAudibleSample = i;
                break;
            }
        }
        out.firstAudibleTimeSeconds = (firstAudibleSample >= 0)
            ? TimeCoordinate::samplesToSeconds(firstAudibleSample, internalSampleRate)
            : -1.0;
    }

    const float* src = snap.audioBuffer->getReadPointer(0);

    const int hopSize = f0Service.getF0HopSize();
    const int f0SampleRate = f0Service.getF0SampleRate();

    // 诊断期望帧数与 FCPE 推理共用同一离散长度规则：
    // 重采样输出长度 = sampleRateProject(N, fromSR, toSR)（ResamplingManager 同一规则），
    // 期望帧数 = 重采样样本数 / hop + 1（torchfcpe N // hop + 1）。
    const int64_t resampledSampleCount = TimeCoordinate::sampleRateProject(
        static_cast<int64_t>(numSamples), internalSampleRate, static_cast<double>(f0SampleRate));
    out.expectedInferenceFrameCount =
        inferenceFrameCountForSamples(resampledSampleCount, hopSize);

    auto extraction = f0Service.extractF0(src, static_cast<size_t>(numSamples),
                                          static_cast<int>(internalSampleRate), runOwnerState,
                                          &out.gpuInferenceFailed);
    if (!extraction.ok()) {
        errorMessage = extraction.error().fullMessage();
        return false;
    }
    if (extraction.value().empty()) {
        errorMessage = "F0 inference returned an empty result";
        return false;
    }

    out.f0 = extraction.value();
    out.energy = computeFrameEnergy(src, numSamples,
        static_cast<int>(internalSampleRate), out.f0, f0SampleRate, hopSize);

    out.hopSize = hopSize;
    out.f0SampleRate = f0SampleRate;

    {
        out.firstVoicedFrame = -1;
        out.firstVoicedTimeSeconds = -1.0;
        for (size_t i = 0; i < out.f0.size(); ++i) {
            if (std::isfinite(out.f0[i]) && out.f0[i] > 0.0f) {
                out.firstVoicedFrame = static_cast<int>(i);
                out.firstVoicedTimeSeconds = OpenTune::TimeCoordinate::framesToSeconds(
                    static_cast<int>(i), hopSize, static_cast<double>(juce::jmax(1, f0SampleRate)));
                break;
            }
        }
    }

    return true;
}

} // namespace OpenTune
