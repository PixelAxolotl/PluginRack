#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "pluginrack/MixerEngine.h"

#include "support/AllocCounter.h"

namespace {

constexpr float kCenterPanGain = 0.70710678f;

pluginrack::Scene makeScene() {
    pluginrack::Scene scene;
    scene.schemaVersion = 1;
    scene.name = "mixer";
    scene.sampleRate = 48000;
    scene.bufferFrames = 256;
    return scene;
}

void addChannel(pluginrack::Scene& scene, std::uint32_t id, float gainDb = 0.0f,
                float pan = 0.0f) {
    pluginrack::Channel channel;
    channel.id = id;
    channel.name = "ch" + std::to_string(id);
    channel.layout = pluginrack::ChannelLayout::Mono;
    channel.gainDb = gainDb;
    channel.pan = pan;
    scene.channels.push_back(channel);
}

void addOutput(pluginrack::Scene& scene, std::uint32_t id) {
    pluginrack::Output output;
    output.id = id;
    output.name = "out" + std::to_string(id);
    scene.outputs.push_back(output);
}

void addRoute(pluginrack::Scene& scene, std::uint32_t channelId, std::uint32_t outputId,
              float sendGainDb = 0.0f) {
    pluginrack::Route route;
    route.channelId = channelId;
    route.outputId = outputId;
    route.sendGainDb = sendGainDb;
    scene.routes.push_back(route);
}

void addTappedRoute(pluginrack::Scene& scene, std::uint32_t channelId,
                    std::uint32_t outputId, const pluginrack::Tap& tap,
                    float sendGainDb = 0.0f) {
    pluginrack::Route route;
    route.channelId = channelId;
    route.outputId = outputId;
    route.sendGainDb = sendGainDb;
    route.tap = tap;
    scene.routes.push_back(route);
}

void addBus(pluginrack::Scene& scene, std::uint32_t id, float gainDb = 0.0f) {
    pluginrack::Bus bus;
    bus.id = id;
    bus.name = "bus" + std::to_string(id);
    bus.gainDb = gainDb;
    scene.buses.push_back(bus);
}

void addBusSend(pluginrack::Scene& scene, std::uint32_t channelId, std::uint32_t busId,
                float sendGainDb = 0.0f) {
    pluginrack::BusSend send;
    send.channelId = channelId;
    send.busId = busId;
    send.sendGainDb = sendGainDb;
    scene.busSends.push_back(send);
}

void addTappedBusSend(pluginrack::Scene& scene, std::uint32_t channelId,
                      std::uint32_t busId, const pluginrack::Tap& tap,
                      float sendGainDb = 0.0f) {
    pluginrack::BusSend send;
    send.channelId = channelId;
    send.busId = busId;
    send.sendGainDb = sendGainDb;
    send.tap = tap;
    scene.busSends.push_back(send);
}

void addBusRoute(pluginrack::Scene& scene, std::uint32_t busId, std::uint32_t outputId,
                 float sendGainDb = 0.0f) {
    pluginrack::BusRoute route;
    route.busId = busId;
    route.outputId = outputId;
    route.sendGainDb = sendGainDb;
    scene.busRoutes.push_back(route);
}

struct StereoBuffer {
    std::vector<float> left;
    std::vector<float> right;
    float* ptrs[2] = {nullptr, nullptr};

    explicit StereoBuffer(int frames, float value = 0.0f)
        : left(static_cast<std::size_t>(frames), value),
          right(static_cast<std::size_t>(frames), value) {
        ptrs[0] = left.data();
        ptrs[1] = right.data();
    }

    pluginrack::AudioBlock inputBlock() const {
        return pluginrack::AudioBlock{const_cast<float* const*>(ptrs), 2,
                                      static_cast<int>(left.size())};
    }

    pluginrack::AudioBlock outputBlock() {
        return pluginrack::AudioBlock{ptrs, 2, static_cast<int>(left.size())};
    }
};

pluginrack::MixerEngine prepareEngine(const pluginrack::Scene& scene, int maxBlockFrames = 256) {
    pluginrack::MixerEngine engine;
    std::string error;
    REQUIRE(engine.prepare(scene, maxBlockFrames, &error));
    return engine;
}

} // namespace

TEST_CASE("pre-fader tap passes while the channel is muted") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].muted = true;
    addOutput(scene, 1);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedRoute(scene, 1, 1, input);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    StereoBuffer inputBuffer(256, 0.0f);
    StereoBuffer outputBuffer(256, 0.0f);
    for (int i = 0; i < 256; ++i) {
        inputBuffer.left[static_cast<std::size_t>(i)] = 0.5f;
        inputBuffer.right[static_cast<std::size_t>(i)] = 0.5f;
    }
    const pluginrack::AudioBlock inputs[1] = {inputBuffer.inputBlock()};
    pluginrack::AudioBlock outputs[1] = {outputBuffer.outputBlock()};
    engine.render(inputs, outputs);

    const float expected = 0.5f;
    REQUIRE(outputBuffer.left[0] == Catch::Approx(expected));
    REQUIRE(outputBuffer.right[0] == Catch::Approx(expected));
}

TEST_CASE("bus send at the input tap ignores the channel fader") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1, -20.0f);
    addOutput(scene, 1);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addBusRoute(scene, 4, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    StereoBuffer inputBuffer(256, 0.0f);
    StereoBuffer outputBuffer(256, 0.0f);
    for (int i = 0; i < 256; ++i) {
        inputBuffer.left[static_cast<std::size_t>(i)] = 0.5f;
        inputBuffer.right[static_cast<std::size_t>(i)] = 0.5f;
    }
    const pluginrack::AudioBlock inputs[1] = {inputBuffer.inputBlock()};
    pluginrack::AudioBlock outputs[1] = {outputBuffer.outputBlock()};
    engine.render(inputs, outputs);

    const float expected = 0.5f;
    REQUIRE(outputBuffer.left[0] == Catch::Approx(expected));
    REQUIRE(outputBuffer.right[0] == Catch::Approx(expected));
}

TEST_CASE("output tap still follows the channel fader") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1, -20.0f);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    StereoBuffer inputBuffer(256, 0.5f);
    StereoBuffer outputBuffer(256, 0.0f);
    const pluginrack::AudioBlock inputs[1] = {inputBuffer.inputBlock()};
    pluginrack::AudioBlock outputs[1] = {outputBuffer.outputBlock()};
    engine.render(inputs, outputs);

    const float expected = 0.5f * 0.1f * kCenterPanGain;
    REQUIRE(outputBuffer.left[0] == Catch::Approx(expected));
    REQUIRE(outputBuffer.right[0] == Catch::Approx(expected));
}

TEST_CASE("unity route passes signal at center pan") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(0.35355339f));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(0.35355339f));
    }
}

TEST_CASE("bus runs in parallel with the dry route") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    addBus(scene, 4, -6.0f);
    addBusSend(scene, 1, 4);
    addBusRoute(scene, 4, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    const float expected = 0.5f * kCenterPanGain * (1.0f + 0.5011872f);
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(expected));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(expected));
    }
    REQUIRE(engine.meters().busPeak(4) > 0.0f);
}

TEST_CASE("send gain of -6 dB scales the route") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1, -6.0f);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    const float expected = 0.5f * kCenterPanGain * 0.5011872f;
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(expected));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(expected));
    }
}

TEST_CASE("split send levels are applied per side") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1, 0.0f);
    scene.routes.front().sendGainDbR = -60.0f;
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    // The live engine applies sendGainDbL to the left and sendGainDbR to the
    // right; a single cached gain would have sent both at unity. -60 dB is the
    // engine's silence floor, so the right side must be exactly silent.
    const float leftExpected = 0.5f * kCenterPanGain;
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(leftExpected));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == 0.0f);
    }
}

TEST_CASE("channel trim adds to the fader gain") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels.front().trimDb = 6.0f;
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.25f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    // +6 dB trim on top of the constant-power center gain.
    const float expected = 0.25f * 1.9952623f * kCenterPanGain;
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(expected));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(expected));
    }
}

TEST_CASE("channel phase flip inverts the bounce") {
    constexpr int kFrames = 128;
    const auto render = [&](bool flip) {
        pluginrack::Scene scene = makeScene();
        addChannel(scene, 1);
        scene.channels.front().eqEnabled = true; // the flip runs with the EQ, as live
        scene.channels.front().eqPhaseFlip = flip;
        addOutput(scene, 1);
        addRoute(scene, 1, 1);
        pluginrack::MixerEngine engine = prepareEngine(scene);
        StereoBuffer in(kFrames, 0.25f);
        StereoBuffer out(kFrames, 0.0f);
        const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
        pluginrack::AudioBlock outputs[] = {out.outputBlock()};
        engine.render(inputs, outputs);
        return out;
    };
    const StereoBuffer plain = render(false);
    const StereoBuffer flipped = render(true);
    for (std::size_t i = 0; i < static_cast<std::size_t>(kFrames); ++i) {
        REQUIRE(plain.left[i] != 0.0f);
        REQUIRE(flipped.left[i] == Catch::Approx(-plain.left[i]));
        REQUIRE(flipped.right[i] == Catch::Approx(-plain.right[i]));
    }
}

