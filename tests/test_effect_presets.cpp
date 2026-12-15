#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "pluginrack/EffectPresets.h"
#include "pluginrack/SceneValidator.h"
#include "pluginrack/UserPresets.h"

using namespace pluginrack;

namespace {

Scene sceneWith() {
    Scene scene;
    scene.schemaVersion = kSchemaVersion;
    scene.name = "presets";
    Channel channel;
    channel.id = 1;
    channel.name = "mic";
    channel.effects.clear();
    scene.channels.push_back(channel);
    Output output;
    output.id = 1;
    output.name = "main";
    scene.outputs.push_back(output);
    Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);
    return scene;
}

std::string errorsOf(const Scene& scene) {
    std::string text;
    for (const auto& error : validate(scene)) text += error.message + "; ";
    return text;
}

// Runs every factory preset of a family against `base` (a default effect with
// a non-zero id and bypass on): each must apply, keep id and bypass, pass the
// scene validator, and match itself again afterwards.
template <typename Effect, typename Place>
void checkFamily(PresetKind kind, const Effect& base, Place place) {
    const auto& presets = factoryPresets(kind);
    REQUIRE(presets.size() >= 2);
    REQUIRE(presets.front().name == "Default");

    std::set<std::string> names;
    for (const auto& preset : presets) {
        INFO(presetKindKey(kind) << " / " << preset.name);
        REQUIRE(!preset.name.empty());
        REQUIRE(names.insert(preset.name).second);
        REQUIRE(!preset.values.empty());

        Effect effect = base;
        REQUIRE(applyFactoryPreset(preset.name, effect));
        REQUIRE(effect.id == base.id);
        REQUIRE(effect.bypassed == base.bypassed);

        Scene scene = sceneWith();
        place(scene.channels[0], effect);
        INFO(errorsOf(scene));
        REQUIRE(validate(scene).empty());

        REQUIRE(presetValuesMatch(preset.values, presetValues(effect)));
        REQUIRE(matchFactoryPreset(kind, presetValues(effect)).has_value());
    }
    REQUIRE(names.size() == presets.size());
}

// "Default" restores every preset-owned field of an edited effect.
template <typename Effect>
void checkDefaultRestores(PresetKind kind, const Effect& defaults) {
    const auto& presets = factoryPresets(kind);
    Effect effect = defaults;
    REQUIRE(applyFactoryPreset(presets.back().name, effect));
    REQUIRE(applyFactoryPreset("Default", effect));
    REQUIRE(effect == defaults);
    REQUIRE(presetValues(effect) == presetValues(defaults));
}

DynamicsEffect defaultDynamics(DynamicsEffectType type, std::uint32_t id) {
    for (DynamicsEffect effect : defaultDynamicsEffects()) {
        if (effect.type == type) {
            effect.id = id;
            return effect;
        }
    }
    return {};
}

} // namespace

