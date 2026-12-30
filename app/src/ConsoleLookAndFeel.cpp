#include "ConsoleLookAndFeel.h"
#include "DialogOwner.h"

#include "LevelMeter.h"
#include "Theme.h"

namespace {
// A cap or plate lit from above: the one material every control is made of.
void fillLit(juce::Graphics& g, juce::Rectangle<float> r, juce::Colour face, float corner) {
    g.setGradientFill(juce::ColourGradient::vertical(theme::elevated(face, 0.14f), r.getY(),
                                                     theme::recessed(face, 0.10f), r.getBottom()));
    g.fillRoundedRectangle(r, corner);
}
} // namespace

ConsoleLookAndFeel::ConsoleLookAndFeel() {
    // Bahnschrift is the DIN engineering face that ships with Windows: the
    // lettering of rack gear. Without it the system sans stays.
    if (juce::Font::findAllTypefaceNames().contains("Bahnschrift"))
        setDefaultSansSerifTypefaceName("Bahnschrift");
    refreshColours();
}

juce::AlertWindow* ConsoleLookAndFeel::createAlertWindow(
    const juce::String& title, const juce::String& message, const juce::String& button1,
    const juce::String& button2, const juce::String& button3, juce::MessageBoxIconType icon,
    int numButtons, juce::Component* associated) {
    auto* alert = LookAndFeel_V4::createAlertWindow(title, message, button1, button2, button3,
                                                    icon, numButtons, associated);
    dialogs::attachToAppWindow(*alert);
    return alert;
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
    setColour(juce::ComboBox::backgroundColourId, control());
    setColour(juce::ComboBox::textColourId, text());
    setColour(juce::ComboBox::arrowColourId, dim());
    setColour(juce::ComboBox::outlineColourId, border());
    setColour(juce::ToggleButton::textColourId, text());
    setColour(juce::ToggleButton::tickColourId, green());
    setColour(juce::ToggleButton::tickDisabledColourId, dim());
    setColour(juce::Slider::trackColourId, green());
    setColour(juce::Slider::backgroundColourId, control());
    setColour(juce::Slider::thumbColourId, text());
    setColour(juce::ProgressBar::backgroundColourId, control());
    setColour(juce::ProgressBar::foregroundColourId, green());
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

    const bool enabled = slider.isEnabled();
    const float alpha = enabled ? 1.0f : 0.4f;

    // Printed scale around the knob, only where there is room to read it.
    if (radius >= 22.0f) {
        g.setColour(theme::line().withMultipliedAlpha(alpha));
        for (int i = 0; i <= 10; ++i) {
            const float a = rotaryStartAngle
                            + (float)i / 10.0f * (rotaryEndAngle - rotaryStartAngle);
            g.drawLine({ centre.getPointOnCircumference(radius + 0.5f, a),
                         centre.getPointOnCircumference(radius + 3.5f, a) }, 1.0f);
        }
    }

    juce::Path track;
    track.addCentredArc(centre.x, centre.y, arcRadius, arcRadius, 0.0f,
                        rotaryStartAngle, rotaryEndAngle, true);
    g.setColour(theme::recessed(theme::control(), 0.35f));
    g.strokePath(track, juce::PathStrokeType(3.5f, juce::PathStrokeType::curved,
                                             juce::PathStrokeType::rounded));

    juce::Path active;
    active.addCentredArc(centre.x, centre.y, arcRadius, arcRadius, 0.0f,
                         rotaryStartAngle, angle, true);
    g.setColour(fill.withMultipliedAlpha(alpha));
    g.strokePath(active, juce::PathStrokeType(3.5f, juce::PathStrokeType::curved,
                                               juce::PathStrokeType::rounded));

    const float capRadius = juce::jmax(2.0f, arcRadius - 5.0f);
    const auto cap = juce::Rectangle<float>(capRadius * 2.0f, capRadius * 2.0f).withCentre(centre);
    g.setColour(juce::Colours::black.withAlpha(theme::isLight() ? 0.12f : 0.35f));
    g.fillEllipse(cap.translated(0.0f, 2.0f));
    const auto capFace = theme::isLight() ? theme::strip() : theme::control().brighter(0.12f);
    g.setGradientFill(juce::ColourGradient::vertical(capFace.brighter(0.18f), cap.getY(),
                                                     capFace.darker(0.18f), cap.getBottom()));
    g.fillEllipse(cap);
    g.setColour(theme::isLight() ? theme::border() : outline.brighter(0.25f));
    g.drawEllipse(cap, 1.0f);

    g.setColour(theme::text().withMultipliedAlpha(alpha));
    g.drawLine({ centre.getPointOnCircumference(capRadius * 0.35f, angle),
                 centre.getPointOnCircumference(capRadius * 0.88f, angle) },
               juce::jlimit(1.5f, 3.0f, capRadius * 0.14f));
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

    fillLit(g, bounds, face, radius);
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
    const float thumbHeight = 14.0f;
    const auto cap = juce::Rectangle<float>(thumbWidth, thumbHeight)
                         .withCentre({ centreX, sliderPos });
    g.setColour(juce::Colours::black.withAlpha(theme::isLight() ? 0.14f : 0.4f));
    g.fillRoundedRectangle(cap.translated(0.0f, 2.0f), 3.0f);
    fillLit(g, cap, theme::isLight() ? theme::strip() : theme::control().brighter(0.2f), 3.0f);
    g.setColour(theme::isLight() ? theme::line() : theme::line().brighter(0.3f));
    g.drawRoundedRectangle(cap, 3.0f, 1.0f);
    // The index line carries the slider's own colour; grip lines flank it.
    g.setColour(thumbColour);
    g.fillRect(cap.getX() + 3.0f, sliderPos - 1.0f, cap.getWidth() - 6.0f, 2.0f);
    g.setColour(theme::line());
    for (const float offset : { -4.0f, 4.0f })
        g.fillRect(cap.getX() + 6.0f, sliderPos + offset - 0.5f, cap.getWidth() - 12.0f, 1.0f);
}