TEST_CASE("flipped output swaps left and right") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1, 0.0f, -1.0f);
    addOutput(scene, 1);
    scene.outputs.front().flipped = true;
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 64;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    // Hard-left source: the signal lands on the right once flipped.
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(0.0f).margin(1e-6));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(0.5f));
    }
}

TEST_CASE("mono output copies left over right like the live engine") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1, 0.0f, -1.0f);
    addOutput(scene, 1);
    scene.outputs.front().layout = pluginrack::ChannelLayout::Mono;
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 64;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(0.5f));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(0.5f));
    }
}

TEST_CASE("mixer gate attenuates channel audio below threshold") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    // The gate runs from its chain row now, not from the effect vector alone.
    scene.channels.front().chain = {{pluginrack::ChainItemType::Dynamics, 2}};
    addOutput(scene, 1);
    addRoute(scene, 1, 1);

    auto& gate = scene.channels.front().effects[1];
    gate.type = pluginrack::DynamicsEffectType::Gate;
    gate.bypassed = false;
    gate.thresholdDb = -11.8f;
    gate.ratio = 55.8f;
    gate.attackMs = 1.0f;
    gate.releaseMs = 10.0f;

    pluginrack::MixerEngine engine = prepareEngine(scene, 48000);
    constexpr int kFrames = 48000;
    StereoBuffer in(kFrames, 0.0630957f); // -24 dBFS, below the threshold
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    REQUIRE(std::max(std::fabs(out.left.back()), std::fabs(out.right.back())) <
            0.0001f);
}

TEST_CASE("output fader gain scales the summed bus") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    scene.outputs.front().gainDb = -6.0f;
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    const float expected = 0.5f * kCenterPanGain * 0.5011872f;
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(expected));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(expected));
    }
}

TEST_CASE("muted output is silent") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    scene.outputs.front().muted = true;
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == 0.0f);
        REQUIRE(out.right[static_cast<std::size_t>(i)] == 0.0f);
    }
}

TEST_CASE("one channel reaches two outputs independently") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addOutput(scene, 2);
    addRoute(scene, 1, 1, 0.0f);
    addRoute(scene, 1, 2, -12.0f);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out1(kFrames, 0.0f);
    StereoBuffer out2(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out1.outputBlock(), out2.outputBlock()};
    engine.render(inputs, outputs);

    const float expected1 = 0.35355339f;
    const float expected2 = 0.35355339f * 0.2511886f;
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out1.left[static_cast<std::size_t>(i)] == Catch::Approx(expected1));
        REQUIRE(out2.left[static_cast<std::size_t>(i)] == Catch::Approx(expected2));
    }
}

TEST_CASE("muted channel is silent") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    scene.channels[0].muted = true;
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == 0.0f);
        REQUIRE(out.right[static_cast<std::size_t>(i)] == 0.0f);
    }
}

TEST_CASE("solo isolates the soloed channel") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addChannel(scene, 2);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    addRoute(scene, 2, 1);
    scene.channels[1].soloed = true;
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in1(kFrames, 0.5f);
    StereoBuffer in2(kFrames, 0.25f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in1.inputBlock(), in2.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    const float expected = 0.25f * kCenterPanGain;
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(expected));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(expected));
    }
}

TEST_CASE("multiple routes into one output sum") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addChannel(scene, 2);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    addRoute(scene, 2, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in1(kFrames, 0.5f);
    StereoBuffer in2(kFrames, 0.25f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in1.inputBlock(), in2.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    const float expected = 0.75f * kCenterPanGain;
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == Catch::Approx(expected));
        REQUIRE(out.right[static_cast<std::size_t>(i)] == Catch::Approx(expected));
    }
}

TEST_CASE("hard pan reaches the constant-power endpoints") {
    pluginrack::Scene scene = makeScene();
    float expectedLeft = 0.0f;
    float expectedRight = 0.0f;

    SECTION("left") {
        addChannel(scene, 1, 0.0f, -1.0f);
        expectedLeft = 0.5f;
    }
    SECTION("right") {
        addChannel(scene, 1, 0.0f, 1.0f);
        expectedRight = 0.5f;
    }
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] ==
                Catch::Approx(expectedLeft).margin(0.000001f));
        REQUIRE(out.right[static_cast<std::size_t>(i)] ==
                Catch::Approx(expectedRight).margin(0.000001f));
    }
}

TEST_CASE("mute wins over solo") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    scene.channels[0].muted = true;
    scene.channels[0].soloed = true;
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == 0.0f);
        REQUIRE(out.right[static_cast<std::size_t>(i)] == 0.0f);
    }
}

TEST_CASE("gain of -60 dB is exact silence") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1, -60.0f);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 1.0f);
    StereoBuffer out(kFrames, 0.0f);
    // Poison the outputs so a missing write cannot pass.
    std::memset(out.left.data(), 0xFF, out.left.size() * sizeof(float));
    std::memset(out.right.data(), 0xFF, out.right.size() * sizeof(float));
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == 0.0f);
        REQUIRE(out.right[static_cast<std::size_t>(i)] == 0.0f);
        REQUIRE(std::signbit(out.left[static_cast<std::size_t>(i)]) == false);
        REQUIRE(std::signbit(out.right[static_cast<std::size_t>(i)]) == false);
    }
}

TEST_CASE("prepare rejects a scene with no outputs") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);

    pluginrack::MixerEngine engine;
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error) == false);
    REQUIRE_FALSE(error.empty());
}

TEST_CASE("render allocates nothing") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);

    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    // Only the render call itself must be allocation-free; everything
    // above (including these scratch buffers) is set up beforehand.
    AllocCounter::reset();
    engine.render(inputs, outputs);

    REQUIRE(AllocCounter::allocations() == 0);
}

namespace {

// Renders a 1 kHz sine (0.5 amplitude, mono upmixed to L=R) through the
// engine in 256-frame blocks and returns the peak of the settled output
// left bus. Phase advances continuously across blocks.
float sineOutputPeak(pluginrack::MixerEngine& engine) {
    constexpr int kFrames = 2048;
    constexpr int kBlock = 256;
    constexpr int kSettled = 512;
    const double step = 2.0 * 3.14159265358979323846 * 1000.0 / 48000.0;
    std::vector<float> sine(static_cast<std::size_t>(kFrames));
    for (int i = 0; i < kFrames; ++i) {
        sine[static_cast<std::size_t>(i)] =
            static_cast<float>(0.5 * std::sin(step * static_cast<double>(i)));
    }
    std::vector<float> outLeft(static_cast<std::size_t>(kFrames), 0.0f);
    std::vector<float> outRight(static_cast<std::size_t>(kFrames), 0.0f);
    for (int offset = 0; offset < kFrames; offset += kBlock) {
        float* inPtrs[2] = {sine.data() + offset, sine.data() + offset};
        float* outPtrs[2] = {outLeft.data() + offset, outRight.data() + offset};
        const pluginrack::AudioBlock inputs[] = {pluginrack::AudioBlock{inPtrs, 2, kBlock}};
        pluginrack::AudioBlock outputs[] = {pluginrack::AudioBlock{outPtrs, 2, kBlock}};
        engine.render(inputs, outputs);
    }
    float peak = 0.0f;
    for (int i = kFrames - kSettled; i < kFrames; ++i) {
        const float magnitude = std::fabs(outLeft[static_cast<std::size_t>(i)]);
        if (magnitude > peak) {
            peak = magnitude;
        }
    }
    return peak;
}

pluginrack::Scene eqTestScene() {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    return scene;
}

} // namespace

TEST_CASE("mixer +6dB peak at 1k boosts 1k sine approx 2x") {
    pluginrack::Scene scene = eqTestScene();
    pluginrack::MixerEngine reference = prepareEngine(scene);
    const float referencePeak = sineOutputPeak(reference);
    REQUIRE(referencePeak > 0.1f);

    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    scene.channels[0].eqBands = pluginrack::defaultEqBands();
    scene.channels[0].eqBands[3].gainDb = 6.0f; // the 1 kHz peak band
    pluginrack::MixerEngine boosted = prepareEngine(scene);
    const float boostedPeak = sineOutputPeak(boosted);

    REQUIRE(boostedPeak / referencePeak == Catch::Approx(2.0f).margin(0.08f));
}

