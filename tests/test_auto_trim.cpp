#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <vector>

#include "pluginrack/AutoTrim.h"
#include "pluginrack/LoudnessMeter.h"

namespace {

constexpr double kRate = 48000.0;
constexpr double kPi = 3.14159265358979323846;

// Feeds `seconds` of a 1 kHz sine of the given peak amplitude, optionally with
// a loud short burst at `burstPeak` once, and returns nothing: inspect learner.
void feedSine(pluginrack::AutoTrimLearner& learner, double amplitude, double seconds,
              double burstPeak = 0.0) {
    const int block = 480;
    const int blocks = static_cast<int>(seconds * kRate / block);
    double phase = 0.0;
    std::vector<float> buf(block);
    for (int b = 0; b < blocks; ++b) {
        for (int i = 0; i < block; ++i) {
            buf[static_cast<std::size_t>(i)] = static_cast<float>(amplitude * std::sin(phase));
            phase += 2.0 * kPi * 1000.0 / kRate;
        }
        if (burstPeak > 0.0 && b == blocks / 2) buf[10] = static_cast<float>(burstPeak);
        learner.feed(buf.data(), buf.data(), block);
    }
}

float referenceLufs(double amplitude) {
    pluginrack::LoudnessMeter meter;
    std::vector<float> buf(480);
    double phase = 0.0;
    float lufs = -70.0f;
    for (int b = 0; b < 400; ++b) {
        for (auto& s : buf) {
            s = static_cast<float>(amplitude * std::sin(phase));
            phase += 2.0 * kPi * 1000.0 / kRate;
        }
        lufs = meter.process(buf.data(), buf.data(), 480, kRate);
    }
    return lufs;
}

} // namespace

TEST_CASE("auto trim reaches the -18 LUFS target for a quiet source") {
    const double amp = 0.07;  // roughly -23 dBFS peak: below target, peak far from cap
    pluginrack::AutoTrimLearner learner;
    learner.start(kRate, 0.0f);
    REQUIRE(learner.active());
    feedSine(learner, amp, 4.0);
    REQUIRE_FALSE(learner.complete());
    REQUIRE(learner.progress() == Catch::Approx(0.4f).margin(0.02f));
    REQUIRE_FALSE(learner.result().valid);
    feedSine(learner, amp, 6.2);
    REQUIRE(learner.complete());
    REQUIRE(learner.progress() == 1.0f);

    const auto r = learner.result();
    REQUIRE(r.valid);
    REQUIRE(r.measuredLufs == Catch::Approx(referenceLufs(amp)).margin(0.3));
    REQUIRE(r.trimDb == Catch::Approx(-18.0f - referenceLufs(amp)).margin(0.3));
    REQUIRE_FALSE(r.limitedByPeak);
    REQUIRE_FALSE(r.outOfRange);
    // Applying the trim lands the same tone on target.
    const double after = referenceLufs(amp * std::pow(10.0, r.trimDb / 20.0));
    REQUIRE(after == Catch::Approx(-18.0).margin(0.4));
}

TEST_CASE("auto trim accounts for the trim already applied") {
    const double amp = 0.1;
    pluginrack::AutoTrimLearner a, b;
    a.start(kRate, 0.0f);
    feedSine(a, amp, 10.1);
    // Same acoustic source, but already trimmed +6 dB when measured.
    b.start(kRate, 6.0f);
    feedSine(b, amp * 2.0, 10.1);
    REQUIRE(a.result().valid);
    REQUIRE(b.result().valid);
    REQUIRE(b.result().trimDb == Catch::Approx(a.result().trimDb).margin(0.3f));
}

