#pragma once

/**
 * VST3 插件编辑器（Plugin Editor）
 *
 * VST3/ARA 格式专属的 UI 壳层。订阅 ARA 文档和选择事件，将内容投射到 PianoRoll。
 * 与 Standalone Editor 共享 PianoRollComponent 和 ParameterPanel，
 * 但不包含多轨 Arrangement 视图。
 *
 * 编译隔离：本文件只编译进 OpenTune_VST3 target；错挂 target 直接编译失败。
 */

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <memory>
#include <optional>
#include <vector>

#include "Content/ContentKey.h"
#include "PluginProcessor.h"
#include "Utils/AppPreferences.h"
#include "Utils/CursorTheme.h"
#include "Utils/ContentTimelineProjection.h"
#include "Utils/PitchShiftSettings.h"
#include "Utils/LocalizationManager.h"
#include "UI/ToolIds.h"
#include "UI/ParameterPanel.h"
#include "UI/PianoRollComponent.h"
#include "UI/MenuBarComponent.h"
#include "UI/TransportBarComponent.h"
#include "UI/TopBarComponent.h"
#include "Utils/TimelineDisplayMode.h"
#include "UI/OpenTuneLookAndFeel.h"
#include "UI/OpenTuneTooltipWindow.h"
#include "UI/AuroraLookAndFeel.h"
#include "UI/UIColors.h"
#include "UI/TimelineOverviewComponent.h"
#include "Editor/OnboardingOverlayComponent.h"
#include "Editor/AutoRenderOverlayComponent.h"
#include "../Editor/RenderBadgeComponent.h"

