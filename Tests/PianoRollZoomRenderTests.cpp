#include "Standalone/UI/PianoRollComponent.h"
#include "Standalone/UI/PianoRoll/PianoRollTimeMap.h"
#include "Standalone/UI/PianoRoll/WaveformPreheatPlanner.h"
#include "Content/ContentState.h"
#include "Content/StandaloneClipContent.h"
#include "PluginProcessor.h"
#include "Utils/NoteEqSettings.h"
#include "Utils/PlayHeadState.h"
#include "Utils/TimeCoordinate.h"
#include "Utils/UndoManager.h"

#include <juce_graphics/juce_graphics.h>

#include <cmath>
#include <cstdio>
#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "ImageCompare.h"

namespace OpenTune {

// JUCE 软件渲染上下文转发器：仅在 strokePath 处记录传入的中心线 Path（观测），
// 其余调用全部转发继续真实绘制。复用生产 renderer 与 PianoRollComponent::drawContent
// 的实际代码路径，不新增生产测试钩子或镜像规则。
class F0StrokeRecordingContext : public juce::LowLevelGraphicsContext
{
public:
    explicit F0StrokeRecordingContext(juce::LowLevelGraphicsContext& target) : target(target) {}

    bool isVectorDevice() const override { return target.isVectorDevice(); }
    void setOrigin(juce::Point<int> origin) override { target.setOrigin(origin); }
    void addTransform(const juce::AffineTransform& transform) override { target.addTransform(transform); }
    float getPhysicalPixelScaleFactor() const override { return target.getPhysicalPixelScaleFactor(); }
    bool clipToRectangle(const juce::Rectangle<int>& area) override { return target.clipToRectangle(area); }
    bool clipToRectangleList(const juce::RectangleList<int>& area) override { return target.clipToRectangleList(area); }
    void excludeClipRectangle(const juce::Rectangle<int>& area) override { target.excludeClipRectangle(area); }
    void clipToPath(const juce::Path& path, const juce::AffineTransform& transform) override
    {
        target.clipToPath(path, transform);
    }
    void clipToImageAlpha(const juce::Image& image, const juce::AffineTransform& transform) override
    {
        target.clipToImageAlpha(image, transform);
    }
    bool clipRegionIntersects(const juce::Rectangle<int>& area) override { return target.clipRegionIntersects(area); }
    juce::Rectangle<int> getClipBounds() const override { return target.getClipBounds(); }
    bool isClipEmpty() const override { return target.isClipEmpty(); }
    void saveState() override { target.saveState(); }
    void restoreState() override { target.restoreState(); }
    void beginTransparencyLayer(float opacity) override { target.beginTransparencyLayer(opacity); }
    void endTransparencyLayer() override { target.endTransparencyLayer(); }
    void setFill(const juce::FillType& fill) override { target.setFill(fill); }
    void setOpacity(float opacity) override { target.setOpacity(opacity); }
    void setInterpolationQuality(juce::Graphics::ResamplingQuality quality) override
    {
        target.setInterpolationQuality(quality);
    }
    void fillRect(const juce::Rectangle<int>& area, bool replaceExistingContents) override
    {
        target.fillRect(area, replaceExistingContents);
    }
    void fillRect(const juce::Rectangle<float>& area) override { target.fillRect(area); }
    void fillRectList(const juce::RectangleList<float>& rects) override { target.fillRectList(rects); }
    void fillPath(const juce::Path& path, const juce::AffineTransform& transform) override
    {
        target.fillPath(path, transform);
    }
    void drawImage(const juce::Image& image, const juce::AffineTransform& transform) override
    {
        target.drawImage(image, transform);
    }
    void drawLine(const juce::Line<float>& line) override { target.drawLine(line); }
    void setFont(const juce::Font& font) override { target.setFont(font); }
    const juce::Font& getFont() override { return target.getFont(); }
    void drawGlyphs(juce::Span<const uint16_t> glyphs, juce::Span<const juce::Point<float>> positions,
                    const juce::AffineTransform& transform) override
    {
        target.drawGlyphs(glyphs, positions, transform);
    }
    std::unique_ptr<juce::ImageType> getPreferredImageTypeForTemporaryImages() const override
    {
        return target.getPreferredImageTypeForTemporaryImages();
    }
    uint64_t getFrameId() const override { return target.getFrameId(); }

    void strokePath(const juce::Path& path, const juce::PathStrokeType& strokeType,
                    const juce::AffineTransform& transform) override
    {
        strokes.push_back(path);
        target.strokePath(path, strokeType, transform);
    }

    std::vector<juce::Path> strokes;

private:
    juce::LowLevelGraphicsContext& target;
};

struct PianoRollComponentTestProbe
{
    static void zoom(PianoRollComponent& roll, int x, double factor)
    {
        roll.beginZoomPreviewAt(x, factor);
    }

    static void endGesture(PianoRollComponent& roll)
    {
        roll.zoomDeadlineTicks_ = 0;
        roll.probeReportWindowStart_ = OpenTune::TimeCoordinate::monotonicMilliseconds();
    }

    static juce::Image capture(PianoRollComponent& roll, float scale)
    {
        juce::Image frame(juce::Image::ARGB, static_cast<int>(roll.getWidth() * scale),
                          static_cast<int>(roll.getHeight() * scale), true);
        juce::Graphics g(frame);
        g.addTransform(juce::AffineTransform::scale(scale));
        roll.paint(g);
        return frame;
    }

    static bool visibleInk(const juce::Image& layer, juce::Rectangle<int> region, float scale)
    {
        if (!layer.isValid())
            return false;
        const auto physical = (region.toFloat() * scale).getSmallestIntegerContainer()
            .getIntersection(layer.getBounds());
        juce::Image::BitmapData pixels(layer, juce::Image::BitmapData::readOnly);
        for (int y = physical.getY(); y < physical.getBottom(); ++y)
            for (int x = physical.getX(); x < physical.getRight(); ++x)
                if (pixels.getPixelColour(x, y).getAlpha() != 0)
                    return true;
        return false;
    }

    static bool markersVisible(const PianoRollComponent& roll, const EditableContentSnapshot& snapshot,
                               float scale, bool notesPrimary)
    {
        const auto view = roll.makeViewMapper();
        const auto projection = roll.activeContentProjection();
        const PianoRollTimeMap map(projection, *snapshot.timeGrid, view);
        const auto at = [&](double source, float frequency) {
            return juce::Rectangle<int>(map.sourceToX(source) - 3,
                roll.rulerHeight_ + juce::roundToInt(view.freqToY(frequency)) - 3, 7, 7);
        };
        return visibleInk(roll.contentSurface_, at(32.0, 220.0f), scale)
            && visibleInk(roll.contentSurface_, at(32.0, 440.0f), scale)
            && (notesPrimary || visibleInk(roll.waveformSurface_,
                    {map.sourceToX(32.0) - 3, roll.rulerHeight_ + 8, 7, 90}, scale));
    }

    static int staticRasters(const PianoRollComponent& roll) { return roll.staticRasterProbe_.count; }
    static int contentRasters(const PianoRollComponent& roll) { return roll.contentRasterProbe_.count; }

    // ── WaveformQuery 探针按 pass 结算验收 ──
    static int waveformQueryCount(const PianoRollComponent& roll) { return roll.waveformQueryProbe_.count; }
    static double waveformQueryTotalMs(const PianoRollComponent& roll) { return roll.waveformQueryProbe_.totalMs; }
    static void resetWaveformQueryProbe(PianoRollComponent& roll) { roll.waveformQueryProbe_ = {}; }
    static void ensureSurfaces(PianoRollComponent& roll) { roll.ensureSurfaceSizes(); }
    static void rasterWaveformFull(PianoRollComponent& roll, const PianoRollRenderer::ContentRenderItems& items)
    {
        roll.rasterizeWaveform(items);
    }
    static void rasterWaveformStrip(PianoRollComponent& roll, const PianoRollRenderer::ContentRenderItems& items,
                                    juce::Rectangle<int> logical, juce::Rectangle<int> physical)
    {
        roll.rasterizeWaveform(items, logical, physical);
    }

    // ── F0 缩放回归验收 ──
    static int contentStartX(const PianoRollComponent& roll) { return roll.getTimelineContentStartX(); }
    static int contentHeight(const PianoRollComponent& roll) { return roll.getTimelineContentViewportHeight(); }
    static int rulerTop(const PianoRollComponent& roll) { return roll.rulerHeight_; }
    static float renderScale(const PianoRollComponent& roll) { return roll.renderScale_; }
    static juce::Image contentSurfaceCopy(const PianoRollComponent& roll) { return roll.contentSurface_.createCopy(); }
    static PianoRollRenderer::ContentRenderItems buildItems(PianoRollComponent& roll)
    {
        return roll.buildContentRenderItems();
    }
    static ViewMapper viewMapper(PianoRollComponent& roll) { return roll.makeViewMapper(); }
    static void rasterContentStrip(PianoRollComponent& roll, const PianoRollRenderer::ContentRenderItems& items,
                                   juce::Rectangle<int> logical, juce::Rectangle<int> physical)
    {
        roll.rasterizeContent(items, logical, physical);
    }
    // 经生产 drawContent 真实绘制一遍内容层，只取 strokePath 传入的 F0 中心线路径。
    static std::vector<juce::Path> captureF0Strokes(PianoRollComponent& roll,
                                                    const PianoRollRenderer::ContentRenderItems& items)
    {
        juce::Image canvas(juce::Image::ARGB, roll.getWidth(), roll.getHeight(), true);
        juce::LowLevelGraphicsSoftwareRenderer software(canvas);
        F0StrokeRecordingContext recorder(software);
        {
            juce::Graphics g(recorder);
            roll.drawContent(g, roll.viewportState(), roll.getTimelineViewportBounds(),
                             PianoRollComponent::ContentLayer::Notes, items);
        }
        return std::move(recorder.strokes);
    }

    // ── UI-03：命中索引查询（唯一实现）──
    static std::optional<PianoRollRenderer::ContentRenderItem> buildItem(PianoRollComponent& roll, ContentKey key)
    {
        return roll.buildContentRenderItem(key);
    }
    static std::vector<int> hitStorageIndices(PianoRollComponent& roll,
                                              const PianoRollRenderer::ContentRenderItem& item,
                                              double timelineSeconds, bool playing)
    {
        std::vector<int> out;
        for (const auto& hit : roll.queryPlayheadHitNotes(item, timelineSeconds, playing))
            out.push_back(hit.noteIndex);
        std::sort(out.begin(), out.end());
        return out;
    }
    static std::shared_ptr<const NoteIndex> itemIndex(PianoRollComponent& roll,
                                                      const PianoRollRenderer::ContentRenderItem& item)
    { return roll.noteIndexForItem(item); }

