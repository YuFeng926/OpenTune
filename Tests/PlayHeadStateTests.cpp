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

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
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

juce::AudioPlayHead::PositionInfo positionInfo(double timeSeconds, bool playing, bool looping = false)
{
    juce::AudioPlayHead::PositionInfo info;
    info.setTimeInSeconds(timeSeconds);
    info.setIsPlaying(playing);
    info.setIsLooping(looping);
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

    const auto initial = state.getTransportSnapshot();
    expectNear(initial.canonicalSeconds, 0.0, "1 never-published",
               "the coherent tuple starts at the initial canonical time");
    expect(!initial.isPlaying, "1 never-published", "the coherent tuple starts paused");
    expectU64(initial.presentationEpoch, 0, "1 never-published",
              "the coherent tuple starts at generation 0");
    expect(initial.lastStoppedPositionSeconds < 0.0, "1 never-published",
           "no stop baseline before the first real stop");

    state.commitLocalTransport(3.25, false);
    expectNear(state.getPresentedPositionAt(100.0), 3.25, "1 never-published",
               "paused state returns canonical seconds");

    state.commitLocalTransport(3.25, true);
    expectNear(state.getPresentedPositionAt(100.0), 3.25, "1 never-published",
               "playing without an anchor returns canonical seconds");
}

// 2) 有效锚 + 播放：elapsed<=0 返回 anchor，否则 anchor+elapsed，夹到 horizon。
void testProjectionFormula()
{
    OpenTune::PlayHeadState state;
    state.commitLocalTransport(10.0, true);
    const uint64_t epoch = state.getTransportSnapshot().presentationEpoch;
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
    state.commitLocalTransport(7.0, true);
    state.presentationProjection.publish(7.0, 200.0, 7.0,
                                         state.getTransportSnapshot().presentationEpoch);

    expectNear(state.presentationProjection.load().projectAt(201.0), 7.0, "3 zero-sample",
               "zero-sample block pins projection to its position");
    expectNear(state.getPresentedPositionAt(200.25), 7.0, "3 zero-sample",
               "presented read does not advance past a zero-sample horizon");
}

// 4) 代际不符：锚 epoch != presentationEpoch 时回退规范秒。
void testEpochMismatch()
{
    OpenTune::PlayHeadState state;
    state.commitLocalTransport(4.0, true);
    state.presentationProjection.publish(4.0, 300.0, 4.5,
                                         state.getTransportSnapshot().presentationEpoch);
    state.commitLocalTransport(4.0, true);  // 同值提交同样定义新的走带代际

    expectNear(state.getPresentedPositionAt(300.5), 4.0, "4 epoch-mismatch",
               "anchor from an older generation is ignored");
}

// 5) !isPlaying 时回退规范秒，即使锚有效且代际相符。
void testPausedFallsBack()
{
    OpenTune::PlayHeadState state;
    std::atomic<uint64_t> controlSequence { 0 };
    state.commitLocalTransport(2.0, true);
    state.presentationProjection.publish(2.0, 400.0, 2.5,
                                         state.getTransportSnapshot().presentationEpoch);
    expectNear(state.getPresentedPositionAt(400.2), 2.2, "5 paused",
               "valid anchor projects while playing");

    // 镜像提交播放态但不推进代际：锚仍然有效，仅播放态让呈现读取回退。
    state.mirrorLocalTransport(2.0, false, controlSequence, 0,
                               state.getTransportSnapshot().presentationEpoch);
    expectNear(state.getPresentedPositionAt(400.2), 2.0, "5 paused",
               "paused state returns canonical seconds despite a valid anchor");
}

// 6) update() 四类输入。
void testUpdate()
{
    OpenTune::PlayHeadState state;
    state.commitLocalTransport(1.0, true);
    const uint64_t startEpoch = state.getTransportSnapshot().presentationEpoch;

    const auto empty = state.update(OptionalPosition{});
    expect(!empty.timeChanged, "6 update nullopt", "nullopt reports timeChanged=false");
    expect(!empty.playChanged, "6 update nullopt", "nullopt reports playChanged=false");
    expect(!empty.committed, "6 update nullopt", "nullopt commits nothing");
    expectU64(empty.epoch, startEpoch, "6 update nullopt", "nullopt reports the current epoch");
    expectU64(state.getTransportSnapshot().presentationEpoch, startEpoch,
              "6 update nullopt", "nullopt does not bump the generation");
    expectNear(state.timeInSeconds.load(std::memory_order_relaxed), 1.0, "6 update nullopt",
               "nullopt keeps canonical time");
    expect(state.isPlaying.load(std::memory_order_relaxed), "6 update nullopt",
           "nullopt does not fake a stop");

    const auto sameTime = state.update(OptionalPosition{positionInfo(1.0, true)});
    expect(!sameTime.timeChanged, "6 update same-time", "same-time observation is not a change");
    expect(!sameTime.playChanged, "6 update same-time", "same play state is not a change");
    expect(sameTime.committed, "6 update same-time",
           "a duplicate observation still owns a transport commit");
    expectU64(state.getTransportSnapshot().presentationEpoch, startEpoch,
              "6 update same-time", "same-time observation does not bump the generation");

    const auto changed = state.update(OptionalPosition{positionInfo(2.5, true)});
    expect(changed.timeChanged, "6 update changed-time", "new time reports timeChanged=true");
    expect(changed.committed, "6 update changed-time", "the changing observation owns the commit");
    expectU64(changed.epoch, startEpoch + 1, "6 update changed-time",
              "new time bumps the generation once");
    expectU64(state.getTransportSnapshot().presentationEpoch, startEpoch + 1,
              "6 update changed-time", "generation advanced in the state");
    expectNear(state.timeInSeconds.load(std::memory_order_relaxed), 2.5, "6 update changed-time",
               "canonical time advanced");

    juce::AudioPlayHead::PositionInfo noTime;
    noTime.setIsPlaying(false);
    const auto playFlip = state.update(OptionalPosition{noTime});
    expect(!playFlip.timeChanged, "6 update play-flip", "play-state flip is not a time change");
    expect(playFlip.playChanged, "6 update play-flip", "play-state flip reports playChanged=true");
    expect(playFlip.committed, "6 update play-flip", "the play flip owns the commit");
    expectU64(playFlip.epoch, startEpoch + 2, "6 update play-flip",
              "play-state flip bumps the generation");
    expectU64(state.getTransportSnapshot().presentationEpoch, startEpoch + 2,
              "6 update play-flip", "generation advanced in the state");
    expectNear(state.timeInSeconds.load(std::memory_order_relaxed), 2.5, "6 update play-flip",
               "play-state flip keeps canonical time");
    expect(!state.isPlaying.load(std::memory_order_relaxed), "6 update play-flip",
           "play-state flip wrote isPlaying");

    // 同一份观测同时给出时间与播放态：tuple 整体提交，代际只 +1。
    state.commitLocalTransport(1.0, true);
    const uint64_t replayEpoch = state.getTransportSnapshot().presentationEpoch;
    const auto both = state.update(OptionalPosition{positionInfo(3.75, false)});
    expect(both.timeChanged && both.playChanged, "6 update one-commit",
           "one observation reports both changes");
    expect(both.committed, "6 update one-commit", "one observation owns one commit");
    expectU64(both.epoch, replayEpoch + 1, "6 update one-commit",
              "both changes advance the generation exactly once");
    const auto committed = state.getTransportSnapshot();
    expectNear(committed.canonicalSeconds, 3.75, "6 update one-commit",
               "the committed tuple carries the observation's time");
    expect(!committed.isPlaying, "6 update one-commit",
           "the committed tuple carries the observation's play state");
    expectNear(committed.lastStoppedPositionSeconds, 3.75, "6 update one-commit",
               "the falling edge records the same observation's stop point");
}

