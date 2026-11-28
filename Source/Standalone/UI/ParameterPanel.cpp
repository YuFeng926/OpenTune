#include "ParameterPanel.h"
#include "ToolbarIcons.h"
#include "UiAssets.h"
#include "../../Utils/PitchControlConfig.h"
#include "../../Utils/LocalizationManager.h"
#include <cmath>
#include <vector>

namespace OpenTune {

namespace {

constexpr float kAuroraSidebarChromeIntensity = 0.42f;
constexpr float kAuroraSidebarCurveBlendStart = 0.26f;
constexpr float kAuroraSidebarCurveBlendEnd = 0.44f;
constexpr float kAuroraSidebarCoreStart = 0.42f;
constexpr float kAuroraSidebarCoreEnd = 0.86f;
constexpr float kAuroraSidebarBottomLiftEnd = 1.0f;
constexpr float kAuroraSidebarCurveOpacity = 0.70f;

float smoothStep(float start, float end, float position)
{
    const auto t = juce::jlimit(0.0f, 1.0f, (position - start) / (end - start));
    return t * t * (3.0f - 2.0f * t);
}

float fixedDitherNoise(int x, int y)
{
    auto phase = 0.06711056f * static_cast<float>(x) + 0.00583715f * static_cast<float>(y);
    phase -= std::floor(phase);
    phase *= 52.9829189f;
    return phase - std::floor(phase) - 0.5f;
}

juce::Image makeAuroraSidebarSurfaceCurve(int width, int height)
{
    const auto curveTop = juce::Colour(0xFF0D2A43);
    const auto curveBottom = juce::Colour(0xFF0A2139);
    const auto bottomLift = juce::Colour(0xFF0B2A46);
    juce::Image surface(juce::Image::ARGB, width, height, true);

    {
        juce::Image::BitmapData pixels(surface, juce::Image::BitmapData::writeOnly);

        for (int y = 0; y < height; ++y)
        {
            const auto position = (static_cast<float>(y) + 0.5f) / static_cast<float>(height);
            const auto curveBlend = smoothStep(kAuroraSidebarCurveBlendStart, kAuroraSidebarCurveBlendEnd, position);
            const auto coreBlend = smoothStep(kAuroraSidebarCoreStart, kAuroraSidebarCoreEnd, position);
            const auto bottomBlend = smoothStep(kAuroraSidebarCoreEnd, kAuroraSidebarBottomLiftEnd, position);
            const auto curveChannel = [coreBlend, bottomBlend](juce::uint8 top,
                                                                juce::uint8 bottom,
                                                                juce::uint8 lift)
            {
                const auto core = static_cast<float>(top) + (static_cast<float>(bottom) - top) * coreBlend;
                return core + (static_cast<float>(lift) - core) * bottomBlend;
            };
            const auto red = curveChannel(curveTop.getRed(), curveBottom.getRed(), bottomLift.getRed());
            const auto green = curveChannel(curveTop.getGreen(), curveBottom.getGreen(), bottomLift.getGreen());
            const auto blue = curveChannel(curveTop.getBlue(), curveBottom.getBlue(), bottomLift.getBlue());
            const auto alpha = static_cast<juce::uint8>(juce::roundToInt(255.0f * kAuroraSidebarCurveOpacity * curveBlend));

            for (int x = 0; x < width; ++x)
            {
                const auto dither = fixedDitherNoise(x, y);
                pixels.setPixelColour(x,
                                      y,
                                      juce::Colour(static_cast<juce::uint8>(juce::jlimit(0, 255, juce::roundToInt(red + dither))),
                                                   static_cast<juce::uint8>(juce::jlimit(0, 255, juce::roundToInt(green + dither))),
                                                   static_cast<juce::uint8>(juce::jlimit(0, 255, juce::roundToInt(blue + dither))),
                                                   alpha));
            }
        }
    }

    return surface;
}

juce::String buildAutoButtonTooltip(const ParameterPanel::AutoButtonPresentation& presentation)
{
    juce::String tooltip = presentation.tooltip;
    if (tooltip.isEmpty()) {
        tooltip = LOC_RAW("AUTO corrects pitch by snapping to nearby scale notes.");
    }

    return tooltip;
}

} // namespace

ParameterPanel::ToolIconButton::ToolIconButton(int toolId, const juce::String& name, const juce::String& tooltip)
    : juce::Button(name), toolId_(toolId)
{
    setTooltip(tooltip);
    setClickingTogglesState(true);
}

void ParameterPanel::ToolIconButton::paintButton(juce::Graphics& g, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown)
{
    auto bounds = getLocalBounds().toFloat().reduced(2.0f);

    const auto themeId = UIColors::currentThemeId();

    if (themeId == ThemeId::Overdose)
    {
        const auto active = getToggleState() || shouldDrawButtonAsDown;
        const auto radius = UIColors::currentThemeStyle().controlRadius;

        // 阴影（增强立体感）
        juce::DropShadow softShadow;
        softShadow.colour = juce::Colour(Overdose::Colors::SoftShadow).withAlpha(active ? 0.25f : 0.18f);
        softShadow.radius = active ? 10 : 8;
        softShadow.offset = { 0, active ? 3 : 2 };
        juce::Path shape;
        shape.addRoundedRectangle(bounds, radius);
        softShadow.drawForPath(g, shape);

        // 主体渐变
        if (active)
        {
            // 激活：粉色玻璃渐变（参考图：饱满的玻璃质感粉色，更强渐变，极饱和）
            juce::ColourGradient fill(juce::Colour(0xFFFFFAFE),  // 顶部极亮粉
                                       bounds.getX(), bounds.getY(),
                                       juce::Colour(0xFFD80050),  // 底部深粉
                                       bounds.getX(), bounds.getBottom(),
                                       false);
            fill.addColour(0.05f, juce::Colour(0xFFFFD0F8));
            fill.addColour(0.35f, juce::Colour(0xFFFFA0E8));
            g.setGradientFill(fill);
            g.fillRoundedRectangle(bounds, radius);

            // 顶部玻璃高光（更强，覆盖上半部分，明显反光）
            auto highlightRect = bounds.reduced(1.0f).withHeight(bounds.getHeight() * 0.65f);
            juce::ColourGradient hl(juce::Colour(0xFFFFFFFF).withAlpha(0.90f),
                                     highlightRect.getX(), highlightRect.getY(),
                                     juce::Colours::transparentWhite,
                                     highlightRect.getX(), highlightRect.getBottom(), false);
            g.setGradientFill(hl);
            g.fillRoundedRectangle(highlightRect, radius - 1.0f);

            // 顶部镜面高光点（增强玻璃感，更大更亮）
            {
                juce::Graphics::ScopedSaveState clip(g);
                juce::Path clipPath;
                clipPath.addRoundedRectangle(bounds, radius);
                g.reduceClipRegion(clipPath);
                auto specular = juce::Rectangle<float>(bounds.getX() + bounds.getWidth() * 0.10f,
                                                       bounds.getY() + bounds.getHeight() * 0.04f,
                                                       bounds.getWidth() * 0.60f,
                                                       bounds.getHeight() * 0.28f);
                juce::ColourGradient spec(
                    juce::Colour(0xFFFFFFFF).withAlpha(0.98f),
                    specular.getTopLeft(),
                    juce::Colours::transparentWhite,
                    specular.getBottomRight(), false);
                g.setGradientFill(spec);
                g.fillEllipse(specular);
            }

            // 边框（深粉，更强）
            g.setColour(juce::Colour(0xFFE01080).withAlpha(0.70f));
            g.drawRoundedRectangle(bounds.reduced(0.5f), radius, 1.0f);
        }
        else
        {
            // 普通：玻璃质感（白→淡紫，更通透）
            juce::ColourGradient bg(juce::Colour(0xFFFFFCFF).withAlpha(0.92f),
                                     bounds.getX(), bounds.getY(),
                                     juce::Colour(0xFFF0E8F8).withAlpha(0.88f),
                                     bounds.getX(), bounds.getBottom(), false);
            g.setGradientFill(bg);
            g.fillRoundedRectangle(bounds, radius);

            // 顶部高光（更强）
            auto highlightRect = bounds.reduced(1.0f).withHeight(bounds.getHeight() * 0.45f);
            juce::ColourGradient hl(juce::Colour(0xFFFFFFFF).withAlpha(0.50f),
                                     highlightRect.getX(), highlightRect.getY(),
                                     juce::Colours::transparentWhite,
                                     highlightRect.getX(), highlightRect.getBottom(), false);
            g.setGradientFill(hl);
            g.fillRoundedRectangle(highlightRect, radius - 1.0f);

            // 边框（淡粉）
            if (shouldDrawButtonAsHighlighted)
            {
                g.setColour(juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.45f));
                g.drawRoundedRectangle(bounds.reduced(0.5f), radius, 1.0f);
            }
            else
            {
                g.setColour(juce::Colour(Overdose::Colors::PanelBorder).withAlpha(0.30f));
                g.drawRoundedRectangle(bounds.reduced(0.5f), radius, 0.8f);
            }
        }
    }
    else if (themeId == ThemeId::Aurora)
    {
        const auto active = getToggleState();
        UIColors::drawAuroraButtonChrome(g,
                                         bounds,
                                         UIColors::currentThemeStyle().controlRadius,
                                         shouldDrawButtonAsHighlighted,
                                         shouldDrawButtonAsDown,
                                         active,
                                         {},
                                         {},
                                         nullptr,
                                         kAuroraSidebarChromeIntensity);
    }
    else
    {
        auto base = getToggleState() ? UIColors::accent : UIColors::buttonNormal;
        getLookAndFeel().drawButtonBackground(g, *this, base, shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);
    }

