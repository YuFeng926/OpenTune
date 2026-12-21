#include "ArrangementViewComponent.h"
#include "AuroraTheme.h"
#include "../../PluginProcessor.h"
#include "UiAssets.h"
#include "UIColors.h"
#include "TimelineViewportPolicy.h"
#include "TimelineCompositeCache.h"
#include "TimelineLayerComposer.h"
#include "../Utils/ZoomSensitivityConfig.h"
#include "../../Utils/KeyShortcutConfig.h"
#include "../../Utils/MagnifyZoom.h"
#include "../../Utils/PlacementActions.h"
#include "../../Utils/PlacementClipboard.h"
#include "../../Utils/LocalizationManager.h"
#include "../../Utils/SnapUtils.h"
#include "../../Utils/TrackConstants.h"
#include "../../Utils/TouchInput.h"
#include "../../Utils/WaveformTime.h"
#include "../StandaloneArrangementHelpers.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <set>

namespace OpenTune {

namespace {

constexpr int kArrangementContentStartX = 8;
constexpr float kPlacementDragThresholdPx = 5.0f;

struct ArrangementClipPaintInput {
    juce::Rectangle<float> fullBounds;
    juce::Rectangle<int> paintClip;
    juce::Colour trackColour;
    juce::String displayName;
    ContentKey contentKey;
    float gain = 1.0f;
    double fadeInSeconds = 0.0;
    double fadeOutSeconds = 0.0;
    bool selected = false;
    bool preview = false;
    double clipInSeconds = 0.0;
    double timelineStartSeconds = 0.0;
    double durationSeconds = 0.0;
    double pixelsPerSecond = 1.0;
    std::shared_ptr<const TimeGridSnapshot> timeGrid;
    double audioSampleRate = 0.0;
    std::optional<int> publishedWaveformLevel;
};

juce::String formatGainLabel(float gain)
{
    float db = juce::Decibels::gainToDecibels(gain, -96.0f);
    if (std::abs(db) < 0.05f)
        db = 0.0f;

    auto text = juce::String(db, 1);
    if (db >= 0.0f)
        text = "+" + text;

    return text + " dB";
}

juce::Rectangle<int> computeHistoricalWaveformDrawableBounds(juce::Rectangle<int> placementBounds) noexcept
{
    if (placementBounds.isEmpty())
        return {};

    const int horizontalInset = juce::jmin(6, juce::jmax(0, (placementBounds.getWidth() - 1) / 2));
    const int verticalInset = juce::jmin(6, juce::jmax(0, (placementBounds.getHeight() - 1) / 2));
    auto bounds = placementBounds.reduced(horizontalInset, verticalInset);

    if (bounds.getWidth() <= 0)
        bounds.setWidth(1);
    if (bounds.getHeight() <= 0)
        bounds.setHeight(1);

    return bounds;
}

static void paintHistoricalClipWaveform(juce::Graphics& g,
                                        const ArrangementClipPaintInput& clip,
                                        const WaveformMipmapCache& waveformMipmapCache)
{
    const auto placementBounds = clip.fullBounds.getSmallestIntegerContainer();
    const auto waveformBounds = computeHistoricalWaveformDrawableBounds(placementBounds);
    const auto visibleWaveformBounds = waveformBounds.getIntersection(clip.paintClip);
    const auto* mipmap = waveformMipmapCache.get(clip.contentKey);
    if (mipmap == nullptr || !mipmap->hasSource() || visibleWaveformBounds.isEmpty() || clip.durationSeconds <= 0.0)
        return;

    const int levelIndex = clip.publishedWaveformLevel ? *clip.publishedWaveformLevel
                                                       : mipmap->selectBestLevelIndex(clip.pixelsPerSecond);
    if (levelIndex < 0 || !mipmap->getLevel(levelIndex).fullyBuilt())
        return;
    const auto& level = mipmap->getLevel(levelIndex);

    const int64_t numPeaks = static_cast<int64_t>(level.peaks.size());

    const float midY = static_cast<float>(waveformBounds.getCentreY());
    const float halfH = waveformBounds.getHeight() * 0.45f;
    const int samplesPerPeak = WaveformMipmap::kSamplesPerPeak[levelIndex];
    const double timePerPeak = waveformSecondsPerPeak(samplesPerPeak, clip.audioSampleRate);
    const double timelineEndSeconds = clip.timelineStartSeconds + clip.durationSeconds;
    const auto& timeGrid = clip.timeGrid;

    juce::Path wavePath;

    for (int x = visibleWaveformBounds.getX(); x < visibleWaveformBounds.getRight(); ++x) {
        const double timelineTime = clip.timelineStartSeconds
            + (static_cast<double>(x) - static_cast<double>(clip.fullBounds.getX())) / clip.pixelsPerSecond;
        if (timelineTime < clip.timelineStartSeconds || timelineTime >= timelineEndSeconds)
            continue;

        const double outputTime = timeGrid->tauForward(clip.clipInSeconds)
            + (timelineTime - clip.timelineStartSeconds);
        const double contentTime = timeGrid->tauInverse(outputTime);
        if (contentTime < clip.clipInSeconds)
            continue;

        const int64_t peakIndex = static_cast<int64_t>(contentTime / timePerPeak);
        if (peakIndex < 0 || peakIndex >= numPeaks)
            continue;

        const double timelineTimeNext = clip.timelineStartSeconds
            + (static_cast<double>(x + 1) - static_cast<double>(clip.fullBounds.getX())) / clip.pixelsPerSecond;
        const double outputTimeNext = timeGrid->tauForward(clip.clipInSeconds)
            + (timelineTimeNext - clip.timelineStartSeconds);
        const double contentTimeNext = timeGrid->tauInverse(outputTimeNext);
        int64_t idxStart = peakIndex;
        int64_t idxEnd = static_cast<int64_t>(contentTimeNext / timePerPeak);
        if (idxEnd <= idxStart)
            idxEnd = idxStart + 1;

        float aggMin = 0.0f;
        float aggMax = 0.0f;
        bool hasData = false;

        for (int64_t i = idxStart; i < idxEnd && i < numPeaks; ++i) {
            if (i < 0)
                continue;

            const auto& pk = level.peaks[static_cast<std::size_t>(i)];
            if (pk.isZero())
                continue;

            if (!hasData) {
                aggMin = pk.getMin();
                aggMax = pk.getMax();
                hasData = true;
            } else {
                aggMin = std::min(aggMin, pk.getMin());
                aggMax = std::max(aggMax, pk.getMax());
            }
        }

        if (!hasData)
            continue;

        const float displayTop = aggMax * clip.gain * halfH;
        const float displayBottom = aggMin * clip.gain * halfH;
        float y1 = midY - displayTop;
        float y2 = midY - displayBottom;

        if ((y2 - y1) < 2.0f) {
            const float expand = (2.0f - (y2 - y1)) * 0.5f;
            y1 -= expand;
            y2 += expand;
        }

        const float fx = static_cast<float>(x) + 0.5f;
        wavePath.startNewSubPath(fx, y1);
        wavePath.lineTo(fx, y2);
    }

    if (wavePath.isEmpty())
        return;

    const auto themeId = UIColors::currentThemeId();
    juce::PathStrokeType glowStroke(2.2f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);
    juce::PathStrokeType mainStroke(1.0f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded);
    if (themeId == ThemeId::Aurora) {
        g.setColour(juce::Colours::white.withAlpha(0.22f));
        g.strokePath(wavePath, glowStroke);
        g.setColour(juce::Colours::white.withAlpha(0.78f));
        g.strokePath(wavePath, mainStroke);
    } else if (themeId == ThemeId::BlueBreeze || themeId == ThemeId::Overdose) {
        g.setColour(UIColors::pianoRollWaveform.withAlpha(0.09f));
        g.strokePath(wavePath, glowStroke);
        g.setColour(UIColors::pianoRollWaveform.withAlpha(0.24f));
        g.strokePath(wavePath, mainStroke);
    } else {
        g.setColour(juce::Colour(0xFF3E4652).withAlpha(0.22f));
        g.strokePath(wavePath, glowStroke);
        g.setColour(juce::Colour(0xFF3E4652).withAlpha(0.78f));
        g.strokePath(wavePath, mainStroke);
    }
}

static void paintHistoricalClipShellAndWaveform(juce::Graphics& g,
                                                const ArrangementClipPaintInput& clip,
                                                const WaveformMipmapCache& waveformMipmapCache)
{
    juce::Graphics::ScopedSaveState scoped(g);
    g.reduceClipRegion(clip.paintClip);

    const auto bounds = clip.fullBounds;
    const auto themeId = UIColors::currentThemeId();
    if (themeId == ThemeId::DarkBlueGrey && clip.selected) {
        juce::ColourGradient sel(juce::Colour{0xFFF7F3EA}, bounds.getX(), bounds.getBottom(),
                                 juce::Colour{0xFFBFE0EF}, bounds.getX(), bounds.getY(), false);
        g.setGradientFill(sel);
        g.fillRoundedRectangle(bounds, 6.0f);
        g.setColour(UIColors::panelBorder.withAlpha(0.55f));
        g.drawRoundedRectangle(bounds.reduced(0.5f), 6.0f, 1.0f);
    } else if (themeId == ThemeId::BlueBreeze || themeId == ThemeId::Overdose) {
        const auto topColor = clip.selected
            ? UIColors::buttonHover.interpolatedWith(UIColors::glassHighlight, 0.12f)
            : UIColors::buttonNormal.interpolatedWith(UIColors::glassHighlight, 0.075f);
        const auto bottomColor = clip.selected
            ? UIColors::buttonPressed.interpolatedWith(UIColors::pianoRollBackground, 0.22f)
            : UIColors::buttonNormal.interpolatedWith(UIColors::pianoRollBackground, 0.22f);

        juce::ColourGradient grad(topColor, bounds.getX(), bounds.getY(),
                                  bottomColor, bounds.getRight(), bounds.getBottom(), false);
        g.setGradientFill(grad);
        g.fillRoundedRectangle(bounds, 6.0f);

        juce::ColourGradient source(UIColors::glassHighlight.withAlpha(clip.selected ? 0.15f : 0.085f),
                                    bounds.getX() + bounds.getWidth() * 0.18f,
                                    bounds.getY() + bounds.getHeight() * 0.12f,
                                    juce::Colours::transparentBlack,
                                    bounds.getRight(),
                                    bounds.getBottom(),
                                    true);
        g.setGradientFill(source);
        g.fillRoundedRectangle(bounds.reduced(1.0f), 5.0f);

        g.setColour((clip.selected ? UIColors::accent : UIColors::panelBorder)
                        .withAlpha(clip.selected ? 0.72f : 0.42f));
        g.drawRoundedRectangle(bounds.reduced(0.5f), 6.0f, clip.selected ? 1.2f : 0.9f);
    } else if (themeId == ThemeId::Aurora) {
        if (clip.selected) {
            g.setColour(clip.trackColour.withAlpha(0.45f));
            g.fillRoundedRectangle(bounds, 6.0f);
            g.setColour(juce::Colour(Aurora::Colors::Cyan));
            g.drawRoundedRectangle(bounds.reduced(0.5f), 6.0f, 2.0f);
        } else {
            g.setColour(clip.trackColour.withAlpha(0.30f));
            g.fillRoundedRectangle(bounds, 6.0f);
            g.setColour(clip.trackColour.withAlpha(0.6f));
            g.drawRoundedRectangle(bounds.reduced(0.5f), 6.0f, 1.0f);
        }
    } else {
        juce::Colour fill = clip.selected ? UIColors::primaryPurple : UIColors::buttonNormal;
        g.setColour(fill);
        g.fillRoundedRectangle(bounds, 6.0f);
        g.setColour(UIColors::panelBorder);
        g.drawRoundedRectangle(bounds.reduced(0.5f), 6.0f, 1.0f);
    }

    if (clip.preview) {
        g.setColour(UIColors::accent.withAlpha(0.18f));
        g.fillRoundedRectangle(bounds.reduced(1.0f), 5.0f);
        g.setColour(UIColors::accent.withAlpha(0.82f));
        g.drawRoundedRectangle(bounds.reduced(0.5f), 6.0f, 1.6f);
    }

    paintHistoricalClipWaveform(g, clip, waveformMipmapCache);

    if (clip.fadeInSeconds > 0.001) {
        const float fadePixels = static_cast<float>(clip.fadeInSeconds * clip.pixelsPerSecond);
        juce::Path p;
        p.addTriangle(bounds.getX(), bounds.getY(),
                      bounds.getX() + fadePixels, bounds.getY(),
                      bounds.getX(), bounds.getBottom());
        g.setColour(juce::Colours::white.withAlpha(0.12f));
        g.fillPath(p);
        g.setColour(juce::Colours::white.withAlpha(0.35f));
        g.fillRect(juce::Rectangle<float>(bounds.getX(), bounds.getY(), 10.0f, 10.0f));
    }

    if (clip.fadeOutSeconds > 0.001) {
        const float fadePixels = static_cast<float>(clip.fadeOutSeconds * clip.pixelsPerSecond);
        juce::Path p;
        p.addTriangle(bounds.getRight(), bounds.getY(),
                      bounds.getRight() - fadePixels, bounds.getY(),
                      bounds.getRight(), bounds.getBottom());
        g.setColour(juce::Colours::white.withAlpha(0.12f));
        g.fillPath(p);
        g.setColour(juce::Colours::white.withAlpha(0.35f));
        g.fillRect(juce::Rectangle<float>(bounds.getRight() - 10.0f, bounds.getY(), 10.0f, 10.0f));
    }
}

static void paintOverlapShading(juce::Graphics& g, const std::vector<ArrangementClipPaintInput>& clips)
{
    for (size_t i = 0; i < clips.size(); ++i) {
        for (size_t j = i + 1; j < clips.size(); ++j) {
            const auto overlap = clips[i].fullBounds.getIntersection(clips[j].fullBounds);
            if (overlap.isEmpty())
                continue;

            g.setColour(juce::Colours::black.withAlpha(0.30f));
            g.fillRect(overlap);
        }
    }
}

static void paintHistoricalClipTextFadeGain(juce::Graphics& g, const ArrangementClipPaintInput& clip)
{
    juce::Graphics::ScopedSaveState scoped(g);
    g.reduceClipRegion(clip.paintClip);

    const auto bounds = clip.fullBounds;
    if (bounds.getWidth() <= 30.0f || bounds.getHeight() <= 12.0f)
        return;

    const auto textArea = bounds.getSmallestIntegerContainer().reduced(6, 4);

    if (clip.displayName.isNotEmpty()) {
        auto displayName = clip.displayName;
        if (displayName.length() > 20)
            displayName = displayName.substring(0, 17) + "...";

        g.setColour(UIColors::textPrimary.withAlpha(0.85f));
        g.setFont(UIColors::getUIFont(10.0f));
        g.drawText(displayName, textArea, juce::Justification::topLeft);
    }

    g.setColour(UIColors::textSecondary.withAlpha(0.9f));
    g.setFont(UIColors::getUIFont(11.0f));
    g.drawText(formatGainLabel(clip.gain), textArea, juce::Justification::topRight);
}

static void paintHistoricalArrangementClips(juce::Graphics& g,
                                            const std::vector<ArrangementClipPaintInput>& clips,
                                            const WaveformMipmapCache& waveformMipmapCache)
{
    for (const auto& clip : clips)
        paintHistoricalClipShellAndWaveform(g, clip, waveformMipmapCache);

    paintOverlapShading(g, clips);

    for (const auto& clip : clips)
        paintHistoricalClipTextFadeGain(g, clip);
}

juce::Rectangle<int> clipRasterBounds(const StandaloneArrangement::Placement& placement, double tileStart,
                                      double pixelsPerSecond, int64_t originPx, int trackY, int trackHeight)
{
    const auto x = std::llround((placement.timelineStartSeconds - tileStart) * pixelsPerSecond) - originPx;
    const int width = juce::jmax(8, static_cast<int>(std::llround(placement.durationSeconds * pixelsPerSecond)));
    return {static_cast<int>(x), trackY + 2, width, trackHeight - 4};
}

template <typename IsSelected>
std::vector<ArrangementClipPaintInput> collectVisibleArrangementClips(const StandaloneArrangement& arrangement,
                                                       const OpenTuneAudioProcessor& processor,
                                                       double tileStart,
                                                       double tileEnd,
                                                       const ArrangementVerticalWindow& verticalWindow,
                                                       double pixelsPerSecond,
                                                       int tileWidth,
                                                       juce::Graphics& g,
                                                       IsSelected&& isSelected)
{
    std::vector<ArrangementClipPaintInput> clips;

    for (int trackId = verticalWindow.firstTrack(); trackId < verticalWindow.lastTrackExclusive(); ++trackId) {
        const int trackY = trackId * verticalWindow.trackHeight - verticalWindow.worldTopY;
        const int placementCount = arrangement.getNumPlacements(trackId);

        for (int placementIndex = 0; placementIndex < placementCount; ++placementIndex) {
            StandaloneArrangement::Placement placement;
            [[maybe_unused]] const bool placementFound = arrangement.getPlacementByIndex(trackId, placementIndex, placement);
            jassert(placementFound);
            if (placement.timelineStartSeconds >= tileEnd || placement.timelineEndSeconds() <= tileStart)
                continue;

            const double placementStart = placement.timelineStartSeconds;
            const double placementEnd = placement.timelineEndSeconds();
            const double visibleStart = std::max(placementStart, tileStart);
            const double visibleEnd = std::min(placementEnd, tileEnd);

            if (visibleEnd <= visibleStart)
                continue;

            const auto fullBounds = clipRasterBounds(placement, tileStart, pixelsPerSecond, 0,
                                                     trackY, verticalWindow.trackHeight).toFloat();
            const auto tileBounds = juce::Rectangle<int>(0, 0, tileWidth, verticalWindow.viewportContentHeight);
            const auto paintClip = fullBounds.getSmallestIntegerContainer().getIntersection(tileBounds);

            if (paintClip.isEmpty() || !g.clipRegionIntersects(paintClip))
                continue;

            auto snapshot = processor.getContentSnapshot(placement.contentKey);
            if (snapshot == nullptr)
                continue;

            clips.push_back({
                fullBounds,
                paintClip,
                arrangement.getTrackColour(trackId),
                placement.name,
                placement.contentKey,
                placement.gain,
                placement.fadeInDuration,
                placement.fadeOutDuration,
                isSelected(trackId, placement.placementId),
                false,
                placement.clipInSeconds,
                placement.timelineStartSeconds,
                placement.durationSeconds,
                pixelsPerSecond,
                snapshot->timeGrid,
                snapshot->audioSampleRate
            });
        }
    }

    return clips;
}

uint64_t hashCombine(uint64_t seed, uint64_t value) noexcept
{
    return seed ^ (value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2));
}

} // namespace

constexpr double kArrangementDefaultSpanSeconds = 60.0 * 5.0;
constexpr double kArrangementTrailingPaddingSeconds = 10.0;

