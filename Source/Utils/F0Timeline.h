#pragma once

#include <algorithm>
#include "Utils/TimeCoordinate.h"
#include <cmath>
#include <optional>
#include <utility>
#include <vector>
#include <cassert>

namespace OpenTune {

struct F0FrameRange {
    int startFrame = 0;
    int endFrameExclusive = 0;

    bool isEmpty() const noexcept { return endFrameExclusive <= startFrame; }
};

template <typename T>
constexpr bool halfOpenRangesOverlap(T aStart, T aEnd, T bStart, T bEnd) noexcept
{
    return aStart < bEnd && bStart < aEnd;
}

// 唯一同型帧区间归并：按起点排序，半开区间相邻/重叠合并，空区间丢弃。
// 不做帧域裁剪（手工段扩张可能越界）。
inline std::vector<F0FrameRange> mergeFrameRanges(std::vector<F0FrameRange> ranges)
{
    ranges.erase(std::remove_if(ranges.begin(), ranges.end(),
                                [](const F0FrameRange& range) { return range.isEmpty(); }),
                 ranges.end());
    std::sort(ranges.begin(), ranges.end(), [](const F0FrameRange& a, const F0FrameRange& b) {
        return a.startFrame < b.startFrame;
    });
    std::vector<F0FrameRange> merged;
    merged.reserve(ranges.size());
    for (const auto& range : ranges) {
        if (!merged.empty() && range.startFrame <= merged.back().endFrameExclusive)
            merged.back().endFrameExclusive = std::max(merged.back().endFrameExclusive,
                                                       range.endFrameExclusive);
        else
            merged.push_back(range);
    }
    return merged;
}

class F0Timeline {
public:
    F0Timeline() = default;

    F0Timeline(int hopSize, double sampleRate, int frameCount,
               double originSeconds = 0.0) noexcept
        : secondsPerFrame_(TimeCoordinate::secondsPerFrameFor(hopSize, sampleRate)),
          hopSize_(hopSize > 0 ? hopSize : 1),
          sampleRate_(sampleRate > 0.0 ? sampleRate : 1.0),
          endFrameExclusive_(frameCount),
          originSeconds_(originSeconds)
    {}

    /** 时间线的唯一构造入口：hop、采样率、帧数、原点从同一个分析对象取齐。
     *  PitchCurve 与 PitchCurveSnapshot 都满足这个形状，调用点不再逐个传原点。 */
    template <typename Curve>
    static F0Timeline forCurve(const Curve& curve) noexcept
    {
        return F0Timeline(curve.getHopSize(), curve.getSampleRate(),
                          static_cast<int>(curve.size()), curve.getOriginSeconds());
    }

    bool isEmpty() const noexcept { return endFrameExclusive_ <= 0; }
    int endFrameExclusive() const noexcept { return endFrameExclusive_; }
    double originSeconds() const noexcept { return originSeconds_; }
    double secondsPerFrame() const noexcept { return secondsPerFrame_; }

    double timeAtFrame(int frame) const noexcept {
        assert(!isEmpty());
        return TimeCoordinate::framesToSeconds(frame, hopSize_, sampleRate_, originSeconds_);
    }

    // Nearest frame boundary for split/interval partitioning; ties go to the later frame.
    int nearestFrameBoundary(double seconds) const noexcept {
        assert(!isEmpty());
        if (seconds <= 0.0)
            return 0;
        if (seconds >= timeAtFrame(endFrameExclusive_))
            return endFrameExclusive_;
        return clamp(static_cast<int>(std::round(
                         TimeCoordinate::secondsToStepPosition(seconds, secondsPerFrame_, originSeconds_))),
                     0,
                     endFrameExclusive_);
    }

    // 帧号归属委托 TimeCoordinate 的索引判据（乘法谓词，不是除法取整）：
    // 除法在 0.07 / 0.01 = 7.0000000000000009 这类边界会取整到错误的一侧。
    // 边界外的秒值先夹到时间线端点，越界量不做整数转换。
    int frameAtOrBefore(double seconds) const noexcept {
        assert(!isEmpty());
        const double ratio =
            TimeCoordinate::secondsToStepPosition(seconds, secondsPerFrame_, originSeconds_);
        if (ratio <= 0.0)
            return 0;
        if (ratio >= static_cast<double>(endFrameExclusive_ - 1))
            return endFrameExclusive_ - 1;
        return static_cast<int>(
            TimeCoordinate::stepIndexAtOrBefore(seconds, secondsPerFrame_, originSeconds_));
    }

