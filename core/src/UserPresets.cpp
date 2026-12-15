#include "pluginrack/UserPresets.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>

#include <nlohmann/json.hpp>

namespace pluginrack {

namespace {

constexpr const char* kFormatTag = "pluginrack-effect-preset";

std::string lowerAscii(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool isBlank(char c) { return c == ' ' || c == '\t'; }

} // namespace

std::optional<std::string> normalizePresetName(std::string_view raw) {
    while (!raw.empty() && isBlank(raw.front())) raw.remove_prefix(1);
    while (!raw.empty() && isBlank(raw.back())) raw.remove_suffix(1);
    if (raw.empty() || raw.size() > kMaxPresetNameBytes) return std::nullopt;
    for (const char c : raw) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte == 0x7f) return std::nullopt;
    }
    return std::string(raw);
}

bool isFactoryPresetName(PresetKind kind, std::string_view name) {
    const std::string wanted = lowerAscii(name);
    if (wanted == "custom") return true;
    for (const FactoryPreset& preset : factoryPresets(kind))
        if (lowerAscii(preset.name) == wanted) return true;
    return false;
}

std::string userPresetFileStem(std::string_view name) {
    std::string stem;
    for (const char c : name) {
        const auto byte = static_cast<unsigned char>(c);
        const bool illegal = byte < 0x20 || byte == 0x7f || c == '<' || c == '>' || c == ':' ||
                             c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' || c == '*';
        stem.push_back(illegal ? '_' : static_cast<char>(std::tolower(byte)));
    }
    while (!stem.empty() && (stem.back() == '.' || stem.back() == ' ')) stem.pop_back();
    if (stem.empty()) stem = "_";
    // Device names are reserved with or without an extension.
    const std::string base = stem.substr(0, stem.find('.'));
    static constexpr std::array<const char*, 4> kDevices = {"con", "prn", "aux", "nul"};
    bool reserved = std::any_of(kDevices.begin(), kDevices.end(),
                                [&](const char* device) { return base == device; });
    if (base.size() == 4 && (base.compare(0, 3, "com") == 0 || base.compare(0, 3, "lpt") == 0) &&
        base[3] >= '1' && base[3] <= '9') {
        reserved = true;
    }
    if (reserved) stem.insert(stem.begin(), '_');
    return stem;
}

std::string serializeUserPreset(const UserPreset& preset) {
    nlohmann::json values = nlohmann::json::object();
    for (const auto& entry : preset.values) values[entry.first] = entry.second;
    nlohmann::json root = {{"format", kFormatTag},
                           {"version", kUserPresetVersion},
                           {"kind", presetKindKey(preset.kind)},
                           {"name", preset.name},
                           {"values", values}};
    return root.dump(2);
}

UserPresetParse parseUserPreset(std::string_view text, std::optional<PresetKind> expectedKind) {
    UserPresetParse result;
    const auto fail = [&result](const char* message) {
        result.preset.reset();
        result.error = message;
        return result;
    };
    if (text.size() > kMaxPresetFileBytes) return fail("preset file is too large");

    const nlohmann::json root = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (root.is_discarded() || !root.is_object()) return fail("not a JSON object");

    const auto format = root.find("format");
    if (format == root.end() || !format->is_string() || format->get<std::string>() != kFormatTag)
        return fail("not a PluginRack preset file");
    const auto version = root.find("version");
    if (version == root.end() || !version->is_number_integer()) return fail("missing version");
    if (version->get<long long>() < 1 || version->get<long long>() > kUserPresetVersion)
        return fail("unsupported preset version");

    const auto kindField = root.find("kind");
    if (kindField == root.end() || !kindField->is_string()) return fail("missing kind");
    const auto kind = presetKindFromKey(kindField->get<std::string>());
    if (!kind) return fail("unknown effect kind");
    if (expectedKind && *expectedKind != *kind) return fail("preset is for another effect");

    const auto nameField = root.find("name");
    if (nameField == root.end() || !nameField->is_string()) return fail("missing name");
    const auto name = normalizePresetName(nameField->get<std::string>());
    if (!name) return fail("invalid preset name");

    const auto valuesField = root.find("values");
    if (valuesField == root.end() || !valuesField->is_object()) return fail("missing values");
    if (valuesField->size() > kMaxPresetValueCount) return fail("too many values");

    UserPreset preset;
    preset.kind = *kind;
    preset.name = *name;
    for (auto it = valuesField->begin(); it != valuesField->end(); ++it) {
        if (it.value().is_number()) {
            const double number = it.value().get<double>();
            if (!std::isfinite(number)) return fail("a value is not finite");
            preset.values.emplace_back(it.key(), number);
        } else if (it.value().is_boolean()) {
            preset.values.emplace_back(it.key(), it.value().get<bool>() ? 1.0 : 0.0);
        }
    }
    if (preset.values.empty()) return fail("preset has no values");
    if (!presetValuesAreValid(preset.kind, preset.values)) return fail("values out of range");

    result.preset = std::move(preset);
    return result;
}

} // namespace pluginrack
