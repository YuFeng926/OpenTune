// F0 绘制缓存契约：
// 1. 缓存只替换 X 源（全曲线 timeline 秒投影）；段发射/合并/长度判定语义由直算
//    原语按当前窗口执行。缓存 X 源与直算 X 复合链逐位一致 → 输出逐点一致。
// 2. 阻断 4 反例回归：短数据修正段（声明 [48,60) 仅 4 值）的发射判定依赖窗口
//    端点——窗口 [48,52) 发射修正值、窗口 [48,60) 整段跳过（OpenTune），
//    OpenDyne 在跳过区回落 original×gapRatio。两窗口 × 两 scheme 的缓存路径
//    与直算路径逐点一致。
// 3. 缓存键 = 帧轴数值 + committed 网格身份 + placement 投影。
// 4. 拖拽修正曲线与基础快照共享原始 F0、能量和时间数组，独立保留修正段。

#include "../Source/Standalone/UI/PianoRoll/PianoRollRenderer.h"
#include "../Source/Standalone/UI/PianoRoll/InteractionState.h"
#include "../Source/Content/ContentEditCommands.h"

#include "../Source/Standalone/UI/PianoRoll/F0VisualCache.h"
#include "../Source/Standalone/UI/PianoRoll/F0VisualSegments.h"
#include "../Source/Standalone/UI/PianoRoll/PianoRollTimeMap.h"
#include "../Source/Standalone/UI/ViewMapper.h"
#include "../Source/Content/ContentSnapshotProjection.h"
#include "../Source/Utils/TimeGrid.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

using namespace OpenTune;

#include "TestAssert.h"

namespace {

// 96 帧 × 128 hop @ 16kHz = 0.768s；覆盖有声/静音/边界值/NaN 能量/越界频率，
// 以及「声明跨度 > 数据长度」的守卫修正段（发射判定依赖请求窗口端点）。
constexpr int kFrames = 96;
constexpr double kFrameSeconds = 128.0 / 16000.0;
constexpr double kContentSeconds = kFrames * kFrameSeconds;

std::shared_ptr<PitchCurve> makeTestCurve()
{
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(128);
    curve->setSampleRate(16000.0);

    std::vector<float> f0(static_cast<std::size_t>(kFrames));
    for (int f = 0; f < kFrames; ++f)
    {
        if (f == 0)            f0[static_cast<std::size_t>(f)] = 0.0f;       // 静音
        else if (f == 1)       f0[static_cast<std::size_t>(f)] = 19.9f;      // 低于下界
        else if (f == 2)       f0[static_cast<std::size_t>(f)] = 20.0f;      // 下界（有声，含）
        else if (f == 3)       f0[static_cast<std::size_t>(f)] = 2000.0f;    // 上界（有声，含）
        else if (f == 4)       f0[static_cast<std::size_t>(f)] = 2000.1f;    // 高于上界
        else if (f == 5)       f0[static_cast<std::size_t>(f)] = 0.0f;
        else if (f % 7 == 6)   f0[static_cast<std::size_t>(f)] = 0.0f;       // 周期性静音
        else                   f0[static_cast<std::size_t>(f)] = 120.0f + 30.0f * static_cast<float>(f % 11);
    }
    curve->setOriginalF0(f0);

    std::vector<float> energy(static_cast<std::size_t>(kFrames));
    for (int f = 0; f < kFrames; ++f)
        energy[static_cast<std::size_t>(f)] = (f == 17)
            ? std::numeric_limits<float>::quiet_NaN()
            : 0.1f + 0.9f * static_cast<float>((f * 13) % 19) / 18.0f;
    curve->setOriginalEnergy(energy);

    // 修正段：正常段、跨静音段、越界值段、守卫段（声明 [48,60) 仅 4 值）。
    curve->replaceCorrectionSegments({
        PitchCorrectionSegment{8, 24, {220.0f, 230.0f, 240.0f, 250.0f, 260.0f, 270.0f,
                                       280.0f, 290.0f, 300.0f, 310.0f, 320.0f, 330.0f,
                                       340.0f, 350.0f, 360.0f, 1999.0f}},
        PitchCorrectionSegment{30, 38, {660.0f, 0.0f, 680.0f, 0.0f, 690.0f, 700.0f,
                                        710.0f, 720.0f}},
        PitchCorrectionSegment{48, 60, {900.0f, 910.0f, 920.0f, 930.0f}},  // 守卫段
        PitchCorrectionSegment{64, 72, {1100.0f, 1120.0f, 1140.0f, 1160.0f,
                                        1180.0f, 1200.0f, 1220.0f, 1240.0f}},
    });
    return curve;
}

struct Fixture
{
    ContentState state;
    std::shared_ptr<const EditableContentSnapshot> owner;
    ContentTimelineProjection projection;
};

Fixture makeFixture()
{
    Fixture fx;
    fx.state.analysis.pitchCurve = makeTestCurve();
    fx.state.analysis.originalF0State = OriginalF0State::Ready;
    fx.state.pitchShiftSettings = PitchShiftSettings{2, 0};  // gapRatio = 2^(2/12) ≈ 1.12246
    fx.state.timeGrid = TimeGridSnapshot::makeFromHandles(std::vector<TimeHandle>{
        {1, 0.0, 0.0, HandleKind::ClipStart, Confidence::Default},
        {2, 0.4, 0.3, HandleKind::UserAdded, Confidence::Default},
        {3, 0.768, 0.768, HandleKind::ClipEnd, Confidence::Default}});
    fx.state.sourceWindow = SourceWindow{31, {}, 0.0, 0.768};
    fx.state.notes.push_back({});
    fx.state.notes.front().startTime = 0.064;
    fx.state.notes.front().endTime = 0.7;

    auto owner = std::make_shared<EditableContentSnapshot>(makeContentSnapshot(fx.state));
    owner->noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(owner->notes));
    fx.owner = std::move(owner);
    fx.projection = ContentTimelineProjection{10.0, kContentSeconds, 0.0, kContentSeconds};
    return fx;
}