    // ── UI-03：命中集缓存（VBlank 唯一写的等价观测入口）──
    static void refreshHitCache(PianoRollComponent& roll, double timelineSeconds, bool playing)
    {
        const auto item = roll.buildContentRenderItem(roll.editedContentKey_);
        if (!item)
            return;
        roll.updatePlayheadHitCache(*item, roll.queryPlayheadHitNotes(*item, timelineSeconds, playing),
                                    timelineSeconds, playing);
    }
    static std::vector<int> cachedHitIndices(PianoRollComponent& roll,
                                             const PianoRollRenderer::ContentRenderItem& item,
                                             double timelineSeconds, bool playing)
    {
        std::vector<int> out;
        for (const auto& hit : roll.cachedPlayheadHitNotes(item, timelineSeconds, playing))
            out.push_back(hit.noteIndex);
        std::sort(out.begin(), out.end());
        return out;
    }
    static std::vector<int> cachedHitStorageIndices(PianoRollComponent& roll,
                                                    double timelineSeconds, bool playing)
    {
        const auto item = roll.buildContentRenderItem(roll.editedContentKey_);
        if (!item)
            return {};
        return cachedHitIndices(roll, *item, timelineSeconds, playing);
    }
    static uint64_t hitQueryCount(const PianoRollComponent& roll) { return roll.playheadHitQueryCount_; }
    static void resetHitQueryCount(PianoRollComponent& roll) { roll.playheadHitQueryCount_ = 0; }
    static bool hitCacheEmpty(const PianoRollComponent& roll)
    {
        const auto& cache = roll.playheadHitCache_;
        return cache.key.committed == nullptr && cache.key.noteIndex == nullptr
            && cache.key.displayNotes == nullptr && cache.hits.empty() && cache.hitBounds.empty();
    }
    static std::vector<juce::Rectangle<int>> cachedHitBounds(const PianoRollComponent& roll)
    {
        return roll.playheadHitCache_.hitBounds;
    }
    static std::vector<PianoRollComponent::PlayheadHitNote> cachedHits(const PianoRollComponent& roll)
    {
        return roll.playheadHitCache_.hits;
    }
    static const std::vector<Note>& draftWorkingNotes(const PianoRollComponent& roll)
    {
        return roll.interactionState_.noteDraft.workingNotes;
    }
    static juce::Rectangle<int> highlightBounds(PianoRollComponent& roll, const std::vector<Note>& notes,
                                                const PianoRollComponent::PlayheadHitNote& hit,
                                                const TimelineViewportCamera& camera)
    {
        return roll.playheadHighlightBounds(notes, hit, camera);
    }
    static void setPlayheadForPaint(PianoRollComponent& roll, double seconds, bool playing)
    {
        roll.playheadPresentation_.reset(seconds);
        roll.playheadIsPlayingForPaint_ = playing;
    }
    static void beginNoteDraft(PianoRollComponent& roll) { roll.beginNoteDraft(); }
    static void clearNoteDraft(PianoRollComponent& roll) { roll.clearNoteDraft(); }
    static void replaceDraftIndex(PianoRollComponent& roll)
    {
        auto& draft = roll.interactionState_.noteDraft;
        draft.noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(draft.workingNotes));
        ++draft.notesRevision;
    }
    static std::weak_ptr<const NoteIndex> draftIndex(const PianoRollComponent& roll)
    {
        return roll.interactionState_.noteDraft.noteIndex;
    }
    static bool draftActive(const PianoRollComponent& roll)
    {
        return roll.interactionState_.noteDraft.active;
    }
    static void applyEqSettings(PianoRollComponent& roll, const EqSettings& settings)
    {
        roll.applyEqSettingsToSelection(settings);
    }
    static void restoreDraftSnapshotIndex(PianoRollComponent& roll)
    {
        auto& draft = roll.interactionState_.noteDraft;
        draft.noteIndex = draft.baselineSnapshot ? draft.baselineSnapshot->noteIndex : nullptr;
    }
    static bool mutateDraftHitNoteInPlaceAndBumpRevision(PianoRollComponent& roll, double timelineSeconds)
    {
        auto& draft = roll.interactionState_.noteDraft;
        for (auto& note : draft.workingNotes) {
            if (timelineSeconds >= note.startTime && timelineSeconds < note.endTime) {
                // 原地改写出一个旧命中音符的几何，并推进草稿内容版本（等价 resize 编辑入口效果）。
                note.startTime = 20.0;
                note.endTime = 20.5;
                ++draft.notesRevision;
                return true;
            }
        }
        return false;
    }
    static void primeEqTargets(PianoRollComponent& roll, std::vector<int> indices, uint64_t revision)
    {
        roll.eqEditTargetIndices_ = std::move(indices);
        roll.eqEditRevision_ = revision;
    }
    static PianoRollComponent::ViewportState surfaceView(const PianoRollComponent& roll)
    {
        return roll.surfaceView_;
    }
    static void scrollHorizontally(PianoRollComponent& roll, double pixels)
    {
        roll.handleHorizontalScrollPixels(pixels);
    }

    // ── UI-06：按层脏位（唯一入口）──
    static bool notesDirty(const PianoRollComponent& roll) { return roll.contentDirty_; }
    static bool waveformDirty(const PianoRollComponent& roll) { return roll.waveformDirty_; }
    static void invalidateNotes(PianoRollComponent& roll) { roll.requestNotesRedraw(); }
    static void invalidateWaveform(PianoRollComponent& roll) { roll.requestWaveformRedraw(); }
};

} // namespace OpenTune

namespace {

using namespace OpenTune;
using Probe = PianoRollComponentTestProbe;

using OpenTune::TestSupport::samePixels;

std::shared_ptr<const EditableContentSnapshot> makeSnapshot()
{
    constexpr int seconds = 48;
    constexpr int rate = 16000;
    constexpr int hop = 160;
    constexpr int framesPerSecond = rate / hop;
    auto snapshot = std::make_shared<EditableContentSnapshot>();
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, seconds * rate);
    audio->clear();
    std::vector<float> f0(seconds * framesPerSecond, 0.0f);
    std::vector<float> energy(f0.size(), 0.0f);
    for (int start : {14, 30}) {
        Note note;
        note.startTime = start;
        note.endTime = start + 4;
        note.pitch = note.originalPitch = 220.0f;
        snapshot->notes.push_back(note);
        for (int i = start * framesPerSecond; i < (start + 4) * framesPerSecond; ++i) {
            f0[static_cast<std::size_t>(i)] = 440.0f;
            energy[static_cast<std::size_t>(i)] = 0.75f;
        }
        for (int i = start * rate; i < (start + 4) * rate; ++i)
            audio->setSample(0, i, i % 16 < 8 ? 0.85f : -0.85f);
    }
    // F0 缩放回归素材：TimeGrid 在 [20,20.5)s 压缩 0.3×、[20.5,21.5)s 展宽 1.5×。
    // 压缩段帧距 < 1px（同列相邻帧），内含一帧陡升 300→900、同列折返峰 1200、
    // 一帧陡降 →300；展宽段帧距约 3.3px，含宽列陡升/陡降与单帧有声断点；
    // 两个修正段之间留间隙，其一覆盖无声区。其余帧无声，段远离生产窗口边界。
    for (int i = 2000; i < 2020; ++i) f0[static_cast<std::size_t>(i)] = 300.0f;
    for (int i = 2020; i < 2025; ++i) f0[static_cast<std::size_t>(i)] = 900.0f;
    f0[static_cast<std::size_t>(2025)] = 1200.0f;
    for (int i = 2026; i < 2050; ++i) f0[static_cast<std::size_t>(i)] = 300.0f;
    for (int i = 2100; i < 2120; ++i) f0[static_cast<std::size_t>(i)] = 400.0f;
    for (int i = 2120; i < 2125; ++i) f0[static_cast<std::size_t>(i)] = 1000.0f;
    for (int i = 2125; i < 2130; ++i) f0[static_cast<std::size_t>(i)] = 400.0f;
    f0[static_cast<std::size_t>(2131)] = 1400.0f;
    // 压力段能量斜坡：全视口能量 min（帧 2000，压力段 A 起点）与 max（帧 2100，
    // 压力段 B 起点）都落在两条带列之外，条带局部化着色参考可被全绘 vs 条带
    // 逐像素比较检出。两压力段内部线性渐变，单帧断点取中值。
    for (int i = 2000; i <= 2049; ++i)
        energy[static_cast<std::size_t>(i)] = 0.05f + 0.40f * static_cast<float>(i - 2000) / 49.0f;
    for (int i = 2100; i <= 2131; ++i)
        energy[static_cast<std::size_t>(i)] = 0.95f - 0.45f * static_cast<float>(i - 2100) / 31.0f;
    std::vector<PitchCorrectionSegment> corrections;
    corrections.emplace_back(2005, 2030, std::vector<float>(25, 500.0f));
    corrections.emplace_back(2075, 2090, std::vector<float>(15, 700.0f));
    snapshot->audioBuffer = std::move(audio);
    snapshot->audioSampleRate = rate;
    snapshot->pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(f0), std::move(energy), std::move(corrections), hop, static_cast<double>(rate));
    snapshot->timeGrid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 20.0, 20.0, HandleKind::UserAdded},
        {3, 20.5, 20.15, HandleKind::UserAdded},
        {4, 21.5, 21.65, HandleKind::UserAdded},
        {5, 48.0, 48.0, HandleKind::ClipEnd},
    });
    snapshot->originalF0State = OriginalF0State::Ready;
    snapshot->noteTopologyInitialized = true;
    return snapshot;
}

