#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <vector>

#include "pluginrack/SaturationMeter.h"
#include "support/AllocCounter.h"

namespace {

std::vector<float> ramp(int frames, float amplitude) {
    std::vector<float> out(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i)
        out[static_cast<std::size_t>(i)] = amplitude * std::sin(0.05f * static_cast<float>(i));
    return out;
}

} // namespace

TEST_CASE("saturation meter holds the block peak and falls by the block decay") {
    pluginrack::SaturationMeter meter;
    meter.publish(0.5f, 0.8f, 256, 48000.0);
    auto levels = meter.read();
    REQUIRE(levels.inputPeak == Catch::Approx(0.5f));
    REQUIRE(levels.outputPeak == Catch::Approx(0.8f));

    meter.publish(0.0f, 0.0f, 48000, 48000.0);  // one second of silence
    levels = meter.read();
    const float expected = std::exp(-1.0f / pluginrack::kSaturationMeterFallSeconds);
    REQUIRE(levels.inputPeak == Catch::Approx(0.5f * expected).epsilon(1e-4));

    meter.publish(0.9f, 0.1f, 128, 48000.0);  // a higher peak replaces the held one
    REQUIRE(meter.read().inputPeak == Catch::Approx(0.9f));
}

TEST_CASE("saturation meter ignores non-finite peaks and copies by value") {
    pluginrack::SaturationMeter meter;
    meter.publish(std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), 64, 48000.0);
    REQUIRE(meter.read().inputPeak == 0.0f);
    REQUIRE(meter.read().outputPeak == 0.0f);
    meter.publish(0.25f, 0.5f, 64, 48000.0);
    pluginrack::SaturationMeter copy = meter;
    REQUIRE(copy.read().outputPeak == Catch::Approx(0.5f));
    meter.reset();
    REQUIRE(meter.read().inputPeak == 0.0f);
    REQUIRE(copy.read().inputPeak == Catch::Approx(0.25f));
}

TEST_CASE("metered processing is bit-identical to plain processing and does not allocate") {
    auto effect = pluginrack::makeDefaultSaturationEffect(1);
    effect.driveDb = 18.0f;
    pluginrack::SaturationProcessor plain;
    pluginrack::SaturationProcessor metered;
    plain.prepare(48000.0);
    metered.prepare(48000.0);
    plain.setEffect(effect);
    metered.setEffect(effect);
    pluginrack::SaturationMeter meter;

    auto a = ramp(512, 0.3f);
    auto b = a;
    auto aR = a;
    auto bR = a;
    plain.process(a.data(), aR.data(), 512);
    AllocCounter::reset();
    pluginrack::processSaturationMetered(metered, meter, b.data(), bR.data(), 512, 48000.0);
    REQUIRE(AllocCounter::allocations() == 0);
    REQUIRE(a == b);
    REQUIRE(aR == bR);

    const auto levels = meter.read();
    REQUIRE(levels.inputPeak == Catch::Approx(0.3f).margin(0.01f));
    float outPeak = 0.0f;
    for (float v : b) outPeak = std::max(outPeak, std::fabs(v));
    REQUIRE(levels.outputPeak == Catch::Approx(outPeak));
}

TEST_CASE("live point maps linear peaks and goes invalid on silence") {
    const auto quiet = pluginrack::saturationLivePoint({0.0f, 0.0f});
    REQUIRE_FALSE(quiet.valid);

    const auto half = pluginrack::saturationLivePoint({0.5f, 0.9f});
    REQUIRE(half.valid);
    REQUIRE(half.x == Catch::Approx(0.5f));
    REQUIRE(half.y == Catch::Approx(0.9f));
    REQUIRE(half.inputDb == Catch::Approx(-6.0206f).margin(0.01f));
    REQUIRE(half.outputDb == Catch::Approx(-0.9151f).margin(0.01f));

    const auto hot = pluginrack::saturationLivePoint({2.0f, 40.0f});
    REQUIRE(hot.x == 1.0f);
    REQUIRE(hot.y == pluginrack::kSaturationLiveMaxOutput);
    REQUIRE(hot.inputDb > 0.0f);

    const auto deadOut = pluginrack::saturationLivePoint({0.5f, 0.0f});
    REQUIRE(deadOut.valid);
    REQUIRE(deadOut.outputDb == -100.0f);
}

TEST_CASE("trail keeps the newest points oldest-first and clears on silence") {
    pluginrack::SaturationTrail trail;
    for (int i = 1; i <= 9; ++i)
        trail.push(pluginrack::saturationLivePoint({0.1f * static_cast<float>(i), 0.1f}));
    REQUIRE(trail.size() == pluginrack::SaturationTrail::kCapacity);
    REQUIRE(trail.at(0).x == Catch::Approx(0.4f));
    REQUIRE(trail.at(trail.size() - 1).x == Catch::Approx(0.9f));
    for (int i = 1; i < trail.size(); ++i)
        REQUIRE(trail.at(i).x > trail.at(i - 1).x);

    trail.push(pluginrack::saturationLivePoint({0.0f, 0.0f}));
    REQUIRE(trail.size() == 0);
}
