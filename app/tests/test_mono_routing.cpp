// Task 1 (09-R1, PAN EVERYWHERE): mono strips are upmixed to stereo before
// the pan law, so every post-pan tap (bus sends, output routes) carries true
// L and R. Uses the device-free EngineHarness: no devices, no inserts.

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <vector>

#include <JuceHeader.h>

#include "support/EngineHarness.h"

#include <pluginrack/Scene.h>

namespace {

constexpr int kFrames = 256;
constexpr float kTol = 1e-4f;
constexpr float kHalfPi = juce::MathConstants<float>::pi / 4.0f;

pluginrack::Scene monoPanScene(float pan) {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "mono";
    channel.layout = pluginrack::ChannelLayout::Mono;
    channel.inputChannels = {0};
    channel.pan = pan;
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    scene.outputs.push_back(output);
    pluginrack::Bus bus;
    bus.id = 2;
    bus.name = "Bus";
    scene.buses.push_back(bus);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = 0.0f;
    scene.routes.push_back(route);
    pluginrack::BusSend send;
    send.channelId = 1;
    send.busId = 2;
    send.sendGainDb = 0.0f;
    scene.busSends.push_back(send);
    return scene;
}

// Mono hardware only fills ch0; ch1 stays cleared. The harness copies both
// legs, so feed silence on the right to mimic the device path: a missing
// upmix must read as silence, not as leaked feed.
std::array<std::vector<float>, 2> monoFeed() {
    return {std::vector<float>(kFrames, 1.0f), std::vector<float>(kFrames, 0.0f)};
}

float legMean(const juce::AudioBuffer<float>& buffer, int leg) {
    double sum = 0.0;
    for (int i = 0; i < kFrames; ++i) sum += buffer.getSample(leg, i);
    return static_cast<float>(sum / kFrames);
}

void checkLegs(const juce::AudioBuffer<float>& buffer, float expectedL, float expectedR) {
    REQUIRE(std::abs(legMean(buffer, 0) - expectedL) <= kTol);
    REQUIRE(std::abs(legMean(buffer, 1) - expectedR) <= kTol);
}

} // namespace

TEST_CASE("mono pan +1 reaches bus and output on the right leg") {
    EngineHarness harness(monoPanScene(1.0f), kFrames);
    harness.renderBlock({monoFeed()});
    REQUIRE(harness.numBuses() == 1);
    checkLegs(harness.bus(0), 0.0f, 1.0f);
    checkLegs(harness.output(0), 0.0f, 1.0f);
}

TEST_CASE("mono pan -1 reaches bus and output on the left leg") {
    EngineHarness harness(monoPanScene(-1.0f), kFrames);
    harness.renderBlock({monoFeed()});
    REQUIRE(harness.numBuses() == 1);
    checkLegs(harness.bus(0), 1.0f, 0.0f);
    checkLegs(harness.output(0), 1.0f, 0.0f);
}

TEST_CASE("mono pan 0 keeps the equal-power law") {
    EngineHarness harness(monoPanScene(0.0f), kFrames);
    harness.renderBlock({monoFeed()});
    const float centre = std::cos(kHalfPi);
    REQUIRE(harness.numBuses() == 1);
    checkLegs(harness.bus(0), centre, centre);
    checkLegs(harness.output(0), centre, centre);
}

TEST_CASE("stereo pan 0 passes both legs unchanged") {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "stereo";
    channel.layout = pluginrack::ChannelLayout::Stereo;
    channel.inputChannels = {0, 1};
    channel.pan = 0.0f;
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    scene.outputs.push_back(output);
    pluginrack::Bus bus;
    bus.id = 2;
    bus.name = "Bus";
    scene.buses.push_back(bus);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = 0.0f;
    scene.routes.push_back(route);
    pluginrack::BusSend send;
    send.channelId = 1;
    send.busId = 2;
    send.sendGainDb = 0.0f;
    scene.busSends.push_back(send);

    EngineHarness harness(scene, kFrames);
    harness.renderBlock(
        {{std::vector<float>(kFrames, 1.0f), std::vector<float>(kFrames, 0.25f)}});
    const float centre = std::cos(kHalfPi);
    REQUIRE(harness.numBuses() == 1);
    checkLegs(harness.bus(0), centre, 0.25f * centre);
    checkLegs(harness.output(0), centre, 0.25f * centre);
}