// 7) reset()：清播放态、bump 代际、旧锚立即失效、规范秒保留。
void testReset()
{
    OpenTune::PlayHeadState state;
    state.commitLocalTransport(2.0, true);
    state.presentationProjection.publish(2.0, 500.0, 2.5,
                                         state.getTransportSnapshot().presentationEpoch);
    expectNear(state.getPresentedPositionAt(500.2), 2.2, "7 reset", "anchor projects before reset");

    state.commitLocalTransport(2.0, false);
    expectNear(state.getTransportSnapshot().lastStoppedPositionSeconds, 2.0, "7 reset",
               "a local stop commits its own stop point");

    state.reset();
    const auto after = state.getTransportSnapshot();
    expect(!state.isPlaying.load(std::memory_order_relaxed), "7 reset", "reset clears isPlaying");
    expectU64(after.presentationEpoch, 3, "7 reset",
              "reset bumps the presentation generation");
    expect(!after.isPlaying, "7 reset", "the coherent tuple is paused after reset");
    expectNear(after.canonicalSeconds, 2.0, "7 reset", "the coherent tuple keeps canonical time");
    expect(after.lastStoppedPositionSeconds < 0.0, "7 reset",
           "reset drops the previous session's stop baseline");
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

    // 旧代际拒绝：锚仍是较新的那一份，写者窗口以偶数释放且没有写字段。
    projection.publish(2.0, 20.0, 2.5, 5);
    const bool rejectedStale = projection.tryPublish(3.0, 30.0, 3.5, 4);
    expect(!rejectedStale, "8 tryPublish", "older epoch is rejected");
    expectU64(projection.sequence.load() & 1u, 0, "8 tryPublish",
              "a stale tryPublish releases the writer window");
    const auto afterStale = projection.load();
    expect(afterStale.valid, "8 tryPublish", "the anchor stays readable after a stale rejection");
    expectNear(afterStale.anchorPosition, 2.0, "8 tryPublish",
               "stale writer did not overwrite the anchor position");
    expectU64(afterStale.epoch, 5, "8 tryPublish", "stale writer did not overwrite the epoch");

    // 成功写入 4 字段；同一代际的后续 renderer 不得替换这个锚。
    const bool accepted = projection.tryPublish(3.0, 30.0, 3.5, 6);
    expect(accepted, "8 tryPublish", "a newer epoch is accepted");
    const auto written = projection.load();
    expect(written.valid, "8 tryPublish", "accepted tryPublish yields a valid snapshot");
    expectNear(written.anchorPosition, 3.0, "8 tryPublish", "accepted tryPublish wrote position");
    expectNear(written.anchorClock, 30.0, "8 tryPublish", "accepted tryPublish wrote clock");
    expectNear(written.horizon, 3.5, "8 tryPublish", "accepted tryPublish wrote horizon");
    expectU64(written.epoch, 6, "8 tryPublish", "accepted tryPublish wrote epoch");
    expectU64(projection.sequence.load() & 1u, 0, "8 tryPublish", "sequence is even after commit");

    const bool duplicate = projection.tryPublish(3.0, 31.0, 3.5, 6);
    expect(!duplicate, "8 tryPublish", "same-epoch observation cannot replace the anchor");
    expectU64(projection.sequence.load() & 1u, 0, "8 tryPublish",
              "same-epoch rejection releases the writer window");
    const auto afterDuplicate = projection.load();
    expectU64(afterDuplicate.epoch, 6, "8 tryPublish",
              "same-epoch rejection keeps anchorEpoch");
    expectNear(afterDuplicate.anchorClock, 30.0, "8 tryPublish",
               "same-epoch rejection preserves the first anchor");
}