ArrangementViewComponent::ArrangementViewComponent(OpenTuneAudioProcessor& processor)
    : processor_(processor)
    , playHeadState_(processor.getPlayHeadState())
{
    setWantsKeyboardFocus(true);

    addAndMakeVisible(horizontalScrollBar_);
    addAndMakeVisible(verticalScrollBar_);
    horizontalScrollBar_.addListener(this);
    verticalScrollBar_.addListener(this);
    horizontalScrollBar_.setAutoHide(false);
    verticalScrollBar_.setAutoHide(false);

    scrollModeToggleButton_.setButtonText(scrollMode_ == ScrollMode::Continuous ? LOC(kScrollContinuous) : LOC(kScrollPage));
    scrollModeToggleButton_.setLookAndFeel(&smallButtonLookAndFeel_);
    scrollModeToggleButton_.setColour(juce::TextButton::buttonColourId, UIColors::backgroundLight);
    scrollModeToggleButton_.setColour(juce::TextButton::textColourOffId, UIColors::textPrimary);
    scrollModeToggleButton_.onClick = [this] {
        if (scrollMode_ == ScrollMode::Page) {
            scrollMode_ = ScrollMode::Continuous;
            scrollModeToggleButton_.setButtonText(LOC(kScrollContinuous));
        } else {
            scrollMode_ = ScrollMode::Page;
            scrollModeToggleButton_.setButtonText(LOC(kScrollPage));
        }
        transitionActive_ = false;
        requestTransition_ = false;
        listeners_.call([isCont = (scrollMode_ == ScrollMode::Continuous)](Listener& l) {
            l.scrollModeChanged(isCont);
        });
    };
    scrollModeToggleButton_.setColour(juce::TextButton::buttonColourId, UIColors::backgroundLight);
    scrollModeToggleButton_.setColour(juce::TextButton::textColourOffId, UIColors::textPrimary);
    addAndMakeVisible(scrollModeToggleButton_);
    scrollModeToggleButton_.setTooltip(LOC(kTooltipScrollMode));

    // Time/Bars 切换按钮
    timeUnitToggleButton_.setFontHeight(11.0f);
    timeUnitToggleButton_.setButtonText(displayMode_ == TimelineDisplayMode::Time ? LOC(kTime) : "BPM");
    timeUnitToggleButton_.setTooltip(LOC(kTooltipTimeUnit));
    timeUnitToggleButton_.onClick = [this] {
        const auto nextMode = (displayMode_ == TimelineDisplayMode::Time)
            ? TimelineDisplayMode::Bars
            : TimelineDisplayMode::Time;
        setTimelineDisplayMode(nextMode);
        listeners_.call([nextMode](Listener& l) { l.timelineDisplayModeChanged(nextMode); });
    };
    addAndMakeVisible(timeUnitToggleButton_);

    commitPresentedPlayhead();

    scrollVBlankAttachment_ = std::make_unique<juce::VBlankAttachment>(
        this, [this](double timestampSec) { onScrollVBlankCallback(timestampSec); });
}

ArrangementViewComponent::~ArrangementViewComponent()
{
    stopTimer();
    scrollVBlankAttachment_.reset();
    scrollModeToggleButton_.setLookAndFeel(nullptr);
    horizontalScrollBar_.removeListener(this);
    verticalScrollBar_.removeListener(this);
}

void ArrangementViewComponent::addListener(Listener* listener)
{
    listeners_.add(listener);
}

void ArrangementViewComponent::removeListener(Listener* listener)
{
    listeners_.remove(listener);
}

void ArrangementViewComponent::commitViewportRequest(TimelineViewportRequest req)
{
    const auto resolved = TimelineViewportPolicy::resolve(req);
    if (req.kind == TimelineViewportRequest::Kind::Zoom
        && resolved.pixelsPerSecond == camera_.pixelsPerSecond)
        return;
    activateTimelineCamera(resolved);
}

void ArrangementViewComponent::activateTimelineCamera(TimelineViewportCamera camera)
{
    cancelTilePreparation();
    transitionActive_ = false;
    requestTransition_ = false;
    camera_ = camera;

    rebuildTimelineCoverage();

    updateScrollBars();
    repaint();

    listeners_.call([](Listener& l) { l.arrangementViewportChanged(); });
}

void ArrangementViewComponent::cancelTilePreparation() noexcept
{
    stopTimer();
    playbackCoveragePreparationActive_ = false;
}

static juce::Rectangle<int64_t> retainedSurfaceTiles(const juce::Image& surface,
                                                       juce::Rectangle<int> viewport,
                                                       int64_t originPx, int scrollY)
{
    if (!surface.isValid() || viewport.isEmpty())
        return {};

    // Tile coordinates and the retained raster origin are logical pixels. The
    // image dimensions include render scale and may be rounded up by one texel.
    constexpr int width = TimelineCompositeCache::kTileWidthPx;
    constexpr int height = TimelineCompositeCache::kWorldTileHeight;
    const auto left = originPx / width;
    const auto top = scrollY / height;
    return {left, top, (originPx + viewport.getWidth() - 1) / width - left + 1,
                       (scrollY + viewport.getHeight() - 1) / height - top + 1};
}

void ArrangementViewComponent::timerCallback()
{
    if (playbackCoveragePreparationActive_) {
        const auto bg = makeBackgroundSignature();
        const auto fg = makeForegroundSignature();
        if (!(bg == playbackPrepareBgSignature_) || !(fg == playbackPrepareFgSignature_)) {
            playbackPrepareBgSignature_ = bg;
            playbackPrepareFgSignature_ = fg;
            playbackPrepareNextTile_ = playbackPrepareFirstTile_;
            playbackPrepareNextRow_ = playbackPrepareFirstRow_;
        }
        const auto* ready = compositeCache_.findTile({playbackPrepareNextTile_, playbackPrepareNextRow_});
        if (ready && ready->hasBackgroundFor(bg) && ready->hasForegroundFor(fg)) {
            if (++playbackPrepareNextRow_ > playbackPrepareLastRow_) {
                playbackPrepareNextRow_ = playbackPrepareFirstRow_;
                ++playbackPrepareNextTile_;
            }
        }
        if (playbackPrepareNextTile_ > playbackPrepareLastTile_) {
            const bool surfaceSignatureChanged = !(bg == lastBgSignature_)
                || !(fg == lastFgSignature_);
            compositeCache_.prepare(bg, fg, playbackPrepareFirstTile_, playbackPrepareLastTile_,
                playbackPrepareFirstRow_, playbackPrepareLastRow_,
                [this](juce::Graphics& g, juce::Rectangle<int> b, TimelineCompositeCache::TileKey k) { buildCompositeBackground(g, b, k); },
                [this](juce::Graphics& g, juce::Rectangle<int> b, TimelineCompositeCache::TileKey k) { buildCompositeForeground(g, b, k); },
                retainedSurfaceTiles(viewportSurface_, getContentViewportBounds(), surfaceOriginPx_, verticalScrollOffset_));
            lastBgSignature_ = bg;
            lastFgSignature_ = fg;
            if (surfaceSignatureChanged) {
                const double tileDuration = static_cast<double>(TimelineCompositeCache::kTileWidthPx)
                    / camera_.pixelsPerSecond;
                const int64_t firstVisibleTile = std::max<int64_t>(0,
                    static_cast<int64_t>(std::floor(camera_.visibleStartSeconds / tileDuration)));
                const double visibleEnd = camera_.visibleStartSeconds
                    + getVisibleViewportWidth() / camera_.pixelsPerSecond;
                const int64_t lastVisibleTile = static_cast<int64_t>(std::floor(
                    (visibleEnd - 1e-9) / tileDuration));
                surfaceRebuildFromReadyTiles(firstVisibleTile, lastVisibleTile);
                repaint();
            }
            playbackCoveragePreparationActive_ = false;
            stopTimer();
            return;
        }
        compositeCache_.prepareTile(bg, fg, {playbackPrepareNextTile_, playbackPrepareNextRow_},
            [this](juce::Graphics& g, juce::Rectangle<int> b, TimelineCompositeCache::TileKey k) { buildCompositeBackground(g, b, k); },
            [this](juce::Graphics& g, juce::Rectangle<int> b, TimelineCompositeCache::TileKey k) { buildCompositeForeground(g, b, k); });
        if (++playbackPrepareNextRow_ > playbackPrepareLastRow_) {
            playbackPrepareNextRow_ = playbackPrepareFirstRow_;
            ++playbackPrepareNextTile_;
        }
        startTimer(kTilePreparationFrameMs);
        return;
    }
}

juce::Rectangle<int> ArrangementViewComponent::timeAxisRect() const noexcept
{
    const auto vp = getContentViewportBounds();
    return { kArrangementContentStartX, 0, vp.getWidth(), rulerHeight_ + vp.getHeight() };
}

juce::Rectangle<float> ArrangementViewComponent::surfaceDestination() const
{
    const auto axis = getContentViewportBounds().toFloat();
    const auto cameraOrigin = static_cast<int64_t>(std::llround(camera_.visibleStartSeconds * camera_.pixelsPerSecond));
    if (surfaceOriginPx_ == cameraOrigin)
        return axis;

    const double originAtCameraScale = static_cast<double>(surfaceOriginPx_)
        * (camera_.pixelsPerSecond / surfacePps_);
    const float surfaceX = static_cast<float>(axis.getX() + originAtCameraScale
        - camera_.visibleStartSeconds * camera_.pixelsPerSecond);
    return {surfaceX, axis.getY(), viewportSurface_.getWidth() / renderScale_, viewportSurface_.getHeight() / renderScale_};
}

void ArrangementViewComponent::surfaceInvalidate()
{
    viewportSurface_ = juce::Image();
    surfaceOriginPx_ = 0;
    surfacePps_ = 0.0;
}

void ArrangementViewComponent::surfaceRebuildFromReadyTiles(int64_t firstTimeTile, int64_t lastTimeTile)
{
    if (renderScale_ <= 0.0f) return;

    const auto rect = getContentViewportBounds();
    const int sw = rect.getWidth();
    const int sh = rect.getHeight();
    if (sw <= 0 || sh <= 0) return;

    const double pps = camera_.pixelsPerSecond;
    if (pps <= 0.0) return;

    // 位图物理尺寸 = ceil(逻辑尺寸 × 有效倍率)；离屏 Graphics 施加同一倍率后继续用逻辑坐标绘制
    viewportSurface_ = juce::Image(
        juce::Image::ARGB,
        static_cast<int>(std::ceil(static_cast<float>(sw) * renderScale_)),
        static_cast<int>(std::ceil(static_cast<float>(sh) * renderScale_)),
        true);
    surfaceOriginPx_ = static_cast<int64_t>(std::llround(camera_.visibleStartSeconds * pps));
    surfacePps_ = pps;

    composeSurface(firstTimeTile, lastTimeTile, juce::RectangleList<int>(viewportSurface_.getBounds()),
                   processor_.getStandaloneArrangement()->getSelectedPlacements());
}

juce::RectangleList<int> ArrangementViewComponent::placementRegions(const PlacementKeys& keys) const
{
    juce::RectangleList<int> regions;
    const int trackHeight = processor_.getTrackHeight();
    for (const auto& key : keys) {
        StandaloneArrangement::Placement placement;
        if (!getStandalonePlacementById(processor_, key.trackId, key.placementId, placement))
            continue;

        // Use the shell raster, not the more inset hit-test bounds. Cover the tile-local
        // rounding boundary and the neighbouring texel sampled at fractional scales.
        const auto bounds = clipRasterBounds(placement, 0.0, surfacePps_, surfaceOriginPx_,
                                             key.trackId * trackHeight - verticalScrollOffset_, trackHeight);
        const auto physical = (bounds.expanded(1, 0).toFloat() * renderScale_).getSmallestIntegerContainer();
        regions.add(physical.expanded(1).getIntersection(viewportSurface_.getBounds()));
    }
    return regions;
}

void ArrangementViewComponent::composeSurface(int64_t firstTimeTile, int64_t lastTimeTile,
                                              juce::RectangleList<int> dirty, const PlacementKeys& selected)
{
    const auto rect = getContentViewportBounds();
    constexpr int width = TimelineCompositeCache::kTileWidthPx;
    constexpr int height = TimelineCompositeCache::kWorldTileHeight;
    const int firstRow = verticalScrollOffset_ / height;
    const int lastRow = (verticalScrollOffset_ + rect.getHeight() - 1) / height;
    const auto scale = juce::AffineTransform::scale(renderScale_);

    // Partition in physical pixels before scaling: adjacent regions must composite exactly once.
    auto selectedArea = placementRegions(selected);
    selectedArea.clipTo(dirty);
    dirty.subtract(selectedArea);
    const auto drawTiles = [&](const juce::RectangleList<int>& area, bool drawSelection) {
        if (area.isEmpty())
            return;
        juce::Graphics g(viewportSurface_);
        g.reduceClipRegion(area);
        g.addTransform(scale);
        if (themeBackdrop_.isValid())
            g.drawImage(themeBackdrop_, -rect.getX(), -rect.getY(), getWidth(), getHeight(),
                        0, 0, themeBackdrop_.getWidth(), themeBackdrop_.getHeight(), false);

        for (int64_t tt = firstTimeTile; tt <= lastTimeTile; ++tt) {
            for (int row = firstRow; row <= lastRow; ++row) {
                const int x = static_cast<int>(tt * width - surfaceOriginPx_);
                const int y = row * height - verticalScrollOffset_;
                const auto tile = juce::Rectangle<int>(x, y, width, height);
                const auto physical = (tile.toFloat() * renderScale_).getSmallestIntegerContainer();
                if (!area.intersectsRectangle(physical))
                    continue;
                const TimelineCompositeCache::TileKey key{tt, row};
                const auto* entry = compositeCache_.findTile(key);
                if (!entry)
                    continue;
                const auto blit = [&](const juce::Image& image) {
                    g.drawImage(image, x, y, width, height, 0, 0, image.getWidth(), image.getHeight(), false);
                };
                blit(entry->background);
                if (!drawSelection) {
                    blit(entry->foreground);
                    continue;
                }

                // Rasterise only intersecting clips in original z-order. Keep the same ARGB
                // intermediate as the cached foreground so translucent shells blend identically.
                juce::Image scratch(juce::Image::ARGB, entry->foreground.getWidth(), entry->foreground.getHeight(), true);
                {
                    juce::Graphics fg(scratch);
                    juce::RectangleList<int> local;
                    for (const auto& r : area)
                        local.add(r.translated(-physical.getX(), -physical.getY()).expanded(2));
                    fg.reduceClipRegion(local);
                    fg.addTransform(scale);
                    buildCompositeForeground(fg, {0, 0, width, height}, key, selected);
                }
                blit(scratch);
            }
        }
    };
    drawTiles(dirty, false);
    drawTiles(selectedArea, true);
}

void ArrangementViewComponent::surfaceScrollAndFillExposed(int64_t newOriginPx, int64_t firstTimeTile, int64_t lastTimeTile)
{
    if (renderScale_ <= 0.0f) return;

    const auto rect = getContentViewportBounds();
    const int sw = rect.getWidth();
    const int sh = rect.getHeight();
    if (sw <= 0 || sh <= 0) return;

    if (!viewportSurface_.isValid()) {
        surfaceRebuildFromReadyTiles(firstTimeTile, lastTimeTile);
        return;
    }

    const int64_t deltaPx = newOriginPx - surfaceOriginPx_;
    const int absDelta = static_cast<int>(std::llabs(deltaPx));
    if (absDelta >= sw) {
        surfaceRebuildFromReadyTiles(firstTimeTile, lastTimeTile);
        return;
    }

    // clear/moveImageSection 区域转换到物理像素；保留原有增量滚动算法。
    // 位移量按物理像素网格新旧原点之差计算（含分数倍率相位），避免累计漂移。
    const int physW = viewportSurface_.getWidth();
    const int physH = viewportSurface_.getHeight();
    const int64_t oldPhysOrigin = static_cast<int64_t>(
        std::llround(static_cast<double>(surfaceOriginPx_) * renderScale_));
    const int64_t newPhysOrigin = static_cast<int64_t>(
        std::llround(static_cast<double>(newOriginPx) * renderScale_));
    const int physDelta = static_cast<int>(std::llabs(newPhysOrigin - oldPhysOrigin));
    if (physDelta >= physW) {
        surfaceRebuildFromReadyTiles(firstTimeTile, lastTimeTile);
        return;
    }

    const auto bgSig = makeBackgroundSignature();
    const auto fgSig = makeForegroundSignature();
    const int visibleTop = verticalScrollOffset_ / TimelineCompositeCache::kWorldTileHeight;
    const int visibleBottom = (verticalScrollOffset_ + sh - 1) / TimelineCompositeCache::kWorldTileHeight;
    for (int64_t tile = firstTimeTile; tile <= lastTimeTile; ++tile)
        for (int row = visibleTop; row <= visibleBottom; ++row) {
            const auto* entry = compositeCache_.findTile({tile, row});
            if (!entry || !entry->hasBackgroundFor(bgSig) || !entry->hasForegroundFor(fgSig))
                return;
        }

    if (deltaPx > 0) {
        viewportSurface_.moveImageSection(0, 0, physDelta, 0, physW - physDelta, physH);
        viewportSurface_.clear({physW - physDelta, 0, physDelta, physH}, juce::Colours::transparentBlack);
    } else if (deltaPx < 0) {
        viewportSurface_.moveImageSection(physDelta, 0, 0, 0, physW - physDelta, physH);
        viewportSurface_.clear({0, 0, physDelta, physH}, juce::Colours::transparentBlack);
    }

    const juce::Rectangle<int> exposed(deltaPx > 0 ? physW - physDelta : 0, 0, physDelta, physH);
    surfaceOriginPx_ = newOriginPx;
    composeSurface(firstTimeTile, lastTimeTile, juce::RectangleList<int>(exposed),
                   processor_.getStandaloneArrangement()->getSelectedPlacements());
}

void ArrangementViewComponent::rebuildTimelineCoverage()
{
    const int contentViewportWidth = getVisibleViewportWidth();
    const double tileDuration = static_cast<double>(TimelineCompositeCache::kTileWidthPx) / camera_.pixelsPerSecond;
    const double visibleStart = camera_.visibleStartSeconds;
    const double visibleEnd = visibleStart + contentViewportWidth / camera_.pixelsPerSecond;

    if (playHeadState_.isPlaying.load(std::memory_order_relaxed)) {
        const double viewportDur = contentViewportWidth / camera_.pixelsPerSecond;
        constexpr int kMaxAheadTiles = 16;
        const double ahead = std::min(6.0 * viewportDur, kMaxAheadTiles * tileDuration);
        tileCoverageStartSeconds_ = std::max(0.0,
            std::floor((visibleStart - 2.0 * tileDuration) / tileDuration) * tileDuration);
        tileCoverageEndSeconds_ = std::ceil((visibleEnd + ahead) / tileDuration) * tileDuration;
    } else {
        tileCoverageStartSeconds_ = std::max(0.0,
            std::floor((visibleStart - tileDuration) / tileDuration) * tileDuration);
        tileCoverageEndSeconds_ = std::ceil((visibleEnd + tileDuration) / tileDuration) * tileDuration;
    }

    prepareCoverageCompositeTiles();

    const int64_t firstTimeTile = std::max<int64_t>(0,
        static_cast<int64_t>(std::floor(visibleStart / tileDuration)));
    const int64_t lastTimeTile = static_cast<int64_t>(
        std::floor((visibleEnd - 1.0e-9) / tileDuration));

    surfaceRebuildFromReadyTiles(firstTimeTile, lastTimeTile);
}

