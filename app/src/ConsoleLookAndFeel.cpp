#include "ConsoleLookAndFeel.h"

#include "LevelMeter.h"
#include "Theme.h"

ConsoleLookAndFeel::ConsoleLookAndFeel() {
    refreshColours();
}

void ConsoleLookAndFeel::refreshColours() {
    using namespace theme;
    setColour(juce::PopupMenu::backgroundColourId, panel());
    setColour(juce::PopupMenu::textColourId, text());
    setColour(juce::PopupMenu::highlightedBackgroundColourId, border());
    setColour(juce::PopupMenu::highlightedTextColourId, text());
    setColour(juce::PopupMenu::headerTextColourId, dim());

    setColour(juce::AlertWindow::backgroundColourId, panel());
    setColour(juce::AlertWindow::textColourId, text());
    setColour(juce::AlertWindow::outlineColourId, border());

    setColour(juce::TooltipWindow::backgroundColourId, panel());
    setColour(juce::TooltipWindow::textColourId, text());
    setColour(juce::TooltipWindow::outlineColourId, border());

    // One scrollbar face for every viewport in the app, so a page that scrolls
    // reads as part of the console instead of a browser control.
    setColour(juce::ScrollBar::backgroundColourId, bg());
    setColour(juce::ScrollBar::thumbColourId, line());
    setColour(juce::ScrollBar::trackColourId, bg());

    // Keep JUCE default widget colours aligned with the active theme so
    // dynamically created labels/editors (like slider text boxes) follow suit.
    setColour(juce::Label::textColourId, text());
    setColour(juce::TextButton::buttonColourId, control());
    setColour(juce::TextButton::buttonOnColourId, green());
    setColour(juce::TextButton::textColourOffId, text());
    setColour(juce::TextButton::textColourOnId, onAccent(green()));
    setColour(juce::TextEditor::backgroundColourId, control());
    setColour(juce::TextEditor::textColourId, text());
    setColour(juce::TextEditor::outlineColourId, border());
    setColour(juce::TextEditor::focusedOutlineColourId, cyan());
    setColour(juce::CaretComponent::caretColourId, text());
    setColour(juce::ResizableWindow::backgroundColourId, bg());
}

void ConsoleLookAndFeel::drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height,
                                          float sliderPosProportional, float rotaryStartAngle,
                                          float rotaryEndAngle, juce::Slider& slider) {
    const float diameter = juce::jmax(1.0f, juce::jmin((float)width, (float)height) - 10.0f);
    const auto bounds = juce::Rectangle<float>(
                            (float)x + ((float)width - diameter) * 0.5f,
                            (float)y + ((float)height - diameter) * 0.5f,
                            diameter, diameter);
    const float radius = juce::jmin(bounds.getWidth(), bounds.getHeight()) * 0.5f;
    const auto centre = bounds.getCentre();
    const float arcRadius = radius - 3.0f;
    const float angle = rotaryStartAngle
                        + sliderPosProportional * (rotaryEndAngle - rotaryStartAngle);
    const auto outline = slider.findColour(juce::Slider::rotarySliderOutlineColourId);
    const auto fill = slider.findColour(juce::Slider::rotarySliderFillColourId);

    g.setColour(theme::elevated(theme::bg(), 0.08f));
    g.fillEllipse(bounds);
    g.setColour(outline.withAlpha(0.9f));
    g.drawEllipse(bounds, 1.0f);

    juce::Path track;
    track.addArc(centre.x - arcRadius, centre.y - arcRadius, arcRadius * 2.0f, arcRadius * 2.0f,
                 rotaryStartAngle, rotaryEndAngle, true);
    g.setColour(theme::elevated(theme::control(), 0.15f));
    g.strokePath(track, juce::PathStrokeType(3.0f, juce::PathStrokeType::curved,
                                             juce::PathStrokeType::rounded));

    juce::Path active;
    active.addArc(centre.x - arcRadius, centre.y - arcRadius, arcRadius * 2.0f, arcRadius * 2.0f,
                  rotaryStartAngle, angle, true);
    g.setColour(fill);
    g.strokePath(active, juce::PathStrokeType(3.0f, juce::PathStrokeType::curved,
                                               juce::PathStrokeType::rounded));

    g.setColour(theme::isLight() ? theme::strip() : theme::panel().brighter(0.22f));
    g.fillEllipse(centre.x - radius * 0.55f, centre.y - radius * 0.55f,
                  radius * 1.1f, radius * 1.1f);
    g.setColour(theme::elevated(theme::border(), 0.15f));
    g.drawEllipse(centre.x - radius * 0.55f, centre.y - radius * 0.55f,
                  radius * 1.1f, radius * 1.1f, 1.0f);

    juce::Line<float> indicator(centre.x, centre.y - radius * 0.42f,
                                centre.x, centre.y - radius * 0.68f);
    indicator.applyTransform(juce::AffineTransform::rotation(angle, centre.x, centre.y));
    g.setColour(theme::isLight() ? fill.darker(0.15f) : fill.brighter(0.2f));
    g.drawLine(indicator, 2.0f);
}

