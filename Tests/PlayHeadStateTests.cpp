// Tests/PlayHeadStateTests.cpp
//
// 波次 1（投影发布收敛）的纯头测试：只实例化 PlayHeadState /
// PlayHeadPresentationProjection，不实例化处理器、不起音频设备。
//
// 覆盖：从未发布、projectAt 公式与 horizon 夹取、零样本块、代际不符、
// 暂停回退、update() 四类输入、reset()、tryPublish 的三种拒绝/成功路径、
// 两个 ARA editor renderer 共享一个 state 的代际竞争、奇数序号窗口内的
// 读者一致性，以及「提前运行的 playback renderer」以 CAS 覆盖旧时间的现状。

#include "Utils/PlayHeadState.h"
#include "Utils/PendingSeekPolicy.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace {

int checks = 0;
int failures = 0;

void fail(const char* group, const char* what)
{
    std::fprintf(stderr, "FAIL [%s] %s\n", group, what);
    ++failures;
}

void expect(bool condition, const char* group, const char* what)
{
    ++checks;
    if (!condition)
        fail(group, what);
}

void expectNear(double actual, double expected, const char* group, const char* what)
{
    ++checks;
    if (std::abs(actual - expected) > 1e-12)
    {
        std::fprintf(stderr, "FAIL [%s] %s (expected %.17g, got %.17g)\n",
                     group, what, expected, actual);
        ++failures;
    }
}

void expectU64(uint64_t actual, uint64_t expected, const char* group, const char* what)
{
    ++checks;
    if (actual != expected)
    {
        std::fprintf(stderr, "FAIL [%s] %s (expected %llu, got %llu)\n", group, what,
                     static_cast<unsigned long long>(expected),
                     static_cast<unsigned long long>(actual));
        ++failures;
    }
}

using Projection = OpenTune::PlayHeadPresentationProjection;
using OptionalPosition = juce::Optional<juce::AudioPlayHead::PositionInfo>;

juce::AudioPlayHead::PositionInfo positionInfo(double timeSeconds, bool playing)
{
    juce::AudioPlayHead::PositionInfo info;
    info.setTimeInSeconds(timeSeconds);
    info.setIsPlaying(playing);
    return info;
}

// 1) 从未发布：快照无效，呈现读取回退到规范秒。
void testNeverPublished()
{
    OpenTune::PlayHeadState state;
    const Projection::Snapshot fresh = state.presentationProjection.load();
    expect(!fresh.valid, "1 never-published", "load() on a fresh projection is invalid");
    expectU64(state.presentationProjection.sequence.load(), 0, "1 never-published",
              "sequence stays 0 before the first publish");

    state.timeInSeconds.store(3.25, std::memory_order_relaxed);
    expectNear(state.getPresentedPositionAt(100.0), 3.25, "1 never-published",
               "paused state returns canonical seconds");

    state.isPlaying.store(true, std::memory_order_relaxed);
    expectNear(state.getPresentedPositionAt(100.0), 3.25, "1 never-published",
               "playing without an anchor returns canonical seconds");
}

// 2) 有效锚 + 播放：elapsed<=0 返回 anchor，否则 anchor+elapsed，夹到 horizon。
void testProjectionFormula()
{
    OpenTune::PlayHeadState state;
    state.timeInSeconds.store(10.0, std::memory_order_relaxed);
    state.isPlaying.store(true, std::memory_order_relaxed);
    const uint64_t epoch = state.presentationEpoch.load(std::memory_order_relaxed);
    state.presentationProjection.publish(10.0, 100.0, 12.0, epoch);

    const Projection::Snapshot snap = state.presentationProjection.load();
    expect(snap.valid, "2 projection", "published snapshot is valid");
    expectU64(snap.epoch, epoch, "2 projection", "snapshot carries the published epoch");
    expectNear(snap.projectAt(99.0), 10.0, "2 projection", "before anchorClock returns anchor");
    expectNear(snap.projectAt(100.0), 10.0, "2 projection", "at anchorClock returns anchor");
    expectNear(snap.projectAt(101.0), 11.0, "2 projection", "after anchorClock adds elapsed");
    expectNear(state.getPresentedPositionAt(100.5), 10.5, "2 projection",
               "presented read projects inside the block");
    expectNear(state.getPresentedPositionAt(110.0), 12.0, "2 projection",
               "presented read clamps at horizon");
}

