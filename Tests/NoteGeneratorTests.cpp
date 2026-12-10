#include "Utils/NoteGenerator.h"
#include "Utils/PitchCurve.h"
#include "Utils/TimeCoordinate.h"

#include <cstdio>

namespace {
using namespace OpenTune;

int g_failures = 0;
constexpr double kOrigin = -0.003725;
constexpr int kHop = 160;
constexpr double kSampleRate = 16000.0;

void expect(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

std::vector<Note> generate(double origin, float minimumMs, float tailMs, int voicedFrame = 5)
{
    std::vector<float> f0(16, 0.0f);
    f0[static_cast<size_t>(voicedFrame)] = 200.0f;
    const int frames = static_cast<int>(f0.size());
    const PitchCurveSnapshot curve(f0, std::vector<float>(f0.size(), 0.0f), {},
                                   kHop, kSampleRate, 0, {}, origin);
    NoteGeneratorParams params;
    params.policy.minDurationMs = minimumMs;
    params.policy.tailExtendMs = tailMs;
    params.policy.gapBridgeMs = 0;
    return NoteGenerator::generate(curve, 0, frames, params);
}

double endpoint(int frame, double origin)
{
    return TimeCoordinate::framesToSeconds(frame, kHop, kSampleRate, origin);
}
} // namespace

int main()
{
    const auto boundary = generate(kOrigin, 10, 0);
    expect(boundary.size() == 1, "one frame meets the 10 ms threshold");
    if (boundary.size() == 1) {
        const auto& note = boundary.front();
        expect(note.startTime == endpoint(5, kOrigin), "start carries frame 5 origin phase");
        expect(note.endTime == endpoint(6, kOrigin), "end carries frame 6 origin phase");
        expect(note.endTime - note.startTime < 0.01, "endpoint subtraction falls below 10 ms");
    }

    expect(generate(kOrigin, 20, 0).empty(), "one frame falls below the 20 ms threshold");

    const auto extended = generate(kOrigin, 25, 15);
    expect(extended.size() == 1, "one frame plus a 15 ms tail meets the 25 ms threshold");
    if (extended.size() == 1)
        expect(extended.front().endTime == endpoint(6, kOrigin) + 0.015, "end includes the tail");

    // 起点帧 7 下旧判据算得 (end + 15 ms) − start = 0.024999999999999994 < 0.025，
    // 一帧加尾延的临界音符被丢掉；按 1 × 10 ms + 15 ms 判定则恰好命中阈值。
    const auto tailBoundary = generate(kOrigin, 25, 15, 7);
    expect(tailBoundary.size() == 1, "tail boundary keeps the critical note");
    if (tailBoundary.size() == 1)
        expect(tailBoundary.front().endTime == endpoint(8, kOrigin) + 0.015,
               "tail boundary end carries frame 8 origin phase plus the tail");

    const auto baseline = generate(0, 10, 0);
    expect(baseline.size() == 1, "one frame meets the threshold at zero origin");
    if (baseline.size() == 1) {
        expect(baseline.front().startTime == endpoint(5, 0), "zero-origin start equals frame 5");
        expect(baseline.front().endTime == endpoint(6, 0), "zero-origin end equals frame 6");
    }

    std::printf("NoteGeneratorTests: %d failures\n", g_failures);
    return g_failures;
}