TEST_CASE("every factory preset applies, keeps id and bypass, and validates") {
    SECTION("compressor") {
        auto base = defaultDynamics(DynamicsEffectType::Compressor, 7);
        base.bypassed = true;
        checkFamily(PresetKind::Compressor, base, [](Channel& c, const DynamicsEffect& e) { c.effects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::Compressor, base);
    }
    SECTION("gate") {
        auto base = defaultDynamics(DynamicsEffectType::Gate, 7);
        base.bypassed = true;
        checkFamily(PresetKind::Gate, base, [](Channel& c, const DynamicsEffect& e) { c.effects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::Gate, base);
    }
    SECTION("multiband") {
        auto base = makeDefaultMultibandEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::Multiband, base, [](Channel& c, const MultibandEffect& e) { c.multibandEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::Multiband, base);
    }
    SECTION("de-esser") {
        auto base = makeDefaultDeEsserEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::DeEsser, base, [](Channel& c, const DeEsserEffect& e) { c.deEsserEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::DeEsser, base);
    }
    SECTION("limiter") {
        auto base = makeDefaultLimiterEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::Limiter, base, [](Channel& c, const LimiterEffect& e) { c.limiterEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::Limiter, base);
    }
    SECTION("feedback suppressor") {
        auto base = makeDefaultFeedbackSuppressorEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::FeedbackSuppressor, base,
                    [](Channel& c, const FeedbackSuppressorEffect& e) { c.feedbackSuppressorEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::FeedbackSuppressor, base);
    }
    SECTION("spectral denoiser") {
        auto base = makeDefaultSpectralDenoiserEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::SpectralDenoiser, base,
                    [](Channel& c, const SpectralDenoiserEffect& e) { c.spectralDenoiserEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::SpectralDenoiser, base);
    }
    SECTION("generator") {
        auto base = makeDefaultGeneratorEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::Generator, base, [](Channel& c, const GeneratorEffect& e) { c.generatorEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::Generator, base);
    }
    SECTION("delay") {
        auto base = makeDefaultDelayEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::Delay, base, [](Channel& c, const DelayEffect& e) { c.delayEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::Delay, base);
    }
    SECTION("reverb") {
        auto base = makeDefaultReverbEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::Reverb, base, [](Channel& c, const ReverbEffect& e) { c.reverbEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::Reverb, base);
    }
    SECTION("saturation") {
        auto base = makeDefaultSaturationEffect(7);
        base.bypassed = true;
        checkFamily(PresetKind::Saturation, base, [](Channel& c, const SaturationEffect& e) { c.saturationEffects = {e}; });
        base.bypassed = false;
        checkDefaultRestores(PresetKind::Saturation, base);
    }
}

TEST_CASE("every EQ factory preset applies and validates on a strip") {
    const auto& presets = factoryPresets(PresetKind::Eq);
    REQUIRE(presets.front().name == "Default");
    std::set<std::string> names;
    for (const auto& preset : presets) {
        INFO(preset.name);
        REQUIRE(names.insert(preset.name).second);
        auto bands = defaultEqBands();
        REQUIRE(applyFactoryPreset(preset.name, bands));
        REQUIRE(bands.size() == 7);
        Scene scene = sceneWith();
        scene.channels[0].eqBands = bands;
        INFO(errorsOf(scene));
        REQUIRE(validate(scene).empty());
        REQUIRE(matchFactoryPreset(PresetKind::Eq, presetValues(bands)).has_value());
    }
    auto bands = defaultEqBands();
    REQUIRE(applyFactoryPreset("Bright", bands));
    REQUIRE(bands != defaultEqBands());
    REQUIRE(applyFactoryPreset("Default", bands));
    REQUIRE(bands == defaultEqBands());
}

TEST_CASE("every family has the requested factory presets") {
    const auto has = [](PresetKind kind, const char* name) {
        for (const auto& preset : factoryPresets(kind))
            if (preset.name == name) return true;
        return false;
    };
    for (const char* name : {"Flat", "Voice clarity", "Podcast warmth", "De-mud", "Bright"}) REQUIRE(has(PresetKind::Eq, name));
    for (const char* name : {"Gentle voice", "Podcast leveller", "Fast peak catch"}) REQUIRE(has(PresetKind::Compressor, name));
    REQUIRE(has(PresetKind::Gate, "Noise gate speech"));
    for (const char* name : {"Broadcast voice", "Gentle master"}) REQUIRE(has(PresetKind::Multiband, name));
    for (const char* name : {"Safety -1 dB", "Streaming -2 dB", "Loud"}) REQUIRE(has(PresetKind::Limiter, name));
    for (const char* name : {"Gentle", "Medium", "Strong"}) {
        REQUIRE(has(PresetKind::FeedbackSuppressor, name));
        REQUIRE(has(PresetKind::SpectralDenoiser, name));
    }
    for (const char* name : {"1 kHz sine -18 dBFS", "Pink noise -20 dBFS"}) REQUIRE(has(PresetKind::Generator, name));
    for (const char* name : {"Slapback", "Quarter echo", "Ping-pong", "Dub"}) REQUIRE(has(PresetKind::Delay, name));
    for (const char* name : {"Small room", "Vocal plate", "Hall", "Large hall"}) REQUIRE(has(PresetKind::Reverb, name));
    for (const char* name : {"Warm tube", "Tape glue", "Light crunch", "Hard clip"}) REQUIRE(has(PresetKind::Saturation, name));
    REQUIRE(has(PresetKind::DeEsser, "Female soft"));
    REQUIRE(has(PresetKind::DeEsser, "Male hard"));
}

TEST_CASE("presets leave session-only fields alone") {
    SpectralDenoiserEffect denoiser = makeDefaultSpectralDenoiserEffect(3);
    denoiser.noiseProfile.assign(257, 0.5f);
    denoiser.profileSampleRate = 48000.0;
    denoiser.profileTrimDb.assign(kSpectralDenoiserTrimBandCount, 1.0f);
    denoiser.fftSize = 1024;
    denoiser.listen = true;
    denoiser.mode = SpectralDenoiserMode::Learn;
    const SpectralDenoiserEffect before = denoiser;
    REQUIRE(applyFactoryPreset("Strong", denoiser));
    REQUIRE(denoiser.noiseProfile == before.noiseProfile);
    REQUIRE(denoiser.profileSampleRate == before.profileSampleRate);
    REQUIRE(denoiser.profileTrimDb == before.profileTrimDb);
    REQUIRE(denoiser.fftSize == 1024);
    REQUIRE(denoiser.listen);
    REQUIRE(denoiser.mode == SpectralDenoiserMode::Learn);
    REQUIRE(denoiser.reductionDb != before.reductionDb);

    GeneratorEffect generator = makeDefaultGeneratorEffect(4);
    generator.muted = true;
    generator.seed = 99;
    REQUIRE(applyFactoryPreset("Pink noise -20 dBFS", generator));
    REQUIRE(generator.muted);
    REQUIRE(generator.seed == 99);
    REQUIRE(generator.waveform == GeneratorWaveform::PinkNoise);

    DynamicsEffect gate = defaultDynamics(DynamicsEffectType::Gate, 5);
    REQUIRE(applyFactoryPreset("Tight gate", gate));
    REQUIRE(gate.type == DynamicsEffectType::Gate);
}

TEST_CASE("apply rejects bad values and leaves the effect untouched") {
    ReverbEffect reverb = makeDefaultReverbEffect(1);
    const ReverbEffect before = reverb;
    REQUIRE_FALSE(applyPresetValues({{"size", 2.0}}, reverb));
    REQUIRE_FALSE(applyPresetValues({{"mix", std::numeric_limits<double>::quiet_NaN()}}, reverb));
    REQUIRE_FALSE(applyPresetValues({{"width", 1.0e300}}, reverb));
    REQUIRE(reverb == before);
    // Unknown keys are ignored; a partial preset only moves what it names.
    REQUIRE(applyPresetValues({{"size", 0.9}, {"nonsense", 5.0}}, reverb));
    REQUIRE(reverb.size == 0.9f);
    REQUIRE(reverb.mix == before.mix);

    SaturationEffect saturation = makeDefaultSaturationEffect(1);
    REQUIRE_FALSE(applyPresetValues({{"curve", 7.0}}, saturation));
    REQUIRE_FALSE(applyPresetValues({{"oversampling", 3.0}}, saturation));

    std::vector<EqBand> bands = defaultEqBands();
    REQUIRE_FALSE(applyPresetValues({{"bands", 3.0}}, bands));
    REQUIRE_FALSE(applyPresetValues({{"band1.type", 9.0}}, bands));
    REQUIRE(bands == defaultEqBands());
}

TEST_CASE("matching names the preset only while the settings equal it") {
    ReverbEffect reverb = makeDefaultReverbEffect(1);
    REQUIRE(matchFactoryPreset(PresetKind::Reverb, presetValues(reverb)) == std::optional<std::string>("Default"));
    REQUIRE(applyFactoryPreset("Hall", reverb));
    REQUIRE(matchFactoryPreset(PresetKind::Reverb, presetValues(reverb)) == std::optional<std::string>("Hall"));
    reverb.mix += 0.05f;
    REQUIRE_FALSE(matchFactoryPreset(PresetKind::Reverb, presetValues(reverb)).has_value());
    REQUIRE_FALSE(presetValuesMatch({}, presetValues(reverb)));
}

TEST_CASE("user preset JSON round-trips") {
    MultibandEffect multiband = makeDefaultMultibandEffect(1);
    REQUIRE(applyFactoryPreset("Gentle master", multiband));
    UserPreset preset;
    preset.kind = PresetKind::Multiband;
    preset.name = "My master";
    preset.values = presetValues(multiband);

    const std::string text = serializeUserPreset(preset);
    const auto parsed = parseUserPreset(text, PresetKind::Multiband);
    INFO(parsed.error);
    REQUIRE(parsed.preset.has_value());
    REQUIRE(parsed.preset->name == "My master");
    REQUIRE(parsed.preset->kind == PresetKind::Multiband);

    MultibandEffect restored = makeDefaultMultibandEffect(1);
    REQUIRE(applyPresetValues(parsed.preset->values, restored));
    REQUIRE(restored == multiband);
    REQUIRE(presetValuesMatch(parsed.preset->values, presetValues(multiband)));
}

TEST_CASE("user preset parsing rejects what the validator rejects") {
    const auto file = [](const std::string& kind, const std::string& values, const std::string& extra = "",
                         const std::string& version = "1", const std::string& name = "x") {
        return std::string("{\"format\":\"pluginrack-effect-preset\",\"version\":") + version +
               ",\"kind\":\"" + kind + "\",\"name\":\"" + name + "\",\"values\":" + values + extra + "}";
    };
    REQUIRE(parseUserPreset(file("reverb", "{\"size\":0.5}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("reverb", "{\"size\":1.5}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("limiter", "{\"ceilingDb\":3}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("limiter", "{\"releaseMs\":0}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("saturation", "{\"curve\":9}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("eq", "{\"bands\":2}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("multiband", "{\"bands\":9}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("reverb", "{}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("nothing", "{\"size\":0.5}")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("reverb", "{\"size\":0.5}", "", "2")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("reverb", "{\"size\":0.5}", "", "1", "")).preset.has_value());
    REQUIRE_FALSE(parseUserPreset(file("reverb", "{\"size\":0.5}"), PresetKind::Delay).preset.has_value());
    REQUIRE_FALSE(parseUserPreset("not json").preset.has_value());
    REQUIRE_FALSE(parseUserPreset("[]").preset.has_value());
    REQUIRE_FALSE(parseUserPreset("{\"format\":\"other\"}").preset.has_value());
}

TEST_CASE("user preset parsing tolerates unknown keys") {
    const std::string text =
        "{\"format\":\"pluginrack-effect-preset\",\"version\":1,\"kind\":\"reverb\",\"name\":\"Roomy\","
        "\"futureField\":{\"a\":1},\"values\":{\"size\":0.4,\"someNewKnob\":3,\"label\":\"hi\",\"flag\":true}}";
    const auto parsed = parseUserPreset(text);
    INFO(parsed.error);
    REQUIRE(parsed.preset.has_value());
    ReverbEffect reverb = makeDefaultReverbEffect(1);
    REQUIRE(applyPresetValues(parsed.preset->values, reverb));
    REQUIRE(reverb.size == 0.4f);
}

TEST_CASE("preset names and file stems are safe") {
    REQUIRE(normalizePresetName("  Warm vox ") == std::optional<std::string>("Warm vox"));
    REQUIRE_FALSE(normalizePresetName("   ").has_value());
    REQUIRE_FALSE(normalizePresetName(std::string(kMaxPresetNameBytes + 1, 'a')).has_value());
    REQUIRE_FALSE(normalizePresetName("bad\nname").has_value());
    REQUIRE(isFactoryPresetName(PresetKind::Reverb, "hall"));
    REQUIRE(isFactoryPresetName(PresetKind::Reverb, "Custom"));
    REQUIRE_FALSE(isFactoryPresetName(PresetKind::Reverb, "Cathedral"));
    for (const std::string name : {"a/b", "..\\x", "con", "NUL.txt", "q?*", "trailing. "}) {
        const std::string stem = userPresetFileStem(name);
        INFO(name << " -> " << stem);
        REQUIRE(!stem.empty());
        REQUIRE(stem.find_first_of("<>:\"/\\|?*") == std::string::npos);
        REQUIRE(stem.back() != '.');
        REQUIRE(stem.back() != ' ');
        REQUIRE(stem != "con");
    }
    REQUIRE(userPresetFileStem("Warm") == userPresetFileStem("WARM"));
    for (std::size_t i = 0; i < kPresetKindCount; ++i) {
        const auto kind = static_cast<PresetKind>(i);
        REQUIRE(presetKindFromKey(presetKindKey(kind)) == std::optional<PresetKind>(kind));
    }
}
