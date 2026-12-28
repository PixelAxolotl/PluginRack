#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

#include "pluginrack/DynamicsEffect.h"
#include "pluginrack/LimiterEffect.h"
#include "pluginrack/MultibandEffect.h"

using namespace pluginrack;

namespace {

constexpr double kRate = 48000.0;
constexpr int kBlock = 128;

// How much there is above 4 kHz, in dB relative to everything, while a 200 Hz
// tone plays for a second and `turn` gets a position from 0 to 1 sixty times.
// What a knob adds up there is crackle.
template <class Processor, class Effect, class Turn>
double crackleDb(Processor processor, Effect effect, Turn turn) {
    const auto highPass = dsp::highPass(4000.0, kRate);
    float state[4] = {};
    double above = 0.0;
    double all = 0.0;
    std::vector<float> left(kBlock);
    std::vector<float> right(kBlock);
    for (int block = 0; block < 750; ++block) {
        const float position = std::clamp(static_cast<float>(block - 375) / 375.0f, 0.0f, 1.0f);
        if (block % 6 == 0) {
            turn(effect, position);
            processor.setEffect(effect);
        }
        for (int i = 0; i < kBlock; ++i) {
            const double t = (block * kBlock + i) / kRate;
            left[static_cast<std::size_t>(i)] = static_cast<float>(0.25 * std::sin(2.0 * dsp::kPi * 200.0 * t));
        }
        right = left;
        processor.process(left.data(), right.data(), kBlock);
        for (const float sample : left) {
            const float once = dsp::applyBiquadSample(sample, highPass, state[0], state[1]);
            const float twice = dsp::applyBiquadSample(once, highPass, state[2], state[3]);
            if (block < 375) continue;
            above += twice * twice;
            all += sample * sample;
        }
    }
    return 10.0 * std::log10(above / all + 1.0e-20);
}

constexpr double kQuiet = -90.0;

} // namespace

TEST_CASE("turning a compressor's knobs does not crackle") {
    DynamicsProcessor processor;
    processor.prepare(kRate);
    auto effect = defaultDynamicsEffects()[0];
    effect.bypassed = false;
    effect.thresholdDb = -30.0f;
    const auto crackle = [&](auto turn) { return crackleDb(processor, effect, turn); };
    CHECK(crackle([](auto&, float) {}) < kQuiet); // or the rest would say nothing
    CHECK(crackle([](auto& e, float x) { e.makeupDb = 12.0f * x; }) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.inputGainDb = 12.0f * x - 12.0f; }) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.thresholdDb = -10.0f - 30.0f * x; }) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.ratio = 1.0f + 9.0f * x; }) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.mixPercent = 100.0f * x; }) < kQuiet);
}

TEST_CASE("switching a compressor on and off does not click") {
    DynamicsProcessor processor;
    processor.prepare(kRate);
    auto effect = defaultDynamicsEffects()[0];
    effect.thresholdDb = -30.0f;
    effect.makeupDb = 9.0f;
    int block = 0;
    CHECK(crackleDb(processor, effect, [&](auto& e, float) { e.bypassed = ++block % 12 < 6; }) < kQuiet);
}

TEST_CASE("switching a compressor on during loud sound makes no burst") {
    auto effect = defaultDynamicsEffects()[0];
    effect.thresholdDb = -30.0f;
    effect.ratio = 8.0f;
    effect.attackMs = 1.0f;
    effect.makeupDb = 18.0f;
    effect.kneeDb = 0.0f;
    for (const int from : {0, 30, 60, 90, 120, 150, 180, 210}) { // places in the wave
        CAPTURE(from);
        DynamicsProcessor processor;
        processor.prepare(kRate);
        effect.bypassed = true;
        processor.setEffect(effect);
        std::vector<float> dry(9600);
        for (std::size_t i = 0; i < dry.size(); ++i)
            dry[i] = 0.7f * static_cast<float>(std::sin(2.0 * dsp::kPi * 200.0 * (i + from) / kRate));
        auto left = dry;
        auto right = dry;
        processor.process(left.data(), right.data(), 4800);
        effect.bypassed = false;
        processor.setEffect(effect);
        processor.process(left.data() + 4800, right.data() + 4800, 4800);
        for (std::size_t i = 4800; i < dry.size(); ++i) {
            CAPTURE(i);
            REQUIRE(left[i] * dry[i] >= 0.0f); // the gain is never negative
        }
        float loudest = 0.0f;
        for (std::size_t i = 4800 + 96; i < dry.size(); ++i) loudest = std::max(loudest, std::fabs(left[i]));
        REQUIRE(loudest <= 0.75f); // not above the sound without the compressor
    }
}

