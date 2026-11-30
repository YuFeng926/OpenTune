#pragma once

#include <cstdint>
#include <cmath>

namespace OpenTune::TimeCoordinate {

/**
 * kRenderSampleRate - 44.1kHz 编辑/合成渲染率
 * 
 * canonical 编辑输入与合成缓存使用此采样率；原始 PCM 保留媒体实际采样率。
 * 其他位置的采样率常量（RenderCache::kSampleRate,
 * SilentGapDetector::kInternalSampleRate）
 * 均引用此常量，确保一致性。
 */
constexpr double kRenderSampleRate = 44100.0;

/** 拍长（秒）。四分音符秒数 × 4 ÷ 拍号分母，Bars 网格线、时间标尺与走带数字显示共用。
 *  运算顺序与类型沿用基线：先 60.0 / bpm，再 × 4.0，最后 ÷ 分母（double）。 */
inline double beatSecondsFor(double bpm, int timeSigDenominator)
{
    const double quarterSeconds = 60.0 / bpm;
    return quarterSeconds * 4.0 / static_cast<double>(timeSigDenominator);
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

} // namespace OpenTune::TimeCoordinate