void ArrangementViewComponent::invalidateStableScene()
{
    cancelTilePreparation();
    rebuildContentMetrics();
    updateScrollBars();
    rebuildTimelineCoverage();
    repaint();
}

void ArrangementViewComponent::setTimelineDisplayMode(TimelineDisplayMode mode)
{
    if (displayMode_ == mode) return;
    cancelTilePreparation();
    displayMode_ = mode;
    timeUnitToggleButton_.setButtonText(displayMode_ == TimelineDisplayMode::Time ? LOC(kTime) : "BPM");
    // Only background changed (grid + ruler), no metric rebuild needed
    rebuildTimelineCoverage();
    repaint();
}

void ArrangementViewComponent::refreshLocalizedText()
{
    scrollModeToggleButton_.setButtonText(scrollMode_ == ScrollMode::Continuous
        ? LOC(kScrollContinuous)
        : LOC(kScrollPage));
    timeUnitToggleButton_.setButtonText(displayMode_ == TimelineDisplayMode::Time
        ? LOC(kTime)
        : "BPM");
}

void ArrangementViewComponent::rebuildThemeBackdrop()
{
    if (renderScale_ <= 0.0f) return;

    const auto bounds = getLocalBounds();
    const int w = bounds.getWidth();
    const int h = bounds.getHeight();
    if (w <= 0 || h <= 0) return;

    // 位图物理尺寸 = ceil(逻辑尺寸 × 有效倍率)；离屏 Graphics 施加同一倍率后继续用逻辑坐标绘制
    themeBackdrop_ = juce::Image(
        juce::Image::ARGB,
        static_cast<int>(std::ceil(static_cast<float>(w) * renderScale_)),
        static_cast<int>(std::ceil(static_cast<float>(h) * renderScale_)),
        true);
    juce::Graphics g(themeBackdrop_);
    g.addTransform(juce::AffineTransform::scale(renderScale_));

    const auto themeId = UIColors::currentThemeId();
    const auto bf = bounds.toFloat();
    if (themeId == ThemeId::Aurora)
        UIColors::fillAuroraTimelineBackground(g, bf, 0.0f);
    else if (themeId == ThemeId::BlueBreeze)
        UIColors::fillMistedTimelineField(g, bf, 0.0f);
    else if (themeId == ThemeId::Overdose)
        UIColors::fillOverdoseEditorBackground(g, bf, 0.0f);
    else if (themeId == ThemeId::DarkBlueGrey)
        UIColors::fillSoothe2SpectrumBackground(g, bf, 0.0f);
    else
        g.fillAll(UIColors::rollBackground);
}

void ArrangementViewComponent::preparePlaybackCoverage()
{
    const int width = getVisibleViewportWidth();
    const double pps = camera_.pixelsPerSecond;
    if (width <= 0 || pps <= 0.0)
        return;

    const double visibleStart = camera_.visibleStartSeconds;
    const double visibleDuration = width / pps;
    const double visibleEnd = visibleStart + visibleDuration;
    const double tileDuration = static_cast<double>(TimelineCompositeCache::kTileWidthPx) / pps;
    constexpr int kMaxAheadTiles = 16;
    const double ahead = std::min(6.0 * visibleDuration, kMaxAheadTiles * tileDuration);

    tileCoverageStartSeconds_ = std::max(0.0,
        std::floor((visibleStart - 2.0 * tileDuration) / tileDuration) * tileDuration);
    tileCoverageEndSeconds_ = std::ceil((visibleEnd + ahead) / tileDuration) * tileDuration;
    prepareCoverageCompositeTiles();
    if (!viewportSurface_.isValid()) {
        const int64_t firstTimeTile = std::max<int64_t>(0,
            static_cast<int64_t>(std::floor(camera_.visibleStartSeconds / tileDuration)));
        const int64_t lastTimeTile = static_cast<int64_t>(
            std::floor((camera_.visibleStartSeconds + visibleDuration) / tileDuration));
        surfaceRebuildFromReadyTiles(firstTimeTile, lastTimeTile);
    }
}

void ArrangementViewComponent::requestContentRedraw()
{
    // 内容变化只失效受影响的瓦片（由 rebuildContentMetrics 内的内容修订判断驱动），
    // 不取消瓦片准备、不重建滚动条之外的全场景状态。
    rebuildContentMetrics();
    updateScrollBars();
    rebuildTimelineCoverage();
    repaint();
}

void ArrangementViewComponent::requestThemeRedraw()
{
    rebuildThemeBackdrop();
    invalidateStableScene();
}

TimelineViewportRequest ArrangementViewComponent::makeViewportRequest(
    TimelineViewportRequest::Kind kind,
    double targetTime,
    double anchorViewportX,
    double pps) const
{
    TimelineViewportRequest req;
    req.kind = kind;
    req.viewKind = TimelineViewportRequest::ViewKind::Arrangement;
    req.targetTime = targetTime;
    req.currentVisibleStartSeconds = camera_.visibleStartSeconds;
    req.anchorViewportX = anchorViewportX;
    req.viewportWidth = getVisibleViewportWidth();
    req.pixelsPerSecond = pps;
    return req;
}

void ArrangementViewComponent::setVerticalScrollOffset(int offset)
{
    cancelTilePreparation();
    // 计算最大滚动偏移（可见轨道高度 + ruler高度 - 可见高度）
    const int totalContentHeight = rulerHeight_ + visibleTrackCount_ * processor_.getTrackHeight();
    const int visibleHeight = getHeight() - UIColors::scrollBarThickness;
    const int maxScrollOffset = juce::jmax(0, totalContentHeight - visibleHeight);
    
    // 闄愬埗婊氬姩鑼冨洿 [0, maxScrollOffset]
    const int newOffset = juce::jlimit(0, maxScrollOffset, offset);
    if (newOffset == verticalScrollOffset_) {
        return;
    }

    verticalScrollOffset_ = newOffset;
    verticalScrollBar_.setCurrentRangeStart(newOffset, juce::dontSendNotification);

    prepareCoverageCompositeTiles();
    const double pps = camera_.pixelsPerSecond;
    const double tileDuration = TimelineCompositeCache::kTileWidthPx / pps;
    const int64_t firstTimeTile = std::max<int64_t>(0,
        static_cast<int64_t>(std::floor(camera_.visibleStartSeconds / tileDuration)));
    const int64_t lastTimeTile = static_cast<int64_t>(
        std::floor((camera_.visibleStartSeconds + getVisibleViewportWidth() / pps) / tileDuration));
    surfaceRebuildFromReadyTiles(firstTimeTile, lastTimeTile);
    repaint();
}

void ArrangementViewComponent::setVisibleTrackCount(int count)
{
    visibleTrackCount_ = juce::jlimit(1, OpenTuneAudioProcessor::MAX_TRACKS, count);
    // Re-clamp scroll offset for new track count
    const int totalContentHeight = rulerHeight_ + visibleTrackCount_ * processor_.getTrackHeight();
    const int visibleHeight = getHeight() - UIColors::scrollBarThickness;
    const int maxScrollOffset = juce::jmax(0, totalContentHeight - visibleHeight);
    verticalScrollOffset_ = juce::jlimit(0, maxScrollOffset, verticalScrollOffset_);
    updateScrollBars();
    invalidateStableScene();
}

void ArrangementViewComponent::resized()
{
    cancelTilePreparation();
    auto bounds = getLocalBounds();
    horizontalScrollBar_.setBounds(bounds.removeFromBottom(UIColors::scrollBarThickness));
    verticalScrollBar_.setBounds(bounds.removeFromRight(UIColors::scrollBarThickness));

    // Position toggle buttons in top right of ruler
    // 历史布局：timeUnit 在左，scrollMode 在右，间距 5，y=5，btnW=50，btnH=20
    int btnW = 50;
    int btnH = 20;
    int spacing = 5;
    int scrollModeX = getWidth() - spacing - btnW;
    int timeUnitX = scrollModeX - spacing - btnW;

    timeUnitToggleButton_.setBounds(timeUnitX, 5, btnW, btnH);
    scrollModeToggleButton_.setBounds(scrollModeX, 5, btnW, btnH);

    updateScrollBars();
    rebuildThemeBackdrop();
    rebuildTimelineCoverage();
    // Import drop preview highlight (transient, UI-only)

    timeUnitToggleButton_.toFront(false);
    scrollModeToggleButton_.toFront(false);
    repaint();
}

void ArrangementViewComponent::scrollBarMoved(juce::ScrollBar* scrollBar, double newRangeStart)
{
    if (scrollBar == &horizontalScrollBar_)
    {
        const auto req = makeViewportRequest(
            TimelineViewportRequest::Kind::Manual,
            newRangeStart,
            0.0,
            camera_.pixelsPerSecond);
        commitViewportRequest(req);
    }
    else if (scrollBar == &verticalScrollBar_)
    {
        setVerticalScrollOffset(static_cast<int>(newRangeStart));
        // 通知监听器垂直滚动偏移变化（用于同步TrackPanel）
        listeners_.call([this](Listener& l) { l.verticalScrollChanged(verticalScrollOffset_); });
        }
}

int ArrangementViewComponent::getTotalContentWidth() const
{
    return juce::jmax(contentMetrics_.totalContentWidthPx,
                      makeViewMapper().timeToX(kArrangementDefaultSpanSeconds));
}

void ArrangementViewComponent::updateScrollBars()
{
    const int visibleWidth = getVisibleViewportWidth();
    const double pps = camera_.pixelsPerSecond;
    const double visibleDuration = static_cast<double>(visibleWidth) / pps;
    const double contentEndSeconds = contentMetrics_.maxEndTimeSeconds + visibleDuration;

    horizontalScrollBar_.setRangeLimits(0.0, contentEndSeconds, juce::dontSendNotification);
    horizontalScrollBar_.setCurrentRange(camera_.visibleStartSeconds, visibleDuration, juce::dontSendNotification);

    const int totalTrackHeight = rulerHeight_ + visibleTrackCount_ * processor_.getTrackHeight();
    const int visibleHeight = getHeight() - UIColors::scrollBarThickness;
    verticalScrollBar_.setRangeLimits(
        0.0, static_cast<double>(totalTrackHeight), juce::dontSendNotification);
    verticalScrollBar_.setCurrentRange(
        static_cast<double>(verticalScrollOffset_),
        static_cast<double>(visibleHeight),
        juce::dontSendNotification);
}

int ArrangementViewComponent::getVisibleViewportWidth() const
{
    return juce::jmax(1,
                      getWidth() - UIColors::scrollBarThickness - kArrangementContentStartX);
}

juce::Rectangle<int> ArrangementViewComponent::getContentViewportBounds() const
{
    return { kArrangementContentStartX,
             rulerHeight_,
             getVisibleViewportWidth(),
             juce::jmax(0, getHeight() - rulerHeight_ - UIColors::scrollBarThickness) };
}

void ArrangementViewComponent::rebuildContentMetrics()
{
    double maxEndTime = kArrangementDefaultSpanSeconds;
    uint64_t revision = 1469598103934665603ull;

    for (int trackId = 0; trackId < OpenTuneAudioProcessor::MAX_TRACKS; ++trackId) {
        const int placementCount = getStandalonePlacementCount(processor_, trackId);
        revision = hashCombine(revision, static_cast<uint64_t>(trackId + 1));
        revision = hashCombine(revision, static_cast<uint64_t>(placementCount + 1));

        // Include track colour in revision (content tile renders with track colour)
        if (auto* arr = processor_.getStandaloneArrangement()) {
            revision = hashCombine(revision, static_cast<uint64_t>(arr->getTrackColour(trackId).getARGB()));
        }

        for (int placementIndex = 0; placementIndex < placementCount; ++placementIndex) {
            StandaloneArrangement::Placement placement;
            if (!getStandalonePlacementByIndex(processor_, trackId, placementIndex, placement))
                continue;

            maxEndTime = juce::jmax(maxEndTime,
                                    placement.timelineEndSeconds() + kArrangementTrailingPaddingSeconds);
            revision = hashCombine(revision, placement.placementId);
            revision = hashCombine(revision, placement.contentKey.objectId);
            {
                int64_t bits;
                std::memcpy(&bits, &placement.timelineStartSeconds, sizeof(bits));
                revision = hashCombine(revision, static_cast<uint64_t>(bits));
            }
            {
                int64_t bits;
                std::memcpy(&bits, &placement.durationSeconds, sizeof(bits));
                revision = hashCombine(revision, static_cast<uint64_t>(bits));
            }
            {
                int64_t bits;
                std::memcpy(&bits, &placement.clipInSeconds, sizeof(bits));
                revision = hashCombine(revision, static_cast<uint64_t>(bits));
            }
            {
                const double gain = static_cast<double>(placement.gain);
                int64_t bits;
                std::memcpy(&bits, &gain, sizeof(bits));
                revision = hashCombine(revision, static_cast<uint64_t>(bits));
            }
            {
                int64_t bits;
                std::memcpy(&bits, &placement.fadeInDuration, sizeof(bits));
                revision = hashCombine(revision, static_cast<uint64_t>(bits));
            }
            {
                int64_t bits;
                std::memcpy(&bits, &placement.fadeOutDuration, sizeof(bits));
                revision = hashCombine(revision, static_cast<uint64_t>(bits));
            }
            // Include placement name in revision (content tile renders label)
            revision = hashCombine(revision, static_cast<uint64_t>(placement.name.hashCode()));
        }
    }

    // 场景版本只描述内容/排列状态；波形构建进度是独立运行时事实，不进入该修订。
    const bool contentChanged = revision != contentMetrics_.contentRevision;
    contentMetrics_.contentRevision = revision;
    contentMetrics_.maxEndTimeSeconds = maxEndTime;
    contentMetrics_.totalContentWidthPx = makeViewMapper().timeToX(maxEndTime);

    if (contentChanged)
        syncWaveformSources();
}

// ============================================================================
// Composite cache pipeline (new) — 双平面：background=轨道底色+网格，foreground=片段+波形
// ============================================================================

BackgroundGenerationSignature ArrangementViewComponent::makeBackgroundSignature() const
{
    BackgroundGenerationSignature sig;
    sig.pixelsPerSecond = camera_.pixelsPerSecond;
    sig.renderScale = renderScale_;
    sig.trackHeight = processor_.getTrackHeight();
    sig.visibleTrackCount = visibleTrackCount_;
    sig.themeId = static_cast<int>(UIColors::currentThemeId());
    sig.displayMode = displayMode_;
    sig.tempo = processor_.getBpm();
    sig.timeSigNumerator = processor_.getTimeSigNumerator();
    sig.timeSigDenominator = processor_.getTimeSigDenominator();
    return sig;
}

ForegroundGenerationSignature ArrangementViewComponent::makeForegroundSignature() const
{
    ForegroundGenerationSignature sig;
    sig.pixelsPerSecond = camera_.pixelsPerSecond;
    sig.renderScale = renderScale_;
    sig.trackHeight = processor_.getTrackHeight();
    // 场景级栅格状态（主题影响片段描边/波形配色）；内容与波形进度走定向瓦片失效。
    sig.sceneRevision = static_cast<uint64_t>(UIColors::currentThemeId());
    return sig;
}

void ArrangementViewComponent::buildCompositeBackground(
    juce::Graphics& g,
    juce::Rectangle<int> tileBounds,
    TimelineCompositeCache::TileKey key)
{
    const double tileDuration = static_cast<double>(TimelineCompositeCache::kTileWidthPx)
        / camera_.pixelsPerSecond;
    const double tileStartSec = key.timeTile * tileDuration;
    const double tileEndSec = tileStartSec + tileDuration;
    const int worldTopY = key.vertRow * TimelineCompositeCache::kWorldTileHeight;

    const auto themeId = UIColors::currentThemeId();
    const int trackHeight = processor_.getTrackHeight();

    // 1. Track lanes
    {
        const int visibleTracks = juce::jmax(1, visibleTrackCount_);
        const int firstTrack = std::max(0, worldTopY / trackHeight);
        const int lastTrack = std::min(visibleTracks,
            (worldTopY + tileBounds.getHeight() + trackHeight - 1) / trackHeight);
        for (int trackId = firstTrack; trackId < lastTrack; ++trackId) {
            const int trackCanvasY = trackId * trackHeight;
            const float laneY = static_cast<float>(trackCanvasY - worldTopY);
            auto lane = juce::Rectangle<float>(0.0f, laneY,
                                               static_cast<float>(tileBounds.getWidth()),
                                               static_cast<float>(trackHeight));
            if (lane.getBottom() < 0.0f || lane.getY() > tileBounds.getHeight()) continue;

            const auto laneFill = themeId == ThemeId::Aurora
                ? ((trackId % 2 == 0) ? UIColors::glassSurface.withAlpha(0.055f) : UIColors::pianoRollLane.withAlpha(0.030f))
                : ((trackId % 2 == 0) ? UIColors::pianoRollLane.withAlpha(0.060f) : UIColors::glassSurface.withAlpha(0.022f));
            g.setColour(laneFill);
            g.fillRect(lane);
            const auto separatorColour = themeId == ThemeId::DarkBlueGrey
                ? UIColors::textSecondary.withAlpha(0.10f)
                : (themeId == ThemeId::Aurora ? UIColors::gridLine : UIColors::pianoRollGrid)
                    .withAlpha(themeId == ThemeId::Aurora ? 0.026f : 0.036f);
            g.setColour(separatorColour);
            g.drawHorizontalLine(juce::roundToInt(lane.getBottom()), lane.getX(), lane.getRight());
        }
    }

    // 2. Grid lines
    RenderParams gridParams;
    gridParams.visibleStartSeconds = tileStartSec;
    gridParams.visibleEndSeconds = tileEndSec;
    gridParams.pixelsPerSecond = camera_.pixelsPerSecond;
    gridParams.displayMode = displayMode_;
    gridParams.tempo = processor_.getBpm();
    gridParams.timeSigNumerator = processor_.getTimeSigNumerator();
    gridParams.timeSigDenominator = processor_.getTimeSigDenominator();
    gridParams.themeId = static_cast<int>(themeId);
    gridParams.pixelsPerSemitone = 0.0f;
    gridParams.worldTopY = static_cast<float>(worldTopY);
    gridParams.rulerHeight = 0;
    gridParams.viewportWidth = tileBounds.getWidth();
    gridParams.viewportHeight = tileBounds.getHeight();
    gridParams.viewKind = "arrangement";
    TimelineLayerComposer::drawGridLines(g, gridParams);
}

