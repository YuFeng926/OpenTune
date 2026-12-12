#include "../Source/Utils/PendingSeekPolicy.h"

#include <cstdio>

using namespace OpenTune;

#include "TestAssert.h"

// 停播 + 宿主未动：本地编辑光标继续上屏，不判定宿主是否接受请求。
static void testPendingHoldsWhileHostStopped()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 12.5;
    in.hostTimeAtGestureSeconds = 1.0;
    in.host = {1.0, false};

    const auto held = PendingSeekPolicy::evaluate(in);
    check(!held.clearPending, "a stopped host that has not moved keeps the local edit cursor");
    check(held.paintSeconds == 12.5, "a held seek paints the gesture target");
}

// 起播即交还：位置一动不动，只翻转播放态，画面当帧归宿主。
static void testHostPlaybackTakesOver()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 10.0;
    in.hostTimeAtGestureSeconds = 8.0;
    in.host = {8.0, false};

    const auto held = PendingSeekPolicy::evaluate(in);
    check(!held.clearPending, "a stopped host at the gesture baseline keeps the local edit cursor");
    check(held.paintSeconds == 10.0, "the held frame paints the gesture target");

    // 同一个待处理落点、同一个位置，只翻转播放态：直接覆盖起播边沿。
    in.host = {8.0, true};
    const auto takeover = PendingSeekPolicy::evaluate(in);
    check(takeover.clearPending, "the play edge alone takes the frame back");
    check(takeover.paintSeconds == 8.0,
          "the takeover frame paints the observation's canonical seconds exactly");

    // 落在旧 ±0.05 s 确认窗口内的起播位置同样交还，绘制值是观测值而不是手势目标。
    in.host = {10.01, true};
    const auto insideWindow = PendingSeekPolicy::evaluate(in);
    check(insideWindow.clearPending, "a play edge inside the old tolerance window still takes over");
    check(insideWindow.paintSeconds == 10.01,
          "the takeover paints the observation, not the gesture target");

    in.host = {3.0, true};
    check(PendingSeekPolicy::evaluate(in).clearPending,
          "a playing host far from the target still takes over");
}

// 停播中宿主自己移动了位置（应用了请求或另行定位）：跟随宿主绝对秒。
static void testHostMoveWhileStoppedTakesOver()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 12.5;
    in.hostTimeAtGestureSeconds = 1.0;
    in.host = {1.0, false};
    check(!PendingSeekPolicy::evaluate(in).clearPending,
          "unchanged stopped position keeps the local edit cursor");

    in.host = {12.531, false};
    const auto landed = PendingSeekPolicy::evaluate(in);
    check(landed.clearPending, "the host landing clears the pending seek");
    check(landed.paintSeconds == 12.531, "the landing frame paints the observation's seconds");

    in.host = {3.5, false};
    check(PendingSeekPolicy::evaluate(in).clearPending,
          "moving the DAW playhead elsewhere releases the local edit cursor");
}

// 没有 pending 是空操作：调用方继续用呈现投影。
static void testNoPendingIsNoOp()
{
    PendingSeekPolicy::Input in;
    in.host = {5.0, true};

    const auto idle = PendingSeekPolicy::evaluate(in);
    check(!idle.clearPending, "no pending seek never clears");
}

int main()
{
    testPendingHoldsWhileHostStopped();
    testHostPlaybackTakesOver();
    testHostMoveWhileStoppedTakesOver();
    testNoPendingIsNoOp();

    if (failures == 0)
    {
        std::puts("All host transport tests passed.");
        return 0;
    }

    std::fprintf(stderr, "%d test(s) FAILED.\n", failures);
    return 1;
}
