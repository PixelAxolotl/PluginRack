#include <catch2/catch_test_macros.hpp>

#include "AutosavePolicy.h"

namespace {

// One channel, one output and one bus, each with a plugin that has state.
pluginrack::Scene rig(std::int64_t capturedAtMs) {
    const auto slot = [&](std::uint32_t id, const char* state) {
        pluginrack::InsertSlot insert;
        insert.id = id;
        insert.pluginPath = "C:/VST3/Some Plugin.vst3";
        insert.pluginName = "Some Plugin";
        insert.pluginState = state;
        insert.pluginStateCapturedAtMs = capturedAtMs;
        return insert;
    };
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.inserts.push_back(slot(10, "Y2hhbm5lbA=="));
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 2;
    output.inserts.push_back(slot(20, "b3V0cHV0"));
    scene.outputs.push_back(output);
    pluginrack::Bus bus;
    bus.id = 3;
    bus.inserts.push_back(slot(30, "YnVz"));
    scene.buses.push_back(bus);
    return scene;
}

// The same rig as makeScene(false) returns it: no plugin was asked for state.
pluginrack::Scene withoutPluginState(pluginrack::Scene scene) {
    const auto strip = [](auto& strips) {
        for (auto& owner : strips)
            for (auto& slot : owner.inserts) {
                slot.pluginState.clear();
                slot.pluginStateCapturedAtMs = 0;
            }
    };
    strip(scene.channels);
    strip(scene.outputs);
    strip(scene.buses);
    return scene;
}

} // namespace

TEST_CASE("an edit is due once the rig has been quiet", "[autosave]") {
    autosave::Schedule schedule;
    CHECK_FALSE(schedule.pending());
    CHECK_FALSE(schedule.due(1.0e9));

    CHECK(schedule.edited(1000.0));
    CHECK(schedule.pending());
    CHECK_FALSE(schedule.due(30999.0));
    CHECK(schedule.due(31000.0));

    // A second edit starts the quiet time again.
    CHECK_FALSE(schedule.edited(20000.0));
    CHECK_FALSE(schedule.due(31000.0));
    CHECK(schedule.due(50000.0));

    schedule.clear();
    CHECK_FALSE(schedule.pending());
    CHECK_FALSE(schedule.due(1.0e9));
}

TEST_CASE("a hurried write does not wait for quiet", "[autosave]") {
    autosave::Schedule schedule;
    schedule.hurry(1000.0);
    CHECK(schedule.pending());
    CHECK(schedule.due(1000.0));
    // An edit right after a named save must not put the write off again.
    schedule.edited(1100.0);
    CHECK(schedule.due(1100.0));

    schedule.restart(2000.0);
    CHECK(schedule.pending());
    CHECK_FALSE(schedule.due(2000.0));
    schedule.hurry(2500.0);
    schedule.clear();
    CHECK_FALSE(schedule.due(1.0e9));
}

TEST_CASE("a control that never stops moving is saved every two minutes", "[autosave]") {
    // The main window's timer runs four times a second, and an edit lands in
    // every capture. The cap used to stay expired after the first save, so the
    // rig was read and written on every tick from then on.
    autosave::Schedule schedule;
    int writes = 0;
    for (double now = 0.0; now < 10.0 * 60.0 * 1000.0; now += 250.0) {
        schedule.edited(now);
        if (!schedule.due(now)) continue;
        ++writes;
        schedule.restart(now);
    }
    CHECK(writes == 4);
}

TEST_CASE("two captures of an idle rig have the same fingerprint", "[autosave]") {
    const auto first = autosave::observeFull(rig(1798384944866));
    const auto second = autosave::observeFull(rig(1798384950980));
    REQUIRE(first.full.has_value());
    CHECK(*first.full == *second.full);
    CHECK(first.structure == second.structure);
}

TEST_CASE("a plugin that answers late does not look edited", "[autosave]") {
    // A child that misses the capture timeout hands back its last known state,
    // marked stale. Nothing changed, so nothing needs saving.
    auto late = rig(1798384950980);
    late.channels[0].inserts[0].pluginStateStale = true;
    CHECK(*autosave::observeFull(rig(1798384944866)).full == *autosave::observeFull(late).full);
}

