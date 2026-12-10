#pragma once

namespace OpenTune::PianoRollInteractionPolicy {

// 时间轴 seek 带：ruler 本身 + 其下方 20px。带内按下只重定位播放头，
// 不落锚点、不显示编辑光标、不画橡皮筋。命中判据只此一份。
constexpr int kTimelineSeekBandExtensionPx = 20;

// 拖拽死区（像素）：指针移动超过它才从「按下」转为真正拖拽。
// 组件触摸手势与 ToolHandler 的拖拽判定共用这一份。
constexpr int kDragThresholdPx = 5;

inline bool isTimelineSeekZone(int x, int y, int contentOriginY, int contentStartX) noexcept
{
    return y < contentOriginY + kTimelineSeekBandExtensionPx && x >= contentStartX;
}

} // namespace OpenTune::PianoRollInteractionPolicy
