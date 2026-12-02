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

/** 半开样本区间 [begin, end)。 */
/** 把一个网格上的边界样本投影到另一个网格，只用于访问坐标。
 *  同网格原样返回；异网格按 Q 取整一次，禁止把结果回填为时间。 */
inline int64_t projectBoundaryToGrid(int64_t boundarySample, double fromRate, double toRate) noexcept
{
    if (fromRate == toRate || fromRate <= 0.0 || toRate <= 0.0)
        return boundarySample;
    return TimeCoordinate::sampleRateProject(boundarySample, fromRate, toRate);
}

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

/** 所需 prepared 区间 [A - D, Z - D)。 */
inline SampleSpan requiredPreparedSpan(const Placement& placement) noexcept
{
    return { placement.playbackBeginSample - placement.offsetSamples,
             placement.playbackEndSample - placement.offsetSamples };
}

/**
 * host 播放样本地址到 prepared 地址的映射。
 *
 * preparedFirstSample 是 prepared buffer 首元素在来源播放率网格上的索引 J0：
 *   sourcePreparedGlobalIndex = hostSampleIndex - D
 *   bufferLocalIndex          = sourcePreparedGlobalIndex - J0
 * 负 local 前缀由调用方通过半开区间求交裁剪，保留有效后缀。
 */
struct PreparedAddress
{
    int64_t preparedGlobalIndex{0};  // hostSampleIndex - D
    int64_t bufferLocalIndex{0};     // preparedGlobalIndex - preparedFirstSample
};

inline PreparedAddress mapHostSampleToPrepared(const Placement& placement,
                                               int64_t hostSampleIndex,
                                               int64_t preparedFirstSample) noexcept
{
    const int64_t preparedGlobalIndex = hostSampleIndex - placement.offsetSamples;
    return { preparedGlobalIndex, preparedGlobalIndex - preparedFirstSample };
}

} // namespace OpenTune::PlaybackSampleGeometry