void ArrangementViewComponent::buildCompositeForeground(
    juce::Graphics& g,
    juce::Rectangle<int> tileBounds,
    TimelineCompositeCache::TileKey key,
    const PlacementKeys& selected)
{
    const double tileDuration = static_cast<double>(TimelineCompositeCache::kTileWidthPx)
        / camera_.pixelsPerSecond;
    const double tileStartSec = key.timeTile * tileDuration;
    const double tileEndSec = tileStartSec + tileDuration;
    const int worldTopY = key.vertRow * TimelineCompositeCache::kWorldTileHeight;

    const int trackHeight = processor_.getTrackHeight();

    // Content layer: clips + waveform
    const ArrangementVerticalWindow vwin{trackHeight, worldTopY, tileBounds.getHeight()};
    auto& arrangement = *processor_.getStandaloneArrangement();
    auto clips = collectVisibleArrangementClips(arrangement, processor_, tileStartSec, tileEndSec, vwin, camera_.pixelsPerSecond,
        tileBounds.getWidth(), g, [&selected](int trackId, uint64_t placementId) {
            return selected.count({trackId, placementId}) != 0;
        });
    // A completed mip level is immutable while finer levels build. Keep just the
    // level number (including -1 for no waveform) with the pixels that used it.
    // Playback can publish different tiles at different points in that build.
    if (selected.empty()) {
        auto& levels = compositeCache_.beginForegroundWaveformLevels(key);
        for (auto& clip : clips) {
            const auto* mipmap = waveformMipmapCache_.get(clip.contentKey);
            const auto snapshot = processor_.getContentSnapshot(clip.contentKey);
            const int level = mipmap && snapshot && !mipmap->isSourceChanged(snapshot->audioBuffer)
                ? mipmap->selectBestLevelIndex(clip.pixelsPerSecond) : -1;
            levels[clip.contentKey] = level;
            clip.publishedWaveformLevel = level;
        }
    } else {
        const auto& levels = compositeCache_.findTile(key)->foregroundWaveformLevels;
        for (auto& clip : clips) {
            const auto it = levels.find(clip.contentKey);
            clip.publishedWaveformLevel = it != levels.end() ? it->second : -1;
        }
    }
    paintHistoricalArrangementClips(g, clips, waveformMipmapCache_);
}

void ArrangementViewComponent::prepareCoverageCompositeTiles()
{
    if (renderScale_ <= 0.0f) return;

    const auto bgSig = makeBackgroundSignature();
    const auto fgSig = makeForegroundSignature();
    const double tileDuration = TimelineCompositeCache::kTileWidthPx / bgSig.pixelsPerSecond;

    const int64_t firstTimeTile = std::max(0LL,
        static_cast<int64_t>(std::floor(tileCoverageStartSeconds_ / tileDuration)));
    const int64_t lastTimeTile = static_cast<int64_t>(
        std::floor((tileCoverageEndSeconds_ - 1e-9) / tileDuration));

    const int vpHeight = getContentViewportBounds().getHeight();
    const float visibleTopY = static_cast<float>(verticalScrollOffset_);
    const float visibleBottomY = visibleTopY + static_cast<float>(vpHeight);
    const int firstVertRow = static_cast<int>(std::floor(
        visibleTopY / static_cast<float>(TimelineCompositeCache::kWorldTileHeight)));
    const int lastVertRow = static_cast<int>(std::ceil(
        visibleBottomY / static_cast<float>(TimelineCompositeCache::kWorldTileHeight))) - 1;
    const int totalTrackHeight = rulerHeight_ + visibleTrackCount_ * processor_.getTrackHeight();
    const int requiredHeight = std::max(totalTrackHeight, static_cast<int>(visibleBottomY));
    const int totalRows = (requiredHeight + TimelineCompositeCache::kWorldTileHeight - 1)
        / TimelineCompositeCache::kWorldTileHeight;
    const int effFirst = std::max(0, firstVertRow - 1);
    const int effLast = std::min(totalRows - 1, lastVertRow + 1);

    compositeCache_.prepare(bgSig, fgSig, firstTimeTile, lastTimeTile, effFirst, effLast,
        [this](juce::Graphics& g, juce::Rectangle<int> b, TimelineCompositeCache::TileKey k) {
            buildCompositeBackground(g, b, k);
        },
        [this](juce::Graphics& g, juce::Rectangle<int> b, TimelineCompositeCache::TileKey k) {
            buildCompositeForeground(g, b, k);
        },
        retainedSurfaceTiles(viewportSurface_, getContentViewportBounds(), surfaceOriginPx_, verticalScrollOffset_));

    // Record published tile signatures for the next update
    lastBgSignature_ = bgSig;
    lastFgSignature_ = fgSig;
}

int ArrangementViewComponent::absoluteTimeToViewportX(double seconds) const
{
    return makeViewMapper().timeToX(seconds);
}

double ArrangementViewComponent::viewportXToAbsoluteTime(int x) const
{
    return makeViewMapper().xToTime(x);
}

juce::Rectangle<int> ArrangementViewComponent::getTrackLaneBounds(int trackId) const
{
    auto bounds = getLocalBounds().withTrimmedTop(rulerHeight_);
    bounds.removeFromRight(UIColors::scrollBarThickness); // Reserve space for vertical scrollbar
    bounds.removeFromBottom(UIColors::scrollBarThickness); // Reserve space for horizontal scrollbar
    int h = processor_.getTrackHeight();
    return bounds.withY(rulerHeight_ + trackId * h - verticalScrollOffset_).withHeight(h);
}

juce::Rectangle<int> ArrangementViewComponent::buildProjectedPlacementBounds(int trackId, int placementIndex) const
{
    if (trackId < 0 || trackId >= OpenTuneAudioProcessor::MAX_TRACKS || placementIndex < 0) {
        return {};
    }

    StandaloneArrangement::Placement placement;
    if (!getStandalonePlacementByIndex(processor_, trackId, placementIndex, placement)) {
        return {};
    }

    if (placement.durationSeconds <= 0.0) {
        return {};
    }

    const double endSeconds = placement.timelineEndSeconds();

    auto lane = getTrackLaneBounds(trackId).reduced(kClipShellInsetX, kClipShellInsetY);
    const int x1 = absoluteTimeToViewportX(placement.timelineStartSeconds);
    const int x2 = absoluteTimeToViewportX(endSeconds);
    const int width = juce::jmax(8, x2 - x1);
    return {x1, lane.getY(), width, lane.getHeight()};
}

juce::Rectangle<int> ArrangementViewComponent::getPlacementBounds(int trackId, int placementIndex) const
{
    return buildProjectedPlacementBounds(trackId, placementIndex);
}

ArrangementViewComponent::HitTestResult ArrangementViewComponent::hitTestPlacement(juce::Point<int> p) const
{
    HitTestResult r;
    if (p.y < rulerHeight_)
        return r;

    // Adjust for vertical scroll
    int adjustedY = p.y + verticalScrollOffset_;

    // Determine track ID based on dynamic track height
    int h = processor_.getTrackHeight();
    int trackId = (h > 0) ? (adjustedY - rulerHeight_) / h : -1;
    if (trackId < 0 || trackId >= OpenTuneAudioProcessor::MAX_TRACKS) return r;

    const int placementCount = getStandalonePlacementCount(processor_, trackId);
    for (int i = 0; i < placementCount; ++i)
    {
        auto bounds = getPlacementBounds(trackId, i);
        if (bounds.isEmpty())
            continue;
        if (bounds.contains(p))
        {
            r.trackId = trackId;
            r.placementIndex = i;
            r.placementBounds = bounds;
            r.isTopEdge = (p.y - bounds.getY()) <= 6;
            r.isLeftEdge = (p.x - bounds.getX()) <= 8 && bounds.getWidth() > 30;
            r.isRightEdge = (bounds.getRight() - p.x) <= 8 && bounds.getWidth() > 30;

            // Fade handle hit-test (top corners, 16x16 areas)
            if (bounds.getWidth() > 40) {
                juce::Rectangle<int> fadeInRect(bounds.getX(), bounds.getY(), 16, 16);
                juce::Rectangle<int> fadeOutRect(bounds.getRight() - 16, bounds.getY(), 16, 16);
                r.isFadeInHandle = fadeInRect.contains(p);
                r.isFadeOutHandle = fadeOutRect.contains(p);
            }
            return r;
        }
    }
    return r;
}

namespace {
uint64_t hashDoubleBits(uint64_t seed, double value) noexcept
{
    int64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    return hashCombine(seed, static_cast<uint64_t>(bits));
}
} // namespace

void ArrangementViewComponent::appendPlacementTileKeys(int trackId, double startSeconds, double endSeconds,
                                                       std::vector<TimelineCompositeCache::TileKey>& out) const
{
    const double pps = camera_.pixelsPerSecond;
    const int trackHeight = processor_.getTrackHeight();
    if (pps <= 0.0 || trackHeight <= 0)
        return;

    const double tileDuration = static_cast<double>(TimelineCompositeCache::kTileWidthPx) / pps;
    // 片段最小绘制宽度 8px 与像素取整都落在 1px 边界内，范围两侧各留 1px 余量。
    const double padSeconds = 1.0 / pps;
    const double start = std::max(0.0, startSeconds);
    const double end = std::max(endSeconds, start + 8.0 / pps);
    const int64_t firstTimeTile = std::max<int64_t>(0,
        static_cast<int64_t>(std::floor((start - padSeconds) / tileDuration)));
    const int64_t lastTimeTile = std::max<int64_t>(0,
        static_cast<int64_t>(std::floor((end + padSeconds) / tileDuration)));
    const int firstRow = std::max(0,
        (trackId * trackHeight) / TimelineCompositeCache::kWorldTileHeight);
    const int lastRow = std::max(0,
        ((trackId + 1) * trackHeight - 1) / TimelineCompositeCache::kWorldTileHeight);
    for (int64_t tt = firstTimeTile; tt <= lastTimeTile; ++tt)
        for (int row = firstRow; row <= lastRow; ++row)
            out.push_back({tt, row});
}

void ArrangementViewComponent::syncWaveformSources()
{
    ++waveformSourceSyncCount_;

    auto* arrangement = processor_.getStandaloneArrangement();
    if (arrangement == nullptr)
        return;

    std::set<ContentKey> alive;
    std::set<ContentKey> sourceChanged;
    std::map<uint64_t, SyncedPlacement> current;
    std::vector<TimelineCompositeCache::TileKey> invalidated;

    for (int trackId = 0; trackId < OpenTuneAudioProcessor::MAX_TRACKS; ++trackId) {
        const auto trackColour = arrangement->getTrackColour(trackId);
        const int placementCount = getStandalonePlacementCount(processor_, trackId);
        for (int placementIndex = 0; placementIndex < placementCount; ++placementIndex) {
            StandaloneArrangement::Placement placement;
            if (!getStandalonePlacementByIndex(processor_, trackId, placementIndex, placement))
                continue;

            const ContentKey key = placement.contentKey;
            alive.insert(key);
            const auto snapshot = processor_.getContentSnapshot(key);
            const auto audioBuffer = snapshot ? snapshot->audioBuffer : nullptr;
            if (audioBuffer && waveformMipmapCache_.setAudioSource(key, audioBuffer))
                sourceChanged.insert(key);

            uint64_t fingerprint = 1469598103934665603ull;
            fingerprint = hashCombine(fingerprint, static_cast<uint64_t>(trackId));
            fingerprint = hashCombine(fingerprint, static_cast<uint64_t>(trackColour.getARGB()));
            fingerprint = hashCombine(fingerprint, static_cast<uint64_t>(placement.contentKey.domainKind));
            fingerprint = hashCombine(fingerprint, placement.contentKey.objectId);
            fingerprint = hashCombine(fingerprint, placement.contentKey.sourceWindowDiscriminator);
            fingerprint = hashCombine(fingerprint, placement.placementId);
            fingerprint = hashDoubleBits(fingerprint, placement.timelineStartSeconds);
            fingerprint = hashDoubleBits(fingerprint, placement.durationSeconds);
            fingerprint = hashDoubleBits(fingerprint, placement.clipInSeconds);
            fingerprint = hashDoubleBits(fingerprint, static_cast<double>(placement.gain));
            fingerprint = hashDoubleBits(fingerprint, placement.fadeInDuration);
            fingerprint = hashDoubleBits(fingerprint, placement.fadeOutDuration);
            fingerprint = hashCombine(fingerprint, static_cast<uint64_t>(placement.name.hashCode()));

            const SyncedPlacement record{fingerprint, trackId,
                placement.timelineStartSeconds, placement.timelineEndSeconds()};
            const auto previous = syncedPlacements_.find(placement.placementId);
            if (previous == syncedPlacements_.end() || previous->second.fingerprint != fingerprint) {
                if (previous != syncedPlacements_.end())
                    appendPlacementTileKeys(previous->second.trackId, previous->second.startSeconds,
                                            previous->second.endSeconds, invalidated);
                appendPlacementTileKeys(record.trackId, record.startSeconds, record.endSeconds, invalidated);
            }
            current[placement.placementId] = record;
        }
    }

    for (const auto& old : syncedPlacements_) {
        if (current.find(old.first) == current.end())
            appendPlacementTileKeys(old.second.trackId, old.second.startSeconds,
                                    old.second.endSeconds, invalidated);
    }

    syncedPlacements_ = std::move(current);
    waveformMipmapCache_.prune(alive);
    compositeCache_.invalidateForegroundTiles(invalidated);
    if (!sourceChanged.empty())
        applyWaveformLevelsForContents(sourceChanged);
}

void ArrangementViewComponent::applyWaveformLevelsForContents(const std::set<ContentKey>& contents)
{
    if (contents.empty())
        return;

    std::map<ContentKey, int> currentLevels;
    for (const auto& key : contents) {
        const auto* mipmap = waveformMipmapCache_.get(key);
        const auto snapshot = processor_.getContentSnapshot(key);
        const int level = mipmap && snapshot && !mipmap->isSourceChanged(snapshot->audioBuffer)
            ? mipmap->selectBestLevelIndex(camera_.pixelsPerSecond) : -1;
        currentLevels.emplace(key, level);
    }
    compositeCache_.applyWaveformLevels(currentLevels);
}

void ArrangementViewComponent::refreshForegroundForWaveformLevels(const std::set<ContentKey>& contents)
{
    if (contents.empty())
        return;

    applyWaveformLevelsForContents(contents);
    rebuildTimelineCoverage();
    repaint();
}

bool ArrangementViewComponent::buildWaveformCaches(double timeBudgetMs,
                                                   std::set<ContentKey>& completedContents)
{
    if (timeBudgetMs <= 0.0 || waveformMipmapCache_.isComplete())
        return false;

    // 源集合由 rebuildContentMetrics 的内容修订变化同步一次；这里只推进构建进度，
    // 进度携带本轮层级变化的 contentKey，用于定向失效前景瓦片。
    return waveformMipmapCache_.buildIncremental(timeBudgetMs, &completedContents);
}

int ArrangementViewComponent::trackIdForViewportY(int y) const noexcept
{
    const int trackHeight = processor_.getTrackHeight();
    if (trackHeight <= 0)
        return 0;

    const int adjustedY = y + verticalScrollOffset_;
    return juce::jlimit(0,
                        OpenTuneAudioProcessor::MAX_TRACKS - 1,
                        (adjustedY - rulerHeight_) / trackHeight);
}

void ArrangementViewComponent::clearMoveDragOverlay()
{
    if (moveDragStartStates_.empty())
        return;

    const double deltaSeconds = viewportXToAbsoluteTime(dragCurrentPos_.x)
        - viewportXToAbsoluteTime(dragStartPos_.x);
    const int trackDelta = trackIdForViewportY(dragCurrentPos_.y) - moveDragPrimaryStart_.trackId;
    const auto viewport = getContentViewportBounds();
    for (const auto& state : moveDragStartStates_) {
        const auto target = resolveMoveDragTarget(state, deltaSeconds, trackDelta);
        repaint(moveDragBounds(state, target).getIntersection(viewport));
    }
    moveDragStartStates_.clear();
}

// ============================================================================
// Import Drop Preview
// ============================================================================

void ArrangementViewComponent::setImportDropPreview(const ImportDropPreview& preview)
{
    importDropPreview_ = preview;
    repaint();
}

void ArrangementViewComponent::clearImportDropPreview()
{
    if (!importDropPreview_.active && importDropPreview_.targetTrackId < 0 && !importDropPreview_.isNewTrack)
        return;

    importDropPreview_ = {};
    repaint();
}

void ArrangementViewComponent::updateMoveDragOverlay(const juce::MouseEvent& e)
{
    if (!isDraggingPlacement_ || currentDragOp_ != DragOperation::Move)
        return;

    dragCurrentPos_ = e.getPosition();
    repaint();
}

std::vector<ArrangementViewComponent::MoveDragStartState>
ArrangementViewComponent::resolveMoveDragParticipants(const HitTestResult& hit) const
{
    const uint64_t hitPlacementId = processor_.getPlacementId(hit.trackId, hit.placementIndex);
    if (hitPlacementId == 0)
        return {};

    std::vector<MoveDragStartState> states;

    const auto addState = [&](int trackId, uint64_t placementId) -> bool
    {
        StandaloneArrangement::Placement placement;
        const bool found = getStandalonePlacementById(processor_, trackId, placementId, placement);
        if (!found)
            return false;

        states.push_back({
            trackId,
            placementId,
            placement.timelineStartSeconds,
            placement.durationSeconds,
            placement.name
        });
        return true;
    };

    const auto selection = getArrangementSelectionState();
    if (isPlacementSelected(selection.placements, hit.trackId, hitPlacementId))
    {
        for (const auto& key : selection.placements)
            if (!addState(key.trackId, key.placementId))
                return {};
    }
    else
    {
        if (!addState(hit.trackId, hitPlacementId))
            return {};
    }

    return states;
}

bool ArrangementViewComponent::beginMoveDrag(const HitTestResult& hit, juce::Point<int> mousePos)
{
    moveDragStartStates_.clear();

    const uint64_t hitPlacementId = processor_.getPlacementId(hit.trackId, hit.placementIndex);
    if (hitPlacementId == 0)
        return false;
    moveDragPrimaryStart_ = {hit.trackId, hitPlacementId};

    moveDragStartStates_ = resolveMoveDragParticipants(hit);
    if (moveDragStartStates_.empty())
        return false;
    dragStartPos_ = mousePos;
    dragCurrentPos_ = mousePos;
    return true;
}

auto ArrangementViewComponent::resolveMoveDragTarget(
    const MoveDragStartState& state,
    double deltaSeconds,
    int trackDelta) const -> MoveDragResolvedTarget
{
    const double rawStart = juce::jmax(0.0, state.startSeconds + deltaSeconds);
    const double bpm = processor_.getBpm();
    const double snappedStart = SnapUtils::snapTime(rawStart, bpm, processor_.getSnapSettings());
    return {
        juce::jlimit(0, OpenTuneAudioProcessor::MAX_TRACKS - 1, state.trackId + trackDelta),
        snappedStart
    };
}

void ArrangementViewComponent::finishMoveDrag(const juce::MouseEvent& e)
{
    if (currentDragOp_ != DragOperation::Move || moveDragStartStates_.empty())
        return;

    jassert(moveDragPrimaryStart_.trackId >= 0 && moveDragPrimaryStart_.placementId != 0);

    const double deltaSeconds = viewportXToAbsoluteTime(e.x) - viewportXToAbsoluteTime(dragStartPos_.x);
    const int trackDelta = trackIdForViewportY(e.y) - moveDragPrimaryStart_.trackId;

    std::vector<MultiMovePlacementAction::Entry> undoEntries;
    std::set<PlacementSelectionKey> movedSelection;
    PlacementSelectionKey primaryAfterMove{-1, 0};

    for (const auto& state : moveDragStartStates_) {
        const auto target = resolveMoveDragTarget(state, deltaSeconds, trackDelta);

        undoEntries.push_back({state.trackId, target.trackId, state.placementId, state.startSeconds, target.startSeconds});
        movedSelection.insert({target.trackId, state.placementId});

        if (state.trackId == moveDragPrimaryStart_.trackId
            && state.placementId == moveDragPrimaryStart_.placementId) {
            primaryAfterMove = {target.trackId, state.placementId};
        }
    }

    const auto move = performPlacementMove(processor_, undoEntries,
                                           PlacementKey{primaryAfterMove.trackId, primaryAfterMove.placementId});
    if (move.undoEntryId == 0)
        return;

    jassert(primaryAfterMove.trackId >= 0 && primaryAfterMove.placementId != 0);
    auto selection = getArrangementSelectionState();
    selection.placements = std::move(movedSelection);
    commitPlacementSelection(std::move(selection), primaryAfterMove);
    listeners_.call([this](Listener& l) {
        l.placementTimingChanged(selectedTrack_, selectedPlacementIndex_);
    });

    moveDragStartStates_.clear();
    currentDragOp_ = DragOperation::None;
    isDraggingPlacement_ = false;
}