bool verifyZoom(const std::shared_ptr<const EditableContentSnapshot>& snapshot,
                AudioEditingScheme::Scheme scheme, float scale)
{
    const bool notesPrimary = scheme == AudioEditingScheme::Scheme::NotesPrimary;
    const char* name = notesPrimary ? "OpenDyne" : "OpenTune";
    const auto check = [=](bool ok, const char* message) {
        if (!ok)
            std::fprintf(stderr, "%s scale %.2f: %s\n", name, scale, message);
        return ok;
    };

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent live(playhead, undo, {}, false);
    PianoRollComponent reference(playhead, undo, {}, false);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    for (auto* roll : {&live, &reference}) {
        roll->setSize(1000, 600);
        roll->setAudioEditingScheme(scheme);
        roll->setShowWaveform(true);
        roll->setShowPianoKeyboard(!notesPrimary);
        roll->setReadContentSnapshot([=](ContentKey requested) { return requested == key ? snapshot : nullptr; });
        roll->setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                            snapshot->audioSampleRate, placement);
        auto& cache = roll->getWaveformMipmapCache();
        while (!cache.isComplete())
            cache.buildIncremental(100.0);
    }

    auto initial = live.viewportState();
    initial.camera.visibleStartSeconds = 15.0;
    initial.camera.pixelsPerSecond = 300.0;
    initial.pixelsPerSemitone = 18.0f;
    initial.verticalScrollOffset = 520.0f;
    live.restoreViewportState(initial);
    Probe::capture(live, scale);
    if (!check(!Probe::markersVisible(live, *snapshot, scale, notesPrimary), "far markers should start offscreen"))
        return false;

    const int x = live.timelinePolicyViewportWidth() / 2;
    constexpr double factors[]{0.8, 0.8, 0.8, 0.8, 0.8, 0.8, 0.8, 1.25, 0.65, 0.65, 0.65, 0.65,
                               1.35, 1.35, 1.35, 1.35, 1.35, 1.35, 1.35, 1.35, 1.35, 1.35};
    bool sawGlobal = false;
    juce::Image last;
    for (double factor : factors) {
        const auto before = live.timelineCamera();
        Probe::zoom(live, x, factor);
        const auto after = live.timelineCamera();
        if (after.visibleStartSeconds > 0.0) {
            const double startAnchor = before.visibleStartSeconds + x / before.pixelsPerSecond;
            const double endAnchor = after.visibleStartSeconds + x / after.pixelsPerSecond;
            if (!check(std::abs(startAnchor - endAnchor) < 1.0e-9, "zoom anchor drifted"))
                return false;
        }
        last = Probe::capture(live, scale);
        reference.restoreViewportState(live.viewportState());
        if (!check(samePixels(last, Probe::capture(reference, scale)), "gesture frame differs from fresh current camera"))
            return false;

        if (after.visibleStartSeconds == 0.0 && x * 2 / after.pixelsPerSecond > placement.timelineEndSeconds()) {
            sawGlobal = true;
            if (!check(Probe::markersVisible(live, *snapshot, scale, notesPrimary), "newly exposed waveform, F0 or note is missing"))
                return false;
        }
    }

    Probe::endGesture(live);
    const int staticRasters = Probe::staticRasters(live);
    const int contentRasters = Probe::contentRasters(live);
    const auto settled = Probe::capture(live, scale);
    return check(sawGlobal, "zoom trajectory never exposed the entire clip")
        && check(samePixels(last, settled), "first settled frame differs from the last gesture frame")
        && check(Probe::staticRasters(live) == staticRasters && Probe::contentRasters(live) == contentRasters,
                 "ending a presented gesture rebuilt retained surfaces");
}

// ── F0 中心线几何期望（独立前向投影：帧 → source 时间 → 时间轴 → 屏幕 X；频率 → 纵向 Y） ──

struct PathElement
{
    juce::Path::Iterator::PathElementType type;
    float x1 = 0.0f, y1 = 0.0f;
};

std::vector<PathElement> pathElements(const juce::Path& path)
{
    std::vector<PathElement> elements;
    juce::Path::Iterator it(path);
    while (it.next())
        elements.push_back({it.elementType, it.x1, it.y1});
    return elements;
}

// 生产路径形状规格（appendLinearF0Path，逐帧折线）：多点段 = 起点 + 逐点 lineTo；
// 单点段 = ±0.01px 短横线（生产 ptPath）。X 为连续投影（double→float 一次落定）。
std::vector<PathElement> expectedCenterline(const std::vector<juce::Point<float>>& points)
{
    juce::Path path;
    if (points.size() == 1) {
        path.startNewSubPath(points.front().x - 0.01f, points.front().y);
        path.lineTo(points.front().x + 0.01f, points.front().y);
    } else {
        path.startNewSubPath(points.front().x, points.front().y);
        for (std::size_t i = 1; i < points.size(); ++i)
            path.lineTo(points[i].x, points[i].y);
    }
    return pathElements(path);
}

struct F0FixtureModel
{
    const std::vector<float>& original;
    const std::vector<PitchCorrectionSegment>& corrections;

    float originalAt(int frame) const { return original[static_cast<std::size_t>(frame)]; }
    float correctedAt(int frame) const
    {
        for (const auto& segment : corrections)
            if (frame >= segment.startFrame && frame < segment.endFrame)
                return segment.f0Data[static_cast<std::size_t>(frame - segment.startFrame)];
        return 0.0f;
    }
    float effectiveAt(int frame) const
    {
        // 与生产 forEachEffectiveF0Span 同口径：修正段覆盖即取修正值，不看数值正负。
        for (const auto& segment : corrections)
            if (frame >= segment.startFrame && frame < segment.endFrame)
                return segment.f0Data[static_cast<std::size_t>(frame - segment.startFrame)];
        return originalAt(frame);
    }
};

using FreqAt = float (F0FixtureModel::*)(int) const;

// 素材自有扫描域：覆盖全部压力段，其余帧无声；压力段不贴生产可见窗口边界。
std::vector<std::pair<int, int>> voicedRuns(const F0FixtureModel& model, FreqAt freqAt)
{
    constexpr int scanFirst = 1900;
    constexpr int scanLast = 2200;
    std::vector<std::pair<int, int>> runs;
    int first = -1;
    for (int frame = scanFirst; frame < scanLast; ++frame) {
        const float hz = (model.*freqAt)(frame);
        const bool voiced = hz >= 20.0f && hz <= 2000.0f;   // 与生产 buildF0VisualSegments 同判据
        if (voiced && first < 0)
            first = frame;
        if (!voiced && first >= 0) {
            runs.push_back({first, frame - 1});
            first = -1;
        }
    }
    if (first >= 0)
        runs.push_back({first, scanLast - 1});
    return runs;
}

struct SegmentExpectation
{
    std::vector<juce::Point<float>> points;
    std::vector<PathElement> elements;
};

std::vector<SegmentExpectation> expectedSegments(const F0FixtureModel& model, FreqAt freqAt,
                                                 const F0Timeline& timeline,
                                                 const PianoRollTimeMap& map, const ViewMapper& mapper)
{
    std::vector<SegmentExpectation> segments;
    for (const auto& [firstFrame, lastFrame] : voicedRuns(model, freqAt)) {
        std::vector<juce::Point<float>> points;
        for (int frame = firstFrame; frame <= lastFrame; ++frame)
            points.push_back({static_cast<float>(map.sourceToXExact(timeline.timeAtFrame(frame))),
                              mapper.freqToY((model.*freqAt)(frame))});
        segments.push_back({points, expectedCenterline(points)});
    }
    return segments;
}

std::vector<std::vector<PathElement>> recordedSegments(PianoRollComponent& roll,
                                                       const PianoRollRenderer::ContentRenderItems& items)
{
    const auto strokes = Probe::captureF0Strokes(roll, items);
    std::vector<juce::Path> unique;
    for (const auto& stroke : strokes)
        if (unique.empty() || !(unique.back() == stroke))
            unique.push_back(stroke);   // 同段多遍描边（辉光/内辉光/主线）共用同一 Path
    std::vector<std::vector<PathElement>> segments;
    for (const auto& path : unique)
        segments.push_back(pathElements(path));
    return segments;
}

bool centerlineMatches(const std::vector<std::vector<PathElement>>& recorded,
                       const std::vector<std::vector<PathElement>>& expected)
{
    if (recorded.size() != expected.size()) {
        std::fprintf(stderr, "centerline segment count %zu != expected %zu\n",
                     recorded.size(), expected.size());
        return false;
    }
    constexpr float tolerance = 1.0e-4f;
    for (std::size_t segment = 0; segment < expected.size(); ++segment) {
        const auto& got = recorded[segment];
        const auto& want = expected[segment];
        if (got.size() != want.size()) {
            std::fprintf(stderr, "centerline segment %zu element count %zu != %zu\n",
                         segment, got.size(), want.size());
            return false;
        }
        for (std::size_t i = 0; i < want.size(); ++i) {
            if (got[i].type != want[i].type
                || std::abs(got[i].x1 - want[i].x1) > tolerance
                || std::abs(got[i].y1 - want[i].y1) > tolerance) {
                std::fprintf(stderr, "centerline segment %zu element %zu differs\n", segment, i);
                return false;
            }
        }
    }
    return true;
}

// 跨 camera 一致：纵向逐点相等（纵向尺寸不变），横向按 1.25× 精确缩放。
// X 容差 1e-3 覆盖连续投影 double→float 及加法结合次序的舍入噪声（≈几个 float ulp）。
bool crossCameraConsistent(const std::vector<std::vector<PathElement>>& base,
                           const std::vector<std::vector<PathElement>>& zoomed,
                           double ratio, int contentStartX)
{
    if (base.size() != zoomed.size()) {
        std::fprintf(stderr, "cross camera segment count %zu != %zu\n", base.size(), zoomed.size());
        return false;
    }
    constexpr float yTolerance = 1.0e-4f;
    constexpr double xTolerance = 1.0e-3;
    for (std::size_t segment = 0; segment < base.size(); ++segment) {
        if (base[segment].size() != zoomed[segment].size()) {
            std::fprintf(stderr, "cross camera segment %zu element count differs\n", segment);
            return false;
        }
        const auto& b = base[segment];
        const auto& z = zoomed[segment];
        // 单帧短横线：生产固定 ±0.01px 半宽不随缩放，比较中心 X 的缩放、Y 相等
        // 与半宽不变；多点段仍逐元素比较。
        if (b.size() == 2
            && std::abs(b[1].x1 - b[0].x1) <= 0.0201f
            && std::abs(b[1].y1 - b[0].y1) <= yTolerance) {
            const float baseMidX = 0.5f * (b[0].x1 + b[1].x1);
            const float zoomMidX = 0.5f * (z[0].x1 + z[1].x1);
            if (std::abs((zoomMidX - contentStartX) - ratio * (baseMidX - contentStartX)) > xTolerance
                || std::abs(z[0].y1 - b[0].y1) > yTolerance
                || std::abs(std::abs(z[1].x1 - z[0].x1) - std::abs(b[1].x1 - b[0].x1)) > yTolerance) {
                std::fprintf(stderr, "cross camera short line segment %zu differs\n", segment);
                return false;
            }
            continue;
        }
        for (std::size_t i = 0; i < b.size(); ++i) {
            if (b[i].type != z[i].type
                || std::abs(z[i].y1 - b[i].y1) > yTolerance
                || std::abs((z[i].x1 - contentStartX) - ratio * (b[i].x1 - contentStartX)) > xTolerance) {
                std::fprintf(stderr, "cross camera segment %zu element %zu differs\n", segment, i);
                return false;
            }
        }
    }
    return true;
}

