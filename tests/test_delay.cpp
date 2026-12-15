#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "pluginrack/DelayEffect.h"
#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneDiff.h"
#include "pluginrack/SceneValidator.h"
#include "support/AllocCounter.h"
#include "support/FxTestHelpers.h"

namespace {

pluginrack::DelayEffect wetDelay() {
    auto effect = pluginrack::makeDefaultDelayEffect(1);
    effect.mix = 1.0f;
    effect.timeMs = 100.0f;
    effect.feedback = 0.5f;
    return effect;
}

void runBlocks(pluginrack::DelayProcessor& p, std::vector<float>& l, std::vector<float>& r, int block) {
    const int total = static_cast<int>(l.size());
    for (int pos = 0; pos < total; pos += block) {
        p.process(l.data() + pos, r.data() + pos, std::min(block, total - pos));
    }
}

} // namespace

TEST_CASE("delay impulse response repeats at the set time with feedback decay") {
    pluginrack::DelayProcessor p;
    p.prepare(48000.0);
    p.setEffect(wetDelay());
    std::vector<float> l(20000, 0.0f), r(20000, 0.0f);
    l[0] = 1.0f;
    r[0] = 1.0f;
    runBlocks(p, l, r, 256);
    REQUIRE(l[4800] == Catch::Approx(1.0f).margin(1e-5));
    REQUIRE(l[9600] == Catch::Approx(0.5f).margin(1e-5));
    REQUIRE(l[14400] == Catch::Approx(0.25f).margin(1e-5));
    REQUIRE(std::fabs(l[4799]) < 1e-6f);
    REQUIRE(std::fabs(l[0]) < 1e-6f); // mix 1: no dry
}

TEST_CASE("delay dry/wet mix blends the dry signal") {
    auto effect = wetDelay();
    effect.mix = 0.25f;
    pluginrack::DelayProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    std::vector<float> l(6000, 0.0f), r(6000, 0.0f);
    l[0] = 1.0f;
    runBlocks(p, l, r, 512);
    REQUIRE(l[0] == Catch::Approx(0.75f).margin(1e-5));
    REQUIRE(l[4800] == Catch::Approx(0.25f).margin(1e-5));
}

TEST_CASE("delay ping-pong alternates repeats between channels") {
    auto effect = wetDelay();
    effect.pingPong = true;
    pluginrack::DelayProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    std::vector<float> l(16000, 0.0f), r(16000, 0.0f);
    l[0] = 1.0f;
    runBlocks(p, l, r, 256);
    REQUIRE(std::fabs(l[4800]) > 0.4f);
    REQUIRE(std::fabs(r[4800]) < 1e-6f);
    REQUIRE(std::fabs(r[9600]) > 0.1f);
    REQUIRE(std::fabs(l[9600]) < 1e-6f);
    REQUIRE(std::fabs(l[14400]) > 0.05f);
}

TEST_CASE("delay feedback filters darken the repeats") {
    auto run = [](float highCutHz, float lowCutHz) {
        auto effect = wetDelay();
        effect.highCutHz = highCutHz;
        effect.lowCutHz = lowCutHz;
        pluginrack::DelayProcessor p;
        p.prepare(48000.0);
        p.setEffect(effect);
        std::vector<float> l(12000, 0.0f), r(12000, 0.0f);
        l[0] = 1.0f;
        runBlocks(p, l, r, 256);
        float peak = 0.0f;
        for (int i = 9500; i < 9700; ++i) peak = std::max(peak, std::fabs(l[static_cast<std::size_t>(i)]));
        return peak;
    };
    const float open = run(20000.0f, 20.0f);
    REQUIRE(run(800.0f, 20.0f) < open * 0.5f);
}

TEST_CASE("delay feedback low-cut thins low-frequency repeats") {
    auto rms = [](float lowCutHz) {
        auto effect = wetDelay();
        effect.timeMs = 1000.0f / 60.0f; // one 60 Hz period: repeats stack
        effect.feedback = 0.8f;
        effect.lowCutHz = lowCutHz;
        pluginrack::DelayProcessor p;
        p.prepare(48000.0);
        p.setEffect(effect);
        std::vector<float> l(48000), r;
        for (std::size_t i = 0; i < l.size(); ++i) {
            l[i] = 0.5f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 60.0 * static_cast<double>(i) / 48000.0));
        }
        r = l;
        runBlocks(p, l, r, 256);
        double sum = 0.0;
        for (std::size_t i = 24000; i < l.size(); ++i) sum += static_cast<double>(l[i]) * l[i];
        return std::sqrt(sum / 24000.0);
    };
    REQUIRE(rms(1500.0f) < rms(20.0f) * 0.5);
}

