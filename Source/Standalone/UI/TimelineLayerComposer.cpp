#include "TimelineLayerComposer.h"
#include "UIColors.h"
#include "ThemeTokens.h"
#include "../../Utils/ScaleUiMapping.h"
#include "../../Utils/TimeCoordinate.h"
#include <cmath>
#include <algorithm>
#include <array>
#include <cstdint>

namespace OpenTune {

// ============================================================================
// 刻度间隔选择
// ============================================================================

double TimelineLayerComposer::selectBeatInterval(double pixelsPerBeat) {
    if (pixelsPerBeat < 2.5) return 32.0;
    if (pixelsPerBeat < 5.0) return 16.0;
    if (pixelsPerBeat < 10.0) return 8.0;
    if (pixelsPerBeat < 40.0) return 4.0;
    return 1.0;
}

double TimelineLayerComposer::selectMarkerInterval(double pixelsPerSecond) {
    if (pixelsPerSecond < 1.33) return 60.0;
    if (pixelsPerSecond < 4.0) return 30.0;
    if (pixelsPerSecond < 8.0) return 10.0;
    if (pixelsPerSecond < 60.0) return 5.0;
    return 1.0;
}

namespace {

/** Bars 网格的一次解析：拍长、稀疏步距（拍号分子的整数倍）、可见拍索引区间。
 *  网格线与标尺共用，秒 → 拍索引只有 TimeCoordinate::stepIndexAtOrBefore 一处判据。 */
struct BeatGrid
{
    double  beatSeconds = 0.0;
    int64_t beatInterval = 1;
    int64_t startBeat = 0;
    int64_t endBeat = 0;
    int64_t numerator = 1;
};

BeatGrid beatGridFor(const RenderParams& params, double pixelsPerSecond,
                     double clipStartSeconds, double clipEndSeconds, int64_t maxBeatCount)
{
    BeatGrid grid;
    grid.beatSeconds = TimeCoordinate::beatSecondsFor(params.tempo, params.timeSigDenominator);
    grid.numerator = params.timeSigNumerator > 0 ? params.timeSigNumerator : 1;
    if (!(grid.beatSeconds > 0.0))
        return grid;

    grid.beatInterval = static_cast<int64_t>(
        TimelineLayerComposer::selectBeatInterval(pixelsPerSecond * grid.beatSeconds));
    if (grid.beatInterval > 1)
        grid.beatInterval = ((grid.beatInterval + grid.numerator - 1) / grid.numerator) * grid.numerator;

    const int64_t firstVisible = TimeCoordinate::stepIndexAtOrBefore(clipStartSeconds, grid.beatSeconds);
    grid.startBeat = (firstVisible / grid.beatInterval) * grid.beatInterval;
    grid.endBeat = TimeCoordinate::stepIndexAtOrBefore(clipEndSeconds, grid.beatSeconds) + 1;
    if (maxBeatCount > 0 && grid.endBeat - grid.startBeat > maxBeatCount)
        grid.endBeat = grid.startBeat + maxBeatCount;
    return grid;
}

} // namespace

// ============================================================================
// resolveRulerStyle — 从 themeId 推导 ruler 视觉样式
// ============================================================================
TimelineRulerStyle TimelineLayerComposer::resolveRulerStyle(const std::string& viewKind, ThemeId themeId) {
    TimelineRulerStyle style;
    const bool isArrangement = (viewKind == "arrangement");

    if (themeId == ThemeId::Aurora) {
        style.labelColour = UIColors::textSecondary.withMultipliedAlpha(0.48f);
        style.tickColour = UIColors::gridLine.withAlpha(0.080f);
        style.separatorColour = UIColors::gridLine.withAlpha(0.060f);
        style.tickStroke = isArrangement ? 1.0f : 0.7f;
    } else if (themeId == ThemeId::BlueBreeze) {
        style.labelColour = UIColors::textSecondary.withAlpha(0.80f);
        style.tickColour = UIColors::pianoRollGrid.withAlpha(0.08f);
        style.separatorColour = UIColors::pianoRollGrid.withAlpha(0.06f);
        style.tickStroke = 0.7f;
    } else if (themeId == ThemeId::Overdose) {
        style.labelColour = UIColors::textSecondary.withAlpha(0.58f);
        style.tickColour = UIColors::pianoRollGrid.withAlpha(0.10f);
        style.separatorColour = UIColors::pianoRollGrid.withAlpha(0.08f);
        style.tickStroke = 0.7f;
    } else {
        style.labelColour = UIColors::textSecondary;
        style.tickColour = UIColors::gridLine;
        style.separatorColour = UIColors::panelBorder;
        style.tickStroke = 1.0f;
    }
    return style;
}

// ============================================================================
// resolveGridLineColour — 业务语义统一：同一主题同一 grid token，同一 minor alpha
// Bars 仅在小节线使用 major alpha；Seconds 永远使用 minor alpha
// ============================================================================
static juce::Colour resolveGridLineColour(ThemeId themeId, bool isMeasure) {
    if (themeId == ThemeId::Aurora)
        return UIColors::pianoRollGrid.withAlpha(isMeasure ? 0.064f : 0.022f);
    if (themeId == ThemeId::BlueBreeze)
        return UIColors::pianoRollGrid.withAlpha(isMeasure ? 0.040f : 0.016f);
    if (themeId == ThemeId::Overdose)
        return UIColors::pianoRollGrid.withAlpha(isMeasure ? 0.10f : 0.05f);
    if (themeId == ThemeId::DarkBlueGrey)
        return UIColors::textSecondary.withAlpha(0.18f);
    return UIColors::panelBorder.withAlpha(isMeasure ? 0.35f : 0.25f);
}

// ============================================================================
// drawGridLines — 在 tile 内按 absolute time 绘制网格线
// ============================================================================
void TimelineLayerComposer::drawGridLines(juce::Graphics& g, const RenderParams& params) {
    const int w = params.viewportWidth;
    const int h = params.viewportHeight;
    const auto themeId = static_cast<ThemeId>(params.themeId);
    const double pps = params.pixelsPerSecond;

    if (params.displayMode == TimelineDisplayMode::Bars) {
        // ── performance: narrow beat range to clip bounds ──
        const auto clip = g.getClipBounds();
        constexpr int kGridClipPadX = 2;
        const double gridClipStartTime = params.visibleStartSeconds +
            static_cast<double>(std::max(0, clip.getX() - kGridClipPadX)) / pps;
        const double gridClipEndTime = params.visibleStartSeconds +
            static_cast<double>(std::min(w, clip.getRight() + kGridClipPadX)) / pps;

        const BeatGrid grid = beatGridFor(params, pps, gridClipStartTime,
                                          std::min(gridClipEndTime, params.visibleEndSeconds), 2000);

        for (int64_t beatIndex = grid.startBeat; beatIndex <= grid.endBeat; beatIndex += grid.beatInterval) {
            const double time = TimeCoordinate::stepsToSeconds(beatIndex, grid.beatSeconds);
            int pixelX = static_cast<int>(std::llround((time - params.visibleStartSeconds) * pps));
            if (pixelX < -2 || pixelX > w + 2) continue;

            const bool isMeasure = (beatIndex % grid.numerator) == 0;
            g.setColour(resolveGridLineColour(themeId, isMeasure));
            g.drawVerticalLine(pixelX, 0.0f, static_cast<float>(h));
        }
    } else { // Seconds — 永远 minor alpha
        double markerInterval = selectMarkerInterval(pps);
        if (markerInterval < 0.001) markerInterval = 1.0;

        const auto clip = g.getClipBounds();
        constexpr int kGridClipPadX = 2;
        const double gridClipStartTime = params.visibleStartSeconds +
            static_cast<double>(std::max(0, clip.getX() - kGridClipPadX)) / pps;
        const double gridClipEndTime = params.visibleStartSeconds +
            static_cast<double>(std::min(w, clip.getRight() + kGridClipPadX)) / pps;

        double startTime = gridClipStartTime;
        if (startTime < 0.0) startTime = 0.0;
        const int64_t firstGridIndex =
            TimeCoordinate::stepIndexAtOrBefore(startTime, markerInterval);
        double endTime = std::min(gridClipEndTime, params.visibleEndSeconds);

        const auto minorColour = resolveGridLineColour(themeId, false);
        for (int64_t gridIndex = firstGridIndex;
             TimeCoordinate::stepsToSeconds(gridIndex, markerInterval) < endTime + markerInterval;
             ++gridIndex) {
            const double time = TimeCoordinate::stepsToSeconds(gridIndex, markerInterval);
            int pixelX = static_cast<int>(std::llround((time - params.visibleStartSeconds) * pps));
            if (pixelX < -2 || pixelX > w + 2) continue;

            g.setColour(minorColour);
            g.drawVerticalLine(pixelX, 0.0f, static_cast<float>(h));
        }
    }
}

// ============================================================================
// drawTimeRuler — 在 tile 内绘制时间标尺
// ============================================================================
void TimelineLayerComposer::drawTimeRuler(juce::Graphics& g, const RenderParams& params) {
    const int rulerHeight = params.rulerHeight;
    const juce::Rectangle<int> rulerPaintBounds { 0, 0, params.viewportWidth, rulerHeight };

    const auto themeId = static_cast<ThemeId>(params.themeId);
    const auto rulerStyle = resolveRulerStyle(params.viewKind, themeId);
    const double pps = params.pixelsPerSecond;

    int rulerTop = 0;
    int rulerBottom = rulerHeight;

    // Bottom separator line — Arrangement 的 separator 由组件层绘制
    if (params.viewKind != "arrangement") {
        g.setColour(rulerStyle.separatorColour);
        g.drawLine(0.0f, static_cast<float>(rulerBottom),
                   static_cast<float>(rulerPaintBounds.getWidth()), static_cast<float>(rulerBottom),
                   rulerStyle.tickStroke);
    }

    if (params.displayMode == TimelineDisplayMode::Bars) {
        // ── performance: narrow beat range to clip bounds ──
        const auto clip = g.getClipBounds();
        const double rulerClipStartTime = params.visibleStartSeconds +
            static_cast<double>(std::max(0, clip.getX() - kRulerLabelPaintOverflowX)) / pps;
        const double rulerClipEndTime = params.visibleStartSeconds +
            static_cast<double>(std::min(params.viewportWidth, clip.getRight() + kRulerLabelPaintOverflowX)) / pps;

        const BeatGrid grid = beatGridFor(params, pps, rulerClipStartTime,
                                          std::min(rulerClipEndTime, params.visibleEndSeconds), 0);

        g.setFont(UIColors::getUIFontExact(13.0f));

        for (int64_t beatIndex = grid.startBeat; beatIndex <= grid.endBeat; beatIndex += grid.beatInterval) {
            const double time = TimeCoordinate::stepsToSeconds(beatIndex, grid.beatSeconds);
            int pixelX = static_cast<int>(std::llround((time - params.visibleStartSeconds) * pps));

            g.setColour(rulerStyle.tickColour);
            g.drawLine(static_cast<float>(pixelX), static_cast<float>(rulerBottom - 10),
                       static_cast<float>(pixelX), static_cast<float>(rulerBottom),
                       rulerStyle.tickStroke);

            const auto position = TimeCoordinate::barBeatForBeatIndex(beatIndex, grid.numerator);
            juce::String label = (grid.beatInterval >= grid.numerator)
                ? juce::String(static_cast<long long>(position.bar))
                : juce::String::formatted("%lld.%lld", static_cast<long long>(position.bar),
                                          static_cast<long long>(position.beat));

            g.setColour(rulerStyle.labelColour);
            juce::Rectangle<int> labelRect { pixelX - 20, rulerTop + 2, 40, rulerHeight - 12 };
            if (labelRect.getX() < 0)
                labelRect.setX(0);
            g.drawText(label, labelRect, juce::Justification::centred, false);
        }
    } else { // Seconds
        double markerInterval = selectMarkerInterval(pps);

        // ── performance: narrow time range to clip bounds ──
        const auto clip = g.getClipBounds();
        const double rulerClipStartTime = params.visibleStartSeconds +
            static_cast<double>(std::max(0, clip.getX() - kRulerLabelPaintOverflowX)) / pps;
        const double rulerClipEndTime = params.visibleStartSeconds +
            static_cast<double>(std::min(params.viewportWidth, clip.getRight() + kRulerLabelPaintOverflowX)) / pps;

        double startTime = rulerClipStartTime;
        if (startTime < 0.0) startTime = 0.0;
        const int64_t firstMarkerIndex =
            TimeCoordinate::stepIndexAtOrBefore(startTime, markerInterval);
        double endTime = std::min(rulerClipEndTime, params.visibleEndSeconds);

        g.setFont(UIColors::getUIFontExact(13.0f));
        for (int64_t markerIndex = firstMarkerIndex;
             TimeCoordinate::stepsToSeconds(markerIndex, markerInterval) < endTime;
             ++markerIndex) {
            const double time = TimeCoordinate::stepsToSeconds(markerIndex, markerInterval);
            int pixelX = static_cast<int>(std::llround((time - params.visibleStartSeconds) * pps));

            g.setColour(rulerStyle.tickColour);
            g.drawLine(static_cast<float>(pixelX), static_cast<float>(rulerBottom - 10),
                       static_cast<float>(pixelX), static_cast<float>(rulerBottom),
                       rulerStyle.tickStroke);

            const juce::String timeStr = formatSecondsRulerLabel(static_cast<int>(time));

            g.setColour(rulerStyle.labelColour);
            juce::Rectangle<int> labelRect { pixelX - 20, rulerTop + 2, 40, rulerHeight - 12 };
            if (labelRect.getX() < 0)
                labelRect.setX(0);
            g.drawText(timeStr, labelRect, juce::Justification::centred, false);
        }
    }
}

// ============================================================================
// drawLaneStripRepeats — 垂直 lane strip
// ============================================================================
void TimelineLayerComposer::drawLaneStripRepeats(juce::Graphics& g, const RenderParams& params) {
    const auto themeId = static_cast<ThemeId>(params.themeId);
    const float pixelsPerSemitone = params.pixelsPerSemitone;
    const float worldTopY = params.worldTopY;
    const bool isScaleAssist = params.scaleAssistEnabled;
    const float yOffset = laneBackgroundYOffset(
        static_cast<PianoGridStyle>(params.gridStyle), pixelsPerSemitone);

    const int w = params.viewportWidth;
    const int h = params.viewportHeight;
    const bool isAurora = themeId == ThemeId::Aurora;
    static constexpr float minMidi = 24.0f;
    static constexpr float maxMidi = 108.0f;

    // 物理键明暗不构建音阶掩码；音阶明暗才构建
    const auto inScalePitchClass = isScaleAssist
        ? buildInScalePitchClasses(params.scaleType, params.scaleRootNote)
        : std::array<bool, 12>{};

    for (int midi = static_cast<int>(minMidi); midi <= static_cast<int>(maxMidi); ++midi) {
        float y = (maxMidi - static_cast<float>(midi)) * pixelsPerSemitone - worldTopY + yOffset;
        float laneH = pixelsPerSemitone;

        if (y < -laneH || y > h) continue;

        const int pitchClass = ((midi % 12) + 12) % 12;
        const bool inScale = isScaleAssist
            && inScalePitchClass[static_cast<std::size_t>(pitchClass)];

        // 角色由 classifyPitchRow 统一决定：
        // 物理键明暗：物理黑/白键；音阶明暗：调内/调外
        // 调内→WhiteKey（亮），调外→BlackKey（暗），Chromatic 全True→WhiteKey
        const auto role = classifyPitchRow(params.showPianoKeyboard, isScaleAssist, midi, inScale);

        switch (role) {
            case PitchRowVisualRole::BlackKey:
                // 暗色 lane（物理键明暗：物理黑键；音阶明暗：调外）
                if (isAurora) {
                    g.setColour(UIColors::glassSurface.withAlpha(0.095f));
                } else {
                    g.setColour((themeId == ThemeId::BlueBreeze || themeId == ThemeId::Overdose)
                        ? UIColors::pianoRollLane.withAlpha(0.16f)
                        : UIColors::backgroundDark.withAlpha(0.3f));
                }
                g.fillRect(0.0f, y, static_cast<float>(w), laneH);
                break;

            case PitchRowVisualRole::WhiteKey:
                // 亮色 lane（物理键明暗：物理白键；音阶明暗：调内）
                if (isAurora) {
                    g.setColour(UIColors::pianoRollLane.withAlpha(0.032f));
                    g.fillRect(0.0f, y, static_cast<float>(w), laneH);
                }
                break;
        }

        // row separators — 始终保留
        const auto rowLineColour = isAurora
            ? UIColors::pianoRollGrid.withAlpha(0.022f)
            : ((themeId == ThemeId::BlueBreeze || themeId == ThemeId::Overdose)
                ? UIColors::pianoRollGrid.withAlpha(0.030f) : UIColors::panelBorder.withAlpha(0.25f));
        g.setColour(rowLineColour);
        g.drawLine(0.0f, y, static_cast<float>(w), y,
                   (isAurora || themeId == ThemeId::BlueBreeze || themeId == ThemeId::Overdose) ? 0.55f : 1.0f);
    }
}

// ============================================================================
// formatSecondsRulerLabel
// ============================================================================
juce::String TimelineLayerComposer::formatSecondsRulerLabel(int totalSeconds)
{
    if (totalSeconds == 0)
        return "0";
    const auto digits = TimeCoordinate::clockDigitsFor(static_cast<double>(totalSeconds));
    return juce::String::formatted("%02d:%02d", static_cast<int>(digits.minutes), digits.seconds);
}

// ============================================================================
// makeRulerScrollDamage — 双向最小带合同
// delta>0: entering=exposed strip 左扩21; exiting空
// delta<0: entering=exposed strip 右扩21; exiting=timeline右21px清幽灵像素
// entering与exiting重叠或相邻时合并为一个entering，exiting为空
// ============================================================================
TimelineLayerComposer::RulerScrollDamage TimelineLayerComposer::makeRulerScrollDamage(
    juce::Rectangle<int> exposedStrip,
    juce::Rectangle<int> timelineBounds,
    int scrollDeltaPixels)
{
    RulerScrollDamage d;

    if (scrollDeltaPixels > 0) {
        const int left = std::max(timelineBounds.getX(),
                                  exposedStrip.getX() - kRulerLabelPaintOverflowX);
        d.entering = juce::Rectangle<int>(left, exposedStrip.getY(),
                                          exposedStrip.getRight() - left, exposedStrip.getHeight());
    } else if (scrollDeltaPixels < 0) {
        const int right = std::min(timelineBounds.getRight(),
                                   exposedStrip.getRight() + kRulerLabelPaintOverflowX);
        d.entering = juce::Rectangle<int>(exposedStrip.getX(), exposedStrip.getY(),
                                          right - exposedStrip.getX(), exposedStrip.getHeight());
        const int exitLeft = std::max(timelineBounds.getX(),
                                      timelineBounds.getRight() - kRulerLabelPaintOverflowX);
        d.exiting = juce::Rectangle<int>(exitLeft, exposedStrip.getY(),
                                         timelineBounds.getRight() - exitLeft, exposedStrip.getHeight());
    }

    if (!d.entering.isEmpty() && !d.exiting.isEmpty()) {
        if (d.entering.getRight() >= d.exiting.getX()) {
            const int mergedLeft = std::min(d.entering.getX(), d.exiting.getX());
            const int mergedRight = std::max(d.entering.getRight(), d.exiting.getRight());
            d.entering = juce::Rectangle<int>(mergedLeft, d.entering.getY(),
                                              mergedRight - mergedLeft, d.entering.getHeight());
            d.exiting = {};
        }
    }

    return d;
}

} // namespace OpenTune
