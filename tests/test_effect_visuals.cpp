#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>

#include "pluginrack/EffectVisuals.h"

using Catch::Approx;
using namespace pluginrack;

TEST_CASE("reverb profile: early bars follow the shared table and pre-delay") {
    auto fx = makeDefaultReverbEffect(1);
    fx.preDelayMs = 40.0f;
    const auto p = reverbDecayProfile(fx);
    REQUIRE(p.early.size() == static_cast<std::size_t>(ReverbProcessor::kEarlyTaps));
    for (std::size_t i = 0; i < p.early.size(); ++i) {
        CHECK(p.early[i].timeMs == Approx(40.0f + kReverbEarlyTapMs[i]));
        CHECK(p.early[i].left + p.early[i].right > 0.0f);
        if (i > 0) {
            CHECK(p.early[i].timeMs > p.early[i - 1].timeMs);
            CHECK(p.early[i].level < p.early[i - 1].level);
        }
    }
    CHECK(p.early[0].level == Approx(1.0f));
    CHECK(p.tailStartMs == Approx(40.0f + kReverbEarlyTapMs[kReverbEarlyTapCount - 1]));
}

TEST_CASE("reverb profile: tail length follows size, decays monotonically") {
    auto fx = makeDefaultReverbEffect(1);
    fx.size = 0.0f;
    const auto small = reverbDecayProfile(fx, 32);
    fx.size = 1.0f;
    const auto big = reverbDecayProfile(fx, 32);
    CHECK(small.rt60Seconds == Approx(0.25f));
    CHECK(big.rt60Seconds == Approx(6.0f));
    CHECK(big.totalMs > small.totalMs);
    REQUIRE(big.tailDb.size() == 32);
    CHECK(big.tailDb.front() == Approx(0.0f));
    CHECK(big.tailDb.back() == Approx(-60.0f));
    for (std::size_t i = 1; i < big.tailDb.size(); ++i) CHECK(big.tailDb[i] <= big.tailDb[i - 1]);
    CHECK(reverbDecayProfile(fx, 0).tailDb.size() == 2);
}

TEST_CASE("reverb profile: damping and width") {
    auto fx = makeDefaultReverbEffect(1);
    fx.damping = 0.0f;
    CHECK(reverbDecayProfile(fx).brightness == Approx(1.0f));
    fx.damping = 1.0f;
    CHECK(reverbDecayProfile(fx).brightness == Approx(0.0f));
    fx.width = 0.0f;
    auto mono = reverbDecayProfile(fx);
    CHECK(mono.tailLeft == Approx(mono.tailRight));
    fx.width = 1.0f;
    auto wide = reverbDecayProfile(fx);
    CHECK(wide.tailRight == Approx(0.0f));
    CHECK(wide.tailLeft == Approx(1.0f));
}

TEST_CASE("delay profile: repeats at multiples of time, falling by feedback") {
    auto fx = makeDefaultDelayEffect(1);
    fx.timeMs = 250.0f;
    fx.feedback = 0.5f;
    const auto r = delayRepeatProfile(fx);
    REQUIRE(r.size() >= 5);
    for (std::size_t i = 0; i < r.size(); ++i) {
        CHECK(r[i].timeMs == Approx(250.0f * static_cast<float>(i + 1)));
        CHECK(r[i].level == Approx(std::pow(0.5f, static_cast<float>(i))));
        CHECK(r[i].side == DelayRepeatSide::Both);
        if (i > 0) CHECK(r[i].level < r[i - 1].level);
    }
    // 0.5^10 is -60.2 dB, so the last drawn repeat is the 10th (index 9: -54 dB).
    CHECK(r.back().levelDb >= kDelayRepeatFloorDb);
    CHECK(r.size() == 10);
}

TEST_CASE("delay profile: ping-pong alternates left and right, first on the left") {
    auto fx = makeDefaultDelayEffect(1);
    fx.pingPong = true;
    fx.feedback = 0.7f;
    const auto r = delayRepeatProfile(fx);
    REQUIRE(r.size() > 4);
    for (std::size_t i = 0; i < r.size(); ++i)
        CHECK(r[i].side == ((i % 2 == 0) ? DelayRepeatSide::Left : DelayRepeatSide::Right));
}

