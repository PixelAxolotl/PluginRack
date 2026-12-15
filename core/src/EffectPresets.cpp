#include "pluginrack/EffectPresets.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>

#include "pluginrack/SceneValidator.h"

namespace pluginrack {

namespace {

// ---------------------------------------------------------------------------
// Field visitors. One visit function per effect lists its preset-owned fields
// once; the Reader turns them into values and the Writer turns values back
// into fields, so a field can never be readable but not writable.
// ---------------------------------------------------------------------------

constexpr std::size_t kMaxListEntries = 16;
constexpr std::size_t kEqBandCount = 7;

struct Reader {
    PresetValues out;

    void f(const std::string& key, float& x) { out.emplace_back(key, static_cast<double>(x)); }
    void b(const std::string& key, bool& x) { out.emplace_back(key, x ? 1.0 : 0.0); }
    void i(const std::string& key, int& x) { out.emplace_back(key, static_cast<double>(x)); }
    template <typename E>
    void e(const std::string& key, E& x, int) {
        out.emplace_back(key, static_cast<double>(static_cast<int>(x)));
    }
    void count(const std::string& key, std::size_t& n, std::size_t) {
        out.emplace_back(key, static_cast<double>(n));
    }
};

struct Writer {
    const PresetValues& in;
    bool ok = true;

    const double* find(const std::string& key) const {
        for (const auto& entry : in)
            if (entry.first == key) return &entry.second;
        return nullptr;
    }
    // A whole number inside [lo, hi], or a failure.
    bool whole(const double* value, double lo, double hi, int& out) {
        if (!std::isfinite(*value) || *value < lo || *value > hi) {
            ok = false;
            return false;
        }
        out = static_cast<int>(std::lround(*value));
        return true;
    }

