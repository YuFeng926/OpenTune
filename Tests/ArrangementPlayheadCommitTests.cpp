#include "Standalone/UI/ArrangementViewComponent.h"
#include "PluginProcessor.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cstdio>
#include <cmath>

#include "ImageCompare.h"
#include "ProcessorFixture.h"

namespace OpenTune {

// 测试专用观测探针：驱动真实 VBlank 和 paint，不复制任何私有呈现逻辑。
struct ArrangementViewComponentTestProbe
{
    static void vblank(ArrangementViewComponent& view) { view.onScrollVBlankCallback(0.0); }
    static bool playing(const ArrangementViewComponent& view) { return view.playheadIsPlayingForPaint_; }
    static double playheadTime(const ArrangementViewComponent& view) { return view.playheadPresentation_.displayedSeconds(); }
    static juce::Rectangle<int> lastPlayheadRect(const ArrangementViewComponent& view) { return view.lastPlayheadRect_; }
    static juce::Rectangle<int> playheadDirtyRect(const ArrangementViewComponent& view) { return view.playheadDirtyRect(); }
    // 相机与瓦片观测：转发既有成员，不复制范围/几何公式。
    static juce::Rectangle<int> contentViewport(const ArrangementViewComponent& view) { return view.getContentViewportBounds(); }
    static int visibleTileCount(const ArrangementViewComponent& view) { return static_cast<int>(view.compositeCache_.getTileCount()); }
    // 波形源集合同步与前景场景签名的观测探针（只转发既有成员）。
    static uint64_t sourceSyncCount(const ArrangementViewComponent& view) { return view.waveformSourceSyncCount_; }
    static const WaveformMipmap* mipmap(const ArrangementViewComponent& view, ContentKey key)
    {
        return view.waveformMipmapCache_.get(key);
    }
    static bool mipmapSourceCurrent(const ArrangementViewComponent& view, ContentKey key,
                                    const std::shared_ptr<const EditableContentSnapshot>& snapshot)
    {
        const auto* mipmap = view.waveformMipmapCache_.get(key);
        return mipmap != nullptr && snapshot != nullptr
            && !mipmap->isSourceChanged(snapshot->audioBuffer, snapshot->audioRevision);
    }
    static ForegroundGenerationSignature foregroundSignature(const ArrangementViewComponent& view) { return view.makeForegroundSignature(); }
    static void advanceWaveformBuild(ArrangementViewComponent& view) { std::set<ContentKey> completed; view.buildWaveformCaches(0.75, completed); }
    static juce::Image capture(ArrangementViewComponent& view)
    {
        juce::Image frame(juce::Image::ARGB, view.getWidth(), view.getHeight(), true);
        juce::Graphics g(frame);
        view.paint(g);
        return frame;
    }
};

namespace {

constexpr int kWidth = 1200;
constexpr int kHeight = 600;

int failureCount = 0;

bool expect(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failureCount;
    }
    return condition;
}

using OpenTune::TestSupport::expectSamePixels;
using OpenTune::TestSupport::expectDifferentPixels;

// 5 组断言全部在同一个 processor 上顺序执行。
void runCommitAssertions()
{
    TestSupport::ProcessorFixture processorFixture(4);
    auto& processor = processorFixture.processor;

    ArrangementViewComponent view(processor);
    view.setSize(kWidth, kHeight);
    (void) ArrangementViewComponentTestProbe::capture(view);  // 建立 renderScale_ 与首帧

    // (a) 单写点不变量：未提交前缓存不动，提交后等于处理器呈现秒。
    const double beforeSeek = ArrangementViewComponentTestProbe::playheadTime(view);
    processor.setPosition(2.0);
    expect(ArrangementViewComponentTestProbe::playheadTime(view) == beforeSeek,
           "a: 未提交前播放头缓存不应变化");
    expect(processor.getPosition() == 2.0, "a: seek 命令提交后处理器呈现秒应为 2.0");
    view.commitPresentedPlayhead();
    const double committed = ArrangementViewComponentTestProbe::playheadTime(view);
    expect(committed == 2.0, "a: 提交后播放头缓存应为 2.0");
    expect(committed == processor.getPosition(), "a: 缓存应等于处理器呈现秒");
    std::printf("a: 提交前缓存 %.3f → 提交后缓存 %.3f（处理器呈现秒 %.3f）\n",
                beforeSeek, committed, processor.getPosition());

    // (b) 脏区账本：提交即结算旧/新矩形，重复提交同一时间幂等。
    const auto committedRect = ArrangementViewComponentTestProbe::lastPlayheadRect(view);
    expect(!committedRect.isEmpty(), "b: 提交后账本矩形应非空");
    expect(committedRect.getWidth() == 14, "b: 账本矩形宽度应为 14");
    expect(committedRect.getHeight() == view.getHeight(), "b: 账本矩形高度应等于视图高度");
    expect(committedRect == ArrangementViewComponentTestProbe::playheadDirtyRect(view),
           "b: 账本应等于同一时刻 playheadDirtyRect()");
    view.commitPresentedPlayhead();
    expect(ArrangementViewComponentTestProbe::lastPlayheadRect(view) == committedRect,
           "b: 重复提交同一时间不应改变账本");
    std::printf("b: 账本矩形 x=%d w=%d h=%d，重复提交后不变\n",
                committedRect.getX(), committedRect.getWidth(), committedRect.getHeight());

    // (c) ① 像素等价：提交当次帧与「稳定帧」（构造即提交 2.0 的同尺寸视图）逐像素相同。
    const auto liveFrame = ArrangementViewComponentTestProbe::capture(view);
    ArrangementViewComponent reference(processor);
    reference.setSize(kWidth, kHeight);
    const auto stableFrame = ArrangementViewComponentTestProbe::capture(reference);
    expectSamePixels(liveFrame, stableFrame, "c: 提交当次帧 vs 稳定帧", failureCount);

    // (d) ① 提前一帧：未提交时画面不动，提交当次即推进。
    ArrangementViewComponent lagging(processor);
    lagging.setSize(kWidth, kHeight);
    const auto baselineFrame = ArrangementViewComponentTestProbe::capture(lagging);
    processor.setPosition(5.0);
    const auto uncommittedFrame = ArrangementViewComponentTestProbe::capture(lagging);
    expectSamePixels(uncommittedFrame, baselineFrame, "d: 未提交帧 vs 基线帧", failureCount);
    lagging.commitPresentedPlayhead();
    expect(ArrangementViewComponentTestProbe::playheadTime(lagging) == 5.0,
           "d: 提交后播放头缓存应为 5.0");
    const auto advancedFrame = ArrangementViewComponentTestProbe::capture(lagging);
    expectDifferentPixels(advancedFrame, baselineFrame, "d: 提交当次帧 vs 基线帧", failureCount);

    // (e) 双向脏区：5.0 → 1.0 的旧/新账本矩形都非空且不同。
    const auto rectAtFive = ArrangementViewComponentTestProbe::lastPlayheadRect(lagging);
    processor.setPosition(1.0);
    lagging.commitPresentedPlayhead();
    const auto rectAtOne = ArrangementViewComponentTestProbe::lastPlayheadRect(lagging);
    expect(!rectAtFive.isEmpty() && !rectAtOne.isEmpty(), "e: 旧/新账本矩形均应非空");
    expect(rectAtOne != rectAtFive, "e: 1.0s 与 5.0s 账本矩形应不同");
    std::printf("e: 5.0s 账本 x=%d，1.0s 账本 x=%d（旧∪新两处都会重绘）\n",
                rectAtFive.getX(), rectAtOne.getX());
}

// 暂停态逐帧呈现基线：固定 1200×600、零 placement。
// 相机构造即 {0.0, 100.0}；暂停态下同一呈现秒的连续两帧逐像素相同，相机与可见
// 瓦片数不动；脏区 x 随呈现秒线性平移（1.0 s 与 2.0 s 相差恰好 100 px）。
void runPausedPresentationBaseline()
{
    TestSupport::ProcessorFixture processorFixture(4);
    auto& processor = processorFixture.processor;

    ArrangementViewComponent view(processor);
    view.setSize(kWidth, kHeight);
    (void) ArrangementViewComponentTestProbe::capture(view);  // 建立 renderScale_ 与首帧

    const auto viewport = ArrangementViewComponentTestProbe::contentViewport(view);
    const auto camera = view.timelineCamera();
    expect(camera.visibleStartSeconds == 0.0, "f: 暂停态相机起点应为 0.0");
    expect(camera.pixelsPerSecond == TimelineViewportCamera::kDefaultPixelsPerSecond,
           "f: 暂停态像素密度应为 100.0");
    expect(processor.getStandaloneArrangement()->getNumPlacements(0) == 0,
           "f: 装置应零 placement");
    std::printf("f: 相机 visibleStart=%.1f pps=%.1f，内容视口 x=%d w=%d h=%d，瓦片=%d\n",
                camera.visibleStartSeconds, camera.pixelsPerSecond, viewport.getX(),
                viewport.getWidth(), viewport.getHeight(),
                ArrangementViewComponentTestProbe::visibleTileCount(view));

    // 同一呈现秒（暂停态：处理器呈现秒不推进）连续两帧，中间提交一次。
    view.commitPresentedPlayhead();
    const auto frameA = ArrangementViewComponentTestProbe::capture(view);
    const auto cameraA = view.timelineCamera();
    const int tilesA = ArrangementViewComponentTestProbe::visibleTileCount(view);
    const double secondsA = ArrangementViewComponentTestProbe::playheadTime(view);

    view.commitPresentedPlayhead();
    const auto frameB = ArrangementViewComponentTestProbe::capture(view);
    const auto cameraB = view.timelineCamera();
    const int tilesB = ArrangementViewComponentTestProbe::visibleTileCount(view);
    const double secondsB = ArrangementViewComponentTestProbe::playheadTime(view);

    expect(secondsA == secondsB, "f: 暂停态重复提交应保持同一呈现秒");
    expectSamePixels(frameA, frameB, "f: 同一呈现秒连续两帧", failureCount);
    expect(cameraB == cameraA, "f: 两帧之间相机不应移动");
    expect(tilesB == tilesA, "f: 两帧之间可见瓦片数不应变化");

    // 脏区几何：14 px 播放头带宽以锚点为中心，x = 内容原点 + round(秒 × pps) − 6。
    const auto playheadRectX = [&](double seconds) {
        return viewport.getX() - 6
            + static_cast<int>(std::llround(seconds * camera.pixelsPerSecond));
    };

    processor.setPosition(1.0);
    view.commitPresentedPlayhead();
    const auto rectAtOne = ArrangementViewComponentTestProbe::playheadDirtyRect(view);
    expect(ArrangementViewComponentTestProbe::playheadTime(view) == 1.0,
           "f: 提交后呈现秒应为 1.0");
    expect(rectAtOne.getX() == playheadRectX(1.0), "f: 1.0 s 脏区 x 应为原点+100−6");
    expect(rectAtOne.getWidth() == 14, "f: 脏区宽度应为 14");

    processor.setPosition(2.0);
    view.commitPresentedPlayhead();
    const auto rectAtTwo = ArrangementViewComponentTestProbe::playheadDirtyRect(view);
    expect(rectAtTwo.getX() == playheadRectX(2.0), "f: 2.0 s 脏区 x 应为原点+200−6");
    expect(rectAtTwo.getX() - rectAtOne.getX() == 100,
           "f: 1.0 s 与 2.0 s 脏区 x 应恰好相差 100 px");
    std::printf("f: 脏区 1.0 s x=%d，2.0 s x=%d（内容原点 x=%d，差 %d px）\n",
                rectAtOne.getX(), rectAtTwo.getX(), viewport.getX(),
                rectAtTwo.getX() - rectAtOne.getX());
}

// Construct during playback so the first VBlank observes the stop edge.
void runStopEdgePresentation()
{
    TestSupport::ProcessorFixture fixture(4);
    auto& processor = fixture.processor;
    processor.setPosition(2.02);
    processor.play();
    ArrangementViewComponent view(processor);
    view.setSize(kWidth, kHeight);
    view.addToDesktop(juce::ComponentPeer::windowIsTemporary);
    view.setVisible(true);
    expect(ArrangementViewComponentTestProbe::playheadTime(view) == 2.02, "g: initial playing frame");

    processor.setPosition(2.0);
    processor.pause();
    expect(processor.getPlayHeadState().getTransportSnapshot().lastStoppedPositionSeconds == 2.0,
           "g: committed stop is behind the painted frame");
    view.onHeartbeatTick();
    expect(ArrangementViewComponentTestProbe::playing(view), "g: heartbeat must not consume the stop edge");
    ArrangementViewComponentTestProbe::vblank(view);
    expect(!ArrangementViewComponentTestProbe::playing(view), "g: VBlank commits the stopped state");
    expect(ArrangementViewComponentTestProbe::playheadTime(view) == 2.02, "g: stop edge keeps the last painted frame");
    processor.setPosition(1.99);
    view.onHeartbeatTick();
    expect(ArrangementViewComponentTestProbe::playheadTime(view) == 2.02, "g: heartbeat must not advance a paused seek");
    ArrangementViewComponentTestProbe::vblank(view);
    expect(ArrangementViewComponentTestProbe::playheadTime(view) == 1.99, "g: paused seek follows on the next VBlank");
    expect(ArrangementViewComponentTestProbe::lastPlayheadRect(view) == ArrangementViewComponentTestProbe::playheadDirtyRect(view),
           "g: paused seek commits the new dirty rect");
}

// 波形源集合同步只由内容修订变化驱动；内容/波形构建进度不改变前景场景签名。
void runWaveformSourceSyncAndSceneVersion()
{
    TestSupport::ProcessorFixture fixture(4);
    auto& processor = fixture.processor;

    ArrangementViewComponent view(processor);
    view.setSize(kWidth, kHeight);
    (void) ArrangementViewComponentTestProbe::capture(view);

    const uint64_t baselineSyncs = ArrangementViewComponentTestProbe::sourceSyncCount(view);
    const auto signatureBefore = ArrangementViewComponentTestProbe::foregroundSignature(view);

    view.requestContentRedraw();
    view.requestContentRedraw();
    ArrangementViewComponentTestProbe::advanceWaveformBuild(view);
    ArrangementViewComponentTestProbe::advanceWaveformBuild(view);
    expect(ArrangementViewComponentTestProbe::sourceSyncCount(view) == baselineSyncs,
           "h: 无内容变化的重绘与心跳构建不得同步源集合");

    StandaloneArrangement::Placement placement;
    placement.contentKey = ContentKey{DomainKind::StandaloneClip, 777, 0};
    placement.timelineStartSeconds = 1.0;
    placement.durationSeconds = 1.0;
    placement.name = "probe";
    expect(processor.getStandaloneArrangement()->insertPlacement(0, placement),
           "h: 探针 placement 应插入成功");
    view.requestContentRedraw();

    const auto signatureAfter = ArrangementViewComponentTestProbe::foregroundSignature(view);
    expect(ArrangementViewComponentTestProbe::sourceSyncCount(view) == baselineSyncs + 1,
           "h: 内容变化后源集合只同步一次");
    expect(signatureAfter == signatureBefore,
           "h: 内容变化与波形进度不改变前景场景签名");

    view.requestContentRedraw();
    ArrangementViewComponentTestProbe::advanceWaveformBuild(view);
    expect(ArrangementViewComponentTestProbe::sourceSyncCount(view) == baselineSyncs + 1,
           "h: 同一内容重复重绘与心跳构建不再同步源集合");
}

// 重开同工程：ContentKey/几何/名称相同，仅音频 buffer 身份变化（同长度、audioRevision
// 从 1 重新计数）也必须触发一次源同步，且 mipmap 切到新音频。
void runReopenedContentWithNewAudioResyncs()
{
    TestSupport::ProcessorFixture fixture(4);
    auto& processor = fixture.processor;

    ArrangementViewComponent view(processor);
    view.setSize(kWidth, kHeight);
    (void) ArrangementViewComponentTestProbe::capture(view);

    auto* arrangement = processor.getStandaloneArrangement();
    auto* repository = processor.getStandaloneContentRepository();
    expect(arrangement != nullptr && repository != nullptr, "i: arrangement 与内容仓库应存在");
    if (arrangement == nullptr || repository == nullptr)
        return;

    const uint64_t baselineSyncs = ArrangementViewComponentTestProbe::sourceSyncCount(view);

    constexpr int numSamples = 4096;
    const auto makeAudio = [numSamples](float value) {
        auto audio = std::make_shared<juce::AudioBuffer<float>>(1, numSamples);
        for (int i = 0; i < numSamples; ++i)
            audio->setSample(0, i, value);
        return audio;
    };

    const auto key = repository->createClip();
    auto* clip = repository->findClip(key);
    expect(key.isValid() && clip != nullptr, "i: 应创建 clip 内容");
    if (clip == nullptr)
        return;
    clip->applyAudioBuffer(makeAudio(1.0f), 44100.0);

    StandaloneArrangement::Placement placement;
    placement.contentKey = key;
    placement.timelineStartSeconds = 1.0;
    placement.durationSeconds = 1.0;
    placement.name = "reopen";
    expect(arrangement->insertPlacement(0, placement), "i: placement 应插入成功");

    view.requestContentRedraw();
    const uint64_t afterInitialSync = ArrangementViewComponentTestProbe::sourceSyncCount(view);
    expect(afterInitialSync == baselineSyncs + 1, "i: 新内容应同步一次源集合");

    const auto snapshotA = processor.getContentSnapshot(key);
    expect(snapshotA != nullptr && snapshotA->audioRevision == 1,
           "i: 首次音频 audioRevision 应从 1 计数");
    expect(ArrangementViewComponentTestProbe::mipmapSourceCurrent(view, key, snapshotA),
           "i: 首次同步后 mipmap 源应为当前快照");

    // 模拟重开同工程：内容仓库重建，同 ContentKey/几何/名称，新 buffer 同长度，
    // audioRevision 从 1 重新计数。
    repository->clear();
    const auto reopenedKey = repository->createClip(key.objectId);
    auto* reopenedClip = repository->findClip(reopenedKey);
    expect(reopenedKey == key && reopenedClip != nullptr, "i: 重开应保留相同 ContentKey");
    if (reopenedClip == nullptr)
        return;
    reopenedClip->applyAudioBuffer(makeAudio(-1.0f), 44100.0);

    const auto snapshotB = processor.getContentSnapshot(reopenedKey);
    expect(snapshotB != nullptr && snapshotB->audioRevision == 1,
           "i: 重开新音频的 audioRevision 应从 1 重新计数");

    view.requestContentRedraw();
    expect(ArrangementViewComponentTestProbe::sourceSyncCount(view) == afterInitialSync + 1,
           "i: 同长度新 buffer 只改变内容身份，也应同步源集合一次");
    expect(ArrangementViewComponentTestProbe::mipmapSourceCurrent(view, reopenedKey, snapshotB),
           "i: 重开后 mipmap 源应切到新音频快照");

    const auto* mipmap = ArrangementViewComponentTestProbe::mipmap(view, reopenedKey);
    const auto peakB = mipmap != nullptr
        ? mipmap->queryExactPeak(0, numSamples) : std::optional<PeakSample>{};
    PeakSample expectedB;
    expectedB.setRange(-1.0f, -1.0f);
    expect(peakB.has_value() && peakB->min == expectedB.min && peakB->max == expectedB.max,
           "i: queryExactPeak 应反映新音频 B");

    view.requestContentRedraw();
    ArrangementViewComponentTestProbe::advanceWaveformBuild(view);
    expect(ArrangementViewComponentTestProbe::sourceSyncCount(view) == afterInitialSync + 1,
           "i: 重开后同一内容重复重绘与构建不再同步源集合");
}

} // namespace
} // namespace OpenTune

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    OpenTune::runCommitAssertions();
    OpenTune::runPausedPresentationBaseline();
    OpenTune::runStopEdgePresentation();
    OpenTune::runWaveformSourceSyncAndSceneVersion();
    OpenTune::runReopenedContentWithNewAudioResyncs();
    if (OpenTune::failureCount != 0)
    {
        std::fprintf(stderr, "ArrangementPlayheadCommitTests failed with %d assertion(s)\n",
                     OpenTune::failureCount);
        return 1;
    }
    std::puts("ArrangementPlayheadCommitTests passed (single playhead presentation commit point, "
              "dirty-ledger bookkeeping, explicit presented-playhead commit advance, bidirectional dirty rect, "
              "paused per-frame camera/tile/pixel baseline, stop-edge hold and paused relocation).");
    return 0;
}
