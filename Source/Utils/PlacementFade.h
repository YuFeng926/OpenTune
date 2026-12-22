#pragma once

#include <algorithm>

namespace OpenTune {

/** placement 是否存在淡变：两侧都 <= 0 时增益恒为 1.0f，调用方以此跳过淡变时间计算。 */
inline bool placementHasFade(double fadeInSeconds, double fadeOutSeconds) noexcept
{
    return fadeInSeconds > 0.0 || fadeOutSeconds > 0.0;
}

inline float placementFadeGain(double timeInPlacement,
                               double placementDurationSeconds,
                               double fadeInSeconds,
                               double fadeOutSeconds) noexcept
{
    if (!placementHasFade(fadeInSeconds, fadeOutSeconds))
        return 1.0f;
    timeInPlacement = std::clamp(timeInPlacement, 0.0, placementDurationSeconds);
    double gain = 1.0;
    if (fadeInSeconds > 0.0 && timeInPlacement < fadeInSeconds)
        gain *= timeInPlacement / fadeInSeconds;
    if (fadeOutSeconds > 0.0
        && timeInPlacement >= placementDurationSeconds - fadeOutSeconds)
        gain *= (placementDurationSeconds - timeInPlacement) / fadeOutSeconds;
    return static_cast<float>(gain);
}

} // namespace OpenTune