    void f(const std::string& key, float& x) {
        const double* value = find(key);
        if (value == nullptr) return;
        const float narrowed = static_cast<float>(*value);
        if (!std::isfinite(*value) || !std::isfinite(narrowed)) {
            ok = false;
            return;
        }
        x = narrowed;
    }
    void b(const std::string& key, bool& x) {
        const double* value = find(key);
        if (value == nullptr) return;
        if (!std::isfinite(*value)) {
            ok = false;
            return;
        }
        x = *value != 0.0;
    }
    void i(const std::string& key, int& x) {
        const double* value = find(key);
        if (value == nullptr) return;
        int parsed = 0;
        if (whole(value, -1.0e6, 1.0e6, parsed)) x = parsed;
    }
    template <typename E>
    void e(const std::string& key, E& x, int maxValue) {
        const double* value = find(key);
        if (value == nullptr) return;
        int parsed = 0;
        if (whole(value, 0.0, static_cast<double>(maxValue), parsed)) x = static_cast<E>(parsed);
    }
    void count(const std::string& key, std::size_t& n, std::size_t cap) {
        const double* value = find(key);
        if (value == nullptr) return;
        int parsed = 0;
        if (whole(value, 0.0, static_cast<double>(cap), parsed)) n = static_cast<std::size_t>(parsed);
    }
};

template <typename V>
void visit(V& v, DynamicsEffect& e) {
    v.f("thresholdDb", e.thresholdDb);
    v.f("ratio", e.ratio);
    v.f("attackMs", e.attackMs);
    v.f("releaseMs", e.releaseMs);
    v.f("makeupDb", e.makeupDb);
    v.f("inputGainDb", e.inputGainDb);
    v.f("kneeDb", e.kneeDb);
    v.f("holdMs", e.holdMs);
    v.f("hysteresisDb", e.hysteresisDb);
    v.f("sidechainHz", e.sidechainHz);
    v.b("rmsDetector", e.rmsDetector);
    v.f("mixPercent", e.mixPercent);
}

template <typename V>
void visit(V& v, std::vector<EqBand>& bands) {
    std::size_t n = bands.size();
    v.count("bands", n, kMaxListEntries);
    bands.resize(n, EqBand{EqType::Peak, 1000.0f, 0.0f, 0.707f, false, false, 12});
    for (std::size_t index = 0; index < bands.size(); ++index) {
        const std::string p = "band" + std::to_string(index + 1) + ".";
        EqBand& band = bands[index];
        v.e(p + "type", band.type, 4);
        v.f(p + "freqHz", band.freqHz);
        v.f(p + "gainDb", band.gainDb);
        v.f(p + "q", band.q);
        v.b(p + "enabled", band.enabled);
        v.b(p + "solo", band.solo);
        v.i(p + "slopeDbPerOct", band.slopeDbPerOct);
    }
}

template <typename V>
void visit(V& v, MultibandEffect& e) {
    v.b("autoMakeup", e.autoMakeup);
    v.f("inputGainDb", e.inputGainDb);
    v.f("outputGainDb", e.outputGainDb);
    v.f("mixPercent", e.mixPercent);
    v.f("lookaheadMs", e.lookaheadMs);
    std::size_t n = e.bands.size();
    v.count("bands", n, kMaxListEntries);
    e.bands.resize(n);
    for (std::size_t index = 0; index < e.bands.size(); ++index) {
        const std::string p = "band" + std::to_string(index + 1) + ".";
        MultibandBand& band = e.bands[index];
        v.b(p + "bypassed", band.bypassed);
        v.b(p + "soloed", band.soloed);
        v.b(p + "enabled", band.enabled);
        v.f(p + "freqHz", band.freqHz);
        v.f(p + "q", band.q);
        v.f(p + "rangeDb", band.rangeDb);
        v.f(p + "thresholdDb", band.thresholdDb);
        v.f(p + "attackMs", band.attackMs);
        v.f(p + "releaseMs", band.releaseMs);
        v.f(p + "holdMs", band.holdMs);
        v.f(p + "makeupDb", band.makeupDb);
        v.f(p + "kneeDb", band.kneeDb);
    }
}

// Split/Wideband is a structural switch the user flips on its own, so a preset
// leaves it alone.
template <typename V>
void visit(V& v, DeEsserEffect& e) {
    v.f("freqHz", e.freqHz);
    v.f("q", e.q);
    v.f("thresholdDb", e.thresholdDb);
    v.f("rangeDb", e.rangeDb);
    v.f("attackMs", e.attackMs);
    v.f("releaseMs", e.releaseMs);
}

template <typename V>
void visit(V& v, LimiterEffect& e) {
    v.f("inputGainDb", e.inputGainDb);
    v.f("ceilingDb", e.ceilingDb);
    v.f("lookaheadMs", e.lookaheadMs);
    v.f("releaseMs", e.releaseMs);
}

template <typename V>
void visit(V& v, FeedbackSuppressorEffect& e) {
    v.f("strength", e.strength);
    v.f("attenuationDb", e.attenuationDb);
    v.f("gainReductionMultiplier", e.gainReductionMultiplier);
    v.f("attackMs", e.attackMs);
    v.f("holdMs", e.holdMs);
    v.f("releaseMs", e.releaseMs);
    v.f("detectionDelayMs", e.detectionDelayMs);
    v.f("inputSensitivityDb", e.inputSensitivityDb);
    v.f("detectorHighPassHz", e.detectorHighPassHz);
    v.f("detectorLowPassHz", e.detectorLowPassHz);
}

// The learned noise profile, its trim, the Learn/Adaptive mode, the FFT size
// (it sets latency and sizes the profile) and the listen monitor belong to the
// learned profile or the session, not to a preset.
template <typename V>
void visit(V& v, SpectralDenoiserEffect& e) {
    v.f("reductionDb", e.reductionDb);
    v.f("thresholdOffsetDb", e.thresholdOffsetDb);
    v.f("mixPercent", e.mixPercent);
    v.f("speed", e.speed);
    v.f("learnSeconds", e.learnSeconds);
    v.f("stereoLinkPercent", e.stereoLinkPercent);
}

// The mute switch and the noise seed are not preset content.
template <typename V>
void visit(V& v, GeneratorEffect& e) {
    v.e("waveform", e.waveform, 3);
    v.f("levelDb", e.levelDb);
    v.f("frequencyHz", e.frequencyHz);
    v.f("sweepStartHz", e.sweepStartHz);
    v.f("sweepEndHz", e.sweepEndHz);
    v.f("sweepSeconds", e.sweepSeconds);
    v.b("addToSignal", e.addToSignal);
}

template <typename V>
void visit(V& v, DelayEffect& e) {
    v.f("timeMs", e.timeMs);
    v.f("feedback", e.feedback);
    v.f("lowCutHz", e.lowCutHz);
    v.f("highCutHz", e.highCutHz);
    v.b("pingPong", e.pingPong);
    v.f("mix", e.mix);
}

template <typename V>
void visit(V& v, ReverbEffect& e) {
    v.f("size", e.size);
    v.f("damping", e.damping);
    v.f("preDelayMs", e.preDelayMs);
    v.f("width", e.width);
    v.f("mix", e.mix);
}

template <typename V>
void visit(V& v, SaturationEffect& e) {
    v.f("driveDb", e.driveDb);
    v.e("curve", e.curve, 2);
    v.f("tone", e.tone);
    v.f("mix", e.mix);
    v.f("outputDb", e.outputDb);
    v.i("oversampling", e.oversampling);
}

// ---------------------------------------------------------------------------
// Validation through the scene validator, on a throwaway one-effect scene.
// ---------------------------------------------------------------------------

Scene scratchScene() {
    Scene scene;
    scene.schemaVersion = kSchemaVersion;
    scene.name = "preset";
    Channel channel;
    channel.id = 1;
    channel.name = "ch";
    channel.effects.clear();
    scene.channels.push_back(channel);
    Output output;
    output.id = 1;
    output.name = "out";
    scene.outputs.push_back(output);
    Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);
    return scene;
}

bool sceneIsValid(const Scene& scene) { return validate(scene).empty(); }

bool valid(const DynamicsEffect& effect) {
    Scene scene = scratchScene();
    DynamicsEffect copy = effect;
    copy.id = 1;
    scene.channels[0].effects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const std::vector<EqBand>& bands) {
    if (bands.size() != kEqBandCount) return false;
    Scene scene = scratchScene();
    scene.channels[0].eqBands = bands;
    return sceneIsValid(scene);
}
bool valid(const MultibandEffect& effect) {
    Scene scene = scratchScene();
    MultibandEffect copy = effect;
    copy.id = 1;
    scene.channels[0].multibandEffects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const DeEsserEffect& effect) {
    Scene scene = scratchScene();
    DeEsserEffect copy = effect;
    copy.id = 1;
    scene.channels[0].deEsserEffects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const LimiterEffect& effect) {
    Scene scene = scratchScene();
    LimiterEffect copy = effect;
    copy.id = 1;
    scene.channels[0].limiterEffects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const FeedbackSuppressorEffect& effect) {
    Scene scene = scratchScene();
    FeedbackSuppressorEffect copy = effect;
    copy.id = 1;
    scene.channels[0].feedbackSuppressorEffects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const SpectralDenoiserEffect& effect) {
    Scene scene = scratchScene();
    SpectralDenoiserEffect copy = effect;
    copy.id = 1;
    scene.channels[0].spectralDenoiserEffects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const GeneratorEffect& effect) {
    Scene scene = scratchScene();
    GeneratorEffect copy = effect;
    copy.id = 1;
    scene.channels[0].generatorEffects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const DelayEffect& effect) {
    Scene scene = scratchScene();
    DelayEffect copy = effect;
    copy.id = 1;
    scene.channels[0].delayEffects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const ReverbEffect& effect) {
    Scene scene = scratchScene();
    ReverbEffect copy = effect;
    copy.id = 1;
    scene.channels[0].reverbEffects.push_back(copy);
    return sceneIsValid(scene);
}
bool valid(const SaturationEffect& effect) {
    Scene scene = scratchScene();
    SaturationEffect copy = effect;
    copy.id = 1;
    scene.channels[0].saturationEffects.push_back(copy);
    return sceneIsValid(scene);
}

template <typename T>
PresetValues readValues(const T& effect) {
    T copy = effect;
    Reader reader;
    visit(reader, copy);
    return std::move(reader.out);
}

template <typename T>
bool writeValues(const PresetValues& values, T& target) {
    T next = target;
    Writer writer{values};
    visit(writer, next);
    if (!writer.ok || !valid(next)) return false;
    target = std::move(next);
    return true;
}

// ---------------------------------------------------------------------------
// Factory content.
// ---------------------------------------------------------------------------

template <typename T, typename Edit>
FactoryPreset entry(const char* name, T base, Edit edit) {
    edit(base);
    return FactoryPreset{name, readValues(base)};
}

template <typename T>
FactoryPreset defaultEntry(const T& base) {
    return FactoryPreset{"Default", readValues(base)};
}

void setBand(std::vector<EqBand>& bands, std::size_t index, EqType type, float freqHz,
             float gainDb, float q, bool enabled = true, int slope = 12) {
    bands[index] = EqBand{type, freqHz, gainDb, q, enabled, false, slope};
}

std::vector<FactoryPreset> eqPresets() {
    using T = EqType;
    const std::vector<EqBand> base = defaultEqBands();
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Flat", base, [](std::vector<EqBand>& b) { b[0].enabled = false; }));
    list.push_back(entry("Voice clarity", base, [](std::vector<EqBand>& b) {
        setBand(b, 0, T::HighPass, 80.0f, 0.0f, 0.707f, true, 24);
        setBand(b, 2, T::Peak, 350.0f, -1.5f, 1.2f);
        setBand(b, 4, T::Peak, 3500.0f, 2.5f, 1.0f);
        setBand(b, 5, T::HighShelf, 9000.0f, 1.5f, 0.707f);
    }));
    list.push_back(entry("Podcast warmth", base, [](std::vector<EqBand>& b) {
        setBand(b, 0, T::HighPass, 70.0f, 0.0f, 0.707f, true, 24);
        setBand(b, 1, T::LowShelf, 160.0f, 2.5f, 0.707f);
        setBand(b, 4, T::Peak, 3000.0f, 1.5f, 0.9f);
        setBand(b, 5, T::HighShelf, 9000.0f, -1.5f, 0.707f);
    }));
    list.push_back(entry("De-mud", base, [](std::vector<EqBand>& b) {
        setBand(b, 0, T::HighPass, 60.0f, 0.0f, 0.707f, true, 12);
        setBand(b, 1, T::LowShelf, 120.0f, -1.5f, 0.707f);
        setBand(b, 2, T::Peak, 300.0f, -4.0f, 1.2f);
    }));
    list.push_back(entry("Bright", base, [](std::vector<EqBand>& b) {
        setBand(b, 0, T::HighPass, 60.0f, 0.0f, 0.707f, true, 12);
        setBand(b, 4, T::Peak, 4000.0f, 2.0f, 1.0f);
        setBand(b, 5, T::HighShelf, 10000.0f, 3.5f, 0.707f);
    }));
    list.push_back(entry("Rumble cut", base, [](std::vector<EqBand>& b) {
        setBand(b, 0, T::HighPass, 100.0f, 0.0f, 0.707f, true, 48);
    }));
    return list;
}

std::vector<FactoryPreset> compressorPresets() {
    DynamicsEffect base;
    for (const DynamicsEffect& candidate : defaultDynamicsEffects())
        if (candidate.type == DynamicsEffectType::Compressor) base = candidate;
    const auto set = [](DynamicsEffect& e, float threshold, float ratio, float attack,
                        float release, float knee, float makeup, bool rms, float mix) {
        e.thresholdDb = threshold;
        e.ratio = ratio;
        e.attackMs = attack;
        e.releaseMs = release;
        e.kneeDb = knee;
        e.makeupDb = makeup;
        e.rmsDetector = rms;
        e.mixPercent = mix;
    };
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Gentle voice", base, [&](DynamicsEffect& e) {
        set(e, -20.0f, 2.5f, 15.0f, 150.0f, 8.0f, 3.0f, true, 100.0f);
    }));
    list.push_back(entry("Podcast leveller", base, [&](DynamicsEffect& e) {
        set(e, -26.0f, 3.5f, 10.0f, 250.0f, 10.0f, 6.0f, true, 100.0f);
    }));
    list.push_back(entry("Fast peak catch", base, [&](DynamicsEffect& e) {
        set(e, -10.0f, 6.0f, 1.0f, 60.0f, 2.0f, 2.0f, false, 100.0f);
    }));
    list.push_back(entry("Mix glue", base, [&](DynamicsEffect& e) {
        set(e, -18.0f, 2.0f, 30.0f, 200.0f, 6.0f, 2.0f, true, 100.0f);
    }));
    list.push_back(entry("Parallel punch", base, [&](DynamicsEffect& e) {
        set(e, -30.0f, 6.0f, 5.0f, 120.0f, 4.0f, 6.0f, false, 40.0f);
    }));
    return list;
}

