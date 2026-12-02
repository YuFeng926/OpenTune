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

/// F0 帧时间的唯一换算入口：帧 0 的来源时间 + frame × (hop / sampleRate)。
inline double f0SecondsPerFrame(int hopSize, double sampleRate) noexcept
{
    return static_cast<double>(hopSize) / sampleRate;
}

inline double f0FrameToSeconds(int frame, int hopSize, double sampleRate,
                               double originSeconds = 0.0) noexcept
{
    return originSeconds + static_cast<double>(frame) * f0SecondsPerFrame(hopSize, sampleRate);
}

class F0Timeline {
public:
    F0Timeline() = default;

    F0Timeline(int hopSize, double sampleRate, int frameCount,
               double originSeconds = 0.0) noexcept
        : secondsPerFrame_(TimeCoordinate::samplesToSeconds(hopSize, sampleRate)),
          endFrameExclusive_(frameCount),
          originSeconds_(originSeconds)
    {}

    bool isEmpty() const noexcept { return endFrameExclusive_ <= 0; }
    int endFrameExclusive() const noexcept { return endFrameExclusive_; }
    double originSeconds() const noexcept { return originSeconds_; }

    double timeAtFrame(int frame) const noexcept {
        assert(!isEmpty());
        return originSeconds_ + static_cast<double>(frame) * secondsPerFrame_;
    }

    // Nearest frame boundary for split/interval partitioning; ties go to the later frame.
    int nearestFrameBoundary(double seconds) const noexcept {
        assert(!isEmpty());
        if (seconds <= 0.0)
            return 0;
        if (seconds >= timeAtFrame(endFrameExclusive_))
            return endFrameExclusive_;
        return clamp(static_cast<int>(std::round((seconds - originSeconds_) / secondsPerFrame_)),
                     0,
                     endFrameExclusive_);
    }

    // 帧号归属由乘法谓词 f * secondsPerFrame 与秒值直接比较确定：
    // 除法在 0.07 / 0.01 = 7.0000000000000009 这类边界会取整到错误的一侧。
    // 边界外的秒值先夹到时间线端点，越界量不做整数转换。
    int frameAtOrBefore(double seconds) const noexcept {
        assert(!isEmpty());
        const double ratio = (seconds - originSeconds_) / secondsPerFrame_;
        if (ratio <= 0.0)
            return 0;
        if (ratio >= static_cast<double>(endFrameExclusive_ - 1))
            return endFrameExclusive_ - 1;
        int frame = static_cast<int>(std::floor(ratio));
        while (static_cast<double>(frame + 1) * secondsPerFrame_ <= seconds)
            ++frame;
        return frame;
    }

    int exclusiveFrameAt(double seconds) const noexcept {
        assert(!isEmpty());
        const double ratio = (seconds - originSeconds_) / secondsPerFrame_;
        if (ratio <= 0.0)
            return 0;
        if (ratio >= static_cast<double>(endFrameExclusive_))
            return endFrameExclusive_;
        int frame = static_cast<int>(std::ceil(ratio));
        while (frame > 0 && static_cast<double>(frame - 1) * secondsPerFrame_ >= seconds)
            --frame;
        return frame;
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

} // namespace OpenTune
