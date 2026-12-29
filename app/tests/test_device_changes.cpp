// Changing one device must leave the rest of the session working: the output
// that takes over the clock renders at its own block size, an input reopen asked
// for meanwhile still runs, and no strip goes away under the open.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"
#include "DeviceNames.h"
#include "DeviceStream.h"

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

namespace {

const juce::String kMissing = "PluginRack test: no such device";
const juce::String kFirst = "PluginRack test: first output";
const juce::String kSecond = "PluginRack test: second output";

constexpr int kFirstBlock = 128;
constexpr int kSecondBlock = 480;

// A running output without hardware. setOutputDevice() with the same name then
// takes the in-place buffer path, down to kFirstBlock.
std::shared_ptr<OutputPlayback> addRunningOutput(AudioEngine& engine, std::size_t index,
                                                 const juce::String& device, int block,
                                                 std::function<void()> onRestart = {}) {
    auto playback = std::make_shared<OutputPlayback>();
    playback->setTestOpenState(48000.0, block, 2);
    playback->setTestDriverStub(TestDriverStub{block, kFirstBlock, std::move(onRestart)});
    REQUIRE(engine.installTestOutputPlayback(engine.getOutputs()[index]->id, playback, device,
                                             kFirstBlock));
    return playback;
}

struct TwoOutputs {
    AudioEngine engine;
    std::uint32_t first = engine.getOutputs()[0]->id;
    std::uint32_t second = engine.getOutputs()[1]->id;

    // The first output drives the session with short blocks.
    TwoOutputs() {
        addRunningOutput(engine, 0, kFirst, 512);
        REQUIRE(engine.setOutputDevice(first, kFirst).isEmpty());
        REQUIRE(engine.isClockOutput(first));
        engine.setTestInputFeed([](AudioEngine::Channel& channel, int frames) {
            for (int ch = 0; ch < 2; ++ch)
                juce::FloatVectorOperations::fill(channel.buffer.getWritePointer(ch), 0.5f, frames);
        });
    }

    float secondOutputLevel() {
        for (int block = 0; block < 20; ++block) engine.render(kSecondBlock);
        for (const auto& output : engine.getOutputs())
            if (output->id == second) return output->buffer.getMagnitude(0, kSecondBlock);
        return -1.0f;
    }
};

} // namespace

TEST_CASE("the next output plays on when the clock output is removed") {
    TwoOutputs rig;
    addRunningOutput(rig.engine, 1, kSecond, kSecondBlock);
    rig.engine.setSendGain(rig.engine.getChannels().front()->id, rig.second, 0.0f);

    REQUIRE(rig.engine.removeOutput(rig.first).isEmpty());
    REQUIRE(rig.engine.isClockOutput(rig.second));
    CHECK(rig.secondOutputLevel() > 0.1f);
    CHECK(rig.engine.getRenderTelemetry().oversizedBlocks == 0);
}

TEST_CASE("the next output plays on when the clock output is set to None") {
    TwoOutputs rig;
    addRunningOutput(rig.engine, 1, kSecond, kSecondBlock);
    rig.engine.setSendGain(rig.engine.getChannels().front()->id, rig.second, 0.0f);

    REQUIRE(rig.engine.setOutputDevice(rig.first, silentDeviceName()).isEmpty());
    REQUIRE(rig.engine.isClockOutput(rig.second));
    CHECK(rig.secondOutputLevel() > 0.1f);
    CHECK(rig.engine.getRenderTelemetry().oversizedBlocks == 0);
}

TEST_CASE("an input reopen asked for while an output changes still runs") {
    TwoOutputs rig;
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    addRunningOutput(rig.engine, 1, kSecond, 512, [&] {
        entered = true;
        while (!release) juce::Thread::sleep(1);
    });
    std::thread change([&] { rig.engine.setOutputDevice(rig.second, kSecond); });
    for (int i = 0; i < 5000 && !entered; ++i) juce::Thread::sleep(1);

    rig.engine.assignChannelInputDevice(rig.engine.getChannels().front()->id, kMissing);
    rig.engine.reopenInputsAsync();
    release = true;
    change.join();
    REQUIRE(entered);

    // The pass tries the device, which does not exist, and says so.
    for (int i = 0; i < 1000 && rig.engine.getDeviceErrors().empty(); ++i) juce::Thread::sleep(10);
    CHECK(rig.engine.getDeviceErrors().size() == 1);
}

TEST_CASE("a changed way of opening devices reaches the outputs that run") {
    TwoOutputs rig;
    const auto playback = addRunningOutput(rig.engine, 1, kSecond, kFirstBlock);
    // Nothing that concerns the stream changed: it stays.
    rig.engine.setLatencyOption(AudioEngine::LatencyOption::LowLatencyInput, true);
    for (int i = 0; i < 1000 && rig.engine.isOpeningDevices(); ++i) juce::Thread::sleep(10);
    CHECK_FALSE(playback->needsReopen());

#if JUCE_WINDOWS
    // Exclusive mode exists only in WASAPI; elsewhere the option changes nothing.
    SECTION("prefer exclusive") {
        rig.engine.setLatencyOption(AudioEngine::LatencyOption::PreferExclusive, true);
    }
#endif
    SECTION("low latency outputs") {
        rig.engine.setLatencyOption(AudioEngine::LatencyOption::LowLatencyOutputs,
                                    !rig.engine.getDeviceSettings().lowLatencyOutputs);
    }
    SECTION("full duplex") {
        rig.engine.setLatencyOption(AudioEngine::LatencyOption::FullDuplexInput, true);
    }
    SECTION("reload all") { rig.engine.reloadAllDevicesAsync(); }
    CHECK(playback->needsReopen());
    CHECK_FALSE(playback->suitsBufferRequest(kFirstBlock));
    for (int i = 0; i < 1000 && rig.engine.isOpeningDevices(); ++i) juce::Thread::sleep(10);
    // There is no such device, so the open fails: the stream was not just kept.
    CHECK(rig.engine.getOutputDeviceState(rig.second).error.isNotEmpty());
}

TEST_CASE("a strip stays in place while its input is being opened") {
    AudioEngine engine;
    const auto channelId = engine.addChannel();
    std::atomic<bool> done{false};
    std::thread pick([&] {
        engine.setChannelInputDevice(channelId, kMissing);
        done = true;
    });
    // The open keeps a bare pointer to the strip across the driver call.
    bool refused = false;
    while (!done && !refused)
        refused = engine.isOpeningDevices() && engine.removeChannel(channelId).isNotEmpty();
    pick.join();
    CHECK(refused);
}
