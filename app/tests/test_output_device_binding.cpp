#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"
#include "DeviceNames.h"

#include <pluginrack/Scene.h>

namespace {

pluginrack::Scene twoOutputScene(const juce::String& firstDevice,
                                 const juce::String& secondDevice) {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch";
    scene.channels.push_back(channel);
    pluginrack::Output first;
    first.id = 1;
    first.name = "Main";
    first.deviceId = firstDevice.toStdString();
    scene.outputs.push_back(first);
    pluginrack::Output second;
    second.id = 2;
    second.name = "Alt";
    second.deviceId = secondDevice.toStdString();
    scene.outputs.push_back(second);
    return scene;
}

juce::String outputDevice(AudioEngine& engine, std::uint32_t id) {
    return engine.getOutputDeviceState(id).deviceName;
}

} // namespace

TEST_CASE("selecting an owned output device moves the binding") {
    const juce::String device = "PluginRack test missing output";
    AudioEngine engine;
    REQUIRE(engine.restoreScene(twoOutputScene(device, {}), false).isEmpty());
    REQUIRE(outputDevice(engine, 1) == device);
    REQUIRE(outputDevice(engine, 2).isEmpty());

    // The missing endpoint fails to open, but the binding still moves before
    // that attempt: the old owner is silenced first so it never opens twice.
    const auto error = engine.setOutputDevice(2, device);
    CHECK(error.isNotEmpty());
    CHECK(isSilentDeviceName(outputDevice(engine, 1)));
    CHECK(outputDevice(engine, 2) == device);
}

TEST_CASE("restoring duplicate output devices keeps the first owner and silences the rest") {
    const juce::String device = "PluginRack test missing output";
    AudioEngine engine;
    REQUIRE(engine.restoreScene(twoOutputScene(device, device), false).isEmpty());

    CHECK(outputDevice(engine, 1) == device);
    CHECK(isSilentDeviceName(outputDevice(engine, 2)));
    const auto saved = engine.makeScene(false);
    REQUIRE(saved.outputs.size() == 2);
    CHECK(saved.outputs[0].deviceId == device.toStdString());
    CHECK(saved.outputs[1].deviceId.empty());
}