int inkRowSpan(const juce::Image& layer, int x0, int x1, int y0, int y1)
{
    juce::Image::BitmapData pixels(layer, juce::Image::BitmapData::readOnly);
    int first = -1, last = -1;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            if (pixels.getPixelColour(x, y).getAlpha() != 0) {
                if (first < 0)
                    first = y;
                last = y;
                break;
            }
    return first < 0 ? 0 : last - first + 1;
}

// 跨 camera 几何验收：同一音频、同一 F0 曲线、固定纵向，横向 1× 与 1.25×。
bool verifyF0ZoomGeometry(const std::shared_ptr<const EditableContentSnapshot>& snapshot,
                          AudioEditingScheme::Scheme scheme)
{
    const bool notesPrimary = scheme == AudioEditingScheme::Scheme::NotesPrimary;
    const char* name = notesPrimary ? "OpenDyne" : "OpenTune";
    const auto check = [=](bool ok, const char* message) {
        if (!ok)
            std::fprintf(stderr, "%s F0 geometry: %s\n", name, message);
        return ok;
    };

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setAudioEditingScheme(scheme);
    roll.setShowWaveform(false);
    roll.setShowPianoKeyboard(!notesPrimary);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    roll.setReadContentSnapshot([=](ContentKey requested) { return requested == key ? snapshot : nullptr; });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    const auto items = Probe::buildItems(roll);
    if (!check(!items.empty(), "content render item missing"))
        return false;

    const auto& curve = *snapshot->pitchCurve;
    const F0FixtureModel model{curve.getOriginalF0(), curve.getCorrectionSegments()};
    const F0Timeline timeline(curve.getHopSize(), curve.getSampleRate(), static_cast<int>(curve.size()));

    constexpr double basePixelsPerSecond = 220.0;
    constexpr double zoomRatio = 1.25;
    auto setCamera = [&](double pixelsPerSecond) {
        auto state = roll.viewportState();
        state.camera.visibleStartSeconds = 21.5;
        state.camera.pixelsPerSecond = pixelsPerSecond;
        state.pixelsPerSemitone = 18.0f;
        state.verticalScrollOffset = 300.0f;
        roll.restoreViewportState(state);
    };
    auto expectation = [&]() {
        const ViewMapper mapper = Probe::viewMapper(roll);
        const PianoRollTimeMap map(roll.activeContentProjection(), *snapshot->timeGrid, mapper);
        return std::make_tuple(
            expectedSegments(model, &F0FixtureModel::originalAt, timeline, map, mapper),
            expectedSegments(model, &F0FixtureModel::correctedAt, timeline, map, mapper),
            expectedSegments(model, &F0FixtureModel::effectiveAt, timeline, map, mapper));
    };
    auto elementsOf = [](const std::vector<SegmentExpectation>& segments) {
        std::vector<std::vector<PathElement>> out;
        for (const auto& segment : segments)
            out.push_back(segment.elements);
        return out;
    };

    setCamera(basePixelsPerSecond);
    const int contentStartX = Probe::contentStartX(roll);
    const auto [baseOriginal, baseCorrected, baseEffective] = expectation();

    // 素材自检：压缩段同列折返（相邻帧 X 差 < 1px 而纵向跳变最大）、展宽段宽列
    // 陡变、单帧断点、修正段间隙确实成立。
    if (!check(baseOriginal.size() == 3, "fixture should voice three original runs"))
        return false;
    const auto& runA = baseOriginal[0].points;
    int foldIndex = 0;
    float foldRise = 0.0f;
    for (std::size_t i = 1; i < runA.size(); ++i) {
        const float rise = std::abs(runA[i - 1].y - runA[i].y);
        if (std::abs(runA[i - 1].x - runA[i].x) < 1.0f && rise > foldRise) {
            foldIndex = static_cast<int>(i);
            foldRise = rise;
        }
    }
    if (!check(foldIndex > 0 && foldRise > 300.0f,
               "fixture should fold back inside one pixel column"))
        return false;
    bool steepWide = false;
    const auto& runB = baseOriginal[1].points;
    for (std::size_t i = 1; i < runB.size() && !steepWide; ++i)
        steepWide = runB[i].x - runB[i - 1].x >= 2.0f
            && std::abs(runB[i].y - runB[i - 1].y) > 150.0f;
    if (!check(steepWide, "fixture should carry a wide-column steep transition"))
        return false;
    if (!check(baseOriginal[2].points.size() == 1, "fixture should isolate a single voiced frame"))
        return false;
    if (!check(baseCorrected.size() == 2, "fixture should gap two correction spans"))
        return false;

    // 一次生产 drawContent pass 的 F0 描边顺序：原始曲线（OpenDyne 不画）在前，
    // 校正曲线（OpenDyne 即有效 F0）在后，两段中心线各自独立比对。
    const auto expectedStrokes = [&](const auto& original, const auto& corrected, const auto& effective) {
        std::vector<std::vector<PathElement>> expected;
        if (!notesPrimary)
            expected = elementsOf(original);
        const auto correctedExpected = elementsOf(notesPrimary ? effective : corrected);
        expected.insert(expected.end(), correctedExpected.begin(), correctedExpected.end());
        return expected;
    };

    const auto baseRecorded = recordedSegments(roll, items);
    if (!check(centerlineMatches(baseRecorded, expectedStrokes(baseOriginal, baseCorrected, baseEffective)),
               notesPrimary
                   ? "OpenDyne must not stroke a separate original curve"
                   : "original and corrected F0 centerlines diverge from per-frame forward projection"))
        return false;

    setCamera(basePixelsPerSecond * zoomRatio);
    const auto [zoomOriginal, zoomCorrected, zoomEffective] = expectation();
    const auto zoomRecorded = recordedSegments(roll, items);
    if (!check(centerlineMatches(zoomRecorded, expectedStrokes(zoomOriginal, zoomCorrected, zoomEffective)),
               "F0 centerline diverges at 1.25x camera"))
        return false;
    if (!check(crossCameraConsistent(baseRecorded, zoomRecorded, zoomRatio, contentStartX),
               "1.25x camera changed F0 vertical geometry or broke sequence"))
        return false;
    return true;
}

// 全绘 vs 窄条带：经生产 paint 全量栅格与生产条带补绘逐像素一致（含端部与陡变），
// 并用真实离屏遮罩独立断言同列折返着墨与修正段间隙空白。
bool verifyF0StripPixels(const std::shared_ptr<const EditableContentSnapshot>& snapshot,
                         AudioEditingScheme::Scheme scheme, float scale)
{
    const bool notesPrimary = scheme == AudioEditingScheme::Scheme::NotesPrimary;
    const char* name = notesPrimary ? "OpenDyne" : "OpenTune";
    const auto check = [=](bool ok, const char* message) {
        if (!ok)
            std::fprintf(stderr, "%s scale %.2f F0 strip: %s\n", name, scale, message);
        return ok;
    };

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setAudioEditingScheme(scheme);
    roll.setShowWaveform(false);
    roll.setShowPianoKeyboard(!notesPrimary);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    roll.setReadContentSnapshot([=](ContentKey requested) { return requested == key ? snapshot : nullptr; });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    const auto items = Probe::buildItems(roll);
    if (!check(!items.empty(), "content render item missing"))
        return false;

    auto state = roll.viewportState();
    state.camera.visibleStartSeconds = 21.5;
    state.camera.pixelsPerSecond = 220.0;
    state.pixelsPerSemitone = 18.0f;
    state.verticalScrollOffset = 300.0f;
    roll.restoreViewportState(state);

    Probe::capture(roll, scale);
    const auto full = Probe::contentSurfaceCopy(roll);
    const float renderScale = Probe::renderScale(roll);
    const int contentStartX = Probe::contentStartX(roll);
    const int contentTop = Probe::rulerTop(roll);
    const int contentHeight = Probe::contentHeight(roll);

    const auto& curve = *snapshot->pitchCurve;
    const F0FixtureModel model{curve.getOriginalF0(), curve.getCorrectionSegments()};
    const F0Timeline timeline(curve.getHopSize(), curve.getSampleRate(), static_cast<int>(curve.size()));
    const ViewMapper mapper = Probe::viewMapper(roll);
    const PianoRollTimeMap map(roll.activeContentProjection(), *snapshot->timeGrid, mapper);
    const auto originalRuns = expectedSegments(model, &F0FixtureModel::originalAt, timeline, map, mapper);
    const auto correctedRuns = expectedSegments(model, &F0FixtureModel::correctedAt, timeline, map, mapper);

    // 条带 1 从中部切入压缩段（折返峰、陡升、陡降与段末端在带内）；
    // 条带 2 从中部切入展宽段（陡升/陡降与段末端在带内）并覆盖单帧断点。
    const juce::Rectangle<int> strips[] = {
        {contentStartX + 120, contentTop, 32, contentHeight},
        {contentStartX + 360, contentTop, 60, contentHeight},
    };
    if (!check(originalRuns.size() == 3 && correctedRuns.size() == 2
               && originalRuns[0].points.front().x < strips[0].getX()
               && originalRuns[0].points.back().x > strips[0].getX()
               && originalRuns[0].points.back().x < strips[0].getRight()
               && originalRuns[1].points.front().x < strips[1].getX()
               && originalRuns[1].points.back().x > strips[1].getX()
               && originalRuns[1].points.back().x < strips[1].getRight()
               && originalRuns[2].points.front().x >= strips[1].getX()
               && originalRuns[2].points.front().x < strips[1].getRight(),
               "fixture runs no longer overlap the probe strips"))
        return false;

    for (const auto& logical : strips) {
        const auto physical = (logical.toFloat() * renderScale).getSmallestIntegerContainer();
        const auto rasterLogical = (physical.toFloat() / renderScale).getSmallestIntegerContainer();
        Probe::rasterContentStrip(roll, items, rasterLogical, physical);
        if (!check(samePixels(full, Probe::contentSurfaceCopy(roll)),
                   "dirty strip redraw differs from the full raster"))
            return false;
    }

    if (scale == 1.0f) {
        // 修正段间隙（含无声区）必须无墨迹。余量 6px 覆盖最大辉光描边半宽
        // （2.05+1.8=3.85 → 1.93px）加圆帽沿切向外扩与抗锯齿扩散。
        const int gapLeft = static_cast<int>(correctedRuns.back().points.back().x) + 6;
        const int gapRight = static_cast<int>(originalRuns[1].points.front().x) - 6;
        if (!check(gapRight > gapLeft && !Probe::visibleInk(full,
                       {gapLeft, contentTop, gapRight - gapLeft, contentHeight}, 1.0f),
                   "correction gap over silence must stay blank"))
            return false;
        // 原曲线同列折返：峰谷墨迹在同一像素列内贯通。
        if (!notesPrimary) {
            const auto& run = originalRuns[0].points;
            std::size_t foldIndex = 0;
            float foldRise = 0.0f;
            for (std::size_t i = 1; i < run.size(); ++i) {
                const float rise = std::abs(run[i - 1].y - run[i].y);
                if (std::abs(run[i - 1].x - run[i].x) < 1.0f && rise > foldRise) {
                    foldIndex = i;
                    foldRise = rise;
                }
            }
            const int foldLeft = static_cast<int>(
                juce::jmin(run[foldIndex - 1].x, run[foldIndex].x)) - 1;
            const int foldRight = static_cast<int>(
                juce::jmax(run[foldIndex - 1].x, run[foldIndex].x)) + 2;
            if (!check(foldRise > 300.0f
                       && inkRowSpan(full, foldLeft, foldRight, contentTop,
                                     contentTop + contentHeight) > 150,
                       "fold-back peak and valley must ink one column"))
                return false;
        }
    }
    return true;
}

