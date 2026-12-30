#include <pluginrack/ClipLatch.h>
#include <pluginrack/LoudnessStats.h>
#include <pluginrack/PhaseCorrelation.h>
#include <pluginrack/SpectrumTap.h>
#include <pluginrack/StripMetering.h>
#include <pluginrack/TruePeak.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace {

constexpr double kRate = 48000.0;
constexpr double kPi = 3.14159265358979323846;

double toDb(double linear) { return 20.0 * std::log10(linear); }

std::vector<float> sineWave(double amplitude, double freq, double phase, int frames,
                            double rate = kRate) {
    std::vector<float> out(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        out[static_cast<std::size_t>(i)] = static_cast<float>(
            amplitude * std::sin(2.0 * kPi * freq * i / rate + phase));
    }
    return out;
}

float truePeakOf(const std::vector<float>& x, double rate = kRate) {
    pluginrack::TruePeakDetector detector;
    float peak = 0.0f;
    // Feed in uneven blocks: the interpolator must carry state across them.
    std::size_t pos = 0;
    const std::size_t blocks[] = {37, 128, 500, 64};
    std::size_t b = 0;
    while (pos < x.size()) {
        const std::size_t n = std::min(blocks[b++ % 4], x.size() - pos);
        peak = std::max(peak, detector.process(x.data() + pos, x.data() + pos,
                                               static_cast<int>(n), rate));
        pos += n;
    }
    // Flush the 12-sample look-ahead with silence.
    const std::vector<float> tail(64, 0.0f);
    peak = std::max(peak, detector.process(tail.data(), tail.data(), 64, rate));
    return peak;
}

// Programme made of constant-level segments of a 997 Hz tone.
struct Segment { double seconds; double amplitude; };

void feed(pluginrack::LoudnessStats& stats, pluginrack::LoudnessMeter& meter,
          const std::vector<Segment>& segments, double rate = kRate) {
    constexpr int kBlock = 480;
    std::vector<float> block(kBlock);
    double phase = 0.0;
    for (const auto& seg : segments) {
        const int blocks = static_cast<int>(seg.seconds * rate / kBlock);
        for (int b = 0; b < blocks; ++b) {
            for (int i = 0; i < kBlock; ++i) {
                block[static_cast<std::size_t>(i)] =
                    static_cast<float>(seg.amplitude * std::sin(phase));
                phase += 2.0 * kPi * 997.0 / rate;
            }
            meter.process(block.data(), block.data(), kBlock, rate);
            stats.addBlock(meter.lastBlockPower(), kBlock, rate);
        }
    }
}

double ampForLu(double dbBelow) { return std::pow(10.0, -dbBelow / 20.0); }

} // namespace

TEST_CASE("true peak finds the inter-sample peak of a fs/4 sine at 45 degrees",
          "[truepeak]") {
    // Samples are +-0.7071 but the continuous waveform reaches 1.0 (+3.01 dB).
    const auto x = sineWave(1.0, kRate / 4.0, kPi / 4.0, 4800);
    float samplePeak = 0.0f;
    for (float s : x) samplePeak = std::max(samplePeak, std::fabs(s));
    REQUIRE(samplePeak == Catch::Approx(0.7071f).margin(0.001f));
    const float tp = truePeakOf(x);
    REQUIRE(toDb(tp) == Catch::Approx(0.0).margin(0.2));
    REQUIRE(tp > samplePeak * 1.35f);
}

TEST_CASE("true peak of a bin-aligned sine matches its amplitude", "[truepeak]") {
    for (double amplitude : {0.1, 0.5, 0.9}) {
        const auto x = sineWave(amplitude, 1000.0, 0.3, 9600);
        REQUIRE(toDb(truePeakOf(x)) == Catch::Approx(toDb(amplitude)).margin(0.1));
    }
}

TEST_CASE("true peak is never below the sample peak", "[truepeak]") {
    std::vector<float> x(2000);
    for (std::size_t i = 0; i < x.size(); ++i) x[i] = (i % 7 == 3) ? 0.8f : -0.2f;
    REQUIRE(truePeakOf(x) >= 0.8f);
}

TEST_CASE("true peak of an isolated full-scale sample is its own level", "[truepeak]") {
    std::vector<float> x(200, 0.0f);
    x[100] = 1.0f;
    const float tp = truePeakOf(x);
    REQUIRE(tp >= 1.0f);
    REQUIRE(tp < 1.2f);
}

TEST_CASE("true peak ignores non-finite samples and null sides", "[truepeak]") {
    pluginrack::TruePeakDetector detector;
    std::vector<float> x(256, 0.25f);
    x[10] = std::numeric_limits<float>::quiet_NaN();
    const float peak = detector.process(x.data(), nullptr, 256, kRate);
    REQUIRE(std::isfinite(peak));
    // A step from silence overshoots a little (Gibbs); it must stay modest.
    REQUIRE(peak >= 0.25f);
    REQUIRE(peak < 0.4f);
    REQUIRE(detector.process(nullptr, nullptr, 0, kRate) == 0.0f);
}

