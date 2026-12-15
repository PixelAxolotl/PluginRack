#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "pluginrack/GeneratorEffect.h"
#include "pluginrack/MixerEngine.h"
#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneDiff.h"
#include "pluginrack/SceneValidator.h"

namespace {

using pluginrack::GeneratorEffect;
using pluginrack::GeneratorProcessor;
using pluginrack::GeneratorWaveform;

constexpr double kRate = 48000.0;
constexpr double kPi = 3.14159265358979323846;

std::vector<float> run(const GeneratorEffect& effect, int frames, int block, double rate = kRate) {
    GeneratorProcessor p;
    p.prepare(rate);
    p.setEffect(effect);
    std::vector<float> l(static_cast<std::size_t>(frames), 0.0f), r = l;
    for (int pos = 0; pos < frames; pos += block) {
        const int n = std::min(block, frames - pos);
        p.process(l.data() + pos, r.data() + pos, n);
    }
    return l;
}

double rms(const std::vector<float>& v, std::size_t from = 0) {
    double sum = 0.0;
    for (std::size_t i = from; i < v.size(); ++i) sum += static_cast<double>(v[i]) * v[i];
    return std::sqrt(sum / static_cast<double>(v.size() - from));
}

double peak(const std::vector<float>& v) {
    double m = 0.0;
    for (float x : v) m = std::max(m, static_cast<double>(std::fabs(x)));
    return m;
}

double toDb(double lin) { return 20.0 * std::log10(lin); }

// Zero crossings per second of a sine-like signal (rising crossings).
double frequencyOf(const std::vector<float>& v, double rate) {
    int crossings = 0;
    for (std::size_t i = 1; i < v.size(); ++i)
        if (v[i - 1] < 0.0f && v[i] >= 0.0f) ++crossings;
    return crossings * rate / static_cast<double>(v.size());
}

} // namespace

TEST_CASE("generator sine has the requested frequency and peak level") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    e.waveform = GeneratorWaveform::Sine;
    e.frequencyHz = 1000.0f;
    e.levelDb = -12.0f;
    const auto out = run(e, 48000, 256);
    REQUIRE(toDb(peak(out)) == Catch::Approx(-12.0).margin(0.02));
    REQUIRE(frequencyOf(out, kRate) == Catch::Approx(1000.0).margin(1.5));
    // RMS of a sine is peak / sqrt(2).
    REQUIRE(toDb(rms(out)) == Catch::Approx(-12.0 - 3.0103).margin(0.02));
}

TEST_CASE("generator sine stays accurate across frequencies and sample rates") {
    for (double rate : {44100.0, 96000.0}) {
        for (float hz : {50.0f, 440.0f, 8000.0f}) {
            GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
            e.frequencyHz = hz;
            e.levelDb = -6.0f;
            const auto out = run(e, static_cast<int>(rate), 480, rate);
            REQUIRE(frequencyOf(out, rate) == Catch::Approx(hz).margin(1.5));
            REQUIRE(toDb(peak(out)) == Catch::Approx(-6.0).margin(0.05));
        }
    }
}

TEST_CASE("generator noise hits its RMS level") {
    for (auto waveform : {GeneratorWaveform::WhiteNoise, GeneratorWaveform::PinkNoise}) {
        GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
        e.waveform = waveform;
        e.levelDb = -18.0f;
        const auto out = run(e, 48000 * 20, 512);
        REQUIRE(toDb(rms(out, 4800)) == Catch::Approx(-18.0).margin(0.4));
    }
}

TEST_CASE("pink noise tilts about -3 dB per octave") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    e.waveform = GeneratorWaveform::PinkNoise;
    e.levelDb = -12.0f;
    const auto out = run(e, 48000 * 10, 512);
    // Energy of a one-octave band via a DFT-free probe: correlate with sines.
    auto bandPower = [&](double lo, double hi) {
        double total = 0.0;
        const int steps = 24;
        for (int s = 0; s < steps; ++s) {
            const double f = lo * std::pow(hi / lo, (s + 0.5) / steps);
            double re = 0.0, im = 0.0;
            for (std::size_t i = 0; i < out.size(); i += 2) {
                const double t = 2.0 * kPi * f * static_cast<double>(i) / kRate;
                re += out[i] * std::cos(t);
                im += out[i] * std::sin(t);
            }
            total += re * re + im * im;
        }
        return total;
    };
    // Log-spaced probes sample the PSD, which falls 3 dB per octave: two
    // octaves apart is 6 dB.
    const double a = bandPower(1000.0, 2000.0);
    const double b = bandPower(4000.0, 8000.0);
    REQUIRE(10.0 * std::log10(a / b) == Catch::Approx(6.0).margin(1.5));
}