void ArrangementViewComponent::drawImportDropPreview(juce::Graphics& g)
{
    // ---- Import drop preview highlight (transient, UI-only) ----
    if (importDropPreview_.active)
    {
        if (importDropPreview_.isNewTrack)
        {
            const int visibleTracks = juce::jmax(1, importDropPreview_.visibleTrackCount);
            const int newTrackHeight = juce::jmax(1, importDropPreview_.trackHeight);
            const int newTrackY = rulerHeight_ + visibleTracks * newTrackHeight - verticalScrollOffset_;
            const int barWidth = juce::jmax(getTotalContentWidth(), getWidth() - UIColors::scrollBarThickness * 2);

            juce::Rectangle<int> newTrackRect(0, newTrackY, barWidth, newTrackHeight);
            if (newTrackRect.getBottom() > 0 && newTrackRect.getY() < getHeight())
            {
                g.setColour(UIColors::panelGlow.withAlpha(0.12f));
                g.fillRect(newTrackRect);
                g.setColour(UIColors::panelGlow.withAlpha(0.40f));
                g.drawHorizontalLine(newTrackRect.getY(), 0.0f, static_cast<float>(barWidth));
                g.setColour(UIColors::panelGlow.withAlpha(0.60f));
                g.setFont(UIColors::getUIFontExact(16.0f));
                g.drawText("+ " + LOC(kAddTrack),
                           newTrackRect.toFloat(),
                           juce::Justification::centredLeft);
            }
        }
        else if (importDropPreview_.targetTrackId >= 0)
        {
            const int trackHeight = processor_.getTrackHeight();
            const int y = rulerHeight_ + importDropPreview_.targetTrackId * trackHeight - verticalScrollOffset_;
            juce::Rectangle<float> laneBounds(0.0f, static_cast<float>(y),
                static_cast<float>(getWidth()), static_cast<float>(trackHeight));

            const juce::Colour previewFill = UIColors::panelGlow.withAlpha(0.10f);
            const juce::Colour previewBorder = UIColors::panelGlow.withAlpha(0.30f);

            g.setColour(previewFill);
            g.fillRect(laneBounds);
            g.setColour(previewBorder);
            g.drawRect(laneBounds, 1.5f);
        }
    }
}

juce::Rectangle<int> ArrangementViewComponent::moveDragBounds(
    const MoveDragStartState& state, const MoveDragResolvedTarget& target) const
{
    const auto lane = getTrackLaneBounds(target.trackId);
    const int width = juce::jmax(8, static_cast<int>(std::round(state.durationSeconds * camera_.pixelsPerSecond)));
    return {absoluteTimeToViewportX(target.startSeconds), lane.getY() + 2, width, lane.getHeight() - 4};
}

void ArrangementViewComponent::drawMoveDragOverlay(juce::Graphics& g)
{
    if (!isDraggingPlacement_ || currentDragOp_ != DragOperation::Move || moveDragStartStates_.empty())
        return;

    const double deltaSeconds = viewportXToAbsoluteTime(dragCurrentPos_.x)
        - viewportXToAbsoluteTime(dragStartPos_.x);
    const int trackDelta = trackIdForViewportY(dragCurrentPos_.y) - moveDragPrimaryStart_.trackId;
    auto& arrangement = *processor_.getStandaloneArrangement();
    const auto selection = getArrangementSelectionState();

    for (const auto& state : moveDragStartStates_) {
        const auto target = resolveMoveDragTarget(state, deltaSeconds, trackDelta);
        const auto bounds = moveDragBounds(state, target).toFloat();

        StandaloneArrangement::Placement placement;
        [[maybe_unused]] const bool found = arrangement.getPlacementById(state.trackId, state.placementId, placement);
        jassert(found);

        const auto snapshot = processor_.getContentSnapshot(placement.contentKey);
        if (snapshot == nullptr)
            continue;

        const auto targetColour = arrangement.getTrackColour(target.trackId);

        const auto paintClip = bounds.getSmallestIntegerContainer()
            .getIntersection(getContentViewportBounds());
        if (paintClip.isEmpty())
            continue;

        ArrangementClipPaintInput clip{
            bounds,
            paintClip,
            targetColour,
            state.name,
            placement.contentKey,
            placement.gain,
            placement.fadeInDuration,
            placement.fadeOutDuration,
            isPlacementSelected(selection.placements, state.trackId, state.placementId),
            true,
            placement.clipInSeconds,
            target.startSeconds,
            state.durationSeconds,
            camera_.pixelsPerSecond,
            snapshot->timeGrid,
            snapshot->audioSampleRate
        };
        paintHistoricalClipShellAndWaveform(g, clip, waveformMipmapCache_);
        paintHistoricalClipTextFadeGain(g, clip);
    }
}

void ArrangementViewComponent::drawPlayhead(juce::Graphics& g)
{
    const auto viewportBounds = getContentViewportBounds();

    const int timeDerivedX = makeViewMapper().timeToX(playheadPresentation_.displayedSeconds());
    const int viewportCentreX = viewportBounds.getCentreX();
    const int viewportRight = viewportBounds.getRight();
    const int viewLeftGuardX = viewportBounds.getX();

    // 播放态与呈现位置必须来自同一次提交，不能在 paint 里另读实时播放态。
    const bool playing = playheadIsPlayingForPaint_;
    const bool continuousMode = scrollMode_ == ScrollMode::Continuous;

    const auto pres = TimelineViewportPolicy::computePlayheadPresentation(
        timeDerivedX, viewportCentreX, viewportRight, viewLeftGuardX,
        playing, continuousMode);

    if (!pres.visible)
        return;

    const float anchorX = static_cast<float>(pres.anchorX);
    const float height = static_cast<float>(getHeight());

    // Overdose: 粉色光晕（宽线打底）
    if (UIColors::isOverdoseTheme())
    {
        g.setColour(juce::Colour(Overdose::Colors::PlayheadGlow).withAlpha(0.55f));
        g.drawLine(anchorX, 0.0f, anchorX, height, 6.0f);
    }

    g.setColour(playheadColour_);
    g.drawLine(anchorX, 0.0f, anchorX, height, 2.0f);

    static const juce::Path kPlayheadTriangle = [] {
        juce::Path p;
        p.addTriangle(-6.0f, 0.0f, 6.0f, 0.0f, 0.0f, 6.0f);
        return p;
    }();
    g.fillPath(kPlayheadTriangle, juce::AffineTransform::translation(anchorX, 0.0f));
}

juce::Rectangle<int> ArrangementViewComponent::playheadDirtyRect() const
{
    const auto viewportBounds = getContentViewportBounds();
    const int timeDerivedX = makeViewMapper().timeToX(playheadPresentation_.displayedSeconds());
    const auto presentation = TimelineViewportPolicy::computePlayheadPresentation(
        timeDerivedX,
        viewportBounds.getCentreX(),
        viewportBounds.getRight(),
        viewportBounds.getX(),
        playheadIsPlayingForPaint_,
        scrollMode_ == ScrollMode::Continuous);
    if (!presentation.visible)
        return {};

    const int anchorX = static_cast<int>(std::lround(presentation.anchorX));
    return juce::Rectangle<int>(anchorX - 6, 0, 14, getHeight())
        .getIntersection(getLocalBounds());
}

void ArrangementViewComponent::commitPlayheadPresentation(bool playing)
{
    // 呈现位置与相机都可能单独变化（相机亚像素移动同样改变播放头像素），
    // 因此总是重算矩形；重绘判据是矩形是否变化，而不是秒是否变化。
    // 播放态与位置一起提交，paint/dirty 几何只使用这里缓存的同帧值。
    const auto oldRect = lastPlayheadRect_;
    playheadIsPlayingForPaint_ = playing;
    const auto newRect = playheadDirtyRect();
    lastPlayheadRect_ = newRect;
    if (newRect == oldRect)
        return;
    const auto dirty = newRect.getUnion(oldRect);
    if (!dirty.isEmpty())
        repaint(dirty);
}

void ArrangementViewComponent::commitPresentedPlayhead()
{
    // 初始呈现：一次取一致快照，位置与投影块起点成对提交。
    const auto presented = playHeadState_.getPresentedSnapshot(
        OpenTune::TimeCoordinate::monotonicSeconds());
    playheadPresentation_.reset(presented.positionSeconds, presented.blockStartSeconds);
    commitPlayheadPresentation(presented.transport.isPlaying);
}

void ArrangementViewComponent::paint(juce::Graphics& g)
{
    // 有效倍率真值只在 paint 捕获；变化 → 旧缓存失效并按同一倍率重建
    const float effectiveScale = UiAssets::getEffectiveScaleFactor(g);
    if (! juce::approximatelyEqual(effectiveScale, renderScale_))
    {
        renderScale_ = effectiveScale;
        surfaceInvalidate();
        rebuildThemeBackdrop();
        invalidateStableScene();
    }

    if (themeBackdrop_.isValid())
        g.drawImage(themeBackdrop_,
                    0, 0, getWidth(), getHeight(),
                    0, 0, themeBackdrop_.getWidth(), themeBackdrop_.getHeight(), false);

    // Ruler + separator
    {
        RenderParams rulerParams;
        rulerParams.visibleStartSeconds = camera_.visibleStartSeconds;
        rulerParams.visibleEndSeconds = rulerParams.visibleStartSeconds
            + getVisibleViewportWidth() / camera_.pixelsPerSecond;
        rulerParams.pixelsPerSecond = camera_.pixelsPerSecond;
        rulerParams.displayMode = displayMode_;
        rulerParams.tempo = processor_.getBpm();
        rulerParams.timeSigNumerator = processor_.getTimeSigNumerator();
        rulerParams.timeSigDenominator = processor_.getTimeSigDenominator();
        rulerParams.themeId = static_cast<int>(UIColors::currentThemeId());
        rulerParams.pixelsPerSemitone = 0.0f;
        rulerParams.worldTopY = 0;
        rulerParams.rulerHeight = rulerHeight_;
        rulerParams.viewportWidth = getVisibleViewportWidth();
        rulerParams.viewportHeight = rulerHeight_;
        rulerParams.viewKind = "arrangement";

        juce::Graphics::ScopedSaveState rulerSt(g);
        g.addTransform(juce::AffineTransform::translation(
            static_cast<float>(kArrangementContentStartX), 0.0f));
        g.reduceClipRegion(0, 0, getVisibleViewportWidth(), rulerHeight_);
        TimelineLayerComposer::drawTimeRuler(g, rulerParams);

        // Separator line（drawTimeRuler 对 arrangement 跳过，需手动画）
        const auto style = TimelineLayerComposer::resolveRulerStyle("arrangement", UIColors::currentThemeId());
        g.setColour(style.separatorColour);
        g.drawLine(static_cast<float>(kArrangementContentStartX), static_cast<float>(rulerHeight_),
                   static_cast<float>(kArrangementContentStartX + getVisibleViewportWidth()),
                   static_cast<float>(rulerHeight_), style.tickStroke);
    }

    // Content surface
    {
        juce::Graphics::ScopedSaveState contentSave(g);
        const auto axis = getContentViewportBounds();
        g.reduceClipRegion(axis);
        if (viewportSurface_.isValid())
            g.drawImage(viewportSurface_, surfaceDestination(), juce::RectanglePlacement::stretchToFit, false);

        // Import/move overlays
        {
            juce::Graphics::ScopedSaveState ovSave(g);
            g.reduceClipRegion(axis);
            drawImportDropPreview(g);
            drawMoveDragOverlay(g);
        }
    }

    drawPlayhead(g);
}

void ArrangementViewComponent::onHeartbeatTick()
{
    if (!isShowing())
        return;

    const auto presented = playHeadState_.getPresentedSnapshot(
        OpenTune::TimeCoordinate::monotonicSeconds());
    const bool playingNow = presented.transport.isPlaying;

    // 播放中降低波形构建频率和预算。
    std::set<ContentKey> completedContents;
    bool progressed = false;
    if (playingNow)
    {
        waveformBuildTickCounter_ = (waveformBuildTickCounter_ + 1) % 6;
        if (waveformBuildTickCounter_ == 0)
            progressed = buildWaveformCaches(0.25, completedContents);
    }
    else
    {
        waveformBuildTickCounter_ = 0;
        progressed = buildWaveformCaches(0.75, completedContents);
    }

    // 每次产生构建进度只记录本拍层级变化的 contentKey：播放中延迟到停止后刷新，
    // 停止后立即只失效/重建包含这些内容且绘制层级变化的前景瓦片。
    if (progressed)
        pendingWaveformRefreshContents_.insert(completedContents.begin(), completedContents.end());

    if (!playingNow && !pendingWaveformRefreshContents_.empty()) {
        const auto changed = std::move(pendingWaveformRefreshContents_);
        pendingWaveformRefreshContents_.clear();
        refreshForegroundForWaveformLevels(changed);
    }

    // 播放中维护有界覆盖窗口（与PianoRoll一致）
    if (playingNow) {
        const int w = getVisibleViewportWidth();
        if (w > 0) {
            const double p = camera_.pixelsPerSecond;
            const double tileDur = static_cast<double>(TimelineCompositeCache::kTileWidthPx) / p;
            const double viewportDur = static_cast<double>(w) / p;
            const double playhead = presented.positionSeconds;
            constexpr int kMaxAheadTiles = 16;
            constexpr int kMaxBehindTiles = 4;
            const double ahead = std::min(6.0 * viewportDur, kMaxAheadTiles * tileDur);
            const double behind = kMaxBehindTiles * tileDur;
            if (playhead + ahead > tileCoverageEndSeconds_
                || playhead - behind > tileCoverageStartSeconds_ + behind) {
                tileCoverageStartSeconds_ = std::max(0.0,
                    std::floor((playhead - behind) / tileDur) * tileDur);
                const double camEnd = camera_.visibleStartSeconds + viewportDur;
                tileCoverageEndSeconds_ = std::ceil(
                    std::max(camEnd + ahead, playhead + ahead) / tileDur) * tileDur;
                const int64_t first = std::max<int64_t>(0, static_cast<int64_t>(std::floor(tileCoverageStartSeconds_ / tileDur)));
                const int64_t last = static_cast<int64_t>(std::floor((tileCoverageEndSeconds_ - 1e-9) / tileDur));
                const int firstRow = verticalScrollOffset_ / TimelineCompositeCache::kWorldTileHeight;
                const int lastRow = (verticalScrollOffset_ + getContentViewportBounds().getHeight() - 1)
                    / TimelineCompositeCache::kWorldTileHeight;
                if (!playbackCoveragePreparationActive_) {
                    playbackPrepareNextTile_ = first;
                    playbackPrepareFirstTile_ = first;
                    playbackPrepareLastTile_ = last;
                    playbackPrepareFirstRow_ = firstRow;
                    playbackPrepareLastRow_ = lastRow;
                    playbackPrepareNextRow_ = playbackPrepareFirstRow_;
                    playbackPrepareBgSignature_ = makeBackgroundSignature();
                    playbackPrepareFgSignature_ = makeForegroundSignature();
                    playbackCoveragePreparationActive_ = true;
                    startTimer(kTilePreparationFrameMs);
                } else {
                    const bool rowsChanged = firstRow != playbackPrepareFirstRow_
                        || lastRow != playbackPrepareLastRow_;
                    const bool firstMovedBackward = first < playbackPrepareFirstTile_;
                    playbackPrepareFirstTile_ = first;
                    playbackPrepareLastTile_ = last;
                    playbackPrepareFirstRow_ = firstRow;
                    playbackPrepareLastRow_ = lastRow;
                    if (rowsChanged || firstMovedBackward || playbackPrepareNextTile_ < first) {
                        playbackPrepareNextTile_ = first;
                        playbackPrepareNextRow_ = firstRow;
                    }
                }
            }
        }
    }

}

void ArrangementViewComponent::onScrollVBlankCallback(double timestampSec)
{
    if (!isShowing())
        return;

    // VBlank 的播放门与呈现值来自同一次一致快照，不再裸读实时播放态。
    const auto presented = playHeadState_.getPresentedSnapshot(
        OpenTune::TimeCoordinate::monotonicSeconds());
    const bool playingNow = presented.transport.isPlaying;
    const bool playStateChanged = playingNow != playheadIsPlayingForPaint_;
    if (playStateChanged && playingNow) {
        if (!playbackCoveragePreparationActive_)
            preparePlaybackCoverage();
        requestTransition_ = true;
    }

    const double playheadTime = playheadPresentation_.step(presented, playStateChanged);
    if (playingNow)
        followPlayback(playheadTime, timestampSec);

    // 用当帧最终相机结算脏区；即使矩形未变，播放态切换也要重绘。
    commitPlayheadPresentation(playingNow);
    if (playStateChanged)
        repaint();
}