    int exclusiveFrameAt(double seconds) const noexcept {
        assert(!isEmpty());
        const double ratio =
            TimeCoordinate::secondsToStepPosition(seconds, secondsPerFrame_, originSeconds_);
        if (ratio <= 0.0)
            return 0;
        if (ratio >= static_cast<double>(endFrameExclusive_))
            return endFrameExclusive_;
        return static_cast<int>(
            TimeCoordinate::stepIndexAtOrAfter(seconds, secondsPerFrame_, originSeconds_));
    }

    F0FrameRange rangeForTimes(double startSeconds, double endSeconds) const noexcept {
        if (isEmpty()) return {};
        if (endSeconds < startSeconds) std::swap(startSeconds, endSeconds);
        return { frameAtOrBefore(startSeconds), exclusiveFrameAt(endSeconds) };
    }

    F0FrameRange nonEmptyRangeForTimes(double startSeconds, double endSeconds) const noexcept {
        auto r = rangeForTimes(startSeconds, endSeconds);
        if (r.isEmpty() && !isEmpty()) r.endFrameExclusive = clamp(r.startFrame + 1, 0, endFrameExclusive_);
        return r;
    }

    F0FrameRange rangeForFrames(int startFrame, int endFrameExclusive) const noexcept {
        if (isEmpty()) return {};
        return { clamp(startFrame, 0, endFrameExclusive_ - 1), clamp(endFrameExclusive, 0, endFrameExclusive_) };
    }

    F0FrameRange rangeForTimesWithMargin(double startSeconds, double endSeconds, int margin) const noexcept {
        auto r = rangeForTimes(startSeconds, endSeconds);
        if (r.isEmpty()) return r;
        r.startFrame = clamp(r.startFrame - margin, 0, endFrameExclusive_ - 1);
        r.endFrameExclusive = clamp(r.endFrameExclusive + margin, 0, endFrameExclusive_);
        return r;
    }

private:
    static int clamp(int v, int lo, int hi) noexcept { return v < lo ? lo : (v > hi ? hi : v); }

    static int clampFrameCoordinate(double frame, int maxFrame) noexcept {
        if (frame <= 0.0)
            return 0;
        if (frame >= static_cast<double>(maxFrame))
            return maxFrame;
        return static_cast<int>(frame);
    }

    double secondsPerFrame_ = 1.0;
    int hopSize_ = 1;
    double sampleRate_ = 1.0;
    int endFrameExclusive_ = 0;
    double originSeconds_ = 0.0;
};

// seconds → frame 区间换算（hop/sampleRate/framcount 直接给定）。
inline std::optional<F0FrameRange> f0FrameRangeForSeconds(
    int hopSize,
    double sampleRate,
    int frameCount,
    double startSeconds,
    double endSeconds,
    double originSeconds = 0.0)
{
    if (endSeconds <= startSeconds
        || hopSize <= 0
        || sampleRate <= 0.0
        || frameCount <= 0) {
        return std::nullopt;
    }

    const F0Timeline timeline(hopSize, sampleRate, frameCount, originSeconds);
    const double timelineEndSeconds = timeline.timeAtFrame(frameCount);
    if (endSeconds <= 0.0 || startSeconds >= timelineEndSeconds)
        return std::nullopt;

    return timeline.rangeForTimes(startSeconds, endSeconds);
}

/** 分析对象版 seconds → frame 区间换算：hop/采样率/帧数/原点从同一个对象取齐。 */
template <typename Curve>
inline std::optional<F0FrameRange> f0FrameRangeForSeconds(
    const Curve& curve,
    double startSeconds,
    double endSeconds)
{
    return f0FrameRangeForSeconds(curve.getHopSize(),
                                  curve.getSampleRate(),
                                  static_cast<int>(curve.size()),
                                  startSeconds,
                                  endSeconds,
                                  curve.getOriginSeconds());
}

} // namespace OpenTune
