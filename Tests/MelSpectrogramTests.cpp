#include "DSP/MelSpectrogram.h"

#include <cmath>
#include <vector>

#include "TestAssert.h"

namespace {

std::vector<float> makeAudio()
{
    constexpr int sampleRate = 44100;
    constexpr int sampleCount = 4096;
    std::vector<float> audio(sampleCount);
    for (int i = 0; i < sampleCount; ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(sampleRate);
        audio[static_cast<size_t>(i)] =
            0.4f * std::sin(2.0f * 3.14159265358979323846f * 350.0f * t)
            + 0.2f * std::sin(2.0f * 3.14159265358979323846f * 10000.0f * t);
    }
    return audio;
}

void testStandardFilterbank()
{
    const OpenTune::MelSpectrogramConfig config;
    OpenTune::MelSpectrogramProcessor processor;
    const auto configured = processor.configure(config);
    check(configured.ok(), "standard mel filterbank should configure");

    const auto audio = makeAudio();
    const auto result = processor.compute(audio.data(), static_cast<int>(audio.size()), 8);
    check(result.ok(), "standard mel filterbank should compute");
    if (!result.ok())
        return;

    const auto& values = result.value();
    check(values.size() == 128u * 8u, "default mel shape should be 128 x frames");
    for (const auto value : values)
        check(std::isfinite(value), "standard mel output should be finite");
}

void testSilentLogFloor()
{
    const std::vector<float> silence(4096);
    const auto result = OpenTune::computeLogMelSpectrogram(silence.data(), 4096, 8, {});
    check(result.ok(), "silent mel should compute");
    if (result.ok())
        for (float value : result.value())
            check(std::abs(value - std::log(1.0e-5f)) < 1.0e-5f, "silent mel log floor");
}

} // namespace

int main()
{
    testStandardFilterbank();
    testSilentLogFloor();
    return failures == 0 ? 0 : 1;
}