struct Viewport { double visibleStart; double pixelsPerSecond; int contentStartX; int width; };

// 与 drawF0Curve 相同口径的可见帧窗口：视口 [contentStartX, contentStartX+width]
// 外扩 10 帧，clamp 到 [0, frames)。X 对帧单调不减（pps > 0），线性扫描与二分同结果。
void visibleWindow(const PianoRollTimeMap& map, ViewMapper coords,
                   int frames, int& startFrame, int& endFrameExclusive)
{
    const auto frameX = [&](int frame) {
        return map.sourceToXExact(static_cast<double>(frame) * kFrameSeconds);
    };
    const double left = static_cast<double>(coords.contentStartX);
    const double right = static_cast<double>(coords.contentStartX + coords.contentWidth);
    int firstVisible = frames;
    int pastVisible = frames;
    for (int f = 0; f < frames; ++f)
    {
        if (frameX(f) >= left) { firstVisible = f; break; }
    }
    for (int f = firstVisible; f < frames; ++f)
    {
        if (frameX(f) > right) { pastVisible = f; break; }
    }
    startFrame = std::max(0, firstVisible - 10);
    endFrameExclusive = std::min(frames, pastVisible + 10);
}

bool sameSegments(const std::vector<F0VisualSegment>& direct,
                  const std::vector<F0VisualSegment>& cached)
{
    // 逐位相等（NaN 的 hotMix 两路径传播同一 NaN 位型；位型相同即像素相同）。
    auto bitsEqual = [](float a, float b) {
        std::uint32_t ia = 0;
        std::uint32_t ib = 0;
        std::memcpy(&ia, &a, sizeof(float));
        std::memcpy(&ib, &b, sizeof(float));
        return ia == ib;
    };
    if (direct.size() != cached.size())
    {
        std::fprintf(stderr, "  segment count mismatch: direct=%zu cached=%zu\n",
                     direct.size(), cached.size());
        return false;
    }
    for (std::size_t s = 0; s < direct.size(); ++s)
    {
        if (direct[s].pathFirst != cached[s].pathFirst
            || direct[s].pathLast != cached[s].pathLast)
        {
            std::fprintf(stderr, "  seg %zu path range: direct [%d,%d] cached [%d,%d]\n", s,
                         direct[s].pathFirst, direct[s].pathLast,
                         cached[s].pathFirst, cached[s].pathLast);
            return false;
        }
        if (direct[s].points.size() != cached[s].points.size())
        {
            std::fprintf(stderr, "  seg %zu point count: direct=%zu cached=%zu\n", s,
                         direct[s].points.size(), cached[s].points.size());
            return false;
        }
        for (std::size_t p = 0; p < direct[s].points.size(); ++p)
        {
            const auto& a = direct[s].points[p];
            const auto& b = cached[s].points[p];
            if (!bitsEqual(a.x, b.x) || !bitsEqual(a.y, b.y)
                || !bitsEqual(a.levelHotMix, b.levelHotMix)
                || a.noteColour.getARGB() != b.noteColour.getARGB())
            {
                std::fprintf(stderr,
                    "  seg %zu pt %zu: x %.9g/%.9g y %.9g/%.9g hm %.9g/%.9g col %08x/%08x\n",
                    s, p, a.x, b.x, a.y, b.y, a.levelHotMix, b.levelHotMix,
                    a.noteColour.getARGB(), b.noteColour.getARGB());
                return false;
            }
        }
    }
    return true;
}

