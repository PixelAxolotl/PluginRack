// Task 0: the device-free AudioEngine render harness renders silence when
// the scene carries no signal. Same construction rules as
// test_staged_commit.cpp: no devices (openDevicesNow is always false), no
// inserts, no window.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "support/EngineHarness.h"

#include <pluginrack/Scene.h>

TEST_CASE("harness renders silence for an empty scene") {
    pluginrack::Scene scene;
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    scene.outputs.push_back(output);

    EngineHarness harness(scene, 256);
    harness.renderBlock({});

    REQUIRE(harness.numOutputs() == 1);
    REQUIRE(harness.numBuses() == 0);
    const auto& buffer = harness.output(0);
    REQUIRE(buffer.getNumChannels() == 2);
    REQUIRE(buffer.getNumSamples() >= 256);
    for (int channel = 0; channel < buffer.getNumChannels(); ++channel) {
        for (int i = 0; i < 256; ++i) {
            CHECK(buffer.getSample(channel, i) == 0.0f);
        }
    }
}
