#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "pluginrack/Scene.h"

namespace pluginrack {

// One preset family per built-in editor. The dynamics effect is two families
// because a compressor and a gate share a struct but not a sensible preset.
enum class PresetKind {
    Eq,
    Compressor,
    Gate,
    Multiband,
    DeEsser,
    Limiter,
    FeedbackSuppressor,
    SpectralDenoiser,
    Generator,
    Delay,
    Reverb,
    Saturation
};

inline constexpr std::size_t kPresetKindCount = 12;

// Stable lowercase key used in preset file names and JSON ("eq", "compressor").
const char* presetKindKey(PresetKind kind) noexcept;
std::optional<PresetKind> presetKindFromKey(std::string_view key);

// The user-facing parameters of one effect as an ordered key/value list. Every
// value is a double: bools are 0/1, enums are their integer value, and lists
// (EQ bands, multiband bands) are flattened as "bandN.field" with a "bands"
// count. The list is the whole contract between presets, the UI and the JSON
// files, so the UI never needs to know an effect's struct.
//
// Never part of a preset: `id`, `bypassed` and (spectral denoiser) the learned
// noise profile, profile trim, FFT size and listen switch. Applying a preset
// leaves those alone.
using PresetValues = std::vector<std::pair<std::string, double>>;

struct FactoryPreset {
    std::string name;
    PresetValues values;
};

// Built-in presets for a family, "Default" first. The list is built once.
const std::vector<FactoryPreset>& factoryPresets(PresetKind kind);

// Which family an edited object belongs to.
PresetKind presetKindOf(const DynamicsEffect& effect) noexcept;
PresetKind presetKindOf(const std::vector<EqBand>& bands) noexcept;
PresetKind presetKindOf(const MultibandEffect&) noexcept;
PresetKind presetKindOf(const DeEsserEffect&) noexcept;
PresetKind presetKindOf(const LimiterEffect&) noexcept;
PresetKind presetKindOf(const FeedbackSuppressorEffect&) noexcept;
PresetKind presetKindOf(const SpectralDenoiserEffect&) noexcept;
PresetKind presetKindOf(const GeneratorEffect&) noexcept;
PresetKind presetKindOf(const DelayEffect&) noexcept;
PresetKind presetKindOf(const ReverbEffect&) noexcept;
PresetKind presetKindOf(const SaturationEffect&) noexcept;

// The current parameters of an effect.
PresetValues presetValues(const DynamicsEffect& effect);
PresetValues presetValues(const std::vector<EqBand>& bands);
PresetValues presetValues(const MultibandEffect& effect);
PresetValues presetValues(const DeEsserEffect& effect);
PresetValues presetValues(const LimiterEffect& effect);
PresetValues presetValues(const FeedbackSuppressorEffect& effect);
PresetValues presetValues(const SpectralDenoiserEffect& effect);
PresetValues presetValues(const GeneratorEffect& effect);
PresetValues presetValues(const DelayEffect& effect);
PresetValues presetValues(const ReverbEffect& effect);
PresetValues presetValues(const SaturationEffect& effect);

// Writes the listed values onto the effect. Keys the preset does not list keep
// their current value and unknown keys are ignored. Returns false and leaves
// the effect untouched when a value is not finite, an enum or list size is out
// of range, or the result would not pass the scene validator.
bool applyPresetValues(const PresetValues& values, DynamicsEffect& effect);
bool applyPresetValues(const PresetValues& values, std::vector<EqBand>& bands);
bool applyPresetValues(const PresetValues& values, MultibandEffect& effect);
bool applyPresetValues(const PresetValues& values, DeEsserEffect& effect);
bool applyPresetValues(const PresetValues& values, LimiterEffect& effect);
bool applyPresetValues(const PresetValues& values, FeedbackSuppressorEffect& effect);
bool applyPresetValues(const PresetValues& values, SpectralDenoiserEffect& effect);
bool applyPresetValues(const PresetValues& values, GeneratorEffect& effect);
bool applyPresetValues(const PresetValues& values, DelayEffect& effect);
bool applyPresetValues(const PresetValues& values, ReverbEffect& effect);
bool applyPresetValues(const PresetValues& values, SaturationEffect& effect);

// True when `values` would apply cleanly to a default effect of that family:
// the check the user-preset loader runs before it trusts a file.
bool presetValuesAreValid(PresetKind kind, const PresetValues& values);

// True when every key the preset lists matches the same key in `current`
// within a small tolerance. A preset that lists a key `current` lacks, or an
// empty preset, does not match.
bool presetValuesMatch(const PresetValues& preset, const PresetValues& current);

// Name of the first factory preset of the family that `current` matches.
std::optional<std::string> matchFactoryPreset(PresetKind kind, const PresetValues& current);

// Applies the factory preset with that name. False when there is no such
// preset or it does not apply.
template <typename Effect>
bool applyFactoryPreset(std::string_view name, Effect& effect) {
    for (const FactoryPreset& preset : factoryPresets(presetKindOf(effect))) {
        if (preset.name == name) return applyPresetValues(preset.values, effect);
    }
    return false;
}

} // namespace pluginrack