// 与 drawF0Curve 逐条对应的两路构建；cache 非空时 makeFrameToX 换用缓存 X 源
// （生产路径的缓存分支），发射原语（原始单段 / forEachCorrectionF0Span /
// forEachEffectiveF0Span）与直算完全相同。withOriginal=false 时只跑 corrected
// pass（守卫段发射断言的口径）。
std::vector<F0VisualSegment> buildSegments(bool notesPrimaryScheme,
                                           const EditableContentSnapshot& owner,
                                           const ContentTimelineProjection& projection,
                                           ViewMapper coords,
                                           int startFrame, int endFrameExclusive,
                                           const F0VisualCacheEntry* cache,
                                           bool withOriginal = true)
{
    const auto& pitchSnapshot = *owner.pitchCurve;
    const F0Timeline timeline(pitchSnapshot.getHopSize(), pitchSnapshot.getSampleRate(),
                              static_cast<int>(pitchSnapshot.size()));
    const PianoRollTimeMap map(projection, *owner.timeGrid, coords);
    const auto makeFrameToX = [&](int frame) -> float {
        if (cache != nullptr)
            return static_cast<float>(coords.timeToXExact(cache->timelineSeconds[static_cast<std::size_t>(frame)]));
        return static_cast<float>(map.sourceToXExact(timeline.timeAtFrame(frame)));
    };
    const auto makeFrameToY = [&](int, float frequency) -> float {
        return coords.freqToY(frequency);
    };
    const auto colourAt = [&](int frame) {
        return juce::Colour(0xFF000000u | static_cast<uint32_t>(0x40u + (frame % 7) * 0x11u));
    };
    const float bandX0 = -std::numeric_limits<float>::max();
    const float bandX1 = std::numeric_limits<float>::max();
    const std::vector<float>* originalEnergy = &pitchSnapshot.getOriginalEnergy();
    if (originalEnergy->empty()) originalEnergy = nullptr;

    std::vector<F0VisualSegment> segments;
    if (withOriginal && !notesPrimaryScheme)
    {
        const auto& originalF0 = pitchSnapshot.getOriginalF0();
        const int origStart = startFrame;
        const int origEnd = std::min(endFrameExclusive, static_cast<int>(originalF0.size()));
        auto originalProducer = [&](auto&& sink) {
            if (origStart < origEnd)
                sink(origStart, originalF0.data() + origStart, origEnd - origStart, 1.0f);
        };
        const auto original = buildF0VisualSegments(
            originalEnergy, origEnd, makeFrameToX, makeFrameToY, originalProducer,
            colourAt, bandX0, bandX1);
        segments.insert(segments.end(), original.begin(), original.end());
    }

    const bool shouldDrawCorrected = notesPrimaryScheme
        ? pitchSnapshot.hasOriginalF0Data()
        : pitchSnapshot.hasCorrectionLayer();
    if (shouldDrawCorrected)
    {
        auto correctedProducer = [&](auto&& sink) {
            if (notesPrimaryScheme)
                owner.forEachEffectiveF0Span(startFrame, endFrameExclusive, sink);
            else
                pitchSnapshot.forEachCorrectionF0Span(startFrame, endFrameExclusive,
                    [&](int spanStartFrame, const float* values, int count) {
                        sink(spanStartFrame, values, count, 1.0f);
                    });
        };
        const auto corrected = buildF0VisualSegments(
            originalEnergy, endFrameExclusive, makeFrameToX, makeFrameToY, correctedProducer,
            colourAt, bandX0, bandX1);
        segments.insert(segments.end(), corrected.begin(), corrected.end());
    }
    return segments;
}

