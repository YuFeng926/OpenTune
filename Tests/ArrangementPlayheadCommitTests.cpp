#include "Standalone/UI/ArrangementViewComponent.h"
#include "PluginProcessor.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cstdio>
#include <cmath>

namespace OpenTune {

// 测试专用观测探针：只读取生产状态并驱动真实 paint，不复制任何私有呈现逻辑。
struct ArrangementViewComponentTestProbe
{
    static double playheadTime(const ArrangementViewComponent& view) { return view.playheadTimeForPaint_; }
    static juce::Rectangle<int> lastPlayheadRect(const ArrangementViewComponent& view) { return view.lastPlayheadRect_; }
    static juce::Rectangle<int> playheadDirtyRect(const ArrangementViewComponent& view) { return view.playheadDirtyRect(); }
    // 相机与瓦片观测：转发既有成员，不复制范围/几何公式。
    static juce::Rectangle<int> contentViewport(const ArrangementViewComponent& view) { return view.getContentViewportBounds(); }
    static int visibleTileCount(const ArrangementViewComponent& view) { return static_cast<int>(view.compositeCache_.getTileCount()); }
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

// 逐像素严格相等比较：返回首个差异像素（无差异返回 false）。
bool findFirstPixelDifference(const juce::Image& lhs, const juce::Image& rhs, juce::Point<int>& diff)
{
    const juce::Image::BitmapData lhsData(lhs, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData rhsData(rhs, juce::Image::BitmapData::readOnly);
    for (int y = 0; y < lhs.getHeight(); ++y)
    {
        for (int x = 0; x < lhs.getWidth(); ++x)
        {
            if (lhsData.getPixelColour(x, y) != rhsData.getPixelColour(x, y))
            {
                diff = {x, y};
                return true;
            }
        }
    }
    return false;
}

bool sameFrameSize(const juce::Image& lhs, const juce::Image& rhs, const char* label)
{
    if (lhs.getWidth() == rhs.getWidth() && lhs.getHeight() == rhs.getHeight())
        return true;
    std::fprintf(stderr, "FAIL: %s size mismatch %dx%d vs %dx%d\n", label,
                 lhs.getWidth(), lhs.getHeight(), rhs.getWidth(), rhs.getHeight());
    ++failureCount;
    return false;
}

void expectSamePixels(const juce::Image& lhs, const juce::Image& rhs, const char* label)
{
    if (!sameFrameSize(lhs, rhs, label))
        return;
    juce::Point<int> diff;
    if (!findFirstPixelDifference(lhs, rhs, diff))
    {
        std::printf("%s: pixel-identical %dx%d\n", label, lhs.getWidth(), lhs.getHeight());
        return;
    }
    const juce::Image::BitmapData lhsData(lhs, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData rhsData(rhs, juce::Image::BitmapData::readOnly);
    std::fprintf(stderr, "FAIL: %s first differing pixel (%d,%d): %08x vs %08x\n", label,
                 diff.x, diff.y, lhsData.getPixelColour(diff.x, diff.y).getARGB(),
                 rhsData.getPixelColour(diff.x, diff.y).getARGB());
    ++failureCount;
}

void expectDifferentPixels(const juce::Image& lhs, const juce::Image& rhs, const char* label)
{
    if (!sameFrameSize(lhs, rhs, label))
        return;
    juce::Point<int> diff;
    if (!findFirstPixelDifference(lhs, rhs, diff))
    {
        std::fprintf(stderr, "FAIL: %s frames are pixel-identical\n", label);
        ++failureCount;
        return;
    }
    std::printf("%s: frames differ, first differing pixel (%d,%d)\n", label, diff.x, diff.y);
}

// 5 组断言全部在同一个 processor 上顺序执行。
void runCommitAssertions()
{
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    processor.getStandaloneArrangement()->setVisibleTrackCount(4);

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
    expectSamePixels(liveFrame, stableFrame, "c: 提交当次帧 vs 稳定帧");

    // (d) ① 提前一帧：未提交时画面不动，提交当次即推进。
    ArrangementViewComponent lagging(processor);
    lagging.setSize(kWidth, kHeight);
    const auto baselineFrame = ArrangementViewComponentTestProbe::capture(lagging);
    processor.setPosition(5.0);
    const auto uncommittedFrame = ArrangementViewComponentTestProbe::capture(lagging);
    expectSamePixels(uncommittedFrame, baselineFrame, "d: 未提交帧 vs 基线帧");
    lagging.commitPresentedPlayhead();
    expect(ArrangementViewComponentTestProbe::playheadTime(lagging) == 5.0,
           "d: 提交后播放头缓存应为 5.0");
    const auto advancedFrame = ArrangementViewComponentTestProbe::capture(lagging);
    expectDifferentPixels(advancedFrame, baselineFrame, "d: 提交当次帧 vs 基线帧");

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
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    processor.getStandaloneArrangement()->setVisibleTrackCount(4);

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
    expectSamePixels(frameA, frameB, "f: 同一呈现秒连续两帧");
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

} // namespace

} // namespace OpenTune

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    OpenTune::runCommitAssertions();
    OpenTune::runPausedPresentationBaseline();
    if (OpenTune::failureCount != 0)
    {
        std::fprintf(stderr, "ArrangementPlayheadCommitTests failed with %d assertion(s)\n",
                     OpenTune::failureCount);
        return 1;
    }
    std::puts("ArrangementPlayheadCommitTests passed (single playhead presentation commit point, "
              "dirty-ledger bookkeeping, pause seek first-new-frame advance, bidirectional dirty rect, "
              "paused per-frame camera/tile/pixel baseline).");
    return 0;
}