TEST_CASE("opening the devices of a loaded rig is not an edit", "[autosave]") {
    auto loaded = rig(1);
    loaded.sampleRate = 48000.0;
    loaded.bufferFrames = 256;
    auto opened = loaded;
    opened.sampleRate = 44100.0;
    opened.bufferFrames = 480;
    opened.channels[0].sourceDeviceId = "Microphone (2- USB Audio)";
    opened.outputs[0].deviceId = "Speakers (USB Audio)";
    CHECK(autosave::mixFingerprintOf(loaded) == autosave::mixFingerprintOf(opened));

    // A fader moved while they were still opening is one.
    opened.channels[0].gainDb = -6.0f;
    CHECK_FALSE(autosave::mixFingerprintOf(loaded) == autosave::mixFingerprintOf(opened));
}

TEST_CASE("a full look and a structural look agree on the structure", "[autosave]") {
    const auto full = autosave::observeFull(rig(1));
    const auto structural = autosave::observeStructure(withoutPluginState(rig(1)));
    CHECK_FALSE(structural.full.has_value());
    CHECK(full.structure == structural.structure);
}

TEST_CASE("an idle rig never looks changed to the safety net", "[autosave]") {
    // The order MainComponent uses: a full look, structural looks between them,
    // and an autosave capture that is adopted. Comparing across depths used to
    // report a change every time the depth switched, so an idle rig rewrote its
    // session about once a minute.
    autosave::SafetyNet net;
    std::int64_t now = 1000;
    CHECK_FALSE(net.changed(autosave::observeFull(rig(now))));
    for (int pass = 0; pass < 25; ++pass) {
        now += 30000;
        const auto look = pass % 10 == 0
                              ? autosave::observeFull(rig(now))
                              : autosave::observeStructure(withoutPluginState(rig(now)));
        CHECK_FALSE(net.changed(look));
        if (pass == 4) net.adopt(autosave::observeFull(rig(now + 5)));
    }
}

TEST_CASE("the safety net reports a plugin that changed without saying so", "[autosave]") {
    autosave::SafetyNet net;
    REQUIRE_FALSE(net.changed(autosave::observeFull(rig(1))));
    auto edited = rig(2);
    edited.buses[0].inserts[0].pluginState = "b3RoZXI=";
    // A structural look cannot see it, and must not hide it from the full one.
    CHECK_FALSE(net.changed(autosave::observeStructure(withoutPluginState(edited))));
    CHECK(net.changed(autosave::observeFull(edited)));
    CHECK_FALSE(net.changed(autosave::observeFull(edited)));
}

TEST_CASE("the safety net reports a structural change at either depth", "[autosave]") {
    auto edited = rig(2);
    edited.channels[0].gainDb = -6.0f;

    autosave::SafetyNet structural;
    REQUIRE_FALSE(structural.changed(autosave::observeFull(rig(1))));
    CHECK(structural.changed(autosave::observeStructure(withoutPluginState(edited))));

    autosave::SafetyNet full;
    REQUIRE_FALSE(full.changed(autosave::observeFull(rig(1))));
    CHECK(full.changed(autosave::observeFull(edited)));

    // Only structural looks so far: the first full one still notices.
    autosave::SafetyNet mixed;
    REQUIRE_FALSE(mixed.changed(autosave::observeStructure(withoutPluginState(rig(1)))));
    CHECK_FALSE(mixed.hasFullBaseline());
    CHECK(mixed.changed(autosave::observeFull(edited)));
    CHECK(mixed.hasFullBaseline());
}

TEST_CASE("a loaded rig is the safety net's new baseline, not a change", "[autosave]") {
    autosave::SafetyNet net;
    REQUIRE_FALSE(net.changed(autosave::observeFull(rig(1))));
    net.reset();
    CHECK_FALSE(net.hasFullBaseline());
    auto loaded = rig(2);
    loaded.outputs[0].gainDb = -3.0f;
    CHECK_FALSE(net.changed(autosave::observeFull(loaded)));
}