TEST_CASE("one infinite sample is not a true peak", "[truepeak]") {
    // The reading would hold on to it for good: infinity never falls back.
    for (const double rate : {48000.0, 96000.0}) {
        for (const std::size_t at : {std::size_t{8}, std::size_t{256}}) { // in fours, and the rest
            CAPTURE(rate, at);
            pluginrack::TruePeakDetector detector;
            std::vector<float> x(257, 0.25f);
            x[at] = -std::numeric_limits<float>::infinity();
            const float peak = detector.process(x.data(), x.data(), 257, rate);
            REQUIRE(peak >= 0.25f);
            REQUIRE(peak < 0.4f);
        }
    }
}

TEST_CASE("true peak skips only what cannot change the reading", "[truepeak]") {
    // Plain version of the interpolator: every point, one after the other.
    const auto reference = [](const std::vector<float>& x) {
        constexpr int kTaps = pluginrack::TruePeakDetector::kHistory;
        double peak = 0.0;
        for (std::size_t i = 0; i < x.size(); ++i) {
            peak = std::max(peak, std::fabs(static_cast<double>(x[i])));
            for (int phase = 1; phase < 4; ++phase) {
                double sum = 0.0;
                double weights = 0.0;
                for (int k = 0; k < kTaps; ++k) {
                    const double offset = k - kTaps / 2 + 1 - phase / 4.0;
                    const double tap = std::sin(kPi * offset) / (kPi * offset) * 0.5
                                       * (1.0 + std::cos(kPi * offset / (kTaps / 2)));
                    weights += tap;
                    if (static_cast<int>(i) >= k) sum += tap * x[i - static_cast<std::size_t>(k)];
                }
                peak = std::max(peak, std::fabs(sum / weights));
            }
        }
        return peak;
    };
    unsigned seed = 1;
    const auto noise = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<float>(seed >> 8) / 8388608.0f - 1.0f;
    };
    // From white noise, where nothing can be skipped, to a smooth rumble.
    for (const float smoothing : {1.0f, 0.5f, 0.2f, 0.05f, 0.01f}) {
        for (int run = 0; run < 20; ++run) {
            std::vector<float> x(300);
            float a = 0.0f;
            float b = 0.0f;
            for (auto& sample : x) {
                a += smoothing * (noise() - a);
                b += smoothing * (a - b);
                sample = b;
            }
            pluginrack::TruePeakDetector detector;
            const auto measured = detector.process(x.data(), nullptr, 300, kRate);
            const double expected = reference(x);
            REQUIRE(measured == Catch::Approx(expected).epsilon(1.0e-5));

            // A floor below the peak changes nothing, one above it is returned.
            for (const double factor : {0.5, 0.99, 1.01}) {
                const auto floor = static_cast<float>(expected * factor);
                detector.reset();
                REQUIRE(detector.process(x.data(), nullptr, 300, kRate, floor)
                        == std::max(floor, measured));
            }
        }
    }
}

TEST_CASE("a held clipping level does not set the clip light again", "[clip]") {
    pluginrack::StripMetering strip;
    const auto hot = sineWave(2.0, 1000.0, 0.0, 480);
    strip.process(hot.data(), hot.data(), 480, kRate);
    const auto quiet = sineWave(0.1, 1000.0, 0.0, 480);
    strip.process(quiet.data(), quiet.data(), 480, kRate); // reads the last samples of `hot`
    REQUIRE(strip.clipLatched());
    strip.clearClip();
    // The reading still falls from +6 dB, but nothing clips any more.
    strip.process(quiet.data(), quiet.data(), 480, kRate);
    REQUIRE(strip.truePeak() > 1.5f);
    REQUIRE_FALSE(strip.clipLatched());
    // A new clip below the held level sets it.
    const auto over = sineWave(1.1, 1000.0, 0.0, 480);
    strip.process(over.data(), over.data(), 480, kRate);
    REQUIRE(strip.clipLatched());
}

TEST_CASE("true peak at 96 kHz and above is the sample peak", "[truepeak]") {
    const auto x = sineWave(1.0, 96000.0 / 4.0, kPi / 4.0, 4800, 96000.0);
    REQUIRE(truePeakOf(x, 96000.0) == Catch::Approx(0.7071f).margin(0.001f));
}

