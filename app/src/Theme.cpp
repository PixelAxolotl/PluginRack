#include "Theme.h"

#include "AppPaths.h"
#include "PlatformUi.h"

#include <algorithm>
#include <cmath>

namespace theme {
namespace {

Palette& activePaletteStorage() {
    static Palette palette = darkPalette();
    return palette;
}

float linearizeChannel(uint8_t c) {
    const float s = static_cast<float>(c) / 255.0f;
    return (s <= 0.03928f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

bool parseHexColour(const juce::String& raw, juce::Colour& out) {
    auto s = raw.trim();
    if (s.startsWithChar('#')) s = s.substring(1);
    if (s.length() == 6) s = "ff" + s;
    if (s.length() != 8 || !s.containsOnly("0123456789abcdefABCDEF")) return false;
    out = juce::Colour::fromString(s);
    return true;
}

juce::String toHexRgb(juce::Colour c) {
    const auto hex = c.toDisplayString(c.getAlpha() < 255);
    return "#" + hex.toLowerCase();
}

struct ColourField {
    const char* key;
    juce::Colour Palette::* member;
};

constexpr ColourField kColourFields[] = {
    { "bg",        &Palette::bg },
    { "panel",     &Palette::panel },
    { "strip",     &Palette::strip },
    { "control",   &Palette::control },
    { "border",    &Palette::border },
    { "line",      &Palette::line },
    { "text",      &Palette::text },
    { "dim",       &Palette::dim },
    { "green",     &Palette::green },
    { "deepGreen", &Palette::deepGreen },
    { "red",       &Palette::red },
    { "amber",     &Palette::amber },
    { "orange",    &Palette::orange },
    { "cyan",      &Palette::cyan },
    { "blue",      &Palette::blue },
    { "violet",    &Palette::violet },
    { "pink",      &Palette::pink },
};

} // namespace

Palette darkPalette() {
    Palette p;
    p.isLight   = false;
    p.bg        = juce::Colour(0xff171513);
    p.panel     = juce::Colour(0xff201e1b);
    p.strip     = juce::Colour(0xff272421);
    p.control   = juce::Colour(0xff322e2a);
    p.border    = juce::Colour(0xff46403a);
    p.line      = juce::Colour(0xff5d554d);
    p.text      = juce::Colour(0xffede8e0);
    p.dim       = juce::Colour(0xffa8a095);
    p.green     = juce::Colour(0xffa9d94a);
    p.deepGreen = juce::Colour(0xff6f9630);
    p.red       = juce::Colour(0xfff25a45);
    p.amber     = juce::Colour(0xfff2ae32);
    p.orange    = juce::Colour(0xffea822e);
    p.cyan      = juce::Colour(0xff62c2c4);
    p.blue      = juce::Colour(0xff74aade);
    p.violet    = juce::Colour(0xffad94e8);
    p.pink      = juce::Colour(0xffe283b0);
    return p;
}

Palette lightPalette() {
    Palette p;
    p.isLight   = true;
    p.bg        = juce::Colour(0xffeeece8);
    p.panel     = juce::Colour(0xfff8f7f4);
    p.strip     = juce::Colour(0xfffffefb);
    p.control   = juce::Colour(0xffe6e3dd);
    p.border    = juce::Colour(0xffcbc6bd);
    p.line      = juce::Colour(0xff746d62);
    p.text      = juce::Colour(0xff1c1915);
    p.dim       = juce::Colour(0xff4f4940);
    p.green     = juce::Colour(0xff3b6406);
    p.deepGreen = juce::Colour(0xff325505);
    p.red       = juce::Colour(0xffb3152f);
    p.amber     = juce::Colour(0xff7d4b00);
    p.orange    = juce::Colour(0xff984200);
    p.cyan      = juce::Colour(0xff065f6e);
    p.blue      = juce::Colour(0xff025d8f);
    p.violet    = juce::Colour(0xff6428cc);
    p.pink      = juce::Colour(0xffab175c);
    return p;
}

const Palette& active() {
    return activePaletteStorage();
}

void setActivePalette(const Palette& palette) {
    activePaletteStorage() = palette;
}

float relativeLuminance(juce::Colour colour) {
    return 0.2126f * linearizeChannel(colour.getRed())
         + 0.7152f * linearizeChannel(colour.getGreen())
         + 0.0722f * linearizeChannel(colour.getBlue());
}

float contrastRatio(juce::Colour a, juce::Colour b) {
    const float la = relativeLuminance(a);
    const float lb = relativeLuminance(b);
    const float hi = juce::jmax(la, lb);
    const float lo = juce::jmin(la, lb);
    return (hi + 0.05f) / (lo + 0.05f);
}

juce::Colour onAccent(juce::Colour background) {
    const juce::Colour darkInk(0xff0a0c0e);
    const juce::Colour lightInk(0xffffffff);
    return (contrastRatio(background, darkInk) >= contrastRatio(background, lightInk))
               ? darkInk
               : lightInk;
}

juce::File themesDirectory() {
    return appPaths::file("themes");
}

ParseResult parseThemeJson(const juce::String& jsonText, const juce::String& fallbackName) {
    ParseResult result;
    result.name = fallbackName;

    juce::var parsed;
    const auto parseErr = juce::JSON::parse(jsonText, parsed);
    if (parseErr.failed() || !parsed.isObject()) {
        result.ok = false;
        result.palette = darkPalette();
        result.warning = parseErr.failed()
                             ? ("Invalid theme JSON: " + parseErr.getErrorMessage())
                             : "Invalid theme JSON: root value must be an object.";
        return result;
    }

    auto* root = parsed.getDynamicObject();
    const auto baseStr = root->getProperty("base").toString().trim().toLowerCase();
    result.palette = (baseStr == "light") ? lightPalette() : darkPalette();

    if (root->hasProperty("isLight") && root->getProperty("isLight").isBool())
        result.palette.isLight = static_cast<bool>(root->getProperty("isLight"));

    if (root->hasProperty("name")) {
        const auto n = root->getProperty("name").toString().trim();
        if (n.isNotEmpty()) result.name = n;
    }

    juce::StringArray skippedKeys;
    if (root->hasProperty("colors")) {
        const auto colorsVar = root->getProperty("colors");
        if (auto* colorsObj = colorsVar.getDynamicObject()) {
            for (const auto& field : kColourFields) {
                if (!colorsObj->hasProperty(field.key)) continue;
                const auto valStr = colorsObj->getProperty(field.key).toString();
                juce::Colour parsedColour;
                if (parseHexColour(valStr, parsedColour)) {
                    result.palette.*(field.member) = parsedColour;
                } else {
                    skippedKeys.add(field.key);
                }
            }
        } else {
            result.warning = "\"colors\" must be an object; inherited base palette.";
        }
    }

    if (!skippedKeys.isEmpty()) {
        result.warning = "Skipped invalid colour value(s) for: "
                         + skippedKeys.joinIntoString(", ") + ".";
    }

    result.ok = true;
    return result;
}

juce::String serializeThemeJson(const Palette& palette, const juce::String& name) {
    auto root = std::make_unique<juce::DynamicObject>();
    root->setProperty("name", name.isNotEmpty() ? name : juce::String("Custom Theme"));
    root->setProperty("base", palette.isLight ? "light" : "dark");
    root->setProperty("isLight", palette.isLight);

    auto colors = std::make_unique<juce::DynamicObject>();
    for (const auto& field : kColourFields)
        colors->setProperty(field.key, toHexRgb(palette.*(field.member)));
    root->setProperty("colors", juce::var(colors.release()));

    return juce::JSON::toString(juce::var(root.release()), false);
}

std::vector<ThemeInfo> discoverThemes(const juce::File& dir) {
    std::vector<ThemeInfo> list;
    list.push_back({ kDarkId, "Dark", {}, true });
    list.push_back({ kLightId, "Light", {}, true });
    list.push_back({ kSystemId, juce::String(platform_ui::followSystemThemeLabel()), {}, true });

    if (!dir.isDirectory()) return list;

    auto files = dir.findChildFiles(juce::File::findFiles, false, "*.json");
    std::sort(files.begin(), files.end(), [](const juce::File& a, const juce::File& b) {
        return a.getFileName().compareIgnoreCase(b.getFileName()) < 0;
    });

    for (const auto& file : files) {
        const auto stem = file.getFileNameWithoutExtension();
        if (stem.isEmpty()) continue;

        juce::String displayName = stem;
        const auto parsed = parseThemeJson(file.loadFileAsString(), stem);
        if (parsed.ok && parsed.name.isNotEmpty())
            displayName = parsed.name;

        list.push_back({ juce::String(kCustomPrefix) + stem, displayName, file, false });
    }
    return list;
}

ApplyResult loadAndApplyTheme(const juce::String& themeId, bool systemIsLight,
                              const juce::File& dir) {
    ApplyResult res;
    res.requestedId = themeId.isNotEmpty() ? themeId : juce::String(kDarkId);

    if (res.requestedId == kDarkId) {
        setActivePalette(darkPalette());
        res.resolvedId = kDarkId;
        return res;
    }

    if (res.requestedId == kLightId) {
        setActivePalette(lightPalette());
        res.resolvedId = kLightId;
        return res;
    }

    if (res.requestedId == kSystemId) {
        setActivePalette(systemIsLight ? lightPalette() : darkPalette());
        res.resolvedId = kSystemId;
        return res;
    }

    if (res.requestedId.startsWith(kCustomPrefix)) {
        const auto stem = res.requestedId.substring(static_cast<int>(std::strlen(kCustomPrefix)));
        const auto file = dir.getChildFile(stem + ".json");
        if (!file.existsAsFile()) {
            setActivePalette(darkPalette());
            res.resolvedId = kDarkId;
            res.fellBackToDark = true;
            res.warning = "Custom theme \"" + stem + ".json\" was not found; fell back to Dark.";
            return res;
        }

        const auto parsed = parseThemeJson(file.loadFileAsString(), stem);
        if (!parsed.ok) {
            setActivePalette(darkPalette());
            res.resolvedId = kDarkId;
            res.fellBackToDark = true;
            res.warning = "Could not load \"" + file.getFileName() + "\" (" + parsed.warning
                          + "); fell back to Dark.";
            return res;
        }

        setActivePalette(parsed.palette);
        res.resolvedId = res.requestedId;
        res.warning = parsed.warning;
        return res;
    }

    setActivePalette(darkPalette());
    res.resolvedId = kDarkId;
    res.fellBackToDark = true;
    res.warning = "Unknown theme \"" + res.requestedId + "\"; fell back to Dark.";
    return res;
}

} // namespace theme
