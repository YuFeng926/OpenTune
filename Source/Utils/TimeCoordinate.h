#pragma once

#include <cstdint>
#include <cmath>

namespace OpenTune::TimeCoordinate {

/**
 * 时间计算的唯一规范入口。
 *
 * 本模块集中承担四类工作，其他文件不得自行实现：
 *  1. 单调时基读取（monotonicMilliseconds / monotonicSeconds）；
 *  2. 秒与毫秒互换（millisecondsToSeconds / secondsToMilliseconds）；
 *  3. 样本与秒互换（samplesToSeconds / secondsToSamples*）；
 *  4. 秒与乐理网格、秒与显示数字的映射（beatSecondsFor / barSecondsFor /
 *     clockDigitsFor / barBeatFor）。
 *
 * 时间值（走带位置、片段位置、事件时刻）以绝对秒为唯一单位；毫秒只用于
 * 时长度量（预算、探针、日志）与用户毫秒参数解析。绝对时间由上述规范
 * 转换得到，任何调用点不再自行换算或推算。
 */

/**
 * kRenderSampleRate - 44.1kHz 编辑/合成渲染率
 *
 * canonical 编辑输入与合成缓存使用此采样率；原始 PCM 保留媒体实际采样率。
 * 其他位置的采样率常量（RenderCache::kSampleRate,
 * SilentGapDetector::kInternalSampleRate）
 * 均引用此常量，确保一致性。
 */
constexpr double kRenderSampleRate = 44100.0;

/** 每秒毫秒数。毫秒与秒互换只有一个除数。 */
constexpr double kMillisecondsPerSecond = 1000.0;

// ============================================================================
// 时基
// ============================================================================

/** 进程单调时钟，毫秒。整个程序的唯一时钟读取点（定义在 TimeCoordinate.cpp）。
 *  juce::Time::getMillisecondCounterHiRes 只允许在此实现中出现。 */
double monotonicMilliseconds() noexcept;

/** 同一时基的秒值。 */
inline double monotonicSeconds() noexcept
{
    return monotonicMilliseconds() / kMillisecondsPerSecond;
}

// ============================================================================
// 单位互换
// ============================================================================

inline double millisecondsToSeconds(double milliseconds) noexcept
{
    return milliseconds / kMillisecondsPerSecond;
}

inline double secondsToMilliseconds(double seconds) noexcept
{
    return seconds * kMillisecondsPerSecond;
}

// ============================================================================
// 样本与秒
// ============================================================================

// ============================================================================
// F0 frame and second
// ============================================================================

/// F0 frame grid length in seconds: hop samples / sample rate.
inline double secondsPerFrameFor(int hopSize, double sampleRate) noexcept
{
    if (sampleRate <= 0.0) return 0.0;
    return static_cast<double>(hopSize) / sampleRate;
}

/// Frame index to seconds: originSeconds + frame * frameLength.
/// originSeconds carries the sub-frame phase kept by slicing.
inline double framesToSeconds(int frame, int hopSize, double sampleRate,
                              double originSeconds = 0.0) noexcept
{
    return originSeconds + static_cast<double>(frame) * secondsPerFrameFor(hopSize, sampleRate);
}

inline double samplesToSeconds(int64_t samples, double sampleRate) {
    if (sampleRate <= 0.0) return 0.0;
    return static_cast<double>(samples) / sampleRate;
}

inline double secondsToSamplesExact(double seconds, double sampleRate) {
    if (sampleRate <= 0.0) return 0.0;
    return seconds * sampleRate;
}

// Point projection for callers that already own a single sample position.
// The returned index is an operation coordinate; it never replaces the source time.
inline int64_t secondsToSamples(double seconds, double sampleRate) {
    if (sampleRate <= 0.0) return 0;
    return static_cast<int64_t>(secondsToSamplesExact(seconds, sampleRate));
}

// Nearest sample for a point that must be centered on the target sample grid.
// This is for operation/model coordinates only; it never changes the source time.
inline int64_t secondsToSamplesNearest(double seconds, double sampleRate) {
    if (sampleRate <= 0.0) return 0;
    return static_cast<int64_t>(std::round(secondsToSamplesExact(seconds, sampleRate)));
}

// Lower endpoint of a sample interval. Use with secondsToSamplesCeil for coverage.
inline int64_t secondsToSamplesFloor(double seconds, double sampleRate) {
    if (sampleRate <= 0.0) return 0;
    return static_cast<int64_t>(std::floor(secondsToSamplesExact(seconds, sampleRate)));
}

// Exclusive upper endpoint of a sample interval. Use with secondsToSamplesFloor for coverage.
inline int64_t secondsToSamplesCeil(double seconds, double sampleRate) {
    if (sampleRate <= 0.0) return 0;
    return static_cast<int64_t>(std::ceil(secondsToSamplesExact(seconds, sampleRate)));
}

/** 将样本位置从一个采样率投影到另一个采样率。
 *  timeSeconds = samples / fromSr 是精确量（不取整），
 *  目标样本 = round(timeSeconds * toSr)，
 *  保证相邻 chunk 投影后边界连续无缝隙。
 *  返回值只用于目标采样率的离散访问，不回写绝对时间。
 */
inline int64_t sampleRateProject(int64_t sample, double fromSr, double toSr) {
    if (fromSr <= 0.0 || toSr <= 0.0) return 0;
    const double seconds = static_cast<double>(sample) / fromSr;
    return static_cast<int64_t>(std::round(seconds * toSr));
}

// ============================================================================
// 乐理网格
// ============================================================================

/** 拍长（秒）。四分音符秒数 × 4 ÷ 拍号分母，Bars 网格线、时间标尺、走带数字显示
 *  与吸附网格共用。运算顺序与类型沿用基线：先 60.0 / bpm，再 × 4.0，最后 ÷ 分母。 */
inline double beatSecondsFor(double bpm, int timeSigDenominator)
{
    const double quarterSeconds = 60.0 / bpm;
    return quarterSeconds * 4.0 / static_cast<double>(timeSigDenominator);
}

/** 小节长（秒）= 拍长 × 拍号分子。4/4 为四个四分音符，3/4 为三个，6/8 为六个八分音符。 */
inline double barSecondsFor(double bpm, int timeSigNumerator, int timeSigDenominator) noexcept
{
    if (!(bpm > 0.0) || timeSigNumerator <= 0 || timeSigDenominator <= 0)
        return 0.0;
    return beatSecondsFor(bpm, timeSigDenominator) * static_cast<double>(timeSigNumerator);
}

/** 吸附网格用的十六分音符时长（四分音符 ÷ 4），与历史 (60.0 / bpm) / 4.0 逐位一致。
 *  该网格不随拍号变化，是待审批的缺陷项。 */
inline double sixteenthNoteSecondsFor(double bpm) noexcept
{
    return (60.0 / bpm) / 4.0;
}

/** 吸附网格用的全音符时长（四分音符 × 4），与历史 (60.0 / bpm) * 4.0 逐位一致。
 *  该网格不随拍号变化，是待审批的缺陷项。 */
inline double wholeNoteSecondsFor(double bpm) noexcept
{
    return (60.0 / bpm) * 4.0;
}

/** 小节与拍网格上下文。同一时间值在标尺、显示与吸附中按同一份 bpm 与拍号解析。 */
struct MusicalGrid
{
    double bpm = 120.0;
    int    numerator = 4;
    int    denominator = 4;
};

// ============================================================================
// 显示分解
// ============================================================================

/** 走带数字显示的分钟/秒/毫秒分解。毫秒按起点截断（与历史显示契约一致）；
 *  七段显示器件没有负号字模，零之前的走带与零位置一样显示为 00:00.000。 */
struct ClockDigits
{
    long long minutes = 0;
    int       seconds = 0;
    int       milliseconds = 0;
};

inline ClockDigits clockDigitsFor(double seconds) noexcept
{
    const double secondsFromZero = seconds > 0.0 ? seconds : 0.0;
    const long long totalMilliseconds =
        static_cast<long long>(secondsFromZero * kMillisecondsPerSecond);

    ClockDigits digits;
    digits.minutes = totalMilliseconds / 60000;
    digits.seconds = static_cast<int>((totalMilliseconds / 1000) % 60);
    digits.milliseconds = static_cast<int>(totalMilliseconds % 1000);
    return digits;
}

/** 小节/拍显示位置。bar 与 beat 均从 1 开始；零之前的走带与零位置一样显示为起点。 */
struct BarBeatPosition
{
    long long bar = 1;
    int       beat = 1;
};

inline BarBeatPosition barBeatFor(double seconds, const MusicalGrid& grid) noexcept
{
    BarBeatPosition position;
    const double beatSeconds = beatSecondsFor(grid.bpm, grid.denominator);
    if (!(beatSeconds > 0.0) || grid.numerator <= 0)
        return position;

    const double secondsFromZero = seconds > 0.0 ? seconds : 0.0;
    const double beats = std::floor(secondsFromZero / beatSeconds);
    const long long beatIndex = static_cast<long long>(beats);
    const long long barIndex = static_cast<long long>(std::floor(beats / static_cast<double>(grid.numerator)));
    position.bar = barIndex + 1;
    position.beat = static_cast<int>(beatIndex - barIndex * grid.numerator) + 1;
    return position;
}

} // namespace OpenTune::TimeCoordinate
