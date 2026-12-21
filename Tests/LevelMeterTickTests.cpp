#include "Standalone/UI/TrackPanelComponent.h"

#include <cstdio>
#include <type_traits>

#include "TestAssert.h"

using OpenTune::CircularLevelMeter;
using OpenTune::TestSupport::nearlyEqual;

// UI-07：电平表不再自带节拍。它不再是 juce::Timer，唯一节拍由 TrackPanelComponent 驱动。
// 这是编译期可验证的所有权事实，若有人重新给电平表加 timer，此断言会直接编译失败。
static_assert(!std::is_base_of_v<juce::Timer, CircularLevelMeter>,
              "CircularLevelMeter must not own a timer; the panel's shared tick drives advance()");

namespace {

// 旧 30Hz timerCallback 的逐值参考实现（平滑衰减语义）。
float legacyTimerStep(float current, float target)
{
    if (current < target)
        return target;
    return current * 0.85f + target * 0.15f;
}

// 共享 advance() 的数值衰减必须与旧 timerCallback 逐值相等。
void testAdvanceMatchesLegacyTimerDecay()
{
    CircularLevelMeter meter;

    // 首次推进：current(-60) < target(+6)，吸附到目标。
    meter.setLevel(6.0f);
    meter.advance();
    check(nearlyEqual(meter.getCurrentLevel(), 6.0f, 1e-6),
          "advance snaps up to target exactly like legacy timerCallback");

    // 目标降到 -60dB，逐步衰减，每一步与参考公式逐值相等。
    meter.setLevel(-60.0f);
    float expected = 6.0f;
    for (int i = 0; i < 128; ++i)
    {
        expected = legacyTimerStep(expected, -60.0f);
        meter.advance();
        if (!check(nearlyEqual(meter.getCurrentLevel(), expected, 1e-4),
                   "advance decay matches legacy timerCallback at every tick"))
            break;
    }
}

// setLevel 的目标钳位语义保持不变（[-60, +6]）。
void testSetLevelClampsTarget()
{
    CircularLevelMeter meter;
    meter.setLevel(100.0f);
    meter.advance();
    check(nearlyEqual(meter.getCurrentLevel(), 6.0f, 1e-6), "setLevel clamps target to +6dB");
}

} // namespace

int main()
{
    testAdvanceMatchesLegacyTimerDecay();
    testSetLevelClampsTarget();

    if (failures != 0)
    {
        std::fprintf(stderr, "%d level meter tick checks failed\n", failures);
        return 1;
    }

    std::printf("LevelMeterTickTests passed\n");
    return 0;
}