    const auto active = themeId == ThemeId::Overdose && (getToggleState() || shouldDrawButtonAsDown);
    const bool isOverdose = (themeId == ThemeId::Overdose);

    if (!iconPath_.isEmpty() && textIcon_.isNotEmpty())
    {
        // 图标 + 文本组合模式：上半部分图标，下半部分文本
        auto fullBounds = getLocalBounds().toFloat();
        auto iconArea = fullBounds.removeFromTop(fullBounds.getHeight() * 0.55f).reduced(4.0f);
        auto textArea = fullBounds;

        auto iconColor = active ? juce::Colours::white.withAlpha(0.96f)
                                : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.85f)
                                              : UIColors::textPrimary);
        ToolbarIcons::drawIcon(g, iconPath_, iconArea, iconColor, 2.0f, fillIcon_);

        if (subTextIcon_.isNotEmpty())
        {
            auto mainTextArea = textArea.removeFromTop(textArea.getHeight() * 0.6f);
            g.setColour(active ? juce::Colours::white.withAlpha(0.96f)
                               : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.90f)
                                             : UIColors::textPrimary));
            g.setFont(UIColors::getUIFont(12.0f));
            g.drawText(textIcon_, mainTextArea, juce::Justification::centredBottom);

            g.setColour(UIColors::textSecondary);
            g.setFont(UIColors::getUIFont(9.0f));
            g.drawText(subTextIcon_, textArea, juce::Justification::centredTop);
        }
        else
        {
            g.setColour(active ? juce::Colours::white.withAlpha(0.96f)
                               : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.90f)
                                             : UIColors::textPrimary));
            g.setFont(UIColors::getUIFont(12.0f));
            g.drawText(textIcon_, textArea, juce::Justification::centred);
        }
    }
    else if (textIcon_.isNotEmpty())
    {
        if (subTextIcon_.isNotEmpty())
        {
            auto textArea = getLocalBounds().toFloat();
            const float mainFontSize = 16.0f;
            const float subFontSize = 11.0f;

            auto mainArea = textArea.removeFromTop(textArea.getHeight() * 0.55f);
            g.setColour(active ? juce::Colours::white.withAlpha(0.96f)
                               : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.90f)
                                             : UIColors::textPrimary));
            g.setFont(UIColors::getUIFont(mainFontSize));
            g.drawText(textIcon_, mainArea, juce::Justification::centredBottom);

            g.setColour(UIColors::textSecondary);
            g.setFont(UIColors::getUIFont(subFontSize));
            g.drawText(subTextIcon_, textArea, juce::Justification::centredTop);
        }
        else
        {
            g.setColour(active ? juce::Colours::white.withAlpha(0.96f)
                               : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.90f)
                                             : UIColors::textPrimary));
            g.setFont(UIColors::getUIFont(16.0f));
            g.drawText(textIcon_, getLocalBounds().toFloat(), juce::Justification::centred);
        }
    }
    else if (!iconPath_.isEmpty())
    {
        auto iconArea = getLocalBounds().toFloat().reduced(10.0f);
        auto iconColor = active ? juce::Colours::white.withAlpha(0.96f)
                                : (isOverdose ? juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.85f)
                                              : UIColors::textPrimary);

        // Hover: subtle scale-up (1.08x) and brightness boost
        if (shouldDrawButtonAsHighlighted && !shouldDrawButtonAsDown)
        {
            const float hoverScale = 1.08f;
            iconArea = iconArea.withSizeKeepingCentre(iconArea.getWidth() * hoverScale, iconArea.getHeight() * hoverScale);
            iconColor = active ? iconColor : iconColor.brighter(0.15f);
        }

        ToolbarIcons::drawIcon(g, iconPath_, iconArea, iconColor, 2.0f, fillIcon_);
    }

}

// ============================================================================
// LargeKnobLookAndFeel Implementation
// ============================================================================

LargeKnobLookAndFeel::LargeKnobLookAndFeel()
{
    // Set default colors for text boxes
    setColour(juce::Slider::textBoxTextColourId, UIColors::textPrimary);
    setColour(juce::Slider::textBoxBackgroundColourId, UIColors::backgroundDark);
    setColour(juce::Slider::textBoxOutlineColourId, UIColors::panelBorder);
}

void LargeKnobLookAndFeel::drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height,
                                           float sliderPosProportional, float rotaryStartAngle,
                                           float rotaryEndAngle, juce::Slider& slider)
{
    const auto themeId = UIColors::currentThemeId();
    if (themeId == ThemeId::Overdose)
    {
        auto bounds = juce::Rectangle<float>(static_cast<float>(x),
                                            static_cast<float>(y),
                                            static_cast<float>(width),
                                            static_cast<float>(height)).reduced(2.0f);
        UIColors::drawOverdoseKnob(g,
                                   bounds,
                                   sliderPosProportional,
                                   slider.isMouseOverOrDragging(),
                                   rotaryStartAngle,
                                   rotaryEndAngle,
                                   &slider);
        return;
    }

    if (themeId == ThemeId::Aurora)
    {
        auto bounds = juce::Rectangle<float>(static_cast<float>(x),
                                            static_cast<float>(y),
                                            static_cast<float>(width),
                                            static_cast<float>(height)).reduced(2.0f);
        UIColors::drawAuroraKnob(g,
                                 bounds,
                                 sliderPosProportional,
                                 slider.isMouseOverOrDragging(),
                                 rotaryStartAngle,
                                 rotaryEndAngle,
                                 &slider);
        return;
    }

    if (themeId == ThemeId::BlueBreeze)
    {
        auto bounds = juce::Rectangle<float>(static_cast<float>(x),
                                            static_cast<float>(y),
                                            static_cast<float>(width),
                                            static_cast<float>(height)).reduced(2.0f);
        UIColors::drawBlueBreezePianoKnob(g,
                                          bounds,
                                          sliderPosProportional,
                                          slider.isMouseOverOrDragging(),
                                          rotaryStartAngle,
                                          rotaryEndAngle,
                                          &slider);
        return;
    }

    // Piano Black Minimalist Knob
    auto bounds = juce::Rectangle<float>(static_cast<float>(x), static_cast<float>(y), static_cast<float>(width), static_cast<float>(height)).reduced(2.0f);
    auto radius = juce::jmin(bounds.getWidth(), bounds.getHeight()) * 0.5f;
    auto center = bounds.getCentre();
    auto trackRadius = radius * 0.85f;

    // 1. Shadow for depth
    juce::DropShadow ds;
    ds.radius = 10;
    ds.offset = { 0, 4 };
    ds.colour = UIColors::backgroundDark.withAlpha(0.50f);
    
    juce::Path shadowPath;
    shadowPath.addEllipse(center.x - trackRadius, center.y - trackRadius, trackRadius * 2, trackRadius * 2);
    ds.drawForPath(g, shadowPath);

    // 2. Piano Black Body
    // Main body - deep black
    g.setColour(juce::Colour(0xff0a0a0a)); 
    g.fillEllipse(center.x - trackRadius, center.y - trackRadius, trackRadius * 2, trackRadius * 2);

    // Glossy reflection (top half)
    juce::Path glossPath;
    glossPath.addEllipse(center.x - trackRadius * 0.9f, center.y - trackRadius * 0.9f, trackRadius * 1.8f, trackRadius * 1.0f);
    
    juce::ColourGradient glossGradient(
        juce::Colours::white.withAlpha(0.15f), center.x, center.y - trackRadius,
        juce::Colours::transparentWhite, center.x, center.y, false);
    
    g.setGradientFill(glossGradient);
    g.fillPath(glossPath);

    // Subtle rim highlight (bottom-right)
    g.setColour(juce::Colours::white.withAlpha(0.1f));
    g.drawEllipse(center.x - trackRadius, center.y - trackRadius, trackRadius * 2, trackRadius * 2, 1.0f);

    // 3. Pointer (White Dot)
    float currentAngle = rotaryStartAngle + sliderPosProportional * (rotaryEndAngle - rotaryStartAngle);
    
    // Position dot slightly inside the rim
    float dotDistance = trackRadius * 0.75f; 
    float dotRadius = trackRadius * 0.08f; 
    
    float dotX = center.x + dotDistance * std::sin(currentAngle);
    float dotY = center.y - dotDistance * std::cos(currentAngle);
    
    // Dot shadow/glow
    juce::Path dotPath;
    dotPath.addEllipse(dotX - dotRadius, dotY - dotRadius, dotRadius * 2, dotRadius * 2);
    
    // Dot body
    g.setColour(juce::Colours::white);
    g.fillPath(dotPath);
}