TEST_CASE("mixer setChannelEq applies bands live and ignores bad indexes") {
    pluginrack::Scene scene = eqTestScene();
    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    pluginrack::MixerEngine reference = prepareEngine(scene);

    auto bands = pluginrack::defaultEqBands();
    bands[3].gainDb = 6.0f;
    pluginrack::MixerEngine engine = prepareEngine(scene);
    engine.setChannelEq(99, bands);
    engine.setChannelEq(-1, bands);
    engine.setChannelEq(0, bands);

    REQUIRE(sineOutputPeak(engine) / sineOutputPeak(reference) ==
            Catch::Approx(2.0f).margin(0.08f));
}

TEST_CASE("bus send destination on the eq row passes through the eq") {
    const auto makeSceneWithDest = [](const pluginrack::Tap& dest, bool eqOn) {
        pluginrack::Scene scene = makeScene();
        addChannel(scene, 1);
        addBus(scene, 4);
        addOutput(scene, 1);
        pluginrack::BusSend send;
        send.channelId = 1;
        send.busId = 4;
        send.destTap = dest;
        scene.busSends.push_back(send);
        addBusRoute(scene, 4, 1);
        auto& bus = scene.buses.back();
        bus.eqEnabled = eqOn;
        bus.chain = {{pluginrack::ChainItemType::Eq, 0}};
        bus.eqBands = pluginrack::defaultEqBands();
        bus.eqBands[3].gainDb = -15.0f; // the 1 kHz peak band
        return scene;
    };
    pluginrack::Tap inputDest;
    inputDest.kind = pluginrack::Tap::Kind::Input;
    pluginrack::MixerEngine preEq = prepareEngine(makeSceneWithDest(inputDest, true));
    pluginrack::Tap atEq;
    atEq.kind = pluginrack::Tap::Kind::Item;
    atEq.itemId = 0;
    atEq.hasItemType = true;
    atEq.itemType = pluginrack::ChainItemType::Eq;
    pluginrack::MixerEngine atEqEngine = prepareEngine(makeSceneWithDest(atEq, true));
    pluginrack::Tap postDest;
    postDest.kind = pluginrack::Tap::Kind::Output;
    pluginrack::MixerEngine postEq = prepareEngine(makeSceneWithDest(postDest, true));
    pluginrack::MixerEngine flatEq = prepareEngine(makeSceneWithDest(inputDest, false));

    const float prePeak = sineOutputPeak(preEq);
    const float atPeak = sineOutputPeak(atEqEngine);
    const float postPeak = sineOutputPeak(postEq);
    const float refPeak = sineOutputPeak(flatEq);

    REQUIRE(prePeak > 0.0f);
    // Entering at the EQ row traverses the same chain as the pre-chain sum
    // when the EQ is the only row: both feeds take the -15 dB cut.
    REQUIRE(atPeak == Catch::Approx(prePeak).margin(0.02f));
    // And the post-fader join must match the EQ-off reference: the feed
    // skipped the EQ entirely instead of landing somewhere in the chain.
    REQUIRE(postPeak == Catch::Approx(refPeak).margin(0.02f));
    REQUIRE(postPeak / prePeak > 3.0f);
}

TEST_CASE("mixer setOutputEq boosts the summed bus") {
    pluginrack::Scene scene = eqTestScene();
    scene.outputs[0].eqEnabled = true;
    scene.outputs[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    pluginrack::MixerEngine reference = prepareEngine(scene);

    auto bands = pluginrack::defaultEqBands();
    bands[3].gainDb = 6.0f;
    pluginrack::MixerEngine engine = prepareEngine(scene);
    engine.setOutputEq(99, bands);
    engine.setOutputEq(-1, bands);
    engine.setOutputEq(0, bands);

    REQUIRE(sineOutputPeak(engine) / sineOutputPeak(reference) ==
            Catch::Approx(2.0f).margin(0.08f));
}

TEST_CASE("mixer render with active eq allocates nothing") {
    pluginrack::Scene scene = eqTestScene();
    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    scene.channels[0].eqBands = pluginrack::defaultEqBands();
    scene.channels[0].eqBands[3].gainDb = 6.0f;
    scene.outputs[0].eqEnabled = true;
    scene.outputs[0].chain = {{pluginrack::ChainItemType::Eq, 0}};

    AllocCounter::reset();
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    AllocCounter::reset();
    engine.render(inputs, outputs);

    REQUIRE(AllocCounter::allocations() == 0);
}

TEST_CASE("mixer scene eq delay shifts the channel output") {
    pluginrack::Scene scene = eqTestScene();
    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    for (auto& band : scene.channels[0].eqBands) {
        band.enabled = false; // isolate the delay
    }
    scene.channels[0].eqDelayMs = 1.0f; // 48 samples at 48 kHz
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.0f);
    in.left[0] = 1.0f;
    in.right[4] = 0.5f; // offset tap proves the two delay lines stay independent
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < 48; ++i) {
        REQUIRE(out.left[static_cast<std::size_t>(i)] == 0.0f);
    }
    REQUIRE(out.left[48] == Catch::Approx(kCenterPanGain));

    for (int i = 0; i < 52; ++i) {
        REQUIRE(out.right[static_cast<std::size_t>(i)] == 0.0f);
    }
    REQUIRE(out.right[52] == Catch::Approx(0.5f * kCenterPanGain));
}

TEST_CASE("mixer render with active eq delay allocates nothing") {
    pluginrack::Scene scene = eqTestScene();
    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    scene.channels[0].eqDelayMs = 500.0f;
    scene.outputs[0].eqEnabled = true;
    scene.outputs[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    scene.outputs[0].eqDelayMs = 100.0f;

    AllocCounter::reset();
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    AllocCounter::reset();
    engine.render(inputs, outputs);

    REQUIRE(AllocCounter::allocations() == 0);
}

TEST_CASE("mixer non-finite input frames are flushed at the eq tap") {
    pluginrack::Scene scene = eqTestScene();
    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    pluginrack::MixerEngine engine = prepareEngine(scene);

    constexpr int kFrames = 128;
    StereoBuffer in(kFrames, 0.5f);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    in.left[64] = nan;
    in.right[64] = nan;
    StereoBuffer out(kFrames, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};
    pluginrack::AudioBlock outputs[] = {out.outputBlock()};
    engine.render(inputs, outputs);

    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(std::isfinite(out.left[static_cast<std::size_t>(i)]));
        REQUIRE(std::isfinite(out.right[static_cast<std::size_t>(i)]));
    }
}

TEST_CASE("mixer setChannelEqBypassed gates the eq live without re-prepare") {
    pluginrack::Scene off = eqTestScene();
    pluginrack::MixerEngine reference = prepareEngine(off);
    const float refPeak = sineOutputPeak(reference);
    REQUIRE(refPeak > 0.1f);

    pluginrack::Scene scene = eqTestScene();
    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    scene.channels[0].eqBands = pluginrack::defaultEqBands();
    scene.channels[0].eqBands[3].gainDb = 6.0f;
    pluginrack::MixerEngine engine = prepareEngine(scene);

    engine.setChannelEqBypassed(99, true); // ignored, must not crash

    REQUIRE(sineOutputPeak(engine) / refPeak == Catch::Approx(2.0f).margin(0.08f));
    engine.setChannelEqBypassed(0, true);
    REQUIRE(sineOutputPeak(engine) / refPeak == Catch::Approx(1.0f).margin(0.01f));
    engine.setChannelEqBypassed(0, false);
    REQUIRE(sineOutputPeak(engine) / refPeak == Catch::Approx(2.0f).margin(0.08f));
}

