#pragma once

/**
 * OpenTune 主编辑器窗口
 * 
 * 实现 JUCE AudioProcessorEditor 接口，作为插件的主 UI 界面。
 * 负责协调各个 UI 组件、处理用户交互、管理异步任务等。
 */

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include <mutex>
#include <atomic>
#include "PluginProcessor.h"
#include "UI/ToolIds.h"
#include "UI/ParameterPanel.h"
#include "UI/PianoRollComponent.h"
#include "UI/MenuBarComponent.h"
#include "UI/TransportBarComponent.h"
#include "UI/TopBarComponent.h"
#include "UI/TrackPanelComponent.h"
#include "UI/ArrangementViewComponent.h"
#include "UI/TimelineOverviewComponent.h"
#include "UI/OpenTuneLookAndFeel.h"
#include "UI/OpenTuneTooltipWindow.h"
#include "UI/AuroraLookAndFeel.h"
#include "UI/UIColors.h"
#include "UI/RippleOverlayComponent.h"
#include "UI/DemoTourCallout.h"
#include "UI/TouchSubmenuOpener.h"
#if JUCE_IOS
#include "UI/WebDrawer.h"
#endif
#include "Editor/AutoRenderOverlayComponent.h"
#include "../Editor/RenderBadgeComponent.h"
#include "Utils/PitchShiftSettings.h"
#include "Utils/ExternalEditSession.h"
#include "Utils/AppPreferences.h"
#include "Utils/CursorTheme.h"
#include "Utils/TimelineDisplayMode.h"
#include "Utils/ProjectSession.h"
#include "Utils/LocalizationManager.h"
#include "Utils/ScaleUiMapping.h"
#include "Editor/OnboardingOverlayComponent.h"
#include "StandaloneUiControl.h"
#include "StandaloneMediaOperations.h"

namespace OpenTune {

class OnboardingVisibilityWatcher;
class OnboardingModalWatcher;

class ProjectSession;

// ============================================================================
// Import Drop Target — resolved by the Standalone editor from drag-drop geometry
// ============================================================================

struct ImportDropTarget {
    enum class Kind { ExistingTrack, NewTrack, FallbackActiveTrack };