// 9) 两个 ARA editor renderer 共享一个 state：旧代际写者被拒，同代际竞争允许。
void testTwoAraEditorRenderers()
{
    OpenTune::PlayHeadState shared;
    shared.commitLocalTransport(6.0, true);
    const uint64_t epoch = shared.getTransportSnapshot().presentationEpoch;

    // 两个 renderer 都在首个锚发布前通过快路径；真正的唯一提交由投影写门仲裁。
    const bool writerAObservedMissing = !shared.hasAnchorForEpoch(epoch);
    const bool writerBObservedMissing = !shared.hasAnchorForEpoch(epoch);
    expect(writerAObservedMissing && writerBObservedMissing, "9 two-renderers",
           "both renderers can observe the missing anchor before either publishes");

    const bool writerA = shared.presentationProjection.tryPublish(6.0, 500.0, 6.1, epoch);
    expect(writerA, "9 two-renderers", "writer A publishes the current generation");

    const bool writerBStale = shared.presentationProjection.tryPublish(5.9, 500.1, 6.0, epoch - 1);
    expect(!writerBStale, "9 two-renderers", "writer B with an older epoch is rejected");
    const auto afterStale = shared.presentationProjection.load();
    expectNear(afterStale.anchorPosition, 6.0, "9 two-renderers",
               "anchor still carries writer A's position");
    expectNear(afterStale.anchorClock, 500.0, "9 two-renderers",
               "anchor still carries writer A's clock");

    const bool writerBSameEpoch = shared.presentationProjection.tryPublish(6.0, 500.2, 6.1, epoch);
    expect(!writerBSameEpoch, "9 two-renderers",
           "same-generation competition cannot replace the first anchor");

    const auto finalSnap = shared.presentationProjection.load();
    expect(finalSnap.valid, "9 two-renderers", "shared snapshot is complete and valid");
    expectNear(finalSnap.anchorPosition, 6.0, "9 two-renderers", "position after writer B");
    expectNear(finalSnap.anchorClock, 500.0, "9 two-renderers", "first writer's clock is preserved");
    expectNear(finalSnap.horizon, 6.1, "9 two-renderers", "first writer's horizon is preserved");
    expectU64(finalSnap.epoch, epoch, "9 two-renderers", "epoch after writer B");
    expectU64(shared.presentationProjection.sequence.load() & 1u, 0, "9 two-renderers",
              "sequence is even after both writers");
    expectNear(shared.getPresentedPositionAt(500.3), 6.1, "9 two-renderers",
               "presented read clamps to the committed horizon");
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
        const auto snap = projection.load();  // 窗口关闭前一直重试，不返回撕裂快照
        readerPosition = snap.anchorPosition;
        readerValid.store(snap.valid, std::memory_order_relaxed);
        readerDone.store(true, std::memory_order_relaxed);
    });

    projection.sequence.fetch_add(1, std::memory_order_release);  // close writer window
    reader.join();

    expect(readerDone.load(std::memory_order_relaxed), "10 reader-consistency",
           "load() returns after the writer window closes");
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

// 13) 播放保持：块内后退保持上一帧显示，候选早于配对块起点就是真实回退。
void testResolvePlayingPlayheadSeconds()
{
    constexpr double kBlock = 1.0 / 32.0;
    constexpr double kBlockStart = 4.0;
    constexpr double kNextBlockStart = 4.0 + kBlock;

    expectNear(OpenTune::resolvePlayingPlayheadSeconds(4.125, 4.0, kBlockStart).seconds, 4.125,
               "13 playing-hold", "forward candidate is adopted");

    const auto atStart = OpenTune::resolvePlayingPlayheadSeconds(kBlockStart, kNextBlockStart, kBlockStart);
    expectNear(atStart.seconds, kNextBlockStart,
               "13 playing-hold", "backward candidate at the painted block start holds");
    expect(atStart.heldBackward, "13 playing-hold", "holding keeps the old frame and its pairing");

    const auto inside = OpenTune::resolvePlayingPlayheadSeconds(kBlockStart + kBlock / 2.0,
                                                               kNextBlockStart, kBlockStart);
    expectNear(inside.seconds, kNextBlockStart,
               "13 playing-hold", "candidate inside the painted block holds");
    expect(inside.heldBackward, "13 playing-hold", "holding inside the painted block keeps the pairing");

    const auto rewind = OpenTune::resolvePlayingPlayheadSeconds(kBlockStart - kBlock,
                                                               kNextBlockStart, kBlockStart);
    expectNear(rewind.seconds, kBlockStart - kBlock,
               "13 playing-hold", "candidate before the painted block start follows (real rewind)");
    expect(!rewind.heldBackward, "13 playing-hold", "following a real rewind drops the old pairing");

    expectNear(OpenTune::resolvePlayingPlayheadSeconds(2.0, -1.0, -1.0).seconds, 2.0,
               "13 playing-hold", "first frame with no previous display adopts the candidate");

    const auto noPairing = OpenTune::resolvePlayingPlayheadSeconds(kBlockStart, kNextBlockStart, -1.0);
    expectNear(noPairing.seconds, kBlockStart,
               "13 playing-hold", "no paired block start: a backward candidate is followed");
    expect(!noPairing.heldBackward, "13 playing-hold", "no pairing means no hold");
}

// 15) 暂停保持：宿主停点进走带状态，显示值只在宿主另行定位时跟随。
void testResolvePausedPlayheadSeconds()
{
    const auto noFreeze = OpenTune::resolvePausedPlayheadSeconds(10.0, -1.0, -1.0);
    expectNear(noFreeze.seconds, 10.0, "15 paused-hold", "no frozen value adopts canonical");
    expect(!noFreeze.relocated, "15 paused-hold", "no frozen value is not a relocation");

    const auto hold = OpenTune::resolvePausedPlayheadSeconds(10.01, 10.02, 10.01);
    expectNear(hold.seconds, 10.02, "15 paused-hold",
               "host stop point behind the frozen value keeps the display");
    expect(!hold.relocated, "15 paused-hold", "unchanged canonical baseline is not a relocation");

    const auto forward = OpenTune::resolvePausedPlayheadSeconds(12.0, 10.02, 10.01);
    expectNear(forward.seconds, 12.0, "15 paused-hold", "host relocate forward is followed");
    expect(forward.relocated, "15 paused-hold", "host relocate forward rebases the baseline");

    const auto backward = OpenTune::resolvePausedPlayheadSeconds(8.0, 10.02, 10.01);
    expectNear(backward.seconds, 8.0, "15 paused-hold", "host relocate backward is followed");
    expect(backward.relocated, "15 paused-hold", "host relocate backward rebases the baseline");

    const auto ontoHeld = OpenTune::resolvePausedPlayheadSeconds(10.02, 10.02, 10.01);
    expectNear(ontoHeld.seconds, 10.02, "15 paused-hold", "relocation exactly onto the frozen value");
    expect(ontoHeld.relocated, "15 paused-hold",
           "relocation exactly onto the frozen value still rebases");

    // 同一块内的真实定位：停点身份变化就当帧跟随，不用范围判据吞掉。
    const auto sameBlock = OpenTune::resolvePausedPlayheadSeconds(10.005, 10.02, 10.01);
    expectNear(sameBlock.seconds, 10.005, "15 paused-hold",
               "a relocate inside the held block still follows");
    expect(sameBlock.relocated, "15 paused-hold", "a relocate inside the held block rebases");

    // 停点已经跑到画面之前：前向对齐，不向后保持。
    const auto ahead = OpenTune::resolvePausedPlayheadSeconds(10.03, 10.02, 10.03);
    expectNear(ahead.seconds, 10.03, "15 paused-hold",
               "a stop point ahead of the painted frame is adopted");
    expect(!ahead.relocated, "15 paused-hold", "an unchanged stop point is not a relocation");
}

