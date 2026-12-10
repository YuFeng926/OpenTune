// Tests/BeatLengthTests.cpp
//
// 拍长公式提取的逐位等价测试（docs/播放头走带精简计划.md 波次 6）。
// beatSecondsFor() 必须与提取前三处站点的表达式严格相等，且不改 Snap 步距、
// secondsToSamples 与像素取整链路。

#include "../Source/Utils/TimeCoordinate.h"
#include "../Source/Utils/PlaybackSampleGeometry.h"
#include "../Source/Utils/F0Timeline.h"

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
    using OpenTune::TimeCoordinate::barBeatFor;
    using OpenTune::TimeCoordinate::clockDigitsFor;
    using OpenTune::TimeCoordinate::MusicalGrid;
    using OpenTune::TimeCoordinate::sixteenthNoteSecondsFor;
    using OpenTune::PlaybackSampleGeometry::projectBoundaryToGrid;
    using OpenTune::PlaybackSampleGeometry::projectRenderBoundary;
    using OpenTune::TimeCoordinate::wholeNoteSecondsFor;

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

    // 5. 索引 ↔ 秒：正向映射反解，容差常量不参与判据。
    {
        using OpenTune::TimeCoordinate::stepsToSeconds;
        using OpenTune::TimeCoordinate::stepIndexAtOrBefore;
        using OpenTune::TimeCoordinate::stepIndexAtOrAfter;

        // 0.07 / 0.01 得 7.0000000000000009：判据必须回到 7，不是 8。
        expectTrue(stepIndexAtOrBefore(0.07, 0.01) == 7, "index-before-0.07", 0.0, 0);
        expectTrue(stepIndexAtOrAfter(0.07, 0.01) == 7, "index-after-0.07", 0.0, 0);
        expectTrue(stepIndexAtOrBefore(stepsToSeconds(3, 0.01), 0.01) == 3, "index-roundtrip", 0.0, 0);

        // 33.3 BPM：k × beat ÷ beat 落到 k - 1 ULP，第 k 拍仍在。
        const double beat33 = beatSecondsFor(33.3, 4);
        for (const int k : { 5, 10, 20, 40 })
            expectTrue(stepIndexAtOrBefore(static_cast<double>(k) * beat33, beat33) == k,
                       "index-beat-33.3", 33.3, k);

        expectTrue(stepsToSeconds(5, beat33) == 5.0 * beat33, "index-forward", 33.3, 5);
        expectTrue(stepIndexAtOrBefore(5.5 * beat33, beat33) == 5, "index-between", 33.3, 5);
        expectTrue(stepIndexAtOrBefore(-1.0, beat33) == 0, "index-negative", 33.3, 0);
        expectTrue(stepsToSeconds(0, beat33, 0.25) == 0.25, "index-origin-forward", 33.3, 0);
        expectTrue(stepIndexAtOrBefore(0.24, beat33, 0.25) == 0, "index-origin-before", 33.3, 0);
        expectTrue(stepIndexAtOrBefore(0.25 + beat33, beat33, 0.25) == 1, "index-origin-one", 33.3, 0);
    }

    // 6. 走带数字分解：毫秒四舍五入并进位，负时间带符号分解绝对值。
    {
        const auto truncated = clockDigitsFor(59.9996);
        expectTrue(truncated.minutes == 0 && truncated.seconds == 59
                       && truncated.milliseconds == 999,
                   "digits-truncate", 0.0, 0);

        const auto longSpan = clockDigitsFor(3661.234);
        expectTrue(longSpan.minutes == 61 && longSpan.seconds == 1 && longSpan.milliseconds == 234,
                   "digits-61-minutes", 0.0, 0);

        const auto beforeZero = clockDigitsFor(-0.5);
        expectTrue(beforeZero.minutes == 0 && beforeZero.seconds == 0
                       && beforeZero.milliseconds == 0,
                   "digits-before-zero", 0.0, 0);
    }

    // 7. 小节/拍显示：4/4 与 6/8 都从 1 小节 1 拍起，格子与标尺同源。
    {
        const MusicalGrid grid44{120.0, 4, 4};
        const auto start = barBeatFor(0.0, grid44);
        expectTrue(start.bar == 1 && start.beat == 1, "barbeat-start", 120.0, 4);

        const auto fifthBeat = barBeatFor(2.5, grid44);
        expectTrue(fifthBeat.bar == 2 && fifthBeat.beat == 2, "barbeat-fifth-beat", 120.0, 4);

        const MusicalGrid grid68{120.0, 6, 8};
        const auto barTwo = barBeatFor(1.5, grid68);
        expectTrue(barTwo.bar == 2 && barTwo.beat == 1, "barbeat-6/8-bar-two", 120.0, 8);

        const auto beforeZero = barBeatFor(-0.5, grid44);
        expectTrue(beforeZero.bar == 1 && beforeZero.beat == 1, "barbeat-before-zero", 120.0, 4);

        // 33.3 BPM 第 5 拍：拍长往返少一拍，显示仍应是第 2 小节第 2 拍。
        const MusicalGrid grid333{33.3, 4, 4};
        const double beat333 = beatSecondsFor(33.3, 4);
        const auto fifth333 = barBeatFor(5.0 * beat333, grid333);
        expectTrue(fifth333.bar == 2 && fifth333.beat == 2, "barbeat-33.3-fifth", 33.3, 4);

        // 8. 吸附网格常量与历史表达式逐位一致：Beat 为十六分音符，Bar 为全音符。
        constexpr double kSnapBpms[] = { 33.3, 60.0, 120.0, 174.99 };
        for (const double bpm : kSnapBpms)
        {
            expectTrue(sixteenthNoteSecondsFor(bpm) == (60.0 / bpm) / 4.0,
                       "snap-beat-sixteenth", bpm, 4);
            expectTrue(wholeNoteSecondsFor(bpm) == (60.0 / bpm) * 4.0,
                       "snap-bar-whole", bpm, 4);
        }
    }

    // 9. 跨网格覆盖边界：只按 Q 投影一次，投影结果只作访问坐标。
    {
        expectTrue(projectBoundaryToGrid(24000, 48000.0, 48000.0) == 24000,
                   "grid-same-rate", 48000.0, 0);
        // 48 kHz 新 take 覆盖前 0.5 s，投影到 44.1 kHz 旧段网格 = 22050。
        expectTrue(projectBoundaryToGrid(24000, 48000.0, 44100.0) == 22050,
                   "grid-48k-to-44k1", 48000.0, 0);
        expectTrue(projectBoundaryToGrid(22050, 44100.0, 48000.0) == 24000,
                   "grid-44k1-to-48k", 44100.0, 0);
        // 非整数比：0.91875 → 1，1.0884 → 1。
        expectTrue(projectBoundaryToGrid(1, 48000.0, 44100.0) == 1,
                   "grid-round-up", 48000.0, 0);
        expectTrue(projectBoundaryToGrid(1, 44100.0, 48000.0) == 1,
                   "grid-round-down", 44100.0, 0);
    }

    // 9b. 渲染/播放块边界：先乘后除，半样本 tie 仍朝 +∞；与采集覆盖边界分属两式。
    {
        expectTrue(projectRenderBoundary(15, 44100.0, 22050.0) == 8,
                   "render-half-up", 44100.0, 0);
        expectTrue(projectRenderBoundary(1840, 48000.0, 44100.0) == 1691,
                   "render-48k-to-44k1", 48000.0, 0);
        expectTrue(projectRenderBoundary(27, 96000.0, 48000.0) == 14,
                   "render-96k-to-48k", 96000.0, 0);
        expectTrue(projectRenderBoundary(22050, 44100.0, 48000.0) == 24000,
                   "render-44k1-to-48k", 44100.0, 0);
        // 同一用例两端分工：渲染边界先乘后除得 2001，采集覆盖比率先算得 2000。
        expectTrue(projectRenderBoundary(12000, 48000.0, 8002.0) == 2001,
                   "render-product-first", 48000.0, 0);
        // 比率先算：12000 × (8002 ÷ 48000) 落到 2000.4999…，先乘后除会得 2001。
        expectTrue(projectBoundaryToGrid(12000, 48000.0, 8002.0) == 2000,
                   "grid-ratio-first", 48000.0, 0);
        expectTrue(projectBoundaryToGrid(1840, 48000.0, 44100.0) == 1691,
                   "grid-48k-to-44k1-half", 48000.0, 0);
    }

    // 10. F0 帧时间：唯一入口与原点相位。
    {
        using OpenTune::TimeCoordinate::framesToSeconds;
        using OpenTune::TimeCoordinate::secondsPerFrameFor;
        auto near = [](double a, double b) { return std::abs(a - b) <= 1e-12; };
        expectTrue(near(secondsPerFrameFor(160, 16000.0), 0.01), "f0-spf", 0.0, 0);
        expectTrue(near(framesToSeconds(3, 160, 16000.0), 0.03), "f0-frame3", 0.0, 0);
        const OpenTune::F0Timeline shifted(160, 16000.0, 100, -0.004);
        expectTrue(near(shifted.timeAtFrame(0), -0.004), "f0-origin0", 0.0, 0);
        expectTrue(near(shifted.timeAtFrame(1), 0.006), "f0-origin1", 0.0, 0);
        expectTrue(shifted.frameAtOrBefore(0.0) == 0, "f0-before", 0.0, 0);
        expectTrue(shifted.frameAtOrBefore(0.006) == 1, "f0-exact", 0.0, 0);
        // 切片残差：帧 4 在 0.040，切在 0.044 → 子原点 -0.004，帧时间连续。
        expectTrue(near(framesToSeconds(4, 160, 16000.0) - 0.044, -0.004), "f0-residual", 0.0, 0);
    }

    if (gFailures != 0)
    {
        std::fprintf(stderr, "%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("BeatLengthTests OK\n");
    return 0;
}
