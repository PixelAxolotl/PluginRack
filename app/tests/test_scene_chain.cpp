// Task 6 port of the chain-resolution pin (L529). A row on the chain
// without a matching effect must heal to a default effect instead of
// leaving the card dead: scenes written by earlier builds carry rows such
// as Dynamics 2 next to effects 1 and 3, and validation tolerates them,
// so the restore path fills the gap.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"

#include <pluginrack/Scene.h>
#include <pluginrack/SceneValidator.h>

TEST_CASE("removing an insert retargets its taps and prunes its tap point") {
    // A VST insert row can be deleted from the rack. Its Item taps must fall
    // back to Output (the post-fader signal render already uses) and its tap
    // point ring must go, or the next save fails validation.
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch";
    pluginrack::InsertSlot insert;
    insert.id = 1;
    insert.pluginPath = "/nonexistent/pluginrack-test-plugin.vst3";
    channel.inserts.push_back(insert);
    channel.chain.push_back({pluginrack::ChainItemType::Insert, 1});
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    scene.outputs.push_back(output);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.tap = {pluginrack::Tap::Kind::Item, 1, true, pluginrack::ChainItemType::Insert};
    scene.routes.push_back(route);

    AudioEngine engine;
    engine.restoreScene(scene, false); // the insert may fail to load; the row still exists
    REQUIRE(engine.getChannels().size() == 1);
    REQUIRE_FALSE(engine.getChannels()[0]->tapPoints.empty());

    engine.removePlugin(1, 1);

    const auto saved = engine.makeScene(false);
    CHECK(pluginrack::validate(saved).empty());
    REQUIRE(saved.routes.size() == 1);
    CHECK(saved.routes[0].tap.kind == pluginrack::Tap::Kind::Output);
    for (const auto& point : engine.getChannels()[0]->tapPoints) {
        CHECK_FALSE((point.tap.kind == pluginrack::Tap::Kind::Item && point.tap.itemId == 1));
    }
}

TEST_CASE("a dangling chain row heals to a default effect on restore") {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch";
    channel.effects.clear();
    channel.chain = {{pluginrack::ChainItemType::Eq, 0},
                     {pluginrack::ChainItemType::Dynamics, 7}};
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    scene.outputs.push_back(output);

    AudioEngine engine;
    REQUIRE(engine.restoreScene(scene, false).isEmpty());

    const auto recalled = engine.makeScene();
    REQUIRE(recalled.channels.size() == 1);
    bool healed = false;
    for (const auto& effect : recalled.channels[0].effects) {
        if (effect.id == 7) healed = true;
    }
    CHECK(healed);
}