TEST_CASE("delay bypass is bit-exact and leaves state alone") {
    auto effect = wetDelay();
    effect.bypassed = true;
    pluginrack::DelayProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    const auto in = fxtest::noise(5000, 0.8f);
    auto l = in;
    auto r = fxtest::noise(5000, 0.8f, 7u);
    const auto rIn = r;
    runBlocks(p, l, r, 333);
    REQUIRE(fxtest::bitEqual(l, in));
    REQUIRE(fxtest::bitEqual(r, rIn));
    REQUIRE(pluginrack::delayLatencySamples(effect, 48000.0) == 0);
}

TEST_CASE("delay output is independent of block size") {
    auto effect = wetDelay();
    effect.pingPong = true;
    effect.mix = 0.4f;
    effect.highCutHz = 6000.0f;
    const auto inL = fxtest::noise(30000, 0.5f, 1u);
    const auto inR = fxtest::noise(30000, 0.5f, 2u);
    auto render = [&](int block) {
        pluginrack::DelayProcessor p;
        p.prepare(48000.0);
        p.setEffect(effect);
        auto l = inL;
        auto r = inR;
        runBlocks(p, l, r, block);
        l.insert(l.end(), r.begin(), r.end());
        return l;
    };
    const auto a = render(1);
    REQUIRE(fxtest::bitEqual(a, render(64)));
    REQUIRE(fxtest::bitEqual(a, render(997)));
}

TEST_CASE("delay feedback stays bounded and decays to silence without denormals") {
    auto effect = wetDelay();
    effect.timeMs = 20.0f;
    effect.feedback = 5.0f; // clamped by the processor
    effect.pingPong = true;
    effect.highCutHz = 8000.0f;
    effect.lowCutHz = 60.0f;
    pluginrack::DelayProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    float peak = 0.0f;
    std::vector<float> l = fxtest::noise(48000, 1.0f);
    std::vector<float> r = fxtest::noise(48000, 1.0f, 99u);
    runBlocks(p, l, r, 512);
    for (const float v : l) peak = std::max(peak, std::fabs(v));
    REQUIRE(peak < 25.0f);
    // Silence in: the tail must decay and end at exact zero (denormals flushed).
    bool sawDenormal = false;
    std::vector<float> sl(48000, 0.0f), sr(48000, 0.0f);
    for (int sec = 0; sec < 40; ++sec) {
        std::fill(sl.begin(), sl.end(), 0.0f);
        std::fill(sr.begin(), sr.end(), 0.0f);
        runBlocks(p, sl, sr, 512);
        REQUIRE(fxtest::allFinite(sl));
        sawDenormal = sawDenormal || fxtest::anyDenormal(sl) || fxtest::anyDenormal(sr);
    }
    REQUIRE_FALSE(sawDenormal);
    REQUIRE(*std::max_element(sl.begin(), sl.end()) == 0.0f);
    REQUIRE(*std::min_element(sl.begin(), sl.end()) == 0.0f);
}

TEST_CASE("delay recovers from non-finite input") {
    pluginrack::DelayProcessor p;
    p.prepare(48000.0);
    p.setEffect(wetDelay());
    std::vector<float> l(2000, 0.0f), r(2000, 0.0f);
    l[10] = std::numeric_limits<float>::quiet_NaN();
    r[20] = std::numeric_limits<float>::infinity();
    runBlocks(p, l, r, 128);
    std::vector<float> l2(20000, 0.0f), r2(20000, 0.0f);
    runBlocks(p, l2, r2, 128);
    REQUIRE(fxtest::allFinite(l));
    REQUIRE(fxtest::allFinite(l2));
    REQUIRE(fxtest::allFinite(r2));
}