TEST_CASE("mixer setOutputEqBypassed gates the output eq") {
    pluginrack::Scene off = eqTestScene();
    pluginrack::MixerEngine reference = prepareEngine(off);
    const float refPeak = sineOutputPeak(reference);
    REQUIRE(refPeak > 0.1f);

    pluginrack::Scene scene = eqTestScene();
    scene.outputs[0].eqEnabled = true;
    scene.outputs[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    scene.outputs[0].eqBands = pluginrack::defaultEqBands();
    scene.outputs[0].eqBands[3].gainDb = 6.0f;
    pluginrack::MixerEngine engine = prepareEngine(scene);

    engine.setOutputEqBypassed(-1, true); // ignored, must not crash

    REQUIRE(sineOutputPeak(engine) / refPeak == Catch::Approx(2.0f).margin(0.08f));
    engine.setOutputEqBypassed(0, true);
    REQUIRE(sineOutputPeak(engine) / refPeak == Catch::Approx(1.0f).margin(0.01f));
    engine.setOutputEqBypassed(0, false);
    REQUIRE(sineOutputPeak(engine) / refPeak == Catch::Approx(2.0f).margin(0.08f));
}

namespace {

// Pass-through plugin whose only job is a pure delay, reporting it through
// the host seam like a real VST does.
class DelayPlugin : public pluginrack::IPluginInstance {
public:
    explicit DelayPlugin(int delaySamples) : delay_(delaySamples) {}

    void prepare(double /*sampleRate*/, int maxBlockFrames) override {
        const std::size_t cap = static_cast<std::size_t>(delay_ + maxBlockFrames + 2);
        lineL_.assign(cap, 0.0f);
        lineR_.assign(cap, 0.0f);
        write_ = 0;
    }

    pluginrack::ProcessResult process(pluginrack::AudioBlock& block) noexcept override {
        if (block.channels == nullptr || block.numFrames <= 0 || lineL_.empty()) {
            return pluginrack::ProcessResult::Ok;
        }
        const int cap = static_cast<int>(lineL_.size());
        const int lines = block.numChannels >= 2 ? 2 : 1;
        for (int i = 0; i < block.numFrames; ++i) {
            for (int c = 0; c < lines; ++c) {
                float* line = c == 0 ? lineL_.data() : lineR_.data();
                float* data = block.channels[c];
                if (data == nullptr) {
                    continue;
                }
                int read = write_ - delay_;
                if (read < 0) {
                    read += cap;
                }
                const float in = data[i];
                data[i] = line[read];
                line[write_] = in;
            }
            ++write_;
            if (write_ >= cap) {
                write_ = 0;
            }
        }
        return pluginrack::ProcessResult::Ok;
    }

    void reset() noexcept override {
        std::fill(lineL_.begin(), lineL_.end(), 0.0f);
        std::fill(lineR_.begin(), lineR_.end(), 0.0f);
        write_ = 0;
    }

    int latencySamples() const noexcept override { return delay_; }

private:
    int delay_;
    std::vector<float> lineL_;
    std::vector<float> lineR_;
    int write_ = 0;
};

class LatencyFactory : public pluginrack::IPluginFactory {
public:
    std::unique_ptr<pluginrack::IPluginInstance> create(const std::string& path,
                                                        std::string* error) override {
        if (error != nullptr) {
            error->clear();
        }
        return std::make_unique<DelayPlugin>(path == "/lat64" ? 64 : path == "/lat32" ? 32 : 0);
    }
};

int firstNonZero(const std::vector<float>& samples) {
    for (std::size_t i = 0; i < samples.size(); ++i) {
        if (std::fabs(samples[i]) > 1.0e-6f) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

double centroid(const std::vector<float>& samples) {
    double weighted = 0.0;
    double total = 0.0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double magnitude = std::fabs(samples[i]);
        weighted += magnitude * static_cast<double>(i);
        total += magnitude;
    }
    return total > 0.0 ? weighted / total : -1.0;
}

// Renders an impulse (both input channels) through the engine in 256-frame
// blocks and concatenates each output's left bus. Tests that run the impulse
// through a spectral processor pass a non-zero impulseAt: sample 0 sits on the
// STFT window's zero, so a Hann-windowed denoiser would erase the impulse.
// drivenInputs builds that many identical input blocks so multi-channel
// scenes can drive every channel instead of leaving all but the first silent.
std::vector<std::vector<float>> renderImpulse(pluginrack::MixerEngine& engine, int outputs,
                                              int blocks = 5, int impulseAt = 0,
                                              int drivenInputs = 1) {
    std::vector<std::vector<float>> collected(static_cast<std::size_t>(outputs));
    for (int b = 0; b < blocks; ++b) {
        std::vector<StereoBuffer> ins;
        for (int i = 0; i < drivenInputs; ++i) {
            ins.emplace_back(256, 0.0f);
        }
        if (b == 0) {
            const auto at = static_cast<std::size_t>(impulseAt);
            for (auto& in : ins) {
                in.left[at] = 0.5f;
                in.right[at] = 0.5f;
            }
        }
        std::vector<StereoBuffer> outs;
        for (int o = 0; o < outputs; ++o) {
            outs.emplace_back(256, 0.0f);
        }
        std::vector<pluginrack::AudioBlock> inputs;
        for (auto& in : ins) {
            inputs.push_back(in.inputBlock());
        }
        std::vector<pluginrack::AudioBlock> outputBlocks;
        for (auto& out : outs) {
            outputBlocks.push_back(out.outputBlock());
        }
        engine.render(inputs, outputBlocks);
        for (int o = 0; o < outputs; ++o) {
            auto& target = collected[static_cast<std::size_t>(o)];
            target.insert(target.end(), outs[static_cast<std::size_t>(o)].left.begin(),
                          outs[static_cast<std::size_t>(o)].left.end());
        }
    }
    return collected;
}

} // namespace

TEST_CASE("mixer aligns a dry route with a bus route through a latency insert") {
    // Channel 1 runs its inserts, then splits: a direct route to the output
    // and an input-tap bus send. The send must be delayed by the insert
    // latency so both copies leave at the same sample.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    // No built-in dynamics anywhere in this scene: a compressor release tail
    // after the impulse would blur the single-cluster assertion.
    scene.channels[0].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/lat64";
    slot.pluginName = "delay";
    scene.channels[0].inserts.push_back(slot);
    scene.channels[0].chain = {{pluginrack::ChainItemType::Insert, 3}};
    addOutput(scene, 1);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 1);

    LatencyFactory factory;
    pluginrack::MixerEngine engine;
    engine.setPluginFactory(&factory);
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));

    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    // One single cluster at the insert delay: without compensation the bus
    // copy would arrive at index 0 while the direct one lands at 64.
    REQUIRE(firstNonZero(out) == 64);
    bool silentBefore = true;
    bool silentAfter = true;
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (i < 64 && std::fabs(out[i]) > 1.0e-6f) silentBefore = false;
        if (i > 64 && std::fabs(out[i]) > 1.0e-6f) silentAfter = false;
    }
    REQUIRE(silentBefore);
    REQUIRE(silentAfter);
    REQUIRE(std::fabs(out[64]) > 1.0e-3f);
}

TEST_CASE("mixer bills multiband lookahead in the bus exit") {
    // The bus runs a 2 ms (96-sample) multiband lookahead. The direct route
    // must be padded by the lookahead so both copies land together; an
    // unbilled lookahead leaves the direct copy 96 samples early.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::MultibandEffect mb;
    mb.id = 7;
    mb.lookaheadMs = 2.0f;
    mb.bands.push_back(pluginrack::MultibandBand{});
    scene.buses[0].multibandEffects.push_back(mb);
    scene.buses[0].chain = {{pluginrack::ChainItemType::Multiband, 7}};
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addBusRoute(scene, 4, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    pluginrack::MixerEngine engine = prepareEngine(scene);

    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    REQUIRE(firstNonZero(out) == 96);
    REQUIRE(std::fabs(out[96]) > 1.0e-3f);
}

TEST_CASE("mixer runs upstream vst slots before a builtin-row join") {
    // Output chain is [64-sample VST, 96-sample multiband lookahead]. Two
    // channels feed the bus — one pre-chain, one on the VST row — and both
    // go direct as well. Every copy traverses the lookahead, so the exit
    // sits at 64 + 96. Billing only the slots splits the direct copies off
    // at 64.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addChannel(scene, 2);
    scene.channels[0].effects.clear();
    scene.channels[1].effects.clear();
    addOutput(scene, 1);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/lat64";
    slot.pluginName = "delay";
    scene.buses[0].inserts.push_back(slot);
    pluginrack::MultibandEffect mb;
    mb.id = 7;
    mb.lookaheadMs = 2.0f;
    mb.bands.push_back(pluginrack::MultibandBand{});
    scene.buses[0].multibandEffects.push_back(mb);
    scene.buses[0].chain = {{pluginrack::ChainItemType::Insert, 3},
                            {pluginrack::ChainItemType::Multiband, 7}};
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    pluginrack::BusSend atVst;
    atVst.channelId = 2;
    atVst.busId = 4;
    atVst.destTap.kind = pluginrack::Tap::Kind::Item;
    atVst.destTap.itemId = 3;
    atVst.destTap.hasItemType = true;
    atVst.destTap.itemType = pluginrack::ChainItemType::Insert;
    scene.busSends.push_back(atVst);
    addBusRoute(scene, 4, 1);
    addRoute(scene, 1, 1);
    addRoute(scene, 2, 1);

    LatencyFactory factory;
    pluginrack::MixerEngine engine;
    engine.setPluginFactory(&factory);
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));
    const auto rendered = renderImpulse(engine, 1, 5, 0, 2);
    const auto& out = rendered[0];
    // Both channels drive the bus — one pre-chain, one on the VST row — so
    // the VST-row join must carry signal too: one pre-pan 0.5 copy plus
    // three post-pan 0.35 copies, all at the 64+96 exit.
    REQUIRE(firstNonZero(out) == 160);
    REQUIRE(std::fabs(out[160] - 0.5f * (1.0f + 3.0f * 0.70710678f)) < 5.0e-2f);
    bool oneCluster = true;
    for (std::size_t i = 161; i < out.size(); ++i) {
        if (std::fabs(out[i]) > 1.0e-5f) oneCluster = false;
    }
    REQUIRE(oneCluster);
}

