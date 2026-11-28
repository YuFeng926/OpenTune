#pragma once

/**
 * 参数面板组件
 * 
 * 显示和编辑音高校正参数的侧边面板：
 * - Retune Speed（校正速度）
 * - Vibrato Depth/Rate（颤音深度/速率）
 * - Note Split（音符分割阈值）
 * - 工具选择按钮
 */

#include <juce_gui_basics/juce_gui_basics.h>
#include <memory>
#include <functional>
#include "OpenTuneLookAndFeel.h"
#include "UIColors.h"
#include "ToolIds.h"
#include "../../Utils/AccessibleComboBox.h"
#include "../../Utils/AccessibleKnob.h"
#include "TouchTooltipPresenter.h"

namespace OpenTune {

class LargeKnobLookAndFeel : public OpenTuneLookAndFeel
{
public:
    LargeKnobLookAndFeel();

    juce::Font getSliderPopupFont(juce::Slider&) override
    {
        return UIColors::getUIFont(14.0f);
    }

    juce::Font getLabelFont(juce::Label&) override
    {
        return UIColors::getLabelFont(14.0f);
    }
    
    juce::Label* createSliderTextBox(juce::Slider& slider) override
    {
        auto* label = OpenTuneLookAndFeel::createSliderTextBox(slider);
        label->setFont(UIColors::getLabelFont(14.0f));
        // Tab focuses the TextEditor that the Label opens, and it has no name
        // (NVDA: "edit selected 15.00%"). Give it the knob name when it opens.
        juce::Component::SafePointer<juce::Slider> safeSlider(&slider);
        label->onEditorShow = [label, safeSlider] {
            if (auto* editor = label->getCurrentTextEditor())
                editor->setTitle(safeSlider != nullptr ? safeSlider->getTitle() : juce::String());
        };
        return label;
    }

    void drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height,
                          float sliderPosProportional, float rotaryStartAngle,
                          float rotaryEndAngle, juce::Slider& slider) override;
};