void compareSchemeAndViewports(bool notesPrimaryScheme, const Fixture& fx,
                               F0VisualCacheStore& store)
{
    // 时间数组跨 scheme 复用：两种 scheme 解析到同一条目（键不含 scheme/gapRatio）。
    const auto* entry = store.resolve(fx.owner, fx.owner, fx.projection);
    check(entry != nullptr, "committed snapshots resolve to an entry");
    check(entry == store.resolve(fx.owner, fx.owner, fx.projection),
          "time array shared across schemes");

    const Viewport viewports[] = {
        {9.9, 60.0, 60, 900},
        {10.2, 240.0, 60, 800},
        {10.55, 480.0, 60, 640},
    };
    for (const auto& vp : viewports)
    {
        ViewMapper coords;
        coords.visibleStartSeconds = vp.visibleStart;
        coords.pixelsPerSecond = vp.pixelsPerSecond;
        coords.contentStartX = vp.contentStartX;
        coords.contentWidth = vp.width;
        const PianoRollTimeMap map(fx.projection, *fx.owner->timeGrid, coords);
        int startFrame = 0;
        int endFrameExclusive = 0;
        visibleWindow(map, coords, kFrames, startFrame, endFrameExclusive);

        const auto direct = buildSegments(notesPrimaryScheme, *fx.owner, fx.projection, coords,
                                          startFrame, endFrameExclusive, nullptr);
        const auto cachedX = buildSegments(notesPrimaryScheme, *fx.owner, fx.projection, coords,
                                           startFrame, endFrameExclusive, entry);
        check(sameSegments(direct, cachedX),
              notesPrimaryScheme ? "OpenDyne cache-X equals direct"
                                 : "OpenTune cache-X equals direct");
    }
}

bool testF0VisualCacheDirectEquivalence()
{
    const auto fx = makeFixture();
    F0VisualCacheStore store;
    compareSchemeAndViewports(false, fx, store);
    compareSchemeAndViewports(true, fx, store);
    return failures == 0;
}

// 阻断 4 反例回归：守卫修正段（声明 [48,60) 仅 4 值）的发射判定依赖窗口端点。
void compareGuardWindows(bool notesPrimaryScheme, const Fixture& fx, F0VisualCacheStore& store)
{
    const auto* entry = store.resolve(fx.owner, fx.owner, fx.projection);
    check(entry != nullptr, "guard-window resolve");

    ViewMapper coords;
    coords.visibleStartSeconds = 10.0;
    coords.pixelsPerSecond = 2000.0;
    coords.contentStartX = 60;
    coords.contentWidth = 2000;

    const int windows[][2] = {{48, 52}, {48, 60}};
    for (const auto& window : windows)
    {
        const auto direct = buildSegments(notesPrimaryScheme, *fx.owner, fx.projection, coords,
                                          window[0], window[1], nullptr);
        const auto cachedX = buildSegments(notesPrimaryScheme, *fx.owner, fx.projection, coords,
                                           window[0], window[1], entry);
        check(sameSegments(direct, cachedX),
              notesPrimaryScheme ? "OpenDyne guard window cache equals direct"
                                 : "OpenTune guard window cache equals direct");

        // 守卫发射断言的口径是 corrected pass（原始 pass 与守卫判定无关）。
        const auto correctedOnly = buildSegments(notesPrimaryScheme, *fx.owner, fx.projection,
                                                 coords, window[0], window[1], nullptr, false);
        if (window[0] == 48 && window[1] == 52 && !notesPrimaryScheme)
            check(!correctedOnly.empty(), "narrow window emits the guarded segment's data");
        if (window[0] == 48 && window[1] == 60 && !notesPrimaryScheme)
            check(correctedOnly.empty(), "full-span request skips the guarded segment entirely");
        if (window[0] == 48 && window[1] == 60 && notesPrimaryScheme)
        {
            check(!correctedOnly.empty(),
                  "OpenDyne gap-fills the skipped segment with original x gapRatio");

            // 实值断言：frame 49 原始 270Hz，跳过守卫段后回落 original×gapRatio
            // （270 × 2^(2/12) ≈ 303.065Hz）。
            const PianoRollTimeMap map(fx.projection, *fx.owner->timeGrid, coords);
            const float frame49X = static_cast<float>(map.sourceToXExact(
                static_cast<double>(49) * kFrameSeconds));
            const double gapRatio = fx.state.pitchShiftSettings.getPitchRatio();
            const float expectedY = coords.freqToY(270.0f * static_cast<float>(gapRatio));
            bool frame49Matches = false;
            for (const auto& segment : correctedOnly)
                for (const auto& point : segment.points)
                    if (point.x == frame49X && point.y == expectedY)
                        frame49Matches = true;
            check(frame49Matches, "frame 49 falls back to original 270Hz x gapRatio (303.065Hz)");
        }
    }
}