void ConsoleLookAndFeel::drawComboBox(juce::Graphics& g, int width, int height, bool isButtonDown,
                                      int, int, int, int, juce::ComboBox& box) {
    const auto bounds = juce::Rectangle<int>(width, height).toFloat().reduced(0.5f);
    auto face = box.findColour(juce::ComboBox::backgroundColourId);
    if (isButtonDown) face = theme::pressed(face, 0.10f);
    else if (box.isMouseOver(true)) face = theme::hover(face, 0.08f);
    fillLit(g, bounds, face, 3.0f);
    g.setColour(box.hasKeyboardFocus(true)
                    ? theme::cyan() : box.findColour(juce::ComboBox::outlineColourId));
    g.drawRoundedRectangle(bounds, 3.0f, 1.0f);

    if (box.getProperties().getWithDefault("noArrow", false)) return;
    const juce::Point<float> centre((float)width - 11.0f, (float)height * 0.5f);
    juce::Path chevron;
    chevron.startNewSubPath(centre.x - 3.5f, centre.y - 2.0f);
    chevron.lineTo(centre.x, centre.y + 2.0f);
    chevron.lineTo(centre.x + 3.5f, centre.y - 2.0f);
    g.setColour(box.findColour(juce::ComboBox::arrowColourId)
                    .withMultipliedAlpha(box.isEnabled() ? 1.0f : 0.4f));
    g.strokePath(chevron, juce::PathStrokeType(1.6f));
}

void ConsoleLookAndFeel::drawTickBox(juce::Graphics& g, juce::Component& component,
                                     float x, float y, float w, float h, bool ticked,
                                     bool isEnabled, bool highlighted, bool) {
    // A panel lamp: dark socket when off, lit in the toggle's colour when on.
    const float size = juce::jmin(w, h);
    const auto socket = juce::Rectangle<float>(size, size)
                            .withCentre({ x + w * 0.5f, y + h * 0.5f }).reduced(1.0f);
    const float alpha = isEnabled ? 1.0f : 0.4f;
    g.setColour(theme::recessed(theme::control(), 0.35f).withMultipliedAlpha(alpha));
    g.fillRoundedRectangle(socket, 3.0f);
    g.setColour((highlighted ? theme::dim() : theme::line()).withMultipliedAlpha(alpha));
    g.drawRoundedRectangle(socket, 3.0f, 1.0f);
    if (ticked) {
        g.setColour(component.findColour(juce::ToggleButton::tickColourId)
                        .withMultipliedAlpha(alpha));
        g.fillRoundedRectangle(socket.reduced(3.0f), 2.0f);
    }
}

juce::Font ConsoleLookAndFeel::getComboBoxFont(juce::ComboBox& box) {
    const auto& props = box.getProperties();
    if (props.contains("fontPx"))
        return juce::Font(juce::FontOptions(
            static_cast<float>(props["fontPx"]),
            props.getWithDefault("fontBold", false) ? juce::Font::bold : juce::Font::plain));
    return LookAndFeel_V4::getComboBoxFont(box);
}

void ConsoleLookAndFeel::positionComboBoxText(juce::ComboBox& box, juce::Label& label) {
    if (box.getProperties().getWithDefault("noArrow", false)) {
        label.setBounds(1, 1, box.getWidth() - 2, box.getHeight() - 2);
        label.setFont(getComboBoxFont(box));
        label.setJustificationType(juce::Justification::centred);
        return;
    }
    LookAndFeel_V4::positionComboBoxText(box, label);
}

juce::Font ConsoleLookAndFeel::getPopupMenuFont() {
    return juce::Font(juce::FontOptions(13.0f));
}

void ConsoleLookAndFeel::drawPopupMenuBackground(juce::Graphics& g, int width, int height) {
    g.fillAll(theme::panel());
    g.setColour(theme::isLight() ? theme::line() : theme::border().brighter(0.2f));
    g.drawRect(0, 0, width, height, 1);
}

