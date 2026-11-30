#include "PluginEditor.h"

#include <algorithm>
#include <cmath>

#include "Editor/ConfirmDialogContent.h"
#include "Editor/AboutDialogContent.h"
#include "Editor/Preferences/SharedPreferencePages.h"
#include "Editor/Preferences/TabbedPreferencesDialog.h"
#include "Editor/PitchShiftDialogContent.h"
#include "Plugin/Capture/CaptureSession.h"
#include "Utils/AppLogger.h"
#include "Utils/LocalizationManager.h"
#include "Utils/EditorUiSync.h"
#include "Utils/KeyShortcutConfig.h"
#include "Utils/ParameterPanelSync.h"
#include "Utils/PitchShiftEditAction.h"
#include "Utils/PitchShiftSettings.h"
#include "Utils/ScaleUiMapping.h"
#include "Utils/TimeCoordinate.h"
#include "UI/UiAssets.h"
#include "Utils/ScreenReaderAnnouncer.h"
#include "Utils/ContextMenuKey.h"

#if JucePlugin_Enable_ARA
#include "ARA/OpenTuneDocumentController.h"
#endif
#include "Content/ContentKey.h"

namespace OpenTune::PluginUI {

namespace {

#if JucePlugin_Build_AU
constexpr const char* kHostPluginFormatName = "Audio Unit";
#else
constexpr const char* kHostPluginFormatName = "VST3";
#endif

// 100% 基线窗口尺寸（§4.4）：min 660×500，max 固定 3000×2000；默认值由 AppPreferences 提供。
// VST3 外层窗口归宿主，不按 display.userArea 夹紧（§5.2）。
constexpr int kBaseMinWidth = 660;
constexpr int kBaseMinHeight = 500;
constexpr int kMaxWindowWidth = 3000;
constexpr int kMaxWindowHeight = 2000;

void showHostManagedMessage(juce::Component* parent, const juce::String& title, const juce::String& detail)
{
    AppLogger::log(juce::String(kHostPluginFormatName) + "Editor: " + title + " requested, delegated to host DAW");
#if JucePlugin_Build_AU
    const auto prefix = "In " + juce::String(kHostPluginFormatName)
        + " mode this action is managed by your DAW.\n\n";
#else
    const auto prefix = LOC(kHostManagedActionPrefix);
#endif
    OpenTune::ConfirmDialogContent::showMessage(parent,
                                                title,
                                                prefix + detail);
}

ContentTimelineProjection makeCaptureSegmentProjection(const Capture::SegmentInfo& segment)
{
    ContentTimelineProjection projection;
    projection.timelineStartSeconds = segment.T_start;
    projection.timelineDurationSeconds = segment.durationSeconds;
    projection.contentDurationSeconds = segment.durationSeconds;
    return projection;
}

TimelineContentPlacement makePlacement(ContentKey contentKey,
                                                const ContentTimelineProjection& projection,
                                                juce::Colour displayColour)
{
    TimelineContentPlacement placement;
    placement.contentKey = contentKey;
    placement.projection = projection;
    placement.displayColour = displayColour;
    return placement;
}

ContentKey chooseActiveCaptureContentKey(const std::vector<TimelineContentPlacement>& placements,
                                      uint64_t activeDisplaySegmentId,
                                      double hostTimeSeconds)
{
    // 与 CaptureSession::resolveDisplaySegment 同语义：先按位置倒序取覆盖的片段，
    // 再回退到当前显示片段。数据来自离散缓存，稳态不触碰会话锁。
    for (auto it = placements.rbegin(); it != placements.rend(); ++it) {
        const auto& projection = it->projection;
        if (hostTimeSeconds >= projection.timelineStartSeconds
            && hostTimeSeconds < projection.timelineStartSeconds + projection.timelineDurationSeconds)
            return it->contentKey;
    }
    for (const auto& placement : placements) {
        if (placement.contentKey.objectId == activeDisplaySegmentId)
            return placement.contentKey;
    }
    return {};
}

#if JucePlugin_Enable_ARA
ContentTimelineProjection makePianoRollLocalProjection(
    const OpenTuneAudioProcessor& processor,
    const OpenTuneDocumentController::PlaybackRegionProjection& region)
{
    const auto snapshot = processor.getContentSnapshot(region.contentKey);
    if (snapshot == nullptr)
        return {};

    ContentTimelineProjection projection;
    projection.timelineStartSeconds = region.startInPlaybackTime;
    projection.timelineDurationSeconds = region.durationInPlaybackTime;
    projection.contentStartSeconds = region.startInModificationTime
        - snapshot->sourceWindow.sourceStartSeconds;
    projection.contentDurationSeconds = region.durationInModificationTime;
    return projection;
}
#endif

} // anonymous namespace

// =========================================================================
// 构造函数 & 析构函数
// =========================================================================

OpenTuneAudioProcessorEditor::OpenTuneAudioProcessorEditor(OpenTuneAudioProcessor& processor)
    : AudioProcessorEditor(&processor)
#if JucePlugin_Enable_ARA
    , AudioProcessorEditorARAExtension(&processor)
#endif
    , processorRef_(processor)
    , appPreferences_(processor.getAppPreferences())
    , languageState_(std::make_shared<LocalizationManager::LanguageState>(
          LocalizationManager::LanguageState{ appPreferences_.getState().shared.language }))
    , languageBinding_(languageState_)
    , menuBar_(processor, MenuBarComponent::Profile::Plugin)
    , topBar_(menuBar_, transportBar_)
    , pianoRoll_(processor.getPlayHeadState(), processor.getUndoManager(),
                 [this](SpectrumArray& spectrum, SpectrumArray& peaks) {
                     processorRef_.copyOutputSpectrum(spectrum, peaks);
                 },
                 false)
    , overviewStrip_(pianoRoll_.getWaveformMipmapCache())
{
    // 构造顺序固定：limits → resizable → global default size（§4.4）。
    // uiZoom 唯一真相在 Processor：构造读取一次，之后由心跳同步（§7.3）；
    // 默认尺寸不随 uiZoom 换算，min 按 uiZoom 取整、max 固定（§5.2）。
    appliedUiZoomPercent_ = processorRef_.getUiZoomPercent();
    const float uiZoomScale = static_cast<float>(appliedUiZoomPercent_) / 100.0f;
    const int minimumWidth = static_cast<int>(std::ceil(kBaseMinWidth * uiZoomScale));
    const int minimumHeight = static_cast<int>(std::ceil(kBaseMinHeight * uiZoomScale));
    setResizeLimits(minimumWidth,
                    minimumHeight,
                    kMaxWindowWidth, kMaxWindowHeight);
    setResizable(true, true);
    const auto defaultEditorSize = appPreferences_.getDefaultPluginEditorSize();
    setSize(juce::jlimit(minimumWidth, kMaxWindowWidth, defaultEditorSize.width),
            juce::jlimit(minimumHeight, kMaxWindowHeight, defaultEditorSize.height));
    lastSavedEditorSize_ = { getWidth(), getHeight() };

    UIColors::applyTheme(appPreferences_.getState().shared.theme);

    menuBar_.addListener(this);

    // Undo/Redo 菜单项实时反映撤销栈状态
    menuBar_.canUndoQuery = [this]() { return processorRef_.getUndoManager().canUndo(); };
    menuBar_.canRedoQuery = [this]() { return processorRef_.getUndoManager().canRedo(); };
    menuBar_.noteGenerationContext = [this] {
        return std::make_pair(pianoRoll_.editedContentKey(), pianoRoll_.getCurrentAutoTuneParams());
    };
    LocalizationManager::getInstance().addListener(this);

    transportBar_.addListener(this);

    // VST3 ARA layout: show record button, hide standalone transport group
    transportBar_.setLayoutProfile(TransportBarComponent::LayoutProfile::VST3AraSingleClip);

    // External Edit 按钮只在实例以 Capture Session 形式运行时可用；
    // ARA 绑定实例的 CaptureSession 为 nullptr，隐藏该按钮。
    transportBar_.setExternalEditAvailable(processorRef_.getCaptureSession() != nullptr);

    // Sync initial record button state for ARA mode.
    // Button is available once the instance's content scope is non-empty
    // (assigned playback regions, or the editor view's own selection).
    if (!processorRef_.getCaptureSession())
        transportBar_.setRecordButtonEnabled(!resolveContentScopeRegions().empty());

    // Sync initial transport state from processor
    transportBar_.setPlaying(processorRef_.isPlaying());
    transportBar_.setLoopEnabled(processorRef_.isLoopEnabled());
    transportBar_.setPositionSeconds(processorRef_.getPosition());
    transportBar_.setBpm(processorRef_.getBpm());

    // Piano key audition
    pianoRoll_.setPianoKeyAudition(&processorRef_.getPianoKeyAudition());
    pianoRoll_.setNoteAudition(&processorRef_.getNoteAudition());
    pianoRoll_.setRenderCacheProvider([this](ContentKey key) { return processorRef_.getReadableRenderCache(key); });

    // Menu popup callbacks — MenuBarComponent stays hidden, provides menu content
    // via TransportBar icon buttons (File/Edit/View)
    menuBar_.setVisible(false);

    // Accessibility: when a menu closes, Esc included, focus goes back to its button; it used
    // to be lost and NVDA said nothing. A dialog opened from the menu takes focus after this.
    const auto showTransportMenu = [this](int menuIndex, juce::Component& button) {
        const auto safeEditor = juce::Component::SafePointer<OpenTuneAudioProcessorEditor>(this);
        const juce::Component::SafePointer<juce::Component> safeButton(&button);
        auto menuNames = menuBar_.getMenuBarNames();
        auto menu = menuBar_.getMenuForIndex(menuIndex, menuIndex < menuNames.size() ? menuNames[menuIndex]
                                                                                    : juce::String());
        // Accessibility: open with the first item highlighted, so the first Enter works
        // (user test: NVDA read "Options" on open, but Enter did nothing until an arrow key).
        auto options = juce::PopupMenu::Options()
                           .withTargetComponent(&button)
                           .withParentComponent(&contentRoot_);
        if (const int firstId = a11y::firstSelectableItemId(menu); firstId != 0)
            options = options.withInitiallySelectedItem(firstId);
        menu.showMenuAsync(options,
                           [safeEditor, safeButton, menuIndex](int result) {
                               if (safeEditor == nullptr)
                                   return;
                               // The menu lives inside contentRoot_ and is deleted after this
                               // callback, taking focus with it, so a focus grab here was lost
                               // (user test: silence after Esc). Do it a moment later.
                               juce::Timer::callAfterDelay(100, [safeEditor, safeButton, cancelled = result == 0] {
                                   if (safeEditor == nullptr || safeButton == nullptr || !safeButton->isShowing())
                                       return;
                                   auto* focused = juce::Component::getCurrentlyFocusedComponent();
                                   if (focused == safeButton.getComponent()) {
                                       // Focus never left the button: there is no focus event, so name it.
                                       if (cancelled)
                                           a11y::announce(*safeButton, safeButton->getTitle().isNotEmpty()
                                                                           ? safeButton->getTitle()
                                                                           : safeButton->getName());
                                       return;
                                   }
                                   // A dialog opened from the menu has focus now: leave it there.
                                   if (focused != nullptr && focused != safeEditor.getComponent()
                                       && focused != &safeEditor->contentRoot_)
                                       return;
                                   safeButton->grabKeyboardFocus();
                               });
                               if (result != 0)
                                   safeEditor->menuBar_.menuItemSelected(result, menuIndex);
                           });
    };

    transportBar_.onFileMenuRequested = [this, showTransportMenu]() {
        showTransportMenu(0, transportBar_.getFileButton());
    };

    transportBar_.onEditMenuRequested = [this, showTransportMenu]() {
        showTransportMenu(1, transportBar_.getEditButton());
    };

    transportBar_.onViewMenuRequested = [this, showTransportMenu]() {
        showTransportMenu(2, transportBar_.getViewButton());
    };

    // Accessibility: the plugin has no track panel and cannot hide the parameter panel, so the
    // Tracks and Props toggles do nothing here. They stay on screen as in the original, but leave
    // the Tab order and the screen reader tree, where they read as working "pressed" buttons.
    topBar_.setSidePanelTogglesAccessible(false);

    // The plugin's piano roll has no use for Esc: REAPER gets it and closes the FX window.
    pianoRoll_.setEscapePassesToHost(true);

    // content root 是 editor 的唯一直接子组件，承载全部主 UI（§7.3）。
    addAndMakeVisible(contentRoot_);
    contentRoot_.addAndMakeVisible(topBar_);
    contentRoot_.addAndMakeVisible(parameterPanel_);
    parameterPanel_.addListener(this);
    parameterPanel_.onPitchGridModeChanged = [this](PitchGridMode mode) {
        if (auto* handler = pianoRoll_.getToolHandler())
            handler->setPitchGridMode(mode);
    };

    contentRoot_.addAndMakeVisible(pianoRoll_);
    pianoRoll_.addListener(this);

    overviewStrip_.addListener(this);
    contentRoot_.addAndMakeVisible(overviewStrip_);

    contentRoot_.addAndMakeVisible(autoRenderOverlay_);
    autoRenderOverlay_.setVisible(false);
    contentRoot_.addAndMakeVisible(renderBadge_);
    renderBadge_.setVisible(false);

    contentCommands_ = processorRef_.getContentCommands();
    pianoRoll_.setProcessor(&processorRef_);
    pianoRoll_.setContentCommands(contentCommands_);
    pianoRoll_.setReadContentSnapshot([this](ContentKey key) {
        return processorRef_.getContentSnapshot(key);
    });
    // EQ popup「以后不再提示」偏好直接注入（无中转层）
    pianoRoll_.setAppPreferences(&appPreferences_);
    pianoRoll_.setShortcutSettings(appPreferences_.getState().shared.shortcuts);

    applyThemeToEditor(appPreferences_.getState().shared.theme);

    onboardingOverlay_ = std::make_unique<OnboardingOverlayComponent>(
        appPreferences_, contentRoot_, topBar_, transportBar_, parameterPanel_, pianoRoll_,
        overviewStrip_, processorRef_.getCaptureSession() != nullptr
            ? OnboardingOverlayComponent::Environment::Capture
            : OnboardingOverlayComponent::Environment::Ara,
        [this](AudioEditingScheme::Scheme scheme) {
            ProcessingPreferencePatch patch;
            patch.audioEditingScheme = scheme;
            applyProcessingPreferencePatch(appPreferences_, patch,
                processorRef_.getProcessingPreferenceRuntimeOperations(),
                [this] { syncSharedAppPreferences(); });
        },
        [this](bool) { resized(); },
        [this] { pianoRoll_.grabKeyboardFocus(); });
    contentRoot_.addChildComponent(*onboardingOverlay_);

    // Upstream 59387696 dropped the per-tick preference sync and left no call here, so a
    // new editor stayed in the default scheme: OpenDyne users got the classic mode, F1-F6
    // went to the host and Read Audio made no notes (user test). Apply the saved state once.
    syncSharedAppPreferences();
    // 首帧投影缓存：构造函数内的选择参数同步需要非空的 placements（心跳首拍之前）。
    refreshCaptureProjectionCache();
    syncParameterPanelFromSelection(true);

    startTimerHz(kHeartbeatHz);
    // Host transport metadata (BPM/time signature): applied on demand from the
    // heartbeat when the processor's RT-safe generation counter moves; also
    // synced once here for the initial state.
    syncHostTransportMetadata();

    // 首帧离散初值收敛：渲染徽标、capture 呈现与宿主循环态各置一次本地消费位；
    // 显示模式偏好由代际哨兵在首拍读一次；外部编辑计数取一次基线。
    // 此后心跳只在 owner 置位/代际变化时读一次。
    markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete::RenderWork);
    markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete::Capture);
    markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete::LoopState);
    lastExternalEditAppliedCount_ = processorRef_.getExternalEditAppliedCount();

    const auto f0Type = appPreferences_.getState().shared.f0ModelType;
    juce::String f0InitializationError;
    if (!processorRef_.setF0ModelType(f0Type, &f0InitializationError)) {
        appPreferences_.setF0ModelType(F0ModelType::FCPE);
        ConfirmDialogContent::showDiagnostic(
            &contentRoot_, LOC_RAW("OriginalF0 model initialization failed"), f0InitializationError,
            AppLogger::makeDiagnosticText("OriginalF0 model initialization", f0InitializationError));
    }

