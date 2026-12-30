#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "pluginrack/SaturationEffect.h"
#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneDiff.h"
#include "pluginrack/SceneValidator.h"
#include "support/AllocCounter.h"
#include "support/FxTestHelpers.h"

namespace {

constexpr double kPi = 3.14159265358979323846;

pluginrack::SaturationEffect linearEffect(int oversampling) {
    auto effect = pluginrack::makeDefaultSaturationEffect(1);
    effect.driveDb = 0.0f;
    effect.mix = 1.0f;
    effect.oversampling = oversampling;
    return effect;
}

void runBlocks(pluginrack::SaturationProcessor& p, std::vector<float>& l, std::vector<float>& r, int block) {
    const int total = static_cast<int>(l.size());
    for (int pos = 0; pos < total; pos += block) {
        p.process(l.data() + pos, r.data() + pos, std::min(block, total - pos));
    }
}

std::vector<float> sine(double hz, float amplitude, int frames) {
    std::vector<float> out(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        out[static_cast<std::size_t>(i)] = amplitude * static_cast<float>(std::sin(2.0 * kPi * hz * i / 48000.0));
    }
    return out;
}

std::vector<float> run(const pluginrack::SaturationEffect& effect, std::vector<float> in, int block = 256) {
    pluginrack::SaturationProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    auto r = in;
    runBlocks(p, in, r, block);
    return in;
}

} // namespace

TEST_CASE("saturation reports latency only when oversampling and not bypassed") {
    auto effect = pluginrack::makeDefaultSaturationEffect(1);
    effect.oversampling = 1;
    REQUIRE(pluginrack::saturationLatencySamples(effect, 48000.0) == 0);
    effect.oversampling = 2;
    REQUIRE(pluginrack::saturationLatencySamples(effect, 48000.0) == 32);
    effect.oversampling = 4;
    REQUIRE(pluginrack::saturationLatencySamples(effect, 48000.0) == 48);
    REQUIRE(pluginrack::saturationLatencySamples(effect, 96000.0) == 48);
    effect.bypassed = true;
    REQUIRE(pluginrack::saturationLatencySamples(effect, 48000.0) == 0);
    effect.bypassed = false;
    REQUIRE(pluginrack::saturationLatencySamples(effect, 0.0) == 0);
    effect.oversampling = 3; // unsupported: treated as 2x
    REQUIRE(pluginrack::saturationLatencySamples(effect, 48000.0) == 32);
}

TEST_CASE("saturation impulse peaks exactly at the reported latency") {
    for (const int os : {1, 2, 4}) {
        const auto effect = linearEffect(os);
        std::vector<float> in(2000, 0.0f);
        in[0] = 0.001f; // small enough for tanh to be linear
        const auto out = run(effect, in);
        std::size_t peak = 0;
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (std::fabs(out[i]) > std::fabs(out[peak])) peak = i;
        }
        REQUIRE(static_cast<int>(peak) == pluginrack::saturationLatencySamples(effect, 48000.0));
        REQUIRE(out[peak] / 0.001f > 0.8f);
        REQUIRE(out[peak] / 0.001f < 1.1f);
        REQUIRE(fxtest::allFinite(out));
    }
}

TEST_CASE("saturation oversampling filters are flat across the audio band") {
    for (const int os : {2, 4}) {
        for (const double hz : {100.0, 1000.0, 10000.0, 18000.0}) {
            const auto out = run(linearEffect(os), sine(hz, 0.001f, 12000));
            const double gain = fxtest::binMagnitude(out, 4000, 6000, hz, 48000.0) / 0.001;
            INFO("os=" << os << " hz=" << hz << " gain=" << gain);
            REQUIRE(gain > 0.94); // within about half a dB
            REQUIRE(gain < 1.06);
        }
    }
}

TEST_CASE("saturation oversampling reduces aliasing from hard drive") {
    // 9 kHz driven: the fifth harmonic (45 kHz) folds back to 3 kHz.
    auto effect = pluginrack::makeDefaultSaturationEffect(1);
    effect.driveDb = 18.0f;
    effect.mix = 1.0f;
    auto measure = [&](int os) {
        effect.oversampling = os;
        const auto out = run(effect, sine(9000.0, 0.9f, 20000));
        return fxtest::binMagnitude(out, 8000, 8192, 3000.0, 48000.0);
    };
    const double plain = measure(1);
    const double x2 = measure(2);
    const double x4 = measure(4);
    INFO("alias 3k: 1x=" << plain << " 2x=" << x2 << " 4x=" << x4);
    REQUIRE(plain > 0.01);
    REQUIRE(x2 < plain * 0.5);
    REQUIRE(x4 < plain * 0.1); // at least 20 dB below the non-oversampled alias
    // The wanted fundamental survives.
    effect.oversampling = 4;
    const auto out = run(effect, sine(9000.0, 0.9f, 20000));
    REQUIRE(fxtest::binMagnitude(out, 8000, 8192, 9000.0, 48000.0) > 0.5);
}