// 整帧转移：停点与块起点分别决定何时交还；不通过内部字段断言状态。
void testPlayheadPresentationHold()
{
    using Snapshot = OpenTune::PlayHeadState::PresentedSnapshot;
    const auto playing = [](double seconds, double blockStart) -> Snapshot {
        return { seconds, blockStart, true, { blockStart, -1.0, 0, true } };
    };
    const auto paused = [](double canonical, double stop) -> Snapshot {
        return { canonical, -1.0, false, { canonical, stop, 0, false } };
    };
    constexpr auto group = "presentation-hold";
    OpenTune::PlayheadPresentationHold hold;
    hold.step(playing(10.02, 10.0));
    expect(hold.step(paused(10.01, 10.01), true) == 10.02, group, "falling edge keeps the painted frame");
    expect(hold.step(paused(10.01, 10.01)) == 10.02, group, "same stop remains frozen");
    expect(hold.step(playing(10.01, 10.01)) == 10.02, group, "restart at stop remains frozen");
    expect(hold.step(playing(10.015, 10.01)) == 10.02, group, "restart below the frame remains frozen");
    expect(hold.step(playing(10.02, 10.015)) == 10.02, group, "catching the frame releases the hold");
    expect(hold.step(playing(10.012, 10.01)) == 10.012, group, "catch-up pairs the new block start");

    expect(hold.step(paused(10.03, 10.03), true) == 10.03, group, "same stop ahead aligns forward");
    expect(hold.step(paused(12.0, 10.03)) == 12.0, group, "paused relocation follows immediately");
    expect(hold.step(playing(11.0, 11.0)) == 11.0, group, "restart before rebased stop releases immediately");

    hold.step(playing(5.5, 5.0));
    expect(hold.step(playing(5.2, 5.1)) == 5.5, group, "in-block regression keeps the frame");
    expect(hold.step(playing(5.05, 5.0)) == 5.5, group, "held frame keeps its original block pairing");
    expect(hold.step(playing(4.9, 4.9)) == 4.9, group, "real backward seek is followed");
    hold.step(paused(4.8, 4.8), true);
    hold.reset(8.0);
    expect(hold.step(paused(4.8, 4.8)) == 4.8, group, "explicit landing cancels the stop hold");
}

void testStartupPreRollSnapshot()
{
    constexpr auto group = "startup-snapshot";
    OpenTune::PlayHeadState state;
    expect(!state.allowStartupPreRollHold && !state.getPresentedSnapshot(100.0).allowStartupPreRollHold,
           group, "compatibility is disabled by default");
    state.allowStartupPreRollHold = true;
    OpenTune::PlayheadPresentationHold hold;
    const auto playing = state.update(OptionalPosition{positionInfo(10.0, true)});
    expect(state.presentationProjection.tryPublish(10.0, 100.0, 10.0665, playing.epoch),
           group, "publish the playing anchor");
    const auto projected = state.getPresentedSnapshot(100.1);
    expect(projected.allowStartupPreRollHold && projected.fromProjection, group, "projected snapshot opts in");
    expectNear(hold.step(projected, true), 10.0665, group, "projection still clamps to its horizon");

    state.update(OptionalPosition{positionInfo(10.0, false)});
    const auto paused = state.getPresentedSnapshot(100.2);
    expect(paused.allowStartupPreRollHold, group, "paused snapshot opts in");
    expectNear(hold.step(paused, true), 10.0665, group, "painted frame leads stop by 66.5 ms");
    state.update(OptionalPosition{positionInfo(9.856, true, true)});
    const auto resume = state.getPresentedSnapshot(100.3);
    expect(resume.allowStartupPreRollHold && !resume.fromProjection, group, "stale anchor cannot project");
    expect(state.isLooping.load(), group, "host loop state is still published");
    expectNear(hold.step(resume, true), 10.0665, group, "unanchored 144 ms pre-roll plus stop lead holds");
    expectNear(state.getTransportSnapshot().canonicalSeconds, 9.856, group, "hold never changes canonical time");
    const auto next = state.update(OptionalPosition{positionInfo(10.06, true)});
    expect(state.presentationProjection.tryPublish(10.06, 100.4, 10.07, next.epoch), group, "publish next anchor");
    expectNear(hold.step(state.getPresentedSnapshot(100.4)), 10.0665, group, "later epoch below display holds");
    expectNear(hold.step(state.getPresentedSnapshot(100.5)), 10.07, group, "projection releases before canonical catches up");
}