// 3) 零样本块：horizon 等于当前位置，投影不前进。
void testZeroSampleBlock()
{
    OpenTune::PlayHeadState state;
    state.timeInSeconds.store(7.0, std::memory_order_relaxed);
    state.isPlaying.store(true, std::memory_order_relaxed);
    state.presentationProjection.publish(7.0, 200.0, 7.0,
                                         state.presentationEpoch.load(std::memory_order_relaxed));

    expectNear(state.presentationProjection.load().projectAt(201.0), 7.0, "3 zero-sample",
               "zero-sample block pins projection to its position");
    expectNear(state.getPresentedPositionAt(200.25), 7.0, "3 zero-sample",
               "presented read does not advance past a zero-sample horizon");
}

// 4) 代际不符：锚 epoch != presentationEpoch 时回退规范秒。
void testEpochMismatch()
{
    OpenTune::PlayHeadState state;
    state.timeInSeconds.store(4.0, std::memory_order_relaxed);
    state.isPlaying.store(true, std::memory_order_relaxed);
    state.presentationProjection.publish(4.0, 300.0, 4.5,
                                         state.presentationEpoch.load(std::memory_order_relaxed));
    state.presentationEpoch.fetch_add(1, std::memory_order_release);

    expectNear(state.getPresentedPositionAt(300.5), 4.0, "4 epoch-mismatch",
               "anchor from an older generation is ignored");
}

// 5) !isPlaying 时回退规范秒，即使锚有效且代际相符。
void testPausedFallsBack()
{
    OpenTune::PlayHeadState state;
    state.timeInSeconds.store(2.0, std::memory_order_relaxed);
    state.isPlaying.store(true, std::memory_order_relaxed);
    state.presentationProjection.publish(2.0, 400.0, 2.5,
                                         state.presentationEpoch.load(std::memory_order_relaxed));
    expectNear(state.getPresentedPositionAt(400.2), 2.2, "5 paused",
               "valid anchor projects while playing");

    state.isPlaying.store(false, std::memory_order_release);
    expectNear(state.getPresentedPositionAt(400.2), 2.0, "5 paused",
               "paused state returns canonical seconds despite a valid anchor");
}

// 6) update() 四类输入。
void testUpdate()
{
    OpenTune::PlayHeadState state;
    state.timeInSeconds.store(1.0, std::memory_order_relaxed);
    state.isPlaying.store(true, std::memory_order_relaxed);
    const uint64_t startEpoch = state.presentationEpoch.load(std::memory_order_relaxed);

    const auto empty = state.update(OptionalPosition{});
    expect(!empty.timeChanged, "6 update nullopt", "nullopt reports timeChanged=false");
    expectU64(empty.epoch, startEpoch, "6 update nullopt", "nullopt reports the current epoch");
    expectU64(state.presentationEpoch.load(std::memory_order_relaxed), startEpoch,
              "6 update nullopt", "nullopt does not bump the generation");
    expectNear(state.timeInSeconds.load(std::memory_order_relaxed), 1.0, "6 update nullopt",
               "nullopt keeps canonical time");
    expect(state.isPlaying.load(std::memory_order_relaxed), "6 update nullopt",
           "nullopt does not fake a stop");

    const auto sameTime = state.update(OptionalPosition{positionInfo(1.0, true)});
    expect(!sameTime.timeChanged, "6 update same-time", "same-time observation is not a change");
    expectU64(state.presentationEpoch.load(std::memory_order_relaxed), startEpoch,
              "6 update same-time", "same-time observation does not bump the generation");

    const auto changed = state.update(OptionalPosition{positionInfo(2.5, true)});
    expect(changed.timeChanged, "6 update changed-time", "new time reports timeChanged=true");
    expectU64(changed.epoch, startEpoch + 1, "6 update changed-time",
              "new time bumps the generation once");
    expectU64(state.presentationEpoch.load(std::memory_order_relaxed), startEpoch + 1,
              "6 update changed-time", "generation advanced in the state");
    expectNear(state.timeInSeconds.load(std::memory_order_relaxed), 2.5, "6 update changed-time",
               "canonical time advanced");

    juce::AudioPlayHead::PositionInfo noTime;
    noTime.setIsPlaying(false);
    const auto playFlip = state.update(OptionalPosition{noTime});
    expect(!playFlip.timeChanged, "6 update play-flip", "play-state flip is not a time change");
    expectU64(playFlip.epoch, startEpoch + 2, "6 update play-flip",
              "play-state flip bumps the generation");
    expectU64(state.presentationEpoch.load(std::memory_order_relaxed), startEpoch + 2,
              "6 update play-flip", "generation advanced in the state");
    expectNear(state.timeInSeconds.load(std::memory_order_relaxed), 2.5, "6 update play-flip",
               "play-state flip keeps canonical time");
    expect(!state.isPlaying.load(std::memory_order_relaxed), "6 update play-flip",
           "play-state flip wrote isPlaying");
}