juce::Label* ConsoleLookAndFeel::createSliderTextBox(juce::Slider& slider) {
    auto* label = LookAndFeel_V4::createSliderTextBox(slider);
    // 13 px mono matches the width of the 15 px sans text it replaces, so the
    // fixed-width value boxes keep fitting "-60.0 dB" without shrinking.
    label->setFont(theme::ui::numberFont(13.0f));
    return label;
}

void ConsoleLookAndFeel::drawButtonBackground(juce::Graphics& g, juce::Button& button,
                                              const juce::Colour& backgroundColour,
                                              bool shouldDrawButtonAsHighlighted,
                                              bool shouldDrawButtonAsDown) {
    auto face = button.getToggleState()
                    ? button.findColour(juce::TextButton::buttonOnColourId, true)
                    : backgroundColour;
    if (!button.isEnabled()) face = face.withMultipliedAlpha(0.5f);
    else if (shouldDrawButtonAsDown) face = theme::pressed(face, 0.12f);
    else if (shouldDrawButtonAsHighlighted) face = theme::hover(face, 0.10f);

    const auto bounds = button.getLocalBounds().toFloat().reduced(0.5f);
    constexpr float radius = 3.0f;

    g.setColour(face);
    g.fillRoundedRectangle(bounds, radius);
    g.setColour(theme::border().withMultipliedAlpha(button.isEnabled() ? 1.0f : 0.5f));
    g.drawRoundedRectangle(bounds, radius, 1.0f);

    if (button.hasKeyboardFocus(true)) {
        g.setColour(theme::cyan());
        g.drawRoundedRectangle(bounds.reduced(1.5f), radius, 1.0f);
    }
}

void ConsoleLookAndFeel::drawLinearSlider(juce::Graphics& g, int x, int y, int width, int height,
                                           float sliderPos, float minSliderPos, float maxSliderPos,
                                           juce::Slider::SliderStyle style, juce::Slider& slider) {
    if (style != juce::Slider::LinearVertical) {
        LookAndFeel_V4::drawLinearSlider(g, x, y, width, height, sliderPos, minSliderPos,
                                         maxSliderPos, style, slider);
        return;
    }

    const float centreX = x + width * 0.5f;
    const float trackTop = (float)y + (float)theme::metrics::kFaderTrackInset;
    const float trackBottom = (float)(y + height) - (float)theme::metrics::kFaderTrackInset;
    const float trackWidth = 7.0f;
    const auto trackColour = slider.findColour(juce::Slider::backgroundColourId);
    const auto fillColour = slider.findColour(juce::Slider::trackColourId);
    const auto thumbColour = slider.findColour(juce::Slider::thumbColourId);

    g.setColour(theme::recessed(trackColour, 0.35f));
    g.fillRoundedRectangle(centreX - trackWidth * 0.5f, trackTop,
                           trackWidth, trackBottom - trackTop, 3.5f);
    g.setColour(theme::border().withAlpha(0.8f));
    g.drawRoundedRectangle(centreX - trackWidth * 0.5f, trackTop,
                           trackWidth, trackBottom - trackTop, 3.5f, 1.0f);

    g.setColour(fillColour);
    g.fillRoundedRectangle(centreX - 2.0f, sliderPos, 4.0f, trackBottom - sliderPos, 2.0f);

    g.setColour(theme::line().withAlpha(0.55f));
    // Ticks sit on the same dB marks the meter labels beside the fader, so the
    // two scales cannot drift apart.
    for (const int db : theme::metrics::kDbMarks) {
        const float proportion = 1.0f - (float)(db - LevelMeter::kMinDb)
            / (LevelMeter::kMaxDb - LevelMeter::kMinDb);
        const float tickY = trackTop + (trackBottom - trackTop) * proportion;
        const float tickWidth = db == 0 ? 10.0f : 6.0f;
        g.drawHorizontalLine(juce::roundToInt(tickY), centreX - tickWidth,
                             centreX - trackWidth * 0.5f - 3.0f);
    }

    const float thumbWidth = juce::jmin(34.0f, (float)width - 4.0f);
    const float thumbHeight = 12.0f;
    g.setColour(theme::isLight() ? theme::strip() : theme::panel().brighter(0.18f));
    g.fillRoundedRectangle(centreX - thumbWidth * 0.5f, sliderPos - thumbHeight * 0.5f,
                           thumbWidth, thumbHeight, 3.0f);
    g.setColour(thumbColour);
    g.drawRoundedRectangle(centreX - thumbWidth * 0.5f, sliderPos - thumbHeight * 0.5f,
                           thumbWidth, thumbHeight, 3.0f, 1.5f);
    g.drawHorizontalLine(juce::roundToInt(sliderPos), centreX - thumbWidth * 0.34f,
                         centreX + thumbWidth * 0.34f);
}
