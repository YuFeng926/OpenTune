#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <cmath>
#include "Standalone/UI/UIColors.h"
#include "Utils/LocalizationManager.h"
#include "Utils/TimeCoordinate.h"

namespace OpenTune {

/**
 * Visual overlay used while content analysis or render work is in progress.
 * It covers PianoRoll and paints a spinner, but does not consume any input.
 */
class AutoRenderOverlayComponent : public juce::Component,
                                    private juce::Timer
{
public:
    AutoRenderOverlayComponent()
    {
        setInterceptsMouseClicks(false, false);
        setWantsKeyboardFocus(false);
        setAlwaysOnTop(true);
    }
    ~AutoRenderOverlayComponent() override = default;

    void setMessageText(const juce::String& text)
    {
        messageText_ = text;
        repaint();
    }

    void paint(juce::Graphics& g) override
    {
        const auto themeId = UIColors::currentThemeId();

        if (themeId == ThemeId::Overdose)
            g.fillAll(juce::Colour(Overdose::Colors::LoadingBackdrop).withAlpha(0.88f));
        else
            g.fillAll(juce::Colours::black.withAlpha(0.7f));

        auto bounds = getLocalBounds().toFloat();
        auto centerX = bounds.getCentreX();
        auto centerY = bounds.getCentreY();

        const float textHeight = 24.0f;
        const float spacing = 30.0f;
        const float spinnerSize = 60.0f;

        g.setColour(themeId == ThemeId::Overdose
                        ? juce::Colour(Overdose::Colors::TextOnDark)
                        : juce::Colours::white);
        g.setFont(UIColors::getUIFont(18.0f).boldened());

        float textStartY = centerY - textHeight - spacing;
        juce::Rectangle<float> textBounds(
            centerX - 200.0f,
            textStartY,
            400.0f,
            textHeight
        );
        g.drawText(messageText_, textBounds, juce::Justification::centred, false);

        const double time = OpenTune::TimeCoordinate::monotonicSeconds();
        const float phase = static_cast<float>(std::fmod(time * 1.5, 1.0));
        const float startAngle = phase * juce::MathConstants<float>::twoPi;
        const float endAngle = startAngle + juce::MathConstants<float>::pi * 1.5f;

        juce::Rectangle<float> spinnerBounds(
            centerX - spinnerSize / 2.0f,
            centerY + spacing / 2.0f,
            spinnerSize,
            spinnerSize
        );

        g.setColour(juce::Colours::white.withAlpha(0.2f));
        g.drawEllipse(spinnerBounds, 3.0f);

        g.setColour(themeId == ThemeId::Overdose
                        ? juce::Colour(Overdose::Colors::LoadingAccent)
                        : UIColors::accent);
        juce::Path arc;
        arc.addCentredArc(
            spinnerBounds.getCentreX(),
            spinnerBounds.getCentreY(),
            spinnerSize / 2.0f,
            spinnerSize / 2.0f,
            0.0f,
            startAngle,
            endAngle,
            true
        );
        g.strokePath(arc, juce::PathStrokeType(3.0f));
    }

    void resized() override {}

    void visibilityChanged() override
    {
        if (isVisible())
            startTimer(16);
        else
            stopTimer();
    }

private:
    void timerCallback() override { repaint(); }

    juce::String messageText_ = LOC(kRendering);

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(AutoRenderOverlayComponent)
};

} // namespace OpenTune