// 7) reset()：清播放态、bump 代际、旧锚立即失效、规范秒保留。
void testReset()
{
    OpenTune::PlayHeadState state;
    state.timeInSeconds.store(2.0, std::memory_order_relaxed);
    state.isPlaying.store(true, std::memory_order_relaxed);
    state.presentationProjection.publish(2.0, 500.0, 2.5,
                                         state.presentationEpoch.load(std::memory_order_relaxed));
    expectNear(state.getPresentedPositionAt(500.2), 2.2, "7 reset", "anchor projects before reset");

    state.reset();
    expect(!state.isPlaying.load(std::memory_order_relaxed), "7 reset", "reset clears isPlaying");
    expectU64(state.presentationEpoch.load(std::memory_order_relaxed), 1, "7 reset",
              "reset bumps the presentation generation");
    expectNear(state.getPresentedPositionAt(500.2), 2.0, "7 reset",
               "reset invalidates the old anchor");
    expectNear(state.timeInSeconds.load(std::memory_order_relaxed), 2.0, "7 reset",
               "reset keeps canonical time");
}

// 8) tryPublish：奇数序号、旧代际、成功写入、同代际重复观测。
void testTryPublish()
{
    Projection projection;
    projection.publish(1.0, 10.0, 1.25, 1);
    const auto before = projection.load();
    expect(before.valid, "8 tryPublish", "single-writer publish yields a valid snapshot");

    // 手工构造写者活跃（奇数序号）窗口：tryPublish 必须立即拒绝且不写字段。
    projection.sequence.fetch_add(1, std::memory_order_acq_rel);
    const bool rejectedBusy = projection.tryPublish(9.0, 90.0, 9.5, 7);
    expect(!rejectedBusy, "8 tryPublish", "odd sequence rejects tryPublish");
    projection.sequence.fetch_add(1, std::memory_order_release);

    const auto afterBusy = projection.load();
    expect(afterBusy.valid, "8 tryPublish", "snapshot valid again after the writer leaves");
    expectNear(afterBusy.anchorPosition, before.anchorPosition, "8 tryPublish",
               "rejected tryPublish left anchorPosition untouched");
    expectNear(afterBusy.anchorClock, before.anchorClock, "8 tryPublish",
               "rejected tryPublish left anchorClock untouched");
    expectNear(afterBusy.horizon, before.horizon, "8 tryPublish",
               "rejected tryPublish left horizon untouched");
    expectU64(afterBusy.epoch, before.epoch, "8 tryPublish",
              "rejected tryPublish left anchorEpoch untouched");

    // 旧代际拒绝：锚仍是较新的那一份。
    projection.publish(2.0, 20.0, 2.5, 5);
    const bool rejectedStale = projection.tryPublish(3.0, 30.0, 3.5, 4);
    expect(!rejectedStale, "8 tryPublish", "older epoch is rejected");
    const auto afterStale = projection.load();
    expectNear(afterStale.anchorPosition, 2.0, "8 tryPublish",
               "stale writer did not overwrite the anchor position");
    expectU64(afterStale.epoch, 5, "8 tryPublish", "stale writer did not overwrite the epoch");

    // 成功写入 4 字段。
    const bool accepted = projection.tryPublish(3.0, 30.0, 3.5, 5);
    expect(accepted, "8 tryPublish", "current epoch is accepted");
    const auto written = projection.load();
    expect(written.valid, "8 tryPublish", "accepted tryPublish yields a valid snapshot");
    expectNear(written.anchorPosition, 3.0, "8 tryPublish", "accepted tryPublish wrote position");
    expectNear(written.anchorClock, 30.0, "8 tryPublish", "accepted tryPublish wrote clock");
    expectNear(written.horizon, 3.5, "8 tryPublish", "accepted tryPublish wrote horizon");
    expectU64(written.epoch, 5, "8 tryPublish", "accepted tryPublish wrote epoch");
    expectU64(projection.sequence.load() & 1u, 0, "8 tryPublish", "sequence is even after commit");

    // 同代际的重复观测仍成功，且不改变 anchorEpoch（同值去重由调用方的 timeChanged 完成）。
    const bool duplicate = projection.tryPublish(3.0, 31.0, 3.5, 5);
    expect(duplicate, "8 tryPublish", "same-epoch observation is accepted");
    expectU64(projection.load().epoch, 5, "8 tryPublish",
              "same-epoch observation keeps anchorEpoch");
    expectNear(projection.load().anchorClock, 31.0, "8 tryPublish",
               "same-epoch observation refreshed the anchor clock");
}

