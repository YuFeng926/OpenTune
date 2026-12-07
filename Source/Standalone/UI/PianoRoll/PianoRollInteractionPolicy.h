#pragma once

namespace OpenTune::PianoRollInteractionPolicy {

// 时间轴 seek 带：ruler 本身 + 其下方 20px。带内按下只重定位播放头，
// 不落锚点、不显示编辑光标、不画橡皮筋。命中判据只此一份。
constexpr int kTimelineSeekBandExtensionPx = 20;

inline bool isTimelineSeekZone(int x, int y, int contentOriginY, int contentStartX) noexcept
{
    return y < contentOriginY + kTimelineSeekBandExtensionPx && x >= contentStartX;
}

} // namespace OpenTune::PianoRollInteractionPolicy