namespace OpenTune::PluginUI {

class OpenTuneAudioProcessorEditor : public juce::AudioProcessorEditor,
#if JucePlugin_Enable_ARA
                                     public juce::AudioProcessorEditorARAExtension,
                                     private juce::ARAEditorView::Listener,
                                     private juce::ChangeListener,
#endif
                                     public TimelineOverviewComponent::Listener,
                                     public ParameterPanel::Listener,
                                     public MenuBarComponent::Listener,
                                     public TransportBarComponent::Listener,
                                     public PianoRollComponent::Listener,
                                     public LanguageChangeListener,
                                     private juce::Timer
{
public:
    explicit OpenTuneAudioProcessorEditor(OpenTuneAudioProcessor& processor);
    ~OpenTuneAudioProcessorEditor() override;

    void paint(juce::Graphics& g) override;
    void resized() override;
    void visibilityChanged() override;
    void mouseDown(const juce::MouseEvent& e) override;
    bool keyPressed(const juce::KeyPress& key) override;

    void retuneSpeedChanged(float speed) override;
    void vibratoDepthChanged(float value) override;
    void vibratoRateChanged(float value) override;
    void noteSplitChanged(float value) override;
    // Accessibility: say what a knob change did, when it came from the keyboard.
    void announceParameterEdit(AudioEditingScheme::ParameterId id,
                               const AudioEditingScheme::ParameterEditResult& result);
    void toolSelected(int toolId) override;

    void importAudioRequested() override;
    void exportAudioRequested(MenuBarComponent::ExportType exportType) override;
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
    void onboardingRequested() override;
    void languageChanged(Language newLanguage) override;
    void playRequested() override;
    void pauseRequested() override;
    void stopRequested() override;
    void loopToggled(bool enabled) override;
    void bpmChanged(double newBpm) override;
    void timeSignatureChanged(int numerator, int denominator) override;
    void scaleChanged(int rootNote, int scaleType) override;
    void viewToggled(bool workspaceView) override;
    void recordRequested() override;
    void externalEditRequested() override;
    void timelineDisplayModeChanged(TimelineDisplayMode mode) override;

    bool playheadPositionChangeRequested(double timeSeconds) override;
    bool playheadPositionPreviewRequested(double timeSeconds) override;
    void playPauseToggleRequested() override;
    void stopPlaybackRequested() override;
    bool pointerShortcutRequested(KeyShortcutConfig::ShortcutId id) override;
    void autoTuneRequested() override;
    void pitchShiftRequested() override;
    void pitchCurveEdited(int startFrame, int endFrame) override;
    void escapeKeyPressed() override;
    void currentToolChanged(ToolId tool) override;
    void parameterTargetWillChange(PianoRollComponent::Listener::ParameterTargetChangePolicy policy) override;
    void parameterTargetDidChange() override;

private:
    struct PianoRollContentSync
    {
        std::vector<TimelineContentPlacement> placements;
        ContentKey activeContentKey;
        std::optional<PianoRollPlacementIdentity> activePlacementIdentity;
        double timelineViewStartSeconds = 0.0;
        double timelineViewEndSeconds = 0.0;
        bool isRegularVst3Capture = false;
        /** 本拍投影切换了活动内容（placement identity 变化）：ActiveContent 位的同拍来源。 */
        bool presentedIdentityChanged = false;
        /** 非 ARA 捕获的活动内容快照（离散缓存，心跳与修订同步共用同一次读取）。 */
        std::shared_ptr<const EditableContentSnapshot> activeSnapshot;

        bool hasPlacements() const noexcept
        {
            return !placements.empty();
        }

        bool hasActiveContent() const noexcept
        {
            return activeContentKey.isValid();
        }
    };

    void timerCallback() override;
    // 编辑器自有离散状态置脏（与 processor 侧 EditorDiscrete 同一形状，心跳合并消费）：
    // 活动内容切换（事件路径）。
    void markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete state) noexcept
    {
        editorLocalDiscreteDirty_.fetch_or(static_cast<std::uint32_t>(state),
                                           std::memory_order_relaxed);
    }
    // 离散消费点。
    void updateRenderBadgeFromDiscreteState();
    void updateCapturePresentationFromDiscreteState();
    // 非 ARA 捕获投影缓存：Capture/RenderWork/ActiveContent 置位或事件路径刷新；
    // 心跳每拍只按连续 position 从缓存选活动 segment（F1：稳态零离散查询）。
    void refreshCaptureProjectionCache();
    // Host transport metadata (BPM / time signature) UI application; called
    // from the heartbeat when the processor's RT-safe generation counter moved.
    void syncHostTransportMetadata();
    uint32_t lastHostMetadataGeneration_ = 0;
    // Onboarding is started on demand from state-change hooks (visibility,
    // resize, F0 overlay release) instead of polling in the heartbeat.
    void maybeStartOnboarding();
    // §7.3：心跳对比 Processor uiZoom（唯一真相），不同则重设 transform 与 resize limits。
    void applyUiZoomIfNeeded();
    void overviewNavigateRequested(double visibleStartSeconds,
                                   double pixelsPerSecond) override;
    void syncSharedAppPreferences();
    void applyThemeToEditor(ThemeId themeId);
    ContentKey resolveCurrentContentKey();
    PianoRollContentSync resolveCurrentContentSync();
    std::vector<juce::ARAPlaybackRegion*> resolveContentScopeRegions() const;
    void readScopeAudio();
#if JucePlugin_Enable_ARA
    void onNewSelection(const juce::ARAViewSelection&) override;
    void changeListenerCallback(juce::ChangeBroadcaster*) override;
    void refreshAraPresentation();
    void syncOriginalF0Overlay();
#endif
    void syncPresentedContentRevisions(ContentKey key, const EditableContentSnapshot* snapshot);
    void showOriginalF0Failures(std::deque<OriginalF0FailureEvent> events);
    void syncParameterPanelFromSelection(bool forceClipParameterProjection = false);
    PianoRollContentSync syncContentProjectionToPianoRoll();
    void rememberPresentedPianoRollViewport();
    void showPreferencesDialog();
    bool handleEditorShortcut(const juce::KeyPress& key);

    OpenTuneAudioProcessor& processorRef_;

    std::shared_ptr<ContentEditCommands> contentCommands_;

    ContentEditCommands& getContentCommands() const { return *contentCommands_; }
    std::shared_ptr<ContentEditCommands> getContentCommandsShared() const { return contentCommands_; }

    AppPreferences& appPreferences_;
    std::unique_ptr<juce::DialogWindow> preferencesDialog_;
    std::shared_ptr<LocalizationManager::LanguageState> languageState_;
    LocalizationManager::ScopedLanguageBinding languageBinding_;
    ThemeId appliedThemeId_ = ThemeId::Aurora;
    Language appliedLanguage_ = Language::Chinese;

    OpenTuneLookAndFeel openTuneLookAndFeel_;
    AuroraLookAndFeel auroraLookAndFeel_;

