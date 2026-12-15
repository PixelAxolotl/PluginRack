#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "pluginrack/EffectPresets.h"

namespace pluginrack {

// A user preset is one small JSON file per effect family and name:
//   {"format":"pluginrack-effect-preset","version":1,"kind":"limiter",
//    "name":"My limiter","values":{"ceilingDb":-1.0,...}}
// The values are exactly the PresetValues of EffectPresets.h. Presets are
// never stored in scenes; only the parameters they write are.
inline constexpr int kUserPresetVersion = 1;
inline constexpr std::size_t kMaxPresetNameBytes = 48;
// A preset file is a few hundred bytes; anything bigger is not one.
inline constexpr std::size_t kMaxPresetFileBytes = 64 * 1024;
inline constexpr std::size_t kMaxPresetValueCount = 512;

struct UserPreset {
    PresetKind kind = PresetKind::Eq;
    std::string name;
    PresetValues values;
};

// Trims the name and rejects what cannot be a preset name: empty, longer than
// kMaxPresetNameBytes, or holding control characters. Returns nullopt then.
std::optional<std::string> normalizePresetName(std::string_view raw);

// True when the name is one the factory list (or the "Custom" label) already
// uses, ignoring case; a user preset may not take it.
bool isFactoryPresetName(PresetKind kind, std::string_view name);

// A file name (without extension) that is safe on Windows for any preset name:
// path and wildcard characters replaced, trailing dots and spaces dropped and
// reserved device names (CON, NUL, COM1...) prefixed. Names that differ only
// by case map to the same stem, as the file system treats them as one file.
std::string userPresetFileStem(std::string_view name);

std::string serializeUserPreset(const UserPreset& preset);

struct UserPresetParse {
    std::optional<UserPreset> preset;
    std::string error;
};

// Parses a preset file. Unknown top-level keys and non-numeric entries in the
// values are ignored; a wrong format tag, a newer version, a bad name, an
// unknown or mismatching kind, or values the scene validator would reject
// (out of range, non-finite, bad list sizes) fail with a message.
UserPresetParse parseUserPreset(std::string_view text,
                                std::optional<PresetKind> expectedKind = std::nullopt);

} // namespace pluginrack
