// Task 6 port of the render-order and stage-diagnostics pins. Uses the
// device-free EngineHarness: no devices, no inserts, no window.
// - The block-start pre-insert capture runs post-trim for every channel
//   before any chain does, so the keys must be identical no matter which
//   strip order the scene lists them in.
// - Every render publishes its stage split and a telemetry sample; consume
//   restarts the hold so the next read is fresh.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cmath>
#include <vector>

#include <JuceHeader.h>

#include <pluginrack/Scene.h>

#include "SettingsView.h"
#include "WrappedLabel.h"
#include "support/EngineHarness.h"

namespace {

constexpr int kFrames = 64;
// +6.0206 dB doubles the legs, so the key must carry twice the feed.
constexpr float kTrimDb = 6.0206f;

pluginrack::Scene twoChannelScene(bool swapped) {
    pluginrack::Scene scene;
    const std::uint32_t order[2] = {swapped ? 2u : 1u, swapped ? 1u : 2u};
    for (const auto id : order) {
        pluginrack::Channel channel;
        channel.id = id;
        channel.name = "ch" + std::to_string(id);
        channel.layout = pluginrack::ChannelLayout::Stereo;
        channel.inputChannels = {0, 1};
        channel.trimDb = kTrimDb;
        scene.channels.push_back(channel);
    }
    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    scene.outputs.push_back(output);
    for (const auto id : order) {
        pluginrack::Route route;
        route.channelId = id;
        route.outputId = 1;
        route.sendGainDb = 0.0f;
        scene.routes.push_back(route);
    }
    return scene;
}

std::array<std::vector<float>, 2> legs(float left, float right) {
    return {std::vector<float>(kFrames, left), std::vector<float>(kFrames, right)};
}

void checkKey(const juce::AudioBuffer<float>* key, float left, float right) {
    REQUIRE(key != nullptr);
    for (int i = 0; i < kFrames; ++i) {
        CHECK(std::abs(key->getSample(0, i) - 2.0f * left) <= 1e-4f);
        CHECK(std::abs(key->getSample(1, i) - 2.0f * right) <= 1e-4f);
    }
}

WrappedLabel* findLabel(juce::Component& in, const juce::String& needle) {
    for (auto* child : in.getChildren()) {
        if (auto* label = dynamic_cast<WrappedLabel*>(child);
            label != nullptr && label->getText().contains(needle))
            return label;
        if (auto* found = findLabel(*child, needle)) return found;
    }
    return nullptr;
}

} // namespace

TEST_CASE("pre-insert capture keys do not depend on strip order") {
    EngineHarness first(twoChannelScene(false), kFrames);
    const auto probe1a = first.addSideChainProbe(
        1, pluginrack::SideChainSource::Channel, 1, pluginrack::SideChainTap::PreInsert);
    const auto probe2a = first.addSideChainProbe(
        2, pluginrack::SideChainSource::Channel, 2, pluginrack::SideChainTap::PreInsert);
    first.renderBlock({legs(0.25f, 0.125f), legs(-0.5f, -0.25f)});

    EngineHarness second(twoChannelScene(true), kFrames);
    const auto probe1b = second.addSideChainProbe(
        1, pluginrack::SideChainSource::Channel, 1, pluginrack::SideChainTap::PreInsert);
    const auto probe2b = second.addSideChainProbe(
        2, pluginrack::SideChainSource::Channel, 2, pluginrack::SideChainTap::PreInsert);
    second.renderBlock({legs(-0.5f, -0.25f), legs(0.25f, 0.125f)});

    // Same channel, same feed: the key is bit-identical in both strip orders,
    // and carries the trimmed (doubled) input.
    const auto* key1a = first.insertKey(1, probe1a);
    const auto* key1b = second.insertKey(1, probe1b);
    const auto* key2a = first.insertKey(2, probe2a);
    const auto* key2b = second.insertKey(2, probe2b);
    REQUIRE(key1a != nullptr);
    REQUIRE(key1b != nullptr);
    REQUIRE(key2a != nullptr);
    REQUIRE(key2b != nullptr);
    for (int ch = 0; ch < 2; ++ch) {
        for (int i = 0; i < kFrames; ++i) {
            CHECK(key1a->getSample(ch, i) == key1b->getSample(ch, i));
            CHECK(key2a->getSample(ch, i) == key2b->getSample(ch, i));
        }
    }
    checkKey(key1a, 0.25f, 0.125f);
    checkKey(key2a, -0.5f, -0.25f);
}

TEST_CASE("render publishes a stage sample and restarts the hold on consume") {
    EngineHarness harness(twoChannelScene(false), kFrames);

    // No render yet: the peak is unset, so the sample is empty.
    const auto before = harness.engine().consumeRenderStageDiagnostics();
    CHECK(before.sampleMs == 0);

    harness.renderBlock({legs(0.25f, 0.125f), legs(-0.5f, -0.25f)});
    const auto sample = harness.engine().consumeRenderStageDiagnostics();
    // steady_clock epoch milliseconds: always nonzero once a render published.
    CHECK(sample.sampleMs != 0);

    // Consuming restarted the hold: the next read is empty again.
    const auto after = harness.engine().consumeRenderStageDiagnostics();
    CHECK(after.sampleMs == 0);
}

TEST_CASE("render records a telemetry sample per block") {
    EngineHarness harness(twoChannelScene(false), kFrames);
    harness.renderBlock({legs(0.25f, 0.125f), legs(-0.5f, -0.25f)});
    harness.renderBlock({legs(0.25f, 0.125f), legs(-0.5f, -0.25f)});
    CHECK(harness.engine().getRenderTelemetry().count >= 2);
}

TEST_CASE("settings keeps the stages row visible before any render") {
    AudioEngine engine;
    SettingsView page(engine);
    page.refresh();
    auto* row = findLabel(page, "Stages ms");
    REQUIRE(row != nullptr);
    CHECK(row->getText().contains("no audio running"));
}

TEST_CASE("settings shows stage timings once a block has rendered") {
    EngineHarness harness(twoChannelScene(false), kFrames);
    SettingsView page(harness.engine());
    harness.renderBlock({legs(0.25f, 0.125f), legs(-0.5f, -0.25f)});
    page.refresh();
    auto* row = findLabel(page, "Stages ms");
    REQUIRE(row != nullptr);
    CHECK(row->getText().startsWith("Stages ms (in/child/dsp/mix/other) "));
    CHECK_FALSE(row->getText().contains("no audio running"));
}