TEST_CASE("saturation curves differ and the tube curve adds even harmonics") {
    auto render = [](pluginrack::SaturationCurve curve) {
        auto effect = pluginrack::makeDefaultSaturationEffect(1);
        effect.driveDb = 12.0f;
        effect.curve = curve;
        effect.oversampling = 2;
        return run(effect, sine(1000.0, 0.5f, 24000));
    };
    const auto soft = render(pluginrack::SaturationCurve::SoftClip);
    const auto tube = render(pluginrack::SaturationCurve::Tube);
    const auto tape = render(pluginrack::SaturationCurve::Tape);
    auto harmonic = [](const std::vector<float>& x, double hz) {
        return fxtest::binMagnitude(x, 12000, 9600, hz, 48000.0);
    };
    // A symmetric curve makes odd harmonics only; the asymmetric tube adds the 2nd.
    REQUIRE(harmonic(soft, 2000.0) < 0.002);
    REQUIRE(harmonic(tube, 2000.0) > 0.02);
    REQUIRE(harmonic(soft, 3000.0) > 0.02);
    REQUIRE_FALSE(fxtest::bitEqual(soft, tape));
    REQUIRE_FALSE(fxtest::bitEqual(soft, tube));
    for (const auto* v : {&soft, &tube, &tape}) {
        REQUIRE(fxtest::allFinite(*v));
        for (const float s : *v) REQUIRE(std::fabs(s) < 1.5f);
    }
}

TEST_CASE("saturation curves follow the exact functions") {
    // They are fitted, so four samples can be shaped at once.
    const auto exact = [](pluginrack::SaturationCurve curve, double x) {
        if (curve == pluginrack::SaturationCurve::Tape) return 2.0 / 3.14159265358979 * std::atan(3.14159265358979 / 2.0 * x);
        if (curve == pluginrack::SaturationCurve::Tube && x < 0.0) return 0.8 * std::tanh(1.25 * x);
        return std::tanh(x);
    };
    for (const auto curve : {pluginrack::SaturationCurve::SoftClip, pluginrack::SaturationCurve::Tube, pluginrack::SaturationCurve::Tape}) {
        double worst = 0.0;
        const auto check = [&](float x) {
            const double wanted = exact(curve, x);
            worst = std::max(worst, std::fabs(pluginrack::saturationShape(curve, x) - wanted) / std::fabs(wanted));
        };
        for (int i = 1; i <= 100000; ++i) {
            check(0.0005f * static_cast<float>(i));
            check(-0.0005f * static_cast<float>(i));
        }
        for (float x = 1.0e-9f; x < 1.0e9f; x *= 1.01f) check(x);
        REQUIRE(worst < 6.0e-7);
        REQUIRE(pluginrack::saturationShape(curve, 0.0f) == 0.0f);
        REQUIRE(std::isfinite(pluginrack::saturationShape(curve, std::numeric_limits<float>::infinity())));
        REQUIRE(std::isfinite(pluginrack::saturationShape(curve, std::numeric_limits<float>::quiet_NaN())));
    }
}

TEST_CASE("saturation tone tilts the spectrum") {
    auto gainAt = [](float tone, double hz) {
        auto effect = linearEffect(1);
        effect.tone = tone;
        const auto out = run(effect, sine(hz, 0.001f, 12000));
        return fxtest::binMagnitude(out, 4000, 6000, hz, 48000.0) / 0.001;
    };
    const double ratioBright = gainAt(1.0f, 8000.0) / gainAt(1.0f, 100.0);
    const double ratioDark = gainAt(-1.0f, 8000.0) / gainAt(-1.0f, 100.0);
    REQUIRE(ratioBright > 2.5);
    REQUIRE(ratioDark < 0.4);
    REQUIRE(gainAt(0.0f, 8000.0) == Catch::Approx(gainAt(0.0f, 100.0)).epsilon(0.05));
}

TEST_CASE("saturation mix zero is the dry signal delayed by the latency") {
    for (const int os : {1, 2, 4}) {
        auto effect = pluginrack::makeDefaultSaturationEffect(1);
        effect.mix = 0.0f;
        effect.oversampling = os;
        const auto in = fxtest::noise(5000, 0.7f);
        const auto out = run(effect, in, 300);
        const int latency = pluginrack::saturationLatencySamples(effect, 48000.0);
        for (int i = 0; i < 5000; ++i) {
            const float expected = i >= latency ? in[static_cast<std::size_t>(i - latency)] : 0.0f;
            REQUIRE(out[static_cast<std::size_t>(i)] == expected);
        }
    }
}