TEST_CASE("mixer a factory-less vst row still publishes its item tap") {
    // No plugin factory, so the VST row is a wire: nothing processes, but
    // the Item tap must still capture the strip signal at that chain
    // position. Skipping the push leaves the bus copy silent while the
    // direct copy renders, halving the summed peak.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addOutput(scene, 1);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/missing";
    slot.pluginName = "missing";
    scene.buses[0].inserts.push_back(slot);
    scene.buses[0].chain = {{pluginrack::ChainItemType::Insert, 3}};
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    pluginrack::Tap atVst;
    atVst.kind = pluginrack::Tap::Kind::Item;
    atVst.itemId = 3;
    atVst.hasItemType = true;
    atVst.itemType = pluginrack::ChainItemType::Insert;
    pluginrack::BusRoute route;
    route.busId = 4;
    route.outputId = 1;
    route.tap = atVst;
    scene.busRoutes.push_back(route);
    addRoute(scene, 1, 1);

    // No factory: every VST row renders as a wire.
    pluginrack::MixerEngine engine;
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));
    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    // Post-pan direct (0.35) plus pre-pan-tap bus copy (0.5) at zero.
    REQUIRE(firstNonZero(out) == 0);
    REQUIRE(std::fabs(out[0] - 0.5f * (1.0f + 0.70710678f)) < 5.0e-2f);
}

TEST_CASE("mixer taps a builtin row below a vst in row order") {
    // The bus chain is [64-sample VST, EQ]. A bus route reading the EQ row
    // must see the post-VST signal: the strip runs the VST first, then the
    // EQ, and the billed EQ-row latency (64 + 48) matches what the tap
    // captured. Running all built-ins before the VST captures pre-VST audio
    // at the EQ tap while billing it as post-VST, splitting the bus copy
    // 64 samples early off the padded direct copy.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addOutput(scene, 1);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/lat64";
    slot.pluginName = "delay";
    scene.buses[0].inserts.push_back(slot);
    scene.buses[0].eqEnabled = true;
    scene.buses[0].eqBands = pluginrack::defaultEqBands();
    scene.buses[0].eqDelayMs = 1.0f;
    scene.buses[0].chain = {{pluginrack::ChainItemType::Insert, 3},
                            {pluginrack::ChainItemType::Eq, 0}};
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    pluginrack::Tap afterEq;
    afterEq.kind = pluginrack::Tap::Kind::Item;
    afterEq.itemId = 0;
    afterEq.hasItemType = true;
    afterEq.itemType = pluginrack::ChainItemType::Eq;
    pluginrack::BusRoute route;
    route.busId = 4;
    route.outputId = 1;
    route.tap = afterEq;
    scene.busRoutes.push_back(route);
    addRoute(scene, 1, 1);

    LatencyFactory factory;
    pluginrack::MixerEngine engine;
    engine.setPluginFactory(&factory);
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));
    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    // Bus exit 64 + 48: the direct copy pads there and the EQ-tap bus copy
    // lands with it, one cluster, nothing anywhere else. The 112 peak must
    // carry both copies (post-pan direct plus the pre-pan-tap bus copy), so
    // a silent bus tap cannot satisfy this test on the direct copy alone.
    REQUIRE(firstNonZero(out) == 112);
    REQUIRE(std::fabs(out[112] - 0.5f * (1.0f + 0.70710678f)) < 5.0e-2f);
    bool oneCluster = true;
    for (std::size_t i = 113; i < out.size(); ++i) {
        // The flat EQ leaves a small biquad transient after the impulse;
        // anything above 1e-2 past the cluster is a real second copy.
        if (std::fabs(out[i]) > 1.0e-2f) oneCluster = false;
    }
    REQUIRE(oneCluster);
}

TEST_CASE("mixer a factory-less vst row still lands destination feeds") {
    // No plugin factory, so the VST row is a wire. The bus chain is [EQ with
    // 1 ms delay, VST]: a channel feed landing on the VST row must enter
    // after the EQ, traversing only the wire. Redirecting the landing to the
    // pre-chain sum instead runs the feed through the EQ's 48-sample delay
    // line, pushing the bus copy 48 samples late off the direct copy.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addOutput(scene, 1);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/missing";
    slot.pluginName = "missing";
    scene.buses[0].inserts.push_back(slot);
    scene.buses[0].eqEnabled = true;
    scene.buses[0].eqBands = pluginrack::defaultEqBands();
    scene.buses[0].eqDelayMs = 1.0f;
    scene.buses[0].chain = {{pluginrack::ChainItemType::Eq, 0},
                            {pluginrack::ChainItemType::Insert, 3}};
    pluginrack::BusSend atVst;
    atVst.channelId = 1;
    atVst.busId = 4;
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    atVst.tap = input;
    atVst.destTap.kind = pluginrack::Tap::Kind::Item;
    atVst.destTap.itemId = 3;
    atVst.destTap.hasItemType = true;
    atVst.destTap.itemType = pluginrack::ChainItemType::Insert;
    scene.busSends.push_back(atVst);
    addBusRoute(scene, 4, 1);
    addRoute(scene, 1, 1);

    // No factory: the VST row renders as a wire.
    pluginrack::MixerEngine engine;
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));
    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    // The feed enters after the EQ, so nothing pads the direct copy and the
    // bus copy lands with it at zero: post-pan direct plus pre-pan-tap bus
    // copy, one cluster, nothing anywhere else.
    REQUIRE(firstNonZero(out) == 0);
    REQUIRE(std::fabs(out[0] - 0.5f * (1.0f + 0.70710678f)) < 5.0e-2f);
    bool oneCluster = true;
    for (std::size_t i = 1; i < out.size(); ++i) {
        // The flat EQ leaves a small biquad transient after the impulse;
        // anything above 1e-2 past the cluster is a real second copy.
        if (std::fabs(out[i]) > 1.0e-2f) oneCluster = false;
    }
    REQUIRE(oneCluster);
}

TEST_CASE("mixer keeps row order over inserts-vector order at a vst-row join") {
    // The bus inserts vector lists slot B (32 samples) before slot A (64),
    // but the bus chain rows run A then B. A feed joining before row B must
    // see A already run and B still pending, so the bus copy traverses only
    // B (32 samples) and lands with the padded direct copy at 32. Billing or
    // running by vector order runs B before the join, so the feed traverses
    // A after it and the copies split apart.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addBus(scene, 4);
    pluginrack::InsertSlot slotB;
    slotB.id = 5;
    slotB.pluginPath = "/lat32";
    slotB.pluginName = "delay-b";
    pluginrack::InsertSlot slotA;
    slotA.id = 3;
    slotA.pluginPath = "/lat64";
    slotA.pluginName = "delay-a";
    scene.buses[0].inserts.push_back(slotB);
    scene.buses[0].inserts.push_back(slotA);
    scene.buses[0].chain = {{pluginrack::ChainItemType::Insert, 3},
                            {pluginrack::ChainItemType::Insert, 5}};
    pluginrack::BusSend atB;
    atB.channelId = 1;
    atB.busId = 4;
    atB.tap.kind = pluginrack::Tap::Kind::Input;
    atB.destTap.kind = pluginrack::Tap::Kind::Item;
    atB.destTap.itemId = 5;
    atB.destTap.hasItemType = true;
    atB.destTap.itemType = pluginrack::ChainItemType::Insert;
    scene.busSends.push_back(atB);
    addBusRoute(scene, 4, 1);
    addRoute(scene, 1, 1);

    LatencyFactory factory;
    pluginrack::MixerEngine engine;
    engine.setPluginFactory(&factory);
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));
    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    // The direct copy pads to the bus exit and the bus copy must be there
    // too: post-pan direct (0.35) plus pre-pan-tap bus copy (0.5), nothing
    // anywhere else.
    REQUIRE(firstNonZero(out) == 32);
    REQUIRE(std::fabs(out[32] - 0.5f * (1.0f + 0.70710678f)) < 5.0e-2f);
    bool oneCluster = true;
    for (std::size_t i = 33; i < out.size(); ++i) {
        if (std::fabs(out[i]) > 1.0e-5f) oneCluster = false;
    }
    REQUIRE(oneCluster);
}