#if JucePlugin_Enable_ARA
    if (auto* dc = processorRef_.getDocumentController()) {
        dc->presentationChanges().addChangeListener(this);
        if (auto* view = getARAEditorView())
            view->addListener(this);
        dc->presentationChanges().sendChangeMessage();
    }
#endif
    grabKeyboardFocus();

    // Accessibility: focus the piano roll right away so arrow keys work without Tab.
    // Deferred because the editor is not on screen yet in the constructor. The first-run
    // onboarding manages focus itself.
    juce::Component::SafePointer<OpenTuneAudioProcessorEditor> safeThis(this);
    juce::Timer::callAfterDelay(150, [safeThis] {
        if (safeThis == nullptr)
            return;
        if (safeThis->onboardingOverlay_ != nullptr && safeThis->onboardingOverlay_->isActive())
            return;
        if (safeThis->pianoRoll_.isShowing())
            safeThis->pianoRoll_.grabKeyboardFocus();
    });
}

OpenTuneAudioProcessorEditor::~OpenTuneAudioProcessorEditor()
{
#if JucePlugin_Enable_ARA
    if (auto* dc = processorRef_.getDocumentController()) {
        dc->presentationChanges().removeChangeListener(this);
        if (auto* view = getARAEditorView())
            view->removeListener(this);
    }
#endif
    preferencesDialog_.reset();
    onboardingOverlay_.reset();
    // Save current viewport state before teardown — unconditionally,
    // because the host removes the editor from the hierarchy before
    // destruction, making isShowing() false while state objects still exist.
    rememberPresentedPianoRollViewport();
    setLookAndFeel(nullptr);
    stopTimer();
    parameterPanel_.commitPendingEdits();
    overviewStrip_.removeListener(this);
    LocalizationManager::getInstance().removeListener(this);
    menuBar_.removeListener(this);
    transportBar_.removeListener(this);
    parameterPanel_.removeListener(this);
    pianoRoll_.removeListener(this);
}

// =========================================================================
// rememberPresentedPianoRollViewport
// =========================================================================

void OpenTuneAudioProcessorEditor::rememberPresentedPianoRollViewport()
{
    if (!presentedPlacementIdentity_.has_value())
        return;
    const auto vs = pianoRoll_.viewportState();
    PianoRollViewportPrimitive prim;
    prim.cameraStartSeconds = vs.camera.visibleStartSeconds;
    prim.cameraPixelsPerSecond = vs.camera.pixelsPerSecond;
    prim.pixelsPerSemitone = vs.pixelsPerSemitone;
    prim.verticalScrollOffset = vs.verticalScrollOffset;
    processorRef_.rememberPianoRollViewport(*presentedPlacementIdentity_, prim);
}

// =========================================================================
// paint / resized / mouseDown
// =========================================================================

void OpenTuneAudioProcessorEditor::paint(juce::Graphics& g)
{
    g.fillAll(UIColors::backgroundDark);
}

void OpenTuneAudioProcessorEditor::resized()
{
    const juce::Point<int> editorSize(getWidth(), getHeight());
    if (editorSizePersistenceEnabled_
        && (editorSize.x != lastSavedEditorSize_.x || editorSize.y != lastSavedEditorSize_.y)) {
        appPreferences_.setDefaultPluginEditorSize({ editorSize.x, editorSize.y });
        lastSavedEditorSize_ = editorSize;
    }

    // 外层 editor 绝不 transform；content root 按外窗尺寸/uiZoom 得到逻辑尺寸并整体缩放（§7.3）。
    const float uiZoomScale = static_cast<float>(appliedUiZoomPercent_) / 100.0f;
    contentRoot_.setBounds(0, 0,
                           static_cast<int>(std::ceil(getWidth() / uiZoomScale)),
                           static_cast<int>(std::ceil(getHeight() / uiZoomScale)));
    contentRoot_.setTransform(juce::AffineTransform::scale(uiZoomScale));

    auto bounds = contentRoot_.getLocalBounds();
    constexpr int gap = 4;

    bounds.reduce(gap, gap);

    // TopBar: 固定高度
    constexpr int topBarHeight = TOP_BAR_HEIGHT;
    topBar_.setBounds(bounds.removeFromTop(topBarHeight));
    bounds.removeFromTop(gap);

    // 右侧 ParameterPanel
    constexpr int paramPanelWidth = PARAMETER_PANEL_WIDTH;
    parameterPanel_.setBounds(bounds.removeFromRight(paramPanelWidth));
    bounds.removeFromRight(gap);

    // 中央 PianoRoll
    pianoRoll_.setBounds(bounds);

    // Overview strip: overlay at bottom, aligned with PianoRoll's timeline viewport.
    {
        const auto timelineViewport = pianoRoll_.getTimelineViewportBounds();
        const int overviewX = bounds.getX() + 12;
        const int overviewRight = bounds.getX() + timelineViewport.getRight();
        const int overviewBottom = bounds.getY() + timelineViewport.getBottom();
        const int overviewHeight = OVERVIEW_STRIP_HEIGHT + UIColors::scrollBarThickness;
        overviewStrip_.setBounds(overviewX,
                                 overviewBottom - overviewHeight,
                                 overviewRight - overviewX,
                                 overviewHeight);
        pianoRoll_.setZoomControlsArea({ 0, 0, bounds.getWidth(),
                                         overviewBottom - overviewHeight - bounds.getY() });
    }

    // Overlay 覆盖 PianoRoll 区域
    autoRenderOverlay_.setBounds(pianoRoll_.getBounds());
    if (onboardingOverlay_ == nullptr || !onboardingOverlay_->isActive())
        autoRenderOverlay_.toFront(false);

    renderBadge_.setBounds(pianoRoll_.getRight() - 148, pianoRoll_.getY() + 8, 140, 28);
    if (onboardingOverlay_ == nullptr || !onboardingOverlay_->isActive())
        renderBadge_.toFront(false);

    if (onboardingOverlay_ != nullptr)
    {
        onboardingOverlay_->updateLayout();
        if (onboardingOverlay_->isActive())
            onboardingOverlay_->toFront(false);
    }
}

