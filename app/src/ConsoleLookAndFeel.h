#pragma once

#include <JuceHeader.h>

class ConsoleLookAndFeel final : public juce::LookAndFeel_V4 {
public:
    ConsoleLookAndFeel();

    // Re-reads active theme tokens for PopupMenu, AlertWindow, TooltipWindow,
    // ScrollBar, and base LookAndFeel colours after a live theme switch.
    void refreshColours();

    void drawRotarySlider(juce::Graphics&, int x, int y, int width, int height,
                          float sliderPosProportional, float rotaryStartAngle,
                          float rotaryEndAngle, juce::Slider&) override;
    void drawLinearSlider(juce::Graphics&, int x, int y, int width, int height,
                          float sliderPos, float minSliderPos, float maxSliderPos,
                          juce::Slider::SliderStyle, juce::Slider&) override;

    // Combo boxes and tick boxes share the console's button material.
    void drawComboBox(juce::Graphics&, int width, int height, bool isButtonDown,
                      int buttonX, int buttonY, int buttonW, int buttonH,
                      juce::ComboBox&) override;
    void drawTickBox(juce::Graphics&, juce::Component&, float x, float y, float w, float h,
                     bool ticked, bool isEnabled, bool shouldDrawButtonAsHighlighted,
                     bool shouldDrawButtonAsDown) override;

    // Every slider value box is a numeric readout, so it is created in the
    // monospace face once here instead of being restyled slider by slider.
    // A dragged fader or a routing send then never reflows its own text.
    juce::Label* createSliderTextBox(juce::Slider&) override;

    // One button face for the whole app: same radius, same hover/press delta,
    // the toggle colour for an active state and a cyan focus ring so keyboard
    // focus is visible everywhere without per-button styling.
    void drawButtonBackground(juce::Graphics&, juce::Button&,
                              const juce::Colour& backgroundColour,
                              bool shouldDrawButtonAsHighlighted,
                              bool shouldDrawButtonAsDown) override;
};
