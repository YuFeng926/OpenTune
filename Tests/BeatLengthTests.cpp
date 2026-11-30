// Tests/BeatLengthTests.cpp
//
// 拍长公式提取的逐位等价测试（docs/播放头走带精简计划.md 波次 6）。
// beatSecondsFor() 必须与提取前三处站点的表达式严格相等，且不改 Snap 步距、
// secondsToSamples 与像素取整链路。

#include "../Source/Utils/TimeCoordinate.h"

#include <cmath>
#include <cstdio>

namespace {

int gFailures = 0;

void expectExact(double expected, double actual, const char* label,
                 double bpm, int denominator)
{
    if (expected == actual)
        return;
    ++gFailures;
    std::fprintf(stderr,
                 "FAIL %s bpm=%.17g denom=%d expected=%.17g actual=%.17g\n",
                 label, bpm, denominator, expected, actual);
}

void expectTrue(bool condition, const char* label, double bpm, int denominator)
{
    if (condition)
        return;
    ++gFailures;
    std::fprintf(stderr, "FAIL %s bpm=%.17g denom=%d\n", label, bpm, denominator);
}

} // namespace

int main()
{
    using OpenTune::TimeCoordinate::beatSecondsFor;

    // 1. 典型拍长（严格相等，无容差）。
    expectExact(0.5, beatSecondsFor(120.0, 4), "120/4", 120.0, 4);
    expectExact(0.25, beatSecondsFor(120.0, 8), "120/8", 120.0, 8);
    expectExact(1.0, beatSecondsFor(60.0, 4), "60/4", 60.0, 4);
    expectExact(60.0 / 90.0 * 4.0 / 4.0, beatSecondsFor(90.0, 4), "90/4", 90.0, 4);

    // 2. 与提取前表达式逐位等价：网格线/标尺用 static_cast<double> 分母，
    //    走带数字显示用 int 分母隐式转换；两者运算顺序相同。
    constexpr double kBpms[] = { 1.0, 33.3, 60.0, 89.7, 120.0, 174.99, 999.0 };
    constexpr int kDenominators[] = { 1, 2, 4, 8, 16, 32, 64 };

    for (const double bpm : kBpms)
    {
        const double quarterSeconds = 60.0 / bpm;
        for (const int denominator : kDenominators)
        {
            const double extracted = beatSecondsFor(bpm, denominator);
            const double timelineSite =
                quarterSeconds * 4.0 / static_cast<double>(denominator);
            const double transportSite = quarterSeconds * 4.0 / denominator;
            expectExact(timelineSite, extracted, "timeline-site", bpm, denominator);
            expectExact(transportSite, extracted, "transport-site", bpm, denominator);
        }
    }

    // 3. 拍长 → 像素：pps=100 时每拍 50 像素，固定链路未发生取整变化。
    expectExact(50.0, beatSecondsFor(120.0, 4) * 100.0, "pps-100", 120.0, 4);

    // 4. 无零值守卫的既有行为：bpm 或分母为 0 时得正无穷。
    expectTrue(std::isinf(beatSecondsFor(0.0, 4)), "bpm-zero", 0.0, 4);
    expectTrue(std::isinf(beatSecondsFor(120.0, 0)), "denominator-zero", 120.0, 0);

    if (gFailures != 0)
    {
        std::fprintf(stderr, "%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("BeatLengthTests OK\n");
    return 0;
}