void OpenTuneAudioProcessorEditor::visibilityChanged()
{
    if (!editorSizePersistenceEnabled_ && isShowing()) {
        lastSavedEditorSize_ = { getWidth(), getHeight() };
        editorSizePersistenceEnabled_ = true;
    }
}

void OpenTuneAudioProcessorEditor::mouseDown(const juce::MouseEvent& e)
{
    juce::ignoreUnused(e);
}

// =========================================================================
// syncSharedAppPreferences
// =========================================================================

void OpenTuneAudioProcessorEditor::syncSharedAppPreferences()
{
    const auto preferencesState = appPreferences_.getState();
    const auto& sharedPreferences = preferencesState.shared;
    const auto& visualPreferences = sharedPreferences.pianoRollVisualPreferences;

    // EQ popup「以后不再提示」偏好直接注入（无中转层）
    pianoRoll_.setAppPreferences(&appPreferences_);
    pianoRoll_.applyAccessibilityMode();

    if (!appPreferences_.getNoteTransposePreviewEnabled())
        processorRef_.stopNotePitchAudition();

    languageState_->language = sharedPreferences.language;

    if (appliedLanguage_ != sharedPreferences.language) {
        appliedLanguage_ = sharedPreferences.language;
        LocalizationManager::getInstance().notifyLanguageChanged(sharedPreferences.language);
    }

    if (appliedThemeId_ != sharedPreferences.theme)
        applyThemeToEditor(sharedPreferences.theme);

    const bool wasOpenDyne = pianoRoll_.isOpenDyne();
    pianoRoll_.setAudioEditingScheme(sharedPreferences.audioEditingScheme);
    if (!wasOpenDyne && pianoRoll_.isOpenDyne() && processorRef_.getCaptureSession() != nullptr)
        processorRef_.initializeLocalNoteTopology(pianoRoll_.editedContentKey(), pianoRoll_.getCurrentAutoTuneParams());
    pianoRoll_.setZoomSensitivity(sharedPreferences.zoomSensitivity);
    pianoRoll_.setNoteNameMode(visualPreferences.noteNameMode);
    pianoRoll_.setShowUnvoicedFrames(visualPreferences.showUnvoicedFrames);
    pianoRoll_.setBackgroundBrightness(visualPreferences.backgroundBrightness);
    pianoRoll_.setCorrectedF0Colour(juce::Colour(visualPreferences.correctedF0Colour));
    pianoRoll_.setOriginalF0Colour(juce::Colour(visualPreferences.originalF0Colour));
    pianoRoll_.setGridStyle(sharedPreferences.gridStyle);
    pianoRoll_.setShowPianoKeyboard(visualPreferences.showPianoKeyboard);
    pianoRoll_.setScaleAssistEnabled(visualPreferences.scaleAssistEnabled);
    menuBar_.setShowPianoKeyboard(visualPreferences.showPianoKeyboard);
    menuBar_.setScaleAssistEnabled(visualPreferences.scaleAssistEnabled);
    pianoRoll_.setShortcutSettings(sharedPreferences.shortcuts);
    menuBar_.setNoteNameMode(visualPreferences.noteNameMode);
    menuBar_.setShowUnvoicedFrames(visualPreferences.showUnvoicedFrames);

    pianoRoll_.setExperimentalFeaturesEnabled(false);
    parameterPanel_.setExperimentalFeaturesEnabled(false);
    parameterPanel_.setOpenDyneMode(AudioEditingScheme::usesNotesPrimaryScheme(sharedPreferences.audioEditingScheme));
    parameterPanel_.setActiveTool(static_cast<int>(pianoRoll_.getCurrentTool()));
}

// =========================================================================
// timerCallback
// =========================================================================

void OpenTuneAudioProcessorEditor::applyUiZoomIfNeeded()
{
    const auto zoomDecision = resolveEditorUiZoomDecision(processorRef_.getUiZoomPercent(),
                                                          appliedUiZoomPercent_,
                                                          kBaseMinWidth,
                                                          kBaseMinHeight);
    if (!zoomDecision.changed)
        return;

    appliedUiZoomPercent_ = zoomDecision.appliedPercent;

    // 保持当前外层窗口尺寸（宿主所有）；仅当新 min 不满足时由 constrainer 扩大（§7.1/§7.3）。
    setResizeLimits(zoomDecision.minWidth,
                    zoomDecision.minHeight,
                    kMaxWindowWidth, kMaxWindowHeight);

    resized();
    repaint();
}

void OpenTuneAudioProcessorEditor::maybeStartOnboarding()
{
    if (onboardingOverlay_ == nullptr || onboardingOverlay_->isActive())
        return;
    if (appPreferences_.getState().shared.onboardingShown)
        return;
    if (!isShowing() || getPeer() == nullptr || getWidth() <= 0 || getHeight() <= 0)
        return;
    if (juce::ModalComponentManager::getInstance()->getNumModalComponents() != 0)
        return;
    if (originalF0OverlayTargetContentKey_.isValid())
        return;
    onboardingRequested();
}

// ============================================================================
// 心跳职责清单（唯一展示消费点；周期 = 构造处 startTimerHz(kHeartbeatHz)，未改动）
//
// 触发源：JUCE Timer。
//
//   [连续呈现 / 已批准退休职责 —— 保持原节拍]
//   - collectPlaybackSnapshots()（ARA 绑定）：snapshot 回收
//   - applyUiZoomIfNeeded()：UI zoom
//   - getHostTransportMetadataGeneration()：host transport metadata generation acquire
//   - getTimelineDisplayModeGeneration()：显示模式偏好代际（原子读，非产品查询；变化才读模式）
//   - maybeStartOnboarding()：宿主模态关闭没有 owner 事件（原节拍保留的兜底触发）
//   - pianoRoll_/overviewStrip_ 既有 heartbeat：位置、瓦片预热、ARA projection
//   - 活动 segment 选择：每拍用连续 position 从捕获投影缓存选择（原节拍），缓存本身只在离散位刷新
//   - transportBar_.setPositionSeconds() 位置、transportBar_.isPlaying() 设备边沿同步
//
//   [离散产品状态 —— 只在 owner 置位后读一次；稳态零查询]
//   唯一消费：dirty = processorRef_.consumeEditorDiscreteDirty()
//                    | editorLocalDiscreteDirty_.exchange(0)
//   同拍并入：syncContentProjectionToPianoRoll() 返回的 presentedIdentityChanged 在本拍
//   OR 进同一 dirty（ActiveContent 位），徽标/修订同步不再等下一次心跳。
//   位表（OpenTuneAudioProcessor::EditorDiscrete）：
//     RenderWork    processor：job 完成 / 每 chunk 结算 / 失败终态 / 内容 revision
//                   → updateRenderBadgeFromDiscreteState()，并刷新捕获投影缓存
//     Capture       processor：CaptureSession 存在性 / 全局状态 / 片段集合发布 / Failed 迁移
//                   → updateCapturePresentationFromDiscreteState()，并刷新捕获投影缓存
//     ExternalEdit  processor：外部编辑应用完成 → 读一次计数并播报
//     LoopState     processor：宿主 transport 循环态（音频线程 release 置位）→ 循环按钮同步
//     ActiveContent 本地：活动内容切换（事件路径置位）→ 徽标 + snapshot/revision + 缓存刷新
//     Analysis      processor：本编辑器不消费（ARA 遮罩由 refreshAraPresentation 事件驱动）
//   [已合并删除] 每拍 getGlobalState()/getExternalEditAppliedCount()/isLoopEnabled()/
//   getTimelineDisplayMode()/listEditedSegments()/逐 placement getContentSnapshot() 离散查询。
// ============================================================================
void OpenTuneAudioProcessorEditor::timerCallback()
{
    // 本拍消费掩码：顶部各取一次（processor 位 release 发布 → acquire 消费；编辑器本地位）；
    // 本拍中段由投影切换置出的 ActiveContent 同拍 OR 进同一掩码。
    std::uint32_t dirty = processorRef_.consumeEditorDiscreteDirty()
        | editorLocalDiscreteDirty_.exchange(0, std::memory_order_relaxed);
    const auto hasDirty = [&dirty](OpenTuneAudioProcessor::EditorDiscrete bit) {
        return (dirty & static_cast<std::uint32_t>(bit)) != 0;
    };
    using EditorDiscrete = OpenTuneAudioProcessor::EditorDiscrete;

#if JucePlugin_Enable_ARA
    if (processorRef_.isBoundToARA())
        processorRef_.collectPlaybackSnapshots();
#endif
    applyUiZoomIfNeeded();

#if !JucePlugin_Build_Standalone
    // Host transport metadata (BPM/time signature): one acquire load.
    // The audio thread bumps the generation counter on change (RT-safe, no
    // message posting); UI refresh happens only when it moved. Acquire pairs
    // with the release bump so the metadata stores are visible.
    const uint32_t generation = processorRef_.getHostTransportMetadataGeneration();
    if (generation != lastHostMetadataGeneration_) {
        lastHostMetadataGeneration_ = generation;
        syncHostTransportMetadata();
    }
#endif

    // Cheap predicate re-check: host may close modals without any editor-side
    // hook (visibility/resized), so keep this as a fallback trigger. 宿主模态
    // 状态没有 owner 事件可置位，因此按原节拍保留（职责清单保留项）。
    maybeStartOnboarding();

    // Heartbeat ticks first — match Standalone pattern: overview/camera
    // state is stable before any content projection runs.
    // pianoRoll_ heartbeat runs unconditionally so VST3/ARA can advance
    // WaveformMipmapCache even before the PianoRoll is showing.
    pianoRoll_.onHeartbeatTick();

    // 离散：捕获投影缓存（非 ARA）只在离散位刷新；心跳本体不扫描会话、不读快照。
    if (hasDirty(EditorDiscrete::Capture) || hasDirty(EditorDiscrete::RenderWork)
        || hasDirty(EditorDiscrete::ActiveContent))
        refreshCaptureProjectionCache();

    // 离散：Capture（session 存在性 / 全局状态 / 片段集合）→ 外部编辑可用性、录制按钮、tint。
    if (hasDirty(EditorDiscrete::Capture))
        updateCapturePresentationFromDiscreteState();

    if (hasCaptureSession_) {
        // 每拍只做缓存 + position 的活动 segment 选择（原节拍）；快照来自缓存。
        const auto sync = syncContentProjectionToPianoRoll();
        if (sync.presentedIdentityChanged)
            dirty |= static_cast<std::uint32_t>(EditorDiscrete::ActiveContent);
        // 离散：活动内容 revision（owner 事件置位后才读；与徽标共用同一缓存快照）。
        if (hasDirty(EditorDiscrete::Capture) || hasDirty(EditorDiscrete::RenderWork)
            || hasDirty(EditorDiscrete::ActiveContent)) {
            syncPresentedContentRevisions(sync.activeContentKey, sync.activeSnapshot.get());
        }
        if (pianoRoll_.isShowing()) {
            std::vector<double> overviewSampleRates;
            overviewSampleRates.reserve(capturePlacementSnapshots_.size());
            for (const auto& snapshot : capturePlacementSnapshots_)
                overviewSampleRates.push_back(snapshot != nullptr ? snapshot->audioSampleRate : 0.0);
            overviewStrip_.onHeartbeatTickRegular(sync.placements,
                                                  sync.timelineViewStartSeconds,
                                                  sync.timelineViewEndSeconds,
                                                  pianoRoll_.timelineCamera(),
                                                  pianoRoll_.timelinePolicyViewportWidth(),
                                                  std::move(overviewSampleRates));
        }
        showOriginalF0Failures(processorRef_.takeOriginalF0FailureEvents());
    } else if (pianoRoll_.isShowing()) {
        overviewStrip_.onHeartbeatTick(pianoRoll_.editedContentKey(),
                                      pianoRoll_.activeContentProjection(),
                                      pianoRoll_.timelineCamera(),
                                      pianoRoll_.timelinePolicyViewportWidth(),
                                      lastPianoRollSampleRate_);
    }

    // 离散：渲染徽标（活动内容 chunk stats）与无障碍播报。
    if (hasDirty(EditorDiscrete::RenderWork) || hasDirty(EditorDiscrete::ActiveContent))
        updateRenderBadgeFromDiscreteState();

    // 离散：外部编辑应用完成 → 播报一次（count 只在置位后读）。
    if (hasDirty(EditorDiscrete::ExternalEdit)) {
        // Accessibility: the notes change without any other sign; say so. The check itself
        // lives in the processor now, so watch its counter (-1: first tick, nothing to say yet).
        const int externalEditApplied = processorRef_.getExternalEditAppliedCount();
        if (lastExternalEditAppliedCount_ >= 0 && externalEditApplied != lastExternalEditAppliedCount_)
            a11y::announce(pianoRoll_, LOC_RAW("External edit applied"), a11y::SpeechQueue::keepAll);
        lastExternalEditAppliedCount_ = externalEditApplied;
    }

    // Playhead position: TransportBar gets presented position via processorRef_.getPosition()
    // which maps to the shared PlayHeadState projection. PianoRoll reads presented position
    // directly from PlayHeadState in its VBlank callback.
    const double positionSeconds = processorRef_.getPosition();
    transportBar_.setPositionSeconds(positionSeconds);

    // Playing state sync: TransportBar reflects canonical state from the processor.
    if (transportBar_.isPlaying() != processorRef_.isPlaying()) {
        transportBar_.setPlaying(processorRef_.isPlaying());
    }

    // 离散：宿主循环态（音频线程 release 置位，acquire 消费）→ 循环值只读一次再比较/设置。
    if (hasDirty(EditorDiscrete::LoopState)) {
        const bool loopEnabled = processorRef_.isLoopEnabled();
        if (transportBar_.isLoopEnabled() != loopEnabled)
            transportBar_.setLoopEnabled(loopEnabled);
    }

    // 显示模式偏好：owner 代际自增（原子读，不算产品查询）；变化时才读一次模式。
    const std::uint32_t displayModeGeneration = appPreferences_.getTimelineDisplayModeGeneration();
    if (displayModeGeneration != lastSeenDisplayModeGeneration_) {
        lastSeenDisplayModeGeneration_ = displayModeGeneration;
        const auto prefMode = appPreferences_.getTimelineDisplayMode();
        if (prefMode != timelineDisplayMode_) {
            timelineDisplayMode_ = prefMode;
            transportBar_.setTimelineDisplayMode(timelineDisplayMode_);
            pianoRoll_.setTimelineDisplayMode(timelineDisplayMode_);
        }
    }
}