void ConsoleLookAndFeel::drawPopupMenuItem(juce::Graphics& g, const juce::Rectangle<int>& area,
                                           bool isSeparator, bool isActive, bool isHighlighted,
                                           bool isTicked, bool hasSubMenu,
                                           const juce::String& text,
                                           const juce::String& shortcutKeyText,
                                           const juce::Drawable* icon,
                                           const juce::Colour* textColourToUse) {
    if (isSeparator) {
        g.setColour(theme::border());
        g.fillRect(area.reduced(8, 0).withSizeKeepingCentre(area.getWidth() - 16, 1));
        return;
    }

    const bool lit = isHighlighted && isActive;
    auto ink = lit ? theme::onAccent(theme::green())
                   : (textColourToUse != nullptr ? *textColourToUse : theme::text());
    if (!isActive) ink = ink.withMultipliedAlpha(0.5f);

    auto row = area.reduced(3, 1);
    if (lit) {
        g.setColour(theme::green());
        g.fillRoundedRectangle(row.toFloat(), 3.0f);
    }

    auto r = row.reduced(7, 0);
    auto font = getPopupMenuFont();
    const float maxFontHeight = (float)r.getHeight() / 1.3f;
    if (font.getHeight() > maxFontHeight) font.setHeight(maxFontHeight);
    g.setFont(font);
    g.setColour(ink);

    auto iconArea = r.removeFromLeft(juce::roundToInt(maxFontHeight)).toFloat();
    if (icon != nullptr) {
        icon->drawWithin(g, iconArea, juce::RectanglePlacement::centred
                                          | juce::RectanglePlacement::onlyReduceInSize, 1.0f);
        r.removeFromLeft(juce::roundToInt(maxFontHeight * 0.5f));
    } else if (isTicked) {
        // A lit dot, the same lamp the toggles use.
        const auto dot = juce::Rectangle<float>(6.0f, 6.0f).withCentre(iconArea.getCentre());
        g.fillEllipse(dot);
    }

    if (hasSubMenu) {
        const float arrowH = 0.6f * font.getAscent();
        const float x = static_cast<float>(r.removeFromRight((int)arrowH).getX());
        const float halfH = static_cast<float>(r.getCentreY());
        juce::Path chevron;
        chevron.startNewSubPath(x, halfH - arrowH * 0.5f);
        chevron.lineTo(x + arrowH * 0.6f, halfH);
        chevron.lineTo(x, halfH + arrowH * 0.5f);
        g.strokePath(chevron, juce::PathStrokeType(1.6f));
    }

    r.removeFromRight(3);
    g.drawFittedText(text, r, juce::Justification::centredLeft, 1);

    if (shortcutKeyText.isNotEmpty()) {
        auto small = font;
        small.setHeight(small.getHeight() * 0.85f);
        g.setFont(small);
        g.setColour(lit ? ink : theme::dim().withMultipliedAlpha(isActive ? 1.0f : 0.5f));
        g.drawText(shortcutKeyText, r, juce::Justification::centredRight, true);
    }
}

void ConsoleLookAndFeel::drawPopupMenuSectionHeader(juce::Graphics& g,
                                                    const juce::Rectangle<int>& area,
                                                    const juce::String& sectionName) {
    g.setFont(theme::ui::sectionFont());
    g.setColour(theme::dim());
    g.drawText(sectionName.toUpperCase(), area.reduced(10, 0), juce::Justification::bottomLeft,
               true);
}

void ConsoleLookAndFeel::drawScrollbar(juce::Graphics& g, juce::ScrollBar&, int x, int y,
                                       int width, int height, bool isScrollbarVertical,
                                       int thumbStartPosition, int thumbSize, bool isMouseOver,
                                       bool isMouseDown) {
    juce::Rectangle<float> thumb = isScrollbarVertical
        ? juce::Rectangle<float>((float)x, (float)thumbStartPosition, (float)width, (float)thumbSize)
        : juce::Rectangle<float>((float)thumbStartPosition, (float)y, (float)thumbSize, (float)height);
    thumb = thumb.reduced(2.0f);
    auto colour = theme::line();
    if (isMouseDown) colour = theme::dim();
    else if (isMouseOver) colour = theme::hover(colour, 0.2f);
    g.setColour(colour);
    g.fillRoundedRectangle(thumb, juce::jmin(thumb.getWidth(), thumb.getHeight()) * 0.5f);
}

void ConsoleLookAndFeel::fillTextEditorBackground(juce::Graphics& g, int width, int height,
                                                  juce::TextEditor& editor) {
    g.setColour(theme::recessed(editor.findColour(juce::TextEditor::backgroundColourId), 0.25f));
    g.fillRoundedRectangle(juce::Rectangle<int>(width, height).toFloat(), 3.0f);
}

void ConsoleLookAndFeel::drawTextEditorOutline(juce::Graphics& g, int width, int height,
                                               juce::TextEditor& editor) {
    if (!editor.isEnabled()) return;
    const auto bounds = juce::Rectangle<int>(width, height).toFloat().reduced(0.5f);
    g.setColour(editor.hasKeyboardFocus(true)
                    ? editor.findColour(juce::TextEditor::focusedOutlineColourId)
                    : editor.findColour(juce::TextEditor::outlineColourId));
    g.drawRoundedRectangle(bounds, 3.0f, 1.0f);
}
