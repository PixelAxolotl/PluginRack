// The Settings page next to the engine it shows: what acts at once must not be
// undone by Apply, and the page must follow what a loaded session changed.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"
#include "SettingsView.h"

#include <functional>

namespace {

template <class Control>
Control* find(juce::Component& in, const std::function<bool(Control&)>& wanted) {
    for (auto* child : in.getChildren()) {
        if (auto* control = dynamic_cast<Control*>(child); control != nullptr && wanted(*control))
            return control;
        if (auto* found = find<Control>(*child, wanted)) return found;
    }
    return nullptr;
}

juce::Button& button(SettingsView& page, const juce::String& text) {
    auto* found = find<juce::Button>(page, [&](auto& b) { return b.getButtonText().contains(text); });
    INFO(text);
    REQUIRE(found != nullptr);
    return *found;
}

void click(juce::Button& b) {
    if (b.getClickingTogglesState()) b.setToggleState(!b.getToggleState(), juce::dontSendNotification);
    REQUIRE(b.onClick);
    b.onClick();
}

const juce::String kInterface = "PluginRack test: interface";
const juce::String kOther = "PluginRack test: other";

} // namespace

TEST_CASE("Apply keeps what was switched on the Settings page meanwhile") {
    AudioEngine engine;
    engine.setLatencyCompensationEnabled(true);
    SettingsView page(engine);
    auto& dither = button(page, "non-finite");
    click(dither); // something waits for Apply now
    const auto wanted = dither.getToggleState();

    click(button(page, "ompensat"));
    REQUIRE_FALSE(engine.isLatencyCompensationEnabled());
    engine.setAutoReloadDevices(true);
    engine.setRackThumbnailFps(5);
    click(button(page, "Apply"));
    CHECK_FALSE(engine.isLatencyCompensationEnabled());
    CHECK(engine.getAutoReloadDevices());
    CHECK(engine.getRackThumbnailFps() == 5);
    CHECK(engine.getDeviceSettings().nonFiniteScrub == wanted);
}

TEST_CASE("the latency compensation box follows a loaded session") {
    AudioEngine engine;
    engine.setLatencyCompensationEnabled(true);
    SettingsView page(engine);
    auto& box = button(page, "ompensat");
    REQUIRE(box.getToggleState());
    engine.setLatencyCompensationEnabled(false);
    page.refresh();
    CHECK_FALSE(box.getToggleState());
}

TEST_CASE("a watched device stays ticked when the device list changes") {
    AudioEngine engine;
    engine.getChannels().front()->inputDeviceName = kInterface;
    SettingsView page(engine);
    click(button(page, kInterface));
    REQUIRE(engine.getWatchedDevices().size() == 1);
    const auto other = engine.addChannel();
    for (const auto& channel : engine.getChannels())
        if (channel->id == other) channel->inputDeviceName = kOther;
    page.refresh();
    CHECK(button(page, kInterface).getToggleState());
    CHECK_FALSE(button(page, kOther).getToggleState());
}

TEST_CASE("a watched input stays watched when its strips change places") {
    AudioEngine engine;
    const auto first = engine.getChannels().front()->id;
    const auto second = engine.addChannel();
    for (const auto& channel : engine.getChannels()) channel->inputDeviceName = kInterface;
    SettingsView page(engine);
    click(button(page, kInterface));
    REQUIRE(engine.getWatchedDevices().size() == 1);
    REQUIRE(engine.getWatchedDevices()[0].stripId == first);

    engine.moveChannel(second, 0);
    const auto devices = engine.getReloadableDevices();
    REQUIRE(devices.size() == 1);
    REQUIRE(devices[0].stripId == second);
    CHECK(engine.isDeviceWatched(devices[0]));
    page.refresh();
    CHECK(button(page, kInterface).getToggleState());
}