TEST_CASE("mixer a shorter output block reads the bus block head") {
    // A 128-frame output shares a 256-frame bus block. The bus tap ring
    // holds the full 256 pushed samples; reading the output's 128 must
    // start at the block head, not at the ring tail (which would be silent
    // for an impulse at sample zero).
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    addBusSend(scene, 1, 4);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);
    scene.busRoutes.back().tap.kind = pluginrack::Tap::Kind::Input;
    pluginrack::MixerEngine engine = prepareEngine(scene);

    StereoBuffer in(256, 0.0f);
    in.left[0] = 0.5f;
    in.right[0] = 0.5f;
    StereoBuffer fullOut(256, 0.0f);
    StereoBuffer shortOut(128, 0.0f);
    const pluginrack::AudioBlock inputs[] = {in.inputBlock()};

    // Uniform-control: the same topology with a full-size second output
    // must carry the same bus copy the short output reads.
    StereoBuffer fullOut2(256, 0.0f);
    pluginrack::AudioBlock outputsFull[] = {fullOut.outputBlock(), fullOut2.outputBlock()};
    engine.render(inputs, outputsFull);
    REQUIRE(fullOut2.left[0] == Catch::Approx(fullOut.left[0]));

    pluginrack::AudioBlock outputs[] = {fullOut.outputBlock(), shortOut.outputBlock()};
    engine.render(inputs, outputs);

    REQUIRE(fullOut.left[0] == Catch::Approx(0.5f * 0.70710678f));
    // The short output reads the bus block head: its bus copy equals the
    // post-pan send sum, exactly what the direct copy carries.
    REQUIRE(shortOut.left[0] == Catch::Approx(fullOut.left[0]));
    REQUIRE(firstNonZero(std::vector<float>(shortOut.left.begin(), shortOut.left.end())) == 0);
}

TEST_CASE("mixer an insert slot with no chain row stays silent") {
    // A slot the chain never names is an orphan: the live plan builds steps
    // per row and never runs it, so the offline mixer must skip it too
    // instead of running its latency unbilled at the strip end.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addOutput(scene, 1);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/lat64";
    slot.pluginName = "delay";
    scene.buses[0].inserts.push_back(slot);
    addBusSend(scene, 1, 4);
    addBusRoute(scene, 4, 1);
    addRoute(scene, 1, 1);

    LatencyFactory factory;
    pluginrack::MixerEngine engine;
    engine.setPluginFactory(&factory);
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));
    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    // Both copies land at zero: a run orphan would split a copy off to 64.
    REQUIRE(firstNonZero(out) == 0);
    REQUIRE(std::fabs(out[0] - 0.70710678f) < 5.0e-2f);
    bool oneCluster = true;
    for (std::size_t i = 1; i < out.size(); ++i) {
        if (std::fabs(out[i]) > 1.0e-5f) oneCluster = false;
    }
    REQUIRE(oneCluster);
}

TEST_CASE("mixer a bypassed vst row with no factory still traverses the eq below") {
    // Without a plugin factory the VST row is a wire. A feed entering at it
    // must still traverse the EQ row below, and the direct copy must pad to
    // the same point, so both copies coincide at the EQ delay.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addOutput(scene, 1);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/missing";
    slot.pluginName = "missing";
    slot.bypassed = true;
    scene.buses[0].inserts.push_back(slot);
    scene.buses[0].eqEnabled = true;
    scene.buses[0].eqBands = pluginrack::defaultEqBands();
    scene.buses[0].eqDelayMs = 1.0f;
    scene.buses[0].chain = {{pluginrack::ChainItemType::Insert, 3},
                            {pluginrack::ChainItemType::Eq, 0}};
    pluginrack::BusSend atVst;
    atVst.channelId = 1;
    atVst.busId = 4;
    atVst.tap.kind = pluginrack::Tap::Kind::Input;
    atVst.destTap.kind = pluginrack::Tap::Kind::Item;
    atVst.destTap.itemId = 3;
    atVst.destTap.hasItemType = true;
    atVst.destTap.itemType = pluginrack::ChainItemType::Insert;
    scene.busSends.push_back(atVst);
    addBusRoute(scene, 4, 1);
    addRoute(scene, 1, 1);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    // Direct (post-pan 0.35) plus bus copy (pre-pan tap 0.5) at the EQ delay.
    REQUIRE(firstNonZero(out) == 48);
    REQUIRE(std::fabs(out[48] - 0.5f * (1.0f + 0.70710678f)) < 5.0e-2f);
    bool oneCluster = true;
    for (std::size_t i = 49; i < out.size(); ++i) {
        if (std::fabs(out[i]) > 1.0e-2f) oneCluster = false;
    }
    REQUIRE(oneCluster);
}

TEST_CASE("mixer a pre-chain feed into an eq-latent bus pads the direct") {
    // Same strip as above but through the legacy pre-chain landing: the feed
    // traverses the EQ line, so the exit must pad the direct copy instead of
    // leaving it 48 samples early.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addOutput(scene, 1);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    scene.buses[0].eqEnabled = true;
    scene.buses[0].eqBands = pluginrack::defaultEqBands();
    scene.buses[0].eqDelayMs = 1.0f;
    scene.buses[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addBusRoute(scene, 4, 1);
    addRoute(scene, 1, 1);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    REQUIRE(firstNonZero(out) == 48);
    REQUIRE(std::fabs(out[48] - 0.5f * (1.0f + 0.70710678f)) < 5.0e-2f);
    bool oneCluster = true;
    for (std::size_t i = 49; i < out.size(); ++i) {
        if (std::fabs(out[i]) > 1.0e-2f) oneCluster = false;
    }
    REQUIRE(oneCluster);
}

TEST_CASE("mixer aligns channels with different insert latencies at one output") {
    // Two channels meet at one output; one runs a 64-sample insert. The
    // shorter channel must be padded so the mix point gets one impulse.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addChannel(scene, 2);
    scene.channels[0].effects.clear();
    scene.channels[1].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/lat64";
    slot.pluginName = "delay";
    scene.channels[0].inserts.push_back(slot);
    scene.channels[0].chain = {{pluginrack::ChainItemType::Insert, 3}};
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    addRoute(scene, 2, 1);

    LatencyFactory factory;
    pluginrack::MixerEngine engine;
    engine.setPluginFactory(&factory);
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));
    const auto rendered = renderImpulse(engine, 1);
    const auto& out = rendered[0];
    REQUIRE(firstNonZero(out) == 64);
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (i != 64) REQUIRE(std::fabs(out[i]) <= 1.0e-6f);
    }
}

TEST_CASE("mixer keeps an unrelated direct output free of another output's bus latency") {
    // Output 1 is a direct route; output 2 receives the same channel through a
    // 64-sample bus. Aligning output 2 must not delay output 1.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects.clear();
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    scene.buses[0].effects.clear();
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "/lat64";
    slot.pluginName = "delay";
    scene.buses[0].inserts.push_back(slot);
    scene.buses[0].chain = {{pluginrack::ChainItemType::Insert, 3}};
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    LatencyFactory factory;
    pluginrack::MixerEngine engine;
    engine.setPluginFactory(&factory);
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));
    const auto rendered = renderImpulse(engine, 2);
    REQUIRE(firstNonZero(rendered[0]) == 0);
    REQUIRE(firstNonZero(rendered[1]) == 64);
}


TEST_CASE("mixer compensates limiter look-ahead across tap points") {
    // The limiter is a chain row, so it runs; its default 1.5 ms look-ahead
    // (72 samples) must show up in the strip latency the same way the physical
    // delay does.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].limiterEffects = {pluginrack::makeDefaultLimiterEffect(7)};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Limiter, 7}};
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 2);
    REQUIRE(firstNonZero(rendered[0]) == 72);
    REQUIRE(firstNonZero(rendered[1]) == 72);
}

TEST_CASE("mixer compensates eq delay across tap points") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    scene.channels[0].eqBands = pluginrack::defaultEqBands();
    for (auto& band : scene.channels[0].eqBands) {
        band.enabled = false; // delay only: no band may colour the impulse
    }
    scene.channels[0].eqDelayMs = 1.0f; // 48 samples at 48 kHz
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 2);
    REQUIRE(firstNonZero(rendered[0]) == 48);
    REQUIRE(firstNonZero(rendered[1]) == 48);
}

