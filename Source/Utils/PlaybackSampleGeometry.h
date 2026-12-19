#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#include "TimeCoordinate.h"

/*
 * 播放专用固定映射几何。
 *
 * 时间字段保持权威原值；本文件只产出操作坐标：
 *   D = Q((P - M) * H)
 *   A = Q(P * H)
 *   Z = Q(E * H)
 * host 播放区间为 [A, Z)，所需 prepared 区间为 [A - D, Z - D)。
 * 回调只做半开区间求交与地址平移，不经过秒数回写。
 */
namespace OpenTune::PlaybackSampleGeometry {

/** 渲染/播放块边界的跨率投影：Q(n × toRate ÷ fromRate)，先乘后除。
 *  这是 1.8.3 渲染块边界的既有算式；采集覆盖的 projectBoundaryToGrid
 *  保留比率先算，二者不可互换。 */
inline int64_t projectRenderBoundary(int64_t boundarySample, double fromRate, double toRate) noexcept
{
    if (fromRate <= 0.0 || toRate <= 0.0) return 0;
    return TimeCoordinate::roundHalfUpToInt64(
        static_cast<double>(boundarySample) * toRate / fromRate);
}

/** Checked int64 addition for boundary and length arithmetic. */
inline bool tryAddInt64(int64_t lhs, int64_t rhs, int64_t& sum) noexcept
{
    if ((rhs > 0 && lhs > std::numeric_limits<int64_t>::max() - rhs)
        || (rhs < 0 && lhs < std::numeric_limits<int64_t>::min() - rhs))
        return false;
    sum = lhs + rhs;
    return true;
}

/** Checked variant of the same Q(n * toRate / fromRate) projection.
 *  Returns false when either rate or the projected boundary is not finite or
 *  not representable by int64. The rounding rule matches projectRenderBoundary. */
inline bool tryProjectRenderBoundary(int64_t boundarySample,
                                     double fromRate,
                                     double toRate,
                                     int64_t& projected) noexcept
{
    if (!(fromRate > 0.0) || !(toRate > 0.0)
        || !std::isfinite(fromRate) || !std::isfinite(toRate))
        return false;

    const double exact = static_cast<double>(boundarySample) * toRate / fromRate;
    if (!std::isfinite(exact)) return false;

    constexpr double kTwoPow63 = 9223372036854775808.0;
    const double whole = std::floor(exact);
    if (whole < -kTwoPow63 || whole >= kTwoPow63) return false;

    const int64_t base = static_cast<int64_t>(whole);
    if (exact - whole >= 0.5) {
        if (base == std::numeric_limits<int64_t>::max()) return false;
        projected = base + 1;
    } else {
        projected = base;
    }
    return true;
}

/** 把一个网格上的边界样本投影到另一个网格，只用于访问坐标。
 *  同网格原样返回；异网格按 Q 取整一次，禁止把结果回填为时间。
 *  采集覆盖边界保留比率先算：Q(n × (toRate ÷ fromRate))，与上面的
 *  projectRenderBoundary 是两种运算顺序。 */
inline int64_t projectBoundaryToGrid(int64_t boundarySample, double fromRate, double toRate) noexcept
{
    if (fromRate == toRate || fromRate <= 0.0 || toRate <= 0.0)
        return boundarySample;
    return TimeCoordinate::roundHalfUpToInt64(
        static_cast<double>(boundarySample) * (toRate / fromRate));
}

/** 半开样本区间 [begin, end)。 */
struct SampleSpan
{
    int64_t begin{0};
    int64_t end{0};

    bool empty() const noexcept { return end <= begin; }
};

/** int64 半开区间求交；无交集时返回空 span。 */
inline SampleSpan intersect(const SampleSpan& lhs, const SampleSpan& rhs) noexcept
{
    return { std::max(lhs.begin, rhs.begin), std::min(lhs.end, rhs.end) };
}

/**
 * 发布时冻结的固定映射。
 *
 * H = playbackRate，P = playbackStartSeconds，E = playbackEndSeconds，
 * M = sourceStartSeconds：
 *   offsetSamples       = D = Q((P - M) * H)
 *   playbackBeginSample = A = Q(P * H)
 *   playbackEndSample   = Z = Q(E * H)
 */
struct Placement
{
    double playbackRate{0.0};        // H
    int64_t offsetSamples{0};        // D
    int64_t playbackBeginSample{0};  // A
    int64_t playbackEndSample{0};    // Z
};

/** 由权威播放起止时间直接建立固定映射；终点 E 直接投影，不由起点与时长重建。 */
inline Placement makePlacement(double playbackRate,
                               double playbackStartSeconds,
                               double playbackEndSeconds,
                               double sourceStartSeconds) noexcept
{
    return { playbackRate,
             TimeCoordinate::secondsToSamplesNearest(
                 playbackStartSeconds - sourceStartSeconds, playbackRate),
             TimeCoordinate::secondsToSamplesNearest(playbackStartSeconds, playbackRate),
             TimeCoordinate::secondsToSamplesNearest(playbackEndSeconds, playbackRate) };
}

/**
 * 连续切片继承父切片的固定 D；切片自身的权威 P/E 直接投影。
 * 前后片在公共边界投影为同一个整数端点。
 */
inline Placement makeContiguousSlice(const Placement& parent,
                                     double playbackStartSeconds,
                                     double playbackEndSeconds) noexcept
{
    return { parent.playbackRate,
             parent.offsetSamples,
             TimeCoordinate::secondsToSamplesNearest(playbackStartSeconds, parent.playbackRate),
             TimeCoordinate::secondsToSamplesNearest(playbackEndSeconds, parent.playbackRate) };
}

/** host 播放区间 [A, Z)。 */
inline SampleSpan hostPlaybackSpan(const Placement& placement) noexcept
{
    return { placement.playbackBeginSample, placement.playbackEndSample };
}

/**
 * host 播放样本地址到 prepared 地址的映射：preparedGlobalIndex = hostSampleIndex - D。
 */
inline int64_t mapHostSampleToPrepared(const Placement& placement, int64_t hostSampleIndex) noexcept
{
    return hostSampleIndex - placement.offsetSamples;
}

} // namespace OpenTune::PlaybackSampleGeometry
