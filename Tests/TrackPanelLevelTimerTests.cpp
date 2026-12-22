#include "Standalone/UI/TrackPanelComponent.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cstdio>
#include <functional>

#include "TestAssert.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#elif JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD
namespace juce::detail {
// 与 ARALifecycleContractTests 相同的 JUCE 8 消息泵驱动：只派发队列，不结束分发循环。
bool dispatchNextMessageOnSystemQueue(bool returnIfNoPendingMessages);
}
#endif

namespace OpenTune {

// 测试专用观测探针：只转发既有私有入口（timer 状态、共享节拍回调、轨道电平），
// 不复制任何显示判定或衰减逻辑。
struct TrackPanelLevelTimerTestProbe
{
    static bool isTimerRunning(const TrackPanelComponent& panel)
    {
        return panel.isTimerRunning();
    }

    static void timerCallback(TrackPanelComponent& panel)
    {
        panel.timerCallback();
    }

    static float trackLevel(const TrackPanelComponent& panel, int trackId)
    {
        return panel.tracks_[trackId].levelMeter.getCurrentLevel();
    }
};

} // namespace OpenTune

using OpenTune::TrackPanelComponent;
using OpenTune::TrackPanelLevelTimerTestProbe;
using OpenTune::TestSupport::nearlyEqual;

namespace {

// 泵真实消息队列直到条件成立或超时；最小化/恢复由系统 WM_SIZE 异步送达。
bool pumpUntil(const std::function<bool()>& condition, int maxMilliseconds)
{
    const double deadline = juce::Time::getMillisecondCounterHiRes() + static_cast<double>(maxMilliseconds);
    for (;;)
    {
        if (condition())
            return true;
        if (juce::Time::getMillisecondCounterHiRes() >= deadline)
            return condition();
       #if defined(__APPLE__)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
       #elif JUCE_WINDOWS || JUCE_LINUX || JUCE_BSD
        if (!juce::detail::dispatchNextMessageOnSystemQueue(true))
            juce::Thread::sleep(1);
       #endif
    }
}

// 临时顶层窗口（真实 peer）+ 父容器 + 轨道面板；覆盖父容器隐藏与顶层最小化两条链路。
struct TrackPanelWindowFixture
{
    TrackPanelWindowFixture()
    {
        window.setSize(400, 300);
        window.addAndMakeVisible(parent);
        parent.setBounds(0, 0, 400, 300);
        parent.addAndMakeVisible(panel);
        panel.setBounds(0, 0, 200, 200);

        window.addToDesktop(juce::ComponentPeer::windowIsTemporary);
        window.setVisible(true);
    }

    ~TrackPanelWindowFixture()
    {
        window.setVisible(false);
        window.removeFromDesktop();
    }

    juce::Component window;
    juce::Component parent;
    TrackPanelComponent panel;
};

// 1) 父容器 setVisible 驱动面板 timer 停/起。
void testParentContainerVisibilityDrivesTimer()
{
    TrackPanelWindowFixture fixture;

    check(fixture.panel.isShowing(), "panel is showing inside a visible parent/window");
    check(TrackPanelLevelTimerTestProbe::isTimerRunning(fixture.panel),
          "level timer runs while the panel is showing");

    fixture.parent.setVisible(false);
    check(!fixture.panel.isShowing(), "hidden parent container makes the panel not showing");
    check(!TrackPanelLevelTimerTestProbe::isTimerRunning(fixture.panel),
          "level timer stops when the parent container is hidden");

    fixture.parent.setVisible(true);
    check(fixture.panel.isShowing(), "showing the parent container shows the panel");
    check(TrackPanelLevelTimerTestProbe::isTimerRunning(fixture.panel),
          "level timer restarts when the parent container is shown");
}

// 2) 面板自身 setVisible 驱动 timer 停/起。
void testPanelVisibilityDrivesTimer()
{
    TrackPanelWindowFixture fixture;

    fixture.panel.setVisible(false);
    check(!fixture.panel.isShowing(), "panel hiding itself makes it not showing");
    check(!TrackPanelLevelTimerTestProbe::isTimerRunning(fixture.panel),
          "level timer stops when the panel hides itself");

    fixture.panel.setVisible(true);
    check(fixture.panel.isShowing(), "panel showing itself makes it showing");
    check(TrackPanelLevelTimerTestProbe::isTimerRunning(fixture.panel),
          "level timer restarts when the panel shows itself");
}

// 3) 顶层 peer 最小化/恢复通过顶层可见性通知驱动 timer。
void testTopLevelMinimiseDrivesTimer()
{
    TrackPanelWindowFixture fixture;
    auto* peer = fixture.window.getPeer();
    if (!check(peer != nullptr, "temporary top-level window has a real peer"))
        return;

    check(TrackPanelLevelTimerTestProbe::isTimerRunning(fixture.panel),
          "level timer runs before minimizing the top-level window");

    peer->setMinimised(true);
    const bool minimised = pumpUntil([&]
    {
        return peer->isMinimised()
            && !fixture.panel.isShowing()
            && !TrackPanelLevelTimerTestProbe::isTimerRunning(fixture.panel);
    }, 3000);
    check(minimised, "minimized top-level peer makes the panel not showing and stops the timer");
    check(fixture.panel.isShowing() == !peer->isMinimised(),
          "panel isShowing matches the top-level peer minimized state");

    peer->setMinimised(false);
    const bool restored = pumpUntil([&]
    {
        return !peer->isMinimised()
            && fixture.panel.isShowing()
            && TrackPanelLevelTimerTestProbe::isTimerRunning(fixture.panel);
    }, 3000);
    check(restored, "restored top-level peer makes the panel showing and restarts the timer");
}

// 4) 隐藏轨道电平冻结，可见轨道按共享节拍推进。
void testHiddenTrackLevelFrozenWhileVisibleTrackAdvances()
{
    TrackPanelComponent panel;
    panel.setVisibleTrackCount(1);
    panel.setTrackLevel(0, 0.0f);
    panel.setTrackLevel(1, 6.0f);

    TrackPanelLevelTimerTestProbe::timerCallback(panel);
    check(nearlyEqual(TrackPanelLevelTimerTestProbe::trackLevel(panel, 0), 0.0f, 1e-6),
          "visible track advances toward its target on the shared tick");
    check(nearlyEqual(TrackPanelLevelTimerTestProbe::trackLevel(panel, 1), -60.0f, 1e-6),
          "hidden track level stays frozen on the shared tick");

    panel.setTrackLevel(0, -60.0f);
    TrackPanelLevelTimerTestProbe::timerCallback(panel);
    check(nearlyEqual(TrackPanelLevelTimerTestProbe::trackLevel(panel, 0), -9.0f, 1e-4),
          "visible track keeps decaying on the next shared tick");
    check(nearlyEqual(TrackPanelLevelTimerTestProbe::trackLevel(panel, 1), -60.0f, 1e-6),
          "hidden track level remains frozen after another shared tick");
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;

    testParentContainerVisibilityDrivesTimer();
    testPanelVisibilityDrivesTimer();
    testTopLevelMinimiseDrivesTimer();
    testHiddenTrackLevelFrozenWhileVisibleTrackAdvances();

    if (failures != 0)
    {
        std::fprintf(stderr, "%d track panel level timer checks failed\n", failures);
        return 1;
    }

    std::printf("TrackPanelLevelTimerTests passed\n");
    return 0;
}