    Kind kind = Kind::FallbackActiveTrack;
    int trackId = 0;
    std::optional<double> timelineStartSeconds;
};

class OpenTuneAudioProcessorEditor : public juce::AudioProcessorEditor,
                                      public TimelineOverviewComponent::Listener,
                                      public ParameterPanel::Listener,
                                      public MenuBarComponent::Listener,
                                      public TransportBarComponent::Listener,
                                      public TrackPanelComponent::Listener,
                                      public ArrangementViewComponent::Listener,
                                      public PianoRollComponent::Listener,
                                      public juce::FileDragAndDropTarget,
                                      public LanguageChangeListener,  // 语言变化监听
                                      private juce::Timer,
                                      private juce::AsyncUpdater,
                                      private juce::ChangeListener
{
public:
    explicit OpenTuneAudioProcessorEditor(OpenTuneAudioProcessor&);
    ~OpenTuneAudioProcessorEditor() override;

    void paint(juce::Graphics&) override;
    void resized() override;

    bool isInterestedInFileDrag(const juce::StringArray& files) override;
    void filesDropped(const juce::StringArray& files, int x, int y) override;
    void fileDragEnter(const juce::StringArray& files, int x, int y) override;
    void fileDragMove(const juce::StringArray& files, int x, int y) override;
    void fileDragExit(const juce::StringArray& files) override;

    // ParameterPanel::Listener
    void retuneSpeedChanged(float speed) override;
    void vibratoDepthChanged(float value) override;
    void vibratoRateChanged(float value) override;
    void noteSplitChanged(float value) override;
    void toolSelected(int toolId) override;
    void pitchShiftRequested() override;

    // MenuBarComponent::Listener
    void importAudioRequested() override;  // 新版本：不再需要trackId参数
    void exportAudioRequested(MenuBarComponent::ExportType exportType) override;  // 使用ExportType枚举
    void openProjectRequested() override;
    void saveProjectRequested() override;
    void saveProjectAsRequested() override;
    void openRecentProjectRequested(const juce::File& file) override;
    void clearRecentProjectsRequested() override;
    void preferencesRequested() override;
    void helpRequested() override;
    void aboutRequested() override;
    void showWaveformToggled(bool shouldShow) override;
    void showPianoKeyboardToggled(bool shouldShow) override;
    void scaleAssistToggled(bool enabled) override;
    void noteNameModeChanged(NoteNameMode noteNameMode) override;
    void showUnvoicedFramesToggled(bool shouldShow) override;
    void themeChanged(ThemeId themeId) override;
    void undoRequested() override;
    void redoRequested() override;
    void mouseTrailThemeChanged(MouseTrailConfig::TrailTheme theme) override;
    void cursorStyleChanged(CursorStyleId style) override;
    void trackColorModeChanged(TrackColorMode mode) override;
    void onboardingRequested() override;

    // TransportBarComponent::Listener
    void playRequested() override;
    void pauseRequested() override;
    void stopRequested() override;
    void loopToggled(bool enabled) override;
    void bpmChanged(double newBpm) override;
    void timeSignatureChanged(int numerator, int denominator) override;
    void scaleChanged(int rootNote, int scaleType) override;
    void viewToggled(bool workspaceView) override;
    void saveAndReturnRequested() override;

    // TrackPanelComponent::Listener
    void trackSelected(int trackId) override;
    void trackMuteToggled(int trackId, bool muted) override;
    void trackSoloToggled(int trackId, bool solo) override;
    void trackVolumeChanged(int trackId, float volume) override;
    void trackHeightChanged(int newHeight) override;  // 与 ArrangementView 的 trackHeight 同步
    void trackColorChangeRequested(int trackId) override;
    void trackAddRequested() override;
    void trackDuplicateRequested(int trackId) override;
    void trackDeleteRequested(int trackId) override;
    void trackColorRandomizeRequested(int trackId) override;
    void visibleTrackCountChanged(int newCount) override;
    bool pointerShortcutBindingRequested(const KeyShortcutConfig::KeyBinding& binding) override;

    // ArrangementViewComponent::Listener
    void placementSelectionChanged(int trackId, uint64_t placementId) override;
    void placementTimingChanged(int trackId, int placementIndex) override;
    void placementDoubleClicked(int trackId, int placementIndex) override;
    void verticalScrollChanged(int newOffset) override;
    void arrangementViewportChanged() override;

    void scrollModeChanged(bool isContinuous) override;
    void timelineDisplayModeChanged(TimelineDisplayMode mode) override;
    // trackHeightChanged已在TrackPanelComponent::Listener中声明

    // PianoRollComponent::Listener
    bool playheadPositionChangeRequested(double timeSeconds) override;
    void playPauseToggleRequested() override;
    void stopPlaybackRequested() override;
    bool pointerShortcutRequested(KeyShortcutConfig::ShortcutId id) override;
    void autoTuneRequested() override;
    void pitchCurveEdited(int startFrame, int endFrame) override;
    void contentEdited() override;
    void escapeKeyPressed() override;
    void currentToolChanged(ToolId tool) override;
    void parameterTargetWillChange(PianoRollComponent::Listener::ParameterTargetChangePolicy policy) override;
    void parameterTargetDidChange() override;

    // Keyboard handling
    bool keyPressed(const juce::KeyPress& key) override;

    // LanguageChangeListener
    void languageChanged(Language newLanguage) override;

    /** Resolves unsaved project changes before starting the Standalone exit sequence. Returns true when exit starts. */
    bool requestExit(bool discardUnsaved = false);

private:
    struct PendingExport;

    bool shouldAcceptUndoRedoShortcut();
    UndoAction* performUndoRedoAction(bool isUndo,
                                      const std::function<bool(UndoAction*)>& validateTop = {});

    // 调式状态辅助
    DetectedKey resolveScaleForPlacementContent(int trackId, int placementIndex, juce::String* sourceOut = nullptr) const;
    void applyScaleToUi(int rootNote, int scaleType);
    void applyResolvedScaleToUi(const DetectedKey& key);
    void applyResolvedScaleForPlacementContent(int trackId, int placementIndex);
    void syncPianoRollFromPlacementSelection(int trackId, int placementIndex);
    void syncActiveContentFromProcessor(int trackId, int placementIndex, bool initializeSelection);
    void syncActiveSelectionFromProcessor();
    void applyPlacementSelectionContext(int trackId, uint64_t placementId);
    std::optional<StandaloneUiControl::SelectionPlan> planPlacementSelectionContext(
        int trackId, uint64_t placementId, bool openEditor) const;
    bool applyPlacementSelectionPlan(StandaloneUiControl::SelectionPlan plan,
                                     bool commitArrangementSelection,
                                     bool synchronizeSelectionContext);
    void openSelectedPlacementInPianoRoll();
    bool setWorkspaceFromCommand(bool arrangement);
    ControlTrackCommandResult addTrackSlots(int count);
    ControlTrackCommandResult duplicateTrack(int trackId, bool shareContent);
    ControlTrackCommandResult deleteTrack(int trackId);
    bool setTrackMix(int trackId, std::optional<bool> muted, std::optional<bool> solo,
                     std::optional<double> volumeLinear, std::optional<std::uint32_t> colourRgb);
    void syncTrackMixToPanel();
    void applyTransportPlay();
    void applyTransportPause();
    void applyTransportStop();
    void applyTransportSeek(double timeSeconds);
    void applyTransportPlayFromLastStart();
    void applyTransportPauseAtLastStart();
    void applyLoopEnabled(bool enabled);
    void applyBpm(double bpm);
    void applyTimeSignature(int numerator, int denominator);
    bool dismissOnboarding();

    void timerCallback() override;
    void handleAsyncUpdate() override;
    // 编辑器自有离散状态置脏（与 processor 侧 EditorDiscrete 同一形状，心跳合并消费）：
    // 引导讲解步骤 / 活动内容切换 / F0 遮罩 latch。
    void markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete state) noexcept
    {
        editorLocalDiscreteDirty_.fetch_or(static_cast<std::uint32_t>(state),
                                           std::memory_order_relaxed);
    }
    // 离散消费点：渲染徽标（RenderWork/DemoTourStep/ActiveContent）与 F0 遮罩（Analysis/ActiveContent）。
    void updateRenderBadgeFromDiscreteState();
    void updateAutoRenderOverlayFromDiscreteState();
    // 处理器静态参数的唯一消费点（BPM/拍号变更通知）。
    void changeListenerCallback(juce::ChangeBroadcaster* source) override;
    // §7.3：心跳对比 Processor uiZoom（唯一真相），不同则重设 transform 与 resize limits。
    void applyUiZoomIfNeeded();
    // §5.1：挂入默认 StandaloneFilterWindow 且 peer 可用后，按 OpenTune.settings 恢复外层窗口几何（仅一次）。
    void restoreStandaloneWindowGeometryOnce();
    void showPreferencesDialog();
    void syncSharedAppPreferences();
    void syncTrackColorsToPanel();
    void overviewNavigateRequested(double visibleStartSeconds,
                                   double pixelsPerSecond) override;
    void applyThemeToEditor(ThemeId themeId);
    RenderStatusSnapshot getRenderStatusSnapshot() const;
    void syncParameterPanelFromSelection(bool forceClipParameterProjection = false);
    void updateTitleWithProjectPath();
    void syncRecentProjectsToMenu();
    void refreshAllUIFromProject();
    void finishProjectSave();
    void finishProjectOpen();
    void launchOpenProjectChooser(bool discardUnsaved = false);
    void launchOpenProjectFilePicker(bool discardUnsaved = false);
    void saveProjectAsThenOpenProject();
    void playFromStartToggleRequested();  // 播放/暂停并回到起始位置
    void startImport(StandaloneMediaOperations::ImportRequest request);
    void advanceImport();
    void advancePendingExport();
    void finishPendingExport(bool succeeded, const juce::String& error);
    ImportDropTarget resolveImportDropTarget(int globalX, int globalY) const;
    void applyImportDropTarget(ImportDropTarget target, const juce::File& file);
    void updateImportDropPreview(ImportDropTarget target);
    void clearImportDropPreview();
    void notifyControlBusyStateChanged();
    void finishImport();