bool testF0VisualCacheGuardWindowEmission()
{
    const auto fx = makeFixture();
    F0VisualCacheStore store;
    compareGuardWindows(false, fx, store);
    compareGuardWindows(true, fx, store);
    return failures == 0;
}

bool testF0VisualCacheStoreKeys()
{
    const auto fx = makeFixture();
    F0VisualCacheStore store;

    // 外层快照身份不同、帧轴/网格/投影相同 → 插件路径（每次新建外层快照）命中。
    auto outerAgain = std::make_shared<const EditableContentSnapshot>(makeContentSnapshot(fx.state));
    check(outerAgain != fx.owner, "plugin path creates a fresh outer snapshot per read");
    const auto* first = store.resolve(fx.owner, fx.owner, fx.projection);
    check(first != nullptr, "resolve builds entry");
    const auto* second = store.resolve(outerAgain, outerAgain, fx.projection);
    check(second == first, "frame axis values key the cache (plugin path hits)");

    // 纯音高/能量变更（新曲线对象、同一帧轴）→ 复用同一时间数组。
    // 网格共享同一 committed 对象（键按网格身份）。
    auto retuned = makeFixture();
    retuned.state.timeGrid = fx.state.timeGrid;
    auto retunedCurve = makeTestCurve()->deriveCopy();
    std::vector<float> shiftedF0(static_cast<std::size_t>(kFrames));
    for (int f = 0; f < kFrames; ++f)
        shiftedF0[static_cast<std::size_t>(f)] = 300.0f;
    retunedCurve->setOriginalF0(shiftedF0);
    retuned.state.analysis.pitchCurve = retunedCurve;
    retuned.owner = std::make_shared<const EditableContentSnapshot>(
        makeContentSnapshot(retuned.state));
    check(retuned.owner->pitchCurve != fx.owner->pitchCurve,
          "pure pitch change publishes a new curve object");
    check(store.resolve(retuned.owner, retuned.owner, retuned.projection) == first,
          "same frame axis reuses the timeline array across curve objects");

    // 通过真实的规划入口生成拖拽曲线，绘制期间只借用草稿音符。
    InteractionState state;
    auto& draft = state.noteDraft;
    draft.begin(fx.owner);
    std::vector<Note> beforeValueEdit;
    std::vector<std::size_t> changedValuePositions;
    draft.applyValueEdits({ 0 }, fx.owner->notes,
                          [](std::vector<Note>& notesInDraft, std::vector<std::size_t>& changed) {
                              notesInDraft.front().pitch = 330.0f;
                              notesInDraft.front().pitchOffset = 2.0f;
                              changed.push_back(0);
                          },
                          beforeValueEdit, changedValuePositions);
    const NoteIndex draftNotesIndex = NoteIndex::build(draft.workingNotes);
    auto plan = ContentEditCommands::planNoteCorrectionInRanges(
        *fx.owner, draft.workingNotes, draftNotesIndex, {{8, 24}}, {{0.064, 0.7}}, 1.0f, {});
    check(plan.has_value(), "note drag creates a correction plan");
    if (!plan) return false;
    // 草稿只持有一份计划：渲染与提交消费同一份。
    state.noteDraft.correctionPlan = std::move(plan);
    PianoRollRenderer::ContentRenderItem item;
    item.ownerSnapshot = item.committedSnapshot = fx.owner;
    item.displayNotes = &draft.workingNotes;
    item.previewCurve = state.noteDraft.correctionPlan->curve;
    const auto* preview = item.correctionCurve();
    const auto& base = *fx.owner->pitchCurve;
    check(preview != &base && preview == state.noteDraft.correctionPlan->curve.get(),
          "render pass uses the planned curve");
    check(!base.getOriginalF0().empty() && preview->getOriginalF0().data() == base.getOriginalF0().data(),
          "preview shares the nonempty original F0 array");
    check(!base.getOriginalEnergy().empty() && preview->getOriginalEnergy().data() == base.getOriginalEnergy().data(),
          "preview shares the nonempty original energy array");
    const auto* previewEntry = store.resolve(item.ownerSnapshot, item.committedSnapshot, fx.projection);
    check(previewEntry == first && previewEntry->timelineSeconds.data() == first->timelineSeconds.data(),
          "preview reuses committed time array");
    check(item.displayNotes->front().pitchOffset == 2.0f && fx.owner->notes.front().pitchOffset == 0.0f,
          "draft note does not mutate the base note");

    // 与把曲线发布为正式结果后的逐帧数值对比，包括全局移调的空档。
    EditableContentSnapshot published;
    published.pitchCurve = item.previewCurve;
    published.pitchShiftSettings = fx.owner->pitchShiftSettings;
    const auto effective = [](const EditableContentSnapshot& content, const PitchCurveSnapshot* correction) {
        std::vector<float> values(kFrames);
        content.forEachEffectiveF0Span(0, kFrames, [&](int start, const float* data, int length, float gain) {
            for (int i = 0; i < length; ++i)
                values[static_cast<std::size_t>(start + i)] = data[i] * gain;
        }, correction);
        return values;
    };
    const auto display = effective(*item.ownerSnapshot, preview);
    check(display == effective(published, nullptr) && display != effective(*fx.owner, nullptr),
          "preview emits the published correction and effective gaps");
    check(base.getCorrectionSegments().front().f0Data.front() == 220.0f,
          "planning leaves the original correction layer untouched");
    auto updated = std::make_shared<EditableContentSnapshot>(makeContentSnapshot(fx.state));
    ++updated->notesRevision;
    updated->notes.front().pitchOffset = -3.0f;
    const auto* updatedEntry = store.resolve(updated, updated, fx.projection);
    check(!state.displaysNoteDraft(updated->notesRevision, updated->pitchCurve.get())
              && draft.active && draft.expectedNotesRevision == fx.owner->notesRevision
              && updated->notes.front().pitchOffset != draft.workingNotes.front().pitchOffset,
          "external revision rejects both draft notes and corrections without cancelling the transaction");
    check(updatedEntry == first && updated->timeGrid == fx.owner->timeGrid
              && updated->pitchCurve.get() == &base && updated->pitchCurve->isVocoderFrame(8) == base.isVocoderFrame(8),
          "notes-only revision retains the committed frame axis, analysis and correction mask");
    check(state.displaysNoteDraft(fx.owner->notesRevision, &base)
              && !state.displaysNoteDraft(fx.owner->notesRevision, retuned.owner->pitchCurve.get()),
          "a correction draft requires its original F0 owner");
    state.noteDraft.correctionPlan.reset();
    check(state.displaysNoteDraft(updated->notesRevision, updated->pitchCurve.get()),
          "an ordinary note draft without a preview curve remains visible");
    state.noteDraft.correctionPlan.emplace();
    state.noteDraft.correctionPlan->curve = item.previewCurve;
    state.resetTransient();
    check(!state.noteDraft.correctionPlan && !draft.active && item.correctionCurve() == preview,
          "cancellation clears the draft while the render pass retains its curve");
    item.previewCurve.reset();
    check(item.correctionCurve() == &base, "without preview the base curve is used");

    // 帧轴变更（帧数不同）→ 重建独立条目。
    auto shorter = makeFixture();
    auto shorterCurve = makeTestCurve()->deriveCopy();
    {
        std::vector<float> truncatedF0 = shorterCurve->getSnapshot()->getOriginalF0();
        truncatedF0.resize(static_cast<std::size_t>(kFrames) - 8);
        std::vector<float> truncatedEnergy = shorterCurve->getSnapshot()->getOriginalEnergy();
        truncatedEnergy.resize(static_cast<std::size_t>(kFrames) - 8);
        shorterCurve->setOriginalF0(truncatedF0);
        shorterCurve->setOriginalEnergy(truncatedEnergy);
    }
    shorter.state.analysis.pitchCurve = shorterCurve;
    shorter.owner = std::make_shared<const EditableContentSnapshot>(
        makeContentSnapshot(shorter.state));
    const auto* shorterEntry = store.resolve(shorter.owner, shorter.owner, shorter.projection);
    check(shorterEntry != nullptr && shorterEntry != first,
          "frame count change rebuilds a distinct entry");

    // committed 网格身份变更 → 重建独立条目。
    const auto otherFixture = makeFixture();
    const auto* otherGrid = store.resolve(otherFixture.owner, otherFixture.owner,
                                          otherFixture.projection);
    check(otherGrid != nullptr && otherGrid != first && otherGrid != shorterEntry,
          "different committed time grid rebuilds a distinct entry");

    // 投影任一双精度变更 → 重建独立条目。
    const ContentTimelineProjection shifted{10.5, fx.projection.timelineDurationSeconds,
                                            fx.projection.contentStartSeconds,
                                            fx.projection.contentDurationSeconds};
    const auto* shiftedEntry = store.resolve(fx.owner, fx.owner, shifted);
    const auto* afterShift = store.resolve(fx.owner, fx.owner, fx.projection);
    check(shiftedEntry != nullptr && shiftedEntry != afterShift && shiftedEntry != first,
          "projection change rebuilds a distinct entry");

    // 导入待分析：曲线快照为空 → 不缓存（直算侧自身判空不绘制）。
    auto pending = makeFixture();
    auto emptyState = pending.state;
    emptyState.analysis.pitchCurve = nullptr;
    const auto emptyOwner = std::make_shared<const EditableContentSnapshot>(
        makeContentSnapshot(emptyState));
    check(store.resolve(emptyOwner, emptyOwner, pending.projection) == nullptr,
          "null pitch curve does not cache and does not dereference");

    // prune：本轮未命中条目清除，命中条目保留。original 条目是首个插入（索引 0），
    // 其后条目的 erase 不移动索引 0，指针跨 prune 稳定可比较。
    const auto* kept = store.resolve(fx.owner, fx.owner, fx.projection);
    store.prune();
    const auto* afterPrune = store.resolve(fx.owner, fx.owner, fx.projection);
    check(afterPrune == kept, "prune keeps the entry used in the last pass");
    return failures == 0;
}

