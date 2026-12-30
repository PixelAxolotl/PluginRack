// An output that is not the clock is fed in render blocks and plays in blocks of
// its own, on its own clock. Driven here without hardware: the test plays both
// the render and the driver.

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

float tone(std::int64_t index) {
    return 0.5f * static_cast<float>(std::sin(juce::MathConstants<double>::twoPi * 1000.0 / kRate
                                              * static_cast<double>(index)));
}

// The left channel carries a 1 kHz tone, the right one counts samples (exact in a
// float).
struct OutputRig {
    OutputPlayback playback;
    int deviceBlock;
    int renderBlock;
    juce::AudioBuffer<float> device;
    juce::AudioBuffer<float> rendered;
    std::int64_t renderedFrames = 0;
    double renderClock = 0.0;
    float previous = 0.0f;
    float biggestStep = 0.0f;

    OutputRig(int deviceFrames, int renderFrames, int blocks)
        : deviceBlock(deviceFrames), renderBlock(renderFrames), device(2, deviceFrames),
          rendered(2, renderFrames) {
        playback.openForTest(kRate, deviceFrames, renderFrames, blocks);
    }

    void render() {
        for (int i = 0; i < renderBlock; ++i, ++renderedFrames) {
            rendered.setSample(0, i, tone(renderedFrames));
            rendered.setSample(1, i, static_cast<float>(renderedFrames) / 1048576.0f);
        }
        playback.push(rendered, renderBlock);
    }

    void deviceCallback() {
        playback.audioDeviceIOCallbackWithContext(nullptr, 0, device.getArrayOfWritePointers(), 2,
                                                  deviceBlock, {});
        for (int i = 0; i < deviceBlock; ++i) {
            const float sample = device.getSample(0, i);
            biggestStep = std::max(biggestStep, std::abs(sample - previous));
            previous = sample;
        }
    }

    // The render clock runs `ppm` faster than the device. Both callbacks come up
    // to 0.5 ms late, as they do on a busy machine.
    void run(double seconds, double ppm, bool rendering = true) {
        const auto blocks = static_cast<std::int64_t>(seconds * kRate / deviceBlock);
        for (std::int64_t block = 0; block < blocks; ++block) {
            renderClock += deviceBlock * (1.0 + ppm * 1.0e-6);
            const double now = renderClock + random.nextDouble() * 24.0;
            while (due + late <= now) {
                if (rendering) render();
                due += renderBlock;
                late = random.nextDouble() * 24.0;
            }
            deviceCallback();
        }
    }
    // How far behind the render the device is.
    double delay() const {
        return static_cast<double>(renderedFrames)
               - static_cast<double>(device.getSample(1, 0)) * 1048576.0;
    }
    double due = 0.0;
    double late = 0.0;
    juce::Random random{1};
};

} // namespace

TEST_CASE("an output on its own clock plays without a gap and stays green") {
    const int sizes[][2] = {{480, 480}, {480, 1024}, {480, 128}, {512, 480}, {1024, 480}};
    for (const auto& [deviceFrames, renderFrames] : sizes) {
        for (const double ppm : {-60.0, 0.0, 60.0}) {
            CAPTURE(deviceFrames, renderFrames, ppm);
            OutputRig rig(deviceFrames, renderFrames, 2);
            rig.run(1.0, ppm);
            rig.biggestStep = 0.0f;
            rig.run(60.0, ppm);
            CHECK(rig.biggestStep < kSineStep);
            CHECK(rig.playback.getOutputUnderruns() == 0);
            CHECK(rig.playback.getOutputLowWatermarks() == 0);
            CHECK(rig.playback.healthState() == pluginrack::StreamHealth::Green);
        }
    }
}

