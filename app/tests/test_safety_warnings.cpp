#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "SafetyStatus.h"
#include "support/EngineHarness.h"

#include <pluginrack/SafetyWarnings.h>
#include <pluginrack/Scene.h>

#include <array>
#include <string>
#include <vector>

namespace {

bool contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

pluginrack::Scene loopbackScene(std::string outputDevice) {
    pluginrack::Scene scene;
    pluginrack::Channel loop;
    loop.id = 1;
    loop.name = "Loop";
    loop.layout = pluginrack::ChannelLayout::Stereo;
    loop.sourceKind = pluginrack::SourceKind::SystemLoopback;
    loop.sourceDeviceId = "System loopback (WASAPI)";
    loop.inputChannels = {0, 1};
    scene.channels.push_back(loop);
    pluginrack::Output mains;
    mains.id = 1;
    mains.name = "Speakers";
    mains.deviceId = std::move(outputDevice);
    scene.outputs.push_back(mains);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = 0.0f;
    scene.routes.push_back(route);
    return scene;
}

} // namespace

TEST_CASE("live warnings flag system loopback to the default endpoint without changing the mix",
          "[warnings]") {
    EngineHarness harness(loopbackScene("System Default"), 64);
    auto& engine = harness.engine();
    const float sendBefore = engine.getSendGain(1, 1);
    const bool mutedBefore = engine.getOutputs()[0]->muted.get();

    auto warnings = evaluateLiveWarnings(engine);
    REQUIRE(warnings.clipping.empty());
    REQUIRE(warnings.feedback.size() == 1);
    REQUIRE(contains(warnings.feedback[0], "Loop"));
    REQUIRE(contains(warnings.feedback[0], "Speakers"));

    std::array<std::vector<float>, 2> legs{std::vector<float>(64, 0.25f),
                                           std::vector<float>(64, 0.25f)};
    harness.renderBlock({legs});
    REQUIRE(harness.output(0).getMagnitude(0, 0, 64) > 0.1f);
    REQUIRE(engine.getSendGain(1, 1) == sendBefore);
    REQUIRE(engine.getOutputs()[0]->muted.get() == mutedBefore);
    REQUIRE(evaluateLiveWarnings(engine).feedback.size() == 1);
}

TEST_CASE("live warnings stay quiet for safe sources and named outputs", "[warnings]") {
    pluginrack::Scene scene;
    pluginrack::Channel mic;
    mic.id = 1;
    mic.name = "Mic";
    mic.sourceKind = pluginrack::SourceKind::Hardware;
    mic.sourceDeviceId = "Test Mic";
    scene.channels.push_back(mic);
    pluginrack::Channel loop;
    loop.id = 2;
    loop.name = "Loop";
    loop.sourceKind = pluginrack::SourceKind::SystemLoopback;
    loop.sourceDeviceId = "System loopback (WASAPI)";
    scene.channels.push_back(loop);
    pluginrack::Output mains;
    mains.id = 1;
    mains.name = "Speakers";
    mains.deviceId = "System Default";
    scene.outputs.push_back(mains);
    pluginrack::Output headphones;
    headphones.id = 2;
    headphones.name = "Headphones";
    headphones.deviceId = "Test Headphones";
    scene.outputs.push_back(headphones);
    pluginrack::Route micToMains;
    micToMains.channelId = 1;
    micToMains.outputId = 1;
    micToMains.sendGainDb = 0.0f;
    scene.routes.push_back(micToMains);
    pluginrack::Route loopToHeadphones;
    loopToHeadphones.channelId = 2;
    loopToHeadphones.outputId = 2;
    loopToHeadphones.sendGainDb = 0.0f;
    scene.routes.push_back(loopToHeadphones);

    EngineHarness harness(scene, 64);
    REQUIRE(evaluateLiveWarnings(harness.engine()).empty());
}

TEST_CASE("live channel mute and solo respect the route tap point", "[warnings]") {
    {
        auto scene = loopbackScene("System Default");
        scene.channels[0].muted = true;
        EngineHarness harness(scene, 64);
        REQUIRE(evaluateLiveWarnings(harness.engine()).empty());
    }
    {
        auto scene = loopbackScene("System Default");
        scene.channels[0].muted = true;
        scene.routes[0].tap.kind = pluginrack::Tap::Kind::Input;
        EngineHarness harness(scene, 64);
        REQUIRE(evaluateLiveWarnings(harness.engine()).feedback.size() == 1);
    }
    {
        auto scene = loopbackScene("System Default");
        pluginrack::Channel other;
        other.id = 2;
        other.name = "Other";
        other.sourceKind = pluginrack::SourceKind::Hardware;
        other.sourceDeviceId = "Test Mic";
        other.soloed = true;
        scene.channels.push_back(other);
        EngineHarness harness(scene, 64);
        REQUIRE(evaluateLiveWarnings(harness.engine()).empty());
    }
    {
        auto scene = loopbackScene("System Default");
        pluginrack::Channel other;
        other.id = 2;
        other.name = "Other";
        other.sourceKind = pluginrack::SourceKind::Hardware;
        other.sourceDeviceId = "Test Mic";
        other.soloed = true;
        scene.channels.push_back(other);
        scene.routes[0].tap.kind = pluginrack::Tap::Kind::Input;
        EngineHarness harness(scene, 64);
        REQUIRE(evaluateLiveWarnings(harness.engine()).feedback.size() == 1);
    }
    {
        auto scene = loopbackScene("System Default");
        scene.channels[0].soloed = true;
        EngineHarness harness(scene, 64);
        REQUIRE(evaluateLiveWarnings(harness.engine()).feedback.size() == 1);
    }
}