class ParameterPanel : public juce::Component,
                       private juce::FocusChangeListener
{
public:
    struct AutoButtonPresentation {
        enum class Mode : uint8_t {
            StandardAuto = 0
        };

        Mode mode{Mode::StandardAuto};
        juce::String tooltip;
    };

    class Listener
    {
    public:
        virtual ~Listener() = default;
        virtual void retuneSpeedChanged(float speed) = 0;
        virtual void vibratoDepthChanged(float value) = 0;
        virtual void vibratoRateChanged(float value) = 0;
        virtual void noteSplitChanged(float value) = 0;
        virtual void toolSelected(int toolId) = 0;
        virtual void autoTuneRequested() {}
        virtual void pitchShiftRequested() {}
    };

    ParameterPanel();
    ~ParameterPanel() override;

    void paint(juce::Graphics& g) override;
    void paintOverChildren(juce::Graphics& g) override;
    void resized() override;

    void addListener(Listener* listener);
    void removeListener(Listener* listener);

    void setActiveTool(int toolId);
    void setExperimentalFeaturesEnabled(bool enabled);

    /** OpenDyne（NotesPrimary）模式：切换工具在上 / Pitch Shift 在底部布局。 */
    void setOpenDyneMode(bool enabled);

    /** Pitch Grid 全局开关回调：切换 No Snap / Chromatic / Key Scale 吸附模式。 */
    std::function<void(PitchGridMode)> onPitchGridModeChanged;

    /** 设置 AUTO 按钮的模式显示（OpenTune 主文本 "AUTO"，OpenDyne 主文本 "SNAP"）。 */
    void setAutoButtonPresentation(const AutoButtonPresentation& presentation);
    
    // Setters for UI state
    void setRetuneSpeed(float speed);
    void setVibratoDepth(float value);
    void setVibratoRate(float value);
    void setPitchShiftIndicator(int semitone, int cents);
    void commitPendingEdits();
    void cancelPendingEdits();

    void applyTheme();
    void refreshLocalizedText();  // 刷新本地化文本

    // Getters
    float getRetuneSpeed() const;
    float getVibratoDepth() const;
    float getVibratoRate() const;

    juce::Component* getToolComponent(ToolId tool);
    juce::Component& getRetuneSpeedControl();
    juce::Component& getVibratoDepthControl();
    juce::Component& getVibratoRateControl();
    juce::Component& getPitchGridControl();
    void revealControl(juce::Component& control);
    int getContentScrollY() const;
    void setContentScrollY(int y);

private:
    class ToolIconButton : public juce::Button
    {
    public:
        ToolIconButton(int toolId, const juce::String& name, const juce::String& tooltip);
        void paintButton(juce::Graphics& g, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown) override;
        void setIcon(const juce::Path& path, bool fill) { iconPath_ = path; fillIcon_ = fill; }
        void setTextIcon(const juce::String& iconText) { textIcon_ = iconText; repaint(); }
        void setSubTextIcon(const juce::String& subText) { subTextIcon_ = subText; repaint(); }

    private:
        int toolId_ = 0;
        juce::Path iconPath_;
        bool fillIcon_ = false;
        juce::String textIcon_;
        juce::String subTextIcon_;

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ToolIconButton)
    };

    class ContentComponent : public juce::Component
    {
    public:
        explicit ContentComponent(ParameterPanel& owner) : owner_(owner) {}

        void paint(juce::Graphics& g) override;

    private:
        ParameterPanel& owner_;

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ContentComponent)
    };

    void setupHeader(juce::Label& label, const juce::String& text);
    void setupLabel(juce::Label& label, const juce::String& text);
    void setupLargeKnob(juce::Slider& slider, double min, double max, double defaultVal, const juce::String& suffix);
    void applyAccessibilityTitles();

    /** 以内容组件本地坐标排布全部控件；返回由实际布局 bottom + 底部内边距得出的内容高度。 */
    int layoutContent(int width);
    
    void onRetuneSpeedChanged();
    void onVibratoDepthChanged();
    void onVibratoRateChanged();
    void onNoteSplitChanged();
    void onToolClicked(int toolId);
    void rebuildAuroraSidebarSurface(juce::Graphics& g, juce::Rectangle<float> bounds);

    juce::ListenerList<Listener> listeners_;

    /** 滚动结构：面板 chrome 固定 → 单个 Viewport → 单个内容组件；
     *  视口滚动位置变化时重绘父面板，使 paintOverChildren 的纵向边缘渐隐跟随滚动。 */
    class FadingViewport : public juce::Viewport
    {
    public:
        explicit FadingViewport(ParameterPanel& owner) : owner_(owner) {}
        void visibleAreaChanged(const juce::Rectangle<int>&) override { owner_.repaint(); }

    private:
        ParameterPanel& owner_;
    };

    // ── 滚动结构：面板 chrome 固定 → 单个 Viewport → 单个内容组件 ──
    FadingViewport viewport_;
    ContentComponent contentComponent_;

    // Tab can land on a control scrolled out of the panel (NVDA reported Pitch snap as
    // "offscreen"): scroll it into view.
    void globalFocusChanged(juce::Component* focusedComponent) override;

    // Pitch Correction Section
    juce::Label pitchCorrectionHeader_;
    juce::Label retuneSpeedLabel_;
    a11y::AccessibleKnob retuneSpeedSlider_;
    
    juce::Label vibratoDepthLabel_;
    a11y::AccessibleKnob vibratoDepthSlider_;
    juce::Label vibratoRateLabel_;
    a11y::AccessibleKnob vibratoRateSlider_;
    juce::Label noteSplitLabel_;
    a11y::AccessibleKnob noteSplitSlider_;

    // Tools Section
    juce::Label toolsHeader_;
    std::unique_ptr<ToolIconButton> autoTuneToolButton_;
    std::unique_ptr<ToolIconButton> selectToolButton_;
    std::unique_ptr<ToolIconButton> drawNoteToolButton_;
    std::unique_ptr<ToolIconButton> lineAnchorToolButton_;
    std::unique_ptr<ToolIconButton> handDrawToolButton_;
    std::unique_ptr<ToolIconButton> eraserToolButton_;
    // ⚡️ vocal-time-stretch §8.4 — Time tool palette button (toolId=5)
    std::unique_ptr<ToolIconButton> timeToolButton_;
    // OpenDyne 工具按钮（toolId=6 Pitch / 7 VolumeEnvelope / 8 Scissors / 9 PitchModulation / 10 PitchDrift）
    std::unique_ptr<ToolIconButton> pitchToolButton_;
    std::unique_ptr<ToolIconButton> pitchModulationToolButton_;
    std::unique_ptr<ToolIconButton> pitchDriftToolButton_;
    std::unique_ptr<ToolIconButton> eqToolButton_;
    std::unique_ptr<ToolIconButton> volumeEnvelopeToolButton_;
    std::unique_ptr<ToolIconButton> scissorsToolButton_;
    AutoButtonPresentation autoButtonPresentation_;
    std::unique_ptr<juce::TextButton> pitchShiftButton_;
    // OpenDyne Pitch Grid 全局开关（No Snap / Chromatic / Key Scale）
    a11y::AccessibleComboBox pitchGridSelector_;
    int pitchShiftSemitone_ = 0;
    int pitchShiftCents_ = 0;

    LargeKnobLookAndFeel largeKnobLookAndFeel_;
    juce::Image auroraSidebarSurface_;
    float auroraSidebarSurfaceScale_ = 0.0f;

    bool experimentalFeaturesEnabled_ = false;
    bool openDyneMode_ = false;

#if JUCE_IOS
    void refreshTouchToolTexts();
    TouchTooltipPresenter toolTouchTips_ { *this, TouchTooltipPresenter::Trigger::longPress };
#endif
    
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ParameterPanel)
};

} // namespace OpenTune