TEST_CASE("generator noise is deterministic and block-size independent") {
    for (auto waveform : {GeneratorWaveform::WhiteNoise, GeneratorWaveform::PinkNoise,
                          GeneratorWaveform::LogSweep, GeneratorWaveform::Sine}) {
        GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
        e.waveform = waveform;
        e.seed = 1234;
        const auto a = run(e, 20000, 20000);
        const auto b = run(e, 20000, 64);
        const auto c = run(e, 20000, 37);
        REQUIRE(a == b);
        REQUIRE(a == c);
    }
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    e.waveform = GeneratorWaveform::WhiteNoise;
    e.seed = 1;
    const auto s1 = run(e, 2000, 256);
    e.seed = 2;
    const auto s2 = run(e, 2000, 256);
    REQUIRE(s1 != s2);
}

TEST_CASE("generator reset restarts the same sequence") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    e.waveform = GeneratorWaveform::PinkNoise;
    GeneratorProcessor p;
    p.prepare(kRate);
    p.setEffect(e);
    std::vector<float> l1(1000), r1(1000), l2(1000), r2(1000);
    p.process(l1.data(), r1.data(), 1000);
    p.reset();
    p.process(l2.data(), r2.data(), 1000);
    REQUIRE(l1 == l2);
    REQUIRE(l1 == r1);
}

TEST_CASE("log sweep rises from its start toward its end frequency") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    e.waveform = GeneratorWaveform::LogSweep;
    e.sweepStartHz = 100.0f;
    e.sweepEndHz = 6400.0f;  // six octaves
    e.sweepSeconds = 6.0f;   // one octave per second
    e.levelDb = -6.0f;
    const auto out = run(e, 48000 * 6, 512);
    auto windowFreq = [&](double startSec) {
        const std::size_t from = static_cast<std::size_t>(startSec * kRate);
        std::vector<float> w(out.begin() + static_cast<long>(from),
                             out.begin() + static_cast<long>(from + 4800));
        return frequencyOf(w, kRate);
    };
    // Centre of the first window: 0.05 s -> ~100*2^0.05 Hz.
    REQUIRE(windowFreq(0.0) == Catch::Approx(100.0 * std::pow(2.0, 0.05)).margin(15.0));
    // 3.0 s in: 800 Hz.
    REQUIRE(windowFreq(2.95) == Catch::Approx(800.0 * std::pow(2.0, 0.0)).margin(80.0));
    REQUIRE(toDb(peak(out)) == Catch::Approx(-6.0).margin(0.05));
    // The sweep loops: output continues past the period at the start frequency.
    const auto loop = run(e, 48000 * 7, 512);
    std::vector<float> w(loop.begin() + 48000 * 6, loop.begin() + 48000 * 6 + 4800);
    REQUIRE(frequencyOf(w, kRate) < 300.0);
}

TEST_CASE("generator bypass is transparent and mute silences the generated signal") {
    std::vector<float> l(256, 0.25f), r(256, -0.25f);
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    e.bypassed = true;
    GeneratorProcessor p;
    p.prepare(kRate);
    p.setEffect(e);
    p.process(l.data(), r.data(), 256);
    REQUIRE(l == std::vector<float>(256, 0.25f));
    REQUIRE(r == std::vector<float>(256, -0.25f));

    e.bypassed = false;
    e.muted = true;
    e.addToSignal = true;
    p.setEffect(e);
    p.process(l.data(), r.data(), 256);
    REQUIRE(l == std::vector<float>(256, 0.25f));  // add mode + mute: input untouched

    e.addToSignal = false;
    p.setEffect(e);
    p.process(l.data(), r.data(), 256);
    REQUIRE(peak(l) == 0.0);  // replace mode + mute: silence
}

TEST_CASE("generator add mode sums with the incoming signal") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    e.addToSignal = true;
    e.levelDb = -6.0f;
    GeneratorProcessor p;
    p.prepare(kRate);
    p.setEffect(e);
    std::vector<float> l(48000, 0.1f), r(48000, 0.1f);
    p.process(l.data(), r.data(), 48000);
    float lo = 1.0f, hi = -1.0f;
    for (float x : l) { lo = std::min(lo, x); hi = std::max(hi, x); }
    REQUIRE(hi == Catch::Approx(0.1 + 0.5012).margin(0.002));
    REQUIRE(lo == Catch::Approx(0.1 - 0.5012).margin(0.002));
}

TEST_CASE("generator non-finite input is not propagated in replace mode") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    GeneratorProcessor p;
    p.prepare(kRate);
    p.setEffect(e);
    std::vector<float> l(64, std::numeric_limits<float>::quiet_NaN()), r = l;
    p.process(l.data(), r.data(), 64);
    for (float x : l) REQUIRE(std::isfinite(x));
}

TEST_CASE("generator effect validity ranges") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    REQUIRE(pluginrack::isGeneratorEffectValid(e));
    e.levelDb = 3.0f;
    REQUIRE_FALSE(pluginrack::isGeneratorEffectValid(e));
    e.levelDb = -20.0f;
    e.sweepStartHz = 5000.0f;
    e.sweepEndHz = 100.0f;
    REQUIRE_FALSE(pluginrack::isGeneratorEffectValid(e));
    e = pluginrack::makeDefaultGeneratorEffect();
    e.frequencyHz = std::numeric_limits<float>::quiet_NaN();
    REQUIRE_FALSE(pluginrack::isGeneratorEffectValid(e));
}