TEST_CASE("an output whose clock stops has one soft dropout") {
    OutputRig rig(480, 480, 2);
    rig.run(2.0, 0.0);
    rig.biggestStep = 0.0f;
    rig.run(1.0, 0.0, false);
    CHECK(rig.device.getMagnitude(0, 480) == 0.0f);
    rig.run(1.0, 0.0);
    CHECK(rig.device.getMagnitude(0, 480) > 0.45f);
    CHECK(rig.playback.getOutputUnderruns() == 1);
    CHECK(rig.biggestStep < kSineStep + kBlendStep);
}

TEST_CASE("an output that waits for its first block is not in trouble") {
    OutputRig rig(480, 480, 2);
    rig.run(1.0, 0.0, false);
    CHECK(rig.playback.getOutputUnderruns() == 0);
    CHECK(rig.playback.healthState() == pluginrack::StreamHealth::Green);
}

TEST_CASE("the clock output plays the block it renders") {
    OutputRig rig(480, 480, 2);
    bool missed = false;
    rig.playback.setRenderHook([&](int frames) {
        if (missed) rig.playback.pushSilence(frames);
        else rig.render();
    });
    rig.playback.setRenderActive(true);
    rig.deviceCallback();
    rig.deviceCallback();
    for (int ch = 0; ch < 2; ++ch)
        CHECK(std::equal(rig.device.getReadPointer(ch), rig.device.getReadPointer(ch) + 480,
                         rig.rendered.getReadPointer(ch)));

    // A block the engine misses fades out, and the next one fades back in.
    rig.biggestStep = 0.0f;
    missed = true;
    rig.deviceCallback();
    CHECK(rig.device.getSample(0, 479) == 0.0f);
    missed = false;
    rig.deviceCallback();
    CHECK(rig.device.getMagnitude(0, 0, 480) > 0.45f);
    CHECK(rig.biggestStep < kSineStep + kBlendStep);
    CHECK(rig.playback.getOutputUnderruns() == 0);
}

TEST_CASE("an output takes the clock and gives it back without a click") {
    OutputRig rig(480, 480, 2);
    rig.playback.setRenderHook([&](int) { rig.render(); });
    rig.run(1.0, 0.0);
    rig.biggestStep = 0.0f;
    rig.playback.setRenderActive(true);
    for (int block = 0; block < 50; ++block) rig.deviceCallback();
    CHECK(rig.delay() == 480.0); // the block just rendered
    rig.playback.setRenderActive(false);
    rig.run(2.0, 0.0);
    // Fresh audio at the depth of the queue, not what was left in it before.
    CHECK(rig.delay() > 480.0);
    CHECK(rig.delay() < 3.0 * 480.0);
    CHECK(rig.biggestStep < kSineStep + kBlendStep);
    CHECK(rig.playback.getOutputUnderruns() == 0);
}

TEST_CASE("an output on a later pair leaves the other channels silent") {
    OutputPlayback playback;
    playback.openForTest(kRate, 64, 64, 2);
    playback.setFirstChannel(2);
    juce::AudioBuffer<float> rendered(2, 64);
    juce::AudioBuffer<float> device(6, 64);
    for (int ch = 0; ch < 2; ++ch)
        juce::FloatVectorOperations::fill(rendered.getWritePointer(ch), 0.5f, 64);
    for (const bool clock : {false, true}) {
        playback.setRenderHook([&](int frames) { playback.push(rendered, frames); });
        playback.setRenderActive(clock);
        for (int block = 0; block < 10; ++block) {
            for (int ch = 0; ch < 6; ++ch)
                juce::FloatVectorOperations::fill(device.getWritePointer(ch), 9.0f, 64);
            if (!clock) playback.push(rendered, 64);
            playback.audioDeviceIOCallbackWithContext(nullptr, 0, device.getArrayOfWritePointers(),
                                                      6, 64, {});
        }
        for (int ch = 0; ch < 6; ++ch)
            CHECK(device.getMagnitude(ch, 0, 64) == (ch == 2 || ch == 3 ? 0.5f : 0.0f));
    }
}