// ============================================================================
// ParameterPanel Implementation
// ============================================================================

ParameterPanel::ParameterPanel()
    : viewport_(*this), contentComponent_(*this)
{
    viewport_.setScrollBarsShown(true, false);
    viewport_.setScrollBarThickness(UIColors::scrollBarThickness);
    addAndMakeVisible(viewport_);
    viewport_.setViewedComponent(&contentComponent_, false);

    // ========== Pitch Correction Section ==========
    setupHeader(pitchCorrectionHeader_, LOC(kPitchCorrection));
    contentComponent_.addAndMakeVisible(pitchCorrectionHeader_);

    setupLabel(retuneSpeedLabel_, LOC(kRetuneSpeed));
    retuneSpeedLabel_.setJustificationType(juce::Justification::centred);
    contentComponent_.addAndMakeVisible(retuneSpeedLabel_);

    setupLargeKnob(retuneSpeedSlider_, 0.0, 100.0, PitchControlConfig::kDefaultRetuneSpeedPercent, "%");
    retuneSpeedSlider_.getProperties().set("minimalKnob", true);
    // Accessibility: key steps (normal, Alt, Page). onCommit waits until the keys stop.
    retuneSpeedSlider_.setKeySteps(1.0, 0.1, 10.0);
    retuneSpeedSlider_.onCommit = [this] { onRetuneSpeedChanged(); };
    contentComponent_.addAndMakeVisible(retuneSpeedSlider_);
    retuneSpeedSlider_.setTooltip(LOC(kTooltipRetuneSpeed));

    setupLabel(vibratoDepthLabel_, LOC(kVibratoDepth));
    vibratoDepthLabel_.setJustificationType(juce::Justification::centred);
    contentComponent_.addAndMakeVisible(vibratoDepthLabel_);

    setupLargeKnob(vibratoDepthSlider_, 0.0, 100.0, PitchControlConfig::kDefaultVibratoDepth, "%");
    vibratoDepthSlider_.getProperties().set("minimalKnob", true);
    vibratoDepthSlider_.setKeySteps(1.0, 0.1, 10.0);
    vibratoDepthSlider_.onCommit = [this] { onVibratoDepthChanged(); };
    contentComponent_.addAndMakeVisible(vibratoDepthSlider_);
    vibratoDepthSlider_.setTooltip(LOC(kTooltipVibratoDepth));

    setupLabel(vibratoRateLabel_, LOC(kVibratoRate));
    vibratoRateLabel_.setJustificationType(juce::Justification::centred);
    contentComponent_.addAndMakeVisible(vibratoRateLabel_);

    setupLargeKnob(vibratoRateSlider_, 3.0, 12.0, PitchControlConfig::kDefaultVibratoRateHz, " Hz");
    vibratoRateSlider_.getProperties().set("minimalKnob", true);
    vibratoRateSlider_.setKeySteps(0.1, 0.01, 1.0);
    vibratoRateSlider_.onCommit = [this] { onVibratoRateChanged(); };
    contentComponent_.addAndMakeVisible(vibratoRateSlider_);
    vibratoRateSlider_.setTooltip(LOC(kTooltipVibratoRate));

    setupLabel(noteSplitLabel_, LOC(kNoteSplit));
    noteSplitLabel_.setJustificationType(juce::Justification::centred);
    contentComponent_.addAndMakeVisible(noteSplitLabel_);

    setupLargeKnob(noteSplitSlider_,
                   PitchControlConfig::kMinNoteSplitCents,
                   PitchControlConfig::kMaxNoteSplitCents,
                   PitchControlConfig::kDefaultNoteSplitCents,
                   " cents");
    noteSplitSlider_.getProperties().set("minimalKnob", true);
    // NoteSplit 触发范围重分割（拓扑重建+undo 事务），代价远高于其他参数旋钮：
    // 拖动期间不逐格提交，释放时才通知一次（滚轮/键盘无拖拽语义，逐次提交，频率低可接受）。
    noteSplitSlider_.setChangeNotificationOnlyOnRelease(true);
    noteSplitSlider_.setKeySteps(5.0, 1.0, 20.0);
    noteSplitSlider_.onCommit = [this] { onNoteSplitChanged(); };
    contentComponent_.addAndMakeVisible(noteSplitSlider_);
    noteSplitSlider_.setTooltip(LOC(kTooltipNoteSplit));

    // ========== Tools Section (Replaces Info Display) ==========
    setupHeader(toolsHeader_, LOC(kTools));
    contentComponent_.addAndMakeVisible(toolsHeader_);

    autoTuneToolButton_ = std::make_unique<ToolIconButton>(0, "Auto", LOC(kTooltipAutoTune));
    autoTuneToolButton_->setClickingTogglesState(false);
    autoTuneToolButton_->setTextIcon("AUTO");
    autoTuneToolButton_->onClick = [this] {
        listeners_.call([](Listener& l) { l.autoTuneRequested(); });
    };
    contentComponent_.addAndMakeVisible(*autoTuneToolButton_);

    selectToolButton_ = std::make_unique<ToolIconButton>(1, "Select", LOC(kTooltipSelect));
    selectToolButton_->setRadioGroupId(1001);
    selectToolButton_->setToggleState(true, juce::dontSendNotification);
    selectToolButton_->setIcon(ToolbarIcons::getSelectIcon(), true);
    selectToolButton_->onClick = [this] { onToolClicked(1); };
    contentComponent_.addAndMakeVisible(*selectToolButton_);

    drawNoteToolButton_ = std::make_unique<ToolIconButton>(2, "DrawNote", LOC(kTooltipDrawNote));
    drawNoteToolButton_->setRadioGroupId(1001);
    drawNoteToolButton_->setIcon(ToolbarIcons::getDrawNoteIcon(), false);
    drawNoteToolButton_->onClick = [this] { onToolClicked(2); };
    contentComponent_.addAndMakeVisible(*drawNoteToolButton_);

    lineAnchorToolButton_ = std::make_unique<ToolIconButton>(3, "LineAnchor", LOC(kTooltipLineAnchor));
    lineAnchorToolButton_->setRadioGroupId(1001);
    lineAnchorToolButton_->setIcon(ToolbarIcons::getLineAnchorIcon(), false);
    lineAnchorToolButton_->onClick = [this] { onToolClicked(3); };
    contentComponent_.addAndMakeVisible(*lineAnchorToolButton_);

    handDrawToolButton_ = std::make_unique<ToolIconButton>(4, "HandDraw", LOC(kTooltipHandDraw));
    handDrawToolButton_->setRadioGroupId(1001);
    handDrawToolButton_->setIcon(ToolbarIcons::getHandDrawIcon(), false);
    handDrawToolButton_->onClick = [this] { onToolClicked(4); };
    contentComponent_.addAndMakeVisible(*handDrawToolButton_);

    eraserToolButton_ = std::make_unique<ToolIconButton>(12, "Eraser", LOC(kTooltipEraser));
    eraserToolButton_->setRadioGroupId(1001);
    eraserToolButton_->setIcon(ToolbarIcons::getEraseIcon(), false);
    eraserToolButton_->onClick = [this] { onToolClicked(12); };
    contentComponent_.addAndMakeVisible(*eraserToolButton_);

    // Pitch Shift action button
    pitchShiftButton_ = std::make_unique<juce::TextButton>(LOC(kPitchShift) + "...");
    // No tooltip: it repeated the button text, and NVDA read "Pitch Shift..., Pitch Shift".
    pitchShiftButton_->getProperties().set(UIColors::auroraChromeIntensityProperty,
                                           kAuroraSidebarChromeIntensity);
    pitchShiftButton_->onClick = [this] {
        listeners_.call(&Listener::pitchShiftRequested);
    };
    contentComponent_.addAndMakeVisible(*pitchShiftButton_);

    // ⚡️ vocal-time-stretch §8.4 — Time tool palette button.
    // toolId=5 matches ToolId::TimeTool; tooltip uses 'T' shortcut to align
    // with PianoRollToolHandler::keyPressed binding.
    timeToolButton_ = std::make_unique<ToolIconButton>(5, "TimeTool", LOC(kTooltipTimeTool) + "\nT");
    timeToolButton_->setRadioGroupId(1001);
    timeToolButton_->setIcon(ToolbarIcons::getTimeToolIcon(), false);
    timeToolButton_->onClick = [this] { onToolClicked(5); };
    // Time 两种模式均仅在 experimental 开启时可见
    contentComponent_.addChildComponent(*timeToolButton_);

    // ── OpenDyne 工具按钮（OpenDyne 专属，OpenTune 初态隐藏） ──
    pitchToolButton_ = std::make_unique<ToolIconButton>(6, "Pitch", LOC(kToolODPitch));
    pitchToolButton_->setRadioGroupId(1001);
    pitchToolButton_->setIcon(ToolbarIcons::getPitchToolIcon(), false);
    pitchToolButton_->onClick = [this] { onToolClicked(6); };
    contentComponent_.addChildComponent(*pitchToolButton_);

    volumeEnvelopeToolButton_ = std::make_unique<ToolIconButton>(7, "VolumeEnvelope", LOC(kToolODVolumeEnvelope));
    volumeEnvelopeToolButton_->setRadioGroupId(1001);
    volumeEnvelopeToolButton_->setIcon(ToolbarIcons::getVolumeEnvelopeToolIcon(), false);
    volumeEnvelopeToolButton_->onClick = [this] { onToolClicked(7); };
    contentComponent_.addChildComponent(*volumeEnvelopeToolButton_);

    scissorsToolButton_ = std::make_unique<ToolIconButton>(8, "Scissors", LOC(kToolODScissors));
    scissorsToolButton_->setRadioGroupId(1001);
    scissorsToolButton_->setIcon(ToolbarIcons::getScissorsToolIcon(), false);
    scissorsToolButton_->onClick = [this] { onToolClicked(8); };
    contentComponent_.addChildComponent(*scissorsToolButton_);

    pitchModulationToolButton_ = std::make_unique<ToolIconButton>(9, "PitchModulation", LOC(kToolODPitchModulation));
    pitchModulationToolButton_->setRadioGroupId(1001);
    pitchModulationToolButton_->setIcon(ToolbarIcons::getPitchModulationToolIcon(), false);
    pitchModulationToolButton_->onClick = [this] { onToolClicked(9); };
    contentComponent_.addChildComponent(*pitchModulationToolButton_);

    pitchDriftToolButton_ = std::make_unique<ToolIconButton>(10, "PitchDrift", LOC(kToolODPitchDrift));
    pitchDriftToolButton_->setRadioGroupId(1001);
    pitchDriftToolButton_->setIcon(ToolbarIcons::getPitchDriftToolIcon(), false);
    pitchDriftToolButton_->onClick = [this] { onToolClicked(10); };
    contentComponent_.addChildComponent(*pitchDriftToolButton_);

    // EQ tool button (visible in both OpenTune and OpenDyne modes)
    eqToolButton_ = std::make_unique<ToolIconButton>(11, "EQ", LOC_RAW("EQ frequency equalizer"));
    eqToolButton_->setRadioGroupId(1001);
    eqToolButton_->setIcon(ToolbarIcons::getEqIcon(), false);
    eqToolButton_->setTextIcon("EQ");
    eqToolButton_->onClick = [this] { onToolClicked(11); };
    contentComponent_.addAndMakeVisible(*eqToolButton_);

    // ── Pitch Grid 模式选择器（OpenDyne 专属，初态隐藏） ──
    pitchGridSelector_.addItem(LOC(kNoSnap), 1);
    pitchGridSelector_.addItem(LOC(kChromatic), 2);
    pitchGridSelector_.addItem(LOC(kKeyScale), 3);
    pitchGridSelector_.setSelectedId(3, juce::dontSendNotification);  // 默认 Key Scale
    pitchGridSelector_.onChange = [this] {
        if (onPitchGridModeChanged) {
            int id = pitchGridSelector_.getSelectedId();
            onPitchGridModeChanged(static_cast<PitchGridMode>(id - 1));
        }
    };
    pitchGridSelector_.setColour(juce::ComboBox::backgroundColourId, UIColors::backgroundLight);
    pitchGridSelector_.setColour(juce::ComboBox::textColourId, UIColors::textPrimary);
    pitchGridSelector_.setColour(juce::ComboBox::outlineColourId, UIColors::panelBorder);
    pitchGridSelector_.getProperties().set("noArrow", true);
    pitchGridSelector_.getProperties().set("fontHeight", UIColors::navFontHeight);
    pitchGridSelector_.setJustificationType(juce::Justification::centred);
    // 滚轮调参：ComboBox 在 JUCE 中默认关闭，此处显式开启；鼠标在控件上时事件被其消费，Viewport 不滚
    pitchGridSelector_.setScrollWheelEnabled(true);
    contentComponent_.addChildComponent(pitchGridSelector_);

    // Accessibility: the viewport itself took Tab focus and NVDA read it
    // as "unknown". Controls inside it remain reachable with Tab.
    viewport_.setWantsKeyboardFocus(false);
    // Scroll bars are mouse-only and NVDA read them as "scroll bar 0".
    viewport_.getVerticalScrollBar().setAccessible(false);
    viewport_.getHorizontalScrollBar().setAccessible(false);
    // Knob captions and section headers: JUCE exposes a label's text both as name and as
    // value, so NVDA read them twice. The knobs now carry the names themselves.
    for (auto* caption : { &pitchCorrectionHeader_, &retuneSpeedLabel_, &vibratoDepthLabel_,
                           &vibratoRateLabel_, &noteSplitLabel_, &toolsHeader_ })
        caption->setAccessible(false);
    applyAccessibilityTitles();
    juce::Desktop::getInstance().addFocusChangeListener(this);
}