TEST_CASE("saturation bypass is bit-exact") {
    auto effect = pluginrack::makeDefaultSaturationEffect(1);
    effect.bypassed = true;
    pluginrack::SaturationProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    const auto inL = fxtest::noise(6000, 0.9f);
    const auto inR = fxtest::noise(6000, 0.9f, 3u);
    auto l = inL;
    auto r = inR;
    runBlocks(p, l, r, 333);
    REQUIRE(fxtest::bitEqual(l, inL));
    REQUIRE(fxtest::bitEqual(r, inR));
}

TEST_CASE("saturation output is independent of block size") {
    for (const int os : {1, 2, 4}) {
        auto effect = pluginrack::makeDefaultSaturationEffect(1);
        effect.driveDb = 18.0f;
        effect.curve = pluginrack::SaturationCurve::Tube;
        effect.tone = 0.4f;
        effect.mix = 0.6f;
        effect.oversampling = os;
        const auto in = fxtest::noise(20000, 0.6f, 11u);
        const auto a = run(effect, in, 1);
        REQUIRE(fxtest::bitEqual(a, run(effect, in, 64)));
        REQUIRE(fxtest::bitEqual(a, run(effect, in, 997)));
    }
}

TEST_CASE("saturation stays bounded and decays to silence without denormals") {
    auto effect = pluginrack::makeDefaultSaturationEffect(1);
    effect.driveDb = 36.0f;
    effect.outputDb = 12.0f;
    effect.curve = pluginrack::SaturationCurve::Tape;
    effect.oversampling = 4;
    pluginrack::SaturationProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    auto l = fxtest::noise(48000, 1.0f, 21u);
    auto r = fxtest::noise(48000, 1.0f, 22u);
    runBlocks(p, l, r, 512);
    for (const float v : l) REQUIRE(std::fabs(v) < 8.0f * 1.5f); // +12 dB makeup on a unit-ish curve
    bool sawDenormal = false;
    std::vector<float> sl(48000, 0.0f), sr(48000, 0.0f);
    for (int sec = 0; sec < 12; ++sec) {
        std::fill(sl.begin(), sl.end(), 0.0f);
        std::fill(sr.begin(), sr.end(), 0.0f);
        runBlocks(p, sl, sr, 512);
        sawDenormal = sawDenormal || fxtest::anyDenormal(sl) || fxtest::anyDenormal(sr);
    }
    REQUIRE_FALSE(sawDenormal);
    REQUIRE(*std::max_element(sl.begin(), sl.end()) == 0.0f);
    REQUIRE(*std::min_element(sl.begin(), sl.end()) == 0.0f);
}

TEST_CASE("saturation recovers from non-finite input") {
    pluginrack::SaturationProcessor p;
    p.prepare(48000.0);
    p.setEffect(pluginrack::makeDefaultSaturationEffect(1));
    std::vector<float> l(2000, 0.0f), r(2000, 0.0f);
    l[7] = std::numeric_limits<float>::quiet_NaN();
    r[9] = std::numeric_limits<float>::infinity();
    runBlocks(p, l, r, 128);
    std::vector<float> l2(4000, 0.0f), r2(4000, 0.0f);
    runBlocks(p, l2, r2, 128);
    REQUIRE(fxtest::allFinite(l));
    REQUIRE(fxtest::allFinite(r));
    REQUIRE(fxtest::allFinite(l2));
    REQUIRE(*std::max_element(l2.begin(), l2.end()) == 0.0f);
}

TEST_CASE("saturation scene round trip and old scenes default") {
    auto scene = fxtest::oneChannelScene();
    auto effect = pluginrack::makeDefaultSaturationEffect(2);
    effect.driveDb = 20.0f;
    effect.curve = pluginrack::SaturationCurve::Tape;
    effect.tone = -0.25f;
    effect.mix = 0.7f;
    effect.outputDb = -3.0f;
    effect.oversampling = 4;
    scene.channels[0].saturationEffects = {effect};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Saturation, 2}};
    const auto loaded = pluginrack::fromJson(pluginrack::toJson(scene));
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->channels[0].saturationEffects == scene.channels[0].saturationEffects);
    REQUIRE(loaded.scene->channels[0].chain == scene.channels[0].chain);

    const std::string json = R"({"schemaVersion": 14, "name": "old", "sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1, "name": "mic",)"
                             R"("saturationEffects": [{"id": 2}],)"
                             R"("chain": [{"type": "Saturation", "id": 2}]}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [{"channelId": 1, "outputId": 1}]})";
    const auto old = pluginrack::fromJson(json);
    REQUIRE(old.errors.empty());
    REQUIRE(old.scene.has_value());
    REQUIRE(old.scene->channels[0].saturationEffects.size() == 1);
    REQUIRE(old.scene->channels[0].saturationEffects[0] == pluginrack::makeDefaultSaturationEffect(2));
    REQUIRE(old.scene->schemaVersion == 14);
}