std::vector<FactoryPreset> gatePresets() {
    DynamicsEffect base;
    for (const DynamicsEffect& candidate : defaultDynamicsEffects())
        if (candidate.type == DynamicsEffectType::Gate) base = candidate;
    // For a gate `ratio` is the depth in dB the closed gate attenuates by.
    const auto set = [](DynamicsEffect& e, float threshold, float depth, float attack,
                        float release, float hold, float hysteresis, float sidechain) {
        e.thresholdDb = threshold;
        e.ratio = depth;
        e.attackMs = attack;
        e.releaseMs = release;
        e.holdMs = hold;
        e.hysteresisDb = hysteresis;
        e.sidechainHz = sidechain;
    };
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Noise gate speech", base, [&](DynamicsEffect& e) {
        set(e, -45.0f, 30.0f, 2.0f, 150.0f, 80.0f, 4.0f, 120.0f);
    }));
    list.push_back(entry("Tight gate", base, [&](DynamicsEffect& e) {
        set(e, -35.0f, 50.0f, 0.5f, 60.0f, 20.0f, 3.0f, 150.0f);
    }));
    list.push_back(entry("Gentle expander", base, [&](DynamicsEffect& e) {
        set(e, -50.0f, 12.0f, 5.0f, 250.0f, 120.0f, 6.0f, 0.0f);
    }));
    return list;
}