    bool rejectProjectOperationIfBusy();
    ProjectSession::SaveTask prepareProjectSave(const juce::File& file, ProjectSession::SaveTask::Mode mode);
    void commitProjectSave(const juce::File& file, ProjectSession::SaveTask::Mode mode,
                           uint64_t snapshotGeneration);
    ProjectSession::OpenCommitPolicy prepareProjectOpen(bool discardUnsaved);

    /// 异步保存工程。消息线程捕获目标快照，单线程池执行 I/O。
    void saveProject(juce::File targetFile,
                     bool openChooserAfterSave = false,
                     juce::File openAfterSave = {},
                     std::function<void()> onSaved = {});

    /// 异步打开工程：worker 预处理，消息线程提交运行时状态。
    void openProjectFile(const juce::File& file, bool discardUnsaved = false);
    void startOpenProject(const juce::File& file, bool discardUnsaved = false);

    OpenTuneAudioProcessor& processorRef_;
    AppPreferences& appPreferences_;
    std::unique_ptr<juce::DialogWindow> preferencesDialog_;
    std::shared_ptr<LocalizationManager::LanguageState> languageState_;
    LocalizationManager::ScopedLanguageBinding languageBinding_;
    KeyShortcutConfig::KeyShortcutSettings shortcutSettings_ = KeyShortcutConfig::KeyShortcutSettings::getDefault();