// Screen reader names: knob captions are separate Labels, so the value boxes
// and tool buttons (internal names like PitchModulation) were read without a proper name.
void ParameterPanel::applyAccessibilityTitles()
{
    // The value editor picks up the knob name too (see LargeKnobLookAndFeel::createSliderTextBox).
    retuneSpeedSlider_.setTitle(LOC(kRetuneSpeed));
    vibratoDepthSlider_.setTitle(LOC(kVibratoDepth));
    vibratoRateSlider_.setTitle(LOC(kVibratoRate));
    noteSplitSlider_.setTitle(LOC(kNoteSplit));

    const auto titleButton = [](const std::unique_ptr<ToolIconButton>& button, const juce::String& title) {
        if (button != nullptr)
            button->setTitle(title);
    };
    titleButton(selectToolButton_, LOC(kToolODSelect));
    titleButton(drawNoteToolButton_, LOC(kTooltipDrawNote));
    titleButton(lineAnchorToolButton_, LOC(kTooltipLineAnchor));
    titleButton(handDrawToolButton_, LOC(kTooltipHandDraw));
    titleButton(eraserToolButton_, LOC(kEraser));
    titleButton(timeToolButton_, LOC_RAW("Time tool"));
    titleButton(pitchToolButton_, LOC(kToolODPitch));
    titleButton(pitchModulationToolButton_, LOC(kToolODPitchModulation));
    titleButton(pitchDriftToolButton_, LOC(kToolODPitchDrift));
    titleButton(volumeEnvelopeToolButton_, LOC(kToolODVolumeEnvelope));
    titleButton(scissorsToolButton_, LOC(kToolODScissors));

    pitchGridSelector_.setTitle(LOC_RAW("Pitch snap"));
#if JUCE_IOS
    refreshTouchToolTexts();
#endif
}

