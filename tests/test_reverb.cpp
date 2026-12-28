#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "pluginrack/ReverbEffect.h"
#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneDiff.h"
#include "pluginrack/SceneValidator.h"
#include "support/AllocCounter.h"
#include "support/FxTestHelpers.h"

namespace {

pluginrack::ReverbEffect wetReverb() {
    auto effect = pluginrack::makeDefaultReverbEffect(1);
    effect.mix = 1.0f;
    effect.preDelayMs = 0.0f;
    return effect;
}

void runBlocks(pluginrack::ReverbProcessor& p, std::vector<float>& l, std::vector<float>& r, int block) {
    const int total = static_cast<int>(l.size());
    for (int pos = 0; pos < total; pos += block) {
        p.process(l.data() + pos, r.data() + pos, std::min(block, total - pos));
    }
}

double energy(const std::vector<float>& x, int from, int to) {
    double sum = 0.0;
    for (int i = from; i < to; ++i) sum += static_cast<double>(x[static_cast<std::size_t>(i)]) * x[static_cast<std::size_t>(i)];
    return sum;
}

std::vector<float> impulseResponse(const pluginrack::ReverbEffect& effect, int frames,
                                   std::vector<float>* rightOut = nullptr) {
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    std::vector<float> l(static_cast<std::size_t>(frames), 0.0f), r(static_cast<std::size_t>(frames), 0.0f);
    l[0] = 1.0f;
    r[0] = 1.0f;
    runBlocks(p, l, r, 256);
    if (rightOut != nullptr) *rightOut = r;
    return l;
}

} // namespace

TEST_CASE("reverb impulse response has a decaying tail after the first reflection") {
    const auto ir = impulseResponse(wetReverb(), 96000);
    REQUIRE(fxtest::allFinite(ir));
    // Nothing leaves before the first early reflection (3.1 ms).
    for (int i = 0; i < 140; ++i) REQUIRE(ir[static_cast<std::size_t>(i)] == 0.0f);
    const double early = energy(ir, 140, 12000);
    const double mid = energy(ir, 24000, 36000);
    const double late = energy(ir, 84000, 96000);
    REQUIRE(early > 0.0);
    REQUIRE(mid > 0.0);
    REQUIRE(mid < early);
    REQUIRE(late < mid);
}

TEST_CASE("reverb size lengthens the tail") {
    auto small = wetReverb();
    small.size = 0.1f;
    auto large = wetReverb();
    large.size = 0.95f;
    const auto a = impulseResponse(small, 96000);
    const auto b = impulseResponse(large, 96000);
    REQUIRE(energy(b, 48000, 96000) > energy(a, 48000, 96000) * 10.0);
}

TEST_CASE("reverb damping darkens the tail") {
    auto bright = wetReverb();
    bright.damping = 0.0f;
    auto dark = wetReverb();
    dark.damping = 1.0f;
    auto highEnergy = [](const std::vector<float>& x) {
        // Energy of the first difference approximates the high-frequency content.
        double sum = 0.0;
        for (std::size_t i = 24001; i < 72000; ++i) {
            const double d = static_cast<double>(x[i]) - x[i - 1];
            sum += d * d;
        }
        return sum;
    };
    auto total = [](const std::vector<float>& x) { return energy(x, 24000, 72000); };
    const auto a = impulseResponse(bright, 72000);
    const auto b = impulseResponse(dark, 72000);
    // Ratio of HF to total energy drops with damping.
    REQUIRE(highEnergy(b) / total(b) < highEnergy(a) / total(a));
}

TEST_CASE("reverb pre-delay holds the wet signal back") {
    auto effect = wetReverb();
    effect.preDelayMs = 50.0f; // 2400 samples at 48 kHz
    const auto ir = impulseResponse(effect, 12000);
    for (int i = 0; i < 2400; ++i) REQUIRE(ir[static_cast<std::size_t>(i)] == 0.0f);
    REQUIRE(energy(ir, 2400, 12000) > 0.0);
}

