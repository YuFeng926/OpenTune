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

static void testPendingSeekHoldsUntilHostMatches()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 12.5;
    in.host.canonicalTimeSeconds = 1.0;
    in.issuedAtSeconds = 10.0;
    in.nowSeconds = 10.2;
    in.pendingEpoch = 4;
    in.host.presentationEpoch = 9;
    in.hostBound = true;
    in.hostTimeAtGestureSeconds = 1.0;

    const auto held = PendingSeekPolicy::evaluate(in);
    check(held.holdPending && !held.clearPending,
          "a playing host that has not reached the seek stays on the pending time");
    check(held.paintSeconds == 12.5, "a held pending seek paints the gesture target");

    in.host.canonicalTimeSeconds = 12.53;
    const auto matched = PendingSeekPolicy::evaluate(in);
    check(!matched.holdPending && matched.clearPending,
          "host time within tolerance after a new observation clears the pending seek");

    in.host.canonicalTimeSeconds = 12.5;
    in.host.presentationEpoch = in.pendingEpoch;
    const auto sameEpoch = PendingSeekPolicy::evaluate(in);
    check(sameEpoch.holdPending && !sameEpoch.clearPending,
          "the observation captured before the request does not count as host confirmation");
}

// 确认帧与判据同源：绘制值就是判据里那份观测的 canonical 秒，未经取整或回填。
static void testConfirmationPaintsObservationCanonical()
{
    const double observed = 12.531234567890123;

    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 12.5;
    in.host.canonicalTimeSeconds = observed;
    in.host.presentationEpoch = 9;
    in.pendingEpoch = 4;
    in.hostTimeAtGestureSeconds = 1.0;
    in.issuedAtSeconds = 10.0;
    in.nowSeconds = 10.1;
    in.hostBound = true;

    const auto confirmed = PendingSeekPolicy::evaluate(in);
    check(confirmed.clearPending && !confirmed.holdPending, "a host within tolerance confirms");
    check(confirmed.paintSeconds == observed,
          "the confirmation frame paints the observation's canonical seconds exactly");

    // Inside the 0.05 s tolerance on both sides of the gesture target.
    in.host.canonicalTimeSeconds = 12.5 + 0.049;
    check(PendingSeekPolicy::evaluate(in).clearPending,
          "host arriving late inside the tolerance confirms");
    in.host.canonicalTimeSeconds = 12.5 - 0.049;
    check(PendingSeekPolicy::evaluate(in).clearPending,
          "host arriving early inside the tolerance confirms");

    in.host.canonicalTimeSeconds = 12.5 - PendingSeekPolicy::matchToleranceSeconds - 0.001;
    const auto justOutside = PendingSeekPolicy::evaluate(in);
    check(justOutside.holdPending && !justOutside.clearPending,
          "a host outside the tolerance keeps the pending seek");
    check(justOutside.paintSeconds == 12.5, "an unconfirmed frame keeps painting the gesture target");
}

static void testPendingSeekDeadline()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 4.0;
    in.host.canonicalTimeSeconds = 0.0;
    in.issuedAtSeconds = 1.0;
    in.nowSeconds = 1.0 + PendingSeekPolicy::holdDeadlineSeconds - 0.01;
    in.pendingEpoch = 1;
    in.host.presentationEpoch = 8;
    in.hostBound = true;
    in.hostTimeAtGestureSeconds = 0.0;

    const auto held = PendingSeekPolicy::evaluate(in);
    check(held.holdPending && !held.clearPending, "pending seek holds inside the deadline");

    in.nowSeconds = 1.0 + PendingSeekPolicy::holdDeadlineSeconds;
    in.hostBound = true;
    const auto expired = PendingSeekPolicy::evaluate(in);
    check(expired.holdPending && expired.detachFromHost && !expired.clearPending,
          "an ignored host seek stays on the edit cursor");

    in.pendingTimeSeconds = -1.0;
    const auto idle = PendingSeekPolicy::evaluate(in);
    check(!idle.holdPending && !idle.clearPending, "no pending seek is a no-op");
}