ParameterPanel::~ParameterPanel()
{
    juce::Desktop::getInstance().removeFocusChangeListener(this);
    retuneSpeedSlider_.setLookAndFeel(nullptr);
    vibratoDepthSlider_.setLookAndFeel(nullptr);
    vibratoRateSlider_.setLookAndFeel(nullptr);
    noteSplitSlider_.setLookAndFeel(nullptr);
}

void ParameterPanel::rebuildAuroraSidebarSurface(juce::Graphics& g, juce::Rectangle<float> bounds)
{
    const auto scale = UiAssets::getEffectiveScaleFactor(g);
    const auto width = static_cast<int>(std::ceil(bounds.getWidth() * scale));
    const auto height = static_cast<int>(std::ceil(bounds.getHeight() * scale));

    if (auroraSidebarSurface_.getWidth() == width
        && auroraSidebarSurface_.getHeight() == height
        && juce::approximatelyEqual(auroraSidebarSurfaceScale_, scale))
        return;

    // 位图物理像素 = ceil(逻辑尺寸 × 有效倍率)；显示时映射回逻辑 bounds
    auroraSidebarSurface_ = makeAuroraSidebarSurfaceCurve(width, height);
    auroraSidebarSurfaceScale_ = scale;
}

void ParameterPanel::paint(juce::Graphics& g)
{
    const auto& style = UIColors::currentThemeStyle();
    const auto themeId = UIColors::currentThemeId();
    // 阴影边距：背景在 reduced(12) 区域内绘制，阴影在边距内渲染
    const float shadowMargin = 12.0f;
    auto bounds = getLocalBounds().toFloat().reduced(shadowMargin);

    // Background Shadow (if needed, though MainControlPanel usually handles the main shadow)
    UIColors::drawShadow(g, bounds);

    if (themeId == ThemeId::Overdose)
    {
        // 面板 chrome 固定；Overdose 标题装饰由内容组件随内容滚动绘制
        UIColors::fillOverdosePanelBackground(g, bounds, style.panelRadius);
        return;
    }

    if (themeId == ThemeId::Aurora)
    {
        UIColors::fillAuroraSidebarShell(g, bounds, style.panelRadius);
        rebuildAuroraSidebarSurface(g, bounds);
        {
            juce::Graphics::ScopedSaveState clipState(g);
            juce::Path panelShape;
            panelShape.addRoundedRectangle(bounds, style.panelRadius);
            g.reduceClipRegion(panelShape);
            g.setImageResamplingQuality(juce::Graphics::highResamplingQuality);
            g.drawImage(auroraSidebarSurface_, bounds, juce::RectanglePlacement::stretchToFit, false);
        }
        UIColors::drawAuroraSidebarShellFrame(g, bounds, style.panelRadius);
        return;
    }

    // Create rounded path for background and clipping
    juce::Path backgroundPath;
    backgroundPath.addRoundedRectangle(bounds, style.panelRadius);
    g.reduceClipRegion(backgroundPath);
    
    // Fill Background
    UIColors::fillPanelBackground(g, bounds, style.panelRadius);
    
    // Draw Frame
    UIColors::drawPanelFrame(g, bounds, style.panelRadius);
}

void ParameterPanel::paintOverChildren(juce::Graphics& g)
{
    // 纵向滚动视口边缘轻微上下渐隐（插件 / standalone 共用同一面板）。
    // - 绘制在滚动内容之上：仅当对应方向仍有可滚动内容时显示；
    // - 渐变基色取当前主题面板/视口背景，宽度避开竖向滚动条；
    // - 深度复用 layoutContent() 的 innerPadding=8 首尾留白，
    //   滚动到两端时首尾控件不会被渐隐覆盖；
    // - 滚动中由 FadingViewport::visibleAreaChanged 触发 repaint 跟随。
    const auto viewportBounds = viewport_.getBounds().toFloat();
    if (viewportBounds.isEmpty())
        return;

    const auto& viewed = viewport_.getViewedComponent();
    if (viewed == nullptr)
        return;
    const int contentHeight = viewed->getHeight();
    const int viewHeight = viewport_.getHeight();
    if (contentHeight <= viewHeight)
        return;

    const int scrollY = viewport_.getViewPositionY();
    const int maxScrollY = contentHeight - viewHeight;
    const bool canScrollUp = scrollY > 0;
    const bool canScrollDown = scrollY < maxScrollY;
    if (!canScrollUp && !canScrollDown)
        return;

    // 深度 = layoutContent() 使用的 innerPadding（首尾留白）
    const float fadeDepth = 8.0f;
    const float fadeWidth = static_cast<float>(viewport_.getMaximumVisibleWidth());

    // 与各主题面板/视口背景协调：BlueBreeze/Overdose 及默认主题用 panel 背景，
    // Aurora 主题 shell 背景较深，取其底部深色。
    const auto fadeColour = UIColors::currentThemeId() == ThemeId::Aurora
        ? UIColors::auroraSidebarShellBottom
        : UIColors::backgroundDark;

    const auto topRect = juce::Rectangle<float>(viewportBounds.getX(), viewportBounds.getY(), fadeWidth, fadeDepth);
    const auto bottomRect = juce::Rectangle<float>(viewportBounds.getX(),
                                                   viewportBounds.getBottom() - fadeDepth,
                                                   fadeWidth,
                                                   fadeDepth);

    if (canScrollUp)
    {
        juce::ColourGradient fade(fadeColour.withAlpha(0.9f),
                                  topRect.getCentreX(), topRect.getY(),
                                  fadeColour.withAlpha(0.0f),
                                  topRect.getCentreX(), topRect.getBottom(), false);
        g.setGradientFill(fade);
        g.fillRect(topRect);
    }

    if (canScrollDown)
    {
        juce::ColourGradient fade(fadeColour.withAlpha(0.0f),
                                  bottomRect.getCentreX(), bottomRect.getY(),
                                  fadeColour.withAlpha(0.9f),
                                  bottomRect.getCentreX(), bottomRect.getBottom(), false);
        g.setGradientFill(fade);
        g.fillRect(bottomRect);
    }
}

void ParameterPanel::ContentComponent::paint(juce::Graphics& g)
{
    if (UIColors::currentThemeId() != ThemeId::Overdose)
        return;

    const auto drawSectionHeader = [&](const juce::Label& header)
    {
        if (!header.isVisible())
            return;

        auto headerBounds = header.getBounds().toFloat();
        if (headerBounds.isEmpty())
            return;

        // 粉色半透明下划线，比之前更明显
        const float lineY = headerBounds.getBottom() - 1.5f;
        g.setColour(juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.32f));
        g.drawLine(headerBounds.getX() + 6.0f, lineY,
                   headerBounds.getRight() - 6.0f, lineY, 1.0f);

        // 标题文字柔光底层（label 自身 paint 在上层）
        g.setColour(juce::Colour(Overdose::Colors::PrimaryPink).withAlpha(0.08f));
        g.drawText(header.getText(), headerBounds.translated(0.0f, -0.5f),
                   juce::Justification::centred);
    };

    drawSectionHeader(owner_.pitchCorrectionHeader_);
    drawSectionHeader(owner_.toolsHeader_);
}