void testCubaseStartupVBlanks()
{
    // Captured Cubase 12 VBlanks through the first frame that caught the display.
    struct Frame { uint64_t epoch; double canonical; double position; };
    const auto replay = [](double painted, double lastStop, const Frame (&frames)[9]) {
        OpenTune::PlayheadPresentationHold hold;
        hold.reset(painted);
        for (int i = 0; i < 9; ++i) {
            const auto& f = frames[i];
            const OpenTune::PlayHeadState::PresentedSnapshot snapshot {
                f.position, f.canonical, true, { f.canonical, lastStop, f.epoch, true }, true };
            expectNear(hold.step(snapshot, i == 0), i == 8 ? f.position : painted,
                       "cubase-vblank", "hold all pre-roll frames and release on the first catch-up");
        }
    };
    replay(7.993490, -1.0, {
        { 3, 7.863656, 7.868189 }, { 7, 7.884990, 7.885328 }, { 9, 7.895656, 7.901621 },
        { 13, 7.916990, 7.921031 }, { 15, 7.927656, 7.934962 }, { 19, 7.948990, 7.951867 },
        { 21, 7.959656, 7.968307 }, { 25, 7.980990, 7.986053 }, { 27, 7.991656, 8.001504 } });
    replay(5.674177, 8.085156, {
        { 61, 5.545333, 5.549816 }, { 65, 5.552167, 5.552459 }, { 67, 5.577333, 5.583168 },
        { 71, 5.598667, 5.600587 }, { 73, 5.609333, 5.616524 }, { 77, 5.630667, 5.634259 },
        { 81, 5.652000, 5.652109 }, { 83, 5.662667, 5.666931 }, { 87, 5.684000, 5.685275 } });
    replay(3.576010, 6.325167, {
        { 223, 3.444167, 3.449023 }, { 225, 3.454833, 3.465264 }, { 229, 3.476167, 3.482475 },
        { 233, 3.497500, 3.501009 }, { 235, 3.508167, 3.515902 }, { 239, 3.529500, 3.531861 },
        { 241, 3.540167, 3.549033 }, { 245, 3.561500, 3.565026 }, { 247, 3.572167, 3.582515 } });
}

void testStartupPreRollHold()
{
    using Snapshot = OpenTune::PlayHeadState::PresentedSnapshot;
    constexpr auto group = "startup-pre-roll";
    const auto playing = [](double seconds, bool enabled = true) -> Snapshot {
        return { seconds, seconds, true, { seconds, -1.0, 10, true }, enabled };
    };
    const auto paused = [](double seconds, double stop, bool enabled = true) -> Snapshot {
        return { seconds, -1.0, false, { seconds, stop, 9, false }, enabled };
    };
    OpenTune::PlayheadPresentationHold hold;
    hold.reset(10.0);
    expectNear(hold.step(playing(9.75), true), 10.0, group, "first start includes the lower bound");
    expectNear(hold.step(playing(9.90)), 10.0, group, "pre-roll progresses");
    expectNear(hold.step(playing(9.8855)), 10.0, group, "interleaved renderer regresses by 14.5 ms");
    expectNear(hold.step(playing(9.75)), 10.0, group, "lower bound stays fixed while holding");
    expectNear(hold.step(playing(10.0)), 10.0, group, "exact catch-up");
    expectNear(hold.step(playing(9.99)), 9.99, group, "exact catch-up released the hold");

    hold.reset(10.0);
    expectNear(hold.step(playing(9.749999), true), 9.749999, group, "first frame below window follows");
    hold.reset(10.0);
    expectNear(hold.step(playing(10.02), true), 10.02, group, "first frame ahead follows");
    expectNear(hold.step(paused(10.0, 10.0), true), 10.02, group, "stop freezes display");
    hold.cancelPreRollHold();
    expectNear(hold.step(paused(10.0, 10.0)), 10.02, group, "cancel leaves the stop hold intact");
    expectNear(hold.step(paused(6.0, 10.0)), 6.0, group, "paused seek follows");
    expectNear(hold.step(playing(5.86), true), 6.0, group, "restart holds at relocated cursor");
    expectNear(hold.step(playing(5.749999)), 5.749999, group, "rewind below window releases");

    // Paused seek followed by same-VBlank play edge through the shared production frame step.
    {
        OpenTune::PlayheadPresentationHold pendingHold;
        OpenTune::PendingSeekState pendingSeek;
        pendingHold.reset(3.0);
        pendingSeek.onGesture({ 3.0, -1.0, 9, false }, 8.0, true, true, pendingHold);
        expectNear(pendingSeek.targetSeconds, 8.0, group, "paused gesture records pending seek");
        expectNear(OpenTune::stepPlayheadPresentation(pendingHold, pendingSeek, playing(7.88), true),
                   8.0, group, "same-frame play edge holds at pending target rather than old display or candidate");
        expect(pendingSeek.targetSeconds < 0.0, group, "same-frame play edge clears pending seek");
        expectNear(OpenTune::stepPlayheadPresentation(pendingHold, pendingSeek, playing(7.95), false),
                   8.0, group, "subsequent pre-roll frame stays on pending target");
        expectNear(OpenTune::stepPlayheadPresentation(pendingHold, pendingSeek, playing(8.01), false),
                   8.01, group, "catch-up frame releases pending pre-roll hold");
    }

    // Playing-state explicit seek committed before the first playing VBlank suppresses startup pre-roll.
    {
        OpenTune::PlayheadPresentationHold preEdgeHold;
        OpenTune::PendingSeekState preEdgeSeek;
        preEdgeHold.reset(8.0);
        // Also seed a stale paused-press pending seek (8.5) to prove playing commit clears it.
        preEdgeSeek.onGesture({ 8.0, -1.0, 9, false }, 8.5, false, true, preEdgeHold);
        preEdgeSeek.onGesture({ 7.90, -1.0, 10, true }, 7.90, true, true, preEdgeHold);
        expect(preEdgeSeek.targetSeconds < 0.0, group, "playing commit before first VBlank clears stale pending");
        expectNear(OpenTune::stepPlayheadPresentation(preEdgeHold, preEdgeSeek, playing(7.90), true),
                   7.90, group, "playing commit before first VBlank follows candidate instead of holding 8.0 or 8.5");
        expectNear(OpenTune::stepPlayheadPresentation(preEdgeHold, preEdgeSeek, playing(7.92), false),
                   7.92, group, "frame after suppressed startup follows without entering pre-roll");
        expectNear(OpenTune::stepPlayheadPresentation(preEdgeHold, preEdgeSeek, paused(7.92, 7.92), true),
                   7.92, group, "later stop resets normally");
        expectNear(OpenTune::stepPlayheadPresentation(preEdgeHold, preEdgeSeek, playing(7.80), true),
                   7.92, group, "suppression does not leak into the next normal play start");
    }

    hold.reset(8.0);
    expectNear(hold.step(playing(7.88), true), 8.0, group, "pre-roll hold activates on play edge");
    hold.cancelPreRollHold();
    expectNear(hold.displayedSeconds(), 8.0, group, "explicit seek does not paint synchronously");
    expectNear(hold.step(playing(7.9)), 7.9, group, "next frame follows an explicit in-window seek");
    hold.reset(8.0);
    hold.step(playing(7.88), true);
    expectNear(hold.step(playing(2.0)), 2.0, group, "large loop wrap releases");
    hold.reset(8.0);
    hold.step(playing(7.88), true);
    expectNear(hold.step(paused(7.91, 7.91), true), 7.91, group, "stop during pre-roll adopts canonical");

    hold.reset(8.0);
    expectNear(hold.step(playing(7.88, false), true), 7.88, group, "ordinary host follows initial start");
    hold.step(paused(7.85, 7.85, false), true);
    expectNear(hold.step(playing(7.85, false), true), 7.88, group, "ordinary restart at stop holds");
    expectNear(hold.step(playing(7.84, false)), 7.84, group, "ordinary restart below stop follows");
}

