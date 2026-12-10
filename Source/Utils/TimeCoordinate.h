#pragma once

#include <cstdint>
#include <cmath>
#include <algorithm>

namespace OpenTune::TimeCoordinate {

/**
 * 时间计算的唯一规范入口。
 *
 * 本模块集中承担四类工作，其他文件不得自行实现：
 *  1. 单调时基读取（monotonicMilliseconds / monotonicSeconds）；
 *  2. 秒与毫秒互换（millisecondsToSeconds / secondsToMilliseconds）；
 *  3. 样本与秒互换（samplesToSeconds / secondsToSamples*）；
 *  4. 秒与乐理网格、秒与显示数字的映射（beatSecondsFor / barBeatFor /
 *     clockDigitsFor）；
 *  5. 离散索引与秒的正反换算（stepsToSeconds / stepIndexAtOrBefore /
 *     stepIndexAtOrAfter），帧号与拍号共用一套判据。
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
/// 一个渲染样本的时长（秒）：采样级容差的唯一来源。
constexpr double kSecondsPerRenderSample = 1.0 / kRenderSampleRate;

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
// 取整规则（索引与样本共用）：半格朝 +∞
// ============================================================================

/** 候选上界：binary64 能精确表示连续整数的上限（2^53）。越界输入不进入索引域。 */
constexpr double kMaxStepPosition = 9007199254740992.0;

/** 有限操作坐标取整到 int64：半格朝 +∞。
 *  按整数部分与小数部分拆分，满足 Q(x + n) == Q(x) + n，避免
 *  floor(x + 0.5) 在大数值与 0.49999999999999994 附近的精度问题。 */
inline int64_t roundHalfUpToInt64(double value) noexcept
{
    const double whole = std::floor(value);
    const double fraction = value - whole;
    const int64_t base = static_cast<int64_t>(whole);
    return fraction >= 0.5 ? base + 1 : base;
}

// ============================================================================
// 离散索引与秒（帧、拍、标尺标记共用一套正反换算）
// ============================================================================

/** 索引 → 秒：originSeconds + index × stepSeconds。帧号、拍号、标记序号共用此式。 */
inline double stepsToSeconds(int64_t index, double stepSeconds, double originSeconds = 0.0) noexcept
{
    return originSeconds + static_cast<double>(index) * stepSeconds;
}

/** 秒 → 索引位置（乘法形式，单位是索引，未取整）。已知每秒步数时用它：
 *  与 secondsToStepPosition 是同一个量的两种参数化，二者互为倒量。 */
inline double stepsForSeconds(double seconds, double stepsPerSecond, double originSeconds = 0.0) noexcept
{
    if (!(stepsPerSecond > 0.0)) return 0.0;
    return (seconds - originSeconds) * stepsPerSecond;
}

/** 反解位置（单位是索引，未取整）。k × step 再除以 step 会落到 k - 1 ULP，
 *  索引必须由 stepIndexAtOrBefore / stepIndexAtOrAfter 判定，不用这个值。 */
inline double secondsToStepPosition(double seconds, double stepSeconds, double originSeconds = 0.0) noexcept
{
    if (!(stepSeconds > 0.0)) return 0.0;
    return (seconds - originSeconds) / stepSeconds;
}

/** 满足 stepsToSeconds(k) <= seconds 的最大索引，下界夹到 0。
 *  除法只给候选，边界由正向乘法谓词判定：k × step / step 落到 k - 1 ULP 时仍返回 k
 *  （33.3 BPM 的第 5 拍不会丢）。 */
inline int64_t stepIndexAtOrBefore(double seconds, double stepSeconds, double originSeconds = 0.0) noexcept
{
    const double position = secondsToStepPosition(seconds, stepSeconds, originSeconds);
    if (!(position > 0.0) || !std::isfinite(position)) return 0;
    int64_t index = static_cast<int64_t>(std::floor(std::min(position, kMaxStepPosition)));
    if (stepsToSeconds(index + 1, stepSeconds, originSeconds) <= seconds) ++index;
    else if (index > 0 && stepsToSeconds(index, stepSeconds, originSeconds) > seconds) --index;
    return index;
}

/** 离 seconds 最近的索引。吸附网格用：半格远离 0（对称），
 *  这样 -62.5 ms 在 125 ms 的格子上落到 -125 ms，而不是吸回 0。
 *  与样本投影的 roundHalfUpToInt64（半格朝 +∞、平移不变）分属两个域：
 *  样本网格要求相邻边界平移后仍相邻，吸附要求正负对称。 */
inline int64_t stepIndexNearest(double seconds, double stepSeconds, double originSeconds = 0.0) noexcept
{
    return static_cast<int64_t>(std::round(secondsToStepPosition(seconds, stepSeconds, originSeconds)));
}

/** 满足 stepsToSeconds(k) >= seconds 的最小索引，下界夹到 0。 */
inline int64_t stepIndexAtOrAfter(double seconds, double stepSeconds, double originSeconds = 0.0) noexcept
{
    const double position = secondsToStepPosition(seconds, stepSeconds, originSeconds);
    if (!(position > 0.0) || !std::isfinite(position)) return 0;
    int64_t index = static_cast<int64_t>(std::ceil(std::min(position, kMaxStepPosition)));
    if (stepsToSeconds(index, stepSeconds, originSeconds) < seconds) ++index;
    else if (index > 0 && stepsToSeconds(index - 1, stepSeconds, originSeconds) >= seconds) --index;
    return index;
}

// ============================================================================
// F0 frame and second
// ============================================================================

/// F0 frame grid length in seconds: hop samples / sample rate.
inline double secondsPerFrameFor(int hopSize, double sampleRate) noexcept
{
    if (sampleRate <= 0.0) return 0.0;
    return static_cast<double>(hopSize) / sampleRate;
}

/** F0 帧率（Hz）。与 secondsPerFrameFor 各自一次除法：1 / 0.01 与 16000 / 160
 *  不是一个数，DSP 需要这一侧的精确值。 */
inline double framesPerSecondFor(int hopSize, double sampleRate) noexcept
{
    if (hopSize <= 0 || sampleRate <= 0.0) return 0.0;
    return sampleRate / static_cast<double>(hopSize);
}

/// Frame index to seconds: originSeconds + frame * frameLength.
/// originSeconds carries the sub-frame phase kept by slicing.
inline double framesToSeconds(int frame, int hopSize, double sampleRate,
                              double originSeconds = 0.0) noexcept
{
    return stepsToSeconds(frame, secondsPerFrameFor(hopSize, sampleRate), originSeconds);
}

// ============================================================================
// 样本与秒
// ============================================================================

constexpr double samplesToSeconds(int64_t samples, double sampleRate) noexcept {
    if (sampleRate <= 0.0) return 0.0;
    return static_cast<double>(samples) / sampleRate;
}

constexpr double secondsToSamplesExact(double seconds, double sampleRate) noexcept {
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
// 半样本朝 +∞：与 roundHalfUpToInt64 同一规则，整样本平移后结果同步平移。
inline int64_t secondsToSamplesNearest(double seconds, double sampleRate) {
    if (sampleRate <= 0.0) return 0;
    return roundHalfUpToInt64(secondsToSamplesExact(seconds, sampleRate));
}

// Lower endpoint of a sample interval. Use with secondsToSamplesCeil for coverage.
// 端点由正向值 samplesToSeconds 落定：n / r × r 会落到 n ± 1 ULP，
// 直接 floor 会把区间端点挪到隔壁样本（44100 Hz 下 n = 15 会得到 14）。
inline int64_t secondsToSamplesFloor(double seconds, double sampleRate) {
    if (sampleRate <= 0.0) return 0;
    const double exact = secondsToSamplesExact(seconds, sampleRate);
    if (!std::isfinite(exact)) return 0;
    int64_t sample = static_cast<int64_t>(std::floor(std::min(exact, kMaxStepPosition)));
    if (samplesToSeconds(sample + 1, sampleRate) <= seconds) ++sample;
    else if (samplesToSeconds(sample, sampleRate) > seconds) --sample;
    return sample;
}

// Exclusive upper endpoint of a sample interval. Use with secondsToSamplesFloor for coverage.
inline int64_t secondsToSamplesCeil(double seconds, double sampleRate) {
    if (sampleRate <= 0.0) return 0;
    const double exact = secondsToSamplesExact(seconds, sampleRate);
    if (!std::isfinite(exact)) return 0;
    int64_t sample = static_cast<int64_t>(std::ceil(std::min(exact, kMaxStepPosition)));
    if (samplesToSeconds(sample, sampleRate) < seconds) ++sample;
    else if (sample > 0 && samplesToSeconds(sample - 1, sampleRate) >= seconds) --sample;
    return sample;
}

/** 将样本位置从一个采样率投影到另一个采样率（时间量投影）。
 *  timeSeconds = samples / fromSr 是未量化的浮点秒数，
 *  目标样本 = Q(timeSeconds * toSr)，Q 是半样本朝 +∞ 的取整。
 *  该先除后乘的顺序服务长度、诊断与换率游标；渲染/播放块边界用
 *  PlaybackSampleGeometry::projectRenderBoundary 的先乘后除，二者不可互换。
 *  返回值只用于目标采样率的离散访问，不回写绝对时间。
 */
inline int64_t sampleRateProject(int64_t sample, double fromSr, double toSr) {
    if (fromSr <= 0.0 || toSr <= 0.0) return 0;
    const double seconds = static_cast<double>(sample) / fromSr;
    return roundHalfUpToInt64(seconds * toSr);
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

/** 拍索引 → 小节/拍（均从 1 开始）。索引是整数，小节与拍内偏移由整除给出。 */
inline BarBeatPosition barBeatForBeatIndex(int64_t beatIndex, int timeSigNumerator) noexcept
{
    BarBeatPosition position;
    const int64_t numerator = timeSigNumerator > 0 ? static_cast<int64_t>(timeSigNumerator) : 1;
    const int64_t barIndex = beatIndex >= 0 ? beatIndex / numerator : 0;
    position.bar = barIndex + 1;
    position.beat = static_cast<int>(beatIndex - barIndex * numerator) + 1;
    return position;
}

inline BarBeatPosition barBeatFor(double seconds, const MusicalGrid& grid) noexcept
{
    const double beatSeconds = beatSecondsFor(grid.bpm, grid.denominator);
    if (!(beatSeconds > 0.0) || grid.numerator <= 0)
        return BarBeatPosition{};

    const double secondsFromZero = seconds > 0.0 ? seconds : 0.0;
    return barBeatForBeatIndex(stepIndexAtOrBefore(secondsFromZero, beatSeconds), grid.numerator);
}

} // namespace OpenTune::TimeCoordinate