void OpenTuneAudioProcessorEditor::updateRenderBadgeFromDiscreteState()
{
    const auto activeKey = pianoRoll_.editedContentKey();
    bool shouldShowBadge = false;
    const auto chunkStats = processorRef_.getReadableContentChunkStats(activeKey);
    if (chunkStats.hasActiveWork()) {
        renderBadge_.setMessageText(LOC_RAW("Rendering (")
            + juce::String(chunkStats.idle + chunkStats.blank) + "/" + juce::String(chunkStats.total()) + ")");
        shouldShowBadge = true;
    }

    const bool shouldShowOverlay = autoRenderOverlay_.isVisible();

    // Accessibility: sighted users see the "Rendering" badge go away. Say when a render that took
    // a while is done, so it is clear playback now has the correction. Short renders stay silent
    // so this does not talk over the note speech after every key press.
    if (shouldShowBadge && !renderBadgeWasShown_) {
        renderStartedMs_ = juce::Time::getMillisecondCounter();
    } else if (!shouldShowBadge && renderBadgeWasShown_ && !shouldShowOverlay
               && juce::Time::getMillisecondCounter() - renderStartedMs_ >= kRenderDoneSpeechMinMs) {
        a11y::announce(pianoRoll_, LOC_RAW("Rendering done"), a11y::SpeechQueue::keepAll);
    }
    renderBadgeWasShown_ = shouldShowBadge;

    if (renderBadge_.isVisible() != shouldShowBadge)
        renderBadge_.setVisible(shouldShowBadge);
}

// Capture 位消费点：外部编辑可用性、录制按钮、PianoRoll tint。
void OpenTuneAudioProcessorEditor::updateCapturePresentationFromDiscreteState()
{
    // External Edit 按钮可用性跟随 Capture Session 对象的存在（ARA 绑定会清空
    // CaptureSession）。setter 相同值时为 no-op，不触发 resized。
    const bool hasCaptureSession = processorRef_.getCaptureSession() != nullptr;
    transportBar_.setExternalEditAvailable(hasCaptureSession);

    // Non-ARA capture state is driven by the processor's own Timer (tick()).
    // Editor only syncs UI state from the capture session.
    if (auto* session = processorRef_.getCaptureSession()) {
        // Sync record button visual state
        using OpenTune::Capture::SessionState;
        const auto captureState = session->getGlobalState();
        pianoRoll_.setTrackCaptureTint(captureState == SessionState::HasCapturing);
        if (captureState == SessionState::HasCapturing)
            transportBar_.setRecordButtonState(RecordButtonState::Capturing);
        else if (captureState == SessionState::HasProcessing)
            transportBar_.setRecordButtonState(RecordButtonState::Processing);
        else
            transportBar_.setRecordButtonState(RecordButtonState::Idle);
    }
}

// =========================================================================
// syncHostTransportMetadata �?host transport metadata (BPM / time signature)
// applied to the UI. Called from the heartbeat when the processor's RT-safe
// generation counter moved (audio thread bumps it on change; never posts
// messages, no locks/allocations on the real-time path).
// =========================================================================

void OpenTuneAudioProcessorEditor::syncHostTransportMetadata()
{
    // BPM sync (host-owned, read-only)
    const double bpm = processorRef_.getBpm();
    if (bpm > 0.0 && std::abs(bpm - lastSyncedBpm_) > 0.001) {
        transportBar_.setBpm(bpm);
        pianoRoll_.setBpm(bpm);
        lastSyncedBpm_ = bpm;
    }

    // Time signature sync (host-owned, read-only)
    const int timeSigNum = processorRef_.getTimeSigNumerator();
    const int timeSigDenom = processorRef_.getTimeSigDenominator();
    if (timeSigNum > 0 && timeSigDenom > 0
        && (timeSigNum != lastSyncedTimeSigNum_ || timeSigDenom != lastSyncedTimeSigDenom_)) {
        transportBar_.setTimeSignature(timeSigNum, timeSigDenom);
        pianoRoll_.setTimeSignature(timeSigNum, timeSigDenom);
        lastSyncedTimeSigNum_ = timeSigNum;
        lastSyncedTimeSigDenom_ = timeSigDenom;
    }
}

// =========================================================================
// syncParameterPanelFromSelection
// =========================================================================

void OpenTuneAudioProcessorEditor::syncParameterPanelFromSelection(bool forceClipParameterProjection)
{
    ParameterPanelSyncContext context;
    context.clipRetuneSpeedPercent = pianoRoll_.getCurrentRetuneSpeed() * 100.0f;
    context.clipVibratoDepth = pianoRoll_.getCurrentVibratoDepth();
    context.clipVibratoRate = pianoRoll_.getCurrentVibratoRate();
    context.wasShowingSelectionParameters = showingSingleNoteParams_;
    context.forceClipParameterProjection = forceClipParameterProjection;

    context.hasSelectedNoteParameters = pianoRoll_.getSingleSelectedNoteParameters(
        context.selectedNoteRetuneSpeedPercent,
        context.selectedNoteVibratoDepth,
        context.selectedNoteVibratoRate);

    const auto decision = resolveParameterPanelSyncDecision(context);
    if (decision.shouldSetRetuneSpeed) {
        parameterPanel_.setRetuneSpeed(decision.retuneSpeedPercent);
    }
    if (decision.shouldSetVibratoDepth) {
        parameterPanel_.setVibratoDepth(decision.vibratoDepth);
    }
    if (decision.shouldSetVibratoRate) {
        parameterPanel_.setVibratoRate(decision.vibratoRate);
    }

    showingSingleNoteParams_ = decision.nextShowingSelectionParameters;
}

// =========================================================================
// languageChanged
// =========================================================================

void OpenTuneAudioProcessorEditor::languageChanged(Language newLanguage)
{
    juce::ignoreUnused(newLanguage);

    menuBar_.menuItemsChanged();
    menuBar_.repaint();

    transportBar_.refreshLocalizedText();
    topBar_.refreshLocalizedText();
    parameterPanel_.refreshLocalizedText();
    pianoRoll_.refreshLocalizedText();

    repaint();
    if (onboardingOverlay_ != nullptr)
        onboardingOverlay_->refreshLanguage();
}

void OpenTuneAudioProcessorEditor::onboardingRequested()
{
    if (onboardingOverlay_ != nullptr && !onboardingOverlay_->isActive())
        onboardingOverlay_->start();
}

ContentKey OpenTuneAudioProcessorEditor::resolveCurrentContentKey()
{
    return resolveCurrentContentSync().activeContentKey;
}

std::vector<juce::ARAPlaybackRegion*>
OpenTuneAudioProcessorEditor::resolveContentScopeRegions() const
{
#if JucePlugin_Enable_ARA
    // ARA 角色分派：PlaybackRenderer 实例使用宿主分配的 regions；
    // 只有 EditorView 的实例使用宿主选择（直接选择，其次有效选择）。
    // 选择命中分配列表时排到首位，作为当前编辑目标。
    auto* view = getARAEditorView();
    auto selectedRegions = view != nullptr
        ? view->getViewSelection().getPlaybackRegions<juce::ARAPlaybackRegion>()
        : std::vector<juce::ARAPlaybackRegion*>{};
    if (selectedRegions.empty() && view != nullptr)
        selectedRegions = view->getViewSelection().getEffectivePlaybackRegions<juce::ARAPlaybackRegion>();

    auto regions = processorRef_.getAssignedPlaybackRegions();
    if (regions.empty())
        return selectedRegions;

    if (!selectedRegions.empty())
    {
        const auto focused = std::find(regions.begin(), regions.end(), selectedRegions.front());
        if (focused != regions.end())
            std::rotate(regions.begin(), focused, focused + 1);
    }
    return regions;
#else
    return {};
#endif
}

