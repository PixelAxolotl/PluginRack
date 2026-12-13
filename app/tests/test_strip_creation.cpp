#include <catch2/catch_test_macros.hpp>

#include <cstdint>

#include <JuceHeader.h>

#include "AudioEngine.h"

#include <pluginrack/Scene.h>
#include <pluginrack/SceneLimits.h>

TEST_CASE("addChannel, addOutput, and addBus return the newly created strip IDs", "[strip_creation]") {
    AudioEngine engine;

    const auto initialChannels = engine.getChannels().size();
    const std::uint32_t channelId = engine.addChannel();
    REQUIRE(channelId != 0);
    REQUIRE(engine.getChannels().size() == initialChannels + 1);
    const auto& channel = *engine.getChannels().back();
    CHECK(channel.id == channelId);
    CHECK(channel.analyzerTap.pre.getNumSamples() == 0);
    CHECK(channel.analyzerTap.post.getNumSamples() == 0);
    CHECK(channel.buffer.getNumChannels() == 2);
    CHECK(channel.buffer.getNumSamples() > 0);
    CHECK(channel.preInsertTap.getNumSamples() == channel.buffer.getNumSamples());
    CHECK(channel.postFaderTap.getNumSamples() == channel.buffer.getNumSamples());
    CHECK(channel.renderSteps.size() == channel.chain.size());
    CHECK_FALSE(channel.fallbackSteps.empty());

    const auto initialOutputs = engine.getOutputs().size();
    const std::uint32_t outputId = engine.addOutput();
    REQUIRE(outputId != 0);
    REQUIRE(engine.getOutputs().size() == initialOutputs + 1);
    const auto& output = *engine.getOutputs().back();
    CHECK(output.id == outputId);
    CHECK(output.analyzerTap.pre.getNumSamples() == 0);
    CHECK(output.analyzerTap.post.getNumSamples() == 0);
    CHECK(output.buffer.getNumChannels() == 2);
    CHECK(output.buffer.getNumSamples() > 0);
    CHECK(output.renderSteps.size() == output.chain.size());
    CHECK_FALSE(output.fallbackSteps.empty());

    const auto initialBuses = engine.getBuses().size();
    const std::uint32_t busId = engine.addBus("FX");
    REQUIRE(busId != 0);
    REQUIRE(engine.getBuses().size() == initialBuses + 1);
    const auto& bus = *engine.getBuses().back();
    CHECK(bus.id == busId);
    CHECK(bus.name == "FX");
    CHECK(bus.analyzerTap.pre.getNumSamples() == 0);
    CHECK(bus.analyzerTap.post.getNumSamples() == 0);
    CHECK(bus.buffer.getNumChannels() == 2);
    CHECK(bus.buffer.getNumSamples() > 0);
    CHECK(bus.preInsertTap.getNumSamples() == bus.buffer.getNumSamples());
    CHECK(bus.postFaderTap.getNumSamples() == bus.buffer.getNumSamples());
    CHECK(bus.renderSteps.size() == bus.chain.size());
    CHECK_FALSE(bus.fallbackSteps.empty());
}

TEST_CASE("strip creation succeeds up to caps and returns 0 past each cap", "[strip_creation]") {
    AudioEngine engine;

    while (engine.getChannels().size() < pluginrack::kMaxChannels) {
        const std::uint32_t id = engine.addChannel();
        REQUIRE(id != 0);
        CHECK(engine.getChannels().back()->id == id);
    }
    REQUIRE(engine.getChannels().size() == pluginrack::kMaxChannels);
    CHECK(engine.addChannel() == 0);
    CHECK(engine.getChannels().size() == pluginrack::kMaxChannels);

    while (engine.getOutputs().size() < pluginrack::kMaxOutputs) {
        const std::uint32_t id = engine.addOutput();
        REQUIRE(id != 0);
        CHECK(engine.getOutputs().back()->id == id);
    }
    REQUIRE(engine.getOutputs().size() == pluginrack::kMaxOutputs);
    CHECK(engine.addOutput() == 0);
    CHECK(engine.getOutputs().size() == pluginrack::kMaxOutputs);

    while (engine.getBuses().size() < pluginrack::kMaxBuses) {
        const std::uint32_t id = engine.addBus({});
        REQUIRE(id != 0);
        CHECK(engine.getBuses().back()->id == id);
    }
    REQUIRE(engine.getBuses().size() == pluginrack::kMaxBuses);
    CHECK(engine.addBus("Overflow") == 0);
    CHECK(engine.getBuses().size() == pluginrack::kMaxBuses);
}