// 置债时序（组件级）：placement 安装后按新投影置债；相机移出内容窗口清债、
// 回到内容内重置债；波形隐藏清债不置债。
bool verifyPreheatDebtTiming(const std::shared_ptr<const EditableContentSnapshot>& snapshot)
{
    auto check = [](bool ok, const char* message) {
        if (!ok)
            std::fprintf(stderr, "preheat debt timing: %s\n", message);
        return ok;
    };

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowWaveform(true);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    int snapshotReadCount = 0;
    roll.setReadContentSnapshot([&](ContentKey requested) {
        ++snapshotReadCount;
        return requested == key ? snapshot : nullptr;
    });

    // 首次冷导入：placement 安装完成后按新投影置债。
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    if (!check(roll.getWaveformMipmapCache().hasPreheatDebt(),
               "preheat debt arms after placement install"))
        return false;

    // 相机移出内容窗口：清残留债后按新窗口置债，窗口为空 → 无欠债。
    auto state = roll.viewportState();
    state.camera.visibleStartSeconds = 500.0;
    roll.restoreViewportState(state);
    if (!check(!roll.getWaveformMipmapCache().hasPreheatDebt(),
               "off-screen camera clears preheat debt"))
        return false;

    // 相机回到内容内：重新置债。
    state.camera.visibleStartSeconds = 3.0;
    roll.restoreViewportState(state);
    if (!check(roll.getWaveformMipmapCache().hasPreheatDebt(),
               "on-screen camera re-arms preheat debt"))
        return false;

    // 波形隐藏（静止相机）：显示事件立即清债且不置债。
    roll.setShowWaveform(false);
    if (!check(!roll.getWaveformMipmapCache().hasPreheatDebt(),
               "waveform hidden clears debt without camera change"))
        return false;

    // 波形重新显示（静止相机）：显示事件立即按当前窗口置债。
    roll.setShowWaveform(true);
    if (!check(roll.getWaveformMipmapCache().hasPreheatDebt(),
               "waveform shown re-arms debt without camera change"))
        return false;

    // 切 OpenDyne（静止相机）：blob 模式无 queryExactPeak 查询，清债不置债。
    roll.setAudioEditingScheme(AudioEditingScheme::Scheme::NotesPrimary);
    if (!check(!roll.getWaveformMipmapCache().hasPreheatDebt(),
               "OpenDyne switch clears debt without camera change"))
        return false;

    // 切回 OpenTune（静止相机）：重新置债，心跳不再消费旧债。
    roll.setAudioEditingScheme(AudioEditingScheme::Scheme::CorrectedF0Primary);
    if (!check(roll.getWaveformMipmapCache().hasPreheatDebt(),
               "OpenTune switch re-arms debt without camera change"))
        return false;

    // 全建后稳态：相机移动立即返回，零快照拷贝、无债。
    while (!roll.getWaveformMipmapCache().isComplete())
        roll.getWaveformMipmapCache().buildIncremental(8.0);
    snapshotReadCount = 0;
    state.camera.visibleStartSeconds = 5.0;
    roll.restoreViewportState(state);
    if (!check(snapshotReadCount == 0,
               "steady-state camera move reads no snapshots"))
        return false;
    if (!check(!roll.getWaveformMipmapCache().hasPreheatDebt(),
               "steady-state camera move leaves no debt"))
        return false;

    // WaveformQuery 探针按 pass 结算：条带 pass 的查询耗时随 pass 丢弃，
    // 连续平移后的首次缩放不把平移成本记进缩放帧。
    Probe::ensureSurfaces(roll);
    Probe::rasterWaveformFull(roll, Probe::buildItems(roll));
    if (!check(Probe::waveformQueryCount(roll) == 1,
               "full raster settles the waveform query probe"))
        return false;
    Probe::resetWaveformQueryProbe(roll);
    const auto stripLogical = roll.getTimelineViewportBounds().removeFromTop(100);
    const auto stripPhysical = (stripLogical.toFloat() * Probe::renderScale(roll))
        .getSmallestIntegerContainer();
    Probe::rasterWaveformStrip(roll, Probe::buildItems(roll), stripLogical, stripPhysical);
    if (!check(Probe::waveformQueryCount(roll) == 0,
               "strip pass neither records nor folds waveform query cost"))
        return false;
    Probe::rasterWaveformFull(roll, Probe::buildItems(roll));
    if (!check(Probe::waveformQueryCount(roll) == 1,
               "next full raster records exactly its own pass"))
        return false;

    // 条带后接空 items 全绘：无查询消费，pass 记录为零成本（防漏计时回归）。
    Probe::resetWaveformQueryProbe(roll);
    Probe::rasterWaveformFull(roll, {});
    if (!check(Probe::waveformQueryCount(roll) == 1
                   && Probe::waveformQueryTotalMs(roll) == 0.0,
               "empty full raster records a zero-cost pass"))
        return false;
    return true;
}

// 预热计划与渲染器像素端点一致（planWaveformPreheat，两个独立反例）：
// (a) 小数 placement 起点经取整列投影，预热窗口从渲染器首列查询端点开始；
// (b) 每列 127.5 样本时首列实际查询 [0,128) 消费 128，层级按列实际消费取值。
bool verifyWaveformPreheatColumnEndpoints()
{
    const auto identityGrid = TimeGridSnapshot::makeFromHandles(std::vector<TimeHandle>{
        {1, 0.0, 0.0, HandleKind::ClipStart, Confidence::Default},
        {2, 4.0, 4.0, HandleKind::ClipEnd, Confidence::Default}});
    if (!identityGrid)
        return false;

    // 反例 (a)：44.1kHz、100px/s、恒等网格、placement timeline 起点 1.004s +
    // clip-in 1s（时间跨度 3s，比例 1）。列界与渲染器同源（placement 硬裁，
    // 不外扩）：全绘列 [160, 460)，首列 xToSource(160)=0.996s → 43923（渲染器
    // 等价值，不是 planner 回声）；末列查询端点 xToSource(460)=3.996s → 176224。
    {
        const ContentTimelineProjection projection{1.004, 3.0, 1.0, 3.0};
        const auto plan = planWaveformPreheat(projection, *identityGrid, 44100.0,
                                              0.0, 100.0, 60, 1000);
        if (!plan.valid)
            return false;
        if (plan.startSample != 43923)
            return false;
        if (plan.endSampleExclusive != 176224)
            return false;
    }

    // 反例 (b)：每列 127.5 样本（44.1kHz、pps=44100/127.5）。首列实际查询
    // [0,128) 消费 128 样本，层级覆盖 128（浮点跨度 127.5 只选到 32）。
    {
        const ContentTimelineProjection projection{0.0, 10.0, 0.0, 10.0};
        const double pixelsPerSecond = 44100.0 / 127.5;
        const auto plan = planWaveformPreheat(projection, *identityGrid, 44100.0,
                                              0.0, pixelsPerSecond, 0, 1000);
        if (!plan.valid || plan.startSample != 0)
            return false;
        if (plan.levelCount < 2)
            return false;
        if (plan.endSampleExclusive != 127500)
            return false;
    }
    return true;
}

// UI-05：能量渐变与轮廓共用唯一 x→source 映射（PianoRollTimeMap::xToSource）。
// 非均匀 TimeGrid 下新映射与旧线性反推不同；均匀网格下二者结果一致。
// UI-05 旧实现（按像素列在音符两端线性反推源时间，再取 F0 帧）原样保留作 oracle。
int legacyLinearEnergyFrameAtX(const PianoRollTimeMap& map, const F0Timeline& timeline, int x,
                               double start, double end, int x1, int x2)
{
    juce::ignoreUnused(map);
    const float srcTime = static_cast<float>(start + (end - start)
        * (static_cast<float>(x - x1) / static_cast<float>(x2 - x1)));
    return timeline.frameAtOrBefore(srcTime);
}

bool verifyEnergyFrameMapping()
{
    const F0Timeline timeline(160, 16000, 800);  // 100 帧/秒，[0,8)s
    const ContentTimelineProjection projection{0.0, 8.0, 0.0, 8.0};
    ViewMapper coords;
    coords.visibleStartSeconds = 0.0;
    coords.pixelsPerSecond = 97.0;
    coords.contentStartX = 0;
    const double start = 1.0;
    const double end = 4.0;

    const auto checkGrid = [&](const TimeGridSnapshot& grid, bool expectSameAsLinear) {
        const PianoRollTimeMap map(projection, grid, coords);
        const int x1 = map.sourceToX(start);
        const int x2 = map.sourceToX(end);
        bool sawLinearDifference = false;
        // 逐列对拍：旧线性参考实现与轮廓同映射两者都逐列检查，不只判“出现过差异”。
        for (int x = x1; x < x2; ++x) {
            const int frame = energyFrameAtX(map, timeline, x);
            const int legacyFrame = legacyLinearEnergyFrameAtX(map, timeline, x, start, end, x1, x2);
            if (frame != legacyFrame)
                sawLinearDifference = true;
            if (expectSameAsLinear && frame != legacyFrame)
                return false;
            // 与音符轮廓同映射：轮廓第 f 帧画在 sourceToXExact(timeAtFrame(f))，
            // 能量渐变在该列取的帧必须是覆盖这一列的轮廓帧跨距。
            if (frame < 0)
                return false;
            const double frameX = map.sourceToXExact(timeline.timeAtFrame(frame));
            const double nextFrameX = map.sourceToXExact(timeline.timeAtFrame(frame + 1));
            if (x < frameX - 1e-6 || x >= nextFrameX + 1e-6)
                return false;
        }
        return expectSameAsLinear ? !sawLinearDifference : sawLinearDifference;
    };

    const auto identity = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 8.0, 8.0, HandleKind::ClipEnd},
    });
    const auto nonUniform = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 4.0, 2.5, HandleKind::UserAdded},
        {3, 8.0, 8.0, HandleKind::ClipEnd},
    });
    return identity && nonUniform
        && checkGrid(*identity, true)
        && checkGrid(*nonUniform, false);
}