void OpenTuneAudioProcessorEditor::syncPresentedContentRevisions(ContentKey key, const EditableContentSnapshot* snapshot)
{
    const auto revisionPulse = resolveContentRevisionPulse(snapshot ? snapshot->notesRevision : 0,
                                                          snapshot ? snapshot->timeGridRevision : 0,
                                                          snapshot ? snapshot->pitchRevision : 0,
                                                          lastPianoRollNotesRevision_,
                                                          lastPianoRollTimeGridRevision_,
                                                          lastPianoRollPitchRevision_);
    if (key.isValid() && key == lastRevisionObservedContentKey_) {
        if (revisionPulse.notesChanged)
            pianoRoll_.onNotesRevisionChanged();
        if (revisionPulse.timeGridChanged)
            pianoRoll_.onTimeGridRevisionChanged();
        if (revisionPulse.pitchChanged)
            pianoRoll_.onPitchRevisionChanged();
    }
    lastRevisionObservedContentKey_ = key;
    lastPianoRollNotesRevision_ = revisionPulse.nextNotesRevision;
    lastPianoRollTimeGridRevision_ = revisionPulse.nextTimeGridRevision;
    lastPianoRollPitchRevision_ = revisionPulse.nextPitchRevision;

    const auto pitchShift = snapshot ? snapshot->pitchShiftSettings : PitchShiftSettings::identity();
    if (pitchShift != lastPitchShiftIndicatorSettings_) {
        lastPitchShiftIndicatorSettings_ = pitchShift;
        parameterPanel_.setPitchShiftIndicator(pitchShift.semitone, pitchShift.cents);
    }
}

void OpenTuneAudioProcessorEditor::showOriginalF0Failures(std::deque<OriginalF0FailureEvent> events)
{
    for (const auto& event : events) {
        const auto reason = event.reason.isNotEmpty() ? event.reason : LOC(kOriginalF0FailureReasonUnavailable);
        const auto summary = Loc::format(LOC(kOriginalF0FailureDetail),
            juce::String(static_cast<juce::int64>(event.contentKey.objectId)),
            getDomainKindName(event.contentKey.domainKind), reason);
        OpenTune::ConfirmDialogContent::showDiagnostic(
            &contentRoot_, LOC(kOriginalF0FailureTitle), summary,
            AppLogger::makeDiagnosticText("OriginalF0/FCPE domain="
                + juce::String(getDomainKindName(event.contentKey.domainKind)) + " contentKey="
                + juce::String(static_cast<juce::int64>(event.contentKey.objectId)), reason));
    }
}

#if JucePlugin_Enable_ARA
void OpenTuneAudioProcessorEditor::onNewSelection(const juce::ARAViewSelection&)
{
    processorRef_.getDocumentController()->presentationChanges().sendChangeMessage();
}

void OpenTuneAudioProcessorEditor::changeListenerCallback(juce::ChangeBroadcaster*)
{
    refreshAraPresentation();
}

void OpenTuneAudioProcessorEditor::refreshAraPresentation()
{
    const auto scheme = appPreferences_.getAudioEditingScheme();
    if (pianoRoll_.isOpenDyne() != AudioEditingScheme::usesNotesPrimaryScheme(scheme))
        syncSharedAppPreferences();

    const auto sync = syncContentProjectionToPianoRoll();
    // ARA 事件路径的活动内容切换在此置位，供下一次心跳消费（心跳路径只用返回值同拍并入）。
    if (sync.presentedIdentityChanged)
        markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete::ActiveContent);
    transportBar_.setRecordButtonEnabled(sync.hasPlacements());
    const auto snapshot = processorRef_.getContentSnapshot(sync.activeContentKey);
    syncPresentedContentRevisions(sync.activeContentKey, snapshot.get());
    showOriginalF0Failures(processorRef_.getDocumentController()->takeOriginalF0FailureEvents());
    syncOriginalF0Overlay();
}

void OpenTuneAudioProcessorEditor::syncOriginalF0Overlay()
{
    if (!originalF0OverlayTargetContentKey_.isValid())
        return;

    const auto snapshot = processorRef_.getContentSnapshot(originalF0OverlayTargetContentKey_);
    if (snapshot != nullptr) {
        if (snapshot->originalF0State != OriginalF0State::Ready
            && snapshot->originalF0State != OriginalF0State::Failed) {
            autoRenderOverlay_.setMessageText(LOC_RAW("Processing audio"));
            autoRenderOverlay_.setVisible(true);
            return;
        }
        const bool failed = snapshot->originalF0State == OriginalF0State::Failed;
        a11y::announce(pianoRoll_, failed ? LOC_RAW("Audio analysis failed")
            : Loc::format(LOC_RAW("Audio read, notes: {0}"), juce::String(snapshot->notes.size())),
            a11y::SpeechQueue::keepAll);
    }
    originalF0OverlayTargetContentKey_ = {};
    autoRenderOverlay_.setVisible(false);
}
#endif

void OpenTuneAudioProcessorEditor::readScopeAudio()
{
#if JucePlugin_Enable_ARA
    auto* dc = processorRef_.getDocumentController();
    if (dc == nullptr)
        return;

    const auto projections = dc->getPlaybackRegionProjectionsFor(resolveContentScopeRegions());
    if (projections.empty() || projections.front().playbackRegion == nullptr)
        return;

    const auto& target = projections.front();
    const int refreshed = dc->requestReadAudioForPlaybackRegion(target.playbackRegion);
    if (refreshed < 0) {
        AppLogger::log("ReadAudio: auto-read failed");
        return;
    }
    if (refreshed == 0)
        return;

    AppLogger::log("ReadAudio: refreshed " + juce::String(refreshed)
        + " AudioModification(s) for scoped playback region");
    originalF0OverlayTargetContentKey_ = target.contentKey;
#endif
}

OpenTuneAudioProcessorEditor::PianoRollContentSync
OpenTuneAudioProcessorEditor::resolveCurrentContentSync()
{
    PianoRollContentSync sync;

#if JucePlugin_Enable_ARA
    if (const auto* dc = processorRef_.getDocumentController()) {
        const auto projections = dc->getPlaybackRegionProjectionsFor(resolveContentScopeRegions());
        processorRef_.setNotePitchAuditionTargetRegion(
            projections.empty() ? nullptr : projections.front().playbackRegion);
        for (const auto& region : projections) {
            if (!region.contentKey.isValid())
                continue;
            const auto projection = makePianoRollLocalProjection(processorRef_, region);
            if (!projection.isValid())
                continue;
            sync.placements.push_back(makePlacement(region.contentKey, projection,
                region.displayColour.value_or(UIColors::noteBlock)));
        }

        if (sync.placements.empty())
            return sync;

        sync.activeContentKey = sync.placements.front().contentKey;
        sync.activePlacementIdentity = PianoRollPlacementIdentity{
            sync.activeContentKey, sync.placements.front().projection};
        return sync;
    }
#endif

    // 非 ARA（VST3 捕获）：placements 与快照来自离散缓存；活动 segment 由连续
    // position 从缓存选择（原节拍），稳态不再扫描会话或读快照。
    sync.isRegularVst3Capture = true;
    sync.placements = capturePlacements_;
    if (sync.placements.empty())
        return sync;

    sync.activeContentKey = chooseActiveCaptureContentKey(capturePlacements_,
                                                          captureActiveDisplaySegmentId_,
                                                          processorRef_.getPosition());
    for (size_t i = 0; i < sync.placements.size(); ++i) {
        if (sync.placements[i].contentKey == sync.activeContentKey) {
            sync.activePlacementIdentity = PianoRollPlacementIdentity{
                sync.placements[i].contentKey, sync.placements[i].projection};
            sync.activeSnapshot = capturePlacementSnapshots_[i];
            break;
        }
    }
    if (!sync.activePlacementIdentity.has_value())
        sync.activeContentKey = {};

    sync.timelineViewStartSeconds = 0.0;
    sync.timelineViewEndSeconds = captureTimelineViewEndSeconds_;

    return sync;
}

void OpenTuneAudioProcessorEditor::refreshCaptureProjectionCache()
{
    capturePlacements_.clear();
    capturePlacementSnapshots_.clear();
    captureActiveDisplaySegmentId_ = 0;
    captureTimelineViewEndSeconds_ = 0.0;

#if JucePlugin_Enable_ARA
    // ARA 绑定实例的投影来自 DC，不走捕获缓存（绑定会清空 CaptureSession）。
    if (processorRef_.getDocumentController() != nullptr) {
        hasCaptureSession_ = false;
        return;
    }
#endif

    auto* session = processorRef_.getCaptureSession();
    hasCaptureSession_ = session != nullptr;
    if (session == nullptr)
        return;

    captureActiveDisplaySegmentId_ = session->getActiveDisplaySegmentId();
    for (const auto& segment : session->listEditedSegments()) {
        const auto projection = makeCaptureSegmentProjection(segment);
        capturePlacements_.push_back(makePlacement(segment.contentKey, projection, UIColors::noteBlock));
        // 同一次读取同时服务活动内容 snapshot/revision 与概览条采样率。
        capturePlacementSnapshots_.push_back(processorRef_.getContentSnapshot(segment.contentKey));
        captureTimelineViewEndSeconds_ = std::max(captureTimelineViewEndSeconds_,
                                                  projection.timelineEndSeconds());
    }
}

bool OpenTuneAudioProcessorEditor::keyPressed(const juce::KeyPress& key)
{
    if (onboardingOverlay_ != nullptr && onboardingOverlay_->isActive())
        return true;

    return handleEditorShortcut(key);
}

bool OpenTuneAudioProcessorEditor::handleEditorShortcut(const juce::KeyPress& key)
{
    const int keyCode = key.getKeyCode();
    const bool unmodifiedArrow = !key.getModifiers().isAnyModifierKeyDown()
        && (keyCode == juce::KeyPress::upKey || keyCode == juce::KeyPress::downKey
            || keyCode == juce::KeyPress::leftKey || keyCode == juce::KeyPress::rightKey);
    if (unmodifiedArrow && pianoRoll_.hasKeyboardFocus(true))
        return pianoRoll_.keyPressed(key);

    if (pianoRoll_.handleViewportShortcut(key))
        return true;

    const auto& shortcutSettings = appPreferences_.getState().shared.shortcuts;

    if (KeyShortcutConfig::matchesShortcut(shortcutSettings, KeyShortcutConfig::ShortcutId::Undo, key)) {
        undoRequested();
        return true;
    }

    if (KeyShortcutConfig::matchesShortcut(shortcutSettings, KeyShortcutConfig::ShortcutId::Redo, key)) {
        redoRequested();
        return true;
    }

    return false;
}

void OpenTuneAudioProcessorEditor::retuneSpeedChanged(float speed)
{
    const float normalized = speed / 100.0f;
    auto result = pianoRoll_.editParameter(AudioEditingScheme::ParameterId::RetuneSpeed, normalized);
    if (result.status == AudioEditingScheme::ParameterEditStatus::NoTarget) {
        pianoRoll_.setCreationDefault(AudioEditingScheme::ParameterId::RetuneSpeed, normalized);
    }
    syncParameterPanelFromSelection(result.status == AudioEditingScheme::ParameterEditStatus::Failed);
    announceParameterEdit(AudioEditingScheme::ParameterId::RetuneSpeed, result);
}