TEST_CASE("mixer item tap on an Eq row carries the eq-delayed signal") {
    // An Item tap names a chain row and bills the latency up to and including
    // it. On an Eq row that total already contains the delay line, so the
    // tapped copy needs no padding and still leaves with the direct route.
    // A ring written before the EQ instead of after it would arrive early.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].eqEnabled = true;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    scene.channels[0].eqBands = pluginrack::defaultEqBands();
    for (auto& band : scene.channels[0].eqBands) {
        band.enabled = false; // delay only: no band may colour the impulse
    }
    scene.channels[0].eqDelayMs = 1.0f; // 48 samples at 48 kHz
    addOutput(scene, 1);
    addOutput(scene, 2);
    pluginrack::Tap item;
    item.kind = pluginrack::Tap::Kind::Item;
    item.itemId = 0;
    addTappedRoute(scene, 1, 2, item);
    addRoute(scene, 1, 1);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 2);
    REQUIRE(firstNonZero(rendered[0]) == 48);
    REQUIRE(firstNonZero(rendered[1]) == 48);
    REQUIRE(std::fabs(rendered[1][48]) > 1.0e-3f);
}

TEST_CASE("mixer item tap before the Eq row is compensated to the direct output") {
    // The Dynamics row sits ahead of the Eq row. Its tap must be padded by the
    // EQ delay so it still lands with the direct output; billing the EQ delay
    // before the Dynamics row instead would leave the tapped copy early.
    // The Eq tap sits after the delay line, so it carries the delay already
    // and must not be padded a second time (that would land it 48 late).
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects = {pluginrack::defaultDynamicsEffects().front()}; // id 1
    scene.channels[0].eqEnabled = true;
    scene.channels[0].eqBands = pluginrack::defaultEqBands();
    for (auto& band : scene.channels[0].eqBands) {
        band.enabled = false; // delay only, so both tapped copies match
    }
    scene.channels[0].eqDelayMs = 1.0f; // 48 samples at 48 kHz
    scene.channels[0].chain = {{pluginrack::ChainItemType::Dynamics, 1},
                               {pluginrack::ChainItemType::Eq, 0}};
    addOutput(scene, 1);
    addOutput(scene, 2);
    addOutput(scene, 3);
    pluginrack::Tap dynamicsTap;
    dynamicsTap.kind = pluginrack::Tap::Kind::Item;
    dynamicsTap.itemId = 1;
    addTappedRoute(scene, 1, 2, dynamicsTap);
    pluginrack::Tap eqTap;
    eqTap.kind = pluginrack::Tap::Kind::Item;
    eqTap.itemId = 0;
    addTappedRoute(scene, 1, 3, eqTap);
    addRoute(scene, 1, 1);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 3);
    REQUIRE(firstNonZero(rendered[0]) == 48);
    REQUIRE(firstNonZero(rendered[1]) == 48);
    REQUIRE(firstNonZero(rendered[2]) == 48);
    // Both taps are pre-fader, so their samples are directly comparable: the
    // padded pre-EQ copy must equal the post-EQ one.
    REQUIRE(rendered[1][48] == Catch::Approx(rendered[2][48]).margin(1.0e-6f));
}

TEST_CASE("mixer runs an unchained eq as the last fallback step") {
    // A strip can carry eqEnabled, bands and a delay with no Eq row (a scene
    // saved before per-strip ordering). The EQ then has no place in the chain,
    // so it closes the fallback pass - the same last position live render
    // gives it. The delay applies and the direct route is billed for it, so
    // the dry and tapped paths stay aligned.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].eqEnabled = true;
    scene.channels[0].eqBands = pluginrack::defaultEqBands();
    for (auto& band : scene.channels[0].eqBands) {
        band.enabled = false; // delay only: no band may colour the impulse
    }
    scene.channels[0].eqDelayMs = 1.0f; // 48 samples at 48 kHz, if it ran
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 2);
    REQUIRE(firstNonZero(rendered[0]) == 48);
    REQUIRE(firstNonZero(rendered[1]) == 48);

    // It renders the bands too, not only the delay line: +6 dB at 1 kHz
    // doubles a 1 kHz sine exactly like the row path does.
    pluginrack::Scene coloured = eqTestScene();
    coloured.channels[0].eqEnabled = true; // still no Eq row
    coloured.channels[0].eqBands = pluginrack::defaultEqBands();
    coloured.channels[0].eqBands[3].gainDb = 6.0f;
    pluginrack::MixerEngine reference = prepareEngine(eqTestScene());
    pluginrack::MixerEngine boosted = prepareEngine(coloured);
    REQUIRE(sineOutputPeak(boosted) / sineOutputPeak(reference) ==
            Catch::Approx(2.0f).margin(0.08f));
}

TEST_CASE("mixer unchained eq enabled after prepare runs its delay") {
    // buildStrip() used to append the unchained Eq fallback step only when the
    // strip was prepared with eqEnabled already set. A strip prepared while
    // bypassed and then enabled through setChannelEqBypassed() flipped
    // strip.eqEnabled but had no Eq step at all, so neither the EQ nor its
    // delay ever ran. The live engine re-checks the bypass flag every block,
    // so the step has to be there unconditionally.
    auto sceneFor = [] {
        pluginrack::Scene scene = makeScene();
        addChannel(scene, 1);
        scene.channels[0].eqEnabled = false; // stays off at prepare
        scene.channels[0].eqBands = pluginrack::defaultEqBands();
        for (auto& band : scene.channels[0].eqBands) {
            band.enabled = false; // isolate the delay ring
        }
        scene.channels[0].eqDelayMs = 1.0f; // 48 samples at 48 kHz
        addOutput(scene, 1);
        addRoute(scene, 1, 1);
        return scene;
    };

    // Bypassed at prepare: the delay stays out of the path.
    pluginrack::MixerEngine bypassed = prepareEngine(sceneFor());
    REQUIRE(firstNonZero(renderImpulse(bypassed, 1)[0]) == 0);

    // Enabled after prepare: the fallback step the fix appends runs the delay.
    pluginrack::MixerEngine enabled = prepareEngine(sceneFor());
    enabled.setChannelEqBypassed(0, false);
    const auto delayed = renderImpulse(enabled, 1);
    REQUIRE(firstNonZero(delayed[0]) == 48);
    REQUIRE(delayed[0][48] == Catch::Approx(0.5f * kCenterPanGain));

    // Bypassed again: the delayed position is silent and the dry path returns.
    pluginrack::MixerEngine toggled = prepareEngine(sceneFor());
    toggled.setChannelEqBypassed(0, false);
    toggled.setChannelEqBypassed(0, true);
    const auto dry = renderImpulse(toggled, 1);
    REQUIRE(firstNonZero(dry[0]) == 0);
    REQUIRE(dry[0][48] == 0.0f);
}

TEST_CASE("mixer runs the eq at its row and in chain order") {
    // With an Eq row the EQ runs there, and the direct route is billed for
    // the delay so both paths still leave together.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].eqEnabled = true;
    scene.channels[0].eqBands = pluginrack::defaultEqBands();
    for (auto& band : scene.channels[0].eqBands) {
        band.enabled = false;
    }
    scene.channels[0].eqDelayMs = 1.0f; // 48 samples at 48 kHz
    scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    pluginrack::MixerEngine withRow = prepareEngine(scene);
    const auto withRowRendered = renderImpulse(withRow, 2);
    REQUIRE(firstNonZero(withRowRendered[0]) == 48);
    REQUIRE(firstNonZero(withRowRendered[1]) == 48);

    // Ordering: the EQ acts on the signal at its row, not on the strip input.
    // A limiter fed the unboosted sine clamps a small peak; the boost placed
    // after it survives, while the reverse order drives the limiter with the
    // boost and clamps it back down.
    auto limiter = pluginrack::makeDefaultLimiterEffect(7);
    limiter.ceilingDb = -6.0f;
    limiter.inputGainDb = 12.0f;

    pluginrack::Scene after = eqTestScene();
    after.channels[0].eqEnabled = true;
    after.channels[0].eqBands = pluginrack::defaultEqBands();
    after.channels[0].eqBands[3].gainDb = 12.0f; // the 1 kHz peak band
    after.channels[0].limiterEffects = {limiter};
    after.channels[0].chain = {{pluginrack::ChainItemType::Limiter, 7},
                               {pluginrack::ChainItemType::Eq, 0}};
    pluginrack::MixerEngine afterEngine = prepareEngine(after);

    pluginrack::Scene before = eqTestScene();
    before.channels[0].eqEnabled = true;
    before.channels[0].eqBands = pluginrack::defaultEqBands();
    before.channels[0].eqBands[3].gainDb = 12.0f;
    before.channels[0].limiterEffects = {limiter};
    before.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0},
                                {pluginrack::ChainItemType::Limiter, 7}};
    pluginrack::MixerEngine beforeEngine = prepareEngine(before);

    const float afterPeak = sineOutputPeak(afterEngine);
    const float beforePeak = sineOutputPeak(beforeEngine);
    REQUIRE(beforePeak > 0.1f);
    REQUIRE(afterPeak / beforePeak > 1.8f);
}