// UI-03：2000 音符 + NoteIndex 快照，唯一命中查询在重叠/零时长/边界时间上
// 与暴力扫描逐值相等（存储索引集合相等）。
std::shared_ptr<EditableContentSnapshot> makeDenseSnapshot()
{
    constexpr int kNoteCount = 2000;
    auto snapshot = std::make_shared<EditableContentSnapshot>();
    snapshot->notes.reserve(kNoteCount);
    for (int i = 0; i < kNoteCount; ++i) {
        Note note;
        note.startTime = 0.01 * static_cast<double>(i);
        note.endTime = note.startTime + ((i % 7 == 0) ? 0.0 : 0.035);  // 含零时长
        note.pitch = note.originalPitch = 220.0f;
        snapshot->notes.push_back(note);
    }
    snapshot->noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(snapshot->notes));
    // 恒等 TimeGrid（覆盖全部音符），placement 用 0..21s 恒等投影：timeline == source。
    snapshot->timeGrid = TimeGridSnapshot::makeIdentity(21.0);
    snapshot->audioBuffer = std::make_shared<juce::AudioBuffer<float>>(1, 44100);
    snapshot->audioSampleRate = 44100.0;
    snapshot->noteTopologyInitialized = true;
    return snapshot;
}

bool verifyPlayheadHitIndex()
{
    const auto snapshot = makeDenseSnapshot();
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(800, 400);
    const ContentKey key{DomainKind::StandaloneClip, 7};
    constexpr ContentTimelineProjection placement{0.0, 21.0, 0.0, 21.0};
    roll.setReadContentSnapshot([key, snapshot](ContentKey requested) {
        return requested == key ? snapshot : nullptr;
    });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);

    const auto item = Probe::buildItem(roll, key);
    if (!item || item->displayNotes == nullptr) {
        std::fprintf(stderr, "dense snapshot render item missing notes\n");
        return false;
    }
    if (!Probe::itemIndex(roll, *item)) {
        std::fprintf(stderr, "dense snapshot render item missing the note index\n");
        return false;
    }
    const auto& notes = *item->displayNotes;
    const auto brute = [&notes](double t) {
        std::vector<int> out;
        for (int i = 0; i < static_cast<int>(notes.size()); ++i) {
            const auto& note = notes[static_cast<std::size_t>(i)];
            if (t >= note.startTime && t < note.endTime)
                out.push_back(i);
        }
        std::sort(out.begin(), out.end());
        return out;
    };

    const std::vector<double> probeTimes{
        -1.0, 0.0, 0.005, 0.01, 0.0125, 0.02, 0.035, 0.0350001, 0.05,
        9.99, 10.0, 10.0005, 10.49, 10.5, 19.99, 20.5,
    };
    for (const double t : probeTimes) {
        const auto hits = Probe::hitStorageIndices(roll, *item, t, true);
        if (hits != brute(t)) {
            std::fprintf(stderr, "index hit mismatch at t=%.6f (hits %zu)\n", t, hits.size());
            return false;
        }
    }
    return true;
}

// UI-06：音符层与波形层各自失效；音符层失效（EQ 提交路径）后 paint 不重栅波形层。
bool verifyLayeredDirty()
{
    const auto snapshot = makeSnapshot();
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowWaveform(true);
    roll.setShowPianoKeyboard(true);
    const ContentKey key{DomainKind::StandaloneClip, 8};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    roll.setReadContentSnapshot([key, snapshot](ContentKey requested) {
        return requested == key ? snapshot : nullptr;
    });
    const bool initialProjectionChanged =
        roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                           snapshot->audioSampleRate, placement);
    if (!initialProjectionChanged) {
        std::fprintf(stderr, "initial content install must report the projection change\n");
        return false;
    }
    // 无变化调用：返回 false 且不改动已有脏位（真值不变不产生新工作）。
    if (roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                           snapshot->audioSampleRate, placement)) {
        std::fprintf(stderr, "no-op content update must return false\n");
        return false;
    }
    if (!Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "no-op content update must keep the pending layer dirty flags\n");
        return false;
    }
    auto& cache = roll.getWaveformMipmapCache();
    while (!cache.isComplete())
        cache.buildIncremental(100.0);

    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint must clear both layer dirty flags\n");
        return false;
    }

    // 音符层失效（EQ 提交与其它音符/音高编辑的唯一入口）→ 波形层保持干净。
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBefore = Probe::contentRasters(roll);
    Probe::invalidateNotes(roll);
    if (!Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "note-layer invalidation must not dirty the waveform layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) <= contentRastersBefore
        || Probe::waveformQueryCount(roll) != 0 || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "note-layer invalidate rasterized the waveform layer\n");
        return false;
    }

    // 波形层失效不强制音符层重栅。
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersAfterNotes = Probe::contentRasters(roll);
    Probe::invalidateWaveform(roll);
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform-layer invalidation must not dirty the note layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) != contentRastersAfterNotes
        || Probe::waveformQueryCount(roll) != 1 || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform-layer invalidate rasterized the note layer or missed the waveform\n");
        return false;
    }

    // 曲线-only 真实生产入口：同 key/buffer/sampleRate/projection、新曲线快照 → 只脏音符层。
    const auto& oldCurve = *snapshot->pitchCurve;
    const auto nextCurve = std::make_shared<const PitchCurveSnapshot>(
        oldCurve.getOriginalF0Ref(), oldCurve.getOriginalEnergyRef(), oldCurve.getCorrectionSegments(),
        oldCurve.getHopSize(), oldCurve.getSampleRate(), oldCurve.getRenderGeneration() + 1,
        oldCurve.getErasedRanges(), oldCurve.getOriginSeconds());
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeCurve = Probe::contentRasters(roll);
    if (roll.setEditedContentAndProjection(key, nextCurve, snapshot->audioBuffer,
                                           snapshot->audioSampleRate, placement)) {
        std::fprintf(stderr, "curve-only content update must not report a projection change\n");
        return false;
    }
    if (!Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "curve-only content update must dirty only the note layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) <= contentRastersBeforeCurve
        || Probe::waveformQueryCount(roll) != 0 || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "curve-only content update rasterized the waveform layer or skipped notes\n");
        return false;
    }

    // 投影-only：两层 X 映射都变，两层都置脏并重绘，返回值 true。
    const ContentTimelineProjection shiftedPlacement{2.5, 48.0, 0.0, 48.0};
    if (!roll.setEditedContentAndProjection(key, nextCurve, snapshot->audioBuffer,
                                            snapshot->audioSampleRate, shiftedPlacement)) {
        std::fprintf(stderr, "projection-only update must report the projection change\n");
        return false;
    }
    if (!Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "projection-only update must dirty both layers\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint after projection-only update must clear both layer dirty flags\n");
        return false;
    }

    // 仅 buffer 变化：返回 false，只脏波形层，音符层不重栅。
    const auto nextBuffer = std::make_shared<const juce::AudioBuffer<float>>(*snapshot->audioBuffer);
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeBuffer = Probe::contentRasters(roll);
    if (roll.setEditedContentAndProjection(key, nextCurve, nextBuffer,
                                           snapshot->audioSampleRate, shiftedPlacement)) {
        std::fprintf(stderr, "buffer-only update must not report a projection change\n");
        return false;
    }
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "buffer-only update must dirty only the waveform layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) != contentRastersBeforeBuffer
        || Probe::waveformQueryCount(roll) != 1 || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "buffer-only update rasterized the note layer or missed the waveform\n");
        return false;
    }

    // 内容切换（同投影、同曲线、同 buffer）：返回 false，两层都脏，paint 后齐清。
    const ContentKey otherKey{DomainKind::StandaloneClip, 9};
    roll.setReadContentSnapshot([key, otherKey, snapshot](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return (requested == key || requested == otherKey) ? snapshot : nullptr;
    });
    if (roll.setEditedContentAndProjection(otherKey, nextCurve, nextBuffer,
                                           snapshot->audioSampleRate, shiftedPlacement)) {
        std::fprintf(stderr, "content switch with same projection must not report a projection change\n");
        return false;
    }
    if (!Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "content switch must dirty both layers\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint after content switch must clear both layer dirty flags\n");
        return false;
    }
    return true;
}

// UI-06：真实 EQ 提交入口（applyEqSettingsToSelection → processor 提交 → installCommittedNotes
// → requestNotesRedraw 唯一音符层入口）只置音符层脏位，paint 不重栅波形层。
bool verifyEqCommitLayer()
{
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr) {
        std::fprintf(stderr, "processor has no standalone content repository\n");
        return false;
    }
    const auto key = repository->createClip();
    auto* content = repository->findClip(key);
    if (!key.isValid() || content == nullptr) {
        std::fprintf(stderr, "failed to create clip content fixture\n");
        return false;
    }
    constexpr double sampleRate = 1000.0;
    constexpr int hopSize = 256;
    constexpr int frameCount = 100;
    ContentState state;
    state.sampleRate = sampleRate;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, frameCount * hopSize);
    audio->clear();
    state.audioBuffer = std::move(audio);
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(sampleRate);
    curve->setHopSize(hopSize);
    curve->setOriginalF0(std::vector<float>(frameCount, 220.0f));
    state.analysis.originalF0State = OriginalF0State::Ready;
    state.analysis.pitchCurve = std::move(curve);
    Note note;
    note.startTime = 0.0;
    note.endTime = 1.0;
    note.pitch = 220.0f;
    note.originalPitch = 220.0f;
    state.notes = {note};
    state.noteTopologyInitialized = true;
    state.notesRevision = 1;
    content->initializeContent(std::move(state));

    const auto snapshot = processor.getContentSnapshot(key);
    if (snapshot == nullptr || snapshot->noteIndex == nullptr) {
        std::fprintf(stderr, "published snapshot must carry the note index\n");
        return false;
    }

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowWaveform(true);
    roll.setShowPianoKeyboard(true);
    roll.setProcessor(&processor);
    roll.setReadContentSnapshot([&processor, key](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? processor.getContentSnapshot(key) : nullptr;
    });
    constexpr ContentTimelineProjection placement{0.0, 48.0, 0.0, 48.0};
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    auto& cache = roll.getWaveformMipmapCache();
    while (!cache.isComplete())
        cache.buildIncremental(100.0);
    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint must clear both layer dirty flags before EQ\n");
        return false;
    }

    Probe::primeEqTargets(roll, {0}, snapshot->notesRevision);
    EqSettings settings;
    settings.filters[1].gainDb = 6.0f;

    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBefore = Probe::contentRasters(roll);
    Probe::applyEqSettings(roll, settings);
    if (!Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "real EQ commit must dirty only the note layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) <= contentRastersBefore
        || Probe::waveformQueryCount(roll) != 0 || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "real EQ commit rasterized the waveform layer or skipped notes\n");
        return false;
    }
    return true;
}