void OpenTuneAudioProcessorEditor::vibratoDepthChanged(float value)
{
    auto result = pianoRoll_.editParameter(AudioEditingScheme::ParameterId::VibratoDepth, value);
    if (result.status == AudioEditingScheme::ParameterEditStatus::NoTarget) {
        pianoRoll_.setCreationDefault(AudioEditingScheme::ParameterId::VibratoDepth, value);
    }
    syncParameterPanelFromSelection(result.status == AudioEditingScheme::ParameterEditStatus::Failed);
    announceParameterEdit(AudioEditingScheme::ParameterId::VibratoDepth, result);
}

void OpenTuneAudioProcessorEditor::vibratoRateChanged(float value)
{
    auto result = pianoRoll_.editParameter(AudioEditingScheme::ParameterId::VibratoRate, value);
    if (result.status == AudioEditingScheme::ParameterEditStatus::NoTarget) {
        pianoRoll_.setCreationDefault(AudioEditingScheme::ParameterId::VibratoRate, value);
    }
    syncParameterPanelFromSelection(result.status == AudioEditingScheme::ParameterEditStatus::Failed);
    announceParameterEdit(AudioEditingScheme::ParameterId::VibratoRate, result);
}

void OpenTuneAudioProcessorEditor::noteSplitChanged(float value)
{
    // NoTarget 时 editParameter 内部已回落更新创建默认值
    const auto result = pianoRoll_.editParameter(AudioEditingScheme::ParameterId::NoteSplit, value);
    syncParameterPanelFromSelection(result.status == AudioEditingScheme::ParameterEditStatus::Failed);
    announceParameterEdit(AudioEditingScheme::ParameterId::NoteSplit, result);
}

void OpenTuneAudioProcessorEditor::announceParameterEdit(AudioEditingScheme::ParameterId id,
                                                          const AudioEditingScheme::ParameterEditResult& result)
{
    // Only while a panel control has focus (keyboard use). Arrow changes arrive here once the
    // keys stop (AccessibleKnob), typed values and Backspace at once.
    auto* focused = juce::Component::getCurrentlyFocusedComponent();
    if (focused == nullptr || !parameterPanel_.isParentOf(focused))
        return;
    const auto text = pianoRoll_.describeParameterEdit(id, result);
    if (text.isNotEmpty())
        a11y::announce(*focused, text, a11y::SpeechQueue::keepAll);
}

void OpenTuneAudioProcessorEditor::toolSelected(int toolId)
{
    if (toolId < 0 || toolId > static_cast<int>(ToolId::Eraser)) {
        return;
    }

    const auto tool = static_cast<ToolId>(toolId);
    pianoRoll_.setCurrentTool(tool);
}

void OpenTuneAudioProcessorEditor::importAudioRequested()
{
#if JucePlugin_Build_AU
    OpenTune::ConfirmDialogContent::showMessage(&contentRoot_,
                                                "Import Audio",
                                                "Please import audio from your DAW in "
                                                    + juce::String(kHostPluginFormatName) + " mode.");
#else
    OpenTune::ConfirmDialogContent::showMessage(&contentRoot_,
                                                 LOC(kImportAudioDialog),
                                                 LOC(kVst3ImportAudio));
#endif
}

void OpenTuneAudioProcessorEditor::exportAudioRequested(MenuBarComponent::ExportType exportType)
{
    juce::ignoreUnused(exportType);
#if JucePlugin_Build_AU
    OpenTune::ConfirmDialogContent::showMessage(&contentRoot_,
                                                "Export Audio",
                                                "Please render/export from your DAW in "
                                                    + juce::String(kHostPluginFormatName) + " mode.");
#else
    OpenTune::ConfirmDialogContent::showMessage(&contentRoot_,
                                                 LOC(kExportAudio),
                                                 LOC(kVst3ExportAudio));
#endif
}

void OpenTuneAudioProcessorEditor::openProjectRequested()
{
    showHostManagedMessage(&contentRoot_, LOC(kOpenProjectDialog),
                           LOC(kProjectFileManagementStandalone));
}

void OpenTuneAudioProcessorEditor::saveProjectRequested()
{
    showHostManagedMessage(&contentRoot_, LOC(kSaveProject),
                           LOC(kProjectFileManagementStandalone));
}

void OpenTuneAudioProcessorEditor::saveProjectAsRequested()
{
    showHostManagedMessage(&contentRoot_, LOC(kSaveProjectAs),
                           LOC(kProjectFileManagementStandalone));
}

void OpenTuneAudioProcessorEditor::openRecentProjectRequested(const juce::File&)
{
    showHostManagedMessage(&contentRoot_, LOC(kOpenRecentProject),
                           LOC(kProjectFileManagementStandalone));
}

void OpenTuneAudioProcessorEditor::clearRecentProjectsRequested()
{
    // No-op in VST3 mode
}

void OpenTuneAudioProcessorEditor::preferencesRequested()
{
    showPreferencesDialog();
}

void OpenTuneAudioProcessorEditor::showPreferencesDialog()
{
    if (preferencesDialog_ != nullptr)
        return;

    auto pages = SharedPreferencePages::create(
        appPreferences_, [this] { syncSharedAppPreferences(); }, true);

    // Insert Audio page (with rendering priority) at the beginning
    auto onF0ModelChangeFailed = [this](const juce::String& reason) {
        ConfirmDialogContent::showDiagnostic(
            &contentRoot_, LOC_RAW("OriginalF0 model initialization failed"), reason,
            AppLogger::makeDiagnosticText("OriginalF0 model initialization", reason));
    };
    auto audioPage = SharedPreferencePages::createRenderingPriorityComponent(
        appPreferences_, processorRef_.getProcessingPreferenceRuntimeOperations(),
        [this] { syncSharedAppPreferences(); },
        std::move(onF0ModelChangeFailed),
        [safeThis = juce::Component::SafePointer<OpenTuneAudioProcessorEditor>(this)] {
            if (safeThis != nullptr)
                safeThis->onboardingRequested();
        },
        true);
    pages.insert(pages.begin(), { LOC(kAudio), std::move(audioPage.component), audioPage.height });

    auto* dialogContent = new TabbedPreferencesDialog(std::move(pages));

    // 根据当前屏幕可用区域计算对话框尺寸，适配不同显示器和分辨率
    const auto usable = getParentMonitorArea();
    const int maxW = juce::jmin(640, usable.getWidth() - 48);
    const int maxH = juce::jmin(560, usable.getHeight() - 48);
    dialogContent->setSize(juce::jmax(480, maxW), juce::jmax(480, maxH));

    juce::DialogWindow::LaunchOptions options;
    options.content.setOwned(dialogContent);
    options.dialogTitle = LOC(kPreferences);
    options.componentToCentreAround = &contentRoot_;
    options.dialogBackgroundColour = UIColors::backgroundDark;
    options.escapeKeyTriggersCloseButton = true;
    options.useNativeTitleBar = false;
    options.resizable = true;
    options.useBottomRightCornerResizer = true;
    // 确保对话框打开前 PianoRoll 持有焦点，JUCE 模态管理器会在关闭时自动恢复
    pianoRoll_.grabKeyboardFocus();
    preferencesDialog_.reset(options.create());

    const auto safeEditor = juce::Component::SafePointer<OpenTuneAudioProcessorEditor>(this);
    const auto safeDialog = juce::Component::SafePointer<juce::DialogWindow>(preferencesDialog_.get());
    preferencesDialog_->enterModalState(
        true,
        juce::ModalCallbackFunction::create([safeEditor, safeDialog](int) {
            if (safeEditor != nullptr
                && safeDialog != nullptr
                && safeEditor->preferencesDialog_.get() == safeDialog.getComponent()) {
                safeEditor->preferencesDialog_.reset();
            }
        }),
        false);
}

void OpenTuneAudioProcessorEditor::helpRequested()
{
#if JucePlugin_Build_AU
    showHostManagedMessage(&contentRoot_, "Help",
                           "Open the host DAW plugin help/manual entry for "
                               + juce::String(kHostPluginFormatName) + " usage guidance.");
#else
    showHostManagedMessage(&contentRoot_, LOC(kHelpDialog),
                           LOC(kVst3Help));
#endif
}

void OpenTuneAudioProcessorEditor::aboutRequested()
{
    AboutDialogContent::show(&contentRoot_);
}

void OpenTuneAudioProcessorEditor::showWaveformToggled(bool shouldShow)
{
    pianoRoll_.setShowWaveform(shouldShow);
}

void OpenTuneAudioProcessorEditor::showPianoKeyboardToggled(bool shouldShow)
{
    appPreferences_.setShowPianoKeyboard(shouldShow);
    syncSharedAppPreferences();
}

void OpenTuneAudioProcessorEditor::scaleAssistToggled(bool enabled)
{
    appPreferences_.setScaleAssistEnabled(enabled);
    syncSharedAppPreferences();
}

void OpenTuneAudioProcessorEditor::noteNameModeChanged(NoteNameMode noteNameMode)
{
    if (appPreferences_.getState().shared.pianoRollVisualPreferences.noteNameMode != noteNameMode) {
        appPreferences_.setNoteNameMode(noteNameMode);
    }

    syncSharedAppPreferences();
    menuBar_.repaint();
}

void OpenTuneAudioProcessorEditor::showUnvoicedFramesToggled(bool shouldShow)
{
    if (appPreferences_.getState().shared.pianoRollVisualPreferences.showUnvoicedFrames != shouldShow) {
        appPreferences_.setShowUnvoicedFrames(shouldShow);
    }

    syncSharedAppPreferences();
    menuBar_.repaint();
}

void OpenTuneAudioProcessorEditor::themeChanged(ThemeId themeId)
{
    if (appPreferences_.getState().shared.theme != themeId) {
        appPreferences_.setTheme(themeId);
    }

    applyThemeToEditor(themeId);
}

void OpenTuneAudioProcessorEditor::applyThemeToEditor(ThemeId themeId)
{

    appliedThemeId_ = themeId;
    UIColors::applyTheme(themeId);

    if (themeId == ThemeId::Aurora) {
        setLookAndFeel(&auroraLookAndFeel_);
    } else {
        setLookAndFeel(&openTuneLookAndFeel_);
        openTuneLookAndFeel_.setColour(juce::TextButton::buttonColourId, UIColors::buttonNormal);
        openTuneLookAndFeel_.setColour(juce::TextButton::buttonOnColourId, UIColors::accent);
        openTuneLookAndFeel_.setColour(juce::TextButton::textColourOffId, UIColors::textPrimary);
        openTuneLookAndFeel_.setColour(juce::TextButton::textColourOnId, UIColors::textPrimary);
    }

    // Install process-wide default so independent DialogWindow title bars and
    // ordinary JUCE controls use the project theme.
    AuroraLookAndFeel::installAsDefault();

    topBar_.applyTheme();
    parameterPanel_.applyTheme();
    pianoRoll_.setPlayheadColour(UIColors::playhead);
    sendLookAndFeelChange();
    pianoRoll_.requestThemeRedraw();
    repaint();
}