struct BandSpec {
    float freqHz, q, rangeDb, thresholdDb, attackMs, releaseMs;
};

void setBands(MultibandEffect& e, std::initializer_list<BandSpec> specs) {
    e.bands.assign(specs.size(), MultibandBand{});
    std::size_t index = 0;
    for (const BandSpec& spec : specs) {
        MultibandBand& band = e.bands[index++];
        band.freqHz = spec.freqHz;
        band.q = spec.q;
        band.rangeDb = spec.rangeDb;
        band.thresholdDb = spec.thresholdDb;
        band.attackMs = spec.attackMs;
        band.releaseMs = spec.releaseMs;
        band.kneeDb = 6.0f;
    }
}

std::vector<FactoryPreset> multibandPresets() {
    const MultibandEffect base = makeDefaultMultibandEffect(1);
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Broadcast voice", base, [](MultibandEffect& e) {
        e.lookaheadMs = 1.0f;
        setBands(e, {{120.0f, 0.9f, -4.0f, -30.0f, 20.0f, 200.0f},
                     {400.0f, 1.2f, -3.0f, -28.0f, 15.0f, 150.0f},
                     {3000.0f, 1.0f, -3.0f, -26.0f, 5.0f, 80.0f},
                     {7000.0f, 1.5f, -5.0f, -30.0f, 1.0f, 60.0f}});
    }));
    list.push_back(entry("Gentle master", base, [](MultibandEffect& e) {
        e.lookaheadMs = 2.0f;
        e.autoMakeup = true;
        setBands(e, {{80.0f, 0.8f, -3.0f, -24.0f, 30.0f, 300.0f},
                     {400.0f, 1.0f, -2.0f, -22.0f, 25.0f, 250.0f},
                     {2500.0f, 1.0f, -2.0f, -22.0f, 15.0f, 200.0f},
                     {9000.0f, 0.8f, -3.0f, -26.0f, 10.0f, 150.0f}});
    }));
    list.push_back(entry("Tame harshness", base, [](MultibandEffect& e) {
        e.lookaheadMs = 1.0f;
        setBands(e, {{2500.0f, 2.0f, -4.0f, -28.0f, 5.0f, 100.0f},
                     {4500.0f, 2.0f, -5.0f, -28.0f, 3.0f, 80.0f}});
    }));
    return list;
}