// UI-06：commitCameraDelta 分层判定——只有音符层脏/只有波形层脏/静态层同帧，
// 平移与同相机路径都不得把两层互相牵连成全量重栅。
bool verifyCameraDeltaLayering()
{
    const auto snapshot = makeDenseSnapshot();
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowWaveform(true);
    roll.setShowPianoKeyboard(true);
    const ContentKey key{DomainKind::StandaloneClip, 8};
    constexpr ContentTimelineProjection placement{0.0, 21.0, 0.0, 21.0};
    roll.setReadContentSnapshot([key, snapshot](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? snapshot : nullptr;
    });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    auto& cache = roll.getWaveformMipmapCache();
    while (!cache.isComplete())
        cache.buildIncremental(100.0);
    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint must clear both layer dirty flags before pan tests\n");
        return false;
    }

    // (a) 静态层 + 波形层同帧脏、无相机变化：音符层不脏、不重栅。
    const int contentRastersBeforeStatic = Probe::contentRasters(roll);
    roll.setShowWaveform(false);
    roll.setBackgroundBrightness(0.9f);
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform/static setters must dirty only their own layers\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) != contentRastersBeforeStatic
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "static+waveform dirty with an unchanged camera must not rasterize notes\n");
        return false;
    }
    roll.setShowWaveform(true);
    while (!cache.isComplete())
        cache.buildIncremental(100.0);
    Probe::capture(roll, 1.0f);

    // (b) 全部干净的小步水平平移：音符层与波形层都不置全量脏位，只排入条带栅格。
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforePan = Probe::contentRasters(roll);
    const int staticRastersBeforePan = Probe::staticRasters(roll);
    const double startBeforePan = roll.viewportState().camera.visibleStartSeconds;
    Probe::scrollHorizontally(roll, -40.0);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "clean horizontal pan must not mark either layer fully dirty\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    const auto pannedView = Probe::surfaceView(roll);
    if (pannedView.camera.visibleStartSeconds == startBeforePan
        || pannedView.camera.visibleStartSeconds != roll.viewportState().camera.visibleStartSeconds
        || Probe::contentRasters(roll) <= contentRastersBeforePan
        || Probe::staticRasters(roll) <= staticRastersBeforePan
        || Probe::waveformQueryCount(roll) != 0
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr,
                     "clean horizontal pan mismatch: start %.6f -> %.6f (view %.6f), contentRasters %d->%d, "
                     "staticRasters %d->%d, wfQuery %d, dirty %d/%d\n",
                     startBeforePan, pannedView.camera.visibleStartSeconds,
                     roll.viewportState().camera.visibleStartSeconds,
                     contentRastersBeforePan, Probe::contentRasters(roll),
                     staticRastersBeforePan, Probe::staticRasters(roll), Probe::waveformQueryCount(roll),
                     Probe::notesDirty(roll) ? 1 : 0, Probe::waveformDirty(roll) ? 1 : 0);
        return false;
    }

    // (c) 只有波形层脏 + 平移：音符层仍走条带（不置全量脏位），波形走全量查询。
    Probe::invalidateWaveform(roll);
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeWavePan = Probe::contentRasters(roll);
    const double startBeforeWavePan = roll.viewportState().camera.visibleStartSeconds;
    Probe::scrollHorizontally(roll, -40.0);
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform-only dirty pan must keep the note layer out of full raster\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    const auto wavePannedView = Probe::surfaceView(roll);
    if (wavePannedView.camera.visibleStartSeconds == startBeforeWavePan
        || wavePannedView.camera.visibleStartSeconds != roll.viewportState().camera.visibleStartSeconds
        || Probe::contentRasters(roll) <= contentRastersBeforeWavePan
        || Probe::waveformQueryCount(roll) != 1
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr,
                     "waveform-only dirty pan mismatch: start %.6f -> %.6f (view %.6f), contentRasters %d->%d, "
                     "wfQuery %d, dirty %d/%d\n",
                     startBeforeWavePan, wavePannedView.camera.visibleStartSeconds,
                     roll.viewportState().camera.visibleStartSeconds,
                     contentRastersBeforeWavePan, Probe::contentRasters(roll), Probe::waveformQueryCount(roll),
                     Probe::notesDirty(roll) ? 1 : 0, Probe::waveformDirty(roll) ? 1 : 0);
        return false;
    }

    // (d) 只有音符层脏 + 平移：音符层全量重建，波形层仍走条带（不触发全量查询）。
    Probe::invalidateNotes(roll);
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeNotePan = Probe::contentRasters(roll);
    Probe::scrollHorizontally(roll, -40.0);
    if (!Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "note-only dirty pan must keep the waveform out of full raster\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) <= contentRastersBeforeNotePan
        || Probe::waveformQueryCount(roll) != 0
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "note-only dirty pan must keep the waveform on the strip path\n");
        return false;
    }

    // (e) 仅波形层脏 + 静态层同帧脏 + 亚像素相机变化：不得全量提交重栅音符层，
    // 亚像素残差保留在相机与表面之间等待累积。
    Probe::invalidateWaveform(roll);
    roll.setBackgroundBrightness(0.8f);
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform/static setters must dirty only their own layers before subpixel pan\n");
        return false;
    }
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeSubpixel = Probe::contentRasters(roll);
    const double startBeforeSubpixel = roll.viewportState().camera.visibleStartSeconds;
    Probe::scrollHorizontally(roll, -0.25);
    Probe::capture(roll, 1.0f);
    const auto subpixelView = Probe::surfaceView(roll);
    if (Probe::contentRasters(roll) != contentRastersBeforeSubpixel
        || Probe::waveformQueryCount(roll) != 1
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)
        || subpixelView.camera.visibleStartSeconds != startBeforeSubpixel
        || roll.viewportState().camera.visibleStartSeconds == startBeforeSubpixel) {
        std::fprintf(stderr,
                     "waveform/static dirty + subpixel camera change must not rebuild the note layer "
                     "(contentRasters %d->%d, wfQuery %d, dirty %d/%d)\n",
                     contentRastersBeforeSubpixel, Probe::contentRasters(roll),
                     Probe::waveformQueryCount(roll), Probe::notesDirty(roll) ? 1 : 0,
                     Probe::waveformDirty(roll) ? 1 : 0);
        return false;
    }
    return true;
}

