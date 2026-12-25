#include <catch2/catch_test_macros.hpp>

#include "Theme.h"

namespace {

struct ScopedTempDir {
    juce::File dir;
    ScopedTempDir() {
        dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                  .getChildFile("pluginrack_theme_test_" + juce::Uuid().toString());
        dir.createDirectory();
    }
    ~ScopedTempDir() { dir.deleteRecursively(); }
};

struct RestoreDarkTheme {
    ~RestoreDarkTheme() { theme::setActivePalette(theme::darkPalette()); }
};

} // namespace

TEST_CASE("Built-in dark and light palettes satisfy text contrast floor", "[theme]") {
    const auto dark = theme::darkPalette();
    const auto light = theme::lightPalette();

    REQUIRE_FALSE(dark.isLight);
    REQUIRE(light.isLight);

    // Primary text against bg, panel, strip, and control must exceed WCAG AA (4.5:1).
    REQUIRE(theme::contrastRatio(dark.text, dark.bg) >= 4.5f);
    REQUIRE(theme::contrastRatio(dark.text, dark.panel) >= 4.5f);
    REQUIRE(theme::contrastRatio(dark.text, dark.strip) >= 4.5f);
    REQUIRE(theme::contrastRatio(dark.text, dark.control) >= 4.5f);

    REQUIRE(theme::contrastRatio(light.text, light.bg) >= 4.5f);
    REQUIRE(theme::contrastRatio(light.text, light.panel) >= 4.5f);
    REQUIRE(theme::contrastRatio(light.text, light.strip) >= 4.5f);
    REQUIRE(theme::contrastRatio(light.text, light.control) >= 4.5f);

    // Secondary/dim text against main surfaces must also stay >= 4.5:1.
    REQUIRE(theme::contrastRatio(dark.dim, dark.bg) >= 4.5f);
    REQUIRE(theme::contrastRatio(dark.dim, dark.strip) >= 4.5f);
    REQUIRE(theme::contrastRatio(light.dim, light.bg) >= 4.5f);
    REQUIRE(theme::contrastRatio(light.dim, light.strip) >= 4.5f);
}

TEST_CASE("onAccent picks readable ink for both bright and dark accents", "[theme]") {
    const auto onBrightGreen = theme::onAccent(theme::darkPalette().green);
    const auto onDeepViolet = theme::onAccent(theme::lightPalette().violet);

    REQUIRE(theme::contrastRatio(theme::darkPalette().green, onBrightGreen) >= 4.5f);
    REQUIRE(theme::contrastRatio(theme::lightPalette().violet, onDeepViolet) >= 4.5f);
}

TEST_CASE("parseThemeJson inherits base palette and ignores unknown keys", "[theme]") {
    const juce::String json = R"({
        "name": "Warm Studio",
        "base": "light",
        "futureField": 123,
        "colors": {
            "bg": "#f5f0e8",
            "green": "#118855",
            "unknownToken": "#123456"
        }
    })";

    const auto parsed = theme::parseThemeJson(json, "fallback");
    REQUIRE(parsed.ok);
    REQUIRE(parsed.warning.isEmpty());
    REQUIRE(parsed.name == "Warm Studio");
    REQUIRE(parsed.palette.isLight);
    REQUIRE(parsed.palette.bg == juce::Colour(0xfff5f0e8));
    REQUIRE(parsed.palette.green == juce::Colour(0xff118855));
    // Unspecified token inherits from light base.
    REQUIRE(parsed.palette.panel == theme::lightPalette().panel);
}

TEST_CASE("parseThemeJson skips malformed hex values with a warning", "[theme]") {
    const juce::String json = R"({
        "name": "Partial",
        "base": "dark",
        "colors": {
            "bg": "not-a-color",
            "cyan": "#22ccdd"
        }
    })";

    const auto parsed = theme::parseThemeJson(json, "partial");
    REQUIRE(parsed.ok);
    REQUIRE(parsed.warning.contains("bg"));
    REQUIRE(parsed.palette.bg == theme::darkPalette().bg);
    REQUIRE(parsed.palette.cyan == juce::Colour(0xff22ccdd));
}

TEST_CASE("serializeThemeJson round-trips cleanly", "[theme]") {
    const auto light = theme::lightPalette();
    const auto json = theme::serializeThemeJson(light, "Exported Light");
    const auto parsed = theme::parseThemeJson(json, "fallback");

    REQUIRE(parsed.ok);
    REQUIRE(parsed.name == "Exported Light");
    REQUIRE(parsed.palette.isLight == light.isLight);
    REQUIRE(parsed.palette.bg == light.bg);
    REQUIRE(parsed.palette.green == light.green);
    REQUIRE(parsed.palette.text == light.text);
}

