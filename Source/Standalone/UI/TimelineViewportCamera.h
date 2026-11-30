#pragma once

namespace OpenTune {

/**
 * TimelineViewportCamera - 时间轴视口相机状态
 *
 * 一份相机取值：编排、钢琴卷帘与总览各自持有一份实例，切换视图时显式交接。
 * 两个视图从各自实例派生 scrollOffset/pixelsPerSecond，pps 域两侧独立。
 */
struct TimelineViewportCamera {
    static constexpr double kDefaultPixelsPerSecond = 100.0;

    double visibleStartSeconds = 0.0;  // 可见窗口的绝对起始时间（秒）
    double pixelsPerSecond = kDefaultPixelsPerSecond;    // 缩放级别（像素/秒）

    bool operator==(const TimelineViewportCamera& other) const noexcept {
        return visibleStartSeconds == other.visibleStartSeconds
            && pixelsPerSecond == other.pixelsPerSecond;
    }

    bool operator!=(const TimelineViewportCamera& other) const noexcept {
        return !(*this == other);
    }
};

} // namespace OpenTune