bool verifyPlayheadHitCacheAndOwnership()
{
    const auto bruteHits = [](const std::vector<Note>& notes, double t) {
        std::vector<int> out;
        for (int i = 0; i < static_cast<int>(notes.size()); ++i) {
            const auto& note = notes[static_cast<std::size_t>(i)];
            if (t >= note.startTime && t < note.endTime)
                out.push_back(i);
        }
        std::sort(out.begin(), out.end());
        return out;
    };

    // 无索引快照：查询路径不得按需建索引（item 的索引就是快照索引，空即空）。
    {
        const auto noIndexSnapshot = makeSnapshot();
        PlayHeadState playhead;
        UndoManager undo;
        PianoRollComponent roll(playhead, undo, {}, false);
        roll.setSize(800, 400);
        const ContentKey key{DomainKind::StandaloneClip, 6};
        roll.setReadContentSnapshot([key, noIndexSnapshot](ContentKey requested)
                                        -> std::shared_ptr<const EditableContentSnapshot> {
            return requested == key ? noIndexSnapshot : nullptr;
        });
        constexpr ContentTimelineProjection placement{0.0, 48.0, 0.0, 48.0};
        roll.setEditedContentAndProjection(key, noIndexSnapshot->pitchCurve, noIndexSnapshot->audioBuffer,
                                           noIndexSnapshot->audioSampleRate, placement);
        const auto item = Probe::buildItem(roll, key);
        if (!item || Probe::itemIndex(roll, *item) != nullptr) {
            std::fprintf(stderr, "snapshot without a note index must not get an on-demand index\n");
            return false;
        }
    }

    auto snapshot = makeDenseSnapshot();
    // 高音区（约 midi 95，2000 Hz）落在默认镜头（pps*25、maxMidi 108）可视音高范围内，
    // 高亮绘制可在帧上观测。
    for (auto& note : snapshot->notes)
        note.pitch = note.originalPitch = 2000.0f;
    const std::vector<Note> committedNotes = snapshot->notes;
    const auto expectedAtPlayhead = bruteHits(committedNotes, 0.05);
    if (expectedAtPlayhead.empty()) {
        std::fprintf(stderr, "dense fixture has no note at 0.05s\n");
        return false;
    }

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(800, 400);
    roll.setShowWaveform(true);
    roll.setShowPianoKeyboard(true);
    const ContentKey key{DomainKind::StandaloneClip, 7};
    constexpr ContentTimelineProjection placement{0.0, 21.0, 0.0, 21.0};
    roll.setReadContentSnapshot([key, snapshot](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? snapshot : nullptr;
    });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    auto item = Probe::buildItem(roll, key);
    if (!item || item->displayNotes == nullptr || !Probe::itemIndex(roll, *item)) {
        std::fprintf(stderr, "dense render item missing notes/index\n");
        return false;
    }

    // paint 只读缓存：缓存为空时既不查询也不绘制命中高亮。
    Probe::setPlayheadForPaint(roll, 0.05, true);
    Probe::resetHitQueryCount(roll);
    const auto frameWithoutHits = Probe::capture(roll, 1.0f);
    if (Probe::hitQueryCount(roll) != 0) {
        std::fprintf(stderr, "paint must not query playhead hit notes\n");
        return false;
    }
    if (!Probe::hitCacheEmpty(roll)) {
        std::fprintf(stderr, "paint must not populate the hit cache\n");
        return false;
    }

    // VBlank 等价写点：唯一查询一次，写入缓存。
    Probe::resetHitQueryCount(roll);
    Probe::refreshHitCache(roll, 0.05, true);
    if (Probe::hitQueryCount(roll) != 1) {
        std::fprintf(stderr, "cache refresh must use exactly one hit query\n");
        return false;
    }
    if (Probe::cachedHitStorageIndices(roll, 0.05, true) != expectedAtPlayhead) {
        std::fprintf(stderr, "cached hit set differs from the brute-force oracle\n");
        return false;
    }

    // paint 读缓存绘制高亮，但仍不查询。
    Probe::resetHitQueryCount(roll);
    const auto frameWithHits = Probe::capture(roll, 1.0f);
    if (Probe::hitQueryCount(roll) != 0) {
        std::fprintf(stderr, "paint with a populated cache must not query\n");
        return false;
    }
    if (samePixels(frameWithoutHits, frameWithHits)) {
        std::fprintf(stderr, "cached playhead hits must draw the highlight overlay\n");
        return false;
    }

    // 所有权：快照/索引的外部引用释放后，缓存仍持有对象且可读；内容切换清缓存并释放。
    item.reset();
    const EditableContentSnapshot* rawSnapshot = snapshot.get();
    std::weak_ptr<const EditableContentSnapshot> weakSnapshot = snapshot;
    std::weak_ptr<const NoteIndex> weakSnapshotIndex = snapshot->noteIndex;
    roll.setReadContentSnapshot([](ContentKey) -> std::shared_ptr<const EditableContentSnapshot> {
        return nullptr;
    });
    snapshot.reset();
    if (weakSnapshot.expired() || weakSnapshotIndex.expired()) {
        std::fprintf(stderr, "hit cache must own the committed snapshot and note index\n");
        return false;
    }
    PianoRollRenderer::ContentRenderItem rawItem;
    rawItem.committedSnapshot = std::shared_ptr<const EditableContentSnapshot>(
        rawSnapshot, [](const EditableContentSnapshot*) {});
    rawItem.displayNotes = &rawSnapshot->notes;
    if (Probe::cachedHitIndices(roll, rawItem, 0.05, true) != expectedAtPlayhead) {
        std::fprintf(stderr, "cached hits unreadable after external snapshot release\n");
        return false;
    }
    roll.setEditedContentAndProjection(ContentKey{}, nullptr, nullptr, 0.0, {});
    if (!Probe::hitCacheEmpty(roll) || !weakSnapshot.expired() || !weakSnapshotIndex.expired()) {
        std::fprintf(stderr, "content switch must clear the hit cache and release its owners\n");
        return false;
    }

    // 键含 notesRevision 与 contentRevision：任一变化都使缓存失配，且失配时不查询。
    auto snapshot2 = makeDenseSnapshot();
    const auto expected2 = bruteHits(snapshot2->notes, 0.05);
    roll.setReadContentSnapshot([key, snapshot2](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? snapshot2 : nullptr;
    });
    roll.setEditedContentAndProjection(key, snapshot2->pitchCurve, snapshot2->audioBuffer,
                                       snapshot2->audioSampleRate, placement);
    Probe::refreshHitCache(roll, 0.05, true);
    if (Probe::cachedHitStorageIndices(roll, 0.05, true) != expected2) {
        std::fprintf(stderr, "fresh cache must match the brute-force oracle\n");
        return false;
    }
    const uint64_t notesRevision = snapshot2->notesRevision;
    const uint64_t contentRevision = snapshot2->contentRevision;
    snapshot2->notesRevision = notesRevision + 1;
    Probe::resetHitQueryCount(roll);
    if (!Probe::cachedHitStorageIndices(roll, 0.05, true).empty() || Probe::hitQueryCount(roll) != 0) {
        std::fprintf(stderr, "notesRevision change must invalidate cached hits without querying\n");
        return false;
    }
    snapshot2->notesRevision = notesRevision;
    snapshot2->contentRevision = contentRevision + 1;
    if (!Probe::cachedHitStorageIndices(roll, 0.05, true).empty()) {
        std::fprintf(stderr, "contentRevision change must invalidate cached hits\n");
        return false;
    }
    snapshot2->contentRevision = contentRevision;
    if (Probe::cachedHitStorageIndices(roll, 0.05, true) != expected2) {
        std::fprintf(stderr, "restored revisions must match the cached hits again\n");
        return false;
    }

    // 草稿路径：键用草稿 notesRevision，缓存独立持有草稿索引；begin/clear 清缓存。
    auto draftSnapshot = makeDenseSnapshot();
    // 高音区让命中高亮落在默认镜头内，旧损伤 bounds 可观测。
    for (auto& note : draftSnapshot->notes)
        note.pitch = note.originalPitch = 2000.0f;
    const auto expectedDraft = bruteHits(draftSnapshot->notes, 0.05);
    roll.setReadContentSnapshot([key, draftSnapshot](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? draftSnapshot : nullptr;
    });
    roll.setEditedContentAndProjection(key, draftSnapshot->pitchCurve, draftSnapshot->audioBuffer,
                                       draftSnapshot->audioSampleRate, placement);
    Probe::beginNoteDraft(roll);
    if (!Probe::draftActive(roll) || !Probe::hitCacheEmpty(roll)) {
        std::fprintf(stderr, "draft begin must invalidate the hit cache\n");
        return false;
    }
    Probe::refreshHitCache(roll, 0.05, true);
    if (Probe::cachedHitStorageIndices(roll, 0.05, true) != expectedDraft) {
        std::fprintf(stderr, "draft hit cache must match the brute-force oracle\n");
        return false;
    }
    // 草稿音符原地改写后：旧高亮损伤必须仍消费写入时固化的旧版本几何 bounds。
    const auto oldHitBounds = Probe::cachedHitBounds(roll);
    const auto oldCachedHits = Probe::cachedHits(roll);
    if (oldHitBounds.size() != oldCachedHits.size() || oldHitBounds.empty()) {
        std::fprintf(stderr, "draft hit cache must freeze highlight bounds when written\n");
        return false;
    }
    bool sawNonEmptyOldBound = false;
    for (const auto& bounds : oldHitBounds)
        sawNonEmptyOldBound = sawNonEmptyOldBound || !bounds.isEmpty();
    if (!sawNonEmptyOldBound) {
        std::fprintf(stderr, "draft hit bounds fixture must be visible at the default camera\n");
        return false;
    }
    if (!Probe::mutateDraftHitNoteInPlaceAndBumpRevision(roll, 0.05)) {
        std::fprintf(stderr, "draft hit fixture must contain a note at 0.05s to rewrite\n");
        return false;
    }
    if (Probe::cachedHitBounds(roll) != oldHitBounds) {
        std::fprintf(stderr, "cached hit bounds must keep write-time geometry after in-place draft rewrite\n");
        return false;
    }
    bool sawGeometryChangeFromRewrite = false;
    const auto& rewrittenDraftNotes = Probe::draftWorkingNotes(roll);
    const auto camera = roll.viewportState().camera;
    for (std::size_t i = 0; i < oldCachedHits.size(); ++i) {
        const auto recomputed = Probe::highlightBounds(roll, rewrittenDraftNotes, oldCachedHits[i], camera);
        if (recomputed != oldHitBounds[i])
            sawGeometryChangeFromRewrite = true;
    }
    if (!sawGeometryChangeFromRewrite) {
        std::fprintf(stderr, "in-place draft rewrite must move a previously hit note's geometry\n");
        return false;
    }
    Probe::resetHitQueryCount(roll);
    if (!Probe::cachedHitStorageIndices(roll, 0.05, true).empty() || Probe::hitQueryCount(roll) != 0) {
        std::fprintf(stderr, "draft notesRevision change must invalidate cached hits without querying\n");
        return false;
    }
    Probe::replaceDraftIndex(roll);
    const auto weakDraftIndex = Probe::draftIndex(roll);
    Probe::refreshHitCache(roll, 0.05, true);
    Probe::restoreDraftSnapshotIndex(roll);
    if (weakDraftIndex.expired()) {
        std::fprintf(stderr, "hit cache must own the draft note index\n");
        return false;
    }
    Probe::clearNoteDraft(roll);
    if (!Probe::hitCacheEmpty(roll) || !weakDraftIndex.expired()) {
        std::fprintf(stderr, "draft clear must clear the hit cache and release the draft index\n");
        return false;
    }
    return true;
}

} // namespace

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    const auto snapshot = makeSnapshot();
    for (auto scheme : {AudioEditingScheme::Scheme::CorrectedF0Primary, AudioEditingScheme::Scheme::NotesPrimary})
        for (float scale : {1.0f, 1.25f})
            if (!verifyZoom(snapshot, scheme, scale))
                return 1;
    for (auto scheme : {AudioEditingScheme::Scheme::CorrectedF0Primary, AudioEditingScheme::Scheme::NotesPrimary}) {
        if (!verifyF0ZoomGeometry(snapshot, scheme))
            return 1;
        for (float scale : {1.0f, 1.25f})
            if (!verifyF0StripPixels(snapshot, scheme, scale))
                return 1;
    }
    if (!verifyPreheatDebtTiming(snapshot))
        return 1;
    if (!verifyEnergyFrameMapping())
    {
        std::fprintf(stderr, "energy gradient frame mapping mismatch\n");
        return 1;
    }
    if (!verifyWaveformPreheatColumnEndpoints())
    {
        std::fprintf(stderr, "waveform preheat column endpoints mismatch the renderer\n");
        return 1;
    }
    if (!verifyPlayheadHitIndex())
    {
        std::fprintf(stderr, "playhead hit index query mismatch\n");
        return 1;
    }
    if (!verifyLayeredDirty())
    {
        std::fprintf(stderr, "layered dirty invalidation mismatch\n");
        return 1;
    }
    if (!verifyEqCommitLayer())
    {
        std::fprintf(stderr, "real EQ commit layer isolation mismatch\n");
        return 1;
    }
    if (!verifyCameraDeltaLayering())
    {
        std::fprintf(stderr, "camera delta layering mismatch\n");
        return 1;
    }
    if (!verifyPlayheadHitCacheAndOwnership())
    {
        std::fprintf(stderr, "playhead hit cache/ownership mismatch\n");
        return 1;
    }
    std::puts("PianoRollZoomRenderTests passed (zoom gestures plus F0 cross-camera geometry and strips, "
              "OpenTune and OpenDyne, 1x and 1.25x; preheat debt timing; preheat column endpoints; "
              "playhead hit index and cache ownership; layered content/waveform dirty and camera delta).");
    return 0;
}
