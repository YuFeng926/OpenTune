#pragma once

#include <juce_graphics/juce_graphics.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include "ThemeTokens.h"
#include "UiAssets.h"
#include "../../Utils/TouchInput.h"

namespace OpenTune {

class AuroraLookAndFeel : public juce::LookAndFeel_V4
{
public:
    AuroraLookAndFeel()
    {
        setDefaultSansSerifTypeface(UiAssets::getHonorSansTypeface());
    }
    
    // Draw Rotary Slider (Neon Ring, Dark Body)
    void drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height,
                          float sliderPosProportional, float rotaryStartAngle,
                          float rotaryEndAngle, juce::Slider& slider) override;

    // Draw Linear Slider (Glowing Track, White Round Thumb)
    void drawLinearSlider(juce::Graphics& g, int x, int y, int width, int height,
                          float sliderPos, float minSliderPos, float maxSliderPos,
                          const juce::Slider::SliderStyle style, juce::Slider& slider) override;

    // Draw Button Background (Glass + Neon Glow)
    void drawButtonBackground(juce::Graphics& g, juce::Button& button,
                              const juce::Colour& backgroundColour,
                              bool shouldDrawButtonAsHighlighted,
                              bool shouldDrawButtonAsDown) override;
    void drawButtonText(juce::Graphics& g, juce::TextButton& button, bool, bool) override;

    // Draw Toggle Button (Neon Checkbox)
    void drawToggleButton(juce::Graphics& g, juce::ToggleButton& button,
                          bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown) override;

    // Draw Text Editor (Glass Field)
    void fillTextEditorBackground(juce::Graphics& g, int width, int height,
                                  juce::TextEditor& textEditor) override;
                                  
    void drawTextEditorOutline(juce::Graphics& g, int width, int height,
                               juce::TextEditor& textEditor) override;

    // Draw ComboBox
    void drawComboBox(juce::Graphics& g, int width, int height, bool isButtonDown,
                      int buttonX, int buttonY, int buttonW, int buttonH,
                      juce::ComboBox& box) override;

    int getDefaultScrollbarWidth() override;

    // Draw ScrollBar
    void drawScrollbar(juce::Graphics& g, juce::ScrollBar& scrollBar,
                       int x, int y, int width, int height,
                       bool isScrollbarVertical,
                       int thumbStartPosition, int thumbSize,
                       bool isMouseOver, bool isMouseDown) override;

    // Draw Popup Menu
    void drawPopupMenuBackground(juce::Graphics& g, int width, int height) override;
    
    void drawPopupMenuItem(juce::Graphics& g, const juce::Rectangle<int>& area,
                           bool isSeparator, bool isActive, bool isHighlighted,
                           bool isTicked, bool hasSubMenu, const juce::String& text,
                           const juce::String& shortcutKeyText,
                           const juce::Drawable* icon, const juce::Colour* textColour) override;

#if JUCE_IOS
    // 手指/笔打开的菜单使用与轨道长按菜单相同的 40px 行高。
    void getIdealPopupMenuItemSize(const juce::String& text, bool isSeparator, int standardMenuItemHeight,
                                   int& idealWidth, int& idealHeight) override
    {
        if (!isSeparator && TouchInput::lastPressKind() != TouchInput::Kind::Pointer)
            standardMenuItemHeight = juce::jmax(standardMenuItemHeight, 40);
        juce::LookAndFeel_V4::getIdealPopupMenuItemSize(text, isSeparator, standardMenuItemHeight, idealWidth, idealHeight);
    }
#endif

    // Mouse Cursor Theme
    juce::MouseCursor getMouseCursorFor(juce::Component& component) override;

    // DocumentWindow title bar
    void drawDocumentWindowTitleBar(juce::DocumentWindow& window, juce::Graphics& g,
                                    int w, int h, int titleSpaceX, int titleSpaceW,
                                    const juce::Image* icon, bool drawTitleTextOnLeft) override;

    // Font Management
    juce::Font getTextButtonFont(juce::TextButton&, int buttonHeight) override;
    juce::Font getLabelFont(juce::Label&) override;
    juce::Font getComboBoxFont(juce::ComboBox&) override;
    juce::Font getPopupMenuFont() override;
    juce::Label* createComboBoxTextBox(juce::ComboBox& box) override;
    void positionComboBoxText(juce::ComboBox& box, juce::Label& label) override;

    /// Install this LookAndFeel as JUCE's process-wide default, providing the
    /// default project theme for standalone DialogWindows and ordinary JUCE
    /// components. The static instance has process-level lifetime.
    static void installAsDefault();

private:
    static AuroraLookAndFeel& getDefaultInstance();
    void drawNeonGlow(juce::Graphics& g, juce::Path& path, juce::Colour color, float intensity);
};

} // namespace OpenTune