TEST_CASE("delay profile: zero feedback, cap and tone") {
    auto fx = makeDefaultDelayEffect(1);
    fx.feedback = 0.0f;
    CHECK(delayRepeatProfile(fx).size() == 1);
    fx.feedback = kDelayMaxFeedback;
    CHECK(delayRepeatProfile(fx).size() <= static_cast<std::size_t>(kDelayMaxRepeats));
    fx.feedback = 0.6f;
    auto plain = delayRepeatProfile(fx);
    CHECK(plain.back().brightness == Approx(1.0f));
    CHECK(plain.back().thinness == Approx(0.0f));
    fx.highCutHz = 2000.0f;
    fx.lowCutHz = 300.0f;
    auto toned = delayRepeatProfile(fx);
    REQUIRE(toned.size() > 2);
    CHECK(toned[0].brightness == Approx(1.0f));
    CHECK(toned[1].brightness < 1.0f);
    CHECK(toned[2].brightness < toned[1].brightness);
    CHECK(toned[2].thinness > toned[1].thinness);
}

TEST_CASE("saturation curve: odd symmetry (except tube), limits and endpoints") {
    auto fx = makeDefaultSaturationEffect(1);
    fx.driveDb = 24.0f;
    fx.mix = 1.0f;
    for (auto curve : {SaturationCurve::SoftClip, SaturationCurve::Tape}) {
        fx.curve = curve;
        const auto c = saturationCurve(fx, 65);
        REQUIRE(c.size() == 65);
        for (std::size_t i = 0; i < c.size(); ++i) CHECK(c[i] == Approx(-c[c.size() - 1 - i]).margin(1e-6));
        CHECK(std::abs(c.back()) <= 1.0f);
        CHECK(c[32] == Approx(0.0f).margin(1e-6));
    }
    fx.curve = SaturationCurve::Tube;
    const auto tube = saturationCurve(fx, 65);
    CHECK(tube.back() > -tube.front());  // asymmetric
    CHECK(tube.back() <= 1.0f);
    CHECK(tube.front() >= -1.0f);
}

TEST_CASE("saturation curve: mix 0 is a straight line, output gain scales wet") {
    auto fx = makeDefaultSaturationEffect(1);
    fx.mix = 0.0f;
    const auto line = saturationCurve(fx, 11);
    for (std::size_t i = 0; i < line.size(); ++i)
        CHECK(line[i] == Approx(-1.0f + 0.2f * static_cast<float>(i)).margin(1e-6));
    fx.mix = 1.0f;
    fx.outputDb = -6.0f;
    fx.driveDb = 36.0f;
    CHECK(saturationTransfer(fx, 1.0f) == Approx(std::pow(10.0f, -6.0f / 20.0f)).epsilon(1e-3));
}

TEST_CASE("saturation curve matches the DSP function numerically") {
    for (auto curve : {SaturationCurve::SoftClip, SaturationCurve::Tube, SaturationCurve::Tape}) {
        auto fx = makeDefaultSaturationEffect(1);
        fx.curve = curve;
        fx.driveDb = 12.0f;
        fx.outputDb = -3.0f;
        fx.mix = 1.0f;
        const float drive = std::pow(10.0f, 12.0f / 20.0f);
        const float out = std::pow(10.0f, -3.0f / 20.0f);
        for (float x = -1.0f; x <= 1.0f; x += 0.125f)
            CHECK(saturationTransfer(fx, x) == Approx(saturationShape(curve, x * drive) * out).epsilon(1e-5));
    }
    // Small signals are linear at unity drive: the shaper has unity slope at 0.
    auto fx = makeDefaultSaturationEffect(1);
    fx.driveDb = 0.0f;
    fx.mix = 1.0f;
    CHECK(saturationTransfer(fx, 0.01f) == Approx(0.01f).epsilon(1e-3));
}