// 9) 两个 ARA editor renderer 共享一个 state：旧代际写者被拒，同代际竞争允许。
void testTwoAraEditorRenderers()
{
    OpenTune::PlayHeadState shared;
    shared.presentationEpoch.store(5, std::memory_order_relaxed);
    shared.timeInSeconds.store(6.0, std::memory_order_relaxed);
    shared.isPlaying.store(true, std::memory_order_relaxed);

    const bool writerA = shared.presentationProjection.tryPublish(6.0, 500.0, 6.1, 5);
    expect(writerA, "9 two-renderers", "writer A publishes the current generation");

    const bool writerBStale = shared.presentationProjection.tryPublish(5.9, 500.1, 6.0, 4);
    expect(!writerBStale, "9 two-renderers", "writer B with an older epoch is rejected");
    const auto afterStale = shared.presentationProjection.load();
    expectNear(afterStale.anchorPosition, 6.0, "9 two-renderers",
               "anchor still carries writer A's position");
    expectNear(afterStale.anchorClock, 500.0, "9 two-renderers",
               "anchor still carries writer A's clock");

    const bool writerBSameEpoch = shared.presentationProjection.tryPublish(6.0, 500.2, 6.1, 5);
    expect(writerBSameEpoch, "9 two-renderers",
           "same-generation competition from writer B is allowed");

    const auto finalSnap = shared.presentationProjection.load();
    expect(finalSnap.valid, "9 two-renderers", "shared snapshot is complete and valid");
    expectNear(finalSnap.anchorPosition, 6.0, "9 two-renderers", "position after writer B");
    expectNear(finalSnap.anchorClock, 500.2, "9 two-renderers", "clock after writer B");
    expectNear(finalSnap.horizon, 6.1, "9 two-renderers", "horizon after writer B");
    expectU64(finalSnap.epoch, 5, "9 two-renderers", "epoch after writer B");
    expectU64(shared.presentationProjection.sequence.load() & 1u, 0, "9 two-renderers",
              "sequence is even after both writers");
    expectNear(shared.getPresentedPositionAt(500.3), 6.1, "9 two-renderers",
               "presented read clamps to the latest shared horizon");
}

