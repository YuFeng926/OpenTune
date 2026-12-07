#include "../Source/Utils/HostTransportCoalescer.h"
#include "../Source/Utils/PendingSeekPolicy.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace OpenTune;

static int failures = 0;

static void check(bool ok, const char* message)
{
    if (!ok)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

static bool isCall(const HostTransportCall& call, HostTransportCall::Kind kind, double seconds = 0.0)
{
    if (call.kind != kind)
        return false;
    if (kind == HostTransportCall::Kind::Seek)
        return call.seconds == seconds;
    return true;
}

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

static void testLogicRestartRule()
{
    check(logicCommitRestartsPlayback(true, true), "Logic restarts a committed seek while playing");
    check(!logicCommitRestartsPlayback(true, false), "Logic seeks in place while stopped");
    check(!logicCommitRestartsPlayback(false, true), "other hosts keep a plain seek while playing");
}

// 每次入口整条替换目标与意图：提交后紧跟的预览只发 Seek，旧提交的 Restart 不串到新目标。
static void testPreviewReplacesCommittedIntent()
{
    HostTransportCoalescer coalescer;
    coalescer.previewSeek(1.0);
    coalescer.previewSeek(2.0);
    coalescer.commitSeek(3.25, true);
    coalescer.previewSeek(4.5);

    const auto batch = coalescer.take();
    check(!coalescer.hasPending(), "take clears the coalescer");
    check(coalescer.take().empty(), "a second take is empty");
    check(!batch.seekIsCommit && !batch.restartIfPlaying,
          "a preview after a commit carries only the preview intent");

    const auto calls = planHostTransportCalls(batch);
    check(calls.size() == 1, "a preview after a commit emits one call");
    check(isCall(calls[0], HostTransportCall::Kind::Seek, 4.5), "latest preview target wins");
}

static void testCommittedSeekPlans()
{
    HostTransportCoalescer playing;
    playing.commitSeek(3.25, true);
    const auto restartCalls = planHostTransportCalls(playing.take());
    check(restartCalls.size() == 3, "Logic commit while playing is stop, seek, start");
    check(isCall(restartCalls[0], HostTransportCall::Kind::Stop), "restart stops first");
    check(isCall(restartCalls[1], HostTransportCall::Kind::Seek, 3.25), "restart seeks the target");
    check(isCall(restartCalls[2], HostTransportCall::Kind::Start), "restart resumes playback");
}

static void testPlainSeekRequests()
{
    HostTransportCoalescer preview;
    preview.previewSeek(8.0);
    const auto previewCalls = planHostTransportCalls(preview.take());
    check(previewCalls.size() == 1 && isCall(previewCalls[0], HostTransportCall::Kind::Seek, 8.0),
          "preview is a position request only");

    HostTransportCoalescer stopped;
    stopped.commitSeek(6.0, false);
    const auto stoppedCalls = planHostTransportCalls(stopped.take());
    check(stoppedCalls.size() == 1 && isCall(stoppedCalls[0], HostTransportCall::Kind::Seek, 6.0),
          "commit while stopped does not restart");
}

// 整批预校验：缺任一所需接口则整批拒绝（发出的唯一地点在 DC，拒绝时零调用）。
static void testWholeBatchNeedsEveryInterface()
{
    HostTransportCoalescer playing;
    playing.commitSeek(3.25, true);
    const auto restartPlan = planHostTransportCalls(playing.take());
    check(restartPlan.size() == 3, "restart plan needs three calls");

    const HostTransportCapabilities all { true, true, true };
    check(hostTransportPlanRejection(restartPlan, all) == HostTransportRejection::None,
          "a host exposing every interface accepts the whole plan");

    const HostTransportCapabilities noStop { false, true, true };
    check(hostTransportPlanRejection(restartPlan, noStop) == HostTransportRejection::MissingStop,
          "the rejection names the missing stop");

    const HostTransportCapabilities noStart { true, true, false };
    check(hostTransportPlanRejection(restartPlan, noStart) == HostTransportRejection::MissingStart,
          "the rejection names the missing start");

    HostTransportCoalescer preview;
    preview.previewSeek(4.5);
    const auto previewPlan = planHostTransportCalls(preview.take());
    const HostTransportCapabilities noSeek { true, false, true };
    check(hostTransportPlanRejection(previewPlan, noSeek) == HostTransportRejection::MissingSeek,
          "the rejection names the missing seek");
    check(hostTransportPlanRejection(previewPlan, all) == HostTransportRejection::None,
          "a preview only needs the seek interface");
}

// 计划序列：目标绝对秒、restart 意图与调用顺序同源。
static void testTransportLogFields()
{
    HostTransportCoalescer playing;
    playing.commitSeek(3.25, true);
    const auto batch = playing.take();
    const auto calls = planHostTransportCalls(batch);
    check(calls.size() == 3
              && calls[0].kind == HostTransportCall::Kind::Stop
              && calls[1].kind == HostTransportCall::Kind::Seek
              && calls[2].kind == HostTransportCall::Kind::Start,
          "the restart plan is stop,seek,start");
    check(batch.seekSeconds == 3.25 && batch.restartIfPlaying,
          "the plan carries the absolute target and restart intent");

    HostTransportCoalescer preview;
    preview.previewSeek(4.5);
    const auto previewCalls = planHostTransportCalls(preview.take());
    check(previewCalls.size() == 1
              && previewCalls[0].kind == HostTransportCall::Kind::Seek
              && previewCalls[0].seconds == 4.5,
          "a preview plans a single seek");
}

int main()
{
    testPendingHoldsWhileHostStopped();
    testHostPlaybackTakesOver();
    testHostMoveWhileStoppedTakesOver();
    testNoPendingIsNoOp();
    testLogicRestartRule();
    testPreviewReplacesCommittedIntent();
    testCommittedSeekPlans();
    testPlainSeekRequests();
    testWholeBatchNeedsEveryInterface();
    testTransportLogFields();

    if (failures == 0)
    {
        std::puts("All host transport tests passed.");
        return 0;
    }

    std::fprintf(stderr, "%d test(s) FAILED.\n", failures);
    return 1;
}
