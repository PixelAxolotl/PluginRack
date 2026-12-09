// Executed coverage for the scene-restore commit path. The core suite pins
// this area only by reading app sources as text; nothing there runs it.
// These cases run the real engine headlessly: no devices (openDevicesNow is
// always false), no plugins (every insert stays empty so no child or
// in-process instantiation can happen), no window.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"

namespace {

float channelGainIn(const pluginrack::Scene& scene, std::uint32_t id) {
    for (const auto& ch : scene.channels) {
        if (ch.id == id) return ch.gainDb;
    }
    return -999.0f;
}

bool sceneHasBus(const pluginrack::Scene& scene, std::uint32_t id) {
    for (const auto& bus : scene.buses) {
        if (bus.id == id) return true;
    }
    return false;
}

bool engineHasBus(AudioEngine& engine, std::uint32_t id) {
    for (const auto& bus : engine.getBuses()) {
        if (bus != nullptr && bus->id == id) return true;
    }
    return false;
}

// Runs the async staged restore to completion on the message loop. Fails the
// test when the restore is still active after the bound.
juce::String runStagedRestore(AudioEngine& engine, const pluginrack::Scene& scene) {
    juce::String finished = "<not called>";
    const juce::String beginErr = engine.beginSceneRestore(
        scene, false,
        [&](juce::String result) { finished = result; },
        true);
    if (beginErr.isNotEmpty()) return "begin: " + beginErr;
    // runDispatchLoopUntil bounds by time without posting a quit message.
    // A stopDispatchLoop would wedge the process: quitMessagePosted refuses
    // every later post, so a second staged run in the same binary could never
    // dispatch its timer again.
    juce::MessageManager::getInstance()->runDispatchLoopUntil(10000);
    const bool stillActive = engine.isSceneRestoreActive();
    if (stillActive) engine.cancelSceneRestore("test timeout");
    if (stillActive) return "restore still active after 10 s";
    return finished == "<not called>" ? "onFinished never ran" : finished;
}

const AudioEngine::Channel* findChannelIn(AudioEngine& engine, std::uint32_t id) {
    for (const auto& channel : engine.getChannels()) {
        if (channel != nullptr && channel->id == id) return channel.get();
    }
    return nullptr;
}

} // namespace

TEST_CASE("exact-match restore succeeds and is idempotent") {
    AudioEngine engine;
    engine.addChannel();

    const auto scene = engine.makeScene(false);
    CHECK(engine.restoreScene(scene, false).isEmpty());
    const auto again = engine.makeScene(false);
    CHECK(again.channels.size() == scene.channels.size());
    for (std::size_t i = 0; i < scene.channels.size(); ++i) {
        CHECK(again.channels[i].id == scene.channels[i].id);
        CHECK(again.channels[i].gainDb == scene.channels[i].gainDb);
    }
}

TEST_CASE("value-only change applies without error") {
    AudioEngine engine;
    engine.addChannel();
    const auto channelId = engine.getChannels().front()->id;

    engine.setChannelGain(channelId, 6.0f);
    const auto scene = engine.makeScene(false);
    engine.setChannelGain(channelId, -12.0f);

    CHECK(engine.restoreScene(scene, false).isEmpty());
    CHECK(channelGainIn(engine.makeScene(false), channelId) == 6.0f);
}

TEST_CASE("structural bus add and remove round-trips") {
    AudioEngine engine;
    engine.addChannel();
    const auto channelId = engine.getChannels().front()->id;

    const auto base = engine.makeScene(false);
    const std::uint32_t busId = engine.addBus("Test Bus");
    REQUIRE(busId != 0);
    const auto withBus = engine.makeScene(false);
    REQUIRE(sceneHasBus(withBus, busId));

    engine.removeBus(busId);
    CHECK_FALSE(engineHasBus(engine, busId));

    // Restoring the with-bus scene brings the bus back; restoring the base
    // scene drops it again.
    CHECK(engine.restoreScene(withBus, false).isEmpty());
    CHECK(engineHasBus(engine, busId));

    CHECK(engine.restoreScene(base, false).isEmpty());
    CHECK_FALSE(engineHasBus(engine, busId));
    CHECK(channelGainIn(engine.makeScene(false), channelId) == 0.0f);
}

TEST_CASE("staged recall reuses unchanged strips and applies the rest") {
    // Order matters: runDispatchLoopUntil leaves the message system usable,
    // so both commit shapes run in one process, per-strip first.
    for (const bool staged : {true, false}) {
        AudioEngine engine;
        engine.setStagedRecall(staged);
        engine.addChannel();
        engine.addChannel();
        const auto& channels = engine.getChannels();
        const std::uint32_t keptId = channels[0]->id;
        const std::uint32_t changedId = channels[1]->id;
        const auto* keptBefore = findChannelIn(engine, keptId);

        engine.setChannelGain(changedId, 3.0f);
        const auto scene = engine.makeScene(false);
        engine.setChannelGain(changedId, -3.0f);

        INFO("staged recall: " << (staged ? "per-strip" : "wholesale"));
        const auto result = runStagedRestore(engine, scene);
        INFO("restore result: " << result.toStdString());
        CHECK(result.isEmpty());
        CHECK(findChannelIn(engine, keptId) == keptBefore);
        CHECK(channelGainIn(engine.makeScene(false), changedId) == 3.0f);
    }
}