void testCubase12MajorVersion()
{
    constexpr auto group = "cubase-major-version";
    for (const auto* version : { "12.0.30.286", "12.0.70", "12" })
        expect(OpenTune::isCubase12MajorVersion(version), group, version);
    for (const auto* version : { "15.0.30.287", "120.0.0", "1.12.0", "", "v12.0", "12x.0", " 12.0" })
        expect(!OpenTune::isCubase12MajorVersion(version), group, version);
}

// 16) 一致提交：一份观测的 tuple 整体生效，播放态与位置来自同一次提交。
void testCoherentTransportCommit()
{
    OpenTune::PlayHeadState state;

    const auto playing = state.update(OptionalPosition{positionInfo(5.0, true)});
    expect(playing.timeChanged && playing.playChanged, "16 coherent-commit",
           "one observation reports both changes");
    const auto t1 = state.getTransportSnapshot();
    expectNear(t1.canonicalSeconds, 5.0, "16 coherent-commit", "committed canonical time");
    expect(t1.isPlaying, "16 coherent-commit", "committed play state");
    expectU64(t1.presentationEpoch, 1, "16 coherent-commit", "generation advanced once");
    expectU64(playing.epoch, 1, "16 coherent-commit", "the caller sees the committed generation");
    expect(t1.lastStoppedPositionSeconds < 0.0, "16 coherent-commit",
           "no stop baseline before a real stop");

    state.update(OptionalPosition{positionInfo(5.2, false)});
    const auto stopped = state.getTransportSnapshot();
    expect(!stopped.isPlaying, "16 coherent-commit", "stop is committed to the tuple");
    expectNear(stopped.lastStoppedPositionSeconds, 5.2, "16 coherent-commit",
               "the falling edge commits its own stop point");
    expectU64(stopped.presentationEpoch, 2, "16 coherent-commit",
              "stop advances the generation once");

    // 暂停中的另一次定位：canonical 前进，播放态保持停播，stop baseline 仍是真实停点。
    state.update(OptionalPosition{positionInfo(9.0, false)});
    const auto relocated = state.getTransportSnapshot();
    expectNear(relocated.canonicalSeconds, 9.0, "16 coherent-commit",
               "paused relocation advances canonical time");
    expectNear(relocated.lastStoppedPositionSeconds, 5.2, "16 coherent-commit",
               "the stop baseline survives a paused relocation");
    expect(!relocated.isPlaying, "16 coherent-commit",
           "paused relocation keeps the play state");
    expectU64(relocated.presentationEpoch, 3, "16 coherent-commit",
              "paused relocation advances the generation once");
}

// 17) 写者门：竞争失败直接放弃观测，不写字段、不推进代际；门关闭后下一份观测照常提交。
void testWriterGateContention()
{
    OpenTune::PlayHeadState state;
    state.update(OptionalPosition{positionInfo(3.0, true)});
    const uint64_t epoch = state.getTransportSnapshot().presentationEpoch;

    // 手工打开写者窗口，模拟另一个 ARA renderer 正在提交。
    state.transportSequence.fetch_add(1, std::memory_order_acq_rel);
    const auto yielded = state.update(OptionalPosition{positionInfo(4.0, false)});
    expect(!yielded.timeChanged && !yielded.playChanged, "17 writer-gate",
           "a concurrent observation yields instead of spinning");
    expect(!yielded.committed, "17 writer-gate",
           "a yielded observation owns no commit and may publish no anchor");
    expectU64(yielded.epoch, epoch, "17 writer-gate",
              "the yielded observation reports the committed generation");
    state.transportSequence.fetch_add(1, std::memory_order_release);  // 提交结束

    const auto held = state.getTransportSnapshot();
    expectNear(held.canonicalSeconds, 3.0, "17 writer-gate",
               "the yielded observation did not write canonical time");
    expect(held.isPlaying, "17 writer-gate",
           "the yielded observation did not write the play state");
    expectU64(held.presentationEpoch, epoch, "17 writer-gate",
              "the yielded observation did not advance the generation");

    const auto next = state.update(OptionalPosition{positionInfo(4.0, false)});
    expect(next.committed, "17 writer-gate", "the next observation owns the commit");
    expect(next.timeChanged && next.playChanged, "17 writer-gate",
           "the next observation commits after the gate closes");
    expectU64(next.epoch, epoch + 1, "17 writer-gate", "and advances the generation once");
}

