// An input device and the render run on two clocks and often in blocks of two
// sizes. Driven here without hardware: the test plays the driver.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "DeviceStream.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

constexpr double kRate = 48000.0;
// 1 kHz at half scale never moves by more than this from one sample to the next.
constexpr float kSineStep = 0.066f;
// A soft join over 64 samples adds at most the full swing spread over them.
constexpr float kBlendStep = 1.0f / 64.0f;

// Input 0 carries a 1 kHz tone, input 1 counts samples (exact in a float).
struct InputRig {
    InputCapture capture;
    int deviceBlock;
    int renderBlock;
    juce::AudioBuffer<float> device;
    juce::AudioBuffer<float> strip;
    std::int64_t written = 0;
    std::uint64_t epoch = 0;
    float previous = 0.0f;
    float biggestStep = 0.0f;
    double delay = 0.0;

    InputRig(int deviceFrames, int renderFrames, int delayBlocks = 1)
        : deviceBlock(deviceFrames), renderBlock(renderFrames), device(2, deviceFrames),
          strip(2, renderFrames) {
        capture.openForTest(kRate, 2, deviceFrames, renderFrames, delayBlocks);
    }

    void deviceCallback() {
        for (int i = 0; i < deviceBlock; ++i, ++written) {
            device.setSample(0, i, 0.5f * static_cast<float>(std::sin(
                juce::MathConstants<double>::twoPi * 1000.0 / kRate * static_cast<double>(written))));
            device.setSample(1, i, static_cast<float>(written) / 1048576.0f);
        }
        capture.audioDeviceIOCallbackWithContext(device.getArrayOfReadPointers(), 2, nullptr, 0,
                                                 deviceBlock, {});
    }

    void render() {
        capture.pull(strip, renderBlock, {0, 1}, ++epoch);
        for (int i = 0; i < renderBlock; ++i) {
            const float sample = strip.getSample(0, i);
            biggestStep = std::max(biggestStep, std::abs(sample - previous));
            previous = sample;
        }
        delay = static_cast<double>(written)
                - static_cast<double>(strip.getSample(1, renderBlock - 1)) * 1048576.0
                + renderBlock - 1;
    }

    // Both clocks run for a while, the device `ppm` faster than the render.
    void run(double seconds, double ppm = 0.0) {
        const auto blocks = static_cast<std::int64_t>(seconds * kRate / renderBlock);
        for (std::int64_t block = 0; block < blocks; ++block) {
            clock += renderBlock * (1.0 + ppm * 1.0e-6);
            while (static_cast<double>(written + deviceBlock) <= clock) deviceCallback();
            render();
        }
    }
    double clock = 100.0;
};

} // namespace

TEST_CASE("an input with another block size plays without a gap") {
    const int sizes[][2] = {{512, 480}, {480, 512}, {128, 480}, {441, 512}, {1024, 480}};
    for (const auto& [deviceFrames, renderFrames] : sizes) {
        CAPTURE(deviceFrames, renderFrames);
        InputRig rig(deviceFrames, renderFrames);
        rig.run(1.0, 40.0);
        rig.biggestStep = 0.0f;
        rig.run(20.0, 40.0);
        CHECK(rig.biggestStep < kSineStep);
        CHECK(rig.capture.getInputUnderruns() == 0);
        CHECK(rig.capture.healthState() == pluginrack::StreamHealth::Green);
    }
}

TEST_CASE("an input is back in time after the render stood still") {
    InputRig rig(480, 480);
    rig.run(3.0);
    const double delay = rig.delay;
    rig.biggestStep = 0.0f;
    // 300 ms without a render: a plugin loads, or the output restarts.
    for (int block = 0; block < 30; ++block) rig.deviceCallback();
    rig.clock += 30 * 480;
    rig.run(0.3);
    CHECK(std::abs(rig.delay - delay) < 2.0);
    CHECK(rig.biggestStep < kSineStep + kBlendStep);
    CHECK(rig.capture.healthState() == pluginrack::StreamHealth::Green);
}

TEST_CASE("strips that share a device fade from their own last sample") {
    InputCapture capture;
    capture.openForTest(kRate, 2, 480, 480, 2);
    juce::AudioBuffer<float> device(2, 480);
    juce::FloatVectorOperations::fill(device.getWritePointer(0), 0.5f, 480);
    juce::FloatVectorOperations::fill(device.getWritePointer(1), -0.5f, 480);
    juce::AudioBuffer<float> first(1, 480), second(1, 480);
    std::uint64_t epoch = 0;
    const auto render = [&] {
        ++epoch;
        capture.pull(first, 480, {0}, epoch);
        capture.pull(second, 480, {1}, epoch);
    };
    for (int block = 0; block < 100; ++block) {
        capture.audioDeviceIOCallbackWithContext(device.getArrayOfReadPointers(), 2, nullptr, 0, 480, {});
        render();
    }
    // The device stops: one more block is there, then nothing at all.
    render();
    REQUIRE(first.getSample(0, 479) == 0.5f);
    render();
    CHECK(std::abs(first.getSample(0, 0) - 0.5f) < 0.01f);
    CHECK(std::abs(second.getSample(0, 0) + 0.5f) < 0.01f);
}

TEST_CASE("a larger render block raises the delay of an input that ran dry before") {
    InputRig rig(128, 128);
    rig.run(1.0);
    rig.capture.pull(rig.strip, 128, {0, 1}, ++rig.epoch);
    rig.capture.pull(rig.strip, 128, {0, 1}, ++rig.epoch);
    REQUIRE(rig.capture.getInputUnderruns() == 1);
    rig.capture.applyRenderBlockFrames(1024);
    CHECK(rig.capture.getReadDelaySamples() >= 1024 + 32);
}

TEST_CASE("a loopback input may pause without being in trouble") {
    // Windows sends nothing at all while no app plays on the captured device.
    // Every pause used to count as a dropout and made the input a bit later.
    InputRig rig(512, 480);
    rig.capture.openForTest(kRate, 2, 512, 480, 1, /*pausesInSilence=*/true);
    rig.run(1.0);
    const int delay = rig.capture.getReadDelaySamples();
    const auto pause = [&](int blocks) {
        for (int block = 0; block < blocks; ++block) rig.render();
        rig.run(1.0);
    };
    for (int round = 0; round < 5; ++round) pause(100);
    CHECK(rig.capture.getInputUnderruns() == 0);
    CHECK(rig.capture.getReadDelaySamples() == delay);
    CHECK(rig.capture.healthState() == pluginrack::StreamHealth::Green);
    // A packet that is merely late is still a dropout, and asks for more delay.
    pause(4);
    CHECK(rig.capture.getInputUnderruns() == 1);
    CHECK(rig.capture.getReadDelaySamples() > delay);
}