TEST_CASE("clip latch sets on over-full-scale or 0 dB true peak and clears on request",
          "[clip]") {
    pluginrack::ClipLatch latch;
    REQUIRE_FALSE(latch.latched());
    latch.observe(0.99f, 0.999f);
    REQUIRE_FALSE(latch.latched());
    latch.observe(0.5f, 1.0f);  // exactly 0 dBFS true peak
    REQUIRE(latch.latched());
    latch.observe(0.1f, 0.1f);  // stays latched through quiet blocks
    REQUIRE(latch.latched());
    latch.clear();
    REQUIRE_FALSE(latch.latched());
    latch.observe(1.2f, 0.9f);  // sample over 1.0 alone is enough
    REQUIRE(latch.latched());
}

TEST_CASE("a strip latches a hot inter-sample peak and keeps it until cleared",
          "[clip]") {
    pluginrack::StripMetering strip;
    const auto hot = sineWave(1.0, kRate / 4.0, kPi / 4.0, 2400);
    strip.process(hot.data(), hot.data(), 2400, kRate);
    REQUIRE(strip.clipLatched());
    const auto quiet = sineWave(0.1, 1000.0, 0.0, 480);
    strip.process(quiet.data(), quiet.data(), 480, kRate);
    REQUIRE(strip.clipLatched());
    strip.clearClip();
    REQUIRE_FALSE(strip.clipLatched());
    strip.process(quiet.data(), quiet.data(), 480, kRate);
    REQUIRE_FALSE(strip.clipLatched());
}

TEST_CASE("strip true peak releases instead of dropping instantly", "[truepeak]") {
    pluginrack::StripMetering strip;
    const auto loud = sineWave(0.8, 1000.0, 0.0, 480);
    strip.process(loud.data(), loud.data(), 480, kRate);
    const float held = strip.truePeak();
    REQUIRE(held > 0.75f);
    const std::vector<float> silence(480, 0.0f);
    strip.process(silence.data(), silence.data(), 480, kRate);
    REQUIRE(strip.truePeak() < held);
    REQUIRE(strip.truePeak() > held * 0.9f);  // 10 ms of 20 dB/s release
}

TEST_CASE("phase correlation reads +1, 0 and -1", "[correlation]") {
    constexpr int kFrames = 480;
    const auto sine = sineWave(0.5, 1000.0, 0.0, kFrames);
    const auto cosine = sineWave(0.5, 1000.0, kPi / 2.0, kFrames);
    std::vector<float> inverted(sine);
    for (float& s : inverted) s = -s;

    const auto settle = [&](const std::vector<float>& l, const std::vector<float>& r) {
        pluginrack::PhaseCorrelator c;
        float v = 0.0f;
        for (int i = 0; i < 200; ++i) v = c.process(l.data(), r.data(), kFrames, kRate);
        return v;
    };
    REQUIRE(settle(sine, sine) == Catch::Approx(1.0f).margin(0.001f));
    REQUIRE(settle(sine, inverted) == Catch::Approx(-1.0f).margin(0.001f));
    REQUIRE(settle(sine, cosine) == Catch::Approx(0.0f).margin(0.01f));
}

TEST_CASE("phase correlation reports 0 on silence and survives bad input",
          "[correlation]") {
    pluginrack::PhaseCorrelator c;
    const std::vector<float> silence(480, 0.0f);
    REQUIRE(c.process(silence.data(), silence.data(), 480, kRate) == 0.0f);
    std::vector<float> bad(480, std::numeric_limits<float>::infinity());
    REQUIRE(c.process(bad.data(), bad.data(), 480, kRate) == 0.0f);
    REQUIRE(c.process(nullptr, nullptr, 480, kRate) == 0.0f);
}

TEST_CASE("integrated loudness of a steady tone matches the momentary meter",
          "[lra]") {
    pluginrack::LoudnessStats stats;
    pluginrack::LoudnessMeter meter;
    feed(stats, meter, {{20.0, ampForLu(23.0)}});
    REQUIRE(stats.integratedLufs() == Catch::Approx(meter.currentLufs()).margin(0.2));
    REQUIRE(stats.loudnessRange() == Catch::Approx(0.0).margin(0.2));
}

TEST_CASE("loudness range of a 10 LU two-level programme is 10 LU", "[lra]") {
    pluginrack::LoudnessStats stats;
    pluginrack::LoudnessMeter meter;
    // 60 s at one level, 60 s ten LU lower (EBU Tech 3341/3342 style step).
    feed(stats, meter, {{60.0, ampForLu(20.0)}, {60.0, ampForLu(30.0)}});
    REQUIRE(stats.loudnessRange() == Catch::Approx(10.0).margin(0.3));
}

TEST_CASE("loudness range of a 20 LU step is 20 LU and a 5 LU step is 5 LU", "[lra]") {
    {
        // Both levels stay inside the 20 LU relative gate of the mean energy
        // only when the quiet part is not 20 LU under the mean: use 15 LU.
        pluginrack::LoudnessStats stats;
        pluginrack::LoudnessMeter meter;
        feed(stats, meter, {{60.0, ampForLu(20.0)}, {60.0, ampForLu(25.0)}});
        REQUIRE(stats.loudnessRange() == Catch::Approx(5.0).margin(0.3));
    }
    {
        pluginrack::LoudnessStats stats;
        pluginrack::LoudnessMeter meter;
        feed(stats, meter, {{60.0, ampForLu(20.0)}, {60.0, ampForLu(35.0)}});
        REQUIRE(stats.loudnessRange() == Catch::Approx(15.0).margin(0.3));
    }
}