    // Custom LookAndFeel
    OpenTuneLookAndFeel openTuneLookAndFeel_;
    AuroraLookAndFeel auroraLookAndFeel_;
    juce::MouseCursor techCursor_;

    // 唯一 content root，承载全部主 UI；editor 本体绝不 transform（§7.3）。
    juce::Component contentRoot_;
    // 当前已应用值，int 百分比（默认 100）；唯一真相在 Processor（构造读取、心跳同步，§7.3）。
    int appliedUiZoomPercent_ = 100;

    // Main GUI Components
    MenuBarComponent menuBar_;
    TransportBarComponent transportBar_;
    TopBarComponent topBar_;
    TrackPanelComponent trackPanel_;
    ParameterPanel parameterPanel_;
    ArrangementViewComponent arrangementView_;
    PianoRollComponent pianoRoll_;
    TimelineOverviewComponent overviewStrip_;
    RippleOverlayComponent rippleOverlay_;
    AutoRenderOverlayComponent autoRenderOverlay_;
    RenderBadgeComponent renderBadge_;
    OpenTuneTooltipWindow tooltipWindow_{ &contentRoot_, 600 };

    // Project Session
    ProjectSession projectSession_;

    bool isWorkspaceView_ = true;
    bool externalEditActive_ = false;
    juce::File externalEditSessionDir_;
    std::optional<ExternalEditDocument> externalEditDocument_;
    void beginExternalEditSession();

    // 现代布局：左右面板可折叠（用于“沉浸主画布”模式）
    bool isTrackPanelVisible_ = true;
    bool isParameterPanelVisible_ = true;
    std::unique_ptr<OnboardingOverlayComponent> onboardingOverlay_;
    std::unique_ptr<OnboardingVisibilityWatcher> onboardingVisibilityWatcher_;
    std::unique_ptr<OnboardingModalWatcher> onboardingModalWatcher_;
    void maybeStartOnboarding();
    bool onboardingPreviousWorkspaceView_ = true;
    bool onboardingPreviousParameterPanelVisible_ = true;

    // 首次运行：界面引导结束后加载演示工程，并逐步提示双击进入钢琴卷帘、渲染、工具用法。
    enum class DemoTourStep { None, LoadingProject, OpenPianoRoll, Rendering, Tools };
    DemoTourStep demoTourStep_ = DemoTourStep::None;
    bool demoTourSettled_ = false;
    // 自动打开已经发出。LoadingProject 在这条打开结束前不能当成失败。
    bool demoTourOpenStarted_ = false;
    DemoTourCallout demoTourCallout_;
    TouchSubmenuOpener touchSubmenuOpener_;
#if JUCE_IOS
    WebDrawer webDrawer_;
#endif
    void startDemoTourIfFirstRun();
    void showDemoTourStep(DemoTourStep step);
    void updateDemoTour();
    void endDemoTour();
    bool isDemoTourConsumed() const;
    void markDemoTourDone();

