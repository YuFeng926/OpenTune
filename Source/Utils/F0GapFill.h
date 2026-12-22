#pragma once

#include "F0Timeline.h"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <vector>

namespace OpenTune {

// 唯一填隙入口：f0 是请求窗口 [firstFrame, firstFrame + f0.size()) 的预填有效 F0，
// 函数原地写入与整曲线填隙在该窗口上逐位一致的切片结果。frameCount 是整条曲线的
// 帧域长度（擦除区间与 run 边界都以它为界）；窗口外锚点由 effectiveF0At(全局帧号)
// 读取，只在本 run 内扫到最近锚点或 run 边界为止，不分配整条曲线长度的缓冲。
template <typename EffectiveF0At>
inline void fillF0GapsForVocoder(std::vector<float>& f0,
                                 int firstFrame,
                                 const std::vector<F0FrameRange>& erasedRanges,
                                 int frameCount,
                                 EffectiveF0At&& effectiveF0At)
{
    // 快照写入时 erasedRanges 已被 mergeFrameRanges 归一化；本函数仍保留对
    // 非降序输入（含相邻/重叠区间）的并集扫描，不做运行期归并。
    assert(std::is_sorted(erasedRanges.begin(), erasedRanges.end(),
                          [](const F0FrameRange& a, const F0FrameRange& b) {
                              return a.startFrame < b.startFrame;
                          }));
    const int windowSize = static_cast<int>(f0.size());
    if (windowSize <= 0)
        return;
    const int windowStart = firstFrame;
    const int windowEnd = firstFrame + windowSize;
    assert(windowStart >= 0 && windowEnd <= frameCount);

    // 窗口起点前最后一个被擦除帧：窗口首帧未被擦除时，其所在 run 的左边界是它 + 1。
    int lastErasedBeforeWindow = -1;
    for (const auto& range : erasedRanges)
    {
        if (range.startFrame >= windowStart)
            break;
        const int start = std::max(0, range.startFrame);
        const int end = std::min(windowStart, std::min(frameCount, range.endFrameExclusive));
        if (end > start)
            lastErasedBeforeWindow = std::max(lastErasedBeforeWindow, end - 1);
    }
    const int windowRunStart = lastErasedBeforeWindow + 1;

    // 有序区间并集的前向扫描：coverEnd 是所有 startFrame <= frame 的区间中最大的右端。
    size_t nextRange = 0;
    int coverEnd = 0;
    const auto advanceCoverage = [&](int frame) {
        while (nextRange < erasedRanges.size() && erasedRanges[nextRange].startFrame <= frame)
        {
            coverEnd = std::max(coverEnd, erasedRanges[nextRange].endFrameExclusive);
            ++nextRange;
        }
    };

    int frame = windowStart;
    while (frame < windowEnd)
    {
        advanceCoverage(frame);
        if (coverEnd > frame)
        {
            f0[static_cast<size_t>(frame - windowStart)] = 0.0f;
            ++frame;
            continue;
        }

        const int runWindowStart = frame;
        int runWindowEnd = frame;
        while (runWindowEnd < windowEnd)
        {
            advanceCoverage(runWindowEnd);
            if (coverEnd > runWindowEnd)
                break;
            ++runWindowEnd;
        }
        const int runStart = runWindowStart == windowStart ? windowRunStart : runWindowStart;

        // 窗口外左锚：只在同一 run 内扫到最近 voiced 或 run 边界。
        // 窗口首帧已 voiced 时，本轮首帧就会成为左锚；跳过回扫，避免窗口落在
        // 长 voiced run 中段时每次渲染都 O(run) 回扫到 run 起点。
        int leftAnchor = -1;
        float leftAnchorValue = 0.0f;
        if (!(f0[0] > 0.0f))
        {
            for (int f = windowStart - 1; f >= runStart; --f)
            {
                const float value = effectiveF0At(f);
                if (value > 0.0f)
                {
                    leftAnchor = f;
                    leftAnchorValue = value;
                    break;
                }
            }
        }

        // 窗口外右锚：仅当 run 延续到窗口尾之后时，在同一 run 内扫到最近 voiced 或 run 边界。
        // 窗口末帧已 voiced 时不会在窗口内留下需要右锚的零帧，跳过前向扫描。
        int rightAnchor = -1;
        float rightAnchorValue = 0.0f;
        if (runWindowEnd == windowEnd && windowEnd < frameCount
            && !(f0[static_cast<size_t>(windowSize - 1)] > 0.0f))
        {
            for (int f = windowEnd; f < frameCount; ++f)
            {
                advanceCoverage(f);
                if (coverEnd > f)
                    break;
                const float value = effectiveF0At(f);
                if (value > 0.0f)
                {
                    rightAnchor = f;
                    rightAnchorValue = value;
                    break;
                }
            }
        }

        const auto findNextVoiced = [&](int from) {
            for (int f = from; f < runWindowEnd; ++f)
                if (f0[static_cast<size_t>(f - windowStart)] > 0.0f)
                    return f;
            return -1;
        };

        int prevAnchor = leftAnchor;
        float prevValue = leftAnchorValue;
        int nextAnchor = findNextVoiced(runWindowStart);
        for (int f = runWindowStart; f < runWindowEnd; ++f)
        {
            const auto index = static_cast<size_t>(f - windowStart);
            const float current = f0[index];
            if (current > 0.0f)
            {
                prevAnchor = f;
                prevValue = current;
                nextAnchor = findNextVoiced(f + 1);
                continue;
            }
            const int rightFrame = nextAnchor >= 0 ? nextAnchor : rightAnchor;
            const float rightValue = nextAnchor >= 0
                ? f0[static_cast<size_t>(nextAnchor - windowStart)]
                : rightAnchorValue;
            if (prevAnchor >= 0 && rightFrame >= 0)
            {
                const float t = static_cast<float>(f - prevAnchor)
                    / static_cast<float>(rightFrame - prevAnchor);
                f0[index] = std::pow(2.0f,
                    std::log2(prevValue) * (1.0f - t)
                    + std::log2(rightValue) * t);
            }
            else if (prevAnchor >= 0)
            {
                f0[index] = prevValue;
            }
            else if (rightFrame >= 0)
            {
                f0[index] = rightValue;
            }
        }
        frame = runWindowEnd;
    }
}

}