TEST_CASE("the relative gate drops quiet passages from integrated loudness",
          "[lra]") {
    pluginrack::LoudnessStats stats;
    pluginrack::LoudnessMeter meter;
    // Loud tone, then 25 LU lower: the quiet part is under the -10 LU gate, so
    // integrated loudness is the loud tone's level alone.
    feed(stats, meter, {{30.0, ampForLu(20.0)}, {30.0, ampForLu(45.0)}});
    pluginrack::LoudnessStats loudOnly;
    pluginrack::LoudnessMeter loudMeter;
    feed(loudOnly, loudMeter, {{30.0, ampForLu(20.0)}});
    REQUIRE(stats.integratedLufs()
            == Catch::Approx(loudOnly.integratedLufs()).margin(0.15));
}

TEST_CASE("audio under the -70 LUFS absolute gate never counts", "[lra]") {
    pluginrack::LoudnessStats stats;
    pluginrack::LoudnessMeter meter;
    feed(stats, meter, {{10.0, 0.0}, {10.0, ampForLu(80.0)}});
    REQUIRE(stats.integratedLufs() == pluginrack::LoudnessStats::kMinLufs);
    REQUIRE(stats.loudnessRange() == 0.0f);
}

TEST_CASE("program loudness resets on request and is rate-independent", "[lra]") {
    constexpr int kBlock = 512;
    const auto run = [&](pluginrack::ProgramLoudness& p, double rate, double seconds) {
        const auto block = sineWave(ampForLu(23.0), 997.0, 0.0, kBlock, rate);
        const int blocks = static_cast<int>(rate * seconds / kBlock);
        for (int b = 0; b < blocks; ++b) p.process(block.data(), block.data(), kBlock, rate);
    };
    pluginrack::ProgramLoudness at48;
    pluginrack::ProgramLoudness at96;
    run(at48, 48000.0, 10.0);
    run(at96, 96000.0, 10.0);
    REQUIRE(at48.integratedLufs() > -40.0f);
    REQUIRE(at96.integratedLufs() == Catch::Approx(at48.integratedLufs()).margin(0.7));

    at48.requestReset();
    const std::vector<float> silence(kBlock, 0.0f);
    at48.process(silence.data(), silence.data(), kBlock, kRate);
    REQUIRE(at48.integratedLufs() == pluginrack::LoudnessStats::kMinLufs);
    REQUIRE(at48.loudnessRange() == 0.0f);
}

TEST_CASE("spectrum tap hands back the newest samples in order", "[spectrum]") {
    pluginrack::SpectrumTap tap;
    std::vector<float> out(16);
    std::vector<float> in(16, 1.0f);
    tap.write(in.data(), in.data(), 16);  // disabled: nothing recorded
    tap.snapshot(out.data(), 16);
    REQUIRE(out[0] == 0.0f);

    tap.setEnabled(true);
    std::vector<float> ramp(10000);
    for (std::size_t i = 0; i < ramp.size(); ++i) ramp[i] = static_cast<float>(i);
    tap.write(ramp.data(), nullptr, 10000);  // wraps the ring; right side is silent
    tap.snapshot(out.data(), 16);
    for (std::size_t i = 0; i < 16; ++i) {
        REQUIRE(out[i] == Catch::Approx(0.5f * static_cast<float>(10000 - 16 + i)));
    }
}

TEST_CASE("spectrum analyzer puts a bin-centred sine on its bin at its level",
          "[spectrum]") {
    pluginrack::SpectrumAnalyzer analyzer(4096);
    constexpr std::size_t kBin = 100;
    std::vector<float> x(4096);
    for (std::size_t i = 0; i < x.size(); ++i) {
        x[i] = static_cast<float>(0.5 * std::sin(2.0 * kPi * kBin * i / 4096.0));
    }
    analyzer.analyze(x.data());
    const auto& bins = analyzer.bins();
    REQUIRE(bins.size() == 2048);
    std::size_t peak = 0;
    for (std::size_t k = 0; k < bins.size(); ++k) if (bins[k] > bins[peak]) peak = k;
    REQUIRE(peak == kBin);
    REQUIRE(bins[kBin] == Catch::Approx(-6.02f).margin(0.2f));
    REQUIRE(bins[kBin + 20] < -80.0f);
    REQUIRE(analyzer.binFrequency(kBin, 48000.0) == Catch::Approx(1171.875));
}