// 18) 双写者并发：两个 renderer 同步起跑各自提交自己的观测，读者只能看到
//     (canonical, lastStopped, epoch, playing) 中确实一起提交过的组合。
void testConcurrentTransportSnapshotCoherence()
{
    OpenTune::PlayHeadState state;
    // 预置：先起播，再在 2.0 s 停播，使真实停点基线固定为 2.0。
    state.update(OptionalPosition{positionInfo(1.0, true)});
    state.update(OptionalPosition{positionInfo(2.0, false)});
    const uint64_t startEpoch = state.getTransportSnapshot().presentationEpoch;

    std::atomic<bool> start { false };
    std::atomic<bool> stop { false };
    std::atomic<bool> impossible { false };
    std::atomic<bool> epochRegressed { false };
    std::atomic<int> writersReady { 0 };
    std::atomic<uint64_t> commitsA { 0 };
    std::atomic<uint64_t> commitsB { 0 };

    const auto writerLoop = [&](double seconds, bool playing, bool looping, std::atomic<uint64_t>& commits) {
        writersReady.fetch_add(1, std::memory_order_release);
        while (!start.load(std::memory_order_acquire)) {}
        while (!stop.load(std::memory_order_relaxed)) {
            const auto result = state.update(OptionalPosition{positionInfo(seconds, playing, looping)});
            if (result.committed)
                commits.fetch_add(1, std::memory_order_relaxed);
        }
    };
    std::thread writerA(writerLoop, 1.0, true, true, std::ref(commitsA));
    std::thread writerB(writerLoop, 2.0, false, false, std::ref(commitsB));
    while (writersReady.load(std::memory_order_acquire) != 2) {}
    start.store(true, std::memory_order_release);

    constexpr uint64_t kMinimumCommits = 10000;
    constexpr int kMinimumReads = 1000;
    constexpr int kMaximumReads = 1000000;
    uint64_t lastEpoch = startEpoch;
    int reads = 0;
    while ((reads < kMinimumReads
            || commitsA.load(std::memory_order_relaxed) == 0
            || commitsB.load(std::memory_order_relaxed) == 0
            || commitsA.load(std::memory_order_relaxed) + commitsB.load(std::memory_order_relaxed)
                 < kMinimumCommits)
           && reads < kMaximumReads) {
        const auto snap = state.getTransportSnapshot();

        // 已提交组合只有两种：播放中的 1.0 s，或暂停于 2.0 s。停点基线在真实
        // 停播之后恒为 2.0；代际随每次变化递增，读者永远看不到回退。
        const bool playingAtOne = snap.isPlaying && snap.canonicalSeconds == 1.0
            && snap.lastStoppedPositionSeconds == 2.0;
        const bool stoppedAtTwo = !snap.isPlaying && snap.canonicalSeconds == 2.0
            && snap.lastStoppedPositionSeconds == 2.0;
        if (!playingAtOne && !stoppedAtTwo)
            impossible.store(true, std::memory_order_relaxed);
        if (snap.presentationEpoch < lastEpoch)
            epochRegressed.store(true, std::memory_order_relaxed);
        lastEpoch = snap.presentationEpoch;
        ++reads;
        std::this_thread::yield();
    }
    stop.store(true, std::memory_order_relaxed);
    writerA.join();
    writerB.join();

    expect(commitsA.load(std::memory_order_relaxed) > 0
               && commitsB.load(std::memory_order_relaxed) > 0,
           "18 concurrent-reader", "both synchronized writers completed commits");
    expect(commitsA.load(std::memory_order_relaxed) + commitsB.load(std::memory_order_relaxed)
               >= kMinimumCommits,
           "18 concurrent-reader", "the reader sampled while committed writes progressed");
    expect(!impossible.load(std::memory_order_relaxed), "18 concurrent-reader",
           "readers never combine fields from two committed tuples");
    expect(!epochRegressed.load(std::memory_order_relaxed), "18 concurrent-reader",
           "the observed transport generation never goes backwards");
}

// 19) 锚探针：新代际默认无锚（epoch 0 不能被当成已锚），发布后才匹配。
void testHasAnchorForEpoch()
{
    OpenTune::PlayHeadState state;
    state.update(OptionalPosition{positionInfo(5.0, true)});
    const uint64_t epoch = state.getTransportSnapshot().presentationEpoch;
    expect(!state.hasAnchorForEpoch(epoch), "19 anchor-probe",
           "a fresh generation has no anchor");
    expect(!state.hasAnchorForEpoch(0), "19 anchor-probe",
           "generation 0 with an unpublished projection is not anchored");

    const bool published = state.presentationProjection.tryPublish(5.0, 100.0, 5.1, epoch);
    expect(published, "19 anchor-probe", "the writer publishes the anchor");
    expect(state.hasAnchorForEpoch(epoch), "19 anchor-probe",
           "the published generation is anchored");
    expect(!state.hasAnchorForEpoch(epoch + 1), "19 anchor-probe",
           "a newer generation is not anchored");

    // 起播落在零样本块：边沿代际已提交但无锚。下一块同位置、同播放态，观测没有
    // 变化，但仍是有效提交票据，调用方据此补上该代际的锚。
    OpenTune::PlayHeadState delayed;
    const auto edge = delayed.update(OptionalPosition{positionInfo(2.0, true)});
    expect(edge.committed && edge.playChanged, "19 anchor-probe",
           "a zero-sample play edge commits its generation");
    expect(!delayed.hasAnchorForEpoch(edge.epoch), "19 anchor-probe",
           "the edge generation starts unanchored");

    const auto firstSamples = delayed.update(OptionalPosition{positionInfo(2.0, true)});
    expect(firstSamples.committed && !firstSamples.timeChanged && !firstSamples.playChanged,
           "19 anchor-probe",
           "the first sample block observes the same state without changes");
    expect(!delayed.hasAnchorForEpoch(firstSamples.epoch), "19 anchor-probe",
           "the generation is still unanchored before the catch-up publish");
    delayed.presentationProjection.tryPublish(2.0, 100.0, 2.1, firstSamples.epoch);
    expect(delayed.hasAnchorForEpoch(firstSamples.epoch), "19 anchor-probe",
           "the unanchored generation accepts the catch-up anchor");
}

