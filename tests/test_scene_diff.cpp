#include <catch2/catch_test_macros.hpp>

#include "pluginrack/SceneDiff.h"

namespace {

pluginrack::Scene makeScene() {
    pluginrack::Scene scene;
    scene.name = "Session";
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "Vox";
    channel.gainDb = -3.0f;
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "Mains";
    scene.outputs.push_back(output);
    pluginrack::Bus bus;
    bus.id = 9;
    bus.name = "Reverb";
    scene.buses.push_back(bus);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);
    return scene;
}

pluginrack::InsertSlot makeInsert() {
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "C:/plugins/comp.dll";
    slot.pluginName = "Comp";
    slot.pluginUniqueId = 77;
    slot.pluginState = "AAAA";
    return slot;
}

} // namespace

TEST_CASE("an unchanged scene has no work to do") {
    const auto scene = makeScene();
    const auto diff = pluginrack::diffSceneMix(scene, scene);
    CHECK_FALSE(diff.structural);
    CHECK_FALSE(diff.valuesChanged);
}

TEST_CASE("fader and pan changes are value-only") {
    const auto live = makeScene();
    auto target = live;
    target.channels[0].gainDb = -12.0f;
    target.channels[0].pan = 0.5f;
    target.channels[0].muted = true;
    const auto diff = pluginrack::diffSceneMix(live, target);
    CHECK_FALSE(diff.structural);
    CHECK(diff.valuesChanged);
}

TEST_CASE("layout is mix data and stays value-only") {
    const auto live = makeScene();
    auto target = live;
    target.channels[0].layout = pluginrack::ChannelLayout::Stereo;
    const auto diff = pluginrack::diffSceneMix(live, target);
    CHECK_FALSE(diff.structural);
    CHECK(diff.valuesChanged);
}

TEST_CASE("record names are mix values that stay value-only") {
    const auto live = makeScene();
    for (int field = 0; field < 3; ++field) {
        auto target = live;
        if (field == 0) target.channels[0].recordName = "Lead vocal";
        else if (field == 1) target.outputs[0].recordName = "Main mix";
        else target.buses[0].recordName = "Reverb bus";
        const auto diff = pluginrack::diffSceneMix(live, target);
        CHECK_FALSE(diff.structural);
        CHECK(diff.valuesChanged);
    }
}

TEST_CASE("plugin state changes are value-only") {
    auto live = makeScene();
    live.channels[0].inserts.push_back(makeInsert());
    auto target = live;
    target.channels[0].inserts[0].pluginState = "BBBB";
    const auto diff = pluginrack::diffSceneMix(live, target);
    CHECK_FALSE(diff.structural);
    CHECK(diff.valuesChanged);
}

TEST_CASE("an empty target plugin state rebuilds instead of silently skipping") {
    auto live = makeScene();
    live.channels[0].inserts.push_back(makeInsert());
    auto target = live;
    target.channels[0].inserts[0].pluginState.clear();
    const auto diff = pluginrack::diffSceneMix(live, target);
    CHECK(diff.structural);
    CHECK_FALSE(diff.valuesChanged);
}

TEST_CASE("adding or replacing a plugin is structural") {
    auto live = makeScene();
    live.channels[0].inserts.push_back(makeInsert());
    auto added = live;
    added.channels[0].inserts.push_back(makeInsert());
    added.channels[0].inserts[1].id = 4;
    CHECK(pluginrack::diffSceneMix(live, added).structural);

    auto replaced = live;
    replaced.channels[0].inserts[0].pluginPath = "C:/plugins/other.dll";
    CHECK(pluginrack::diffSceneMix(live, replaced).structural);
}

TEST_CASE("chain edits are structural and bus values are value-only") {
    auto live = makeScene();
    auto chain = live;
    pluginrack::ChainItem item;
    item.type = pluginrack::ChainItemType::Eq;
    item.id = 1;
    chain.channels[0].chain.push_back(item);
    CHECK(pluginrack::diffSceneMix(live, chain).structural);

    auto bus = live;
    bus.buses[0].trimDb = -2.0f;
    bus.buses[0].gainDb = -4.0f;
    bus.buses[0].eqEnabled = false;
    const auto diff = pluginrack::diffSceneMix(live, bus);
    CHECK_FALSE(diff.structural);
    CHECK(diff.valuesChanged);

    auto added = live;
    pluginrack::Bus extra;
    extra.id = 10;
    added.buses.push_back(extra);
    CHECK(pluginrack::diffSceneMix(live, added).structural);
}

TEST_CASE("a send level is value-only and route order is not a change") {
    const auto live = makeScene();
    auto louder = live;
    louder.routes[0].sendGainDb = -6.0f;
    const auto diff = pluginrack::diffSceneMix(live, louder);
    CHECK_FALSE(diff.structural);
    CHECK(diff.valuesChanged);

    auto reordered = live;
    pluginrack::Route second;
    second.channelId = 1;
    second.outputId = 2;
    reordered.routes.push_back(second);
    reordered.outputs.push_back(pluginrack::Output{});
    reordered.outputs[1].id = 2;
    auto shuffled = reordered;
    std::swap(shuffled.routes[0], shuffled.routes[1]);
    CHECK_FALSE(pluginrack::diffSceneMix(reordered, shuffled).structural);
    CHECK_FALSE(pluginrack::diffSceneMix(reordered, shuffled).valuesChanged);
}

TEST_CASE("adding a route is structural") {
    const auto live = makeScene();
    auto target = live;
    pluginrack::Route extra;
    extra.channelId = 1;
    extra.outputId = 2;
    target.routes.push_back(extra);
    target.outputs.push_back(pluginrack::Output{});
    target.outputs[1].id = 2;
    CHECK(pluginrack::diffSceneMix(live, target).structural);
}

TEST_CASE("an added strip is structural") {
    auto live = makeScene();
    auto target = live;
    pluginrack::Channel extra;
    extra.id = 2;
    target.channels.push_back(extra);
    CHECK(pluginrack::diffSceneMix(live, target).structural);
}
