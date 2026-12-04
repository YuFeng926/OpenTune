#pragma once

/**
 * 排列视图组件
 * 
 * 显示多轨道的音频片段排列视图，支持：
 * - 片段显示与拖拽
 * - 波形可视化（通过 WaveformMipmapCache）
 * - 时间标尺和网格
 * - 播放头位置显示（通过 paint() 直接绘制）
 */

#include <juce_gui_basics/juce_gui_basics.h>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <set>
#include <map>
#include <optional>
#include "UIColors.h"
#include "SmallButton.h"
#include "WaveformMipmap.h"
#include "ViewMapper.h"
#include "TimelineViewportCamera.h"
#include "TimelineViewportPolicy.h"
#include "TimelineCompositeCache.h"
#include "../../StandaloneArrangement.h"
#include "../Utils/ZoomSensitivityConfig.h"
#include "../Utils/KeyShortcutConfig.h"
#include "../../Utils/TimelineDisplayMode.h"
#include "../../Utils/TrackConstants.h"

namespace OpenTune {

class OpenTuneAudioProcessor;
struct PlayHeadState;

struct ArrangementViewComponentTestProbe;

// ============================================================================
// Arrangement Vertical Window — defines the vertical viewport state
// ============================================================================

struct ArrangementVerticalWindow {
    int trackHeight = 0;
    int worldTopY = 0;                 // world-space tile origin y
    int viewportContentHeight = 0;     // visible content area height (excluding ruler)

    int firstTrack() const {
        return trackHeight > 0 ? worldTopY / trackHeight : 0;
    }