TEST_CASE("reverb width zero collapses the wet signal to mono") {
    auto effect = wetReverb();
    effect.width = 0.0f;
    std::vector<float> r;
    const auto l = impulseResponse(effect, 24000, &r);
    for (std::size_t i = 0; i < l.size(); ++i) REQUIRE(l[i] == Catch::Approx(r[i]).margin(1e-7));
    auto wide = wetReverb();
    std::vector<float> rw;
    const auto lw = impulseResponse(wide, 24000, &rw);
    REQUIRE_FALSE(fxtest::bitEqual(lw, rw));
}

TEST_CASE("reverb dry/wet mix zero is the dry signal") {
    auto effect = wetReverb();
    effect.mix = 0.0f;
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    const auto in = fxtest::noise(8000, 0.5f);
    auto l = in;
    auto r = in;
    runBlocks(p, l, r, 300);
    REQUIRE(fxtest::bitEqual(l, in));
}

TEST_CASE("reverb bypass is bit-exact") {
    auto effect = wetReverb();
    effect.bypassed = true;
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    const auto inL = fxtest::noise(6000, 0.8f);
    const auto inR = fxtest::noise(6000, 0.8f, 5u);
    auto l = inL;
    auto r = inR;
    runBlocks(p, l, r, 333);
    REQUIRE(fxtest::bitEqual(l, inL));
    REQUIRE(fxtest::bitEqual(r, inR));
    REQUIRE(pluginrack::reverbLatencySamples(effect, 48000.0) == 0);
}

TEST_CASE("reverb has no spikes where its buffers wrap") {
    // A read position within rounding distance of the end of the pre-delay
    // buffer was weighted with the length of the buffer: a burst far above full
    // scale every 0.27 s, at the default pre-delay among others.
    for (const double rate : {44100.0, 48000.0, 96000.0}) {
        for (const float preDelayMs : {0.0f, 1.0f, 5.0f, 10.0f, 20.0f, 37.3f, 100.0f, 200.0f}) {
            auto effect = wetReverb();
            effect.preDelayMs = preDelayMs;
            pluginrack::ReverbProcessor p;
            p.prepare(rate);
            p.setEffect(effect);
            const int frames = static_cast<int>(rate * 0.8);
            std::vector<float> l(static_cast<std::size_t>(frames));
            for (int i = 0; i < frames; ++i)
                l[static_cast<std::size_t>(i)] = static_cast<float>(0.25 * std::sin(6.283185307 * 5000.0 * i / rate));
            auto r = l;
            runBlocks(p, l, r, 480);
            float peak = 0.0f;
            for (const float v : l) peak = std::max(peak, std::fabs(v));
            for (const float v : r) peak = std::max(peak, std::fabs(v));
            INFO("rate " << rate << ", pre-delay " << preDelayMs);
            REQUIRE(peak > 0.02f);
            REQUIRE(peak < 1.5f);
        }
    }
}

TEST_CASE("reverb settings glide without a jump and arrive") {
    auto effect = wetReverb();
    effect.preDelayMs = 10.0f;
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    std::vector<float> l(48000), r;
    const auto feedTone = [&] {
        for (int i = 0; i < 48000; ++i)
            l[static_cast<std::size_t>(i)] = static_cast<float>(0.25 * std::sin(6.283185307 * 300.0 * i / 48000.0));
        r = l;
        runBlocks(p, l, r, 128);
        float step = 0.0f;
        for (std::size_t i = 1; i < l.size(); ++i) step = std::max(step, std::fabs(l[i] - l[i - 1]));
        return step;
    };
    feedTone();
    const float steady = feedTone();
    effect.size = 1.0f;
    effect.damping = 0.1f;
    effect.width = 0.3f;
    effect.preDelayMs = 60.0f;
    p.setEffect(effect);
    // The pre-delay slides like tape, so the tone may rise in pitch and level.
    REQUIRE(feedTone() < steady * 8.0f);
    for (int second = 0; second < 8; ++second) feedTone();

    // After the glide it sounds like a reverb that had these settings all along.
    pluginrack::ReverbProcessor fresh;
    fresh.prepare(48000.0);
    fresh.setEffect(effect);
    const auto levelOf = [&](pluginrack::ReverbProcessor& reverb) {
        std::vector<float> a = fxtest::noise(96000, 0.25f, 5u);
        std::vector<float> b = fxtest::noise(96000, 0.25f, 6u);
        reverb.reset();
        runBlocks(reverb, a, b, 128);
        return energy(a, 48000, 96000);
    };
    REQUIRE(levelOf(p) == Catch::Approx(levelOf(fresh)).epsilon(1.0e-6));
}