TEST_CASE("delay scene round trip and old scenes default") {
    auto scene = fxtest::oneChannelScene();
    auto effect = pluginrack::makeDefaultDelayEffect(3);
    effect.timeMs = 420.0f;
    effect.feedback = 0.6f;
    effect.lowCutHz = 120.0f;
    effect.highCutHz = 5000.0f;
    effect.pingPong = true;
    effect.mix = 0.45f;
    scene.channels[0].delayEffects = {effect};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Delay, 3}};
    const auto loaded = pluginrack::fromJson(pluginrack::toJson(scene));
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->channels[0].delayEffects == scene.channels[0].delayEffects);
    REQUIRE(loaded.scene->channels[0].chain == scene.channels[0].chain);

    // A delay with only an id loads every other field at its default.
    const std::string json = R"({"schemaVersion": 14, "name": "old", "sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1, "name": "mic",)"
                             R"("delayEffects": [{"id": 2}],)"
                             R"("chain": [{"type": "Delay", "id": 2}]}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [{"channelId": 1, "outputId": 1}]})";
    const auto old = pluginrack::fromJson(json);
    REQUIRE(old.errors.empty());
    REQUIRE(old.scene.has_value());
    REQUIRE(old.scene->channels[0].delayEffects.size() == 1);
    REQUIRE(old.scene->channels[0].delayEffects[0] == pluginrack::makeDefaultDelayEffect(2));
    REQUIRE(old.scene->schemaVersion == 14);

    // A scene with no delayEffects key at all loads with none.
    const std::string bare = R"({"schemaVersion": 14, "name": "old", "sampleRate": 48000,)"
                             R"("bufferFrames": 256, "channels": [{"id": 1, "name": "mic"}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [{"channelId": 1, "outputId": 1}]})";
    const auto none = pluginrack::fromJson(bare);
    REQUIRE(none.scene.has_value());
    REQUIRE(none.scene->channels[0].delayEffects.empty());
}

TEST_CASE("delay validator rejects out-of-range parameters") {
    auto scene = fxtest::oneChannelScene();
    scene.channels[0].delayEffects = {pluginrack::makeDefaultDelayEffect(1)};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Delay, 1}};
    REQUIRE(pluginrack::validate(scene).empty());
    auto bad = scene;
    bad.channels[0].delayEffects[0].feedback = 1.2f;
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
    bad = scene;
    bad.channels[0].delayEffects[0].timeMs = 0.0f;
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
    bad = scene;
    bad.channels[0].delayEffects[0].mix = std::numeric_limits<float>::quiet_NaN();
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
}

TEST_CASE("delay scene diff: parameter change is a value change, chain change is structural") {
    auto live = fxtest::oneChannelScene();
    live.channels[0].delayEffects = {pluginrack::makeDefaultDelayEffect(1)};
    live.channels[0].chain = {{pluginrack::ChainItemType::Delay, 1}};
    auto target = live;
    target.channels[0].delayEffects[0].timeMs = 500.0f;
    auto diff = pluginrack::diffSceneMix(live, target);
    REQUIRE_FALSE(diff.structural);
    REQUIRE(diff.valuesChanged);
    target = live;
    target.channels[0].chain.clear();
    diff = pluginrack::diffSceneMix(live, target);
    REQUIRE(diff.structural);
}

TEST_CASE("delay offline render matches across block sizes and bypass equals no effect") {
    auto scene = fxtest::oneChannelScene(256);
    auto effect = pluginrack::makeDefaultDelayEffect(1);
    effect.pingPong = true;
    effect.mix = 0.5f;
    effect.timeMs = 80.0f;
    scene.channels[0].delayEffects = {effect};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Delay, 1}};
    const auto a = fxtest::renderLeft(scene, 440.0f, 0.7f, 24000);
    auto smaller = scene;
    smaller.bufferFrames = 97;
    REQUIRE(fxtest::bitEqual(a, fxtest::renderLeft(smaller, 440.0f, 0.7f, 24000)));
    // The wet path really does something.
    auto plain = scene;
    plain.channels[0].delayEffects.clear();
    plain.channels[0].chain.clear();
    const auto dry = fxtest::renderLeft(plain, 440.0f, 0.7f, 24000);
    REQUIRE_FALSE(fxtest::bitEqual(a, dry));
    // Bypassed: bit-identical to the strip without the effect.
    auto bypassed = scene;
    bypassed.channels[0].delayEffects[0].bypassed = true;
    REQUIRE(fxtest::bitEqual(fxtest::renderLeft(bypassed, 440.0f, 0.7f, 24000), dry));
}

TEST_CASE("delay process does not allocate") {
    pluginrack::DelayProcessor p;
    p.prepare(48000.0);
    auto effect = wetDelay();
    effect.pingPong = true;
    effect.highCutHz = 5000.0f;
    p.setEffect(effect);
    auto l = fxtest::noise(4096, 0.5f);
    auto r = l;
    AllocCounter::reset();
    p.process(l.data(), r.data(), 4096);
    effect.timeMs = 300.0f;
    p.setEffect(effect);
    p.process(l.data(), r.data(), 4096);
    REQUIRE(AllocCounter::allocations() == 0);
}