namespace {

pluginrack::Scene generatorScene(const GeneratorEffect& effect, bool withRow = true) {
    pluginrack::Scene scene;
    scene.schemaVersion = 1;
    scene.name = "gen";
    scene.sampleRate = 48000;
    scene.bufferFrames = 256;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch";
    channel.layout = pluginrack::ChannelLayout::Mono;
    channel.generatorEffects = {effect};
    if (withRow) channel.chain = {{pluginrack::ChainItemType::Generator, effect.id}};
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "out";
    scene.outputs.push_back(output);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);
    return scene;
}

std::vector<float> renderScene(const pluginrack::Scene& scene, float input, int total, int block) {
    pluginrack::MixerEngine engine;
    std::string error;
    REQUIRE(engine.prepare(scene, block, &error));
    std::vector<float> result;
    std::vector<float> inL(static_cast<std::size_t>(block), input), inR = inL;
    std::vector<float> outL(static_cast<std::size_t>(block)), outR = outL;
    for (int pos = 0; pos < total; pos += block) {
        float* inPtrs[2] = {inL.data(), inR.data()};
        float* outPtrs[2] = {outL.data(), outR.data()};
        const pluginrack::AudioBlock inputs[1] = {{inPtrs, 2, block}};
        pluginrack::AudioBlock outputs[1] = {{outPtrs, 2, block}};
        engine.render(inputs, outputs);
        result.insert(result.end(), outL.begin(), outL.end());
    }
    return result;
}

} // namespace

TEST_CASE("generator chain item renders identically at any block size") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect(3);
    e.waveform = GeneratorWaveform::PinkNoise;
    e.seed = 77;
    const pluginrack::Scene scene = generatorScene(e);
    for (const auto& error : pluginrack::validate(scene)) UNSCOPED_INFO(error.message);
    REQUIRE(pluginrack::validate(scene).empty());
    const auto a = renderScene(scene, 0.0f, 9600, 64);
    const auto b = renderScene(scene, 0.0f, 9600, 192);
    REQUIRE(a == b);
    REQUIRE(peak(a) > 0.01);
}

TEST_CASE("generator chain item replaces the signal, bypass restores it") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect(1);
    const auto live = renderScene(generatorScene(e), 0.5f, 4800, 128);
    REQUIRE(peak(live) > 0.01);
    REQUIRE(std::fabs(live.back() - 0.5f) > 0.001f);  // not the input

    e.bypassed = true;
    const auto bypassed = renderScene(generatorScene(e), 0.5f, 4800, 128);
    const auto absent = renderScene(generatorScene(e, false), 0.5f, 4800, 128);
    REQUIRE(bypassed == absent);
}

TEST_CASE("generator scene round-trips and old scenes load unchanged") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect(2);
    e.waveform = GeneratorWaveform::LogSweep;
    e.levelDb = -30.0f;
    e.frequencyHz = 440.0f;
    e.sweepStartHz = 50.0f;
    e.sweepEndHz = 10000.0f;
    e.sweepSeconds = 12.0f;
    e.muted = true;
    e.addToSignal = true;
    e.seed = 99;
    const pluginrack::Scene original = generatorScene(e);
    pluginrack::Scene versioned = original;
    versioned.schemaVersion = pluginrack::kSchemaVersion;
    const std::string json = pluginrack::toJson(versioned);
    REQUIRE(json.find("\"Generator\"") != std::string::npos);
    const auto loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == versioned);

    // A scene without the field loads with an empty generator list.
    const std::string old = R"({"schemaVersion": 14, "name": "old", "sampleRate": 48000,)"
                            R"("bufferFrames": 256, "channels": [{"id": 1, "name": "mic"}],)"
                            R"("outputs": [{"id": 1, "name": "mains"}],)"
                            R"("routes": [{"channelId": 1, "outputId": 1}]})";
    const auto oldLoaded = pluginrack::fromJson(old);
    REQUIRE(oldLoaded.scene.has_value());
    REQUIRE(oldLoaded.scene->channels[0].generatorEffects.empty());
}

TEST_CASE("generator validator rejects out-of-range values and diff sees value changes") {
    GeneratorEffect e = pluginrack::makeDefaultGeneratorEffect();
    e.levelDb = 12.0f;
    REQUIRE_FALSE(pluginrack::validate(generatorScene(e)).empty());

    e = pluginrack::makeDefaultGeneratorEffect();
    const pluginrack::Scene a = generatorScene(e);
    GeneratorEffect louder = e;
    louder.levelDb = -10.0f;
    const pluginrack::Scene b = generatorScene(louder);
    const auto diff = pluginrack::diffSceneMix(a, b);
    REQUIRE_FALSE(diff.structural);
    REQUIRE(diff.valuesChanged);
}