TEST_CASE("reverb works at any sample rate") {
    // The runs it works in must stay shorter than its shortest delay.
    for (const double rate : {1000.0, 8000.0, 11025.0, 22050.0, 192000.0}) {
        pluginrack::ReverbProcessor p;
        p.prepare(rate);
        p.setEffect(wetReverb());
        auto l = fxtest::noise(20000, 0.5f, 3u);
        auto r = fxtest::noise(20000, 0.5f, 4u);
        auto l1 = l;
        auto r1 = r;
        runBlocks(p, l, r, 480);
        p.reset();
        runBlocks(p, l1, r1, 1);
        INFO("rate " << rate);
        REQUIRE(fxtest::allFinite(l));
        REQUIRE(energy(l, 10000, 20000) > 1.0);
        REQUIRE(energy(l, 0, 20000) < 20000.0);
        REQUIRE(fxtest::bitEqual(l, l1));
        REQUIRE(fxtest::bitEqual(r, r1));
    }
}

TEST_CASE("reverb output is independent of block size") {
    auto effect = wetReverb();
    effect.mix = 0.4f;
    effect.preDelayMs = 20.0f;
    const auto inL = fxtest::noise(40000, 0.5f, 3u);
    const auto inR = fxtest::noise(40000, 0.5f, 4u);
    auto render = [&](int block) {
        pluginrack::ReverbProcessor p;
        p.prepare(48000.0);
        p.setEffect(effect);
        auto l = inL;
        auto r = inR;
        runBlocks(p, l, r, block);
        l.insert(l.end(), r.begin(), r.end());
        return l;
    };
    const auto a = render(1);
    REQUIRE(fxtest::bitEqual(a, render(128)));
    REQUIRE(fxtest::bitEqual(a, render(999)));
}

TEST_CASE("reverb stays bounded on loud sustained input and decays without denormals") {
    auto effect = wetReverb();
    effect.size = 1.0f;
    effect.damping = 0.0f;
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    auto l = fxtest::noise(96000, 1.0f, 8u);
    auto r = fxtest::noise(96000, 1.0f, 9u);
    runBlocks(p, l, r, 512);
    float peak = 0.0f;
    for (const float v : l) peak = std::max(peak, std::fabs(v));
    REQUIRE(fxtest::allFinite(l));
    REQUIRE(peak < 20.0f);
    bool sawDenormal = false;
    std::vector<float> sl(48000, 0.0f), sr(48000, 0.0f);
    for (int sec = 0; sec < 120; ++sec) {
        std::fill(sl.begin(), sl.end(), 0.0f);
        std::fill(sr.begin(), sr.end(), 0.0f);
        runBlocks(p, sl, sr, 512);
        sawDenormal = sawDenormal || fxtest::anyDenormal(sl) || fxtest::anyDenormal(sr);
    }
    REQUIRE_FALSE(sawDenormal);
    REQUIRE(fxtest::allFinite(sl));
    REQUIRE(*std::max_element(sl.begin(), sl.end()) == 0.0f);
}