std::vector<FactoryPreset> deEsserPresets() {
    const DeEsserEffect base = makeDefaultDeEsserEffect(1);
    const auto set = [](DeEsserEffect& e, float freq, float q, float threshold, float range) {
        e.freqHz = freq;
        e.q = q;
        e.thresholdDb = threshold;
        e.rangeDb = range;
        e.attackMs = 0.1f;
        e.releaseMs = 50.0f;
    };
    // Sibilance sits higher for female voices (about 6-9 kHz) than for male
    // ones (about 4-7 kHz); each range comes in three strengths.
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Female soft", base, [&](DeEsserEffect& e) { set(e, 7500.0f, 2.5f, -26.0f, 6.0f); }));
    list.push_back(entry("Female medium", base, [&](DeEsserEffect& e) { set(e, 7500.0f, 2.5f, -30.0f, 10.0f); }));
    list.push_back(entry("Female hard", base, [&](DeEsserEffect& e) { set(e, 7500.0f, 2.5f, -36.0f, 16.0f); }));
    list.push_back(entry("Male soft", base, [&](DeEsserEffect& e) { set(e, 5500.0f, 2.2f, -26.0f, 6.0f); }));
    list.push_back(entry("Male medium", base, [&](DeEsserEffect& e) { set(e, 5500.0f, 2.2f, -30.0f, 10.0f); }));
    list.push_back(entry("Male hard", base, [&](DeEsserEffect& e) { set(e, 5500.0f, 2.2f, -36.0f, 16.0f); }));
    return list;
}

std::vector<FactoryPreset> limiterPresets() {
    const LimiterEffect base = makeDefaultLimiterEffect(1);
    const auto set = [](LimiterEffect& e, float input, float ceiling, float lookahead, float release) {
        e.inputGainDb = input;
        e.ceilingDb = ceiling;
        e.lookaheadMs = lookahead;
        e.releaseMs = release;
    };
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Safety -1 dB", base, [&](LimiterEffect& e) { set(e, 0.0f, -1.0f, 3.0f, 100.0f); }));
    list.push_back(entry("Streaming -2 dB", base, [&](LimiterEffect& e) { set(e, 3.0f, -2.0f, 3.0f, 150.0f); }));
    list.push_back(entry("Transparent", base, [&](LimiterEffect& e) { set(e, 0.0f, -0.5f, 5.0f, 250.0f); }));
    list.push_back(entry("Loud", base, [&](LimiterEffect& e) { set(e, 6.0f, -0.3f, 2.0f, 60.0f); }));
    return list;
}

std::vector<FactoryPreset> feedbackSuppressorPresets() {
    const FeedbackSuppressorEffect base = makeDefaultFeedbackSuppressorEffect(1);
    struct Spec { float strength, attenuation, multiplier, attack, hold, release, delay, sensitivity, highPass, lowPass; };
    const auto set = [](FeedbackSuppressorEffect& e, const Spec& s) {
        e.strength = s.strength;
        e.attenuationDb = s.attenuation;
        e.gainReductionMultiplier = s.multiplier;
        e.attackMs = s.attack;
        e.holdMs = s.hold;
        e.releaseMs = s.release;
        e.detectionDelayMs = s.delay;
        e.inputSensitivityDb = s.sensitivity;
        e.detectorHighPassHz = s.highPass;
        e.detectorLowPassHz = s.lowPass;
    };
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Gentle", base, [&](FeedbackSuppressorEffect& e) {
        set(e, {0.375f, 6.0f, 0.75f, 30.0f, 400.0f, 500.0f, 300.0f, -45.0f, 100.0f, 12000.0f});
    }));
    list.push_back(entry("Medium", base, [&](FeedbackSuppressorEffect& e) {
        set(e, {0.5f, 12.0f, 1.0f, 15.0f, 300.0f, 300.0f, 250.0f, -40.0f, 60.0f, 14000.0f});
    }));
    list.push_back(entry("Strong", base, [&](FeedbackSuppressorEffect& e) {
        set(e, {0.75f, 18.0f, 1.5f, 10.0f, 200.0f, 200.0f, 150.0f, -34.0f, 80.0f, 10000.0f});
    }));
    return list;
}

