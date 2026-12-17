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