void OpenTuneAudioProcessorEditor::undoRequested()
{
    parameterPanel_.commitPendingEdits();
    // Accessibility: sighted users see what came back; tell screen readers which action was undone.
    if (auto* action = processorRef_.getUndoManager().undo()) {
        refreshCaptureProjectionCache();
        if (syncContentProjectionToPianoRoll().presentedIdentityChanged)
            markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete::ActiveContent);
        pianoRoll_.onNotesRevisionChanged();
        a11y::announce(pianoRoll_, Loc::format(LOC_RAW("Undone: {0}"), action->getDescription()));
    } else {
        a11y::announce(pianoRoll_, LOC_RAW("Nothing to undo"));
    }
}

void OpenTuneAudioProcessorEditor::redoRequested()
{
    parameterPanel_.commitPendingEdits();
    if (auto* action = processorRef_.getUndoManager().redo()) {
        refreshCaptureProjectionCache();
        if (syncContentProjectionToPianoRoll().presentedIdentityChanged)
            markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete::ActiveContent);
        pianoRoll_.onNotesRevisionChanged();
        a11y::announce(pianoRoll_, Loc::format(LOC_RAW("Redone: {0}"), action->getDescription()));
    } else {
        a11y::announce(pianoRoll_, LOC_RAW("Nothing to redo"));
    }
}

void OpenTuneAudioProcessorEditor::mouseTrailThemeChanged(MouseTrailConfig::TrailTheme theme)
{
    juce::ignoreUnused(theme);
}

void OpenTuneAudioProcessorEditor::cursorStyleChanged(CursorStyleId style)
{
    juce::ignoreUnused(style);
}

void OpenTuneAudioProcessorEditor::playRequested()
{
}

void OpenTuneAudioProcessorEditor::pauseRequested()
{
}

void OpenTuneAudioProcessorEditor::stopRequested()
{
}

void OpenTuneAudioProcessorEditor::timelineDisplayModeChanged(TimelineDisplayMode mode)
{
    timelineDisplayMode_ = mode;
    appPreferences_.setTimelineDisplayMode(mode);
    transportBar_.setTimelineDisplayMode(mode);
    pianoRoll_.setTimelineDisplayMode(mode);
}

void OpenTuneAudioProcessorEditor::viewToggled(bool workspaceView)
{
    juce::ignoreUnused(workspaceView);
    // VST3: always single-clip piano view, ignore workspace view toggle
    transportBar_.setWorkspaceView(false);
    pianoRoll_.setVisible(true);
    pianoRoll_.grabKeyboardFocus();
    resized();
    repaint();
}

void OpenTuneAudioProcessorEditor::loopToggled(bool enabled)
{
    // VST3/ARA: loop 归宿主所有，插件不发送任何 transport 请求。
    juce::ignoreUnused(enabled);
}

void OpenTuneAudioProcessorEditor::bpmChanged(double newBpm)
{
    // VST3/ARA: host owns BPM. Do not write to processor.
    juce::ignoreUnused(newBpm);
}

void OpenTuneAudioProcessorEditor::timeSignatureChanged(int numerator, int denominator)
{
    // VST3/ARA: host owns time signature. Do not write to processor.
    juce::ignoreUnused(numerator);
    juce::ignoreUnused(denominator);
}

void OpenTuneAudioProcessorEditor::scaleChanged(int rootNote, int scaleType)
{
    if (suppressScaleChangedCallback_) {
        return;
    }

    const int clampedRoot = juce::jlimit(0, 11, rootNote);
    const int clampedType = juce::jlimit(1, 8, scaleType);
    pianoRoll_.setScale(clampedRoot, clampedType);

    const auto activeKey = resolveCurrentContentKey();
    if (activeKey.isValid()) {
        // 手动设置：唯一映射入口 makeDetectedKeyFromUi 固定 confidence=1.0 + origin=Manual
        const DetectedKey key = OpenTune::makeDetectedKeyFromUi(clampedRoot, clampedType);
        contentCommands_->setDetectedKey(activeKey, key);
    }
}



void OpenTuneAudioProcessorEditor::externalEditRequested()
{
    // 会话状态与启动委托给 Processor（Editor 销毁不清会话）。
    const auto activeKey = resolveCurrentContentKey();
    const auto snapshot = processorRef_.getContentSnapshot(activeKey);
    if (processorRef_.externalEditLaunchRequested(activeKey, snapshot ? *snapshot : EditableContentSnapshot{})) {
        refreshCaptureProjectionCache();
        if (syncContentProjectionToPianoRoll().presentedIdentityChanged)
            markEditorLocalDiscreteDirty(OpenTuneAudioProcessor::EditorDiscrete::ActiveContent);
        return;
    }

    OpenTune::ConfirmDialogContent::showMessage(&contentRoot_,
                                                LOC(kExternalEdit),
                                                snapshot != nullptr && snapshot->audioBuffer != nullptr
                                                    && snapshot->audioBuffer->getNumSamples() > 0
                                                    ? LOC(kExternalEditUnavailable)
                                                    : LOC(kExternalEditNeedsAudio));
}

void OpenTuneAudioProcessorEditor::recordRequested()
{
    if (auto* session = processorRef_.getCaptureSession()) {
        AppLogger::log("VST3 recordRequested mode=regular-vst3 processor="
            + juce::String::toHexString(reinterpret_cast<uintptr_t>(&processorRef_)));

        // 录音语义：已存在 Capturing 段时本次请求停止录音；否则创建一个新 take。
        using OpenTune::Capture::SessionState;
        if (session->getGlobalState() == SessionState::HasCapturing) {
            session->stopCapture();
            AppLogger::log("VST3 Capture: take stopped");
        } else if (session->armNewCapture()) {
            AppLogger::log("VST3 Capture: take armed");
        }
        return;
    }

#if !JucePlugin_Enable_ARA
    OpenTune::ConfirmDialogContent::showMessage(&contentRoot_,
#if JucePlugin_Build_AU
                                                "Read Audio",
                                                "This " + juce::String(kHostPluginFormatName)
                                                    + " instance is not ready for audio capture or ARA reading.");
#else
                                                LOC(kTooltipRecord),
                                                LOC(kVst3ReadAudioNotReady));
#endif
    return;
#else
    auto* dc = processorRef_.getDocumentController();

    AppLogger::log("VST3 recordRequested mode=ara-bound processor="
        + juce::String::toHexString(reinterpret_cast<uintptr_t>(&processorRef_))
        + " dc=" + juce::String::toHexString(reinterpret_cast<uintptr_t>(dc)));

    const auto scopedProjections = dc->getPlaybackRegionProjectionsFor(resolveContentScopeRegions());
    if (scopedProjections.empty() || scopedProjections.front().playbackRegion == nullptr)
    {
        AppLogger::log("VST3 recordRequested mode=ara-bound scoped region unavailable");
        transportBar_.setRecordButtonEnabled(false);
        OpenTune::ConfirmDialogContent::showMessage(&contentRoot_,
                                                    LOC(kTooltipRecord),
                                                    LOC(kVst3ReadAudioSelectionNotReady));
        return;
    }

    const auto& target = scopedProjections.front();
    const int refreshed = dc->requestReadAudioForPlaybackRegion(target.playbackRegion);
    if (refreshed < 0) {
        OpenTune::ConfirmDialogContent::showMessage(&contentRoot_, LOC(kTooltipRecord),
                                                    LOC(kVst3ReadAudioRegionsFailed));
        return;
    }
    if (refreshed == 0) {
        a11y::announce(pianoRoll_, LOC_RAW("Audio already read"));
        return;
    }

    AppLogger::log("ReadAudio: refreshed " + juce::String(refreshed)
        + " AudioModification(s) for scoped playback region");
    originalF0OverlayTargetContentKey_ = target.contentKey;
    a11y::announce(pianoRoll_, LOC_RAW("Processing audio"), a11y::SpeechQueue::keepAll);
#endif
}

bool OpenTuneAudioProcessorEditor::playheadPositionChangeRequested(double timeSeconds)
{
#if JucePlugin_Enable_ARA
    if (auto* docController = processorRef_.getDocumentController())
        return docController->requestCommitPlaybackPosition(timeSeconds);
#endif
    // Hosts without a playback controller keep the in-plugin edit cursor.
    // Do not call setPosition() and do not surface a status warning: the
    // DAW playhead stays where the user left it.
    juce::ignoreUnused(timeSeconds);
    return false;
}

bool OpenTuneAudioProcessorEditor::playheadPositionPreviewRequested(double timeSeconds)
{
#if JucePlugin_Enable_ARA
    if (auto* docController = processorRef_.getDocumentController())
        return docController->requestSetPlaybackPosition(timeSeconds);
#endif
    juce::ignoreUnused(timeSeconds);
    return false;
}

void OpenTuneAudioProcessorEditor::playPauseToggleRequested()
{
}

void OpenTuneAudioProcessorEditor::stopPlaybackRequested()
{
}

bool OpenTuneAudioProcessorEditor::pointerShortcutRequested(KeyShortcutConfig::ShortcutId id)
{
    switch (id) {
        case KeyShortcutConfig::ShortcutId::Undo:
            undoRequested();
            return true;
        case KeyShortcutConfig::ShortcutId::Redo:
            redoRequested();
            return true;
        default:
            return false;
    }
}

void OpenTuneAudioProcessorEditor::autoTuneRequested()
{
    const auto activeKey = resolveCurrentContentKey();
    AppLogger::log("AutoTune: vst3 request contentKey.objectId=" + juce::String(static_cast<juce::int64>(activeKey.objectId)));
    if (!activeKey.isValid()) {
        OpenTune::ConfirmDialogContent::showMessage(
            &contentRoot_,
            LOC(kAutoDialog),
            LOC(kAutoNeedsActiveAra));
        return;
    }

    OriginalF0State f0State = OriginalF0State::NotRequested;
    if (auto snap = processorRef_.getContentSnapshot(activeKey))
        f0State = snap->originalF0State;
#if JucePlugin_Enable_ARA
    else if (auto* dc = processorRef_.getDocumentController())
        f0State = dc->readOriginalF0State(activeKey);
#endif

    if (f0State == OriginalF0State::Extracting) {
        OpenTune::ConfirmDialogContent::showMessage(
            &contentRoot_,
            LOC(kOriginalF0),
            LOC(kOriginalF0Extracting));
        return;
    }

    if (f0State == OriginalF0State::Failed) {
        auto reason = processorRef_.getContentSnapshot(activeKey);
        juce::String failureReason = reason != nullptr
            ? juce::String(reason->originalF0FailureReason)
            : juce::String{};
#if JucePlugin_Enable_ARA
        if (failureReason.isEmpty())
            if (auto* dc = processorRef_.getDocumentController())
                failureReason = juce::String(dc->readOriginalF0FailureReason(activeKey));
#endif
        if (failureReason.isEmpty())
            failureReason = "OriginalF0 failure detail is unavailable at the content owner";
        OpenTune::ConfirmDialogContent::showMessage(
            &contentRoot_,
            LOC(kOriginalF0),
            LOC(kOriginalF0ExtractionFailed) + "\n\nReason: " + failureReason);
        return;
    }

    if (f0State != OriginalF0State::Ready) {
        OpenTune::ConfirmDialogContent::showMessage(
            &contentRoot_,
            LOC(kOriginalF0),
            LOC(kOriginalF0NotReadyForClip));
        return;
    }

    const auto result = pianoRoll_.applyAutoTuneToSelection();
    AppLogger::log("AutoTune: vst3 apply result=" + juce::String(result.applied() ? "true" : "false")
        + " message=" + result.message());
    if (!result.applied()) {
        // NoChange = 最终修正已达成：静默，不弹窗
        if (result.status != PianoRollComponent::AutoTuneApplyStatus::NoChange) {
            OpenTune::ConfirmDialogContent::showMessage(
                &contentRoot_,
                LOC(kAutoDialog),
                result.message());
        } else {
            // No dialog by design, but without sight the button seemed to do nothing.
            a11y::announce(pianoRoll_, LOC_RAW("Already corrected"));
        }
        return;
    }
    a11y::announce(pianoRoll_, LOC_RAW("AUTO correction applied"));

}

