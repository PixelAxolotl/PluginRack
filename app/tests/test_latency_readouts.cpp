// The latency and glitch readouts, and the buffer search that is steered by them.

#include <catch2/catch_test_macros.hpp>

#include <thread>

#include <JuceHeader.h>

#include "AudioEngine.h"

namespace {

constexpr int kFrames = 64;

// Keeps one render block inside the engine for as long as this object lives, or
// for holdMs. A heavy plugin chain occupies the engine the same way for most of
// every block.
class RunningRender {
public:
    explicit RunningRender(AudioEngine& target, int holdMs = 5000) : engine(target) {
        engine.setTestInputFeed([this, holdMs](AudioEngine::Channel&, int) {
            entered.signal();
            release.wait(holdMs);
        });
        thread = std::thread([this] { engine.render(kFrames); });
        entered.wait(5000);
    }
    ~RunningRender() {
        release.signal();
        thread.join();
        engine.setTestInputFeed({});
    }

private:
    AudioEngine& engine;
    juce::WaitableEvent entered{true};
    juce::WaitableEvent release{true};
    std::thread thread;
};

// Runs the search the way the Settings timer does, until it has judged the step
// it applied last. The main window takes the text of new device errors for its
// message box, sometimes before the search looks and sometimes after.
AudioEngine::LatencyProfileState judgeStep(AudioEngine& engine, bool errorsTaken) {
    while (engine.isOpeningDevices()) {
        engine.tickLatencyProfile();
        juce::Thread::sleep(10);
    }
    if (errorsTaken) (void) engine.takeDeviceOpenErrors();
    const auto openedMs = juce::Time::getMillisecondCounter();
    while (juce::Time::getMillisecondCounter() - openedMs < 1300) {
        engine.tickLatencyProfile();
        juce::Thread::sleep(10);
    }
    return engine.getLatencyProfileState();
}

const juce::String kMissing = "PluginRack test: no such device";

} // namespace

TEST_CASE("readouts wait for a running render instead of reading zeros") {
    AudioEngine engine;
    engine.prepareToPlay(kFrames);
    {
        const RunningRender running(engine);
        engine.render(kFrames); // the engine is taken: one counted miss
    }

    const RunningRender running(engine, 30);
    CHECK(engine.getFifoDiagnostics().renderMisses == 1);
    CHECK(engine.getSupportSnapshot().channels == 1);
}

TEST_CASE("a block waits for a setter instead of being given up") {
    // Up to a quarter of its own time: 85 ms here.
    constexpr int frames = 16384;
    AudioEngine engine;
    engine.prepareToPlay(frames);
    for (int i = 0; i < 5; ++i) {
        const RunningRender running(engine, 2);
        engine.render(frames);
    }
    CHECK(engine.getFifoDiagnostics().renderMisses == 0);
}

TEST_CASE("a device that was already missing does not end the buffer search") {
    AudioEngine engine;
    engine.prepareToPlay(kFrames);
    engine.assignChannelInputDevice(engine.getChannels().front()->id, kMissing);
    engine.openStripsDevicesAsync();
    while (engine.isOpeningDevices()) juce::Thread::sleep(10);
    REQUIRE(engine.getDeviceErrors().size() == 1);

    engine.startLatencyProfile();
    const auto state = judgeStep(engine, false);
    CHECK(state.active);
    CHECK_FALSE(state.failed);
    // Without a clock device nothing changed size, and the readout says so.
    CHECK(state.currentBuffer == kFrames);
}

TEST_CASE("a step that costs a strip its device ends the buffer search") {
    AudioEngine engine;
    engine.prepareToPlay(kFrames);
    auto settings = engine.getDeviceSettings();
    settings.inputBuffer = 128;
    engine.applyDeviceSettings(settings);
    while (engine.isOpeningDevices()) juce::Thread::sleep(10);
    engine.assignChannelInputDevice(engine.getChannels().front()->id, kMissing);

    engine.startLatencyProfile();
    CHECK(judgeStep(engine, true).failed);
    // Both sizes are back: the one that was asked for, and for "Auto" the one
    // that was running.
    CHECK(engine.getDeviceSettings().inputBuffer == 128);
    CHECK(engine.getDeviceSettings().outputBuffer == kFrames);
}