std::vector<FactoryPreset> spectralDenoiserPresets() {
    const SpectralDenoiserEffect base = makeDefaultSpectralDenoiserEffect(1);
    const auto set = [](SpectralDenoiserEffect& e, float reduction, float threshold, float speed,
                        float learn) {
        e.reductionDb = reduction;
        e.thresholdOffsetDb = threshold;
        e.mixPercent = 100.0f;
        e.speed = speed;
        e.learnSeconds = learn;
        e.stereoLinkPercent = 100.0f;
    };
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Gentle", base, [&](SpectralDenoiserEffect& e) { set(e, 6.0f, -3.0f, 0.75f, 1.0f); }));
    list.push_back(entry("Medium", base, [&](SpectralDenoiserEffect& e) { set(e, 16.0f, 0.0f, 1.25f, 1.5f); }));
    list.push_back(entry("Strong", base, [&](SpectralDenoiserEffect& e) { set(e, 24.0f, 3.0f, 1.5f, 2.0f); }));
    return list;
}

std::vector<FactoryPreset> generatorPresets() {
    const GeneratorEffect base = makeDefaultGeneratorEffect(1);
    const auto tone = [](GeneratorEffect& e, GeneratorWaveform waveform, float level, float freq) {
        e.waveform = waveform;
        e.levelDb = level;
        e.frequencyHz = freq;
    };
    const auto sweep = [](GeneratorEffect& e, float seconds) {
        e.waveform = GeneratorWaveform::LogSweep;
        e.levelDb = -20.0f;
        e.sweepStartHz = 20.0f;
        e.sweepEndHz = 20000.0f;
        e.sweepSeconds = seconds;
    };
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("1 kHz sine -18 dBFS", base, [&](GeneratorEffect& e) { tone(e, GeneratorWaveform::Sine, -18.0f, 1000.0f); }));
    list.push_back(entry("440 Hz sine -18 dBFS", base, [&](GeneratorEffect& e) { tone(e, GeneratorWaveform::Sine, -18.0f, 440.0f); }));
    list.push_back(entry("Pink noise -20 dBFS", base, [&](GeneratorEffect& e) { tone(e, GeneratorWaveform::PinkNoise, -20.0f, 1000.0f); }));
    list.push_back(entry("White noise -20 dBFS", base, [&](GeneratorEffect& e) { tone(e, GeneratorWaveform::WhiteNoise, -20.0f, 1000.0f); }));
    list.push_back(entry("Sweep 20 Hz-20 kHz", base, [&](GeneratorEffect& e) { sweep(e, 10.0f); }));
    list.push_back(entry("Slow sweep (30 s)", base, [&](GeneratorEffect& e) { sweep(e, 30.0f); }));
    return list;
}

std::vector<FactoryPreset> delayPresets() {
    const DelayEffect base = makeDefaultDelayEffect(1);
    const auto set = [](DelayEffect& e, float time, float feedback, float lowCut, float highCut,
                        bool pingPong, float mix) {
        e.timeMs = time;
        e.feedback = feedback;
        e.lowCutHz = lowCut;
        e.highCutHz = highCut;
        e.pingPong = pingPong;
        e.mix = mix;
    };
    // Times assume 120 BPM: a quarter note is 500 ms, a dotted eighth 375 ms.
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Slapback", base, [&](DelayEffect& e) { set(e, 110.0f, 0.12f, 150.0f, 8000.0f, false, 0.22f); }));
    list.push_back(entry("Quarter echo", base, [&](DelayEffect& e) { set(e, 500.0f, 0.35f, 120.0f, 6000.0f, false, 0.25f); }));
    list.push_back(entry("Ping-pong", base, [&](DelayEffect& e) { set(e, 375.0f, 0.4f, 150.0f, 7000.0f, true, 0.28f); }));
    list.push_back(entry("Dub", base, [&](DelayEffect& e) { set(e, 750.0f, 0.65f, 250.0f, 3500.0f, false, 0.35f); }));
    return list;
}

std::vector<FactoryPreset> reverbPresets() {
    const ReverbEffect base = makeDefaultReverbEffect(1);
    // Only the user parameters; the DSP behind them is tuned elsewhere.
    const auto set = [](ReverbEffect& e, float size, float damping, float preDelay, float width,
                        float mix) {
        e.size = size;
        e.damping = damping;
        e.preDelayMs = preDelay;
        e.width = width;
        e.mix = mix;
    };
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Small room", base, [&](ReverbEffect& e) { set(e, 0.2f, 0.55f, 5.0f, 0.8f, 0.18f); }));
    list.push_back(entry("Vocal plate", base, [&](ReverbEffect& e) { set(e, 0.38f, 0.35f, 20.0f, 1.0f, 0.22f); }));
    list.push_back(entry("Hall", base, [&](ReverbEffect& e) { set(e, 0.65f, 0.5f, 30.0f, 1.0f, 0.25f); }));
    list.push_back(entry("Large hall", base, [&](ReverbEffect& e) { set(e, 0.85f, 0.55f, 45.0f, 1.0f, 0.28f); }));
    return list;
}