    // §5.1：外层窗口几何只在 peer/顶层可用后恢复一次，不在 resized 重入
    bool standaloneWindowGeometryRestored_ = false;

    ThemeId appliedThemeId_ = ThemeId::Aurora;
    Language appliedLanguage_ = Language::Chinese;
    PitchShiftSettings lastPitchShiftIndicatorSettings_;
    ContentKey pendingContentChangedKey_;
    TimelineDisplayMode timelineDisplayMode_ = TimelineDisplayMode::Time;
    bool appliedExperimentalFeaturesEnabled_ = false;
    AudioEditingScheme::Scheme appliedAudioEditingScheme_ = AudioEditingScheme::Scheme::CorrectedF0Primary;
#if JUCE_DEBUG
    int diagnosticHeartbeatCounter_ = 0;
#endif
    bool showingSingleNoteParams_ = false;

    // Undo 状态追踪
    // content detectedKey 的上次观察值（content→UI 回显基线，与 UI 显示值分离：
    // 手动设置未持久化时不会被回读覆盖）
    int lastResolvedScaleRootNote_ = 0;
    int lastResolvedScaleType_ = 1;  // 1=Major
    uint32_t lastUndoRedoShortcutMs_ = 0;
    bool suppressScaleChangedCallback_ = false;
    std::array<float, OpenTuneAudioProcessor::MAX_TRACKS> lastTrackVolumes_;
    
    // Original F0 阻塞事务锁：提取开始后 latch，直到"提取成功且当前钢琴卷帘可见"才释放
    bool originalF0OverlayLatched_ = false;
    ContentKey originalF0OverlayTargetContentKey_;
    // 编辑器自有离散位（与 processor 的 editorDiscreteDirty_ 同一消费形状）。
    std::atomic<std::uint32_t> editorLocalDiscreteDirty_{0};
    juce::ThreadPool projectWorkerPool_{1};
    // Message-thread only; includes the posted completion and direct continuation.
    bool projectOperationBusy_{false};
    // 加载工程回写轨道头时，避免把恢复动作记成新的未保存修改。
    bool applyingLoadedProjectUi_{false};
    std::unique_ptr<PendingExport> pendingExport_;
    // 导入进行态由产品唯一编排提供：非空且未 finished() 即「导入进行中」。
    std::unique_ptr<StandaloneMediaOperations::ImportOperation> importOperation_;
    // 已做过表现层（选择/钢琴卷帘/F0/显轨）的已提交项数。
    int presentedImportCount_ = 0;

    // Layout constants
    static constexpr int MENU_BAR_HEIGHT = 25;
    static constexpr int TOP_PANEL_HEIGHT = 45;  // Single row: Scale and transport controls
    static constexpr int TRANSPORT_BAR_HEIGHT = 64; // Increased for larger buttons (was 60)
    static constexpr int TRACK_PANEL_WIDTH = 180;      // 左侧 Track Inspector (Reduced from 220)
    static constexpr int PARAMETER_PANEL_WIDTH = 240;  // 右侧 Properties Panel
    static constexpr int OVERVIEW_STRIP_HEIGHT = 60;

    void afterUndoRedo();
    void closeTrackColourPicker(juce::CallOutBox* picker, int trackId, juce::Colour selected,
                                bool modalFinished, bool applySelection = true);
    std::vector<juce::CallOutBox*> committedTrackColourPickers_;

    friend class ControlEditorBridge;
    /** The editor's side of the control API; null when this build has none. Created last in the constructor,
        reset first in the destructor. */
    std::unique_ptr<StandaloneUiControl> uiControlBridge_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(OpenTuneAudioProcessorEditor)
};

} // namespace OpenTune
