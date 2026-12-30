// "Reset to Defaults" loads a rig of its own instead of clearing the live one
// piece by piece, so that nothing of the old one can be forgotten.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include <pluginrack/SceneValidator.h>

#include "DefaultRig.h"
#include "support/EngineHarness.h"

namespace {

pluginrack::Scene busyRig() {
    pluginrack::Scene scene;
    for (std::uint32_t id : {4u, 7u}) {
        pluginrack::Channel channel;
        channel.id = id;
        channel.name = "In " + std::to_string(id);
        channel.sourceDeviceId = "Mic " + std::to_string(id);
        channel.layout = pluginrack::ChannelLayout::Mono;
        channel.colourHue = 120.0f;
        channel.gainDb = -9.0f;
        channel.soloed = true;
        channel.eqEnabled = true;
        channel.eqPhaseFlip = true;
        scene.channels.push_back(channel);
    }
    for (std::uint32_t id : {2u, 3u, 5u, 6u, 8u}) {
        pluginrack::Output output;
        output.id = id;
        output.name = "Out " + std::to_string(id);
        output.colourHue = 200.0f;
        output.muted = true;
        output.monitor = id == 3;
        output.eqPhaseFlip = true;
        scene.outputs.push_back(output);
    }
    pluginrack::Bus bus;
    bus.id = 9;
    bus.name = "Reverb";
    scene.buses.push_back(bus);
    pluginrack::Route route;
    route.channelId = 4;
    route.outputId = 2;
    route.tap.kind = pluginrack::Tap::Kind::Input;
    scene.routes.push_back(route);
    pluginrack::BusSend send;
    send.channelId = 4;
    send.busId = 9;
    scene.busSends.push_back(send);
    pluginrack::BusRoute busRoute;
    busRoute.busId = 9;
    busRoute.outputId = 2;
    scene.busRoutes.push_back(busRoute);
    scene.soloMode = pluginrack::SoloMode::Listen;
    return scene;
}

} // namespace

TEST_CASE("a reset leaves nothing of the old rig but names and devices") {
    EngineHarness harness(busyRig());
    auto& engine = harness.engine();
    auto live = engine.makeScene(false);
    REQUIRE(live.audio.has_value());
    live.audio->watchedDevices = {{true, 4}, {true, 7}, {false, 5}, {false, 8}};

    const auto rig = defaultRig(live);
    CHECK(pluginrack::validate(rig).empty());
    CHECK(rig.audio->watchedDevices == std::vector<pluginrack::WatchedDevice>{{true, 4}, {false, 5}});

    REQUIRE(engine.restoreScene(rig, false).isEmpty());
    const auto now = engine.makeScene(false);
    REQUIRE(now.channels.size() == 1);
    CHECK(now.channels[0].id == 4);
    CHECK(now.channels[0].name == "In 4");
    CHECK(now.channels[0].sourceDeviceId == "Mic 4");
    CHECK(now.channels[0].layout == pluginrack::ChannelLayout::Stereo);
    CHECK(now.channels[0].gainDb == 0.0f);
    CHECK_FALSE(now.channels[0].soloed);
    CHECK_FALSE(now.channels[0].eqEnabled);
    CHECK_FALSE(now.channels[0].eqPhaseFlip);
    CHECK(now.channels[0].chain.empty());
    REQUIRE(now.outputs.size() == 3);
    for (const auto& output : now.outputs) {
        CHECK_FALSE(output.muted);
        CHECK_FALSE(output.monitor);
        CHECK_FALSE(output.eqPhaseFlip);
    }
    CHECK(now.outputs[2].name == "Out 5");
    CHECK(now.buses.empty());
    CHECK(now.busSends.empty());
    CHECK(now.busRoutes.empty());
    CHECK(now.soloMode == pluginrack::SoloMode::SoloInPlace);

    // Heard on the first output only, after the strip.
    const std::vector<float> tone(256, 0.25f);
    harness.renderBlock({{tone, tone}});
    CHECK(harness.output(0).getMagnitude(0, 0, 256) > 0.1f);
    CHECK(harness.output(1).getMagnitude(0, 0, 256) == 0.0f);
}

TEST_CASE("a reset adds the outputs that are missing") {
    auto scene = busyRig();
    scene.outputs.resize(1);
    const auto rig = defaultRig(scene);
    REQUIRE(rig.outputs.size() == 3);
    CHECK(rig.outputs[0].id == 2);
    CHECK(rig.outputs[1].id == 10); // after the bus: they share their numbers
    CHECK(rig.outputs[2].id == 11);
    CHECK(pluginrack::validate(rig).empty());
    CHECK(pluginrack::validate(defaultRig({})).empty());
}
