#pragma once

#include <JuceHeader.h>

namespace theme {

struct Palette {
    bool isLight = false;
    juce::Colour bg;
    juce::Colour panel;
    juce::Colour strip;
    juce::Colour control;
    juce::Colour border;
    juce::Colour line;
    juce::Colour text;
    juce::Colour dim;
    juce::Colour green;
    juce::Colour deepGreen;
    juce::Colour red;
    juce::Colour amber;
    juce::Colour orange;
    juce::Colour cyan;
    juce::Colour blue;
    juce::Colour violet;
    juce::Colour pink;
};

inline constexpr const char* kDarkId = "dark";
inline constexpr const char* kLightId = "light";
inline constexpr const char* kSystemId = "system";
inline constexpr const char* kCustomPrefix = "custom:";

struct ThemeInfo {
    juce::String id;
    juce::String name;
    juce::File file;
    bool isBuiltIn = false;
};

struct ParseResult {
    bool ok = false;
    Palette palette;
    juce::String name;
    juce::String warning;
};

struct ApplyResult {
    juce::String requestedId;
    juce::String resolvedId;
    juce::String warning;
    bool fellBackToDark = false;
};

Palette darkPalette();
Palette lightPalette();

const Palette& active();
void setActivePalette(const Palette& palette);
inline bool isLight() { return active().isLight; }

// WCAG 2.1 relative luminance and contrast helpers.
float relativeLuminance(juce::Colour colour);
float contrastRatio(juce::Colour a, juce::Colour b);
juce::Colour onAccent(juce::Colour background);

// Polarity-aware surface adjustments: brighten on dark surfaces, darken on
// light surfaces so hover/pressed/elevated states work in both themes.
inline juce::Colour hover(juce::Colour base, float amount = 0.10f) {
    return isLight() ? base.darker(amount) : base.brighter(amount);
}
inline juce::Colour pressed(juce::Colour base, float amount = 0.12f) {
    return isLight() ? base.darker(amount * 1.6f) : base.darker(amount);
}
inline juce::Colour elevated(juce::Colour base, float amount = 0.12f) {
    return isLight() ? base.darker(amount * 0.55f) : base.brighter(amount);
}
inline juce::Colour recessed(juce::Colour base, float amount = 0.12f) {
    return isLight() ? base.darker(amount * 0.45f) : base.darker(amount);
}

// Custom JSON theme loading, discovery, and template export.
juce::File themesDirectory();
ParseResult parseThemeJson(const juce::String& jsonText, const juce::String& fallbackName = {});
juce::String serializeThemeJson(const Palette& palette, const juce::String& name);
std::vector<ThemeInfo> discoverThemes(const juce::File& dir = themesDirectory());
ApplyResult loadAndApplyTheme(const juce::String& themeId, bool systemIsLight,
                              const juce::File& dir = themesDirectory());

// Active theme tokens. All 600+ UI call sites read through these accessors.
inline juce::Colour bg()        { return active().bg; }
inline juce::Colour panel()     { return active().panel; }
inline juce::Colour strip()     { return active().strip; }
inline juce::Colour control()   { return active().control; }
inline juce::Colour border()    { return active().border; }
inline juce::Colour line()      { return active().line; }
inline juce::Colour text()      { return active().text; }
inline juce::Colour dim()       { return active().dim; }
inline juce::Colour green()     { return active().green; }
inline juce::Colour deepGreen() { return active().deepGreen; }
inline juce::Colour red()       { return active().red; }
inline juce::Colour amber()     { return active().amber; }
inline juce::Colour orange()    { return active().orange; }
inline juce::Colour cyan()      { return active().cyan; }
inline juce::Colour blue()      { return active().blue; }
inline juce::Colour violet()    { return active().violet; }
inline juce::Colour pink()      { return active().pink; }

// Captions and axis labels sit back on a dark surface; on a light one any
// fade drops them under the 4.5:1 floor, so they stay at full strength.
inline juce::Colour quietText(float alpha) {
    return isLight() ? dim() : dim().withAlpha(alpha);
}

// Curated identity palette for per-strip colours (hue degrees). Fifteen hues
// stay distinguishable across a large session; hex entry covers anything else.
inline const std::vector<float>& stripHues() {
    static const std::vector<float> hues{160.0f, 36.0f, 190.0f, 270.0f, 330.0f,
                                          115.0f, 8.0f, 215.0f, 55.0f, 290.0f,
                                          145.0f, 20.0f, 200.0f, 255.0f, 95.0f};
    return hues;
}

// Every hue is brought to the same relative luminance, so no channel colour
// shouts over another: bright hues are dimmed, dark ones (blue, violet) are
// washed toward white. Both steps keep the hue itself.
inline juce::Colour stripColour(float hueDegrees) {
    const float target = isLight() ? 0.12f : 0.42f;
    const auto pure = juce::Colour::fromHSV(hueDegrees / 360.0f, 0.68f, 1.0f, 1.0f);
    const bool tooBright = relativeLuminance(pure) > target;
    const auto other = tooBright ? juce::Colours::black : juce::Colours::white;
    float low = 0.0f, high = 1.0f;
    for (int i = 0; i < 10; ++i) {
        const float mid = 0.5f * (low + high);
        const bool past = (relativeLuminance(pure.interpolatedWith(other, mid)) < target) == tooBright;
        (past ? high : low) = mid;
    }
    return pure.interpolatedWith(other, 0.5f * (low + high));
}

inline float randomStripHue(juce::Random& rng) {
    const auto& hues = stripHues();
    return hues[static_cast<size_t>(rng.nextInt(static_cast<int>(hues.size())))];
}

// The hue a colour maps to is derived from its own value; any colour the
// user enters as hex becomes "hue of that colour" on the next random pick,
// so storage stays a single hue float.
inline float hueOfColour(juce::Colour colour) {
    const float r = static_cast<float>(colour.getRed()) / 255.0f;
    const float g = static_cast<float>(colour.getGreen()) / 255.0f;
    const float b = static_cast<float>(colour.getBlue()) / 255.0f;
    const float mx = juce::jmax(r, g, b);
    const float mn = juce::jmin(r, g, b);
    const float d = mx - mn;
    if (d <= 1.0e-6f) return 0.0f;
    float h = 0.0f;
    if (mx == r) {
        h = (g - b) / d;
        if (h < 0.0f) h += 6.0f;
    }
    else if (mx == g) h = (b - r) / d + 2.0f;
    else h = (r - g) / d + 4.0f;
    h *= 60.0f;
    if (h < 0.0f) h += 360.0f;
    return h;
}

// Strip identity accent: a 3px bar across the *bottom* edge of the given
// bounds, inset by the corner radius so it follows a rounded panel and
// never clips under the header buttons. Coordinates come from the bounds
// itself, so callers can pass a sub-rectangle (not just the full size).
inline void drawStripAccent(juce::Graphics& g, juce::Rectangle<int> bounds, float hueDegrees) {
    constexpr float kCorner = 6.0f;
    const auto accent = stripColour(hueDegrees);
    g.setColour(accent);
    const auto bar = juce::Rectangle<float>(static_cast<float>(bounds.getX()) + kCorner,
                                            static_cast<float>(bounds.getBottom() - 4),
                                            static_cast<float>(bounds.getWidth() - 12),
                                            3.0f);
    g.fillRoundedRectangle(bar, 1.5f);
}

// Strip fill: the shared rounded face for every channel strip and the
// Rack left panel, so edges always round identically.
inline void drawStripFace(juce::Graphics& g, juce::Rectangle<int> bounds) {
    constexpr float kCorner = 6.0f;
    const auto face = bounds.toFloat();
    g.setGradientFill(juce::ColourGradient::vertical(elevated(strip(), 0.06f), face.getY(),
                                                     strip(), face.getY() + 90.0f));
    g.fillRoundedRectangle(face, kCorner);
    g.setColour(border());
    g.drawRoundedRectangle(bounds.toFloat().reduced(0.5f), kCorner, 1.0f);
}

// Shared strip metrics: input and output strips are read side by side, so a
// button or field must not change height when it moves between them.
namespace metrics {
inline constexpr int kActionH = 18;  // strip buttons beside the close cross (split/flip)
inline constexpr int kFieldH = 20;   // combos and the input chip
inline constexpr int kRowH = 22;     // mute / solo row
inline constexpr int kDeviceH = 30;  // name + device block
inline constexpr int kActionW = 44;  // split / flip
inline constexpr int kCloseW = 20;   // the cross
// End inset a vertical fader's track leaves inside its slider area. The meter
// beside it maps to the fader's value region, which is why the two read out at
// the same height.
inline constexpr int kFaderTrackInset = 7;
// dB marks shared by the fader's ticks and the meter's scale, so a mark on
// either side of a fader reads at the same height.
inline constexpr int kDbMarks[] = {12, 6, 0, -3, -6, -10, -15, -20, -30, -40, -50, -60};
} // namespace metrics

// One type scale, one spacing scale and one control vocabulary for every
// surface. Page views (Settings, Saves, Routing, I/O) share the page header;
// the Mixer and Rack are full-bleed workspaces and keep their tighter inset,
// but they draw from the same fonts and control colours so a button or a
// caption never changes its look when it moves between tabs.
namespace ui {

inline constexpr float kTitlePt = 18.0f;   // page title
inline constexpr float kItemPt = 13.0f;    // row / strip title
inline constexpr float kSectionPt = 10.0f; // uppercase section / column caption
inline constexpr float kBodyPt = 12.0f;    // body and field text
inline constexpr float kCaptionPt = 11.0f; // secondary line under a control

// Spacing scale, 4 px base. One decision per relationship instead of a
// hand-picked number per row: rows inside a group sit kRowGap apart, a
// related block inside a panel is kSpace3 away, and separate control groups
// are kSectionGap apart. Page views draw every gap from these, so Settings
// and Patches share one density.
inline constexpr int kSpace1 = 4;
inline constexpr int kSpace2 = 8;
inline constexpr int kSpace3 = 16;
inline constexpr int kSpace4 = 24;
// Half-step for controls that sit inside a single row (adjacent combo boxes,
// routing chips). Dense strips use it instead of inventing a new number.
inline constexpr int kTightGap = 2;

inline constexpr int kPagePad = kSpace3;     // page inset for page views
inline constexpr int kHeaderH = 34;          // page title row
inline constexpr int kHeaderGap = kSpace3;   // title row to first section
inline constexpr int kSectionH = 16;         // section caption row
inline constexpr int kSectionGap = kSpace4;  // between control groups
inline constexpr int kRowGap = kSpace2;      // between controls on one row
inline constexpr int kStripW = 148;      // mixer strip, inputs and outputs alike
inline constexpr int kStripGap = 6;      // gutter between strips
inline constexpr int kStripInset = 4;    // left edge of the first strip
inline constexpr int kStripStep = kStripW + kStripGap;
inline constexpr int kControlH = 24;    // standard field / button height
inline constexpr int kMeasureW = 150;   // standard action button width
inline constexpr int kPanelPad = kSpace3;   // inset inside a captioned panel
inline constexpr int kLabelW = 104;     // label column shared by settings rows

inline juce::Font titleFont() {
    return juce::Font(juce::FontOptions(kTitlePt, juce::Font::bold));
}
inline juce::Font itemFont() {
    return juce::Font(juce::FontOptions(kItemPt, juce::Font::bold));
}
inline juce::Font sectionFont() {
    return juce::Font(juce::FontOptions(kSectionPt, juce::Font::bold));
}
inline juce::Font bodyFont() {
    return juce::Font(juce::FontOptions(kBodyPt));
}
inline juce::Font bodyBoldFont() {
    return juce::Font(juce::FontOptions(kBodyPt, juce::Font::bold));
}
inline juce::Font captionFont() {
    return juce::Font(juce::FontOptions(kCaptionPt));
}

// Numbers are data, not prose. dB, ms, Hz, frames and counts are set in the
// platform monospace face so a live value ("0.0 dB" -> "-12.5 dB") keeps every
// digit in place instead of shifting the text around it. Text keeps the sans
// face; only readouts, value boxes and axis labels use these.
// Courier New is the platform monospace default on Windows and reads as a
// typewriter next to the console's sans face, so prefer a modern fixed-width
// face when the machine has one.
inline const juce::String& numberTypefaceName() {
    static const juce::String name = [] {
        const auto installed = juce::Font::findAllTypefaceNames();
        for (const char* candidate : { "Cascadia Mono", "Consolas", "JetBrains Mono", "Menlo" })
            if (installed.contains(candidate)) return juce::String(candidate);
        return juce::Font::getDefaultMonospacedFontName();
    }();
    return name;
}
inline juce::Font numberFont(float heightPx) {
    return juce::Font(juce::FontOptions(numberTypefaceName(), heightPx, juce::Font::plain));
}
inline juce::Font numberBoldFont(float heightPx) {
    return juce::Font(juce::FontOptions(numberTypefaceName(), heightPx, juce::Font::bold));
}
inline juce::Font numberFont() { return numberFont(kBodyPt); }
inline juce::Font numberBoldFont() { return numberBoldFont(kBodyPt); }

// Recessed "glass" behind every curve, trace and effect picture.
inline juce::Colour displayColour() {
    return isLight() ? strip() : bg().darker(0.35f);
}
inline void drawDisplay(juce::Graphics& g, juce::Rectangle<float> bounds) {
    g.setColour(displayColour());
    g.fillRoundedRectangle(bounds, 4.0f);
    g.setColour(border());
    g.drawRoundedRectangle(bounds.reduced(0.5f), 4.0f, 1.0f);
}

// Panel fill + hairline, the console's only container treatment.
inline void drawPanel(juce::Graphics& g, juce::Rectangle<int> bounds,
                      juce::Colour fill = panel(), juce::Colour outline = border()) {
    g.setColour(fill);
    g.fillRoundedRectangle(bounds.toFloat(), 3.0f);
    g.setColour(outline);
    g.drawRoundedRectangle(bounds.toFloat().reduced(0.5f), 3.0f, 1.0f);
}

// Built-in window top bar: the same faceplate in every plugin window, with a
// lit lamp beside the title so the bar reads as one unit of hardware.
inline void drawWindowHeader(juce::Graphics& g, juce::Rectangle<int> bounds) {
    const auto plate = bounds.toFloat();
    g.setGradientFill(juce::ColourGradient::vertical(elevated(panel(), 0.16f), plate.getY(),
                                                     panel(), plate.getBottom()));
    g.fillRoundedRectangle(plate, 4.0f);
    g.setColour(border());
    g.drawRoundedRectangle(plate.reduced(0.5f), 4.0f, 1.0f);
    const auto lamp = juce::Rectangle<float>(7.0f, 7.0f)
                          .withCentre({ plate.getX() + 9.0f, plate.getCentreY() });
    g.setColour(green().withAlpha(0.22f));
    g.fillEllipse(lamp.expanded(3.0f));
    g.setColour(green());
    g.fillEllipse(lamp);
}

// Built-in window title: left-aligned, truncated with an ellipsis so a long
// title never overlaps the Enable button.
inline void styleTitleLabel(juce::Label& label) {
    label.setFont(juce::Font(juce::FontOptions(16.0f, juce::Font::bold)));
    label.setColour(juce::Label::textColourId, theme::text());
    label.setJustificationType(juce::Justification::centredLeft);
    label.setMinimumHorizontalScale(0.7f);
}

// Raised deck behind a window's controls: wraps whatever the given components
// cover, so the panel follows the layout instead of repeating its numbers.
// Shared rhythm for every floating effect editor: one gap between stacked
// sections and one height for a row of knobs, so the windows read as a set.
inline constexpr int kEffectInset = 8;
inline constexpr int kEffectGap = 8;
inline constexpr int kEffectDeckH = 132;

inline void drawDeck(juce::Graphics& g, const juce::Component& window,
                     std::initializer_list<const juce::Component*> controls,
                     juce::Rectangle<int> limit = {}) {
    juce::Rectangle<int> deck;
    for (const auto* control : controls)
        if (control->isVisible() && !control->getBounds().isEmpty())
            deck = deck.getUnion(window.getLocalArea(control, control->getLocalBounds()));
    if (deck.isEmpty()) return;
    // Height follows the knobs and the captions above them; width is always
    // the full content width, so every deck lines up with the graph and the
    // header whatever the knob count, and never touches the window border.
    auto inner = window.getLocalBounds().reduced(kEffectInset);
    // A window whose knobs share the width with another element (meters,
    // a graph above) passes the room the deck may use.
    if (!limit.isEmpty()) inner = inner.getIntersection(limit);
    deck = juce::Rectangle<int>(inner.getX(), deck.getY() - 18, inner.getWidth(), deck.getHeight() + 22)
               .getIntersection(inner);
    drawPanel(g, deck);
}

// One rotary-knob vocabulary for every built-in window, from the EQ knob
// look: per-knob fill colour, border outline, and a 72 px value box in 20 px
// with the same text colours. ValueEditSlider is declared in ValueEditSlider.h
// and styleSlider in each window, so the declaration is here and each window
// calls it with its own colours.
inline void styleWindowKnob(juce::Slider& slider, double min, double max, double step,
                            const juce::String& suffix, double resetValue,
                            juce::Colour fill) {
    slider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 72, 20);
    slider.setRange(min, max, step);
    slider.setTextValueSuffix(suffix);
    slider.setDoubleClickReturnValue(true, resetValue);
    slider.setColour(juce::Slider::rotarySliderFillColourId, fill);
    slider.setColour(juce::Slider::rotarySliderOutlineColourId, border());
    slider.setColour(juce::Slider::textBoxTextColourId, text());
    slider.setColour(juce::Slider::textBoxBackgroundColourId, control());
    slider.setColour(juce::Slider::textBoxOutlineColourId, line());
}

// Place one label + knob pair into a cell of a knob row. The label is 14 px
// tall (not 16) and the knob keeps a 6 px trim at the bottom, matching the
// EQ knob row, so every window's knob row reads at the same height.
inline void placeWindowKnob(juce::Rectangle<int> slot, juce::Label& label, juce::Slider& knob) {
    label.setBounds(slot.removeFromTop(14));
    auto knobArea = slot.withTrimmedBottom(6);
    const int knobWidth = juce::jmin(knobArea.getWidth(),
                                     juce::jmax(66, juce::roundToInt(knobArea.getWidth() * 0.8f)));
    knob.setBounds(knobArea.withSizeKeepingCentre(knobWidth, knobArea.getHeight()));
}

// Places knobs in equal slots across a row, each with the caption above it.
// The row is the deck's width, so a window with four knobs and one with ten
// share the same left and right edges.
inline void placeKnobRow(juce::Rectangle<int> row,
                         std::initializer_list<std::pair<juce::Label*, juce::Slider*>> knobs) {
    if (knobs.size() == 0) return;
    const int slotWidth = row.getWidth() / static_cast<int>(knobs.size());
    for (const auto& knob : knobs)
        placeWindowKnob(row.removeFromLeft(slotWidth), *knob.first, *knob.second);
}

// Uppercase caption that names a panel section (INPUTS, INSERTS, ROUND-TRIP).
inline void drawSectionCaption(juce::Graphics& g, juce::Rectangle<int> bounds,
                               const juce::String& text) {
    g.setColour(quietText(0.8f));
    g.setFont(sectionFont());
    g.drawText(text.toUpperCase(), bounds, juce::Justification::centredLeft, true);
}

inline void styleButton(juce::TextButton& button) {
    button.setColour(juce::TextButton::buttonColourId, control());
    button.setColour(juce::TextButton::buttonOnColourId, green());
    button.setColour(juce::TextButton::textColourOffId, theme::text());
    button.setColour(juce::TextButton::textColourOnId, onAccent(green()));
}

inline void styleCombo(juce::ComboBox& combo) {
    combo.setColour(juce::ComboBox::backgroundColourId, control());
    combo.setColour(juce::ComboBox::textColourId, theme::text());
    combo.setColour(juce::ComboBox::arrowColourId, dim());
    combo.setColour(juce::ComboBox::outlineColourId, border());
}

inline void styleToggle(juce::ToggleButton& toggle) {
    toggle.setColour(juce::ToggleButton::textColourId, theme::text());
    toggle.setColour(juce::ToggleButton::tickColourId, green());
    toggle.setColour(juce::ToggleButton::tickDisabledColourId, dim());
}

// Amber BETA tag that sits beside a section caption. Feature is usable, the
// behaviour is still settling, and the label says so instead of hiding it.
inline void styleBetaLabel(juce::Label& label) {
    label.setFont(juce::Font(juce::FontOptions(9.0f, juce::Font::bold)));
    label.setColour(juce::Label::textColourId, amber());
    label.setJustificationType(juce::Justification::centredLeft);
}

// Floating effect editors share one shell: same window size, same inset, same
// header row. A new effect window inherits the chrome instead of re-deriving
// it, and retuning the shell is one edit.
inline constexpr int kEffectWindowW = 860;
inline constexpr int kEffectWindowH = 560;
inline constexpr int kEffectPad = 8;
inline constexpr int kEffectHeaderH = 36;
inline constexpr int kEffectTitleW = 250;
inline constexpr int kEffectPresetW = 120;
inline constexpr int kEffectHeaderGap = 12;
inline constexpr int kEffectHeaderInset = 8;
inline constexpr int kEffectEnableW = 72;

struct EffectHeaderBounds {
    juce::Rectangle<int> title;
    juce::Rectangle<int> preset;
    juce::Rectangle<int> enable;
};

// Splits the top of an editor's padded area into its three header slots. The
// caller removes the header row from its own area first.
inline EffectHeaderBounds layoutEffectHeader(juce::Rectangle<int> header) {
    EffectHeaderBounds bounds;
    bounds.title = header.removeFromLeft(kEffectTitleW);
    // Keep the button pair off the bar's right edge; without this the preset
    // box sits flush against the panel border.
    header.removeFromRight(kEffectHeaderInset);
    // Buttons are inset from the bar's edges so they read as controls inside
    // the header rather than as blocks that fill it.
    bounds.preset = header.removeFromRight(kEffectPresetW).reduced(0, 4);
    header.removeFromRight(kEffectHeaderGap);
    bounds.enable = header.removeFromRight(kEffectEnableW).reduced(0, 4);
    return bounds;
}

// The app's main window registers itself here so floating editors and dialogs
// can follow the screen it is on. Without this the placement helpers fell back
// to the primary display, so on a second monitor every window opened on the
// main screen instead of over the app.
namespace detail {
inline juce::Component::SafePointer<juce::Component>& appWindowAnchorStorage() {
    static juce::Component::SafePointer<juce::Component> anchor;
    return anchor;
}
} // namespace detail

inline void setAppWindowAnchor(juce::Component* component) {
    detail::appWindowAnchorStorage() = component;
}

inline juce::Component* appWindowAnchor() {
    return detail::appWindowAnchorStorage().getComponent();
}

// Screen area of the app window, or empty when it is not visible. Falls back
// to the active top-level window for launch paths that have no main window.
inline juce::Rectangle<int> appWindowArea() {
    if (auto* anchor = appWindowAnchor(); anchor != nullptr && anchor->isShowing())
        return anchor->getScreenBounds();

    if (auto* active = juce::TopLevelWindow::getActiveTopLevelWindow();
        active != nullptr && active->isShowing())
        return active->getScreenBounds();

    return {};
}

// Usable area of the display holding the app window, then the display under
// the pointer, then the primary display.
inline juce::Rectangle<int> appDisplayArea() {
    auto& displays = juce::Desktop::getInstance().getDisplays();

    if (const auto area = appWindowArea(); !area.isEmpty())
        if (auto* display = displays.getDisplayForRect(area))
            return display->userBounds.toNearestInt();

    if (auto* display = displays.getDisplayForPoint(
            juce::Desktop::getInstance().getMousePosition().toFloat()))
        return display->userBounds.toNearestInt();

    if (auto* display = displays.getPrimaryDisplay())
        return display->userBounds.toNearestInt();

    return {};
}

// Requested size shrunk to a work area (placeWindowOverApp's margin).
inline juce::Point<int> fitSizeToDisplay(int width, int height, juce::Rectangle<int> display) {
    if (display.isEmpty()) return { width, height };
    return { juce::jmin(width, juce::jmax(160, display.getWidth() - 24)),
             juce::jmin(height, juce::jmax(120, display.getHeight() - 24)) };
}

// Bounds shrunk to the work area, then slid fully inside it.
inline juce::Rectangle<int> constrainToDisplayArea(juce::Rectangle<int> desired,
                                                   juce::Rectangle<int> display) {
    if (display.isEmpty() || desired.isEmpty()) return desired;
    return juce::Rectangle<int>(desired.getX(), desired.getY(),
                                juce::jmin(desired.getWidth(), display.getWidth()),
                                juce::jmin(desired.getHeight(), display.getHeight()))
        .constrainedWithin(display);
}

// Reachable from this display iff the title strip is fully on-screen
// vertically and title/body show at least the fit-size floors.
inline bool boundsRemainAccessible(juce::Rectangle<int> bounds, juce::Rectangle<int> display) {
    if (bounds.isEmpty() || display.isEmpty()) return false;
    constexpr int kTitleBarH = 32;
    const auto visible = bounds.getIntersection(display);
    const auto titleBar = bounds.withHeight(juce::jmin(kTitleBarH, bounds.getHeight()));
    const auto visibleTitleBar = titleBar.getIntersection(display);
    return visibleTitleBar.getHeight() == titleBar.getHeight()
        && visibleTitleBar.getWidth() >= 160
        && visible.getWidth() >= 160
        && visible.getHeight() >= 120;
}

// Bounds accepted by any display stay put (a spanning title may sit on the
// smaller-overlap screen); stranded bounds recover to the fallback display.
inline juce::Rectangle<int> recoverBoundsToDisplays(juce::Rectangle<int> desired,
                                                    const std::vector<juce::Rectangle<int>>& displays,
                                                    juce::Rectangle<int> fallbackDisplay) {
    if (desired.isEmpty()) return desired;
    for (const auto& display : displays)
        if (boundsRemainAccessible(desired, display)) return desired;
    const auto target = fallbackDisplay.isEmpty()
                            ? (displays.empty() ? juce::Rectangle<int>{} : displays.front())
                            : fallbackDisplay;
    return constrainToDisplayArea(desired, target);
}

inline juce::Rectangle<int> constrainToVisibleDisplay(juce::Rectangle<int> desired) {
    auto& displays = juce::Desktop::getInstance().getDisplays();
    std::vector<juce::Rectangle<int>> areas;
    areas.reserve(static_cast<size_t>(displays.displays.size()));
    for (const auto& display : displays.displays)
        areas.push_back(display.userBounds.toNearestInt());
    return recoverBoundsToDisplays(desired, areas, appDisplayArea());
}

// Where a floating window should be centred: over the app window when it is
// visible, clipped to its display so the window cannot open off-screen.
inline juce::Rectangle<int> floatingWindowArea() {
    const auto display = appDisplayArea();
    if (display.isEmpty()) return {};

    if (const auto window = appWindowArea(); !window.isEmpty())
        return window.constrainedWithin(display);

    return display;
}

// Centres a top-level window over the app window on the app's current display,
// sized down if it would not fit. Used by dialogs and floating editors.
inline void placeWindowOverApp(juce::TopLevelWindow& window, int width, int height,
                               int offsetX = 0, int offsetY = 0) {
    const auto display = appDisplayArea();
    const auto anchor = floatingWindowArea();
    if (display.isEmpty() || anchor.isEmpty()) {
        window.centreWithSize(width, height);
        return;
    }

    const auto size = fitSizeToDisplay(width, height, display);
    const auto bounds = juce::Rectangle<int>(size.x, size.y)
                            .withCentre(anchor.getCentre()
                                        + juce::Point<int>(offsetX, offsetY));
    window.setBounds(bounds.constrainedWithin(display));
}

// Places a floating effect window where the user can see it: centred over the
// app window, stepped down-right for each window already placed so two copies
// of the same editor do not land exactly on top of each other.
inline void placeEffectWindow(juce::TopLevelWindow& window, int width, int height) {
    static int opened = 0;
    constexpr int kStep = 24;
    constexpr int kCycle = 8;
    const int offset = (opened++ % kCycle) * kStep;
    placeWindowOverApp(window, width, height, offset, offset);
}

} // namespace ui

} // namespace theme