    int lastTrackExclusive() const {
        if (trackHeight <= 0) return 0;
        const int totalPx = worldTopY + viewportContentHeight;
        return (totalPx + trackHeight - 1) / trackHeight;  // ceil division
    }

};

// ============================================================================
// Import Drop Preview — transient UI-only state for drag-drop visual feedback
// ============================================================================

struct ImportDropPreview {
    bool active = false;
    int targetTrackId = -1;        // -1 = none, track index for existing-track drop
    bool isNewTrack = false;       // true = blank-area drop; render a "new track" indicator
    int visibleTrackCount = 0;     // current visible track count (for positioning new-track indicator)
    int trackHeight = 100;         // track lane height in pixels (for positioning; avoids paint() processor read)
};

class ArrangementViewComponent : public juce::Component,
                                 public juce::ScrollBar::Listener,
                                 private juce::Timer
{
public:
    class Listener
    {
    public:
        virtual ~Listener() = default;
        virtual void placementSelectionChanged(int trackId, uint64_t placementId) = 0;
        virtual void placementTimingChanged(int trackId, int placementIndex) = 0;
        virtual void placementDoubleClicked(int /*trackId*/, int /*placementIndex*/) {}
        // Y轴缩放回调 - 通知外部轨道高度变化（用于同步TrackPanel）
        virtual void trackHeightChanged(int newHeight) { juce::ignoreUnused(newHeight); }
        // Y轴滚动回调 - 通知外部垂直滚动偏移变化（用于同步TrackPanel）
        virtual void verticalScrollChanged(int newOffset) { juce::ignoreUnused(newOffset); }
        virtual void scrollModeChanged(bool isContinuous) { juce::ignoreUnused(isContinuous); }
        virtual void timelineDisplayModeChanged(TimelineDisplayMode mode) { juce::ignoreUnused(mode); }
        // 手动滚动/缩放（activateTimelineCamera）后通知，供提示卡等跟随更新
        virtual void arrangementViewportChanged() {}
        // View emits playhead position requests only (ruler seek / empty-space seek).
        // The editor owns transport decisions; the view never drives transport state.
        virtual bool playheadPositionChangeRequested(double /*timeSeconds*/) { return false; }
        virtual bool pointerShortcutRequested(KeyShortcutConfig::ShortcutId /*id*/) { return false; }
        virtual void playPauseToggleRequested() {}
    };

    ArrangementViewComponent(OpenTuneAudioProcessor& processor);
    ~ArrangementViewComponent() override;

    void paint(juce::Graphics& g) override;
    void resized() override;
    void onHeartbeatTick();
    // 命令提交当次把呈现秒写入播放头缓存并重绘：暂停 seek 的首个新帧提前一帧。
    void commitPresentedPlayhead();

    void mouseDown(const juce::MouseEvent& e) override;
    void mouseDrag(const juce::MouseEvent& e) override;
    void mouseMove(const juce::MouseEvent& e) override;
    void mouseUp(const juce::MouseEvent& e) override;
    void mouseDoubleClick(const juce::MouseEvent& e) override;
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override;
    void mouseMagnify(const juce::MouseEvent& e, float scaleFactor) override;
    bool keyPressed(const juce::KeyPress& key) override;
    bool handleViewportShortcut(const juce::KeyPress& key);
    bool dispatchPointerShortcut(const KeyShortcutConfig::KeyBinding& binding)
    {
        return handlePointerShortcut(binding);
    }

    void scrollBarMoved(juce::ScrollBar* scrollBar, double newRangeStart) override;

    void setPlayheadColour(juce::Colour colour) {
        playheadColour_ = colour;
        repaint();
    }

    void commitViewportRequest(TimelineViewportRequest req);
    TimelineViewportCamera timelineCamera() const noexcept { return camera_; }
    void activateTimelineCamera(TimelineViewportCamera camera);
    int timelinePolicyViewportWidth() const noexcept { return getVisibleViewportWidth(); }
    void setVerticalScrollOffset(int offset);
    void setVisibleTrackCount(int count);
    void setZoomSensitivity(const ZoomSensitivityConfig::ZoomSensitivitySettings& settings) { zoomSensitivity_ = settings; }
    void setShortcutSettings(const KeyShortcutConfig::KeyShortcutSettings& settings) { shortcutSettings_ = settings; }
    void setTimelineDisplayMode(TimelineDisplayMode mode);
    TimelineDisplayMode getTimelineDisplayMode() const noexcept { return displayMode_; }
    void refreshLocalizedText();

    // 缩放状态管理
    void resetUserZoomFlag() { userHasManuallyZoomed_ = false; }

    void addListener(Listener* listener);
    void removeListener(Listener* listener);
    void requestContentRedraw();
    void requestThemeRedraw();

    // Import drop preview (transient, UI-only)
    void setImportDropPreview(const ImportDropPreview& preview);
    void clearImportDropPreview();

    // Public geometry queries for import target resolution
    int trackIdForViewportY(int y) const noexcept;
    double viewportXToAbsoluteTime(int x) const;
    int getRulerHeight() const noexcept { return rulerHeight_; }
    juce::Rectangle<int> getClipBounds(int trackId, int placementIndex) const { return getPlacementBounds(trackId, placementIndex); }

    // Commits a plain click on one clip, or an empty area when placementId is 0: the selection the editor's
    // selection context and the control API's ui.setSelection both predict and observe.
    void commitSinglePlacementSelection(int trackId, uint64_t placementId);

private:
    friend struct ArrangementViewComponentTestProbe;

    bool matchesShortcut(KeyShortcutConfig::ShortcutId id, const juce::KeyPress& key) const;
    bool handlePointerShortcut(const KeyShortcutConfig::KeyBinding& binding);

    enum class DragOperation { None, Move, Gain, TrimLeft, TrimRight, FadeIn, FadeOut };



    // Camera-derived state
    ViewMapper makeViewMapper() const noexcept;

    struct HitTestResult {
        int trackId{-1};
        int placementIndex{-1};
        juce::Rectangle<int> placementBounds;
        bool isTopEdge{false};
        bool isLeftEdge{false};
        bool isRightEdge{false};
        bool isFadeInHandle{false};
        bool isFadeOutHandle{false};
    };

    HitTestResult hitTestPlacement(juce::Point<int> p) const;

    juce::Rectangle<int> getTrackLaneBounds(int trackId) const;
    juce::Rectangle<int> buildProjectedPlacementBounds(int trackId, int placementIndex) const;
    juce::Rectangle<int> getPlacementBounds(int trackId, int placementIndex) const;

    // 时间 ↔ 像素坐标（委托给 ViewMapper）
    int absoluteTimeToViewportX(double seconds) const;
    int getTotalContentWidth() const;
    int getVisibleViewportWidth() const;
    juce::Rectangle<int> getContentViewportBounds() const;
    void rebuildContentMetrics();
    void cancelTilePreparation() noexcept;
    void timerCallback() override;
    void handleVerticalZoomWheel(float deltaY, bool keepViewportCentre = false);
    void handleHorizontalZoomWheel(float deltaY, double anchorTime, double anchorViewportX);
    void applyHorizontalZoom(double zoomFactor, double anchorTime, double anchorViewportX);
    void handleHorizontalScrollWheel(float deltaY);
    TimelineViewportRequest makeViewportRequest(
        TimelineViewportRequest::Kind kind,
        double targetTime,
        double anchorViewportX,
        double pps) const;

    void onScrollVBlankCallback(double timestampSec);
    double paintedBlockStartSeconds_ = -1.0;  // 产出当前显示值那份投影的块起点
    bool playheadIsPlayingForPaint_ = false;  // 与 playheadTimeForPaint_ 同帧提交的播放态
    // 应用「显示不回退」规则并记录本帧显示值；块内回退保持，真实回退跟随。
    // 显示值与块起点必须来自调用方传入的同一次一致快照。
    double resolveDisplayedPlayheadSeconds(double candidateSeconds,
                                            double blockStartSeconds,
                                            bool fromProjection);

    // 播放头呈现提交：缓存（位置与播放态）、脏区账本与重绘的唯一写点。
    void commitPlayheadPresentation(double seconds, bool playing);

private:
    void updateScrollBars();
    void rebuildTimelineCoverage();
    void invalidateStableScene();
    void updateMoveDragOverlay(const juce::MouseEvent& e);
    void clearMoveDragOverlay();
    void drawPlayhead(juce::Graphics& g);
    void drawImportDropPreview(juce::Graphics& g);
    void drawMoveDragOverlay(juce::Graphics& g);

    OpenTuneAudioProcessor& processor_;
    const PlayHeadState& playHeadState_;
    juce::ListenerList<Listener> listeners_;

    bool buildWaveformCaches(double timeBudgetMs);
    void preparePlaybackCoverage();

    // ===== view retained surface =====
    juce::Image viewportSurface_{};
    juce::Image themeBackdrop_{};
    void rebuildThemeBackdrop();
    int64_t surfaceOriginPx_ = 0;   // llround(visibleStartSeconds * pps) at last surface render
    double  surfacePps_ = 0.0;      // pps at last surface render; change → full rebuild
    juce::Rectangle<int> lastPlayheadRect_{};  // previous frame playhead presentation rect
    // 有效倍率（peer/host/root transform 真实绘制栈）；0 = 尚未从 paint 捕获
    float renderScale_ = 0.0f;

    // Presentation-only bounded ease-out transition for Continuous follow
    // return-to-centre. Not transport truth; not shared; cleared on mode switch.
    // Driven by the VBlank timestamp, not a per-frame low-pass.
    // requestTransition_ is an explicit one-shot arm signal: set by user
    // ruler/empty seek, playhead drag, or the stop→play edge. VBlank consumes
    // it once. Normal continuous playback never arms it — camera follows the
    // target directly with no subpixel-threshold auto-trigger.
    bool transitionActive_ = false;
    double transitionStartTimestamp_ = 0.0;
    double transitionStartVisibleSeconds_ = 0.0;
    bool requestTransition_ = false;
    static constexpr double kContinuousTransitionDurationSec = 0.18;

    // ---- View retained surface helper methods ----
    juce::Rectangle<int> timeAxisRect() const noexcept;
    void surfaceInvalidate();
    void surfaceRebuildFromReadyTiles(int64_t firstTile, int64_t lastTile);
    void surfaceScrollAndFillExposed(int64_t newOriginPx, int64_t firstTile, int64_t lastTile);
    juce::Rectangle<int> playheadDirtyRect() const;
    // ---- Timeline rendering pipeline ----
    TimelineViewportCamera camera_{0.0, TimelineViewportCamera::kDefaultPixelsPerSecond};
    double tileCoverageStartSeconds_ = 0.0;
    double tileCoverageEndSeconds_ = 0.0;
    WaveformMipmapCache waveformMipmapCache_;

    // Last render background signature — only used to detect BPM/time sig/display mode changes
    BackgroundGenerationSignature lastBgSignature_{};
    // Last render foreground signature — only used to detect content/selection revision changes
    ForegroundGenerationSignature lastFgSignature_{};

    juce::ScrollBar horizontalScrollBar_{ false };
    juce::ScrollBar verticalScrollBar_{ true };
    juce::TextButton scrollModeToggleButton_;
    SmallButton timeUnitToggleButton_;
    SmallButtonLookAndFeel smallButtonLookAndFeel_;

    enum class ScrollMode { Page, Continuous };
    ScrollMode scrollMode_{ ScrollMode::Page };

    TimelineDisplayMode displayMode_ = TimelineDisplayMode::Time;

    bool lastObservedPlayHeadPlaying_{false};

    juce::Colour playheadColour_{UIColors::playhead};
    int verticalScrollOffset_{0};
    int visibleTrackCount_{kDefaultVisibleTracks};  // synced from TrackPanel via PluginEditor

    struct ContentMetrics {
        uint64_t revision = 0;
        double maxEndTimeSeconds = 60.0 * 5.0;
        int totalContentWidthPx = 0;
    };

    ContentMetrics contentMetrics_;
    uint64_t waveformRevision_ = 0;
    uint64_t lastWaveformSyncRevision_ = 0;

    // ---- Composite cache (new tile pipeline) ----
    mutable TimelineCompositeCache compositeCache_;

    BackgroundGenerationSignature makeBackgroundSignature() const;
    ForegroundGenerationSignature makeForegroundSignature() const;
    uint64_t computeSelectionRevision() const noexcept;
    void buildCompositeBackground(juce::Graphics& g, juce::Rectangle<int> tileBounds,
                                  TimelineCompositeCache::TileKey key);
    void buildCompositeForeground(juce::Graphics& g, juce::Rectangle<int> tileBounds,
                                  TimelineCompositeCache::TileKey key);
    void prepareCoverageCompositeTiles();

    // Smooth scrolling
    // 用户是否手动调整过缩放（用于避免自动缩放覆盖用户设置）
    bool userHasManuallyZoomed_ = false;
    bool playbackCoveragePreparationActive_ = false;
    int64_t playbackPrepareNextTile_ = 0;
    int64_t playbackPrepareFirstTile_ = 0;
    int64_t playbackPrepareLastTile_ = -1;
    int playbackPrepareFirstRow_ = 0, playbackPrepareLastRow_ = -1, playbackPrepareNextRow_ = 0;
    BackgroundGenerationSignature playbackPrepareBgSignature_{};
    ForegroundGenerationSignature playbackPrepareFgSignature_{};
    static constexpr int kTilePreparationFrameMs = 16;
    ZoomSensitivityConfig::ZoomSensitivitySettings zoomSensitivity_ = ZoomSensitivityConfig::ZoomSensitivitySettings::getDefault();
    KeyShortcutConfig::KeyShortcutSettings shortcutSettings_ = KeyShortcutConfig::KeyShortcutSettings::getDefault();
    const KeyShortcutConfig::KeyBinding* pointerShortcutBinding_ = nullptr;

    int waveformBuildTickCounter_{ 0 }; // 播放状态下的限频计数器
    bool waveformVisualRefreshPending_{ false };

    int selectedTrack_{0};
    int selectedPlacementIndex_{0};
    uint64_t selectedPlacementId_{0};


    // === 多选支持 ===
    using PlacementSelectionKey = StandaloneArrangement::PlacementSelectionKey;
    using PlacementSelectionState = StandaloneArrangement::SelectionState;
    PlacementSelectionKey shiftAnchor_;
    bool hasShiftAnchor_{false};

    PlacementSelectionState getArrangementSelectionState() const;
    void syncPrimarySelection(const PlacementSelectionState& selection);
    bool isPlacementSelected(const std::set<PlacementSelectionKey>& selection,
                             int trackId, uint64_t placementId) const;
    void togglePlacementSelection(std::set<PlacementSelectionKey>& selection,
                                  int trackId, uint64_t placementId);
    void clearPlacementSelection(std::set<PlacementSelectionKey>& selection);
    void selectPlacementsInRange(std::set<PlacementSelectionKey>& selection,
                                 const PlacementSelectionKey& from,
                                 const PlacementSelectionKey& to);
    void selectAllPlacementsInTrack(std::set<PlacementSelectionKey>& selection, int trackId);
    void commitPlacementSelection(PlacementSelectionState selection,
                                  PlacementSelectionKey primary);
    void commitEmptyPlacementSelection(PlacementSelectionState selection);
    void commitEmptyPlacementSelection();

    // === 多选拖拽状态 ===
    struct MoveDragStartState {
        int trackId = -1;
        uint64_t placementId = 0;
        double startSeconds = 0.0;
        double durationSeconds = 0.0;
        juce::String name;
    };
    std::vector<MoveDragStartState> moveDragStartStates_;
    PlacementSelectionKey moveDragPrimaryStart_{-1, 0};

    struct MoveDragResolvedTarget {
        int trackId = 0;
        double startSeconds = 0.0;
    };

    MoveDragResolvedTarget resolveMoveDragTarget(const MoveDragStartState& state,
                                                 double deltaSeconds,
                                                 int trackDelta) const;

    std::vector<MoveDragStartState> resolveMoveDragParticipants(const HitTestResult& hit) const;
    bool beginMoveDrag(const HitTestResult& hit, juce::Point<int> mousePos);
    void finishMoveDrag(const juce::MouseEvent& e);

    bool isDraggingPlacement_{false};
    bool isAdjustingGain_{false};
    bool isDraggingPlayhead_{false};
    bool isPanning_{false};

    // 手指手势（仅 TouchInput 判定为手指时启用）：空白处拖动平移，双击空白处播放/暂停，
    // 双指捏合按手指连线方向分别缩放时间轴与轨道高度。
    struct FingerGesture
    {
        enum class Mode { Idle, Forwarded, EmptyTap, Panning, Pinch, Ignore };

        Mode mode = Mode::Idle;
        std::map<int, juce::Point<float>> fingers;
        int primaryIndex = -1;
        std::optional<juce::MouseEvent> lastPrimaryEvent;

        juce::Point<float> panStartPos;
        double panStartVisibleSeconds = 0.0;
        int panStartScrollY = 0;

        int pinchA = -1;
        int pinchB = -1;
        juce::Point<float> pinchStartSpan;
        bool pinchZoomsTime = false;
        bool pinchZoomsTracks = false;
        double pinchStartPps = 0.0;
        int pinchStartTrackHeight = 100;
        double pinchAnchorTime = 0.0;
        double pinchAnchorTrack = 0.0;

        bool suppressDoubleClick = false;
    };
    FingerGesture fingerGesture_;

    bool beginFingerPress(const juce::MouseEvent& e);
    bool continueFingerDrag(const juce::MouseEvent& e);
    bool endFingerPress(const juce::MouseEvent& e);
    void beginFingerPinch();
    void updateFingerPinch();
    void dispatchMouseDown(const juce::MouseEvent& e);
    void dispatchMouseDrag(const juce::MouseEvent& e);
    void dispatchMouseUp(const juce::MouseEvent& e);
    // 轴锁定状态（与 InteractionState::AxisLockState 同构，避免跨模块依赖）
    struct AxisLockState {
        enum class Axis { None, Horizontal, Vertical };
        Axis lockedAxis = Axis::None;
        bool decided = false;
        void reset() { lockedAxis = Axis::None; decided = false; }
        Axis resolve(int dx, int dy, int threshold) {
            if (decided) return lockedAxis;
            if (std::abs(dx) > threshold || std::abs(dy) > threshold) {
                lockedAxis = std::abs(dx) >= std::abs(dy) ? Axis::Horizontal : Axis::Vertical;
                decided = true;
                return lockedAxis;
            }
            return Axis::None;
        }
    };
    AxisLockState panAxisLock_;
    juce::Point<int> panStartPos_;
    double panStartVisibleStartSeconds_ = 0.0;
    int panStartVerticalScrollOffset_ = 0;
    juce::Point<int> dragStartPos_;
    juce::Point<int> dragCurrentPos_;
    double dragStartPlacementSeconds_{0.0};
    float dragStartPlacementGain_{1.0f};
    uint64_t dragStartPlacementId_{0};
    int dragStartTrackId_{-1};  // 拖拽开始时的轨道ID（用于跨轨道移动）

    DragOperation currentDragOp_{DragOperation::None};
    double trimStartClipInSeconds_{0.0};
    double trimStartDurationSeconds_{0.0};
    StandaloneArrangement::Placement dragStartPlacement_;
    double fadeStartInDuration_{0.0};
    double fadeStartOutDuration_{0.0};
    uint64_t dragOperationPlacementId_{0};

    // 滚动跟随独立 VBlank 附件（仅负责滚动，不影响 Overlay 的 VBlank）
    std::unique_ptr<juce::VBlankAttachment> scrollVBlankAttachment_;

    // 播放头展示缓存（retained drawing），由 processor-owned PlayHeadState 驱动
    double playheadTimeForPaint_ = 0.0;
    double lastDisplayedPlayheadSeconds_ = -1.0;

    // Import drop preview state (transient, cleared on drop/cancel)
    ImportDropPreview importDropPreview_;

    static constexpr int rulerHeight_ = 30;
};

} // namespace OpenTune