TEST_CASE("auto trim never lets the peak above -3 dBFS") {
    // Quiet body (about -26 LUFS) with one transient reaching -4 dBFS: the
    // loudness target wants a large boost, the peak cap allows only ~1 dB.
    const double amp = 0.04;
    pluginrack::AutoTrimLearner learner;
    learner.start(kRate, 0.0f);
    feedSine(learner, amp, 10.1, std::pow(10.0, -4.0 / 20.0));
    const auto r = learner.result();
    REQUIRE(r.valid);
    REQUIRE(r.limitedByPeak);
    REQUIRE(r.idealTrimDb > r.trimDb);
    REQUIRE(r.peakDbfs == Catch::Approx(-4.0).margin(0.05));
    REQUIRE(r.trimDb == Catch::Approx(1.0f).margin(0.1f));
    REQUIRE(r.peakDbfs + r.trimDb <= -3.0f + 0.05f);
    REQUIRE_FALSE(r.outOfRange);
    REQUIRE_FALSE(r.peakAboveCeiling);
}

TEST_CASE("auto trim reports a correction beyond the +12 dB range") {
    const double amp = 0.003;  // about -50 dBFS, needs far more than +12 dB
    pluginrack::AutoTrimLearner learner;
    learner.start(kRate, 0.0f);
    feedSine(learner, amp, 10.1);
    const auto r = learner.result();
    REQUIRE(r.valid);
    REQUIRE(r.outOfRange);
    REQUIRE(r.trimDb == 12.0f);
    REQUIRE(r.shortfallDb > 10.0f);
}

TEST_CASE("auto trim reports a correction beyond the -12 dB range") {
    // Peak a hair under full scale is fine for the ceiling math here: the
    // body is about -3 LUFS, which needs roughly -15 dB.
    const double amp = 0.9;
    pluginrack::AutoTrimLearner learner;
    learner.start(kRate, 0.0f);
    feedSine(learner, amp, 10.1);
    const auto r = learner.result();
    REQUIRE(r.valid);
    REQUIRE(r.outOfRange);
    REQUIRE(r.trimDb == -12.0f);
    REQUIRE(r.shortfallDb < -1.5f);
    // At -12 dB the peak (-12.9 dBFS) is well under the ceiling.
    REQUIRE_FALSE(r.peakAboveCeiling);
}

TEST_CASE("auto trim flags a peak that stays over the ceiling at the range floor") {
    // Float input can exceed full scale; +12 dBFS at -12 dB is still 0 dBFS.
    pluginrack::AutoTrimLearner learner;
    learner.start(kRate, 0.0f);
    feedSine(learner, 4.0, 10.1);
    const auto r = learner.result();
    REQUIRE(r.valid);
    REQUIRE(r.outOfRange);
    REQUIRE(r.trimDb == -12.0f);
    REQUIRE(r.peakAboveCeiling);
}

TEST_CASE("auto trim rejects silence and ignores pauses between phrases") {
    pluginrack::AutoTrimLearner silent;
    silent.start(kRate, 0.0f);
    std::vector<float> zeros(480, 0.0f);
    for (int i = 0; i < 1100; ++i) silent.feed(zeros.data(), zeros.data(), 480);
    REQUIRE(silent.complete());
    REQUIRE_FALSE(silent.result().valid);

    // Half tone, half silence: the gate keeps the pause out of the estimate.
    const double amp = 0.05;
    pluginrack::AutoTrimLearner gated;
    gated.start(kRate, 0.0f);
    feedSine(gated, amp, 5.0);
    for (int i = 0; i < 520; ++i) gated.feed(zeros.data(), zeros.data(), 480);
    const auto r = gated.result();
    REQUIRE(r.valid);
    REQUIRE(r.measuredLufs == Catch::Approx(referenceLufs(amp)).margin(0.5));
}

TEST_CASE("auto trim cancel and restart") {
    pluginrack::AutoTrimLearner learner;
    learner.start(kRate, 0.0f);
    feedSine(learner, 0.05, 2.0);
    learner.cancel();
    REQUIRE_FALSE(learner.active());
    REQUIRE(learner.progress() == 0.0f);
    learner.start(kRate, 0.0f);
    REQUIRE(learner.progress() == 0.0f);
}