void OpenTuneAudioProcessorEditor::pitchShiftRequested()
{
    const auto activeKey = resolveCurrentContentKey();
    if (!activeKey.isValid()) return;

    PitchShiftSettings currentSettings = PitchShiftSettings::identity();
#if JucePlugin_Enable_ARA
    if (auto* dc = processorRef_.getDocumentController())
        currentSettings = dc->readPitchShift(activeKey);
    else
#endif
        currentSettings = processorRef_.getPitchShiftSettings(activeKey);

    auto* content = new OpenTune::PitchShiftDialogContent(currentSettings);
    content->setDialogParent(&contentRoot_);

    auto commands = getContentCommandsShared();
    // 直接使用 content 的确认/重置回调提交 undo；PitchShiftDialogContent 在回调后自行
    // closeParentDialog()，不额外创建非拥有的生命周期 helper（避免裸组件泄漏）。
    content->setOnConfirm([safeThis = juce::Component::SafePointer<OpenTuneAudioProcessorEditor>(this),
                           activeKey, currentSettings, commands](const OpenTune::PitchShiftSettings& newSettings) {
        if (safeThis == nullptr) return;
        if (newSettings != currentSettings && commands != nullptr)
            commands->commitPitchShiftEdit(activeKey, newSettings);
    });

    content->setOnReset([safeThis = juce::Component::SafePointer<OpenTuneAudioProcessorEditor>(this),
                         activeKey, currentSettings, commands]() {
        if (safeThis == nullptr) return;
        const auto identity = OpenTune::PitchShiftSettings::identity();
        if (identity != currentSettings && commands != nullptr)
            commands->commitPitchShiftEdit(activeKey, identity);
    });

    auto options = juce::DialogWindow::LaunchOptions();
    options.content.setOwned(content);
    options.dialogTitle = LOC(kPitchShift);
    options.dialogBackgroundColour = UIColors::backgroundDark;
    options.escapeKeyTriggersCloseButton = true;
    options.useNativeTitleBar = false;
    options.resizable = false;
    options.componentToCentreAround = &contentRoot_;
    pianoRoll_.grabKeyboardFocus();
    options.launchAsync();
}

void OpenTuneAudioProcessorEditor::currentToolChanged(ToolId tool)
{
    parameterPanel_.setActiveTool(static_cast<int>(tool));
}

void OpenTuneAudioProcessorEditor::parameterTargetWillChange(
    PianoRollComponent::Listener::ParameterTargetChangePolicy policy)
{
    if (policy == PianoRollComponent::Listener::ParameterTargetChangePolicy::Commit)
        parameterPanel_.commitPendingEdits();
    else
        parameterPanel_.cancelPendingEdits();
}

void OpenTuneAudioProcessorEditor::parameterTargetDidChange()
{
    syncParameterPanelFromSelection();
}

void OpenTuneAudioProcessorEditor::pitchCurveEdited(int startFrame, int endFrame)
{
    AppLogger::log("AutoTune: pitchCurveEdited startFrame=" + juce::String(startFrame) + " endFrame=" + juce::String(endFrame));
}

void OpenTuneAudioProcessorEditor::escapeKeyPressed()
{
    // 插件版无工作区/钢琴卷帘视图切换，Esc 无操作——空实现是有意为之。
}

void OpenTuneAudioProcessorEditor::overviewNavigateRequested(double visibleStartSeconds,
                                                             double pixelsPerSecond)
{
    pianoRoll_.navigateFromOverview({
        TimelineViewportRequest::Kind::Manual,
        TimelineViewportRequest::ViewKind::PianoRoll,
        visibleStartSeconds,
        0.0,  // Manual 分支不使用 currentVisibleStartSeconds
        0.0,
        pianoRoll_.timelinePolicyViewportWidth(),
        pixelsPerSecond
    });
}

OpenTuneAudioProcessorEditor::PianoRollContentSync
OpenTuneAudioProcessorEditor::syncContentProjectionToPianoRoll()
{
    auto sync = resolveCurrentContentSync();
    const bool identityChanged = sync.activePlacementIdentity.has_value() != presentedPlacementIdentity_.has_value()
        || (sync.activePlacementIdentity.has_value() && !(*sync.activePlacementIdentity == *presentedPlacementIdentity_));
    // 活动内容切换（投影 identity 的 owner 修改点）：由返回值同拍并入心跳消费；
    // 事件路径（ARA/撤销/外部编辑）在调用点置 ActiveContent 位。
    sync.presentedIdentityChanged = identityChanged;
    // Save old placement viewport before switch
    if (identityChanged)
        rememberPresentedPianoRollViewport();

    if (!sync.hasPlacements()) {
        presentedPlacementIdentity_.reset();
        // 同一 ContentKey 经空状态重新进入时强制首显
        lastResolvedScaleContentKey_ = ContentKey{};
        lastPianoRollContentKey_ = ContentKey{};
        lastPianoRollCurve_.reset();
        lastPianoRollBuffer_.reset();
        lastPianoRollSampleRate_ = 0;
        pianoRoll_.setTimelineContentPlacements({});
        pianoRoll_.setEditedContent(ContentKey{},
                                    nullptr,
                                    nullptr,
                                    static_cast<int>(OpenTuneAudioProcessor::getStoredAudioSampleRate()),
                                    identityChanged);
        return sync;
    }

    if (!sync.hasActiveContent()) {
        presentedPlacementIdentity_.reset();
        // 同一 ContentKey 经空状态重新进入时强制首显
        lastResolvedScaleContentKey_ = ContentKey{};
        lastPianoRollContentKey_ = ContentKey{};
        lastPianoRollCurve_.reset();
        lastPianoRollBuffer_.reset();
        lastPianoRollSampleRate_ = 0;
        pianoRoll_.setEditedContent(ContentKey{},
                                    nullptr,
                                    nullptr,
                                    static_cast<int>(OpenTuneAudioProcessor::getStoredAudioSampleRate()),
                                    identityChanged);
        pianoRoll_.setTimelineContentPlacements(sync.placements);
        return sync;
    }

    std::shared_ptr<const juce::AudioBuffer<float>> syncBuffer;
    std::shared_ptr<const PitchCurveSnapshot> curveSnapshot;
    DetectedKey detectedKey;
#if JucePlugin_Enable_ARA
    if (sync.activeContentKey.domainKind == DomainKind::ARAAudioModification) {
        if (const auto* dc = processorRef_.getDocumentController()) {
            syncBuffer = dc->readAudioBuffer(sync.activeContentKey);
            curveSnapshot = dc->readPitchCurve(sync.activeContentKey);
            detectedKey = dc->readDetectedKey(sync.activeContentKey);
        }
    } else
#endif
    {
        // 非 ARA：快照来自离散缓存（与心跳修订同步、概览采样率共用同一次读取）。
        const auto& snap = sync.activeSnapshot;
        syncBuffer = snap ? snap->audioBuffer : nullptr;
        curveSnapshot = snap ? snap->pitchCurve : nullptr;
        detectedKey = snap ? snap->detectedKey : DetectedKey{};
    }

    const int syncSampleRate = static_cast<int>(OpenTuneAudioProcessor::getStoredAudioSampleRate());

    // ARA snapshots intentionally do not carry PCM; the waveform source lives
    // in CRS and is registered by setEditedContent(). Install explicit
    // placements first so setEditedContent() cannot derive an empty placement
    // set and prune that freshly registered ARA waveform source.
    pianoRoll_.setTimelineContentPlacements(sync.placements);

    // 稳态 tick 不重建可变曲线：仅 identity/snapshot/buffer/sample rate 变化时提交。
    if (identityChanged
        || sync.activeContentKey != lastPianoRollContentKey_
        || curveSnapshot != lastPianoRollCurve_
        || syncBuffer != lastPianoRollBuffer_
        || syncSampleRate != lastPianoRollSampleRate_) {
        if (sync.isRegularVst3Capture && pianoRoll_.isOpenDyne())
            processorRef_.initializeLocalNoteTopology(sync.activeContentKey, pianoRoll_.getCurrentAutoTuneParams());
        pianoRoll_.setEditedContent(sync.activeContentKey,
                                    curveSnapshot,
                                    syncBuffer,
                                    syncSampleRate,
                                    identityChanged);
        lastPianoRollContentKey_ = sync.activeContentKey;
        lastPianoRollCurve_ = curveSnapshot;
        lastPianoRollBuffer_ = syncBuffer;
        lastPianoRollSampleRate_ = syncSampleRate;
    }

    // Viewport restore or fit on placement switch
    if (identityChanged && sync.activePlacementIdentity.has_value()) {
        const auto savedViewport = processorRef_.readPianoRollViewport(*sync.activePlacementIdentity);
        if (savedViewport.has_value()) {
            pianoRoll_.restoreViewportState({
                {savedViewport->cameraStartSeconds, savedViewport->cameraPixelsPerSecond},
                savedViewport->pixelsPerSemitone,
                savedViewport->verticalScrollOffset
            });
        } else {
            pianoRoll_.resetUserZoomFlag();
            pianoRoll_.fitToScreen();
            if (sync.activeContentKey.domainKind == DomainKind::RegularVST3Capture)
                pianoRoll_.requestInitialF0View(sync.activeContentKey);
        }
    }

    presentedPlacementIdentity_ = sync.activePlacementIdentity;

    if (syncBuffer != nullptr) {
        const int rootNote = static_cast<int>(detectedKey.root);
        const int scaleType = OpenTune::scaleToUiScaleType(detectedKey.scale);

        // 仅当 ContentKey 或 detectedKey 映射出的 root/type 与观察基线不同才回显；
        // 基线是 content 观察值而非 UI 显示值：手动设置未持久化时不会被回读覆盖。
        if (sync.activeContentKey != lastResolvedScaleContentKey_
            || rootNote != lastResolvedScaleRootNote_
            || scaleType != lastResolvedScaleType_) {
            suppressScaleChangedCallback_ = true;
            transportBar_.setScale(rootNote, scaleType);
            suppressScaleChangedCallback_ = false;

            pianoRoll_.setScale(rootNote, scaleType);

            lastResolvedScaleContentKey_ = sync.activeContentKey;
            lastResolvedScaleRootNote_ = rootNote;
            lastResolvedScaleType_ = scaleType;
        }
    }

    // First-insert auto Read. The document publishes the new projection after Read.
    if (!sync.isRegularVst3Capture && sync.hasPlacements() && !autoReadAttempted_) {
        autoReadAttempted_ = true;
        readScopeAudio();
    }

    return sync;
}

} // namespace OpenTune::PluginUI