void ArrangementViewComponent::followPlayback(double playheadTime, double timestampSec)
{
    const int64_t oldOriginPx = surfaceOriginPx_;
    const double oldPps = surfacePps_;

    TimelineViewportRequest::Kind kind = (scrollMode_ == ScrollMode::Continuous)
        ? TimelineViewportRequest::Kind::Cont
        : TimelineViewportRequest::Kind::Page;

    auto req = makeViewportRequest(kind, playheadTime, 0.0, camera_.pixelsPerSecond);
    TimelineViewportCamera targetCamera = TimelineViewportPolicy::resolve(req);

    // Page mode: resolvedCamera == targetCamera (direct assign below).
    // Continuous follow: camera tracks the policy target directly. An ease-out
    // transition is started only on an explicit requestTransition_ arm (user
    // ruler/empty seek, playhead drag, or the stop→play edge). Normal playback
    // never arms it, so the camera follows the target with no subpixel
    // threshold that would re-trigger a transition every VBlank at high pps.
    // The animation is driven by timestampSec (not a per-frame low-pass) so
    // steady-state playback tracks the target with no offset. The half-pixel
    // snap avoids perpetual animation causing raster instability. Arrangement
    // keeps its existing follow semantics; no user-scroll suppression state.
    TimelineViewportCamera resolvedCamera = targetCamera;
    const bool continuousFollow = (scrollMode_ == ScrollMode::Continuous);
    if (continuousFollow) {
        if (transitionActive_) {
            const double elapsed = timestampSec - transitionStartTimestamp_;
            const double progress = std::clamp(elapsed / kContinuousTransitionDurationSec, 0.0, 1.0);
            const double eased = progress * (2.0 - progress);
            resolvedCamera.visibleStartSeconds = transitionStartVisibleSeconds_
                + (targetCamera.visibleStartSeconds - transitionStartVisibleSeconds_) * eased;
            const double remainingPx = std::abs(
                targetCamera.visibleStartSeconds - resolvedCamera.visibleStartSeconds)
                * targetCamera.pixelsPerSecond;
            if (progress >= 1.0 || remainingPx <= 0.5) {
                resolvedCamera.visibleStartSeconds = targetCamera.visibleStartSeconds;
                transitionActive_ = false;
            }
        } else if (requestTransition_) {
            transitionActive_ = true;
            transitionStartTimestamp_ = timestampSec;
            transitionStartVisibleSeconds_ = camera_.visibleStartSeconds;
            resolvedCamera.visibleStartSeconds = camera_.visibleStartSeconds;
        }
    }
    requestTransition_ = false;

    camera_ = resolvedCamera;
    const int64_t newOriginPx = static_cast<int64_t>(
        std::llround(resolvedCamera.visibleStartSeconds * resolvedCamera.pixelsPerSecond));
    const bool ppsChanged = static_cast<int64_t>(std::llround(oldPps * 1000.0))
        != static_cast<int64_t>(std::llround(resolvedCamera.pixelsPerSecond * 1000.0));
    const bool cameraRasterChanged = !viewportSurface_.isValid()
        || ppsChanged
        || oldOriginPx != newOriginPx;

    if (cameraRasterChanged) {
        const double tileDuration = TimelineCompositeCache::kTileWidthPx / resolvedCamera.pixelsPerSecond;
        const int64_t firstTimeTile = std::max<int64_t>(0,
            static_cast<int64_t>(std::floor(resolvedCamera.visibleStartSeconds / tileDuration)));
        const int64_t lastTimeTile = static_cast<int64_t>(std::floor(
            (resolvedCamera.visibleStartSeconds + getVisibleViewportWidth() / resolvedCamera.pixelsPerSecond)
            / tileDuration));

        const int firstRow = verticalScrollOffset_ / TimelineCompositeCache::kWorldTileHeight;
        const int lastRow = (verticalScrollOffset_ + getContentViewportBounds().getHeight() - 1)
            / TimelineCompositeCache::kWorldTileHeight;
        const auto bgSig = makeBackgroundSignature();
        const auto fgSig = makeForegroundSignature();
        for (int64_t tt = firstTimeTile; tt <= lastTimeTile; ++tt) {
            for (int row = firstRow; row <= lastRow; ++row) {
                const auto* tile = compositeCache_.findTile({tt, row});
                if (!tile || !tile->hasBackgroundFor(bgSig) || !tile->hasForegroundFor(fgSig)) {
                    repaint(timeAxisRect());
                    return;
                }
            }
        }

        if (!viewportSurface_.isValid() || ppsChanged
            || std::llabs(newOriginPx - oldOriginPx) >= getContentViewportBounds().getWidth()) {
            surfaceRebuildFromReadyTiles(firstTimeTile, lastTimeTile);
        } else {
            surfaceScrollAndFillExposed(newOriginPx, firstTimeTile, lastTimeTile);
        }

        repaint(timeAxisRect());
        return;
    }
}

void ArrangementViewComponent::mouseMove(const juce::MouseEvent& e)
{
    auto hit = hitTestPlacement(e.getPosition());

    if (e.y <= rulerHeight_)
    {
        setMouseCursor(juce::MouseCursor::LeftRightResizeCursor);
        return;
    }

    if (hit.trackId >= 0)
    {
        if (hit.isLeftEdge || hit.isRightEdge) {
            setMouseCursor(juce::MouseCursor::LeftRightResizeCursor);
            return;
        }
        if (hit.isFadeInHandle || hit.isFadeOutHandle) {
            setMouseCursor(juce::MouseCursor::PointingHandCursor);
            return;
        }
        if (hit.isTopEdge)
            setMouseCursor(juce::MouseCursor::UpDownResizeCursor);
        else
            setMouseCursor(juce::MouseCursor::NormalCursor);
    }
    else
    {
        setMouseCursor(juce::MouseCursor::NormalCursor);
    }
}

void ArrangementViewComponent::mouseDown(const juce::MouseEvent& e)
{
    if (TouchInput::isFingerPress(e) && beginFingerPress(e))
        return;
    dispatchMouseDown(e);
}

void ArrangementViewComponent::mouseDrag(const juce::MouseEvent& e)
{
    if (continueFingerDrag(e))
        return;
    dispatchMouseDrag(e);
}

void ArrangementViewComponent::mouseUp(const juce::MouseEvent& e)
{
    if (endFingerPress(e))
        return;
    dispatchMouseUp(e);
}

bool ArrangementViewComponent::beginFingerPress(const juce::MouseEvent& e)
{
    auto& g = fingerGesture_;
    const int index = e.source.getIndex();
    g.fingers[index] = e.position;
    g.suppressDoubleClick = false;

    if (g.fingers.size() == 1)
    {
        g.primaryIndex = index;
        g.lastPrimaryEvent.emplace(e);

        // 空白处的单击（定位播放头 + 取消选择）推迟到抬起时执行，拖动则改为平移。
        if (e.y > rulerHeight_ && hitTestPlacement(e.getPosition()).trackId < 0)
        {
            grabKeyboardFocus();
            g.mode = FingerGesture::Mode::EmptyTap;
            return true;
        }

        dispatchMouseDown(e);
        g.mode = FingerGesture::Mode::Forwarded;
        return true;
    }

    if (g.mode == FingerGesture::Mode::Pinch || g.mode == FingerGesture::Mode::Ignore)
        return true;

    if (g.mode == FingerGesture::Mode::Forwarded && g.lastPrimaryEvent.has_value())
        dispatchMouseUp(*g.lastPrimaryEvent);

    g.pinchA = g.fingers.count(g.primaryIndex) != 0 ? g.primaryIndex : g.fingers.begin()->first;
    g.pinchB = index;
    beginFingerPinch();
    return true;
}

bool ArrangementViewComponent::continueFingerDrag(const juce::MouseEvent& e)
{
    auto& g = fingerGesture_;
    const int index = e.source.getIndex();
    const auto it = g.fingers.find(index);
    if (it == g.fingers.end())
        return false;
    it->second = e.position;

    switch (g.mode)
    {
        case FingerGesture::Mode::Pinch:
            if (index == g.pinchA || index == g.pinchB)
                updateFingerPinch();
            return true;
        case FingerGesture::Mode::EmptyTap:
        {
            constexpr float kPanThresholdPx = 6.0f;
            if (index != g.primaryIndex || e.position.getDistanceFrom(e.mouseDownPosition) <= kPanThresholdPx)
                return true;
            g.mode = FingerGesture::Mode::Panning;
            g.panStartPos = e.position;
            g.panStartVisibleSeconds = camera_.visibleStartSeconds;
            g.panStartScrollY = verticalScrollOffset_;
            return true;
        }
        case FingerGesture::Mode::Panning:
        {
            if (index != g.primaryIndex)
                return true;
            const auto delta = e.position - g.panStartPos;
            commitViewportRequest(makeViewportRequest(
                TimelineViewportRequest::Kind::Manual,
                g.panStartVisibleSeconds - static_cast<double>(delta.x) / camera_.pixelsPerSecond,
                0.0,
                camera_.pixelsPerSecond));
            setVerticalScrollOffset(g.panStartScrollY - juce::roundToInt(delta.y));
            listeners_.call([this](Listener& l) { l.verticalScrollChanged(verticalScrollOffset_); });
            return true;
        }
        case FingerGesture::Mode::Forwarded:
            if (index == g.primaryIndex)
            {
                g.lastPrimaryEvent.emplace(e);
                dispatchMouseDrag(e);
            }
            return true;
        case FingerGesture::Mode::Idle:
        case FingerGesture::Mode::Ignore:
            return true;
    }
    return true;
}

bool ArrangementViewComponent::endFingerPress(const juce::MouseEvent& e)
{
    auto& g = fingerGesture_;
    const int index = e.source.getIndex();
    if (g.fingers.erase(index) == 0)
        return false;

    const bool wasPrimary = index == g.primaryIndex;
    const auto mode = g.mode;

    if (g.fingers.empty())
    {
        g.mode = FingerGesture::Mode::Idle;
        g.primaryIndex = -1;
        g.lastPrimaryEvent.reset();
    }
    else if (mode == FingerGesture::Mode::Pinch)
    {
        g.mode = FingerGesture::Mode::Ignore;
    }

    if (!wasPrimary)
        return true;

    switch (mode)
    {
        case FingerGesture::Mode::EmptyTap:
            dispatchMouseDown(e);
            dispatchMouseUp(e);
            if (e.getNumberOfClicks() == 2)
            {
                g.suppressDoubleClick = true;
                listeners_.call([](Listener& l) { l.playPauseToggleRequested(); });
            }
            break;
        case FingerGesture::Mode::Forwarded:
            dispatchMouseUp(e);
            break;
        case FingerGesture::Mode::Idle:
        case FingerGesture::Mode::Panning:
        case FingerGesture::Mode::Pinch:
        case FingerGesture::Mode::Ignore:
            break;
    }
    return true;
}

void ArrangementViewComponent::beginFingerPinch()
{
    auto& g = fingerGesture_;
    const auto a = g.fingers[g.pinchA];
    const auto b = g.fingers[g.pinchB];
    const auto mid = (a + b) * 0.5f;

    g.mode = FingerGesture::Mode::Pinch;
    g.pinchStartSpan = { std::abs(a.x - b.x), std::abs(a.y - b.y) };

    constexpr float kTan30 = 0.577f;
    constexpr float kMinSpanPx = 24.0f;
    const bool nearlyHorizontal = g.pinchStartSpan.y <= g.pinchStartSpan.x * kTan30;
    const bool nearlyVertical = g.pinchStartSpan.x <= g.pinchStartSpan.y * kTan30;
    g.pinchZoomsTime = g.pinchStartSpan.x >= kMinSpanPx && !nearlyVertical;
    g.pinchZoomsTracks = g.pinchStartSpan.y >= kMinSpanPx && !nearlyHorizontal;

    g.pinchStartPps = camera_.pixelsPerSecond;
    g.pinchStartTrackHeight = processor_.getTrackHeight();
    g.pinchAnchorTime = camera_.visibleStartSeconds
        + static_cast<double>(mid.x - static_cast<float>(kArrangementContentStartX)) / camera_.pixelsPerSecond;
    g.pinchAnchorTrack = (static_cast<double>(mid.y) - rulerHeight_ + verticalScrollOffset_)
        / static_cast<double>(juce::jmax(1, g.pinchStartTrackHeight));
}

void ArrangementViewComponent::updateFingerPinch()
{
    const auto& g = fingerGesture_;
    const auto a = g.fingers.at(g.pinchA);
    const auto b = g.fingers.at(g.pinchB);
    const auto mid = (a + b) * 0.5f;

    double pps = g.pinchStartPps;
    if (g.pinchZoomsTime)
    {
        const auto ratio = static_cast<double>(std::max(1.0f, std::abs(a.x - b.x)) / g.pinchStartSpan.x);
        pps = TimelineViewportPolicy::normalisePixelsPerSecond(
            g.pinchStartPps * ratio, TimelineViewportRequest::ViewKind::Arrangement);
    }
    commitViewportRequest(makeViewportRequest(
        TimelineViewportRequest::Kind::Manual,
        g.pinchAnchorTime - static_cast<double>(mid.x - static_cast<float>(kArrangementContentStartX)) / pps,
        0.0,
        pps));

    int trackHeight = processor_.getTrackHeight();
    if (g.pinchZoomsTracks)
    {
        const auto ratio = std::max(1.0f, std::abs(a.y - b.y)) / g.pinchStartSpan.y;
        const int newHeight = juce::jlimit(70, 300,
            juce::roundToInt(static_cast<float>(g.pinchStartTrackHeight) * ratio));
        if (newHeight != trackHeight)
        {
            trackHeight = newHeight;
            processor_.setTrackHeight(newHeight);
            listeners_.call([newHeight](Listener& l) { l.trackHeightChanged(newHeight); });
            invalidateStableScene();
        }
    }

    setVerticalScrollOffset(juce::roundToInt(g.pinchAnchorTrack * trackHeight
                                             - (static_cast<double>(mid.y) - rulerHeight_)));
    listeners_.call([this](Listener& l) { l.verticalScrollChanged(verticalScrollOffset_); });
}

void ArrangementViewComponent::dispatchMouseDown(const juce::MouseEvent& e)
{
    auto selection = getArrangementSelectionState();
    syncPrimarySelection(selection);

    grabKeyboardFocus();

    if (e.mods.isMiddleButtonDown()
        && handlePointerShortcut({ KeyShortcutConfig::BindingType::MiddleMouseButton, e.mods }))
        return;
    if (e.mods.isBackButtonDown()
        && handlePointerShortcut({ KeyShortcutConfig::BindingType::MouseBack, e.mods }))
        return;
    if (e.mods.isForwardButtonDown()
        && handlePointerShortcut({ KeyShortcutConfig::BindingType::MouseForward, e.mods }))
        return;

    // Ctrl+drag panning 鈥?only on empty area (not on a placement, to avoid
    // conflicting with Ctrl+click toggle placement selection).
    if (e.mods.isCtrlDown()) {
        auto hit = hitTestPlacement(e.getPosition());
        if (hit.trackId < 0) {
            panAxisLock_.reset();
            isPanning_ = true;
            panStartPos_ = e.getPosition();
            panStartVisibleStartSeconds_ = camera_.visibleStartSeconds;
            panStartVerticalScrollOffset_ = verticalScrollOffset_;
            setMouseCursor(juce::MouseCursor::DraggingHandCursor);
            return;
        }
    }

    // Hit-test placement before seek — placement selection/drag intercepts without seeking
    auto hit = hitTestPlacement(e.getPosition());

    // Clicked on placement body/edge/handle 鈥?do NOT seek playhead, only select/drag
    if (hit.trackId >= 0)
    {
        // Fall through to placement selection/drag logic below
    }
    else if (e.y <= rulerHeight_)
    {
        // Clicked on ruler — emit seek request; the editor decides whether to
        // drive processor.setPosition (Standalone) or ARA requestSetPlaybackPosition.
        const double newPosSeconds = juce::jmax(0.0, viewportXToAbsoluteTime(e.x));
        if (playHeadState_.allowStartupPreRollHold && playHeadState_.isPlaying.load(std::memory_order_acquire))
            playheadPresentation_.cancelPreRollHold();
        listeners_.call([newPosSeconds](Listener& l) { l.playheadPositionChangeRequested(newPosSeconds); });
        requestTransition_ = true;
        repaint();
        isDraggingPlayhead_ = true;
        dragStartPos_ = e.getPosition();
        return;
    }
    else
    {
        // Clicked on empty area — emit seek request and clear selection
        const double newPosSeconds = juce::jmax(0.0, viewportXToAbsoluteTime(e.x));
        if (playHeadState_.allowStartupPreRollHold && playHeadState_.isPlaying.load(std::memory_order_acquire))
            playheadPresentation_.cancelPreRollHold();
        listeners_.call([newPosSeconds](Listener& l) { l.playheadPositionChangeRequested(newPosSeconds); });
        requestTransition_ = true;

        // The presented playhead already invalidates its old and new positions on seek.
        if (!e.mods.isCtrlDown() && !e.mods.isShiftDown())
            commitEmptyPlacementSelection(std::move(selection));
        return;
    }

    // --- Placement hit: selection and drag logic (no playhead seek) ---

    const uint64_t hitPlacementId = processor_.getPlacementId(hit.trackId, hit.placementIndex);

    if (e.mods.isCtrlDown() && !e.mods.isShiftDown())
    {
        togglePlacementSelection(selection.placements, hit.trackId, hitPlacementId);

        PlacementSelectionKey primary;
        if (isPlacementSelected(selection.placements, hit.trackId, hitPlacementId))
            primary = PlacementSelectionKey{hit.trackId, hitPlacementId};
        else if (!selection.placements.empty())
            primary = *selection.placements.begin();
        else
        {
            commitEmptyPlacementSelection(std::move(selection));
            return;
        }
        commitPlacementSelection(std::move(selection), primary);
        return;
    }

    if (e.mods.isShiftDown() && hasShiftAnchor_)
    {
        PlacementSelectionKey toKey{hit.trackId, hitPlacementId};
        selectPlacementsInRange(selection.placements, shiftAnchor_, toKey);
        commitPlacementSelection(std::move(selection), toKey);
        return;
    }

    if (!e.mods.isCtrlDown() && !e.mods.isShiftDown())
    {
        if (!isPlacementSelected(selection.placements, hit.trackId, hitPlacementId))
        {
            clearPlacementSelection(selection.placements);
        }
        // Always ensure clicked placement is in the selection
        if (!isPlacementSelected(selection.placements, hit.trackId, hitPlacementId))
        {
            selection.placements.insert(PlacementSelectionKey{hit.trackId, hitPlacementId});
        }
        shiftAnchor_ = PlacementSelectionKey{hit.trackId, hitPlacementId};
        hasShiftAnchor_ = true;
    }

    // Commit primary selection (all branches converge here)
    commitPlacementSelection(std::move(selection), PlacementSelectionKey{hit.trackId, hitPlacementId});

    dragStartPos_ = e.getPosition();
    getStandalonePlacementStartSeconds(processor_, selectedTrack_, selectedPlacementId_, dragStartPlacementSeconds_);
    getStandalonePlacementGain(processor_, selectedTrack_, selectedPlacementId_, dragStartPlacementGain_);
    dragStartPlacementId_ = selectedPlacementId_;
    dragStartTrackId_ = selectedTrack_;
    getStandalonePlacementById(processor_, selectedTrack_, selectedPlacementId_, dragStartPlacement_);

    // Check Fade handles first (before trim 鈥?to give priority to 16x16 fade handle areas
    // over 8px edge hit zones that would otherwise absorb clicks in the top corners)
    if (hit.isFadeInHandle) {
        currentDragOp_ = DragOperation::FadeIn;
        StandaloneArrangement::Placement placement;
        if (getStandalonePlacementById(processor_, hit.trackId, hitPlacementId, placement)) {
            fadeStartInDuration_ = placement.fadeInDuration;
            dragOperationPlacementId_ = hitPlacementId;
            dragStartPos_ = e.getPosition();
            dragStartTrackId_ = hit.trackId;
        }
        return;
    }

    if (hit.isFadeOutHandle) {
        currentDragOp_ = DragOperation::FadeOut;
        StandaloneArrangement::Placement placement;
        if (getStandalonePlacementById(processor_, hit.trackId, hitPlacementId, placement)) {
            fadeStartOutDuration_ = placement.fadeOutDuration;
            dragOperationPlacementId_ = hitPlacementId;
            dragStartPos_ = e.getPosition();
            dragStartTrackId_ = hit.trackId;
        }
        return;
    }

    // Check Trim edges (after fade 鈥?8px edge zones should not steal hits from 16x16 fade handles)
    if (hit.isLeftEdge) {
        currentDragOp_ = DragOperation::TrimLeft;
        StandaloneArrangement::Placement placement;
        if (getStandalonePlacementById(processor_, hit.trackId, hitPlacementId, placement)) {
            trimStartClipInSeconds_ = placement.clipInSeconds;
            trimStartDurationSeconds_ = placement.durationSeconds;
            dragStartPlacementSeconds_ = placement.timelineStartSeconds;
            dragOperationPlacementId_ = hitPlacementId;
            dragStartPos_ = e.getPosition();
            dragStartTrackId_ = hit.trackId;
        }
        return;
    }

    if (hit.isRightEdge) {
        currentDragOp_ = DragOperation::TrimRight;
        StandaloneArrangement::Placement placement;
        if (getStandalonePlacementById(processor_, hit.trackId, hitPlacementId, placement)) {
            trimStartClipInSeconds_ = placement.clipInSeconds;
            trimStartDurationSeconds_ = placement.durationSeconds;
            dragOperationPlacementId_ = hitPlacementId;
            dragStartPos_ = e.getPosition();
            dragStartTrackId_ = hit.trackId;
        }
        return;
    }

    currentDragOp_ = hit.isTopEdge ? DragOperation::Gain : DragOperation::Move;
    isAdjustingGain_ = hit.isTopEdge;
    isDraggingPlacement_ = !isAdjustingGain_;

    if (currentDragOp_ == DragOperation::Move)
    {
        if (!beginMoveDrag(hit, e.getPosition()))
        {
            currentDragOp_ = DragOperation::None;
            isDraggingPlacement_ = false;
        }
        return;
    }

    clearMoveDragOverlay();
    }