std::vector<FactoryPreset> saturationPresets() {
    const SaturationEffect base = makeDefaultSaturationEffect(1);
    const auto set = [](SaturationEffect& e, float drive, SaturationCurve curve, float tone,
                        float mix, float output, int oversampling) {
        e.driveDb = drive;
        e.curve = curve;
        e.tone = tone;
        e.mix = mix;
        e.outputDb = output;
        e.oversampling = oversampling;
    };
    std::vector<FactoryPreset> list;
    list.push_back(defaultEntry(base));
    list.push_back(entry("Warm tube", base, [&](SaturationEffect& e) { set(e, 8.0f, SaturationCurve::Tube, -0.2f, 0.7f, -3.0f, 2); }));
    list.push_back(entry("Tape glue", base, [&](SaturationEffect& e) { set(e, 6.0f, SaturationCurve::Tape, -0.1f, 0.8f, -2.0f, 2); }));
    list.push_back(entry("Light crunch", base, [&](SaturationEffect& e) { set(e, 14.0f, SaturationCurve::SoftClip, 0.2f, 0.5f, -4.0f, 2); }));
    list.push_back(entry("Hard clip", base, [&](SaturationEffect& e) { set(e, 30.0f, SaturationCurve::SoftClip, 0.0f, 1.0f, -10.0f, 4); }));
    return list;
}

struct Keyed {
    PresetKind kind;
    const char* key;
};
constexpr Keyed kKeys[kPresetKindCount] = {
    {PresetKind::Eq, "eq"},
    {PresetKind::Compressor, "compressor"},
    {PresetKind::Gate, "gate"},
    {PresetKind::Multiband, "multiband"},
    {PresetKind::DeEsser, "deesser"},
    {PresetKind::Limiter, "limiter"},
    {PresetKind::FeedbackSuppressor, "feedback"},
    {PresetKind::SpectralDenoiser, "denoiser"},
    {PresetKind::Generator, "generator"},
    {PresetKind::Delay, "delay"},
    {PresetKind::Reverb, "reverb"},
    {PresetKind::Saturation, "saturation"},
};

// A fresh effect of the family, for validating a preset file's values.
template <typename T>
bool appliesTo(const PresetValues& values, T base) {
    return writeValues(values, base);
}

} // namespace

const char* presetKindKey(PresetKind kind) noexcept {
    for (const Keyed& keyed : kKeys)
        if (keyed.kind == kind) return keyed.key;
    return "";
}

std::optional<PresetKind> presetKindFromKey(std::string_view key) {
    for (const Keyed& keyed : kKeys)
        if (key == keyed.key) return keyed.kind;
    return std::nullopt;
}

const std::vector<FactoryPreset>& factoryPresets(PresetKind kind) {
    static const std::vector<FactoryPreset> eq = eqPresets();
    static const std::vector<FactoryPreset> compressor = compressorPresets();
    static const std::vector<FactoryPreset> gate = gatePresets();
    static const std::vector<FactoryPreset> multiband = multibandPresets();
    static const std::vector<FactoryPreset> deEsser = deEsserPresets();
    static const std::vector<FactoryPreset> limiter = limiterPresets();
    static const std::vector<FactoryPreset> feedback = feedbackSuppressorPresets();
    static const std::vector<FactoryPreset> denoiser = spectralDenoiserPresets();
    static const std::vector<FactoryPreset> generator = generatorPresets();
    static const std::vector<FactoryPreset> delay = delayPresets();
    static const std::vector<FactoryPreset> reverb = reverbPresets();
    static const std::vector<FactoryPreset> saturation = saturationPresets();
    switch (kind) {
        case PresetKind::Eq: return eq;
        case PresetKind::Compressor: return compressor;
        case PresetKind::Gate: return gate;
        case PresetKind::Multiband: return multiband;
        case PresetKind::DeEsser: return deEsser;
        case PresetKind::Limiter: return limiter;
        case PresetKind::FeedbackSuppressor: return feedback;
        case PresetKind::SpectralDenoiser: return denoiser;
        case PresetKind::Generator: return generator;
        case PresetKind::Delay: return delay;
        case PresetKind::Reverb: return reverb;
        case PresetKind::Saturation: return saturation;
    }
    return eq;
}