TEST_CASE("a bypassed compressor leaves the signal alone once it has faded out") {
    DynamicsProcessor processor;
    processor.prepare(kRate);
    auto effect = defaultDynamicsEffects()[0];
    effect.bypassed = false;
    effect.makeupDb = 9.0f;
    processor.setEffect(effect);
    std::vector<float> left(4800, 0.25f);
    auto right = left;
    processor.process(left.data(), right.data(), 4800);
    REQUIRE(left.back() != 0.25f);
    effect.bypassed = true;
    processor.setEffect(effect);
    std::fill(left.begin(), left.end(), 0.25f);
    std::fill(right.begin(), right.end(), 0.25f);
    processor.process(left.data(), right.data(), 4800); // 0.1 s
    REQUIRE(left.back() == 0.25f);
    REQUIRE(right.back() == 0.25f);
}

TEST_CASE("turning a limiter's input does not crackle") {
    LimiterProcessor processor;
    processor.prepare(kRate);
    CHECK(crackleDb(processor, makeDefaultLimiterEffect(1), [](auto& e, float x) { e.inputGainDb = 12.0f * x - 6.0f; })
          < kQuiet);
}

TEST_CASE("turning a limiter's ceiling does not crackle") {
    LimiterProcessor processor;
    processor.prepare(kRate);
    auto effect = makeDefaultLimiterEffect(1);
    effect.inputGainDb = 18.0f;
    effect.ceilingDb = -6.0f;
    const auto crackle = [&](auto turn) { return crackleDb(processor, effect, turn); };
    CHECK(crackle([](auto&, float) {}) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.ceilingDb = -12.0f * x; }) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.ceilingDb = 12.0f * x - 12.0f; }) < kQuiet);
}

TEST_CASE("turning a multiband's knobs does not crackle") {
    MultibandProcessor processor;
    processor.prepare(kRate, kBlock);
    auto effect = makeDefaultMultibandEffect(1);
    for (auto& band : effect.bands) {
        band.rangeDb = -6.0f;
        band.thresholdDb = -30.0f;
    }
    effect.outputGainDb = -3.0f;
    const auto crackle = [&](auto turn) { return crackleDb(processor, effect, turn); };
    CHECK(crackle([](auto&, float) {}) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.inputGainDb = 12.0f * x - 12.0f; }) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.outputGainDb = 12.0f * x - 12.0f; }) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.mixPercent = 100.0f * x; }) < kQuiet);
    CHECK(crackle([](auto& e, float x) { e.bands[1].makeupDb = 12.0f * x; }) < kQuiet);
}

TEST_CASE("switching a multiband's band does not click") {
    MultibandProcessor processor;
    processor.prepare(kRate, kBlock);
    auto effect = makeDefaultMultibandEffect(1);
    effect.bands[0].freqHz = 200.0f;
    for (auto& band : effect.bands) {
        band.rangeDb = -12.0f;
        band.thresholdDb = -30.0f;
    }
    effect.bands[0].makeupDb = 6.0f;
    int turns = 0;
    const auto crackle = [&](auto change) {
        turns = 0;
        return crackleDb(processor, effect, [&](auto& e, float) { change(e, ++turns % 12 < 6); });
    };
    CHECK(crackle([](auto&, bool) {}) < kQuiet);
    CHECK(crackle([](auto& e, bool on) { e.bands[0].enabled = on; }) < kQuiet);
    CHECK(crackle([](auto& e, bool on) { e.bands[0].bypassed = on; }) < kQuiet);
    CHECK(crackle([](auto& e, bool on) { e.bands[0].soloed = on; }) < kQuiet);
    CHECK(crackle([](auto& e, bool on) { e.bands[1].soloed = on; }) < kQuiet);
}