TEST_CASE("reverb recovers from non-finite input") {
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(wetReverb());
    std::vector<float> l(1000, 0.0f), r(1000, 0.0f);
    l[5] = std::numeric_limits<float>::quiet_NaN();
    r[9] = -std::numeric_limits<float>::infinity();
    runBlocks(p, l, r, 100);
    std::vector<float> l2(30000, 0.0f), r2(30000, 0.0f);
    runBlocks(p, l2, r2, 100);
    REQUIRE(fxtest::allFinite(l));
    REQUIRE(fxtest::allFinite(l2));
    REQUIRE(fxtest::allFinite(r2));
}

TEST_CASE("reverb scene round trip and old scenes default") {
    auto scene = fxtest::oneChannelScene();
    auto effect = pluginrack::makeDefaultReverbEffect(2);
    effect.size = 0.8f;
    effect.damping = 0.2f;
    effect.preDelayMs = 40.0f;
    effect.width = 0.6f;
    effect.mix = 0.5f;
    scene.channels[0].reverbEffects = {effect};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Reverb, 2}};
    const auto loaded = pluginrack::fromJson(pluginrack::toJson(scene));
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->channels[0].reverbEffects == scene.channels[0].reverbEffects);
    REQUIRE(loaded.scene->channels[0].chain == scene.channels[0].chain);

    const std::string json = R"({"schemaVersion": 14, "name": "old", "sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1, "name": "mic",)"
                             R"("reverbEffects": [{"id": 2}],)"
                             R"("chain": [{"type": "Reverb", "id": 2}]}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [{"channelId": 1, "outputId": 1}]})";
    const auto old = pluginrack::fromJson(json);
    REQUIRE(old.errors.empty());
    REQUIRE(old.scene.has_value());
    REQUIRE(old.scene->channels[0].reverbEffects.size() == 1);
    REQUIRE(old.scene->channels[0].reverbEffects[0] == pluginrack::makeDefaultReverbEffect(2));
    REQUIRE(old.scene->schemaVersion == 14);
}

TEST_CASE("reverb validator rejects out-of-range parameters") {
    auto scene = fxtest::oneChannelScene();
    scene.channels[0].reverbEffects = {pluginrack::makeDefaultReverbEffect(1)};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Reverb, 1}};
    REQUIRE(pluginrack::validate(scene).empty());
    auto bad = scene;
    bad.channels[0].reverbEffects[0].size = 1.5f;
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
    bad = scene;
    bad.channels[0].reverbEffects[0].preDelayMs = 500.0f;
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
    bad = scene;
    bad.channels[0].reverbEffects[0].mix = std::numeric_limits<float>::infinity();
    REQUIRE_FALSE(pluginrack::validate(bad).empty());
}

TEST_CASE("reverb scene diff: parameter change is a value change, chain change is structural") {
    auto live = fxtest::oneChannelScene();
    live.channels[0].reverbEffects = {pluginrack::makeDefaultReverbEffect(1)};
    live.channels[0].chain = {{pluginrack::ChainItemType::Reverb, 1}};
    auto target = live;
    target.channels[0].reverbEffects[0].size = 0.9f;
    auto diff = pluginrack::diffSceneMix(live, target);
    REQUIRE_FALSE(diff.structural);
    REQUIRE(diff.valuesChanged);
    target = live;
    target.channels[0].chain.clear();
    REQUIRE(pluginrack::diffSceneMix(live, target).structural);
}

TEST_CASE("reverb offline render matches across block sizes and bypass equals no effect") {
    auto scene = fxtest::oneChannelScene(256);
    auto effect = pluginrack::makeDefaultReverbEffect(1);
    effect.mix = 0.5f;
    scene.channels[0].reverbEffects = {effect};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Reverb, 1}};
    const auto a = fxtest::renderLeft(scene, 440.0f, 0.7f, 24000);
    auto smaller = scene;
    smaller.bufferFrames = 97;
    REQUIRE(fxtest::bitEqual(a, fxtest::renderLeft(smaller, 440.0f, 0.7f, 24000)));
    auto plain = scene;
    plain.channels[0].reverbEffects.clear();
    plain.channels[0].chain.clear();
    const auto dry = fxtest::renderLeft(plain, 440.0f, 0.7f, 24000);
    REQUIRE_FALSE(fxtest::bitEqual(a, dry));
    auto bypassed = scene;
    bypassed.channels[0].reverbEffects[0].bypassed = true;
    REQUIRE(fxtest::bitEqual(fxtest::renderLeft(bypassed, 440.0f, 0.7f, 24000), dry));
}

