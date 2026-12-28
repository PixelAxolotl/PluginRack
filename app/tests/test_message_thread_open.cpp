// A device open started on the message thread used to deadlock: the driver
// helper closes the old stream through runOnMessageThreadAndWait while the
// message thread is blocked waiting for that helper, so every such open froze
// the UI for the full 20 s deadline and then reported a bogus timeout.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"

namespace {
const juce::String kMissing = "PluginRack test: no such device";
}

TEST_CASE("opening a missing device on the message thread does not stall") {
    juce::ScopedJuceInitialiser_GUI gui; // this thread is the message thread
    AudioEngine engine;
    const auto outputId = engine.addOutput();
    const auto channelId = engine.addChannel();

    const auto startMs = juce::Time::getMillisecondCounter();
    const auto outputError = engine.setOutputDevice(outputId, kMissing);
    const auto inputError = engine.setChannelInputDevice(channelId, kMissing);
    const auto elapsedMs = juce::Time::getMillisecondCounter() - startMs;

    CHECK(outputError.isNotEmpty());
    CHECK(inputError.isNotEmpty());
    CHECK_FALSE(outputError.startsWith("Timed out"));
    CHECK_FALSE(inputError.startsWith("Timed out"));
    CHECK(elapsedMs < 15000);
}

TEST_CASE("a refused input shows its error on every strip it feeds") {
    juce::ScopedJuceInitialiser_GUI gui;
    AudioEngine engine;
    engine.assignChannelInputDevice(engine.addChannel(), kMissing);
    const auto error = engine.setChannelInputDevice(engine.addChannel(), kMissing);
    REQUIRE(error.isNotEmpty());

    // One capture serves all strips on a device, so its refusal silences both.
    // The strip on another input is not involved.
    CHECK(engine.getDeviceErrors().size() == 2);
}
