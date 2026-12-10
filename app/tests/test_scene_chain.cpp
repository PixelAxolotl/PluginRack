// Task 6 port of the chain-resolution pin (L529). A row on the chain
// without a matching effect must heal to a default effect instead of
// leaving the card dead: scenes written by earlier builds carry rows such
// as Dynamics 2 next to effects 1 and 3, and validation tolerates them,
// so the restore path fills the gap.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"

#include <pluginrack/Scene.h>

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
