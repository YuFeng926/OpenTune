#include "TestAssert.h"
#include "Utils/SilentGapDetector.h"

#include <juce_dsp/juce_dsp.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

using namespace OpenTune;

constexpr double canonicalRate = TimeCoordinate::kRenderSampleRate;
const auto windowSize = std::max<int64_t>(1, TimeCoordinate::secondsToSamples(0.002, canonicalRate));
const auto minGapSamples = TimeCoordinate::secondsToSamples(
    TimeCoordinate::millisecondsToSeconds(50.0), canonicalRate);

// 保留原来的全源分步实现作为对照，验证流式扫描没有改变窗口边界处的计算结果。
std::vector<SilentGap> referenceGaps(const juce::AudioBuffer<float>& audio)
{
    std::vector<SilentGap> result;
    const int samples = audio.getNumSamples();
    const int channels = audio.getNumChannels();
    if (samples <= 0 || channels <= 0)
        return result;

    std::vector<float> high(static_cast<size_t>(samples), 0.0f);
    const float invChannels = 1.0f / static_cast<float>(channels);
    for (int ch = 0; ch < channels; ++ch)
    {
        const float* input = audio.getReadPointer(ch);
        for (int i = 0; i < samples; ++i)
            high[static_cast<size_t>(i)] += input[i] * invChannels;
    }

    const auto filterBlock = [samples](std::vector<float>& data, const auto& coeffs) {
        auto* channel = data.data();
        juce::dsp::AudioBlock<float> block(&channel, 1, static_cast<size_t>(samples));
        juce::dsp::ProcessContextReplacing<float> context(block);
        for (const auto& c : coeffs)
        {
            juce::dsp::IIR::Filter<float> filter;
            filter.coefficients = c;
            filter.reset();
            filter.process(context);
        }
    };
    filterBlock(high, juce::dsp::FilterDesign<float>::designIIRHighpassHighOrderButterworthMethod(
                         60.0f, canonicalRate, 4));
    auto low = high;
    filterBlock(low, juce::dsp::FilterDesign<float>::designIIRLowpassHighOrderButterworthMethod(
                        2000.0f, canonicalRate, 4));

    std::vector<float> highSq(high.size()), lowSq(low.size());
    juce::FloatVectorOperations::multiply(highSq.data(), high.data(), high.data(), samples);
    juce::FloatVectorOperations::multiply(lowSq.data(), low.data(), low.data(), samples);
    std::vector<double> prefixHigh(high.size() + 1), prefixLow(low.size() + 1);
    for (size_t i = 0; i < high.size(); ++i)
    {
        prefixHigh[i + 1] = prefixHigh[i] + static_cast<double>(highSq[i]);
        prefixLow[i + 1] = prefixLow[i] + static_cast<double>(lowSq[i]);
    }

    const auto level = [](const std::vector<double>& prefix, int64_t begin, int64_t end) {
        const auto energy = prefix[static_cast<size_t>(end)] - prefix[static_cast<size_t>(begin)];
        const auto rms = static_cast<float>(std::sqrt(energy / static_cast<double>(end - begin)));
        return rms <= 0.0f ? -100.0f : 20.0f * std::log10(rms);
    };
    int64_t gapStart = -1;
    float gapMinimum = 0.0f;
    for (int64_t pos = 0; pos < samples; pos += windowSize)
    {
        const auto end = std::min<int64_t>(pos + windowSize, samples);
        const float total = level(prefixHigh, pos, end);
        const float lowBand = level(prefixLow, pos, end);
        if (total <= -45.0f || (total <= -40.0f && lowBand < -40.0f))
        {
            gapMinimum = gapStart == -1 ? total : std::min(gapMinimum, total);
            if (gapStart == -1)
                gapStart = pos;
        }
        else if (gapStart != -1)
        {
            if (pos - gapStart >= minGapSamples)
                result.push_back({gapStart, pos, gapMinimum});
            gapStart = -1;
        }
    }
    if (gapStart != -1 && samples - gapStart >= minGapSamples)
        result.push_back({gapStart, samples, gapMinimum});
    return result;
}

std::vector<SilentGap> checkGaps(const juce::AudioBuffer<float>& audio, const char* fixture)
{
    auto actual = SilentGapDetector::detectAllGapsAdaptive(audio);
    const auto expected = referenceGaps(audio);
    if (check(actual.size() == expected.size(), fixture))
    {
        for (size_t i = 0; i < actual.size(); ++i)
        {
            check(actual[i].startSample == expected[i].startSample, fixture);
            check(actual[i].endSampleExclusive == expected[i].endSampleExclusive, fixture);
            check(std::memcmp(&actual[i].minLevel_dB, &expected[i].minLevel_dB, sizeof(float)) == 0,
                  fixture);
        }
    }
    return actual;
}

