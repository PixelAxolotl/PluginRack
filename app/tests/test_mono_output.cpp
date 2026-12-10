// Task 3 (09-R3/09-R10): a mono output folds by copying L to R (the
// MixerEngine convention — no sum or average), and the fold runs before the
// "Flip L/R" swap so flipping a mono output cannot erase its content.
// Uses the device-free EngineHarness: no devices, no inserts.
//
// Setup: one stereo channel (pan 0) fed L = 1/centre, R = 0.25/centre, where
// centre = cos(pi/4) is the equal-power gain a 0 dB route splits at (see
// app/tests/test_scene_fade.cpp). The post-pan mix arriving at the output is
// therefore exactly L = 1.0, R = 0.25. A mono output must publish both legs
// at 1.0; with flip on, fold-first-then-swap still publishes both at 1.0
// (swap-first-then-fold, the old order, publishes both at 0.25).

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include <JuceHeader.h>

#include "support/EngineHarness.h"

#include <pluginrack/Scene.h>

namespace {

constexpr int kFrames = 256;
constexpr float kTol = 1e-4f;
// A 0 dB route splits centre: both legs carry the equal-power pan gain.
const float kCentre = std::cos(juce::MathConstants<float>::pi / 4.0f);

pluginrack::Scene monoOutputScene(bool flipped) {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "stereo";
    channel.layout = pluginrack::ChannelLayout::Stereo;
    channel.inputChannels = {0, 1};
    channel.pan = 0.0f;
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    output.layout = pluginrack::ChannelLayout::Mono;
    output.flipped = flipped;
    scene.outputs.push_back(output);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = 0.0f;
    scene.routes.push_back(route);
    return scene;
}

// Pre-scales the feed by 1/centre so the post-pan mix lands at L = 1.0,
// R = 0.25 at the output.
std::array<std::vector<float>, 2> scaledFeed() {
    return {std::vector<float>(kFrames, 1.0f / kCentre),
            std::vector<float>(kFrames, 0.25f / kCentre)};
}

float legMean(const juce::AudioBuffer<float>& buffer, int leg) {
    double sum = 0.0;
    for (int i = 0; i < kFrames; ++i) sum += buffer.getSample(leg, i);
    return static_cast<float>(sum / kFrames);
}

} // namespace

TEST_CASE("mono output copies L to R") {
    EngineHarness harness(monoOutputScene(false), kFrames);
    harness.renderBlock({scaledFeed()});
    REQUIRE(harness.numOutputs() == 1);
    REQUIRE(std::abs(legMean(harness.output(0), 0) - 1.0f) <= kTol);
    REQUIRE(std::abs(legMean(harness.output(0), 1) - 1.0f) <= kTol);
}

TEST_CASE("mono output with flip keeps content") {
    EngineHarness harness(monoOutputScene(true), kFrames);
    harness.renderBlock({scaledFeed()});
    REQUIRE(harness.numOutputs() == 1);
    REQUIRE(std::abs(legMean(harness.output(0), 0) - 1.0f) <= kTol);
    REQUIRE(std::abs(legMean(harness.output(0), 1) - 1.0f) <= kTol);
}