TEST_CASE("live bus mute only silences post-fader bus routes", "[warnings]") {
    const auto busScene = [](pluginrack::Tap::Kind routeTap) {
        pluginrack::Scene scene = loopbackScene("System Default");
        scene.routes.clear();
        pluginrack::Bus bus;
        bus.id = 10;
        bus.name = "Loop Bus";
        bus.muted = true;
        scene.buses.push_back(bus);
        pluginrack::BusSend send;
        send.channelId = 1;
        send.busId = 10;
        send.sendGainDb = 0.0f;
        scene.busSends.push_back(send);
        pluginrack::BusRoute busRoute;
        busRoute.busId = 10;
        busRoute.outputId = 1;
        busRoute.sendGainDb = 0.0f;
        busRoute.tap.kind = routeTap;
        scene.busRoutes.push_back(busRoute);
        return scene;
    };
    {
        EngineHarness harness(busScene(pluginrack::Tap::Kind::Output), 64);
        REQUIRE(evaluateLiveWarnings(harness.engine()).empty());
    }
    {
        EngineHarness harness(busScene(pluginrack::Tap::Kind::Input), 64);
        REQUIRE(evaluateLiveWarnings(harness.engine()).feedback.size() == 1);
    }
}

TEST_CASE("live warnings match the resolved Windows default named output",
          "[warnings]") {
    const std::string device = "PluginRack warnings default output";
    EngineHarness harness(loopbackScene(device), 64);
    auto& engine = harness.engine();
    REQUIRE(evaluateLiveWarnings(engine).empty());
    REQUIRE(evaluateLiveWarnings(engine, "Other named output").empty());
    const auto warnings = evaluateLiveWarnings(engine, juce::String::fromUTF8(device.c_str()));
    REQUIRE(warnings.feedback.size() == 1);
    REQUIRE(contains(warnings.feedback[0], "Speakers"));
}

TEST_CASE("a device renamed without a revision bump still raises its warning", "[warnings]") {
    EngineHarness harness(loopbackScene("Quiet Output"), 64);
    auto& engine = harness.engine();
    REQUIRE(evaluateLiveWarnings(engine, "Real Default").empty());
    const auto revision = engine.getStructureRevision();
    REQUIRE(engine.installTestOutputPlayback(1, nullptr, "Real Default", 64));
    REQUIRE(engine.getStructureRevision() == revision);
    juce::Thread::sleep(2100);
    REQUIRE(evaluateLiveWarnings(engine, "Real Default").feedback.size() == 1);
}

TEST_CASE("live clipping warnings read the strip latches without touching gain",
          "[warnings]") {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "Hot";
    channel.layout = pluginrack::ChannelLayout::Stereo;
    channel.sourceKind = pluginrack::SourceKind::Hardware;
    channel.sourceDeviceId = "Test Mic";
    channel.gainDb = 6.0f;
    channel.inputChannels = {0, 1};
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "Speakers";
    output.deviceId = "Test Output";
    scene.outputs.push_back(output);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = 0.0f;
    scene.routes.push_back(route);

    EngineHarness harness(scene, 64);
    auto& engine = harness.engine();
    std::array<std::vector<float>, 2> legs{std::vector<float>(64, 0.9f),
                                           std::vector<float>(64, 0.9f)};
    harness.renderBlock({legs});
    REQUIRE(engine.getChannels()[0]->extraMeters.clipLatched());

    const float gainBefore = engine.getChannels()[0]->gainDb.get();
    const auto warnings = evaluateLiveWarnings(engine);
    REQUIRE_FALSE(warnings.clipping.empty());
    REQUIRE(contains(warnings.clipping[0], "Hot"));
    REQUIRE(engine.getChannels()[0]->gainDb.get() == gainBefore);
    REQUIRE(engine.getChannels()[0]->extraMeters.clipLatched());
}

TEST_CASE("warning bar carries the full warning text and height", "[warnings]") {
    juce::ScopedJuceInitialiser_GUI gui;
    SafetyWarningBar bar;
    pluginrack::SafetyWarnings warnings;
    warnings.clipping = {"Hot"};
    warnings.feedback = {"'Loop' (system loopback) -> 'Speakers' (system default output)"};
    REQUIRE(bar.setWarnings(warnings));
    REQUIRE(bar.getText() == juce::String::fromUTF8(warnings.text().c_str()));
    REQUIRE(bar.preferredHeight() >= 26);
    REQUIRE_FALSE(bar.setWarnings(warnings));
    REQUIRE(bar.setWarnings({}));
    REQUIRE(bar.getText().isEmpty());
}