// 20) Standalone 本地提交：镜像推进观测版本但不推进代际；命令提交推进代际；
//     Seek 只改位置，播放态在提交门内沿用当前值。
void testLocalTransportCommits()
{
    OpenTune::PlayHeadState state;
    std::atomic<uint64_t> controlSequence { 2 };  // 控制写者已完成，偶数稳定快照

    const auto mirror = [&](double seconds, bool playing) {
        state.mirrorLocalTransport(seconds, playing, controlSequence,
                                   controlSequence.load(std::memory_order_acquire),
                                   state.getTransportSnapshot().presentationEpoch);
    };

    state.commitLocalTransport(4.0, true);
    auto t = state.getTransportSnapshot();
    expectNear(t.canonicalSeconds, 4.0, "20 local-commit", "command commit writes the position");
    expect(t.isPlaying, "20 local-commit", "command commit writes the play state");
    expectU64(t.presentationEpoch, 1, "20 local-commit", "command commit advances the generation");

    mirror(4.5, true);
    t = state.getTransportSnapshot();
    expectNear(t.canonicalSeconds, 4.5, "20 local-commit", "the mirror advances the observed position");
    expectU64(t.presentationEpoch, 1, "20 local-commit", "the mirror does not advance the generation");
    expectU64(state.transportSequence.load() & 1u, 0, "20 local-commit",
              "the observation sequence is even after commits");

    state.commitLocalPosition(6.0);
    t = state.getTransportSnapshot();
    expectNear(t.canonicalSeconds, 6.0, "20 local-commit", "a seek writes the position");
    expect(t.isPlaying, "20 local-commit", "a seek keeps the current play state");
    expectU64(t.presentationEpoch, 2, "20 local-commit", "a seek advances the generation");

    mirror(6.5, false);
    t = state.getTransportSnapshot();
    expect(!t.isPlaying, "20 local-commit", "the mirror commits the falling edge");
    expectNear(t.lastStoppedPositionSeconds, 6.5, "20 local-commit",
               "the mirror records its own stop point");
    expectU64(t.presentationEpoch, 2, "20 local-commit",
              "the mirror stop does not advance the generation");

    mirror(7.0, false);
    t = state.getTransportSnapshot();
    expectNear(t.lastStoppedPositionSeconds, 6.5, "20 local-commit",
               "a paused mirror keeps the stop baseline");
    expectNear(t.canonicalSeconds, 7.0, "20 local-commit",
               "a paused mirror advances the observed position");
}

// 21) 镜像门内复核：块首控制快照或走带代际在块首之后改变时，旧块镜像不得写回旧
//     位置/播放态；命令进行中（控制序列为奇）同样拒绝。
void testMirrorRejectsStaleBlockSnapshot()
{
    OpenTune::PlayHeadState state;
    std::atomic<uint64_t> controlSequence { 2 };
    state.commitLocalTransport(4.0, true);
    const uint64_t epoch = state.getTransportSnapshot().presentationEpoch;
    const uint64_t blockSeq = controlSequence.load(std::memory_order_acquire);

    // 块首快照有效：镜像提交。
    state.mirrorLocalTransport(4.5, true, controlSequence, blockSeq, epoch);
    auto t = state.getTransportSnapshot();
    expectNear(t.canonicalSeconds, 4.5, "21 mirror-guard",
               "a valid block snapshot commits the mirror");
    expectU64(t.presentationEpoch, epoch, "21 mirror-guard",
              "the mirror keeps the generation");

    // 命令在块首之后开始并完成：旧块镜像必然被拒绝。
    const uint64_t staleSeq = controlSequence.load(std::memory_order_acquire);
    const uint64_t staleEpoch = state.getTransportSnapshot().presentationEpoch;
    controlSequence.fetch_add(1, std::memory_order_acq_rel);  // 命令进入（奇数）
    state.commitLocalPosition(6.0);                           // 命令完成走带提交（代际 +1）
    controlSequence.fetch_add(1, std::memory_order_release);  // 命令完成（偶数）
    state.mirrorLocalTransport(4.6, true, controlSequence, staleSeq, staleEpoch);
    t = state.getTransportSnapshot();
    expectNear(t.canonicalSeconds, 6.0, "21 mirror-guard",
               "the completed command wins over the stale block mirror");
    expectU64(t.presentationEpoch, staleEpoch + 1, "21 mirror-guard",
              "the stale mirror did not reset the committed generation");

    // 仅代际前进（控制序列未变）：旧块镜像同样拒绝。
    const uint64_t sameSeq = controlSequence.load(std::memory_order_acquire);
    const uint64_t oldEpoch = state.getTransportSnapshot().presentationEpoch;
    state.commitLocalPosition(7.0);
    state.mirrorLocalTransport(4.7, true, controlSequence, sameSeq, oldEpoch);
    t = state.getTransportSnapshot();
    expectNear(t.canonicalSeconds, 7.0, "21 mirror-guard",
               "a generation change alone rejects the stale block mirror");

    // 命令进行中（控制序列为奇）：镜像不写字段。
    const uint64_t inFlightEpoch = state.getTransportSnapshot().presentationEpoch;
    controlSequence.fetch_add(1, std::memory_order_acq_rel);
    state.mirrorLocalTransport(4.8, true, controlSequence,
                               controlSequence.load(std::memory_order_relaxed), inFlightEpoch);
    controlSequence.fetch_add(1, std::memory_order_release);
    t = state.getTransportSnapshot();
    expectNear(t.canonicalSeconds, 7.0, "21 mirror-guard",
               "an in-flight command blocks the block mirror");
    expectU64(state.transportSequence.load() & 1u, 0, "21 mirror-guard",
              "a rejected mirror leaves the transport sequence even");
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
    testResolvePlayingPlayheadSeconds();
    testResolvePausedPlayheadSeconds();
    testPlayheadPresentationHold();
    testStartupPreRollSnapshot();
    testCubaseStartupVBlanks();
    testStartupPreRollHold();
    testCubase12MajorVersion();
    testCoherentTransportCommit();
    testWriterGateContention();
    testConcurrentTransportSnapshotCoherence();
    testHasAnchorForEpoch();
    testLocalTransportCommits();
    testMirrorRejectsStaleBlockSnapshot();

    std::printf("PlayHeadStateTests: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