void ArrangementViewComponent::dispatchMouseDrag(const juce::MouseEvent& e)
{
    if (isPanning_)
    {
        auto delta = e.getPosition() - panStartPos_;

        constexpr int kAxisLockThresholdPx = 5;
        const auto axis = panAxisLock_.resolve(delta.x, delta.y, kAxisLockThresholdPx);
        if (axis == AxisLockState::Axis::None)
            return;

        if (axis == AxisLockState::Axis::Horizontal) {
            const double deltaTime = static_cast<double>(-delta.x) / camera_.pixelsPerSecond;
            const auto req = makeViewportRequest(
                TimelineViewportRequest::Kind::Manual,
                panStartVisibleStartSeconds_ + deltaTime,
                0.0,
                camera_.pixelsPerSecond);
            commitViewportRequest(req);
        } else {
            const int newVerticalOffset = panStartVerticalScrollOffset_ - delta.y;
            setVerticalScrollOffset(newVerticalOffset);
            listeners_.call([this](Listener& l) { l.verticalScrollChanged(verticalScrollOffset_); });
        }

        return;
    }

    if (isDraggingPlayhead_)
    {
        const double newPosSeconds = juce::jmax(0.0, viewportXToAbsoluteTime(e.x));
        if (playHeadState_.allowStartupPreRollHold && playHeadState_.isPlaying.load(std::memory_order_acquire))
            playheadPresentation_.cancelPreRollHold();
        listeners_.call([newPosSeconds](Listener& l) { l.playheadPositionChangeRequested(newPosSeconds); });
        requestTransition_ = true;
        // 定位生效后由 VBlank 提交新位置，按播放头新旧矩形增量重绘。
        return;
    }

    // Targets stay anchored at mouse-down. Only the preview transition is relative
    // to the live placement; mouse-up still records the entire gesture as one edit.
    const auto preview = [this](std::optional<PlacementEditPlan> plan) {
        if (!plan || !getStandalonePlacementById(processor_, plan->trackBefore,
                                                  plan->after.placementId, plan->before))
            return;
        if (plan->kind == PlacementEditPlan::Kind::Trim) {
            // The trim setters only shorten existing fades, even when extending again.
            plan->after.fadeInDuration = std::min(plan->before.fadeInDuration, plan->after.fadeInDuration);
            plan->after.fadeOutDuration = std::min(plan->before.fadeOutDuration, plan->after.fadeOutDuration);
        }
        if (applyPlacementEdit(processor_, *plan))
            listeners_.call([this, track = plan->trackAfter](Listener& l) {
                l.placementTimingChanged(track, selectedPlacementIndex_);
            });
    };

    if (currentDragOp_ == DragOperation::TrimLeft || currentDragOp_ == DragOperation::TrimRight) {
        const double pixelsPerSec = camera_.pixelsPerSecond;
        const double deltaSeconds = static_cast<double>(e.x - dragStartPos_.x) / pixelsPerSec;
        const double bpm = processor_.getBpm();
        const SnapSettings snap = processor_.getSnapSettings();
        const double snappedDelta = SnapUtils::snapDelta(deltaSeconds, bpm, snap);
        if (dragOperationPlacementId_ == 0)
            return;
        const auto contentSnapshot = processor_.getContentSnapshot(dragStartPlacement_.contentKey);
        if (contentSnapshot == nullptr)
            return;
        const bool trimStart = currentDragOp_ == DragOperation::TrimLeft;
        const double edge = trimStart
                                ? std::max(0.0, dragStartPlacementSeconds_ + snappedDelta)
                                : dragStartPlacementSeconds_ + trimStartDurationSeconds_ + snappedDelta;
        preview(planPlacementTrim(dragStartPlacement_, *contentSnapshot, dragStartTrackId_, trimStart, edge));
        return;
    }

    if (currentDragOp_ == DragOperation::FadeIn || currentDragOp_ == DragOperation::FadeOut) {
        const double pixelsPerSec = camera_.pixelsPerSecond;
        const double deltaSeconds = static_cast<double>(e.x - dragStartPos_.x) / pixelsPerSec;

        if (dragOperationPlacementId_ == 0)
            return;
        if (currentDragOp_ == DragOperation::FadeIn)
            preview(planPlacementFade(dragStartPlacement_, dragStartTrackId_,
                                      fadeStartInDuration_ + deltaSeconds, std::nullopt));
        else
            preview(planPlacementFade(dragStartPlacement_, dragStartTrackId_, std::nullopt,
                                      fadeStartOutDuration_ - deltaSeconds));
        return;
    }

    if (selectedTrack_ < 0 || selectedTrack_ >= OpenTuneAudioProcessor::MAX_TRACKS)
        return;

    int placementIndex = selectedPlacementIndex_;
    if (selectedPlacementId_ != 0) {
        placementIndex = processor_.findPlacementIndexById(selectedTrack_, selectedPlacementId_);
    }
    if (placementIndex < 0 || placementIndex >= getStandalonePlacementCount(processor_, selectedTrack_))
        return;

    if (isDraggingPlacement_)
    {
        setMouseCursor(juce::MouseCursor::DraggingHandCursor);
        updateMoveDragOverlay(e);
        return;
    }
    else if (isAdjustingGain_)
    {
        auto delta = e.getPosition() - dragStartPos_;
        preview(planPlacementGain(dragStartPlacement_, selectedTrack_,
                                  placementGainFromDrag(dragStartPlacementGain_, delta.y)));
    }
}

void ArrangementViewComponent::dispatchMouseUp(const juce::MouseEvent& e)
{
    const auto editedPlacementId = currentDragOp_ == DragOperation::Gain
                                       ? dragStartPlacementId_
                                       : dragOperationPlacementId_;
    if (editedPlacementId != 0
        && (currentDragOp_ == DragOperation::TrimLeft || currentDragOp_ == DragOperation::TrimRight
            || currentDragOp_ == DragOperation::FadeIn || currentDragOp_ == DragOperation::FadeOut
            || currentDragOp_ == DragOperation::Gain)) {
        StandaloneArrangement::Placement after;
        if (getStandalonePlacementById(processor_, dragStartTrackId_, editedPlacementId, after)) {
            PlacementEditPlan edit;
            edit.trackBefore = dragStartTrackId_;
            edit.trackAfter = dragStartTrackId_;
            edit.before = dragStartPlacement_;
            edit.after = after;
            if (currentDragOp_ == DragOperation::TrimLeft || currentDragOp_ == DragOperation::TrimRight)
                edit.kind = PlacementEditPlan::Kind::Trim;
            else if (currentDragOp_ == DragOperation::FadeIn || currentDragOp_ == DragOperation::FadeOut)
                edit.kind = PlacementEditPlan::Kind::Fade;
            else
                edit.kind = PlacementEditPlan::Kind::Gain;

            performPlacementEdit(processor_, {edit});
        }
    }

    if (isDraggingPlacement_ && currentDragOp_ == DragOperation::Move)
    {
        const auto delta = e.getPosition() - dragStartPos_;
        if (delta.getDistanceFromOrigin() > kPlacementDragThresholdPx)
            finishMoveDrag(e);
    }

    isDraggingPlacement_ = false;
    isAdjustingGain_ = false;
    isDraggingPlayhead_ = false;
    isPanning_ = false;
    currentDragOp_ = DragOperation::None;
    dragOperationPlacementId_ = 0;
    dragStartTrackId_ = -1;
    clearMoveDragOverlay();
    setMouseCursor(juce::MouseCursor::NormalCursor);
}

void ArrangementViewComponent::mouseDoubleClick(const juce::MouseEvent& e)
{
    if (std::exchange(fingerGesture_.suppressDoubleClick, false))
        return;

    auto hit = hitTestPlacement(e.getPosition());
    if (hit.trackId >= 0 && hit.placementIndex >= 0)
    {
        listeners_.call([&](Listener& l) {
            l.placementDoubleClicked(hit.trackId, hit.placementIndex);
        });
    }
}

void ArrangementViewComponent::mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel)
{
    const auto& settings = zoomSensitivity_;

    KeyShortcutConfig::BindingType wheelType;
    if (KeyShortcutConfig::getWheelBindingType(wheel, e.mods, wheelType))
    {
        const KeyShortcutConfig::KeyBinding binding(wheelType, e.mods);

        // Resolve the wheel binding to a ShortcutId BEFORE generic handlePointerShortcut
        // so pointer-anchored horizontal zoom can use the matched shortcut for direction
        // and magnitude (custom wheel bindings may map up/down/left/right arbitrarily).
        const auto id = KeyShortcutConfig::findShortcutForBinding(
            shortcutSettings_, binding, KeyShortcutConfig::kStandaloneArrangementScope);

        if (id == KeyShortcutConfig::ShortcutId::ZoomHorizontalIn
            || id == KeyShortcutConfig::ShortcutId::ZoomHorizontalOut)
        {
            const bool zoomIn = id == KeyShortcutConfig::ShortcutId::ZoomHorizontalIn;
            const float magnitude = std::max(std::abs(wheel.deltaY), std::abs(wheel.deltaX));
            const double anchorViewportX = static_cast<double>(e.x) - kArrangementContentStartX;
            const double anchorTime = camera_.visibleStartSeconds
                + anchorViewportX / camera_.pixelsPerSecond;
            handleHorizontalZoomWheel((zoomIn ? 1.0f : -1.0f) * magnitude,
                                      anchorTime,
                                      anchorViewportX);
            // wheel 不会触发 mouseMove：缩放后立即恢复当前命中的 cursor，
            // 避免 Ctrl 缩放后拖拽手形一直挂到下一次指针移动。
            mouseMove(e);
            return;
        }

        if (handlePointerShortcut(binding))
            return;
    }

    if (e.mods.isCtrlDown() || e.mods.isCommandDown()
        || e.mods.isShiftDown() || e.mods.isAltDown())
        return;

    // Unmodified vertical and horizontal wheel scrolling.
    if (wheel.deltaY != 0.0f)
    {
        int scrollDelta = static_cast<int>(wheel.deltaY * settings.scrollSpeed);
        int newOffset = verticalScrollOffset_ - scrollDelta;
        setVerticalScrollOffset(newOffset);
        listeners_.call([this](Listener& l) { l.verticalScrollChanged(verticalScrollOffset_); });
    }
    
    // Horizontal Scroll via Touchpad/Mouse Horizontal Wheel
    if (wheel.deltaX != 0.0f)
    {
        const double deltaTime = static_cast<double>(-wheel.deltaX * settings.scrollSpeed * 5.0f) / camera_.pixelsPerSecond;
        const auto req = makeViewportRequest(
            TimelineViewportRequest::Kind::Manual,
            camera_.visibleStartSeconds + deltaTime,
            0.0,
            camera_.pixelsPerSecond);
        commitViewportRequest(req);
    }
}

void ArrangementViewComponent::mouseMagnify(const juce::MouseEvent& e, float scaleFactor)
{
    const auto zoom = magnifyScaleToZoom(scaleFactor);
    if (!zoom.apply || camera_.pixelsPerSecond <= 0.0)
        return;

    const double anchorX = static_cast<double>(e.x - kArrangementContentStartX);
    const double anchorTime = camera_.visibleStartSeconds + anchorX / camera_.pixelsPerSecond;
    applyHorizontalZoom(zoom.factor, anchorTime, anchorX);
    mouseMove(e);
}

void ArrangementViewComponent::handleVerticalZoomWheel(float deltaY, bool keepViewportCentre)
{
    if (deltaY == 0.0f)
        return;

    int currentHeight = processor_.getTrackHeight();
    const int viewportHeight = getContentViewportBounds().getHeight();
    const double centreTrack = keepViewportCentre
        ? (verticalScrollOffset_ + viewportHeight * 0.5) / currentHeight
        : 0.0;
    int change = static_cast<int>(deltaY * zoomSensitivity_.verticalZoomFactor * 150);
    change = (change == 0) ? ((deltaY > 0) ? 10 : -10) : change;
    const int newHeight = juce::jlimit(70, 300, currentHeight + change);

    if (newHeight != currentHeight)
    {
        processor_.setTrackHeight(newHeight);
        listeners_.call([newHeight](Listener& l) { l.trackHeightChanged(newHeight); });
        if (keepViewportCentre) {
            setVerticalScrollOffset(juce::roundToInt(centreTrack * newHeight - viewportHeight * 0.5));
            listeners_.call([this](Listener& l) { l.verticalScrollChanged(verticalScrollOffset_); });
        }
        invalidateStableScene();
    }
}

void ArrangementViewComponent::handleHorizontalZoomWheel(float deltaY,
                                                           double anchorTime,
                                                           double anchorViewportX)
{
    if (deltaY == 0.0f)
        return;

    const double zoomFactor = 1.0 + deltaY * zoomSensitivity_.horizontalZoomFactor * 1.7;
    applyHorizontalZoom(zoomFactor, anchorTime, anchorViewportX);
}

void ArrangementViewComponent::applyHorizontalZoom(double zoomFactor,
                                                     double anchorTime,
                                                     double anchorViewportX)
{
    zoomFactor = juce::jlimit(0.5, 1.5, zoomFactor);
    const double oldPps = camera_.pixelsPerSecond;
    const double newPps = oldPps * zoomFactor;

    if (std::abs(newPps - oldPps) > 0.001)
    {
        commitViewportRequest(makeViewportRequest(
            TimelineViewportRequest::Kind::Zoom,
            anchorTime,
            anchorViewportX,
            newPps));
    }
}

void ArrangementViewComponent::handleHorizontalScrollWheel(float deltaY)
{
    if (deltaY == 0.0f)
        return;

    const double deltaTime = static_cast<double>(-deltaY * zoomSensitivity_.scrollSpeed * 10.0f)
        / camera_.pixelsPerSecond;
    commitViewportRequest(makeViewportRequest(
        TimelineViewportRequest::Kind::Manual,
        camera_.visibleStartSeconds + deltaTime,
        0.0,
        camera_.pixelsPerSecond));
}

bool ArrangementViewComponent::handleViewportShortcut(const juce::KeyPress& key)
{
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::ScrollHorizontalLeft, key))
    {
        handleHorizontalScrollWheel(1.0f);
        return true;
    }
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::ScrollHorizontalRight, key))
    {
        handleHorizontalScrollWheel(-1.0f);
        return true;
    }
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::ZoomHorizontalIn, key))
    {
        const double anchorX = getVisibleViewportWidth() * 0.5;
        const double zoomFactor = juce::jlimit(0.5, 1.5,
                                               1.0 + zoomSensitivity_.horizontalZoomFactor * 1.7);
        applyHorizontalZoom(zoomFactor,
                            camera_.visibleStartSeconds + anchorX / camera_.pixelsPerSecond,
                            anchorX);
        return true;
    }
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::ZoomHorizontalOut, key))
    {
        const double anchorX = getVisibleViewportWidth() * 0.5;
        const double zoomFactor = juce::jlimit(0.5, 1.5,
                                               1.0 + zoomSensitivity_.horizontalZoomFactor * 1.7);
        applyHorizontalZoom(1.0 / zoomFactor,
                            camera_.visibleStartSeconds + anchorX / camera_.pixelsPerSecond,
                            anchorX);
        return true;
    }
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::ZoomVerticalIn, key))
    {
        handleVerticalZoomWheel(1.0f, true);
        return true;
    }
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::ZoomVerticalOut, key))
    {
        handleVerticalZoomWheel(-1.0f, true);
        return true;
    }
    return false;
}

bool ArrangementViewComponent::matchesShortcut(KeyShortcutConfig::ShortcutId id,
                                                const juce::KeyPress& key) const
{
    if (pointerShortcutBinding_ != nullptr)
        return KeyShortcutConfig::matchesShortcut(shortcutSettings_, id, *pointerShortcutBinding_);
    return KeyShortcutConfig::matchesShortcut(shortcutSettings_, id, key);
}

bool ArrangementViewComponent::handlePointerShortcut(const KeyShortcutConfig::KeyBinding& binding)
{
    const auto id = KeyShortcutConfig::findShortcutForBinding(
        shortcutSettings_, binding, KeyShortcutConfig::kStandaloneArrangementScope);
    if (id == KeyShortcutConfig::ShortcutId::Count)
        return false;

    pointerShortcutBinding_ = &binding;
    const bool handled = keyPressed(juce::KeyPress(0, binding.modifiers, 0));
    pointerShortcutBinding_ = nullptr;
    if (!handled)
        listeners_.call([&](Listener& listener) { listener.pointerShortcutRequested(id); });
    return true;
}

