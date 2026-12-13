#include "Theme.h"

#include "AppPaths.h"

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
    p.bg        = juce::Colour(0xff0a0c0e);
    p.panel     = juce::Colour(0xff15181b);
    p.strip     = juce::Colour(0xff1c1f22);
    p.control   = juce::Colour(0xff25292d);
    p.border    = juce::Colour(0xff34393f);
    p.line      = juce::Colour(0xff4a5057);
    p.text      = juce::Colour(0xffe8e8e8);
    p.dim       = juce::Colour(0xff9a9a9a);
    p.green     = juce::Colour(0xff2ee6a8);
    p.deepGreen = juce::Colour(0xff1f9d73);
    p.red       = juce::Colour(0xffff2d55);
    p.amber     = juce::Colour(0xffffa500);
    p.orange    = juce::Colour(0xffff8c00);
    p.cyan      = juce::Colour(0xff14b8d4);
    p.blue      = juce::Colour(0xff38bdf8);
    p.violet    = juce::Colour(0xffa855f7);
    p.pink      = juce::Colour(0xffec4899);
    return p;
}

Palette lightPalette() {
    Palette p;
    p.isLight   = true;
    p.bg        = juce::Colour(0xffeef1f4);
    p.panel     = juce::Colour(0xfff8f9fb);
    p.strip     = juce::Colour(0xffffffff);
    p.control   = juce::Colour(0xffe3e8ee);
    p.border    = juce::Colour(0xffc7d0d9);
    p.line      = juce::Colour(0xff8b97a4);
    p.text      = juce::Colour(0xff14191f);
    p.dim       = juce::Colour(0xff525d68);
    p.green     = juce::Colour(0xff0c8a62);
    p.deepGreen = juce::Colour(0xff0a7654);
    p.red       = juce::Colour(0xffd92647);
    p.amber     = juce::Colour(0xffb86e00);
    p.orange    = juce::Colour(0xffc25900);
    p.cyan      = juce::Colour(0xff0c8599);
    p.blue      = juce::Colour(0xff0284c7);
    p.violet    = juce::Colour(0xff7c3aed);
    p.pink      = juce::Colour(0xffdb2777);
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
    list.push_back({ kSystemId, "Follow Windows System", {}, true });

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