PresetKind presetKindOf(const DynamicsEffect& effect) noexcept {
    return effect.type == DynamicsEffectType::Gate ? PresetKind::Gate : PresetKind::Compressor;
}
PresetKind presetKindOf(const std::vector<EqBand>&) noexcept { return PresetKind::Eq; }
PresetKind presetKindOf(const MultibandEffect&) noexcept { return PresetKind::Multiband; }
PresetKind presetKindOf(const DeEsserEffect&) noexcept { return PresetKind::DeEsser; }
PresetKind presetKindOf(const LimiterEffect&) noexcept { return PresetKind::Limiter; }
PresetKind presetKindOf(const FeedbackSuppressorEffect&) noexcept { return PresetKind::FeedbackSuppressor; }
PresetKind presetKindOf(const SpectralDenoiserEffect&) noexcept { return PresetKind::SpectralDenoiser; }
PresetKind presetKindOf(const GeneratorEffect&) noexcept { return PresetKind::Generator; }
PresetKind presetKindOf(const DelayEffect&) noexcept { return PresetKind::Delay; }
PresetKind presetKindOf(const ReverbEffect&) noexcept { return PresetKind::Reverb; }
PresetKind presetKindOf(const SaturationEffect&) noexcept { return PresetKind::Saturation; }

PresetValues presetValues(const DynamicsEffect& effect) { return readValues(effect); }
PresetValues presetValues(const std::vector<EqBand>& bands) { return readValues(bands); }
PresetValues presetValues(const MultibandEffect& effect) { return readValues(effect); }
PresetValues presetValues(const DeEsserEffect& effect) { return readValues(effect); }
PresetValues presetValues(const LimiterEffect& effect) { return readValues(effect); }
PresetValues presetValues(const FeedbackSuppressorEffect& effect) { return readValues(effect); }
PresetValues presetValues(const SpectralDenoiserEffect& effect) { return readValues(effect); }
PresetValues presetValues(const GeneratorEffect& effect) { return readValues(effect); }
PresetValues presetValues(const DelayEffect& effect) { return readValues(effect); }
PresetValues presetValues(const ReverbEffect& effect) { return readValues(effect); }
PresetValues presetValues(const SaturationEffect& effect) { return readValues(effect); }

bool applyPresetValues(const PresetValues& values, DynamicsEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, std::vector<EqBand>& bands) { return writeValues(values, bands); }
bool applyPresetValues(const PresetValues& values, MultibandEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, DeEsserEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, LimiterEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, FeedbackSuppressorEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, SpectralDenoiserEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, GeneratorEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, DelayEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, ReverbEffect& effect) { return writeValues(values, effect); }
bool applyPresetValues(const PresetValues& values, SaturationEffect& effect) { return writeValues(values, effect); }

bool presetValuesAreValid(PresetKind kind, const PresetValues& values) {
    switch (kind) {
        case PresetKind::Eq: return appliesTo(values, defaultEqBands());
        case PresetKind::Compressor:
        case PresetKind::Gate: {
            DynamicsEffect base;
            const DynamicsEffectType wanted = kind == PresetKind::Gate ? DynamicsEffectType::Gate
                                                                       : DynamicsEffectType::Compressor;
            for (const DynamicsEffect& candidate : defaultDynamicsEffects())
                if (candidate.type == wanted) base = candidate;
            return appliesTo(values, base);
        }
        case PresetKind::Multiband: return appliesTo(values, makeDefaultMultibandEffect(1));
        case PresetKind::DeEsser: return appliesTo(values, makeDefaultDeEsserEffect(1));
        case PresetKind::Limiter: return appliesTo(values, makeDefaultLimiterEffect(1));
        case PresetKind::FeedbackSuppressor: return appliesTo(values, makeDefaultFeedbackSuppressorEffect(1));
        case PresetKind::SpectralDenoiser: return appliesTo(values, makeDefaultSpectralDenoiserEffect(1));
        case PresetKind::Generator: return appliesTo(values, makeDefaultGeneratorEffect(1));
        case PresetKind::Delay: return appliesTo(values, makeDefaultDelayEffect(1));
        case PresetKind::Reverb: return appliesTo(values, makeDefaultReverbEffect(1));
        case PresetKind::Saturation: return appliesTo(values, makeDefaultSaturationEffect(1));
    }
    return false;
}

bool presetValuesMatch(const PresetValues& preset, const PresetValues& current) {
    if (preset.empty()) return false;
    for (const auto& wanted : preset) {
        const auto found = std::find_if(current.begin(), current.end(), [&](const auto& entryValue) {
            return entryValue.first == wanted.first;
        });
        if (found == current.end()) return false;
        const double a = wanted.second;
        const double b = found->second;
        if (!(std::abs(a - b) <= 1.0e-4 * (1.0 + std::max(std::abs(a), std::abs(b))))) return false;
    }
    return true;
}

std::optional<std::string> matchFactoryPreset(PresetKind kind, const PresetValues& current) {
    for (const FactoryPreset& preset : factoryPresets(kind))
        if (presetValuesMatch(preset.values, current)) return preset.name;
    return std::nullopt;
}

} // namespace pluginrack