void ParameterPanel::resized()
{
    auroraSidebarSurface_ = juce::Image();

    // 面板 chrome 固定：阴影边距内是唯一 Viewport
    const int shadowMargin = 12;
    viewport_.setBounds(getLocalBounds().reduced(shadowMargin));

    const int viewportWidth = viewport_.getWidth();
    const int viewportHeight = viewport_.getHeight();

    // 宽度先取 Viewport 全宽；内容高度完全由实际布局 bottom + 底部内边距产生
    int contentWidth = viewportWidth;
    int contentHeight = layoutContent(contentWidth);

    // 内容溢出时纵向滚动条按需出现，可用宽度相应缩窄后重排
    if (contentHeight > viewportHeight)
    {
        contentWidth = viewportWidth - UIColors::scrollBarThickness;
        contentHeight = layoutContent(contentWidth);
    }

    contentComponent_.setSize(contentWidth, contentHeight);
}

int ParameterPanel::layoutContent(int width)
{
    const auto themeId = UIColors::currentThemeId();
    const bool isBlueBreeze = (themeId == ThemeId::BlueBreeze || themeId == ThemeId::Overdose);

    // 旋钮尺寸：BlueBreeze 主题使用更大尺寸 (115px)，其他主题使用 92px
    const int knobSize = isBlueBreeze ? 115 : 92;

    // 内容组件本地坐标：左右各 8px 内边距（阴影边距已由 Viewport bounds 承担）
    const int innerPadding = 8;
    const int contentLeft = innerPadding;
    const int contentWidth = width - innerPadding * 2;
    const int contentCentre = contentLeft + contentWidth / 2;
    const int colWidth = contentWidth / 2;

    const int headerHeight = 24;
    const int labelHeight = 20;
    const int spacing = 12;
    const int toolButtonSize = 60;
    const int toolButtonGap = 10;
    const int toolButtonHorizontalGap = 12;
    const int toolHeaderGap = 8;
    const int pitchShiftButtonHeight = 28;
    const int rowHeight = labelHeight + knobSize + 8;

    // ══════════════════════════════════════════════════════════════════
    // 绝对坐标 y 游标排布 —— 不消费矩形、不 clamp 尺寸
    // 控件 setBounds 永远给完整尺寸，高度不足时由 Viewport 滚动显示
    // ══════════════════════════════════════════════════════════════════
    int y = innerPadding;

    // ── Pitch Correction 标题 ──
    pitchCorrectionHeader_.setBounds(contentLeft, y, contentWidth, headerHeight);
    y += headerHeight + spacing;

    // ── Row 1: Retune Speed | Vibrato Depth ──
    retuneSpeedLabel_.setBounds(contentLeft, y, colWidth, labelHeight);
    retuneSpeedSlider_.setBounds(contentLeft + 4, y + labelHeight, colWidth - 8, rowHeight - labelHeight);

    vibratoDepthLabel_.setBounds(contentLeft + colWidth, y, contentWidth - colWidth, labelHeight);
    vibratoDepthSlider_.setBounds(contentLeft + colWidth + 4, y + labelHeight, contentWidth - colWidth - 8, rowHeight - labelHeight);

    y += rowHeight + spacing;

    // ── Row 2: Vibrato Rate | Note Split ──
    vibratoRateLabel_.setBounds(contentLeft, y, colWidth, labelHeight);
    vibratoRateSlider_.setBounds(contentLeft + 4, y + labelHeight, colWidth - 8, rowHeight - labelHeight);

    noteSplitLabel_.setBounds(contentLeft + colWidth, y, contentWidth - colWidth, labelHeight);
    noteSplitSlider_.setBounds(contentLeft + colWidth + 4, y + labelHeight, contentWidth - colWidth - 8, rowHeight - labelHeight);

    y += rowHeight + spacing;

    // ── Pitch Shift 按钮 ──
    pitchShiftButton_->setBounds(contentLeft + 4, y, contentWidth - 8, pitchShiftButtonHeight);
    y += pitchShiftButtonHeight + spacing;

    // ── 工具区标题 ──
    toolsHeader_.setBounds(contentLeft, y, contentWidth, headerHeight);
    y += headerHeight + toolHeaderGap;

    // ── 工具按钮网格：2 列居中 ──
    const int totalGridWidth = 2 * toolButtonSize + toolButtonHorizontalGap;
    const int gridStartX = contentCentre - totalGridWidth / 2;

    if (openDyneMode_)
    {
        // OpenDyne：Time 仅在 experimental 开启时加入布局
        // Melodyne 纵向顺序：Select(F1)、Pitch(F2)、Modulation(F2×2)、Drift(F2×3)、
        // VolumeEnvelope(F4)、Time(T)、Scissors(F6)，AUTO 瞬时命令收尾，EQ 收尾
        std::vector<juce::Component*> buttons = {
            selectToolButton_.get(),
            pitchToolButton_.get(),
            pitchModulationToolButton_.get(),
            pitchDriftToolButton_.get(),
            volumeEnvelopeToolButton_.get(),
        };
        if (experimentalFeaturesEnabled_)
            buttons.push_back(timeToolButton_.get());
        buttons.push_back(scissorsToolButton_.get());
        buttons.push_back(handDrawToolButton_.get());
        buttons.push_back(eraserToolButton_.get());
        buttons.push_back(autoTuneToolButton_.get());
        buttons.push_back(eqToolButton_.get());

        for (int i = 0; i < static_cast<int>(buttons.size()); ++i)
        {
            const int row = i / 2;
            const int col = i % 2;
            const int bx = gridStartX + col * (toolButtonSize + toolButtonHorizontalGap);
            const int by = y + row * (toolButtonSize + toolButtonGap);
            buttons[static_cast<size_t>(i)]->setBounds(bx, by, toolButtonSize, toolButtonSize);
        }

        // Pitch Grid 选择器：网格最后一行下方 14px，是 OpenDyne 布局的最后一个控件
        const int gridRows = (static_cast<int>(buttons.size()) + 1) / 2;
        const int gridBottom = y + gridRows * toolButtonSize + (gridRows - 1) * toolButtonGap;
        pitchGridSelector_.setBounds(contentLeft + 5, gridBottom + 14, contentWidth - 10, 22);

        return pitchGridSelector_.getBounds().getBottom() + innerPadding;
    }
    else
    {
        // OpenTune：Time 仅在 experimental 开启时加入布局
        std::vector<juce::Component*> buttons;
        if (selectToolButton_) buttons.push_back(selectToolButton_.get());
        if (drawNoteToolButton_) buttons.push_back(drawNoteToolButton_.get());
        if (lineAnchorToolButton_) buttons.push_back(lineAnchorToolButton_.get());
        if (handDrawToolButton_) buttons.push_back(handDrawToolButton_.get());
        if (eraserToolButton_) buttons.push_back(eraserToolButton_.get());
        if (experimentalFeaturesEnabled_ && timeToolButton_) buttons.push_back(timeToolButton_.get());
        if (autoTuneToolButton_) buttons.push_back(autoTuneToolButton_.get());
        if (eqToolButton_) buttons.push_back(eqToolButton_.get());

        for (int i = 0; i < static_cast<int>(buttons.size()); ++i)
        {
            const int row = i / 2;
            const int col = i % 2;
            const int bx = gridStartX + col * (toolButtonSize + toolButtonHorizontalGap);
            const int by = y + row * (toolButtonSize + toolButtonGap);
            buttons[i]->setBounds(bx, by, toolButtonSize, toolButtonSize);
        }

        const int gridRows = (static_cast<int>(buttons.size()) + 1) / 2;
        const int gridBottom = y + gridRows * toolButtonSize + (gridRows - 1) * toolButtonGap;
        return gridBottom + innerPadding;
    }
}

void ParameterPanel::applyTheme()
{
    auroraSidebarSurface_ = juce::Image();
    pitchCorrectionHeader_.setColour(juce::Label::textColourId, UIColors::textPrimary);
    toolsHeader_.setColour(juce::Label::textColourId, UIColors::textPrimary);

    retuneSpeedLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);
    vibratoDepthLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);
    vibratoRateLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);
    noteSplitLabel_.setColour(juce::Label::textColourId, UIColors::textSecondary);

    largeKnobLookAndFeel_.setColour(juce::Slider::textBoxTextColourId, UIColors::textPrimary);
    largeKnobLookAndFeel_.setColour(juce::Slider::textBoxBackgroundColourId, UIColors::backgroundDark);
    largeKnobLookAndFeel_.setColour(juce::Slider::textBoxOutlineColourId, UIColors::panelBorder);

    if (pitchShiftButton_) {
        pitchShiftButton_->setColour(juce::TextButton::buttonColourId, UIColors::backgroundMedium);
        pitchShiftButton_->setColour(juce::TextButton::textColourOffId, UIColors::textPrimary);
    }

    pitchGridSelector_.setColour(juce::ComboBox::backgroundColourId, UIColors::backgroundLight);
    pitchGridSelector_.setColour(juce::ComboBox::textColourId, UIColors::textPrimary);
    pitchGridSelector_.setColour(juce::ComboBox::outlineColourId, UIColors::panelBorder);

    resized();
    repaint();
}