TEST_CASE("saturation validator rejects out-of-range parameters") {
    auto scene = fxtest::oneChannelScene();
    scene.channels[0].saturationEffects = {pluginrack::makeDefaultSaturationEffect(1)};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Saturation, 1}};
    REQUIRE(pluginrack::validate(scene).empty());
    auto bad = scene;
    bad.channels[0].saturationEffects[0].driveDb = 80.0f;
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
    bad = scene;
    bad.channels[0].saturationEffects[0].oversampling = 3;
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
    bad = scene;
    bad.channels[0].saturationEffects[0].tone = 2.0f;
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
    bad = scene;
    bad.channels[0].saturationEffects[0].outputDb = std::numeric_limits<float>::quiet_NaN();
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
    bad = scene;
    bad.channels[0].saturationEffects[0].curve = static_cast<pluginrack::SaturationCurve>(9);
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
}

TEST_CASE("saturation scene diff: parameter change is a value change, chain change is structural") {
    auto live = fxtest::oneChannelScene();
    live.channels[0].saturationEffects = {pluginrack::makeDefaultSaturationEffect(1)};
    live.channels[0].chain = {{pluginrack::ChainItemType::Saturation, 1}};
    auto target = live;
    target.channels[0].saturationEffects[0].curve = pluginrack::SaturationCurve::Tube;
    auto diff = pluginrack::diffSceneMix(live, target);
    REQUIRE_FALSE(diff.structural);
    REQUIRE(diff.valuesChanged);
    target = live;
    target.channels[0].chain.clear();
    REQUIRE(pluginrack::diffSceneMix(live, target).structural);
}

TEST_CASE("saturation offline render matches across block sizes, bypass equals no effect, and delay equals reported latency") {
    auto scene = fxtest::oneChannelScene(256);
    auto effect = pluginrack::makeDefaultSaturationEffect(1);
    effect.driveDb = 18.0f;
    effect.oversampling = 2;
    scene.channels[0].saturationEffects = {effect};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Saturation, 1}};
    const auto a = fxtest::renderLeft(scene, 440.0f, 0.7f, 24000);
    auto smaller = scene;
    smaller.bufferFrames = 97;
    REQUIRE(fxtest::bitEqual(a, fxtest::renderLeft(smaller, 440.0f, 0.7f, 24000)));

    auto plain = scene;
    plain.channels[0].saturationEffects.clear();
    plain.channels[0].chain.clear();
    const auto dry = fxtest::renderLeft(plain, 440.0f, 0.7f, 24000);
    REQUIRE_FALSE(fxtest::bitEqual(a, dry));

    auto bypassed = scene;
    bypassed.channels[0].saturationEffects[0].bypassed = true;
    REQUIRE(fxtest::bitEqual(fxtest::renderLeft(bypassed, 440.0f, 0.7f, 24000), dry));

    // With mix 0 the strip output is the dry strip delayed by exactly the
    // latency the effect reports.
    auto dryMix = scene;
    dryMix.channels[0].saturationEffects[0].mix = 0.0f;
    const auto delayed = fxtest::renderLeft(dryMix, 440.0f, 0.7f, 24000);
    const int latency = pluginrack::saturationLatencySamples(effect, 48000.0);
    REQUIRE(latency == 32);
    for (int i = 0; i < 24000; ++i) {
        const float expected = i >= latency ? dry[static_cast<std::size_t>(i - latency)] : 0.0f;
        REQUIRE(delayed[static_cast<std::size_t>(i)] == expected);
    }
}

TEST_CASE("saturation process does not allocate") {
    for (const int os : {1, 2, 4}) {
        pluginrack::SaturationProcessor p;
        p.prepare(48000.0);
        auto effect = pluginrack::makeDefaultSaturationEffect(1);
        effect.oversampling = os;
        p.setEffect(effect);
        auto l = fxtest::noise(4096, 0.5f);
        auto r = l;
        AllocCounter::reset();
        p.process(l.data(), r.data(), 4096);
        effect.driveDb = 24.0f;
        effect.curve = pluginrack::SaturationCurve::Tape;
        p.setEffect(effect);
        p.process(l.data(), r.data(), 4096);
        REQUIRE(AllocCounter::allocations() == 0);
    }
}