// 10) 读者并发一致性：奇数序号窗口内 load() 不得返回有效快照。
void testReaderNeverObservesWriterWindow()
{
    Projection projection;
    projection.publish(4.0, 40.0, 4.5, 0);

    std::atomic<bool> readerDone { false };
    std::atomic<bool> readerValid { false };
    double readerPosition = -1.0;

    projection.sequence.fetch_add(1, std::memory_order_acq_rel);  // open writer window

    std::thread reader([&] {
        const auto snap = projection.load();  // must block until the window closes
        readerPosition = snap.anchorPosition;
        readerValid.store(snap.valid, std::memory_order_relaxed);
        readerDone.store(true, std::memory_order_relaxed);
    });

    // 窗口仍打开时，读者只能原地重试，绝不能带着快照返回。
    const bool returnedInsideWindow = readerDone.load(std::memory_order_relaxed);
    expect(!returnedInsideWindow, "10 reader-consistency",
           "load() does not return a snapshot while the sequence is odd");

    projection.sequence.fetch_add(1, std::memory_order_release);  // close writer window
    reader.join();

    expect(readerValid.load(std::memory_order_relaxed), "10 reader-consistency",
           "load() returns a valid snapshot after the window closes");
    expectNear(readerPosition, 4.0, "10 reader-consistency",
               "snapshot holds the pre-window anchor position");
}

// 11) 「提前运行的 playback renderer」：观测时间早于当前规范秒时，update() 仍以 CAS
//     写入更早的值（不因回退而拒绝）。这是被固定的现状行为，不是新规则。
void testEarlyPlaybackRendererObservation()
{
    OpenTune::PlayHeadState state;
    const auto first = state.update(OptionalPosition{positionInfo(5.0, true)});
    expect(first.timeChanged, "11 early-renderer", "first observation advances canonical time");
    expectNear(state.getCanonicalPositionSeconds(), 5.0, "11 early-renderer",
               "canonical time is 5.0 before the early observation");

    const auto early = state.update(OptionalPosition{positionInfo(4.9, true)});
    expect(early.timeChanged, "11 early-renderer",
           "an earlier observation is still reported as a time change");
    expectNear(state.getCanonicalPositionSeconds(), 4.9, "11 early-renderer",
               "CAS writes the earlier observation (recorded behavior, not a new rule)");
    expect(state.isPlaying.load(std::memory_order_relaxed), "11 early-renderer",
           "early observation leaves the play state as observed");
}