void ParameterPanel::refreshLocalizedText()
{
    applyAccessibilityTitles();

    // 更新 Pitch Correction 部分
    pitchCorrectionHeader_.setText(LOC(kPitchCorrection), juce::dontSendNotification);
    retuneSpeedLabel_.setText(LOC(kRetuneSpeed), juce::dontSendNotification);
    vibratoDepthLabel_.setText(LOC(kVibratoDepth), juce::dontSendNotification);
    vibratoRateLabel_.setText(LOC(kVibratoRate), juce::dontSendNotification);
    noteSplitLabel_.setText(LOC(kNoteSplit), juce::dontSendNotification);
    
    // 更新 Tools 部分
    toolsHeader_.setText(LOC(kTools), juce::dontSendNotification);
    if (pitchShiftButton_) {
        setPitchShiftIndicator(pitchShiftSemitone_, pitchShiftCents_);
    }
    pitchGridSelector_.changeItemText(1, LOC(kNoSnap));
    pitchGridSelector_.changeItemText(2, LOC(kChromatic));
    pitchGridSelector_.changeItemText(3, LOC(kKeyScale));
    
    // 更新工具按钮 tooltip
    setAutoButtonPresentation(autoButtonPresentation_);
    if (selectToolButton_)
        selectToolButton_->setTooltip(LOC(kTooltipSelect));
    if (drawNoteToolButton_)
        drawNoteToolButton_->setTooltip(LOC(kTooltipDrawNote));
    if (lineAnchorToolButton_)
        lineAnchorToolButton_->setTooltip(LOC(kTooltipLineAnchor));
    if (handDrawToolButton_)
        handDrawToolButton_->setTooltip(LOC(kTooltipHandDraw));
    if (eraserToolButton_)
        eraserToolButton_->setTooltip(LOC(kTooltipEraser));
    if (timeToolButton_)
        timeToolButton_->setTooltip(LOC(kTooltipTimeTool));
    if (pitchToolButton_)
        pitchToolButton_->setTooltip(LOC(kToolODPitch));
    if (volumeEnvelopeToolButton_)
        volumeEnvelopeToolButton_->setTooltip(LOC(kToolODVolumeEnvelope));
    if (scissorsToolButton_)
        scissorsToolButton_->setTooltip(LOC(kToolODScissors));
    if (pitchModulationToolButton_)
        pitchModulationToolButton_->setTooltip(LOC(kToolODPitchModulation));
    if (pitchDriftToolButton_)
        pitchDriftToolButton_->setTooltip(LOC(kToolODPitchDrift));

#if JUCE_IOS
    refreshTouchToolTexts();
#endif
    repaint();
}

#if JUCE_IOS
void ParameterPanel::refreshTouchToolTexts()
{
    const auto setText = [](ToolIconButton* button, const juce::String& name, const char* usage) {
        if (button != nullptr)
            button->getProperties().set(TouchTooltipPresenter::kTouchTextProperty,
                                        usage != nullptr ? name + "\n" + LOC_RAW(usage) : name);
    };

    if (openDyneMode_)
        setText(selectToolButton_.get(), LOC(kTooltipSelect),
                "Tap a note to select it. Drag empty space to scroll.");
    else
        setText(selectToolButton_.get(), LOC(kTooltipSelect),
                "Tap a note to select it, drag a note to correct its pitch. Drag empty space to scroll.\n"
                "After editing notes, switch back to this cursor tool so you can scroll and edit normally.");

    setText(drawNoteToolButton_.get(), LOC(kTooltipDrawNote), "Drag sideways to draw a new note.");
    setText(lineAnchorToolButton_.get(), LOC(kTooltipLineAnchor),
            "Tap to place anchors; the pitch follows straight lines between them.");
    setText(handDrawToolButton_.get(), LOC(kTooltipHandDraw), "Drag to draw the pitch curve freehand.");
    setText(eraserToolButton_.get(), LOC(kEraser), "Drag over notes or pitch to erase them.");
    setText(timeToolButton_.get(), LOC(kTooltipTimeTool), nullptr);
    setText(pitchToolButton_.get(), LOC(kToolODPitch), "Drag a note up or down to change its pitch.");
    setText(pitchModulationToolButton_.get(), LOC(kToolODPitchModulation),
            "Drag a note up or down to scale its vibrato.");
    setText(pitchDriftToolButton_.get(), LOC(kToolODPitchDrift),
            "Drag a note up or down to scale its slow pitch drift.");
    setText(volumeEnvelopeToolButton_.get(), LOC(kToolODVolumeEnvelope),
            "Drag a note up or down to change its volume.");
    setText(scissorsToolButton_.get(), LOC(kToolODScissors), "Tap inside a note to split it there.");
}
#endif

void ParameterPanel::setPitchShiftIndicator(int semitone, int cents)
{
    pitchShiftSemitone_ = semitone;
    pitchShiftCents_ = cents;
    if (pitchShiftButton_ == nullptr) return;
    if (semitone == 0 && cents == 0) {
        pitchShiftButton_->setButtonText(LOC(kPitchShift) + "...");
    } else {
        juce::String text = LOC(kPitchShift) + ": ";
        if (semitone != 0) text += juce::String(semitone > 0 ? "+" : "") + juce::String(semitone) + "st";
        if (cents != 0) {
            if (semitone != 0) text += " ";
            text += juce::String(cents > 0 ? "+" : "") + juce::String(cents) + "c";
        }
        pitchShiftButton_->setButtonText(text);
    }
}

void ParameterPanel::setupHeader(juce::Label& label, const juce::String& text)
{
    label.setText(text, juce::dontSendNotification);
    label.setFont(UIColors::getHeaderFont(14.0f)); // Bold header font
    label.setColour(juce::Label::textColourId, UIColors::textPrimary);
    label.setJustificationType(juce::Justification::centred);
}

void ParameterPanel::setupLabel(juce::Label& label, const juce::String& text)
{
    label.setText(text, juce::dontSendNotification);
    label.setFont(UIColors::getUIFont(12.0f));
    label.setColour(juce::Label::textColourId, UIColors::textSecondary);
}

void ParameterPanel::setupLargeKnob(juce::Slider& slider, double min, double max, double defaultVal, const juce::String& suffix)
{
    slider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
    // 文本框略加宽加高，减少“薄片感”
    slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 84, 28);
    slider.setRange(min, max, 0.01);
    slider.setValue(defaultVal);
    slider.setRotaryParameters(juce::degreesToRadians(210.0f), juce::degreesToRadians(510.0f), true);
    slider.setDoubleClickReturnValue(true, defaultVal);
    slider.setTextValueSuffix(suffix);
    slider.setLookAndFeel(&largeKnobLookAndFeel_);
}

void ParameterPanel::addListener(Listener* listener)
{
    listeners_.add(listener);
}

void ParameterPanel::removeListener(Listener* listener)
{
    listeners_.remove(listener);
}

void ParameterPanel::setActiveTool(int toolId)
{
    if (selectToolButton_) selectToolButton_->setToggleState(toolId == 1, juce::dontSendNotification);
    if (drawNoteToolButton_) drawNoteToolButton_->setToggleState(toolId == 2, juce::dontSendNotification);
    if (lineAnchorToolButton_) lineAnchorToolButton_->setToggleState(toolId == 3, juce::dontSendNotification);
    if (handDrawToolButton_) handDrawToolButton_->setToggleState(toolId == 4, juce::dontSendNotification);
    if (eraserToolButton_) eraserToolButton_->setToggleState(toolId == 12, juce::dontSendNotification);
    if (timeToolButton_) timeToolButton_->setToggleState(toolId == 5 && experimentalFeaturesEnabled_, juce::dontSendNotification);
    // OpenDyne 工具
    if (pitchToolButton_) pitchToolButton_->setToggleState(toolId == 6, juce::dontSendNotification);
    if (volumeEnvelopeToolButton_) volumeEnvelopeToolButton_->setToggleState(toolId == 7, juce::dontSendNotification);
    if (scissorsToolButton_) scissorsToolButton_->setToggleState(toolId == 8, juce::dontSendNotification);
    if (pitchModulationToolButton_) pitchModulationToolButton_->setToggleState(toolId == 9, juce::dontSendNotification);
    if (pitchDriftToolButton_) pitchDriftToolButton_->setToggleState(toolId == 10, juce::dontSendNotification);
    if (eqToolButton_) eqToolButton_->setToggleState(toolId == 11, juce::dontSendNotification);
}

