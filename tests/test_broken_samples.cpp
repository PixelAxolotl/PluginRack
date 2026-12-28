#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include "pluginrack/DeEsserEffect.h"
#include "pluginrack/DelayEffect.h"
#include "pluginrack/DynamicsEffect.h"
#include "pluginrack/EqEngine.h"
#include "pluginrack/FeedbackSuppressorEffect.h"
#include "pluginrack/LimiterEffect.h"
#include "pluginrack/LoudnessStats.h"
#include "pluginrack/MultibandEffect.h"
#include "pluginrack/ReverbEffect.h"
#include "pluginrack/SaturationEffect.h"
#include "pluginrack/SpectralDenoiserEffect.h"

using namespace pluginrack;

namespace {

constexpr double kRate = 48000.0;
constexpr int kBlock = 480;

// Two seconds of two tones, with `sample` once on each side.
template <class Processor> std::vector<float> render(Processor processor, float sample) {
    std::vector<float> left(200 * kBlock);
    for (std::size_t i = 0; i < left.size(); ++i) {
        const double t = 2.0 * dsp::kPi * static_cast<double>(i) / kRate;
        left[i] = static_cast<float>(0.3 * std::sin(220.0 * t) + 0.1 * std::sin(6100.0 * t));
    }
    auto right = left;
    left[20 * kBlock + 7] = sample;
    right[40 * kBlock + 101] = sample;
    for (std::size_t i = 0; i < left.size(); i += kBlock)
        processor.process(left.data() + i, right.data() + i, kBlock);
    left.insert(left.end(), right.begin(), right.end());
    return left;
}

template <class Processor> void brokenIsSilence(const Processor& processor) {
    const auto silence = render(processor, 0.0f);
    REQUIRE(silence != render(processor, 0.9f)); // the comparison would show it
    constexpr float kInfinity = std::numeric_limits<float>::infinity();
    // The large ones are what a filter in a plugin puts out while it blows up.
    for (const float broken : {std::numeric_limits<float>::quiet_NaN(), kInfinity, -kInfinity, 1.0e30f, -2.0e4f}) {
        CAPTURE(broken);
        CHECK(render(processor, broken) == silence);
    }
}

} // namespace

TEST_CASE("a broken sample is silence to every effect") {
    SECTION("EQ") {
        EqEngine eq;
        eq.prepare(kRate);
        eq.setBands({EqBand{EqType::HighPass, 80.0f, 0.0f, 0.707f, true}, EqBand{EqType::Peak, 60.0f, 6.0f, 8.0f, true}});
        brokenIsSilence(eq);
    }
    SECTION("compressor and gate") {
        for (auto effect : defaultDynamicsEffects()) {
            for (const bool rmsDetector : {false, true}) {
                effect.bypassed = false;
                effect.rmsDetector = rmsDetector;
                DynamicsProcessor processor;
                processor.prepare(kRate);
                processor.setEffect(effect);
                brokenIsSilence(processor);
            }
        }
    }
    SECTION("multiband") {
        auto effect = makeDefaultMultibandEffect(1);
        for (auto& band : effect.bands) band.rangeDb = -12.0f;
        effect.lookaheadMs = 2.0f;
        MultibandProcessor processor;
        processor.prepare(kRate, kBlock);
        processor.setEffect(effect);
        brokenIsSilence(processor);
    }
    SECTION("de-esser") {
        auto effect = makeDefaultDeEsserEffect(1);
        effect.thresholdDb = -30.0f;
        DeEsserProcessor processor;
        processor.prepare(kRate);
        processor.setEffect(effect);
        brokenIsSilence(processor);
    }
    SECTION("limiter") {
        auto effect = makeDefaultLimiterEffect(1);
        effect.inputGainDb = 12.0f;
        LimiterProcessor processor;
        processor.prepare(kRate);
        processor.setEffect(effect);
        brokenIsSilence(processor);
    }
    SECTION("saturation") {
        SaturationProcessor processor;
        processor.prepare(kRate);
        processor.setEffect(makeDefaultSaturationEffect(1));
        brokenIsSilence(processor);
    }
    SECTION("delay") {
        DelayProcessor processor;
        processor.prepare(kRate);
        processor.setEffect(makeDefaultDelayEffect(1));
        brokenIsSilence(processor);
    }
    SECTION("reverb") {
        ReverbProcessor processor;
        processor.prepare(kRate);
        processor.setEffect(makeDefaultReverbEffect(1));
        brokenIsSilence(processor);
    }
    SECTION("feedback suppressor") {
        FeedbackSuppressorProcessor processor;
        processor.prepare(kRate);
        processor.setEffect(makeDefaultFeedbackSuppressorEffect(1));
        brokenIsSilence(processor);
    }
    SECTION("denoiser") {
        SpectralDenoiserProcessor processor;
        processor.prepare(kRate);
        processor.setEffect(makeDefaultSpectralDenoiserEffect(1));
        brokenIsSilence(processor);
    }
}

TEST_CASE("a broken sample does not decide the loudness of the whole programme") {
    const auto loudness = [](float sample) {
        ProgramLoudness meter;
        std::vector<float> block(kBlock);
        for (int b = 0; b < 1000; ++b) {
            for (int i = 0; i < kBlock; ++i)
                block[static_cast<std::size_t>(i)] =
                    0.1f * static_cast<float>(std::sin(2.0 * dsp::kPi * 1000.0 * (b * kBlock + i) / kRate));
            if (b == 100) block[5] = sample;
            meter.process(block.data(), block.data(), kBlock, kRate);
        }
        return std::pair{meter.integratedLufs(), meter.momentaryLufs()};
    };
    const auto [integrated, momentary] = loudness(0.0f);
    for (const float broken : {std::numeric_limits<float>::quiet_NaN(), 1.0e30f}) {
        CAPTURE(broken);
        CHECK(std::fabs(loudness(broken).first - integrated) < 0.1f);
        CHECK(std::fabs(loudness(broken).second - momentary) < 0.1f);
    }
}