// 12) 播放头同帧确认：判据与绘制共用一次读齐的宿主观测（canonical / epoch /
//     isPlaying），确认帧绘制该观测的 canonical，而不是判据之前预读的呈现投影。
void testPendingSeekConfirmationFrame()
{
    using Observation = OpenTune::PendingSeekPolicy::HostObservation;
    using Policy = OpenTune::PendingSeekPolicy;

    OpenTune::PlayHeadState state;
    state.timeInSeconds.store(3.0, std::memory_order_relaxed);
    state.isPlaying.store(true, std::memory_order_relaxed);

    // 手势发起：待确认目标 8.0 s，记录手势时刻的代际。
    const uint64_t gestureEpoch = state.presentationEpoch.load(std::memory_order_relaxed);
    Policy::Input in;
    in.pendingTimeSeconds = 8.0;
    in.pendingEpoch = gestureEpoch;
    in.hostTimeAtGestureSeconds = 3.0;
    in.issuedAtSeconds = 10.0;
    in.nowSeconds = 10.02;
    in.hostBound = true;
    in.hostWasPlayingAtGesture = true;

    // 宿主跳到 8.0 s 并发布一个仍略微落后于本次观测的投影锚。
    state.timeInSeconds.store(8.0, std::memory_order_release);
    state.presentationEpoch.fetch_add(1, std::memory_order_release);
    state.presentationProjection.publish(7.9, 100.0, 8.0,
                                         state.presentationEpoch.load(std::memory_order_relaxed));
    const double revealedPresented = state.getPresentedPositionAt(100.02);
    expect(revealedPresented > 7.9 && revealedPresented < 8.0, "12 confirm",
           "the presented projection trails the host observation");

    const Observation observed{state.getCanonicalPositionSeconds(),
                               state.presentationEpoch.load(std::memory_order_acquire),
                               state.isPlaying.load(std::memory_order_acquire)};
    in.host = observed;
    const auto confirmed = Policy::evaluate(in);
    expect(confirmed.clearPending && !confirmed.holdPending, "12 confirm",
           "a host observation at the gesture target confirms the seek");
    expectNear(confirmed.paintSeconds, observed.canonicalTimeSeconds, "12 confirm",
               "the confirmation frame paints the observation's canonical seconds");
    expect(std::abs(confirmed.paintSeconds - revealedPresented) > 1e-9, "12 confirm",
           "the confirmation frame does not paint the pre-read presented projection");

    // 宿主早起 0.04 s（±0.05 s 契约内）同样按确认接受，绘制值仍是观测值。
    in.pendingTimeSeconds = 4.0;
    in.host.canonicalTimeSeconds = 3.96;
    const auto early = Policy::evaluate(in);
    expect(early.clearPending, "12 early", "a host arriving early inside the tolerance confirms");
    expectNear(early.paintSeconds, 3.96, "12 early",
               "the early confirmation paints the observation, not the target");

    // 宿主忽略请求：既有策略在截止后保持待确认并脱离宿主重基准。
    in.pendingTimeSeconds = 8.0;
    in.host.canonicalTimeSeconds = 3.0;
    in.nowSeconds = 10.0 + Policy::holdDeadlineSeconds + 1.0;
    const auto ignored = Policy::evaluate(in);
    expect(ignored.holdPending && ignored.detachFromHost && !ignored.clearPending,
           "12 ignored", "an ignored host seek keeps holding the edit cursor");
    expectNear(ignored.paintSeconds, 8.0, "12 ignored",
               "a held pending seek paints the gesture target");

    // 手势替换：新目标整条替换旧目标，旧目标上的观测不再确认新请求。
    in.pendingTimeSeconds = 12.0;
    in.pendingEpoch = in.host.presentationEpoch;
    in.host.presentationEpoch = in.pendingEpoch + 1;
    in.host.canonicalTimeSeconds = 8.0;
    in.nowSeconds = 10.5;
    const auto replaced = Policy::evaluate(in);
    expect(replaced.holdPending && !replaced.clearPending, "12 replaced",
           "an observation at the replaced target does not confirm the new gesture");
    expectNear(replaced.paintSeconds, 12.0, "12 replaced",
               "the replacement gesture paints its own target");
}

// 13) 播放头显示不回退：块内后退保持上一帧显示，真实后退立即跟随。
void testResolvePlayheadDisplaySeconds()
{
    constexpr double kBlock = 1.0 / 32.0;

    expectNear(OpenTune::resolvePlayheadDisplaySeconds(4.125, 4.0, kBlock), 4.125,
               "13 display-hold", "forward candidate is adopted");
    expectNear(OpenTune::resolvePlayheadDisplaySeconds(3.96875, 4.0, kBlock), 4.0,
               "13 display-hold", "backward candidate exactly one block behind holds");
    expectNear(OpenTune::resolvePlayheadDisplaySeconds(3.9375, 4.0, kBlock), 3.9375,
               "13 display-hold", "backward candidate beyond one block follows");
    expectNear(OpenTune::resolvePlayheadDisplaySeconds(4.0, 4.0, kBlock), 4.0,
               "13 display-hold", "candidate equal to the displayed value is adopted");
    expectNear(OpenTune::resolvePlayheadDisplaySeconds(3.9, 4.0, 0.0), 3.9,
               "13 display-hold", "zero block duration follows every backward candidate");
    expectNear(OpenTune::resolvePlayheadDisplaySeconds(2.0, -1.0, kBlock), 2.0,
               "13 display-hold", "first frame with no previous display adopts the candidate");
}

}  // namespace

int main()
{
    testNeverPublished();
    testProjectionFormula();
    testZeroSampleBlock();
    testEpochMismatch();
    testPausedFallsBack();
    testUpdate();
    testReset();
    testTryPublish();
    testTwoAraEditorRenderers();
    testReaderNeverObservesWriterWindow();
    testEarlyPlaybackRendererObservation();
    testPendingSeekConfirmationFrame();
    testResolvePlayheadDisplaySeconds();

    std::printf("PlayHeadStateTests: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