void ParameterPanel::setExperimentalFeaturesEnabled(bool enabled)
{
    if (experimentalFeaturesEnabled_ == enabled) {
        return;
    }

    experimentalFeaturesEnabled_ = enabled;
    if (timeToolButton_ != nullptr) {
        if (!enabled) {
            timeToolButton_->setToggleState(false, juce::dontSendNotification);
            timeToolButton_->setBounds({});
        }
        timeToolButton_->setVisible(enabled);
    }
    resized();
    repaint();
}

void ParameterPanel::setOpenDyneMode(bool enabled)
{
    if (openDyneMode_ == enabled) {
        return;
    }

    openDyneMode_ = enabled;

    // Select 与 AUTO 在两种布局均保留，恒可见
    // OpenTune 专属工具：DrawNote/LineAnchor 只在 OpenTune 布局显示；HandDraw 两种模式均可见
    if (drawNoteToolButton_)    drawNoteToolButton_->setVisible(!enabled);
    if (lineAnchorToolButton_)  lineAnchorToolButton_->setVisible(!enabled);

    // OpenDyne 专属工具：Pitch/PitchModulation/PitchDrift/VolumeEnvelope/Scissors 只在 OpenDyne 布局显示
    if (pitchToolButton_)                pitchToolButton_->setVisible(enabled);
    if (pitchModulationToolButton_)      pitchModulationToolButton_->setVisible(enabled);
    if (pitchDriftToolButton_)           pitchDriftToolButton_->setVisible(enabled);
    if (volumeEnvelopeToolButton_)       volumeEnvelopeToolButton_->setVisible(enabled);
    if (scissorsToolButton_)             scissorsToolButton_->setVisible(enabled);
    pitchGridSelector_.setVisible(enabled);

    // Time 在两种模式均仅受 experimental 开关控制
    if (timeToolButton_)
        timeToolButton_->setVisible(experimentalFeaturesEnabled_);

    // Select tooltip 的快捷键随 scheme 切换（OpenDyne F1 / OpenTune 3）
    refreshLocalizedText();
    resized();
    repaint();
}

void ParameterPanel::setAutoButtonPresentation(const AutoButtonPresentation& presentation)
{
    autoButtonPresentation_ = presentation;
    if (autoTuneToolButton_ == nullptr) {
        return;
    }

    // OpenTune（CorrectedF0Primary）显示 AUTO；OpenDyne（NotesPrimary）显示 SNAP。
    // setOpenDyneMode → refreshLocalizedText → setAutoButtonPresentation 自动同步。
    autoTuneToolButton_->setTextIcon(openDyneMode_ ? "SNAP" : "AUTO");
    autoTuneToolButton_->setTooltip(buildAutoButtonTooltip(autoButtonPresentation_));
}

// Getters and Setters

void ParameterPanel::setRetuneSpeed(float speed)
{
    retuneSpeedSlider_.setValue(speed, juce::dontSendNotification);
}

float ParameterPanel::getRetuneSpeed() const
{
    return static_cast<float>(retuneSpeedSlider_.getValue());
}

void ParameterPanel::setVibratoDepth(float value)
{
    vibratoDepthSlider_.setValue(value, juce::dontSendNotification);
}

float ParameterPanel::getVibratoDepth() const
{
    return static_cast<float>(vibratoDepthSlider_.getValue());
}

void ParameterPanel::setVibratoRate(float value)
{
    vibratoRateSlider_.setValue(value, juce::dontSendNotification);
}

void ParameterPanel::commitPendingEdits()
{
    retuneSpeedSlider_.commitPending();
    vibratoDepthSlider_.commitPending();
    vibratoRateSlider_.commitPending();
    noteSplitSlider_.commitPending();
}

void ParameterPanel::cancelPendingEdits()
{
    retuneSpeedSlider_.cancelPending();
    vibratoDepthSlider_.cancelPending();
    vibratoRateSlider_.cancelPending();
    noteSplitSlider_.cancelPending();
}

float ParameterPanel::getVibratoRate() const
{
    return static_cast<float>(vibratoRateSlider_.getValue());
}

juce::Component* ParameterPanel::getToolComponent(ToolId tool)
{
    switch (tool)
    {
        case ToolId::AutoTune: return autoTuneToolButton_.get();
        case ToolId::Select: return selectToolButton_.get();
        case ToolId::DrawNote: return drawNoteToolButton_.get();
        case ToolId::LineAnchor: return lineAnchorToolButton_.get();
        case ToolId::HandDraw: return handDrawToolButton_.get();
        case ToolId::Eraser: return eraserToolButton_.get();
        case ToolId::TimeTool: return timeToolButton_.get();
        case ToolId::Pitch: return pitchToolButton_.get();
        case ToolId::VolumeEnvelope: return volumeEnvelopeToolButton_.get();
        case ToolId::Scissors: return scissorsToolButton_.get();
        case ToolId::PitchModulation: return pitchModulationToolButton_.get();
        case ToolId::PitchDrift: return pitchDriftToolButton_.get();
        case ToolId::Eq: return eqToolButton_.get();
    }
    return nullptr;
}

juce::Component& ParameterPanel::getRetuneSpeedControl() { return retuneSpeedSlider_; }
juce::Component& ParameterPanel::getVibratoDepthControl() { return vibratoDepthSlider_; }
juce::Component& ParameterPanel::getVibratoRateControl() { return vibratoRateSlider_; }
juce::Component& ParameterPanel::getPitchGridControl() { return pitchGridSelector_; }

void ParameterPanel::revealControl(juce::Component& control)
{
    const auto bounds = control.getBounds();
    const auto visible = viewport_.getViewArea();
    const int currentY = viewport_.getViewPositionY();
    int targetY = currentY;
    if (bounds.getY() < currentY)
        targetY = bounds.getY();
    else if (bounds.getBottom() > currentY + visible.getHeight())
        targetY = bounds.getBottom() - visible.getHeight();
    if (targetY != currentY)
        viewport_.setViewPosition(viewport_.getViewPositionX(), targetY);
}

void ParameterPanel::globalFocusChanged(juce::Component* focusedComponent)
{
    // revealControl works with direct children of the content, so climb up from
    // inner parts such as a knob value editor.
    for (auto* c = focusedComponent; c != nullptr; c = c->getParentComponent()) {
        if (c->getParentComponent() == &contentComponent_) {
            revealControl(*c);
            return;
        }
    }
}

int ParameterPanel::getContentScrollY() const { return viewport_.getViewPositionY(); }

void ParameterPanel::setContentScrollY(int y)
{
    viewport_.setViewPosition(viewport_.getViewPositionX(), y);
}

void ParameterPanel::onRetuneSpeedChanged()
{
    listeners_.call([this](Listener& l) { l.retuneSpeedChanged(static_cast<float>(retuneSpeedSlider_.getValue())); });
}

void ParameterPanel::onVibratoDepthChanged()
{
    listeners_.call([this](Listener& l) { l.vibratoDepthChanged(static_cast<float>(vibratoDepthSlider_.getValue())); });
}

void ParameterPanel::onVibratoRateChanged()
{
    listeners_.call([this](Listener& l) { l.vibratoRateChanged(static_cast<float>(vibratoRateSlider_.getValue())); });
}

void ParameterPanel::onNoteSplitChanged()
{
    listeners_.call([this](Listener& l) { l.noteSplitChanged(static_cast<float>(noteSplitSlider_.getValue())); });
}

void ParameterPanel::onToolClicked(int toolId)
{
    listeners_.call([this, toolId](Listener& l) { l.toolSelected(toolId); });
}

} // namespace OpenTune