// Fix round 1: a post-fader side-chain key from a mono strip carries the
// panned stereo signal, while a pre-insert key keeps the ch0 duplication.
TEST_CASE("post-fader mono side-chain key keeps the panned stereo image") {
    pluginrack::Scene scene;
    pluginrack::Channel source;
    source.id = 1;
    source.name = "mono";
    source.layout = pluginrack::ChannelLayout::Mono;
    source.inputChannels = {0};
    source.pan = 1.0f;
    scene.channels.push_back(source);
    pluginrack::Channel host;
    host.id = 2;
    host.name = "keyed";
    host.layout = pluginrack::ChannelLayout::Stereo;
    host.inputChannels = {0, 1};
    scene.channels.push_back(host);
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    scene.outputs.push_back(output);

    EngineHarness harness(scene, kFrames);
    const std::uint32_t probe = harness.addSideChainProbe(
        2, pluginrack::SideChainSource::Channel, 1, pluginrack::SideChainTap::PostFader);
    REQUIRE(probe != 0);
    // Post-fader keys read the previous block, so the first render only arms
    // the published tap; the key lands on the second.
    harness.renderBlock({monoFeed(), {std::vector<float>(kFrames, 0.0f),
                                       std::vector<float>(kFrames, 0.0f)}});
    harness.renderBlock({monoFeed(), {std::vector<float>(kFrames, 0.0f),
                                       std::vector<float>(kFrames, 0.0f)}});
    const auto* key = harness.insertKey(2, probe);
    REQUIRE(key != nullptr);
    checkLegs(*key, 0.0f, 1.0f);
}

TEST_CASE("pre-insert mono side-chain key still duplicates ch0") {    pluginrack::Scene scene;
    pluginrack::Channel source;
    source.id = 1;
    source.name = "mono";
    source.layout = pluginrack::ChannelLayout::Mono;
    source.inputChannels = {0};
    source.pan = 1.0f;
    scene.channels.push_back(source);
    pluginrack::Channel host;
    host.id = 2;
    host.name = "keyed";
    host.layout = pluginrack::ChannelLayout::Stereo;
    host.inputChannels = {0, 1};
    scene.channels.push_back(host);
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    scene.outputs.push_back(output);

    EngineHarness harness(scene, kFrames);
    const std::uint32_t probe = harness.addSideChainProbe(
        2, pluginrack::SideChainSource::Channel, 1, pluginrack::SideChainTap::PreInsert);
    REQUIRE(probe != 0);
    harness.renderBlock({monoFeed(), {std::vector<float>(kFrames, 0.0f),
                                       std::vector<float>(kFrames, 0.0f)}});
    const auto* key = harness.insertKey(2, probe);
    REQUIRE(key != nullptr);
    checkLegs(*key, 1.0f, 1.0f);
}

// A route/bus-send Item tap whose row left the chain falls back to the
// post-fader (post-pan) buffer, so a mono strip panned hard right must still
// reach the right leg. Reached through a legacy id-only tap: it is ensured
// against the first row carrying the id (Dynamics 7), then that row is
// removed, so the resolve moves to the surviving Multiband 7 row while the
// stored ring still names Dynamics 7 and the lookup misses.
TEST_CASE("mono item-tap fallback reads the post-pan leg") {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "mono";
    channel.layout = pluginrack::ChannelLayout::Mono;
    channel.inputChannels = {0};
    channel.pan = 1.0f;
    channel.chain = {{pluginrack::ChainItemType::Dynamics, 7},
                     {pluginrack::ChainItemType::Multiband, 7}};
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    scene.outputs.push_back(output);
    pluginrack::Bus bus;
    bus.id = 2;
    bus.name = "Bus";
    scene.buses.push_back(bus);
    pluginrack::Tap stale;
    stale.kind = pluginrack::Tap::Kind::Item;
    stale.itemId = 7;
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = 0.0f;
    route.tap = stale;
    scene.routes.push_back(route);
    pluginrack::BusSend send;
    send.channelId = 1;
    send.busId = 2;
    send.sendGainDb = 0.0f;
    send.tap = stale;
    scene.busSends.push_back(send);

    EngineHarness harness(scene, kFrames);
    harness.engine().removeChannelChainItem(
        1, pluginrack::ChainItem{pluginrack::ChainItemType::Dynamics, 7});
    harness.renderBlock({monoFeed()});
    REQUIRE(harness.numBuses() == 1);
    checkLegs(harness.bus(0), 0.0f, 1.0f);
    checkLegs(harness.output(0), 0.0f, 1.0f);
}
