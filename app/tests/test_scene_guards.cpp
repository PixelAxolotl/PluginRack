// Task 6 port of the scene-guard pins: value recall must pass the EQ
// bypassed polarity through (not store it inverted), illegal slopes snap to
// the legal set at the engine boundary, strips stop at the scene caps, and
// the last channel cannot be removed.

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include <JuceHeader.h>

#include "AudioEngine.h"

#include <pluginrack/EqEngine.h>
#include <pluginrack/Scene.h>
#include <pluginrack/SceneValidator.h>

TEST_CASE("value recall passes the EQ bypassed polarity") {
    AudioEngine engine;

    auto live = engine.makeScene();

    // Disabling a live EQ recalls as disabled, on channels and outputs.
    auto muted = live;
    muted.channels[0].eqEnabled = false;
    muted.outputs[0].eqEnabled = false;
    REQUIRE(engine.applySceneValues(muted, live).isEmpty());
    CHECK_FALSE(engine.makeScene().channels[0].eqEnabled);
    CHECK_FALSE(engine.makeScene().outputs[0].eqEnabled);

    // And re-enabling recalls as enabled again.
    live = engine.makeScene();
    auto unmuted = live;
    unmuted.channels[0].eqEnabled = true;
    unmuted.outputs[0].eqEnabled = true;
    REQUIRE(engine.applySceneValues(unmuted, live).isEmpty());
    CHECK(engine.makeScene().channels[0].eqEnabled);
    CHECK(engine.makeScene().outputs[0].eqEnabled);
}

TEST_CASE("value recall carries strip record names") {
    AudioEngine engine;
    engine.addBus("Bus");
    const auto live = engine.makeScene();
    auto target = live;
    target.channels[0].recordName = "Lead";
    target.outputs[0].recordName = "Main mix";
    target.buses[0].recordName = "Plate";
    REQUIRE(engine.applySceneValues(target, live).isEmpty());
    const auto recalled = engine.makeScene();
    REQUIRE(recalled.channels[0].recordName == "Lead");
    REQUIRE(recalled.outputs[0].recordName == "Main mix");
    REQUIRE(recalled.buses[0].recordName == "Plate");
}

TEST_CASE("value recall leaves alone what does not change") {
    AudioEngine engine;
    engine.addChannel();
    engine.addBus("Bus");
    const auto live = engine.makeScene();
    const auto before = engine.getStructureRevision();
    REQUIRE(engine.applySceneValues(live, live).isEmpty());
    CHECK(engine.getStructureRevision() == before);

    auto target = live;
    target.channels[1].gainDb = -6.0f;
    target.buses[0].trimDb = 3.0f;
    REQUIRE(engine.applySceneValues(target, live).isEmpty());
    const auto recalled = engine.makeScene();
    CHECK(recalled.channels[0] == live.channels[0]);
    CHECK(recalled.channels[1] == target.channels[1]);
    CHECK(recalled.buses[0] == target.buses[0]);
}

TEST_CASE("record names are sanitized and drop a wav suffix") {
    AudioEngine engine;
    const auto channelId = engine.getChannels().front()->id;

    engine.setRecordName(pluginrack::RecordSourceKind::Channel, channelId,
                         "  Lead: vocal?.wav  ");
    CHECK(engine.makeScene().channels[0].recordName == "Lead_ vocal_");

    engine.setRecordName(pluginrack::RecordSourceKind::Channel, channelId, "My Take.WAV");
    CHECK(engine.makeScene().channels[0].recordName == "My Take");

    engine.setRecordName(pluginrack::RecordSourceKind::Channel, channelId, " .wav ");
    CHECK(engine.makeScene().channels[0].recordName.empty());
}

TEST_CASE("the engine snaps illegal EQ slopes to the legal set") {
    AudioEngine engine;
    const auto chId = engine.getChannels().front()->id;

    auto bands = pluginrack::defaultEqBands();
    REQUIRE_FALSE(bands.empty());
    bands[0].slopeDbPerOct = 36; // the value that once slipped out of the UI
    engine.setChannelEq(chId, bands);

    const auto recalled = engine.makeScene().channels[0].eqBands;
    REQUIRE(recalled.size() == bands.size());
    CHECK(recalled[0].slopeDbPerOct == 48);
}

TEST_CASE("the engine keeps EQ bands within what can be saved") {
    AudioEngine engine;
    auto bands = pluginrack::defaultEqBands();
    bands[1].gainDb = -40.0f; // a node dragged to the bottom of the graph
    bands[2].gainDb = std::numeric_limits<float>::quiet_NaN();
    bands[2].freqHz = 1.0e6f;
    bands[2].q = 0.0f;
    engine.setChannelEq(engine.getChannels().front()->id, bands);
    engine.setOutputEq(engine.getOutputs().front()->id, bands);
    CHECK(pluginrack::validate(engine.makeScene()).empty());
}

TEST_CASE("a side chain without a usable source does not stop saving") {
    using Source = pluginrack::SideChainSource;
    AudioEngine engine;
    const auto channel = engine.getChannels().front()->id;
    const auto output = engine.getOutputs().front()->id;
    const auto bus = engine.addBus({});
    const auto tap = pluginrack::SideChainTap::PostFader;
    const auto probe = engine.addTestSideChainProbe(channel, Source::Output, output, tap);
    REQUIRE(pluginrack::validate(engine.makeScene()).empty());
    for (const auto& [source, id] : {std::pair{Source::Bus, 0u}, std::pair{Source::Channel, channel}}) {
        engine.setPluginSideChain(channel, probe, source, id, tap, 0.0f);
        CHECK(pluginrack::validate(engine.makeScene()).empty());
    }
    engine.setPluginSideChain(channel, probe, Source::Bus, bus, tap, 0.0f);
    CHECK(engine.getChannels().front()->inserts.front()->sideChainSource == Source::Bus);
}

TEST_CASE("deleting a watched strip drops its watch entry so the scene saves") {
    AudioEngine engine;
    engine.addChannel();
    REQUIRE(engine.getChannels().size() == 2);
    const auto keptId = engine.getChannels()[0]->id;
    const auto removedId = engine.getChannels()[1]->id;
    const auto outputId = engine.getOutputs().front()->id;
    engine.setWatchedDevices({
        {true, keptId},
        {true, removedId},
        {false, outputId},
    });

    REQUIRE(engine.removeChannel(removedId).isEmpty());
    const auto watched = engine.getWatchedDevices();
    REQUIRE(watched.size() == 2);
    CHECK(watched[0].isInput);
    CHECK(watched[0].stripId == keptId);
    CHECK_FALSE(watched[1].isInput);
    CHECK(watched[1].stripId == outputId);
    CHECK(pluginrack::validate(engine.makeScene()).empty());

    // A stale entry reaching the engine anyway is still filtered from the
    // captured scene, so saving cannot fail validation.
    engine.setWatchedDevices({{true, removedId}});
    CHECK(pluginrack::validate(engine.makeScene()).empty());
}

TEST_CASE("the engine refuses strips past the scene caps and keeps the last channel") {
    AudioEngine engine;
    for (int i = 0; i < 70; ++i) engine.addChannel();
    CHECK(static_cast<int>(engine.getChannels().size()) == 64);
    for (int i = 0; i < 40; ++i) engine.addOutput();
    CHECK(static_cast<int>(engine.getOutputs().size()) == 32);

    AudioEngine single;
    const auto lastId = single.getChannels().front()->id;
    const auto error = single.removeChannel(lastId);
    CHECK(error.contains("At least one channel"));
    CHECK(single.getChannels().size() == 1);
}
