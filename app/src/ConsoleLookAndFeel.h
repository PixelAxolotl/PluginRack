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

    juce::AlertWindow* createAlertWindow(const juce::String& title, const juce::String& message,
                                         const juce::String& button1, const juce::String& button2,
                                         const juce::String& button3, juce::MessageBoxIconType,
                                         int numButtons, juce::Component* associated) override;

    // Popup menus (every combo box dropdown, device selector and context
    // menu), scroll bars and text fields share the console's material. The
    // picked row is lit in the accent colour, like a selected lamp.
    void drawPopupMenuBackground(juce::Graphics&, int width, int height) override;
    void drawPopupMenuItem(juce::Graphics&, const juce::Rectangle<int>& area, bool isSeparator,
                           bool isActive, bool isHighlighted, bool isTicked, bool hasSubMenu,
                           const juce::String& text, const juce::String& shortcutKeyText,
                           const juce::Drawable* icon, const juce::Colour* textColour) override;
    void drawPopupMenuSectionHeader(juce::Graphics&, const juce::Rectangle<int>& area,
                                    const juce::String& sectionName) override;
    juce::Font getPopupMenuFont() override;
    void drawScrollbar(juce::Graphics&, juce::ScrollBar&, int x, int y, int width, int height,
                       bool isScrollbarVertical, int thumbStartPosition, int thumbSize,
                       bool isMouseOver, bool isMouseDown) override;
    void fillTextEditorBackground(juce::Graphics&, int width, int height,
                                  juce::TextEditor&) override;
    void drawTextEditorOutline(juce::Graphics&, int width, int height,
                               juce::TextEditor&) override;

    // A combo box asks for a different face through its properties instead of
    // its own look-and-feel: "noArrow" (narrow mapping boxes give the text the
    // whole width) and "fontPx" / "fontBold" (the channel selector's title).
    juce::Font getComboBoxFont(juce::ComboBox&) override;
    void positionComboBoxText(juce::ComboBox&, juce::Label&) override;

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