void testDetectorBoundaries()
{
    juce::AudioBuffer<float> empty;
    check(checkGaps(empty, "empty buffer").empty(), "empty input yields no gaps");
    for (const auto count : {windowSize - 1, windowSize, windowSize + 1,
                             minGapSamples - 1, minGapSamples, minGapSamples + 1})
    {
        juce::AudioBuffer<float> audio(1, static_cast<int>(count));
        audio.clear();
        const auto gaps = checkGaps(audio, "2 ms window and 50 ms EOF boundaries");
        if (count < minGapSamples)
            check(gaps.empty(), "short silence does not meet minimum duration");
        else if (check(gaps.size() == 1, "silence meets minimum duration"))
            check(gaps.front().startSample == 0 && gaps.front().endSampleExclusive == count
                      && gaps.front().minLevel_dB == -100.0f,
                  "final partial window ends exactly at EOF");
    }

    // 25 个静息窗口略短于最小时长，26 个则达到要求；两组的响声都恰好从新窗口开始。
    for (int windows : {25, 26})
    {
        const int end = static_cast<int>(windows * windowSize);
        juce::AudioBuffer<float> audio(1, end + static_cast<int>(windowSize));
        audio.clear();
        auto* pcm = audio.getWritePointer(0);
        for (int i = end; i < audio.getNumSamples(); ++i)
            pcm[i] = i % 2 == 0 ? 0.5f : -0.5f;
        const auto gaps = checkGaps(audio, "50 ms boundary before loud window");
        if (windows == 25)
            check(gaps.empty(), "25 complete windows miss the minimum duration");
        else if (check(gaps.size() == 1, "26 complete windows meet the minimum duration"))
            check(gaps.front().endSampleExclusive == end, "interior gap ends on the window edge");
    }
}

void testDetectorSignals()
{
    const int section = static_cast<int>(windowSize) * 40;
    for (const int channels : {1, 2})
    {
        juce::AudioBuffer<float> audio(channels, section * 6 + 1);
        for (int ch = 0; ch < channels; ++ch)
        {
            auto* pcm = audio.getWritePointer(ch);
            for (int i = 0; i < audio.getNumSamples(); ++i)
            {
                const int segment = i / section;
                // 交替生成响声和接近严格阈值的弱音，立体声的两路同频但相位不同。
                const float amplitude = segment % 2 == 0 ? 0.35f : 0.00793f;
                pcm[i] = amplitude * static_cast<float>(std::sin(
                    juce::MathConstants<double>::twoPi * 900.0 * i / canonicalRate + ch * 0.85));
            }
        }
        const auto gaps = checkGaps(audio, "ordered gaps from mono and phase-mixed stereo");
        check(gaps.size() == 3, "alternating levels yield three ordered gaps");
    }

    juce::AudioBuffer<float> cancelled(2, section + 3);
    auto* left = cancelled.getWritePointer(0);
    auto* right = cancelled.getWritePointer(1);
    for (int i = 0; i < cancelled.getNumSamples(); ++i)
    {
        left[i] = static_cast<float>(std::sin(i * 0.123));
        right[i] = -left[i];
    }
    const auto gaps = checkGaps(cancelled, "stereo cancellation");
    if (check(gaps.size() == 1, "phase cancellation yields full-buffer silence"))
        check(gaps.front().endSampleExclusive == cancelled.getNumSamples(), "cancellation reaches EOF");

    std::atomic_bool stop{true};
    check(SilentGapDetector::detectAllGapsAdaptive(cancelled, &stop).empty(),
          "cancelled detector discards partial gaps");

    for (const double frequency : {150.0, 8000.0})
    {
        for (const float threshold : {-45.0f, -40.0f})
        {
            for (const float side : {0.995f, 1.005f})
            {
                juce::AudioBuffer<float> audio(1, section * 3 + 7);
                auto* pcm = audio.getWritePointer(0);
                const float amplitude = std::sqrt(2.0f) * std::pow(10.0f, threshold / 20.0f) * side;
                for (int i = 0; i < audio.getNumSamples(); ++i)
                    pcm[i] = amplitude * static_cast<float>(std::sin(
                        juce::MathConstants<double>::twoPi * frequency * i / canonicalRate));
                checkGaps(audio, "threshold neighborhood at low and high frequencies");
            }
        }
    }

    juce::AudioBuffer<float> tail(1, 1000003);
    tail.clear();
    auto* pcm = tail.getWritePointer(0);
    for (int i = 0; i < section; ++i)
        pcm[i] = i % 2 == 0 ? 0.5f : -0.5f;
    const auto tailGaps = checkGaps(tail, "long silent tail with continuous filter state");
    if (check(tailGaps.size() == 1, "long silent tail yields one gap"))
        check(tailGaps.front().endSampleExclusive == tail.getNumSamples(), "long tail ends at EOF");
}

} // namespace

int main()
{
    testDetectorBoundaries();
    testDetectorSignals();
    return failures == 0 ? 0 : 1;
}
