// Task 0: the device-free AudioEngine render harness renders silence when
// the scene carries no signal. Same construction rules as
// test_staged_commit.cpp: no devices (openDevicesNow is always false), no
// inserts, no window.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>

#include <JuceHeader.h>

#include "support/EngineHarness.h"

#include <pluginrack/Scene.h>
#include <pluginrack/StreamingWav.h>

#include <vector>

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

// Fix-round probe for review issue #1: restores a scene with a route to
// output index 1 and a bus send to bus index 0 through the real restore
// entry point, with NO refresh workaround and NO prepareToPlay (whose own
// plan rebuilds would also resolve the indexes and mask a commit-path bug).
// A silent output 1 / bus means the restore commit leaves cached indexes
// stale; signal means the commit path resolves them itself.
TEST_CASE("restored routes reach strips past index 0") {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch";
    channel.layout = pluginrack::ChannelLayout::Stereo;
    scene.channels.push_back(channel);
    pluginrack::Output first;
    first.id = 1;
    first.name = "A1";
    scene.outputs.push_back(first);
    pluginrack::Output second;
    second.id = 2;
    second.name = "A2";
    scene.outputs.push_back(second);
    pluginrack::Bus bus;
    bus.id = 3;
    bus.name = "Bus";
    scene.buses.push_back(bus);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 2;
    route.sendGainDb = 0.0f;
    scene.routes.push_back(route);
    pluginrack::BusSend send;
    send.channelId = 1;
    send.busId = 3;
    send.sendGainDb = 0.0f;
    scene.busSends.push_back(send);
    pluginrack::BusRoute busRoute;
    busRoute.busId = 3;
    busRoute.outputId = 2;
    busRoute.sendGainDb = 0.0f;
    scene.busRoutes.push_back(busRoute);

    AudioEngine engine;
    REQUIRE(engine.restoreScene(scene, false).isEmpty());
    engine.setTestInputFeed([](AudioEngine::Channel& strip, int frames) {
        const int n = juce::jmin(frames, strip.buffer.getNumSamples());
        for (int ch = 0; ch < 2; ++ch) {
            std::fill_n(strip.buffer.getWritePointer(ch), n, 0.25f);
        }
    });
    engine.render(256);

    const auto& unrouted = engine.getOutputs()[0]->buffer;
    for (int ch = 0; ch < 2; ++ch)
        CHECK(unrouted.getMagnitude(ch, 0, 256) == 0.0f);
    // Direct route (0.25) plus bus route (0.25) land on output index 1.
    const auto& routed = engine.getOutputs()[1]->buffer;
    for (int ch = 0; ch < 2; ++ch)
        CHECK(routed.getMagnitude(ch, 0, 256) > 0.1f);
    REQUIRE(engine.getBuses().size() == 1);
    const auto& busBuffer = engine.getBuses()[0]->buffer;
    for (int ch = 0; ch < 2; ++ch)
        CHECK(busBuffer.getMagnitude(ch, 0, 256) > 0.1f);
}

TEST_CASE("a bus plays a linked recording until it is cleared") {
    const juce::TemporaryFile wav(".wav");
    {
        const std::vector<float> samples(48000 * 2, 0.5f);
        pluginrack::StreamingWavWriter writer;
        REQUIRE(writer.open(wav.getFile().getFullPathName().toStdString(), 2, 48000,
                            pluginrack::WavSampleFormat::Float32));
        REQUIRE(writer.append(samples));
        REQUIRE(writer.finalize());
    }
    pluginrack::Scene scene;
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    scene.outputs.push_back(output);
    pluginrack::Bus bus;
    bus.id = 3;
    bus.name = "Bus";
    scene.buses.push_back(bus);
    pluginrack::BusRoute route;
    route.busId = 3;
    route.outputId = 1;
    scene.busRoutes.push_back(route);

    EngineHarness harness(scene, 256);
    AudioEngine& engine = harness.engine();
    REQUIRE(engine.setBusPlaybackFile(3, wav.getFile()).isEmpty());
    CHECK(engine.getBusPlaybackState(3).hasPlayer);
    CHECK(engine.getTransportState().linked == 1);
    CHECK(engine.makeScene().buses[0].playbackFile
          == wav.getFile().getFullPathName().toStdString());

    engine.playAllLinked();
    harness.renderBlock({});
    harness.renderBlock({});
    CHECK(harness.bus(0).getMagnitude(0, 256) > 0.1f);
    CHECK(harness.output(0).getMagnitude(0, 256) > 0.1f);

    engine.clearBusPlayback(3);
    harness.renderBlock({});
    CHECK(harness.bus(0).getMagnitude(0, 256) == 0.0f);
    CHECK(engine.getTransportState().linked == 0);
}
