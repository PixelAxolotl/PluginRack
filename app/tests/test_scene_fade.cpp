// Task 2 (09-R2): the scene-swap fade ramps every output, not just the first.
// Uses the device-free EngineHarness: no devices, no inserts. One mono
// channel feeds DC 1.0 to three outputs; the fade must scale all three
// identically and reach unity exactly when the counter hits 0.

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
constexpr int kFade = 512;
constexpr float kTol = 1e-5f;
// A 0 dB route splits centre: both legs carry the equal-power pan gain.
const float kCentre = std::cos(juce::MathConstants<float>::pi / 4.0f);

pluginrack::Scene threeOutputScene() {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch";
    channel.layout = pluginrack::ChannelLayout::Mono;
    channel.inputChannels = {0};
    scene.channels.push_back(channel);
    for (std::uint32_t id = 1; id <= 3; ++id) {
        pluginrack::Output output;
        output.id = id;
        output.name = "A" + std::to_string(id);
        scene.outputs.push_back(output);
        pluginrack::Route route;
        route.channelId = 1;
        route.outputId = id;
        route.sendGainDb = 0.0f;
        scene.routes.push_back(route);
    }
    return scene;
}

// Mono hardware only fills ch0; the right leg stays cleared.
std::array<std::vector<float>, 2> dcFeed() {
    return {std::vector<float>(kFrames, 1.0f), std::vector<float>(kFrames, 0.0f)};
}

void checkRamp(const juce::AudioBuffer<float>& buffer, int base) {
    for (int i = 0; i < kFrames; ++i) {
        const float expected
            = kCentre * static_cast<float>(base + i) / static_cast<float>(kFade);
        CHECK(std::abs(buffer.getSample(0, i) - expected) <= kTol);
        CHECK(std::abs(buffer.getSample(1, i) - expected) <= kTol);
    }
}

void checkUnity(const juce::AudioBuffer<float>& buffer) {
    for (int i = 0; i < kFrames; ++i) {
        CHECK(std::abs(buffer.getSample(0, i) - kCentre) <= kTol);
        CHECK(std::abs(buffer.getSample(1, i) - kCentre) <= kTol);
    }
}

} // namespace

TEST_CASE("scene fade ramps all outputs identically") {
    EngineHarness harness(threeOutputScene(), kFrames);
    REQUIRE(harness.numOutputs() == 3);
    harness.startSceneFade(kFade);

    harness.renderBlock({dcFeed()});
    for (int o = 0; o < 3; ++o) checkRamp(harness.output(o), 0);

    harness.renderBlock({dcFeed()});
    for (int o = 0; o < 3; ++o) checkRamp(harness.output(o), kFrames);

    // The 512-frame fade is spent after two 256-frame blocks: unity after.
    harness.renderBlock({dcFeed()});
    for (int o = 0; o < 3; ++o) checkUnity(harness.output(o));
}
