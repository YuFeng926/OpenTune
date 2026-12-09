#include "Audio/NotePitchAudition.h"

#include <array>
#include <cmath>
#include <cstdio>

namespace {
int g_failures = 0;
constexpr double kSampleRate = 16000.0;

void expect(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

juce::AudioBuffer<float> makeSineSource(int numSamples)
{
    juce::AudioBuffer<float> buffer(1, numSamples);
    for (int i = 0; i < numSamples; ++i) {
        const double phase = juce::MathConstants<double>::twoPi * 200.0 * i / kSampleRate;
        buffer.setSample(0, i, static_cast<float>(0.3 * std::sin(phase)));
    }
    return buffer;
}

OpenTune::NotePitchPreview render(const juce::AudioBuffer<float>& source, double origin,
                                  int voicedFrame, double start, double end,
                                  int hop = 160, double f0SampleRate = kSampleRate)
{
    std::array<float, 64> f0{};
    f0[voicedFrame] = 200.0f;
    return OpenTune::renderNotePitchPreview(source, kSampleRate, start, end, 300.0f,
                                            kSampleRate, f0.data(), static_cast<int>(f0.size()),
                                            hop, f0SampleRate, origin);
}
} // namespace

int main()
{
    auto source = makeSineSource(8000);

    // A positive origin shifts frames later. Zero-origin lookup skips frame 9,
    // the most recent frame at the requested start.
    const auto positive = render(source, 0.0049, 9, 0.10, 0.14);
    expect(!positive.mono.empty(), "positive origin includes boundary frame 9");
    expect(positive.sampleRate == kSampleRate, "positive-origin preview is at 16000 Hz");

    // A negative origin shifts frames earlier. Zero-origin lookup includes an
    // extra frame before the start and mistakes its voicing for in-range F0.
    expect(render(source, -0.0049, 10, 0.106, 0.14).mono.empty(),
           "negative origin excludes out-of-range frame 10");

    expect(!render(source, 0.0049, 14, 0.10, 0.135).mono.empty(),
           "extended preview includes frame 14");
    expect(!render(source, 0, 10, 0.10, 0.14).mono.empty(),
           "zero origin includes frame 10 at the start");
    expect(render(source, 0, 10, 0.10, 0.14, 0).mono.empty(), "zero F0 hop returns empty");
    expect(render(source, 0, 10, 0.10, 0.14, 160, 0).mono.empty(), "zero F0 rate returns empty");

    // End the source at 0.135 s so the minimum preview length cannot extend
    // the shift window. Frame 14 is covered only by the extra end frame.
    source.setSize(1, 2160, true);
    expect(!render(source, 0.0049, 14, 0.10, 0.135).mono.empty(),
           "source-clamped preview includes the extra end frame 14");

    // The F0 track spans [0, 64 × 10 ms) = 0.64 s. A start at the track end
    // has no covering frame; the last frame must not stand in for it.
    const auto longSource = makeSineSource(16000);
    expect(render(longSource, 0, 63, 0.64, 0.70).mono.empty(),
           "start past the F0 track end has no covering frame");

    std::printf("NotePitchAuditionTests: %d failures\n", g_failures);
    return g_failures;
}