static void testLocalEditCursor()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 8.0;
    in.host.canonicalTimeSeconds = 1.0;
    in.hostTimeAtGestureSeconds = 1.0;
    in.pendingEpoch = 2;
    in.host.presentationEpoch = 6;
    in.hostBound = false;

    const auto held = PendingSeekPolicy::evaluate(in);
    check(held.holdPending && !held.clearPending,
          "a host that cannot seek keeps the in-plugin edit cursor");

    in.host.canonicalTimeSeconds = 8.02;
    const auto landed = PendingSeekPolicy::evaluate(in);
    check(landed.clearPending, "the edit cursor follows once the host lands on it");
    check(landed.paintSeconds == 8.02, "the landing frame paints the observation's canonical seconds");

    in.host.canonicalTimeSeconds = 3.5;
    in.hostTimeAtGestureSeconds = 1.0;
    const auto moved = PendingSeekPolicy::evaluate(in);
    check(moved.clearPending && !moved.holdPending,
          "moving the DAW playhead releases the local edit cursor");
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

static void testHostStopClearsPendingSeek()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 12.5;
    in.host.canonicalTimeSeconds = 1.0;
    in.hostTimeAtGestureSeconds = 1.0;
    in.issuedAtSeconds = 10.0;
    in.nowSeconds = 10.0 + PendingSeekPolicy::holdDeadlineSeconds + 0.01;
    in.pendingEpoch = 4;
    in.host.presentationEpoch = 9;
    in.hostBound = true;
    in.hostWasPlayingAtGesture = true;
    in.host.isPlaying = false;

    const auto decision = PendingSeekPolicy::evaluate(in);
    check(decision.clearPending && !decision.holdPending,
          "a host that stopped before reaching the seek drops the pending time");
}

static void testNearTargetBeatsHostStop()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 12.5;
    in.host.canonicalTimeSeconds = 12.53;
    in.hostTimeAtGestureSeconds = 1.0;
    in.issuedAtSeconds = 10.0;
    in.nowSeconds = 10.0 + PendingSeekPolicy::holdDeadlineSeconds + 1.0;
    in.pendingEpoch = 4;
    in.host.presentationEpoch = 9;
    in.hostBound = true;
    in.hostWasPlayingAtGesture = true;
    in.host.isPlaying = false;

    const auto decision = PendingSeekPolicy::evaluate(in);
    check(decision.clearPending, "a host that landed on the seek clears it even after stopping");
}

static void testStoppedSeekHoldsPastDeadline()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 12.5;
    in.host.canonicalTimeSeconds = 1.0;
    in.hostTimeAtGestureSeconds = 1.0;
    in.issuedAtSeconds = 10.0;
    in.nowSeconds = 10.0 + PendingSeekPolicy::holdDeadlineSeconds + 1.0;
    in.pendingEpoch = 4;
    in.host.presentationEpoch = 9;
    in.hostBound = true;
    in.hostWasPlayingAtGesture = false;
    in.host.isPlaying = false;

    const auto decision = PendingSeekPolicy::evaluate(in);
    check(decision.holdPending && decision.detachFromHost && !decision.clearPending,
          "a seek issued while stopped keeps the edit cursor past the deadline");
}

static void testPlayingSeekHoldsPastDeadline()
{
    PendingSeekPolicy::Input in;
    in.pendingTimeSeconds = 12.5;
    in.host.canonicalTimeSeconds = 1.0;
    in.hostTimeAtGestureSeconds = 1.0;
    in.issuedAtSeconds = 10.0;
    in.nowSeconds = 10.0 + PendingSeekPolicy::holdDeadlineSeconds + 1.0;
    in.pendingEpoch = 4;
    in.host.presentationEpoch = 9;
    in.hostBound = true;
    in.hostWasPlayingAtGesture = true;
    in.host.isPlaying = true;

    const auto decision = PendingSeekPolicy::evaluate(in);
    check(decision.holdPending && decision.detachFromHost && !decision.clearPending,
          "a still playing host keeps the edit cursor past the deadline");
}

int main()
{
    testPendingSeekHoldsUntilHostMatches();
    testConfirmationPaintsObservationCanonical();
    testPendingSeekDeadline();
    testLocalEditCursor();
    testLogicRestartRule();
    testPreviewReplacesCommittedIntent();
    testCommittedSeekPlans();
    testPlainSeekRequests();
    testWholeBatchNeedsEveryInterface();
    testTransportLogFields();
    testHostStopClearsPendingSeek();
    testNearTargetBeatsHostStop();
    testStoppedSeekHoldsPastDeadline();
    testPlayingSeekHoldsPastDeadline();

    if (failures == 0)
    {
        std::puts("All host transport tests passed.");
        return 0;
    }

    std::fprintf(stderr, "%d test(s) FAILED.\n", failures);
    return 1;
}