bool ArrangementViewComponent::keyPressed(const juce::KeyPress& key)
{
    auto selection = getArrangementSelectionState();
    syncPrimarySelection(selection);
    auto& selectedPlacements = selection.placements;

    const bool placementNudge =
        matchesShortcut(KeyShortcutConfig::ShortcutId::NudgeLeft, key)
        || matchesShortcut(KeyShortcutConfig::ShortcutId::NudgeRight, key);
    if (!placementNudge && handleViewportShortcut(key))
        return true;

    if (matchesShortcut(KeyShortcutConfig::ShortcutId::SelectAll, key))
    {
        selectAllPlacementsInTrack(selectedPlacements, selectedTrack_);
        if (!selectedPlacements.empty()) {
            const auto& firstKey = *selectedPlacements.begin();
            hasShiftAnchor_ = true;
            shiftAnchor_ = firstKey;
            commitPlacementSelection(std::move(selection), firstKey);
        } else {
            commitEmptyPlacementSelection(std::move(selection));
        }
        return true;
    }

    // CopyClips 鈥?Ctrl+C
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::Copy, key))
    {
        if (!selectedPlacements.empty())
        {
            std::vector<PlacementClipEntry> entries;
            for (const auto& sel : selectedPlacements)
            {
                StandaloneArrangement::Placement placement;
                if (getStandalonePlacementById(processor_, sel.trackId, sel.placementId, placement))
                {
                    PlacementClipEntry entry;
                    entry.sourceContentKey = placement.contentKey;
                    entry.clipInSeconds = placement.clipInSeconds;
                    entry.durationSeconds = placement.durationSeconds;
                    entry.gain = placement.gain;
                    entry.fadeInDuration = placement.fadeInDuration;
                    entry.fadeOutDuration = placement.fadeOutDuration;
                    entry.name = placement.name;
                    entries.push_back(std::move(entry));
                }
            }
            processor_.getClipClipboard().store(std::move(entries));
        }
        return true;
    }

    // PasteClips 鈥?Ctrl+V (at playhead)
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::Paste, key))
    {
        auto& clipboard = processor_.getClipClipboard();
        if (clipboard.hasEntries())
        {
            double pasteTime = playHeadState_.getPresentedPositionSeconds();
            if (pasteTime < 0.0) pasteTime = 0.0;
            std::vector<PlacementCopyRequest> requests;
            requests.reserve(clipboard.entries().size());
            for (const auto& entry : clipboard.entries())
            {
                StandaloneArrangement::Placement source;
                source.contentKey = entry.sourceContentKey;
                source.clipInSeconds = entry.clipInSeconds;
                source.durationSeconds = entry.durationSeconds;
                source.gain = entry.gain;
                source.fadeInDuration = entry.fadeInDuration;
                source.fadeOutDuration = entry.fadeOutDuration;
                source.name = entry.name;
                requests.push_back({std::move(source), selectedTrack_, pasteTime, false});
                pasteTime += entry.durationSeconds; // chain placements sequentially
            }

            std::vector<PlacementCopyResult> copies;
            performPlacementCopy(processor_, requests, copies);
        }
        return true;
    }

    // DuplicateClip 鈥?Ctrl+D
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::DuplicateClip, key))
    {
        if (selectedPlacementId_ != 0 && selectedTrack_ >= 0)
        {
            StandaloneArrangement::Placement placement;
            if (getStandalonePlacementById(processor_, selectedTrack_, selectedPlacementId_, placement))
            {
                std::vector<PlacementCopyResult> copies;
                performPlacementCopy(processor_,
                    {{placement, selectedTrack_, placement.timelineStartSeconds, true, true}}, copies);
                if (!copies.empty())
                {
                    const int dupTrack = selectedTrack_;
                    const auto duplicateId = copies.front().placement.placementId;
                    clearPlacementSelection(selectedPlacements);
                    selectedPlacements.insert(PlacementSelectionKey{dupTrack, duplicateId});
                    hasShiftAnchor_ = true;
                    shiftAnchor_ = PlacementSelectionKey{dupTrack, duplicateId};
                    commitPlacementSelection(std::move(selection),
                                             PlacementSelectionKey{dupTrack, duplicateId});

                    listeners_.call([this](Listener& l) {
                        l.placementTimingChanged(selectedTrack_, selectedPlacementIndex_);
                    });
                }
            }
        }
        return true;
    }

    if (matchesShortcut(KeyShortcutConfig::ShortcutId::SplitClip, key))
    {
        if (selectedTrack_ < 0 || selectedTrack_ >= OpenTuneAudioProcessor::MAX_TRACKS)
            return true;

        double splitSeconds = playHeadState_.getPresentedPositionSeconds();
        bool anySplit = false;

        // Copy selected placements to a vector to avoid iterator invalidation during split
        std::vector<std::pair<int, uint64_t>> toSplit;
        for (const auto& sel : selectedPlacements)
            toSplit.emplace_back(sel.trackId, sel.placementId);

        for (const auto& [trackId, placementId] : toSplit)
        {
            StandaloneArrangement::Placement placement;
            if (!getStandalonePlacementById(processor_, trackId, placementId, placement)) continue;

            const auto snapshot = processor_.getContentSnapshot(placement.contentKey);
            if (snapshot == nullptr) continue;
            const auto plan = planPlacementSplit(placement, *snapshot, splitSeconds);
            if (plan.issue != PlacementSplitIssue::None) continue;
            SplitOutcome outcome;
            if (performPlacementSplit(processor_, trackId, placementId, plan, outcome).undoEntryId != 0)
                anySplit = true;
        }

        if (anySplit)
        {
            auto updatedSelection = getArrangementSelectionState();
            const PlacementSelectionKey primary{
                updatedSelection.activeTrackId,
                updatedSelection.selectedPlacementIds[static_cast<size_t>(updatedSelection.activeTrackId)]};
            if (primary.trackId >= 0 && primary.placementId != 0)
                commitPlacementSelection(std::move(updatedSelection), primary);
            else
                commitEmptyPlacementSelection(std::move(updatedSelection));

            listeners_.call([this](Listener& l) {
                l.placementTimingChanged(selectedTrack_, selectedPlacementIndex_);
            });
        }
        return true;
    }

    if (matchesShortcut(KeyShortcutConfig::ShortcutId::MergeClips, key))
    {
        if (selectedTrack_ < 0 || selectedTrack_ >= OpenTuneAudioProcessor::MAX_TRACKS)
            return true;

        const int placementCount = getStandalonePlacementCount(processor_, selectedTrack_);
        if (selectedPlacementIndex_ < 0 || selectedPlacementIndex_ + 1 >= placementCount)
            return true;

        StandaloneArrangement::Placement leadingPlacement;
        StandaloneArrangement::Placement trailingPlacement;
        if (!getStandalonePlacementByIndex(processor_, selectedTrack_, selectedPlacementIndex_, leadingPlacement)
            || !getStandalonePlacementByIndex(processor_, selectedTrack_, selectedPlacementIndex_ + 1, trailingPlacement)) {
            return true;
        }

        const auto leadingSnapshot = processor_.getContentSnapshot(leadingPlacement.contentKey);
        const auto trailingSnapshot = processor_.getContentSnapshot(trailingPlacement.contentKey);
        if (leadingSnapshot == nullptr || trailingSnapshot == nullptr)
            return true;
        const auto plan = planPlacementMerge(selectedTrack_, leadingPlacement, *leadingSnapshot,
                                             selectedTrack_, trailingPlacement, *trailingSnapshot);
        if (plan.issue != PlacementMergeIssue::None)
            return true;
        MergeOutcome outcome;
        if (performPlacementMerge(processor_, plan, outcome).undoEntryId != 0) {
            auto updatedSelection = getArrangementSelectionState();
            if (outcome.mergedPlacementId != 0) {
                commitPlacementSelection(std::move(updatedSelection),
                    PlacementSelectionKey{selectedTrack_, outcome.mergedPlacementId});
            } else {
                commitEmptyPlacementSelection(std::move(updatedSelection));
            }
            listeners_.call([this](Listener& l) {
                l.placementTimingChanged(selectedTrack_, selectedPlacementIndex_);
            });
        }
        return true;
    }

    if (matchesShortcut(KeyShortcutConfig::ShortcutId::Delete, key))
    {
        std::vector<PlacementKey> toDelete;
        toDelete.reserve(selectedPlacements.size());
        for (const auto& sel : selectedPlacements)
            toDelete.push_back({sel.trackId, sel.placementId});
        std::vector<DeleteOutcome> outcomes;
        performPlacementDelete(processor_, toDelete, outcomes);

        if (!outcomes.empty())
            commitEmptyPlacementSelection();
        return true;
    }

    // Nudge Left 鈥?move selected placements earlier by 10ms
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::NudgeLeft, key))
    {
        std::vector<MultiMovePlacementAction::Entry> movedEntries;
        movedEntries.reserve(selectedPlacements.size());
        for (const auto& sel : selectedPlacements)
        {
            StandaloneArrangement::Placement placement;
            if (getStandalonePlacementById(processor_, sel.trackId, sel.placementId, placement))
            {
                const double oldStart = placement.timelineStartSeconds;
                const double newStart = std::max(0.0, oldStart - 0.01);
                if (std::abs(newStart - oldStart) <= 1.0e-9)
                    continue;
                movedEntries.push_back({sel.trackId, sel.trackId, sel.placementId, oldStart, newStart});
            }
        }

        if (!movedEntries.empty())
        {
            const PlacementKey nudgeKey{selectedTrack_, selectedPlacementId_};
            if (performPlacementMove(processor_, movedEntries, nudgeKey).undoEntryId != 0) {
                listeners_.call([this](Listener& l) {
                    l.placementTimingChanged(selectedTrack_, selectedPlacementIndex_);
                });
            }
        }
        return true;
    }

    // Nudge Right 鈥?move selected placements later by 10ms
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::NudgeRight, key))
    {
        std::vector<MultiMovePlacementAction::Entry> movedEntries;
        movedEntries.reserve(selectedPlacements.size());
        for (const auto& sel : selectedPlacements)
        {
            StandaloneArrangement::Placement placement;
            if (getStandalonePlacementById(processor_, sel.trackId, sel.placementId, placement))
            {
                const double oldStart = placement.timelineStartSeconds;
                const double newStart = std::max(0.0, oldStart + 0.01);
                if (std::abs(newStart - oldStart) <= 1.0e-9)
                    continue;
                movedEntries.push_back({sel.trackId, sel.trackId, sel.placementId, oldStart, newStart});
            }
        }

        if (!movedEntries.empty())
        {
            const PlacementKey nudgeKey{selectedTrack_, selectedPlacementId_};
            if (performPlacementMove(processor_, movedEntries, nudgeKey).undoEntryId != 0) {
                listeners_.call([this](Listener& l) {
                    l.placementTimingChanged(selectedTrack_, selectedPlacementIndex_);
                });
            }
        }
        return true;
    }

    // ToggleSnap 鈥?Ctrl+Shift+S
    if (matchesShortcut(KeyShortcutConfig::ShortcutId::ToggleSnap, key))
    {
        auto snap = processor_.getSnapSettings();
        snap.enabled = !snap.enabled;
        if (!snap.enabled) {
            snap.mode = SnapSettings::Mode::Off;
        } else if (snap.mode == SnapSettings::Mode::Off) {
            snap.mode = SnapSettings::Mode::Beat;
        }
        processor_.setSnapSettings(snap);
        return true;
    }

    return false;
}

// ============================================================================
// 澶氶€夊疄鐜?
// ============================================================================

ArrangementViewComponent::PlacementSelectionState
ArrangementViewComponent::getArrangementSelectionState() const
{
    const auto* arrangement = processor_.getStandaloneArrangement();
    return arrangement != nullptr ? arrangement->getSelectionState() : PlacementSelectionState{};
}

void ArrangementViewComponent::syncPrimarySelection(const PlacementSelectionState& selection)
{
    selectedTrack_ = -1;
    selectedPlacementIndex_ = -1;
    selectedPlacementId_ = 0;

    const auto placementId = selection.selectedPlacementIds[static_cast<size_t>(selection.activeTrackId)];
    if (placementId != 0)
    {
        selectedTrack_ = selection.activeTrackId;
        selectedPlacementId_ = placementId;
        selectedPlacementIndex_ = processor_.findPlacementIndexById(selectedTrack_, placementId);
    }
}

bool ArrangementViewComponent::isPlacementSelected(
    const std::set<PlacementSelectionKey>& selection,
    int trackId,
    uint64_t placementId) const
{
    return selection.count(PlacementSelectionKey{trackId, placementId}) > 0;
}

void ArrangementViewComponent::togglePlacementSelection(
    std::set<PlacementSelectionKey>& selection,
    int trackId,
    uint64_t placementId)
{
    const PlacementSelectionKey key{trackId, placementId};
    const auto it = selection.find(key);
    if (it != selection.end())
    {
        selection.erase(it);
    }
    else
        selection.insert(key);
}

void ArrangementViewComponent::clearPlacementSelection(
    std::set<PlacementSelectionKey>& selection)
{
    selection.clear();
    hasShiftAnchor_ = false;
}

void ArrangementViewComponent::selectPlacementsInRange(
                                                       std::set<PlacementSelectionKey>& selection,
                                                       const PlacementSelectionKey& from,
                                                       const PlacementSelectionKey& to)
{
    if (from.trackId == to.trackId)
    {
        double fromStart = 0.0;
        double toStart = 0.0;
        getStandalonePlacementStartSeconds(processor_, from.trackId, from.placementId, fromStart);
        getStandalonePlacementStartSeconds(processor_, to.trackId, to.placementId, toStart);
        double minTime = std::min(fromStart, toStart);
        double maxTime = std::max(fromStart, toStart);

        for (int i = 0; i < getStandalonePlacementCount(processor_, from.trackId); ++i)
        {
            const uint64_t placementId = processor_.getPlacementId(from.trackId, i);
            double placementStartSeconds = 0.0;
            getStandalonePlacementStartSeconds(processor_, from.trackId, placementId, placementStartSeconds);
            if (placementStartSeconds >= minTime && placementStartSeconds <= maxTime)
            {
                selection.insert(PlacementSelectionKey{from.trackId, placementId});
            }
        }
    }
    else
    {
        int minTrack = std::min(from.trackId, to.trackId);
        int maxTrack = std::max(from.trackId, to.trackId);
        double fromStart = 0.0;
        double toStart = 0.0;
        getStandalonePlacementStartSeconds(processor_, from.trackId, from.placementId, fromStart);
        getStandalonePlacementStartSeconds(processor_, to.trackId, to.placementId, toStart);
        double minTime = std::min(fromStart, toStart);
        double maxTime = std::max(fromStart, toStart);

        for (int trackId = minTrack; trackId <= maxTrack; ++trackId)
        {
            for (int i = 0; i < getStandalonePlacementCount(processor_, trackId); ++i)
            {
                const uint64_t placementId = processor_.getPlacementId(trackId, i);
                double placementStartSeconds = 0.0;
                getStandalonePlacementStartSeconds(processor_, trackId, placementId, placementStartSeconds);
                if (placementStartSeconds >= minTime && placementStartSeconds <= maxTime)
                {
                    selection.insert(PlacementSelectionKey{trackId, placementId});
                }
            }
        }
    }
}

void ArrangementViewComponent::selectAllPlacementsInTrack(
    std::set<PlacementSelectionKey>& selection,
    int trackId)
{
    if (trackId < 0 || trackId >= OpenTuneAudioProcessor::MAX_TRACKS) return;

    clearPlacementSelection(selection);

    const int placementCount = getStandalonePlacementCount(processor_, trackId);
    for (int i = 0; i < placementCount; ++i)
    {
        const uint64_t placementId = processor_.getPlacementId(trackId, i);
        selection.insert(PlacementSelectionKey{trackId, placementId});
    }
}

void ArrangementViewComponent::commitPlacementSelection(
    PlacementSelectionState selection,
    PlacementSelectionKey primary)
{
    selection.activeTrackId = primary.trackId;
    selection.selectedPlacementIds[static_cast<size_t>(primary.trackId)] = primary.placementId;

    applyPlacementSelection(selection);
}

void ArrangementViewComponent::commitEmptyPlacementSelection(PlacementSelectionState selection)
{
    selection.placements.clear();
    selection.selectedPlacementIds.fill(0);
    hasShiftAnchor_ = false;
    applyPlacementSelection(selection);
}

void ArrangementViewComponent::applyPlacementSelection(const PlacementSelectionState& selection)
{
    auto* arrangement = processor_.getStandaloneArrangement();
    const auto previous = arrangement ? arrangement->getSelectedPlacements() : PlacementKeys{};
    if (arrangement)
        arrangement->setSelectionState(selection);

    syncPrimarySelection(selection);
    listeners_.call([this](Listener& l) {
        l.placementSelectionChanged(selectedTrack_, selectedPlacementId_);
    });

    if (!arrangement || !viewportSurface_.isValid())
        return;

    // The model resolves stable track identities and discards retired placements.
    const auto selected = arrangement->getSelectedPlacements();
    PlacementKeys changed;
    std::set_symmetric_difference(previous.begin(), previous.end(), selected.begin(), selected.end(),
                                  std::inserter(changed, changed.end()));
    if (changed.empty())
        return;

    const auto dirty = placementRegions(changed);
    if (dirty.isEmpty())
        return;
    // Playback preparation can evict the beginning of the retained page. Check the
    // surface's tiles, not the current camera (which may already have moved on).
    const auto viewport = getContentViewportBounds();
    constexpr int width = TimelineCompositeCache::kTileWidthPx;
    constexpr int height = TimelineCompositeCache::kWorldTileHeight;
    const auto firstTile = surfaceOriginPx_ / width;
    const auto lastTile = (surfaceOriginPx_ + viewport.getWidth() - 1) / width;
    const int lastRow = (verticalScrollOffset_ + viewport.getHeight() - 1) / height;
    for (auto tt = firstTile; tt <= lastTile; ++tt) {
        for (int row = verticalScrollOffset_ / height; row <= lastRow; ++row) {
            const juce::Rectangle<int> tile(static_cast<int>(tt * width - surfaceOriginPx_),
                                             row * height - verticalScrollOffset_, width, height);
            if (!dirty.intersectsRectangle((tile.toFloat() * renderScale_).getSmallestIntegerContainer()))
                continue;

            const TimelineCompositeCache::TileKey key{tt, row};
            compositeCache_.prepareTile(lastBgSignature_, lastFgSignature_, key,
                [this](auto& g, auto b, auto k) { buildCompositeBackground(g, b, k); },
                [this](auto& g, auto b, auto k) { buildCompositeForeground(g, b, k); });
            const auto* entry = compositeCache_.findTile(key);
            if (!entry || !entry->hasBackgroundFor(lastBgSignature_) || !entry->hasForegroundFor(lastFgSignature_))
                return;
        }
    }

    for (const auto& region : dirty)
        viewportSurface_.clear(region, juce::Colours::transparentBlack);
    composeSurface(firstTile, lastTile, dirty, selected);
    const auto destination = surfaceDestination();
    const auto toComponent = juce::AffineTransform::scale(destination.getWidth() / viewportSurface_.getWidth(),
                                                          destination.getHeight() / viewportSurface_.getHeight())
                                 .translated(destination.getX(), destination.getY());
    for (const auto& region : dirty) {
        const auto bounds = region.toFloat().transformedBy(toComponent).getSmallestIntegerContainer();
        repaint(bounds.getIntersection(viewport));
    }
}

void ArrangementViewComponent::commitEmptyPlacementSelection()
{
    commitEmptyPlacementSelection(getArrangementSelectionState());
}

void ArrangementViewComponent::commitSinglePlacementSelection(int trackId, uint64_t placementId)
{
    // What a plain click does: on a clip that is not selected (mouseDown), or on an empty area (placementId 0).
    if (placementId == 0)
    {
        commitEmptyPlacementSelection();
        return;
    }
    auto selection = getArrangementSelectionState();
    clearPlacementSelection(selection.placements);
    selection.placements.insert(PlacementSelectionKey{trackId, placementId});
    shiftAnchor_ = PlacementSelectionKey{trackId, placementId};
    hasShiftAnchor_ = true;
    commitPlacementSelection(std::move(selection), PlacementSelectionKey{trackId, placementId});
}

// ============================================================================
// ViewMapper construction
// ============================================================================

ViewMapper ArrangementViewComponent::makeViewMapper() const noexcept
{
    const auto viewportBounds = getContentViewportBounds();
    return ViewMapper{
        camera_.visibleStartSeconds,
        camera_.pixelsPerSecond,
        kArrangementContentStartX,
        viewportBounds.getWidth(),
        viewportBounds.getHeight(),
        1.0f,  // pixelsPerSemitone (not used in ArrangementView)
        0.0f,  // verticalScrollOffset (not used in ArrangementView)
        127.0f // maxMidi (not used in ArrangementView)
    };
}

} // namespace OpenTune
