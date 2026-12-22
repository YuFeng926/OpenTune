#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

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

/** canonical 44.1 kHz 源窗口的样本区间：两端各自按秒值取最近样本（半样本朝 +∞），
 *  区间至少 1 个样本：begin = Q(start×rate)，end = max(begin + 1, Q(end×rate))。
 *  这是"秒窗口 → canonical 样本窗口"的唯一入口；crop/归档的严格非零长度校验不属本几何。 */
inline SampleSpan canonicalSampleSpan(double startSeconds, double endSeconds,
                                      double sampleRate) noexcept
{
    const int64_t begin = TimeCoordinate::secondsToSamplesNearest(startSeconds, sampleRate);
    return { begin, std::max(begin + 1, TimeCoordinate::secondsToSamplesNearest(endSeconds, sampleRate)) };
}

/**
 * host 播放样本地址到 prepared 地址的映射：preparedGlobalIndex = hostSampleIndex - D。
 */
inline int64_t mapHostSampleToPrepared(const Placement& placement, int64_t hostSampleIndex) noexcept
{
    return hostSampleIndex - placement.offsetSamples;
}

/** placement 内宿主样本位置 → 相对 placement 起点的秒：(i − A) / H，H = placement.playbackRate。 */
inline double placementTimeAtHostSample(const Placement& placement, int64_t hostSampleIndex) noexcept
{
    return TimeCoordinate::samplesToSeconds(hostSampleIndex - placement.playbackBeginSample,
                                            placement.playbackRate);
}

/** placement 内宿主样本的绝对输出秒：anchorSeconds + (i − A) / H。anchorSeconds 是发布侧给出的权威时间锚。 */
inline double placementOutputSeconds(double anchorSeconds, const Placement& placement,
                                     int64_t hostSampleIndex) noexcept
{
    return anchorSeconds + placementTimeAtHostSample(placement, hostSampleIndex);
}

} // namespace OpenTune::PlaybackSampleGeometry