    // 唯一 content root，承载全部主 UI；editor 本体绝不 transform（§7.3）。
    juce::Component contentRoot_;
    // 当前已应用值，int 百分比（默认 100）；唯一真相在 Processor（构造读取、心跳同步，§7.3）。
    int appliedUiZoomPercent_ = 100;
    juce::Point<int> lastSavedEditorSize_;
    bool editorSizePersistenceEnabled_ = false;

    MenuBarComponent menuBar_;
    TransportBarComponent transportBar_;
    TopBarComponent topBar_;
    ParameterPanel parameterPanel_;
    PianoRollComponent pianoRoll_;
    TimelineOverviewComponent overviewStrip_;
    AutoRenderOverlayComponent autoRenderOverlay_;
    RenderBadgeComponent renderBadge_;
    std::unique_ptr<OnboardingOverlayComponent> onboardingOverlay_;
    OpenTuneTooltipWindow tooltipWindow_{ &contentRoot_, 600 };

    bool suppressScaleChangedCallback_ = false;
    // content detectedKey 的上次观察基线（content→UI 回显专用，与 UI 显示值分离：
    // 仅由 syncContentProjectionToPianoRoll 写入，手动设置未持久化时不被轮询回读覆盖）
    ContentKey lastResolvedScaleContentKey_{};
    int lastResolvedScaleRootNote_ = 0;
    int lastResolvedScaleType_ = 1;  // 1=Major
    double lastSyncedBpm_ = 120.0;
    int lastSyncedTimeSigNum_ = 4;
    int lastSyncedTimeSigDenom_ = 4;
    TimelineDisplayMode timelineDisplayMode_ = TimelineDisplayMode::Time;

    bool showingSingleNoteParams_{false};
    // Content whose analysis is shown in the Read progress overlay.
    ContentKey originalF0OverlayTargetContentKey_;
    // Accessibility: "Rendering done" is spoken only for renders at least this long.
    static constexpr juce::uint32 kRenderDoneSpeechMinMs = 1000;
    bool renderBadgeWasShown_ = false;
    int lastExternalEditAppliedCount_ = -1;
    juce::uint32 renderStartedMs_ = 0;
    // 编辑器自有离散位（与 processor 的 editorDiscreteDirty_ 同一消费形状）。
    std::atomic<std::uint32_t> editorLocalDiscreteDirty_{0};
    // 非 ARA 捕获投影缓存：placements 与快照一一对齐，刷新只发生在离散位/事件路径。
    std::vector<TimelineContentPlacement> capturePlacements_;
    std::vector<std::shared_ptr<const EditableContentSnapshot>> capturePlacementSnapshots_;
    uint64_t captureActiveDisplaySegmentId_{0};
    double captureTimelineViewEndSeconds_{0.0};
    bool hasCaptureSession_{false};
    // 显示模式偏好 owner 代际：哨兵值让首拍读一次当前偏好。
    std::uint32_t lastSeenDisplayModeGeneration_{~0u};
    // Revisions last presented for the active content.
    ContentKey lastRevisionObservedContentKey_;
    std::optional<PianoRollPlacementIdentity> presentedPlacementIdentity_;
    uint64_t lastPianoRollNotesRevision_{0};
    uint64_t lastPianoRollTimeGridRevision_{0};
    uint64_t lastPianoRollPitchRevision_{0};
    // 30Hz 心跳的 edited content 缓存：仅 content identity、snapshot 指针、buffer
    // 或 sample rate 变化时才重建可变曲线并调用 setEditedContent，稳态 tick 不产生新曲线。
    ContentKey lastPianoRollContentKey_{};
    std::shared_ptr<const PitchCurveSnapshot> lastPianoRollCurve_;
    std::shared_ptr<const juce::AudioBuffer<float>> lastPianoRollBuffer_;
    int lastPianoRollSampleRate_{0};
    PitchShiftSettings lastPitchShiftIndicatorSettings_;

    // First-insert auto Read: run once for this view.
    bool autoReadAttempted_{false};

    static constexpr int TOP_BAR_HEIGHT = 88;
    static constexpr int PARAMETER_PANEL_WIDTH = 240;
    static constexpr int OVERVIEW_STRIP_HEIGHT = 60;
    static constexpr int kHeartbeatHz = 30;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(OpenTuneAudioProcessorEditor)
};

} // namespace OpenTune::PluginUI