TEST_CASE("loadAndApplyTheme handles built-ins, custom files, and graceful fallback", "[theme]") {
    RestoreDarkTheme guard;
    ScopedTempDir tmp;

    tmp.dir.getChildFile("warm.json")
        .replaceWithText(R"({"name":"Warm","base":"dark","colors":{"bg":"#11100f"}})");
    tmp.dir.getChildFile("broken.json").replaceWithText("{ invalid json");

    const auto themes = theme::discoverThemes(tmp.dir);
    REQUIRE(themes.size() == 5); // 3 built-in + 2 files

    // Follow system switches based on systemIsLight.
    auto sysLight = theme::loadAndApplyTheme(theme::kSystemId, true, tmp.dir);
    REQUIRE(sysLight.resolvedId == theme::kSystemId);
    REQUIRE(theme::isLight());

    auto sysDark = theme::loadAndApplyTheme(theme::kSystemId, false, tmp.dir);
    REQUIRE_FALSE(theme::isLight());

    // Valid custom theme applies overrides.
    auto warm = theme::loadAndApplyTheme("custom:warm", false, tmp.dir);
    REQUIRE_FALSE(warm.fellBackToDark);
    REQUIRE(warm.warning.isEmpty());
    REQUIRE(theme::bg() == juce::Colour(0xff11100f));

    // Broken custom JSON falls back to Dark with warning.
    auto broken = theme::loadAndApplyTheme("custom:broken", true, tmp.dir);
    REQUIRE(broken.fellBackToDark);
    REQUIRE(broken.resolvedId == theme::kDarkId);
    REQUIRE(broken.warning.isNotEmpty());
    REQUIRE(theme::bg() == theme::darkPalette().bg);

    // Missing custom file falls back to Dark with warning.
    auto missing = theme::loadAndApplyTheme("custom:does_not_exist", true, tmp.dir);
    REQUIRE(missing.fellBackToDark);
    REQUIRE(missing.resolvedId == theme::kDarkId);
    REQUIRE(missing.warning.isNotEmpty());
}

TEST_CASE("Light theme text and accents meet WCAG AA on every surface", "[theme]") {
    RestoreDarkTheme guard;
    theme::setActivePalette(theme::lightPalette());
    const auto p = theme::lightPalette();

    // recessed(bg) is the darkest surface any light-theme text sits on.
    const juce::Colour surfaces[] = { p.bg, p.panel, p.strip, p.control,
                                      theme::recessed(p.bg, 0.16f) };
    const juce::Colour inks[] = { p.text, theme::quietText(0.8f), p.green, p.deepGreen,
                                  p.red, p.amber, p.orange, p.cyan, p.blue,
                                  p.violet, p.pink };
    for (const auto surface : surfaces)
        for (const auto ink : inks) {
            CAPTURE(surface.toString(), ink.toString());
            CHECK(theme::contrastRatio(ink, surface) >= 4.5f);
        }

    // Lit buttons: the ink chosen for each accent fill.
    for (const auto ink : inks) {
        CAPTURE(ink.toString());
        CHECK(theme::contrastRatio(ink, theme::onAccent(ink)) >= 4.5f);
    }

    // Channel colours name strips and patch cards.
    for (const float hue : theme::stripHues()) {
        CAPTURE(hue);
        CHECK(theme::contrastRatio(theme::stripColour(hue), p.strip) >= 4.5f);
        CHECK(theme::contrastRatio(theme::stripColour(hue), p.bg) >= 4.5f);
    }
}

TEST_CASE("constrainToDisplayArea keeps visible bounds unchanged", "[theme]") {
    const juce::Rectangle<int> display(0, 0, 1920, 1040);
    const auto fitted = theme::ui::constrainToDisplayArea(juce::Rectangle<int>(100, 100, 1200, 800),
                                                          display);
    REQUIRE(fitted.getX() == 100);
    REQUIRE(fitted.getY() == 100);
    REQUIRE(fitted.getWidth() == 1200);
    REQUIRE(fitted.getHeight() == 800);

    // The same bounds on a still-attached secondary display stay put.
    const juce::Rectangle<int> second(1920, 0, 1920, 1080);
    const auto onSecond = theme::ui::constrainToDisplayArea(
        juce::Rectangle<int>(2000, 50, 1200, 800), second);
    REQUIRE(onSecond.getX() == 2000);
    REQUIRE(onSecond.getY() == 50);
    REQUIRE(onSecond.getWidth() == 1200);
    REQUIRE(onSecond.getHeight() == 800);
}

TEST_CASE("constrainToDisplayArea recovers bounds from unplugged displays", "[theme]") {
    const juce::Rectangle<int> display(0, 0, 1920, 1040);
    const juce::Rectangle<int> cases[] = {
        juce::Rectangle<int>(3000, 200, 1200, 800),  // wholly on a removed display to the right
        juce::Rectangle<int>(-1400, 0, 1200, 800),   // wholly on a removed display to the left
        juce::Rectangle<int>(1500, 900, 800, 600),   // straddling the right/bottom edges
        juce::Rectangle<int>(100, 100, 3000, 2000),  // larger than the remaining display
    };
    for (const auto desired : cases) {
        CAPTURE(desired.getX(), desired.getY(), desired.getWidth(), desired.getHeight());
        const auto fitted = theme::ui::constrainToDisplayArea(desired, display);
        REQUIRE_FALSE(fitted.isEmpty());
        REQUIRE(fitted.getX() >= display.getX());
        REQUIRE(fitted.getY() >= display.getY());
        REQUIRE(fitted.getRight() <= display.getRight());
        REQUIRE(fitted.getBottom() <= display.getBottom());
        REQUIRE(fitted.getWidth() == juce::jmin(desired.getWidth(), display.getWidth()));
        REQUIRE(fitted.getHeight() == juce::jmin(desired.getHeight(), display.getHeight()));
    }

    // Wholly off-screen bounds keep their size and land flush inside.
    const auto recovered = theme::ui::constrainToDisplayArea(
        juce::Rectangle<int>(3000, 200, 1200, 800), display);
    REQUIRE(recovered.getX() == 720);
    REQUIRE(recovered.getY() == 200);
    REQUIRE(recovered.getWidth() == 1200);
    REQUIRE(recovered.getHeight() == 800);
}

TEST_CASE("constrainToDisplayArea leaves bounds alone without a display", "[theme]") {
    const juce::Rectangle<int> desired(3000, 0, 800, 600);
    const auto fitted = theme::ui::constrainToDisplayArea(desired, {});
    REQUIRE(fitted.getX() == desired.getX());
    REQUIRE(fitted.getY() == desired.getY());
    REQUIRE(fitted.getWidth() == desired.getWidth());
    REQUIRE(fitted.getHeight() == desired.getHeight());
    REQUIRE(theme::ui::constrainToDisplayArea(juce::Rectangle<int>(0, 0, 0, 0),
                                              juce::Rectangle<int>(0, 0, 1920, 1080))
                .isEmpty());
}

TEST_CASE("fitSizeToDisplay shrinks preferred and minimum sizes to smaller work areas", "[theme]") {
    const auto large = theme::ui::fitSizeToDisplay(1600, 900, juce::Rectangle<int>(0, 0, 1920, 1080));
    REQUIRE(large.x == 1600);
    REQUIRE(large.y == 900);

    const auto small = theme::ui::fitSizeToDisplay(1600, 900, juce::Rectangle<int>(0, 0, 1366, 728));
    REQUIRE(small.x == 1342);
    REQUIRE(small.y == 704);

    // The nominal 1180x700 minimum must come down on a shorter work area.
    const auto mins = theme::ui::fitSizeToDisplay(1180, 700, juce::Rectangle<int>(0, 0, 1280, 680));
    REQUIRE(mins.x == 1180);
    REQUIRE(mins.y == 656);

    const auto tiny = theme::ui::fitSizeToDisplay(1180, 700, juce::Rectangle<int>(0, 0, 800, 500));
    REQUIRE(tiny.x == 776);
    REQUIRE(tiny.y == 476);

    const auto noDisplay = theme::ui::fitSizeToDisplay(1600, 900, {});
    REQUIRE(noDisplay.x == 1600);
    REQUIRE(noDisplay.y == 900);
}

TEST_CASE("boundsRemainAccessible accepts spanning windows with a reachable title bar", "[theme]") {
    const juce::Rectangle<int> left(0, 0, 1920, 1040);
    const juce::Rectangle<int> right(1920, 0, 1920, 1080);

    // Spans the seam: 420 px of title bar/body on the left display, rest right.
    const juce::Rectangle<int> spanning(1500, 100, 1200, 900);
    REQUIRE(theme::ui::boundsRemainAccessible(spanning, left));
    REQUIRE(theme::ui::boundsRemainAccessible(spanning, right));

    // Exactly the 160 px title/body floor on this display still counts.
    REQUIRE(theme::ui::boundsRemainAccessible(juce::Rectangle<int>(1760, 100, 1200, 900), left));

    // Title bar clipped above the work area: body shows, nothing to grab.
    REQUIRE_FALSE(theme::ui::boundsRemainAccessible(juce::Rectangle<int>(100, -20, 1200, 800), left));

    // Only a sliver of title bar/body on this display.
    REQUIRE_FALSE(theme::ui::boundsRemainAccessible(juce::Rectangle<int>(1850, 100, 1200, 900), left));

    // Wholly on a display that is gone: no intersection at all.
    REQUIRE_FALSE(theme::ui::boundsRemainAccessible(juce::Rectangle<int>(4000, 100, 1200, 900), left));
    REQUIRE_FALSE(theme::ui::boundsRemainAccessible(spanning, {}));
}

TEST_CASE("recoverBoundsToDisplays leaves spanning windows alone and rescues stranded ones", "[theme]") {
    const juce::Rectangle<int> left(0, 0, 1920, 1040);
    const juce::Rectangle<int> right(1920, 0, 1920, 1080);
    const std::vector<juce::Rectangle<int>> displays{ left, right };

    const juce::Rectangle<int> spanning(1500, 100, 1200, 900);
    const auto kept = theme::ui::recoverBoundsToDisplays(spanning, displays, left);
    REQUIRE(kept.getX() == 1500);
    REQUIRE(kept.getY() == 100);
    REQUIRE(kept.getWidth() == 1200);
    REQUIRE(kept.getHeight() == 900);

    // No intersection anywhere: rescued fully inside the fallback display.
    const juce::Rectangle<int> stranded(5000, 50, 1000, 700);
    const auto rescued = theme::ui::recoverBoundsToDisplays(stranded, displays, right);
    REQUIRE(rescued.getX() == 2840);
    REQUIRE(rescued.getY() == 50);
    REQUIRE(rescued.getWidth() == 1000);
    REQUIRE(rescued.getHeight() == 700);
    REQUIRE(rescued.getX() >= right.getX());
    REQUIRE(rescued.getRight() <= right.getRight());
    REQUIRE(rescued.getBottom() <= right.getBottom());

    // Title-bar-clipped bounds are stranded too, even with body visible.
    const auto clipped = theme::ui::recoverBoundsToDisplays(
        juce::Rectangle<int>(100, -20, 1200, 800), displays, left);
    REQUIRE(clipped.getY() == 0);

    // No fallback: constrain onto the first display.
    const auto ontoLeft = theme::ui::recoverBoundsToDisplays(stranded, displays, {});
    REQUIRE(ontoLeft.getX() >= left.getX());
    REQUIRE(ontoLeft.getRight() <= left.getRight());
    REQUIRE(ontoLeft.getBottom() <= left.getBottom());

    // No displays at all: bounds pass through untouched.
    const auto untouched = theme::ui::recoverBoundsToDisplays(stranded, {}, {});
    REQUIRE(untouched.getX() == stranded.getX());
    REQUIRE(untouched.getWidth() == stranded.getWidth());
}

TEST_CASE("recoverBoundsToDisplays preserves stacked windows whose title is on the smaller overlap", "[theme]") {
    // Stacked layout: top display above the primary. The window's title bar
    // (y -200..-168) sits only on the top display, while most of its body
    // (1040x1200 of 1400x1200) lies on the bottom display, so a
    // largest-overlap-only check against the bottom display would move it.
    const juce::Rectangle<int> bottom(0, 0, 1920, 1040);
    const juce::Rectangle<int> top(0, -1080, 1920, 1080);
    const juce::Rectangle<int> bounds(100, -200, 1200, 1400);

    REQUIRE_FALSE(theme::ui::boundsRemainAccessible(bounds, bottom));
    REQUIRE(theme::ui::boundsRemainAccessible(bounds, top));

    const std::vector<juce::Rectangle<int>> displays{ bottom, top };
    const auto kept = theme::ui::recoverBoundsToDisplays(bounds, displays, bottom);
    REQUIRE(kept.getX() == bounds.getX());
    REQUIRE(kept.getY() == bounds.getY());
    REQUIRE(kept.getWidth() == bounds.getWidth());
    REQUIRE(kept.getHeight() == bounds.getHeight());
}