TEST_CASE("reverb process does not allocate") {
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(wetReverb());
    auto l = fxtest::noise(4096, 0.5f);
    auto r = l;
    AllocCounter::reset();
    p.process(l.data(), r.data(), 4096);
    auto effect = wetReverb();
    effect.size = 0.9f;
    effect.preDelayMs = 80.0f;
    p.setEffect(effect);
    p.process(l.data(), r.data(), 4096);
    REQUIRE(AllocCounter::allocations() == 0);
}

TEST_CASE("reverb tail is dense and smooth, not grainy") {
    // A sparse comb reverb gives a tail with high envelope-normalised kurtosis
    // (clicks and grains, "sand shaker"); a dense tail is near Gaussian (3).
    const auto ir = impulseResponse(wetReverb(), 48000 * 2);
    const int from = 7200;
    const int to = 31200;
    const int win = 2400;
    double m2 = 0.0;
    double m4 = 0.0;
    int count = 0;
    for (int start = from; start + win <= to; start += win) {
        const double e = energy(ir, start, start + win) / win;
        REQUIRE(e > 0.0);
        for (int i = start; i < start + win; ++i) {
            const double n = static_cast<double>(ir[static_cast<std::size_t>(i)]) / std::sqrt(e);
            m2 += n * n;
            m4 += n * n * n * n;
            ++count;
        }
    }
    const double kurtosis = (m4 / count) / ((m2 / count) * (m2 / count));
    REQUIRE(kurtosis < 3.8);
}

TEST_CASE("reverb wet level on noise stays near the dry level") {
    auto effect = wetReverb();
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    std::vector<float> l(48000 * 3), r;
    unsigned s = 12345u;
    for (auto& v : l) {
        s = s * 1664525u + 1013904223u;
        v = (static_cast<float>(s >> 8) / 8388608.0f - 1.0f) * 0.25f;
    }
    r = l;
    const auto dry = l;
    runBlocks(p, l, r, 512);
    const double ratio = std::sqrt(energy(l, 48000, 144000) / energy(dry, 48000, 144000));
    REQUIRE(ratio > 0.5);
    REQUIRE(ratio < 1.5);
}

TEST_CASE("reverb at zero pre-delay builds echo density quickly (no gap then burst)") {
    // Normalised echo density (share of samples beyond one standard
    // deviation, 1.0 for Gaussian noise). A reverb that is silent for 30 ms
    // and then dumps a dense burst sounds like falling metal sheets.
    auto effect = wetReverb();
    effect.preDelayMs = 0.0f;
    const auto ir = impulseResponse(effect, 48000);
    const auto density = [&](int from, int to) {
        double e = 0.0;
        for (int i = from; i < to; ++i) e += static_cast<double>(ir[static_cast<std::size_t>(i)]) * ir[static_cast<std::size_t>(i)];
        const double sd = std::sqrt(e / (to - from));
        int beyond = 0;
        for (int i = from; i < to; ++i) {
            if (std::fabs(ir[static_cast<std::size_t>(i)]) > sd) ++beyond;
        }
        return (static_cast<double>(beyond) / (to - from)) / 0.3173;
    };
    REQUIRE(density(960, 1920) > 0.45);   // 20..40 ms
    REQUIRE(density(1920, 2880) > 0.75);  // 40..60 ms
    REQUIRE(density(2880, 4800) > 0.85);  // 60..100 ms
}