// UI-01/03：草稿 resize 单事件只改目标/相邻音符并增量维护 noteIndex（不重建整表、不改发布快照）。
bool sameDraftNote(const Note& left, const Note& right)
{
    return left.startTime == right.startTime && left.endTime == right.endTime
        && left.pitch == right.pitch && left.pitchOffset == right.pitchOffset
        && left.dirty == right.dirty;
}

bool sameDraftNotes(const std::vector<Note>& left, const std::vector<Note>& right)
{
    if (left.size() != right.size())
        return false;
    for (std::size_t i = 0; i < left.size(); ++i)
        if (!sameDraftNote(left[i], right[i]))
            return false;
    return true;
}

void testNoteDraftResizeIncremental()
{
    std::vector<Note> notes;
    for (int i = 0; i < 48; ++i) {
        Note note;
        const double start = static_cast<double>((i * 29) % 48) * 0.25;
        note.startTime = start;
        note.endTime = start + 0.5 + static_cast<double>((i * 7) % 4) * 0.25;
        note.pitch = 110.0f + static_cast<float>(i);
        notes.push_back(note);
    }
    auto snapshot = std::make_shared<EditableContentSnapshot>();
    snapshot->notes = notes;
    snapshot->notesRevision = 17;
    snapshot->contentRevision = 5;
    snapshot->noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(notes));
    const auto publishedIndex = snapshot->noteIndex;
    const std::vector<std::size_t> publishedRange = publishedIndex->positionsInRange(1.0, 8.0);
    const std::vector<std::size_t> publishedPoint = publishedIndex->positionsAtPoint(2.0);

    InteractionState state;
    auto& draft = state.noteDraft;
    draft.begin(snapshot);
    check(draft.active && draft.workingNotes.size() == notes.size()
              && draft.noteIndex == publishedIndex && draft.notesRevision != 0
              && draft.expectedNotesRevision == 17 && draft.plannedContentRevision == 5,
          "draft begin materializes working notes and bumps notesRevision");
    const uint64_t afterBeginRevision = draft.notesRevision;

    const int target = 5;  // 非端点的存储索引，两侧都有邻居
    struct Step
    {
        NoteResizeEdge edge;
        double clampedTime;
    };
    const Step steps[] = {
        { NoteResizeEdge::Left, 0.30 }, { NoteResizeEdge::Left, 0.60 },
        { NoteResizeEdge::Left, 0.42 }, { NoteResizeEdge::Right, 2.60 },
        { NoteResizeEdge::Right, 1.90 }, { NoteResizeEdge::Left, 0.31 },
    };
    bool ok = true;
    bool sawChange = false;
    uint64_t revision = afterBeginRevision;
    const NoteIndex* exclusiveIndex = nullptr;
    for (const auto& step : steps) {
        const auto edit = draft.applyResizeEdit(snapshot->notes, target, step.edge,
                                                 step.clampedTime, 0.02);
        // 局部失效载荷：只含被改动的目标/让位邻居（≤3），不是整表。
        if (edit.beforeNotes.size() > 3 || edit.afterNotes.size() > 3)
            ok = false;
        // 每事件结果等于从基线整表规划的结果。
        const auto fullPlan = planNoteResizeEdit(snapshot->notes, target, step.edge,
                                                 step.clampedTime, 0.02);
        if (!sameDraftNotes(draft.workingNotes, fullPlan.afterNotes))
            ok = false;
        // 索引指针：首次编辑懒复制一次后保持稳定（原地增量，不是每事件重建）。
        if (draft.noteIndex == nullptr || draft.noteIndex == publishedIndex)
            ok = false;
        if (exclusiveIndex == nullptr)
            exclusiveIndex = draft.noteIndex.get();
        else if (draft.noteIndex.get() != exclusiveIndex)
            ok = false;
        // 草稿索引与 workingNotes 同源：顺序、位置映射、抽样查询与 fresh build 逐值一致。
        const NoteIndex fresh = NoteIndex::build(draft.workingNotes);
        if (draft.noteIndex->size() != fresh.size()) {
            ok = false;
        } else {
            for (std::size_t position = 0; ok && position < fresh.size(); ++position) {
                if (draft.noteIndex->storageAt(position) != fresh.storageAt(position)
                    || draft.noteIndex->positionOf(fresh.storageAt(position)) != position)
                    ok = false;
            }
        }
        for (int q = 0; q <= 20 && ok; ++q) {
            const double t = static_cast<double>(q) * 0.25;
            if (draft.noteIndex->positionsAtPoint(t) != fresh.positionsAtPoint(t)
                || draft.noteIndex->positionsInRange(t, t + 1.0) != fresh.positionsInRange(t, t + 1.0))
                ok = false;
        }
        if (edit.changed) {
            sawChange = true;
            if (draft.notesRevision <= revision)
                ok = false;
        }
        revision = draft.notesRevision;
    }
    check(ok && sawChange && draft.notesRevision > afterBeginRevision,
          "draft resize updates one note boundary and its index incrementally");
    // 已发布快照索引与快照音符未被原地修改。
    check(snapshot->noteIndex == publishedIndex
              && snapshot->noteIndex.get() != exclusiveIndex
              && snapshot->noteIndex->positionsInRange(1.0, 8.0) == publishedRange
              && snapshot->noteIndex->positionsAtPoint(2.0) == publishedPoint
              && sameDraftNotes(snapshot->notes, notes),
          "resize edits leave the published snapshot index and notes untouched");

    // 值编辑入口（pitch/mod/drift）不改 start/end，noteIndex 对象不变，推进 notesRevision。
    const NoteIndex* indexBeforeValueEdit = draft.noteIndex.get();
    const uint64_t revisionBeforeValueEdit = draft.notesRevision;
    ContentNoteValueEditRequest request;
    ContentNoteValueEdit valueEdit;
    valueEdit.kind = ContentNoteValueEdit::Kind::SetPitchOffset;
    valueEdit.position = static_cast<std::size_t>(target);
    valueEdit.pitchOffset = 0.5f;
    request.edits.push_back(valueEdit);
    std::vector<Note> beforeValue;
    std::vector<std::size_t> changedPositions;
    draft.applyValueEdits({ target }, snapshot->notes,
                          [&request](std::vector<Note>& notesInDraft,
                                     std::vector<std::size_t>& changed) {
                              ContentEditCommands::applyNoteValueEditsInPlace(notesInDraft, request, changed);
                          },
                          beforeValue, changedPositions);
    check(draft.notesRevision > revisionBeforeValueEdit
              && draft.noteIndex.get() == indexBeforeValueEdit
              && !changedPositions.empty()
              && draft.workingNotes[static_cast<std::size_t>(target)].pitchOffset == 0.5f,
          "value edit bumps notesRevision without touching the note index");

    const uint64_t revisionBeforeClear = draft.notesRevision;
    draft.clear();
    check(!draft.active && draft.noteIndex == nullptr && draft.workingNotes.empty()
              && draft.notesRevision > revisionBeforeClear,
          "clear resets the draft and bumps notesRevision");
}

} // namespace

int main()
{
    testF0VisualCacheDirectEquivalence();
    testF0VisualCacheGuardWindowEmission();
    testF0VisualCacheStoreKeys();
    testNoteDraftResizeIncremental();

    if (failures != 0)
    {
        std::fprintf(stderr, "F0VisualCacheTests: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("F0VisualCacheTests passed.");
    return 0;
}
