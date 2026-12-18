#include "SilentGapDetector.h"
#include <juce_dsp/juce_dsp.h>
#include <algorithm>
#include <cmath>

namespace OpenTune {

std::vector<SilentGap> SilentGapDetector::detectAllGapsAdaptive(
    const juce::AudioBuffer<float>& audio, const std::atomic_bool* stop)
{
    const auto stopped = [stop] {
        return stop != nullptr && stop->load(std::memory_order_relaxed);
    };
    std::vector<SilentGap> result;
    const int numSamples = audio.getNumSamples();
    const int numChannels = audio.getNumChannels();
    if (numSamples <= 0 || numChannels <= 0) return result;

    const DetectionConfig cfg{};
    const double sampleRate = kInternalSampleRate;
    const int64_t minGapSamples = TimeCoordinate::secondsToSamples(TimeCoordinate::millisecondsToSeconds(cfg.minGapDurationMs), sampleRate);
    // 分析窗口大小：约 2ms，用于平滑电平检测
    const int64_t windowSize = std::max<int64_t>(1, TimeCoordinate::secondsToSamples(0.002, sampleRate));

    // 先高通，再从高通结果提取低频带；每个四阶 Butterworth 滤波器按系数顺序串联两个二阶节。
    const auto hpCoeffs = juce::dsp::FilterDesign<float>::designIIRHighpassHighOrderButterworthMethod(
        static_cast<float>(cfg.highPassCutoffHz), sampleRate, 4);
    const auto lpCoeffs = juce::dsp::FilterDesign<float>::designIIRLowpassHighOrderButterworthMethod(
        static_cast<float>(cfg.lowBandUpperHz), sampleRate, 4);
    juce::dsp::IIR::Filter<float> highPassFirst(hpCoeffs[0]), highPassSecond(hpCoeffs[1]);
    juce::dsp::IIR::Filter<float> lowPassFirst(lpCoeffs[0]), lowPassSecond(lpCoeffs[1]);
    const auto* channels = audio.getArrayOfReadPointers();
    const float invChannels = 1.0f / static_cast<float>(numChannels);

    double prefixHigh = 0.0;
    double prefixLow = 0.0;
    int64_t silenceStart = -1;
    float minLevelInGap = 0.0f;
    const auto endGap = [&](int64_t end) {
        if (end - silenceStart >= minGapSamples)
            result.push_back({silenceStart, end, minLevelInGap});
        silenceStart = -1;
    };

    for (int64_t pos = 0; pos < numSamples; pos += windowSize) {
        if (stopped())
            return {};
        const int64_t windowEnd = std::min<int64_t>(pos + windowSize, numSamples);
        const int64_t windowLen = windowEnd - pos;
        const double previousHigh = prefixHigh;
        const double previousLow = prefixLow;
        for (int64_t i = pos; i < windowEnd; ++i) {
            float mono = 0.0f;
            for (int ch = 0; ch < numChannels; ++ch)
                mono += channels[ch][i] * invChannels;

            // 逐样本滤波，避免在窗口边界把接近零的 IIR 状态归零。
            const float high = highPassSecond.processSample(highPassFirst.processSample(mono));
            const float low = lowPassSecond.processSample(lowPassFirst.processSample(high));
            const float highSq = high * high;
            const float lowSq = low * low;
            prefixHigh += static_cast<double>(highSq);
            prefixLow += static_cast<double>(lowSq);
        }

        // 沿全源累计能量，取窗口两端的累计差，保留原前缀和的运算顺序。
        const double sumHigh = prefixHigh - previousHigh;
        const double sumLow = prefixLow - previousLow;
        const float rmsHigh = static_cast<float>(std::sqrt(sumHigh / static_cast<double>(windowLen)));
        const float rmsLow = static_cast<float>(std::sqrt(sumLow / static_cast<double>(windowLen)));
        const float totalLevel_dB = linearToDb(rmsHigh);
        const float lowBandLevel_dB = linearToDb(rmsLow);
        const bool isSilent = totalLevel_dB <= cfg.strictThreshold_dB
            || (totalLevel_dB <= cfg.relaxedTotalThreshold_dB && lowBandLevel_dB < cfg.lowBandThreshold_dB);

        if (isSilent) {
            if (silenceStart < 0) {
                silenceStart = pos;
                minLevelInGap = totalLevel_dB;
            } else {
                minLevelInGap = std::min(minLevelInGap, totalLevel_dB);
            }
        } else if (silenceStart >= 0) {
            endGap(pos);
        }
        if (stopped())
            return {};
    }

    if (silenceStart >= 0)
        endGap(numSamples);
    return result;
}

} // namespace OpenTune