TEST_CASE("reverb high frequencies do not vanish much faster than the body (no hiss burst)") {
    // A second difference emphasises highs. If the high band falls away far
    // faster than the whole signal the tail turns into a short "pfft" of
    // noise (the turbo wastegate sound) instead of a natural wash.
    auto effect = wetReverb();
    effect.preDelayMs = 0.0f;
    const auto ir = impulseResponse(effect, 48000);
    std::vector<float> hf(ir.size(), 0.0f);
    for (std::size_t i = 2; i < ir.size(); ++i) hf[i] = ir[i] - 2.0f * ir[i - 1] + ir[i - 2];
    const double hfDecay = energy(hf, 9600, 14400) / energy(hf, 0, 4800);
    const double allDecay = energy(ir, 9600, 14400) / energy(ir, 0, 4800);
    const double relativeDb = 10.0 * std::log10(hfDecay / allDecay);
    REQUIRE(relativeDb > -14.0);
}

namespace {

// Response of the reverb (zero pre-delay, mix 1) to a 5 ms noise burst
// starting at sample 0 of the returned vector.
std::vector<float> burstResponse(int frames) {
    pluginrack::ReverbProcessor p;
    p.prepare(48000.0);
    p.setEffect(wetReverb());
    std::vector<float> l(static_cast<std::size_t>(frames), 0.0f), r;
    unsigned s = 777u;
    for (int i = 0; i < 240; ++i) {
        s = s * 1664525u + 1013904223u;
        l[static_cast<std::size_t>(i)] = (static_cast<float>(s >> 8) / 8388608.0f - 1.0f) * 0.5f;
    }
    r = l;
    runBlocks(p, l, r, 256);
    return l;
}

// Energy of the second difference over the energy of the signal itself: a
// brightness measure (about 2 for white noise, far lower when dark).
double brightness(const std::vector<float>& x, int from, int to) {
    double hf = 0.0;
    for (int i = from; i < to; ++i) {
        const double d = static_cast<double>(x[static_cast<std::size_t>(i)])
                         - 2.0 * x[static_cast<std::size_t>(i) - 1] + x[static_cast<std::size_t>(i) - 2];
        hf += d * d;
    }
    return hf / energy(x, from, to);
}

} // namespace

TEST_CASE("reverb transient: the wash is not brighter after the onset than at it (no hiss burst)") {
    // The v4 reverb answered a transient with a broadband burst that peaked
    // at 25..100 ms and was 2.5x brighter there than at the onset or in the
    // later tail ("pressure valve"). Walls and air absorb highs, so a natural
    // wash only gets darker.
    const auto y = burstResponse(48000);
    REQUIRE(fxtest::allFinite(y));
    const double onset = brightness(y, 2, 1200);       // 0..25 ms
    const double body = brightness(y, 1200, 4800);     // 25..100 ms
    const double late = brightness(y, 4800, 9600);     // 100..200 ms
    REQUIRE(body < onset);
    REQUIRE(late < body);
    REQUIRE(body < 1.0);
}

TEST_CASE("reverb transient: wet energy does not swell after the onset") {
    // Per-sample energy of 25..100 ms against 0..25 ms. A dense burst arriving
    // after a thinner first 25 ms read as noise "opening up" (+3.7 dB in v4).
    const auto y = burstResponse(48000);
    const double onset = energy(y, 0, 1200) / 1200.0;
    const double body = energy(y, 1200, 4800) / 3600.0;
    REQUIRE(10.0 * std::log10(body / onset) < 1.5);
    // And the 5 ms energy envelope has no big steps up between neighbours.
    double previous = energy(y, 240, 480);
    for (int start = 480; start + 240 <= 4800; start += 240) {
        const double now = energy(y, start, start + 240);
        REQUIRE(10.0 * std::log10(now / previous) < 6.0);
        previous = now;
    }
}

TEST_CASE("reverb impulse response gets darker with time from the first reflections on") {
    const auto ir = impulseResponse(wetReverb(), 48000);
    const double onset = brightness(ir, 2, 1200);
    const double body = brightness(ir, 1200, 4800);
    const double late = brightness(ir, 4800, 9600);
    REQUIRE(body < onset);
    REQUIRE(late < body);
}