TEST_CASE("mixer aligns a bypassed denoiser against the compensated send") {
    // Bypassed or not, the denoiser passes audio through its 512-sample OLA
    // ring, and the latency model must count it unconditionally.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect(6);
    effect.bypassed = true;
    scene.channels[0].spectralDenoiserEffects = {effect};
    scene.channels[0].chain = {{pluginrack::ChainItemType::SpectralDenoiser, 6}};
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    // The impulse sits mid-window (sample 0 falls on the Hann window's zero,
    // which would erase it) and must leave both paths at 128 + 512.
    const auto rendered = renderImpulse(engine, 2, 5, 128);
    const double direct = centroid(rendered[0]);
    const double send = centroid(rendered[1]);
    REQUIRE(direct > 0.0);
    REQUIRE(send > 0.0);
    // The compensated paths must leave together, never 512 samples apart.
    REQUIRE(std::fabs(direct - send) <= 1.5);
    REQUIRE(firstNonZero(rendered[0]) == 640);
    REQUIRE(firstNonZero(rendered[1]) == 640);
    REQUIRE(std::fabs(rendered[0][640]) > 1.0e-3f);
    REQUIRE(std::fabs(rendered[1][640]) > 1.0e-3f);
}

TEST_CASE("mixer taps on a stale chain row still see the strip signal") {
    // A scene may carry a chain row for an effect id the strip no longer
    // holds. The row does not process anything, but a tap aimed at it used
    // to stay silent forever instead of carrying the signal at that spot.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].chain = {{pluginrack::ChainItemType::Dynamics, 99}};
    addOutput(scene, 1);
    pluginrack::Tap item;
    item.kind = pluginrack::Tap::Kind::Item;
    item.itemId = 99;
    addTappedRoute(scene, 1, 1, item);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 1);
    REQUIRE(firstNonZero(rendered[0]) == 0);
    REQUIRE(std::fabs(rendered[0][0]) > 1.0e-3f);
}

TEST_CASE("mixer ignores an unchained limiter that shares an id with a chain row") {
    // Built-in families mint ids independently, so a scene can hold a
    // Dynamics row with id 1 and a Limiter that is also id 1 but has no row.
    // Rows are the only thing that runs an effect, so the unchained limiter
    // neither processes nor delays: no look-ahead may pad the tapped send.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects = pluginrack::defaultDynamicsEffects(); // ids 1, 2
    scene.channels[0].limiterEffects = {pluginrack::makeDefaultLimiterEffect(1)};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Dynamics, 1}};
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 2);
    REQUIRE(firstNonZero(rendered[0]) == 0);
    REQUIRE(firstNonZero(rendered[1]) == 0);
}

TEST_CASE("mixer ignores an unchained denoiser that shares an id with a chain row") {
    // Same id collision as above, one family over: without a row the denoiser
    // does not run, so its 512-sample OLA delay must not be in the path.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects = pluginrack::defaultDynamicsEffects(); // ids 1, 2
    auto denoiser = pluginrack::makeDefaultSpectralDenoiserEffect(1);
    denoiser.reductionDb = 0.0f;
    scene.channels[0].spectralDenoiserEffects = {denoiser};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Dynamics, 1}};
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 2, 5, 128);
    REQUIRE(firstNonZero(rendered[0]) == 128);
    REQUIRE(firstNonZero(rendered[1]) == 128);
}

TEST_CASE("mixer skips a bypassed denoiser that has no chain row") {
    // Rows are the only thing that runs an effect, bypassed or not, so an
    // unchained denoiser neither processes nor delays.
    // A chained bypassed denoiser still runs (see the alignment test above).
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    auto denoiser = pluginrack::makeDefaultSpectralDenoiserEffect(5);
    denoiser.bypassed = true;
    scene.channels[0].spectralDenoiserEffects = {denoiser};
    addOutput(scene, 1);
    addOutput(scene, 2);
    addBus(scene, 4);
    pluginrack::Tap input;
    input.kind = pluginrack::Tap::Kind::Input;
    addTappedBusSend(scene, 1, 4, input);
    addRoute(scene, 1, 1);
    addBusRoute(scene, 4, 2);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 2, 5, 128);
    REQUIRE(firstNonZero(rendered[0]) == 128);
    REQUIRE(firstNonZero(rendered[1]) == 128);
}

TEST_CASE("mixer a typed tap picks its own row when two families share an id") {
    // Gate and Feedback Suppressor are both id 1 on one strip. A tap that
    // carries the row's type must address that row, not the first row with the
    // id. Here the second id-1 row is a limiter with a hard ceiling, so the two
    // copies are distinguishable by level: the Dynamics tap sees the impulse
    // before the limiter, the Limiter tap after it.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects = {pluginrack::defaultDynamicsEffects().front()};
    auto limiter = pluginrack::makeDefaultLimiterEffect(1);
    // -12 dB is the floor the scene validator accepts; the impulse must come
    // out of the Limiter tap at about a quarter of the pre-limiter copy.
    limiter.ceilingDb = -12.0f;
    scene.channels[0].limiterEffects = {limiter};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Dynamics, 1},
                               {pluginrack::ChainItemType::Limiter, 1}};
    addOutput(scene, 1);
    addOutput(scene, 2);
    addOutput(scene, 3);

    pluginrack::Tap dynamicsTap;
    dynamicsTap.kind = pluginrack::Tap::Kind::Item;
    dynamicsTap.itemId = 1;
    dynamicsTap.hasItemType = true;
    dynamicsTap.itemType = pluginrack::ChainItemType::Dynamics;
    addTappedRoute(scene, 1, 2, dynamicsTap);

    pluginrack::Tap limiterTap;
    limiterTap.kind = pluginrack::Tap::Kind::Item;
    limiterTap.itemId = 1;
    limiterTap.hasItemType = true;
    limiterTap.itemType = pluginrack::ChainItemType::Limiter;
    addTappedRoute(scene, 1, 3, limiterTap);
    addRoute(scene, 1, 1);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 3);
    // Both taps are latency-compensated to the same block (72 samples of
    // limiter look-ahead), but only the Limiter tap carries the squashed level:
    // the default Dynamics row alone leaves the impulse at 0.5, the -12 dB
    // ceiling takes the post-limiter copy down to about a quarter.
    REQUIRE(firstNonZero(rendered[1]) == 72);
    REQUIRE(firstNonZero(rendered[2]) == 72);
    REQUIRE(std::fabs(rendered[1][72]) > 1.5f * std::fabs(rendered[2][72]));
}

TEST_CASE("mixer a duplicate-id row that owns no tap does not republish it") {
    // chain = [Dynamics 1, Limiter 1]: the Item tap on id 1 belongs to the
    // first row, the Dynamics. The Limiter row repeats the id but owns no tap,
    // so the ring must keep the post-Dynamics signal. Its look-ahead still
    // bills, padding that copy to land with the post-Limiter direct output.
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    scene.channels[0].effects = {pluginrack::defaultDynamicsEffects().front()};
    scene.channels[0].limiterEffects = {pluginrack::makeDefaultLimiterEffect(1)};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Dynamics, 1},
                               {pluginrack::ChainItemType::Limiter, 1}};
    addOutput(scene, 1);
    addOutput(scene, 2);
    pluginrack::Tap item;
    item.kind = pluginrack::Tap::Kind::Item;
    item.itemId = 1;
    addTappedRoute(scene, 1, 2, item);
    addRoute(scene, 1, 1);

    pluginrack::MixerEngine engine = prepareEngine(scene);
    const auto rendered = renderImpulse(engine, 2);
    // Limiter look-ahead is 72 samples at 48 kHz.
    REQUIRE(firstNonZero(rendered[0]) == 72);
    REQUIRE(firstNonZero(rendered[1]) == 72);
    REQUIRE(std::fabs(rendered[1][72]) > 1.0e-3f);
    // One cluster only: a ring republished at the Limiter row would carry the
    // post-limiter impulse and land a second copy 72 samples later.
    bool oneCluster = true;
    for (std::size_t i = 73; i < rendered[1].size(); ++i) {
        if (std::fabs(rendered[1][i]) > 1.0e-5f) oneCluster = false;
    }
    REQUIRE(oneCluster);
}

