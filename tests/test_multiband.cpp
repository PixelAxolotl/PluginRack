#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "pluginrack/MultibandEffect.h"
#include "pluginrack/SceneCodec.h"
#include "pluginrack/TraceData.h"

using pluginrack::MultibandEffect;
using pluginrack::MultibandProcessor;

namespace {

// Steady-state RMS(out)/RMS(in) from `begin` onward.
double rmsGain(const std::vector<float>& in, const std::vector<float>& out, std::size_t begin) {
    double sumIn = 0.0;
    double sumOut = 0.0;
    for (std::size_t i = begin; i < in.size(); ++i) {
        sumIn += static_cast<double>(in[i]) * in[i];
        sumOut += static_cast<double>(out[i]) * out[i];
    }
    return sumIn > 0.0 ? std::sqrt(sumOut / sumIn) : 0.0;
}

std::vector<float> sine(int frames, float freqHz, float amplitude) {
    std::vector<float> out(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        out[static_cast<std::size_t>(i)] = amplitude * std::sin(
            2.0f * 3.14159265f * freqHz * static_cast<float>(i) / 48000.0f);
    }
    return out;
}

// One band's output as the render path produces it: solo leaves exactly that
// band in the mix, so this is the band-pass itself, not a coefficient estimate.
std::vector<float> renderSoloedBand(const MultibandEffect& effect, int soloBand,
                                    const std::vector<float>& input) {
    auto solo = effect;
    for (std::size_t i = 0; i < solo.bands.size(); ++i)
        solo.bands[i].soloed = static_cast<int>(i) == soloBand;
    MultibandProcessor processor;
    processor.prepare(48000.0);
    processor.setEffect(solo);
    auto left = input;
    auto right = input;
    processor.process(left.data(), right.data(), static_cast<int>(left.size()));
    return left;
}

double gainDbOf(const std::vector<float>& in, const std::vector<float>& out, std::size_t begin) {
    const double gain = rmsGain(in, out, begin);
    return gain > 0.0 ? 20.0 * std::log10(gain) : -200.0;
}

} // namespace

TEST_CASE("multiband neutral bands pass audio flat") {
    // range == 0 means every band applies a zero correction, so the output is
    // the input sample for sample (this is the flat-sum guarantee now that the
    // bands are overlapping dynamic-EQ bands, not a crossover tree).
    auto effect = pluginrack::makeDefaultMultibandEffect();
    for (auto& b : effect.bands) b.rangeDb = 0.0f;
    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    constexpr int kFrames = 4800;
    const auto orig = sine(kFrames, 1000.0f, 0.25f);
    auto L = orig;
    auto R = orig;
    p.process(L.data(), R.data(), kFrames);
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(L[static_cast<std::size_t>(i)] == Catch::Approx(orig[static_cast<std::size_t>(i)]).margin(1.0e-6f));
        REQUIRE(R[static_cast<std::size_t>(i)] == Catch::Approx(orig[static_cast<std::size_t>(i)]).margin(1.0e-6f));
    }
}

TEST_CASE("multiband compresses its own band above threshold") {
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].freqHz = 1000.0f;
    effect.bands[0].q = 1.5f;
    effect.bands[0].thresholdDb = -30.0f;
    effect.bands[0].rangeDb = -18.0f;
    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    constexpr int kFrames = 48000;
    const auto orig = sine(kFrames, 1000.0f, 0.8f);
    auto L = orig;
    auto R = orig;
    p.process(L.data(), R.data(), kFrames);
    REQUIRE(gainDbOf(orig, L, 24000) < -6.0);
    REQUIRE(p.gainReductionDb().size() == 1);
    REQUIRE(p.gainReductionDb()[0] > 3.0f);
}

TEST_CASE("multiband compresses every band that is over threshold") {
    // Four bands, each with its own tone above threshold: proves the render
    // path runs the detector and gain for every band, not just band 0.
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(4);
    const float centers[4] = {100.0f, 500.0f, 2000.0f, 8000.0f};
    for (int b = 0; b < 4; ++b) {
        effect.bands[static_cast<std::size_t>(b)].freqHz = centers[b];
        effect.bands[static_cast<std::size_t>(b)].q = 1.2f;
        effect.bands[static_cast<std::size_t>(b)].thresholdDb = -30.0f;
        effect.bands[static_cast<std::size_t>(b)].rangeDb = -18.0f;
    }
    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    constexpr int kFrames = 48000;
    std::vector<float> orig(static_cast<std::size_t>(kFrames), 0.0f);
    for (int b = 0; b < 4; ++b) {
        const auto tone = sine(kFrames, centers[b], 0.3f);
        for (int i = 0; i < kFrames; ++i)
            orig[static_cast<std::size_t>(i)] += tone[static_cast<std::size_t>(i)];
    }
    auto L = orig;
    auto R = orig;
    p.process(L.data(), R.data(), kFrames);
    REQUIRE(p.gainReductionDb().size() == 4);
    for (int b = 0; b < 4; ++b) {
        INFO("band " << b);
        REQUIRE(p.gainReductionDb()[static_cast<std::size_t>(b)] > 2.0f);
    }
}

TEST_CASE("multiband leaves frequencies outside its band alone") {
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].freqHz = 200.0f;
    effect.bands[0].q = 2.0f;
    effect.bands[0].thresholdDb = -40.0f;
    effect.bands[0].rangeDb = -24.0f;
    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    constexpr int kFrames = 48000;
    const auto orig = sine(kFrames, 5000.0f, 0.8f);
    auto L = orig;
    auto R = orig;
    p.process(L.data(), R.data(), kFrames);
    REQUIRE(std::abs(gainDbOf(orig, L, 24000)) < 0.5);
}

TEST_CASE("multiband upward expansion boosts its quiet band") {
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].freqHz = 1000.0f;
    effect.bands[0].thresholdDb = -10.0f;
    effect.bands[0].rangeDb = 12.0f;
    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    constexpr int kFrames = 48000;
    const auto orig = sine(kFrames, 1000.0f, 0.01f);
    auto L = orig;
    auto R = orig;
    p.process(L.data(), R.data(), kFrames);
    REQUIRE(gainDbOf(orig, L, 24000) > 3.0);
}

TEST_CASE("multiband band does nothing until its level passes the threshold") {
    // The band is a pure dynamic EQ now: below the threshold it is flat, above
    // it reduces by up to its Range. Range is the maximum, not a static gain.
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].freqHz = 1000.0f;
    effect.bands[0].q = 1.0f;
    effect.bands[0].rangeDb = -12.0f;
    effect.bands[0].thresholdDb = -24.0f;

    constexpr int kFrames = 48000;
    const auto loud = sine(kFrames, 1000.0f, 0.25f);  // ~-12 dBFS, over
    const auto quiet = sine(kFrames, 1000.0f, 0.01f); // ~-40 dBFS, under

    {
        MultibandProcessor p;
        p.prepare(48000.0);
        p.setEffect(effect);
        auto L = loud;
        auto R = loud;
        p.process(L.data(), R.data(), kFrames);
        INFO("over-threshold band reads " << gainDbOf(loud, L, 24000));
        REQUIRE(gainDbOf(loud, L, 24000) < -6.0);
    }
    {
        MultibandProcessor p;
        p.prepare(48000.0);
        p.setEffect(effect);
        auto L = quiet;
        auto R = quiet;
        p.process(L.data(), R.data(), kFrames);
        INFO("under-threshold band reads " << gainDbOf(quiet, L, 24000));
        REQUIRE(std::abs(gainDbOf(quiet, L, 24000)) < 0.5);
    }
}

TEST_CASE("multiband solo plays the reduction delta") {
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(2);
    effect.bands[0].freqHz = 200.0f; effect.bands[0].q = 2.0f;
    effect.bands[0].thresholdDb = -20.0f; effect.bands[0].rangeDb = -12.0f;
    effect.bands[1].freqHz = 5000.0f; effect.bands[1].q = 2.0f;
    effect.bands[1].thresholdDb = -20.0f; effect.bands[1].rangeDb = -12.0f;

    constexpr int kFrames = 48000;
    // A loud in-band tone is being reduced, so its delta (input - output) is
    // audible rather than silent.
    const auto inBand = sine(kFrames, 200.0f, 0.5f);
    const auto soloed = renderSoloedBand(effect, 0, inBand);
    REQUIRE(gainDbOf(inBand, soloed, 24000) > -6.0);

    // Solo ignores the dry/wet mix: a 0% mix must not silence the audition.
    auto dryEffect = effect;
    dryEffect.mixPercent = 0.0f;
    const auto soloedDry = renderSoloedBand(dryEffect, 0, inBand);
    REQUIRE(gainDbOf(inBand, soloedDry, 24000) > -6.0);

    // An out-of-band tone is not in the soloed band, so its delta is silent.
    const auto outOfBand = sine(kFrames, 5000.0f, 0.5f);
    const auto rejected = renderSoloedBand(effect, 0, outOfBand);
    REQUIRE(gainDbOf(outOfBand, rejected, 24000) < -12.0);
}

TEST_CASE("multiband effect settings serialize") {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    auto effect = pluginrack::makeDefaultMultibandEffect(3);
    effect.bands[0].freqHz = 300.0f;
    effect.bands[0].q = 1.25f;
    effect.bands[0].rangeDb = -12.0f;
    effect.bands[0].holdMs = 120.0f;
    effect.inputGainDb = 3.0f;
    effect.outputGainDb = -2.0f;
    effect.mixPercent = 80.0f;
    effect.lookaheadMs = 2.5f;
    channel.multibandEffects = {effect};
    channel.chain = {{pluginrack::ChainItemType::Multiband, 3}};
    scene.channels.push_back(channel);
    scene.outputs.push_back({1, "Out"});
    const auto json = pluginrack::toJson(scene);
    REQUIRE(json.find("Multiband") != std::string::npos);
    REQUIRE(json.find("rangeDb") != std::string::npos);
    REQUIRE(json.find("freqHz") != std::string::npos);
    const auto loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    const auto& round = loaded.scene->channels.front().multibandEffects.front();
    REQUIRE(round.id == 3);
    REQUIRE(round.bands.front().freqHz == Catch::Approx(300.0f));
    REQUIRE(round.bands.front().q == Catch::Approx(1.25f));
    REQUIRE(round.bands.front().rangeDb == Catch::Approx(-12.0f));
    REQUIRE(round.bands.front().holdMs == Catch::Approx(120.0f));
    REQUIRE(round.inputGainDb == Catch::Approx(3.0f));
    REQUIRE(round.outputGainDb == Catch::Approx(-2.0f));
    REQUIRE(round.mixPercent == Catch::Approx(80.0f));
    REQUIRE(round.lookaheadMs == Catch::Approx(2.5f));
}

TEST_CASE("changing a band parameter keeps its running reduction") {
    // Editing a knob must not zero the processor state, or every tick clicks
    // the audio and the reduction meter blinks back to zero.
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].freqHz = 1000.0f;
    effect.bands[0].q = 1.0f;
    effect.bands[0].rangeDb = -12.0f;
    effect.bands[0].thresholdDb = -24.0f;

    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    const auto loud = sine(48000, 1000.0f, 0.25f);
    auto L = loud;
    auto R = loud;
    p.process(L.data(), R.data(), 48000);
    REQUIRE(p.gainReductionDb().front() > 3.0f);

    auto changed = effect;
    changed.bands[0].thresholdDb = -20.0f; // parameter-only edit
    p.setEffect(changed);
    INFO("reduction after the edit reads " << p.gainReductionDb().front());
    REQUIRE(p.gainReductionDb().front() > 3.0f);
}

TEST_CASE("multiband hold keeps the reduction after the signal drops") {
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].freqHz = 1000.0f;
    effect.bands[0].q = 1.0f;
    effect.bands[0].rangeDb = -12.0f;
    effect.bands[0].thresholdDb = -24.0f;
    effect.bands[0].attackMs = 1.0f;
    effect.bands[0].releaseMs = 10.0f;
    effect.bands[0].holdMs = 200.0f;

    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    auto loud = sine(4800, 1000.0f, 0.25f); // 100 ms over threshold
    p.process(loud.data(), loud.data(), 4800);

    std::vector<float> silence(960, 0.0f); // 20 ms of silence
    p.process(silence.data(), silence.data(), 960);

    INFO("held reduction reads " << p.gainReductionDb().front() << " dB");
    REQUIRE(p.gainReductionDb().front() > 6.0f);
}

TEST_CASE("multiband auto makeup restores the compressed level") {
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].freqHz = 1000.0f;
    effect.bands[0].q = 1.0f;
    effect.bands[0].rangeDb = -12.0f;
    effect.bands[0].thresholdDb = -24.0f;

    const auto tone = sine(48000, 1000.0f, 0.25f);

    effect.autoMakeup = false;
    MultibandProcessor plain;
    plain.prepare(48000.0);
    plain.setEffect(effect);
    auto l1 = tone;
    auto r1 = tone;
    plain.process(l1.data(), r1.data(), 48000);
    const float reduced = static_cast<float>(gainDbOf(tone, l1, 24000));

    effect.autoMakeup = true;
    MultibandProcessor makeup;
    makeup.prepare(48000.0);
    makeup.setEffect(effect);
    auto l2 = tone;
    auto r2 = tone;
    makeup.process(l2.data(), r2.data(), 48000);
    const float restored = static_cast<float>(gainDbOf(tone, l2, 24000));

    INFO("plain " << reduced << " dB, auto-makeup " << restored
                  << " dB, makeup " << makeup.autoMakeupDb() << " dB");
    REQUIRE(reduced < -6.0f);
    REQUIRE(restored > reduced + 6.0f);
    REQUIRE(makeup.autoMakeupDb() > 6.0f);
}

TEST_CASE("multiband grows for more bands after prepare") {
    // prepare() runs before setEffect(); an effect set afterwards with more
    // bands must still process without overrunning the per-band state.
    MultibandProcessor p;
    p.prepare(48000.0, 256);
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(8);
    for (std::size_t i = 0; i < effect.bands.size(); ++i) {
        effect.bands[i].freqHz = 100.0f * static_cast<float>(i + 1);
        effect.bands[i].rangeDb = 0.0f;
    }
    p.setEffect(effect);

    std::vector<float> L(256, 0.25f), R(256, 0.25f);
    p.process(L.data(), R.data(), 256);
    REQUIRE(std::isfinite(L.back()));
    REQUIRE(std::isfinite(R.back()));
    REQUIRE(p.gainReductionDb().size() == 8);
}

TEST_CASE("multiband recovers from a non-finite sample") {
    // One NaN/Inf sample used to poison the band states and every envelope:
    // the whole processor output stayed NaN for the session.
    auto effect = pluginrack::makeDefaultMultibandEffect();
    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    std::vector<float> L(256, 0.0f), R(256, 0.0f);
    L[0] = std::numeric_limits<float>::quiet_NaN();
    R[7] = std::numeric_limits<float>::infinity();
    p.process(L.data(), R.data(), 256);
    for (int i = 0; i < 256; ++i) {
        REQUIRE(std::isfinite(L[static_cast<std::size_t>(i)]));
        REQUIRE(std::isfinite(R[static_cast<std::size_t>(i)]));
    }

    constexpr int kFrames = 4800;
    const auto orig = sine(kFrames, 1000.0f, 0.25f);
    auto S = orig;
    auto SR = orig;
    p.process(S.data(), SR.data(), kFrames);
    for (int i = 0; i < kFrames; ++i) {
        REQUIRE(std::isfinite(S[static_cast<std::size_t>(i)]));
        REQUIRE(std::isfinite(SR[static_cast<std::size_t>(i)]));
    }
    REQUIRE(rmsGain(orig, S, static_cast<std::size_t>(kFrames) / 2) > 0.01);
}

TEST_CASE("multiband lookahead delays a neutral band by its latency") {
    // With one band and neutral dynamics the processor is a pure delay line, so
    // an impulse emerges exactly `lookaheadMs` later.
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].rangeDb = 0.0f;
    effect.bands[0].thresholdDb = 0.0f;
    effect.lookaheadMs = 1.0f;

    REQUIRE(pluginrack::multibandLatencySamples(effect, 48000.0) == 48);
    auto bypassed = effect;
    bypassed.bypassed = true;
    REQUIRE(pluginrack::multibandLatencySamples(bypassed, 48000.0) == 0);

    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    std::vector<float> L(4800, 0.0f), R(4800, 0.0f);
    L[10] = 0.5f;
    R[10] = 0.5f;
    p.process(L.data(), R.data(), static_cast<int>(L.size()));
    REQUIRE(L[10] == Catch::Approx(0.0f).margin(1.0e-6f));
    REQUIRE(L[10 + 48] == Catch::Approx(0.5f).margin(1.0e-4f));
    REQUIRE(R[10 + 48] == Catch::Approx(0.5f).margin(1.0e-4f));
}

TEST_CASE("multiband expansion attacks on the way up") {
    // Expansion should move at the attack time when the level drops below the
    // threshold, not crawl at the release time.
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].freqHz = 1000.0f;
    effect.bands[0].q = 1.0f;
    effect.bands[0].thresholdDb = -10.0f;
    effect.bands[0].rangeDb = 12.0f;
    effect.bands[0].attackMs = 1.0f;
    effect.bands[0].releaseMs = 1000.0f;

    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    constexpr int kFrames = 4800;                    // 100 ms
    const auto orig = sine(kFrames, 1000.0f, 0.05f); // ~-26 dBFS, under
    auto L = orig;
    auto R = orig;
    p.process(L.data(), R.data(), kFrames);
    const double gain = gainDbOf(orig, L, 2400);     // last 50 ms
    INFO("expansion gain after 50 ms reads " << gain << " dB");
    REQUIRE(gain > 8.0);
}

TEST_CASE("multiband lookahead keeps dry and wet phase-aligned") {
    // A 50/50 dry/wet blend must not comb-filter when lookahead is on: both
    // paths carry the same delay. A neutral band makes the wet path a pure
    // copy, so a 500 Hz tone (1 ms = half a period) would cancel if the dry
    // path were undelayed.
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(1);
    effect.bands[0].rangeDb = 0.0f;
    effect.lookaheadMs = 1.0f;
    effect.mixPercent = 50.0f;

    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    constexpr int kFrames = 9600;                    // 200 ms
    const auto orig = sine(kFrames, 500.0f, 0.1f);
    auto L = orig;
    auto R = orig;
    p.process(L.data(), R.data(), kFrames);
    const double gain = gainDbOf(orig, L, 4800);     // last 100 ms
    INFO("dry/wet gain with lookahead reads " << gain << " dB");
    REQUIRE(std::abs(gain) < 1.0);
}

TEST_CASE("multiband bypassed solo does not engage solo mode") {
    // A bypassed band that is still marked soloed must not mute the rest:
    // soloing something that is off should be a no-op.
    auto effect = pluginrack::makeDefaultMultibandEffect();
    effect.bands.resize(2);
    effect.bands[0].freqHz = 200.0f;
    effect.bands[0].q = 1.0f;
    effect.bands[0].soloed = true;
    effect.bands[0].bypassed = true;
    effect.bands[1].freqHz = 5000.0f;
    effect.bands[1].q = 1.0f;

    MultibandProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    constexpr int kFrames = 9600;
    const auto orig = sine(kFrames, 5000.0f, 0.1f);
    auto L = orig;
    auto R = orig;
    p.process(L.data(), R.data(), kFrames);
    REQUIRE(std::abs(gainDbOf(orig, L, 4800)) < 1.0);
}

TEST_CASE("multiband leaving bypass does not replay the look-ahead line") {
    auto effect = pluginrack::makeDefaultMultibandEffect(1);
    effect.bypassed = false;
    effect.lookaheadMs = 10.0f;
    pluginrack::MultibandProcessor p;
    p.prepare(48000.0, 4800);
    p.setEffect(effect);
    std::vector<float> L(4800, 0.5f), R(4800, 0.5f);
    p.process(L.data(), R.data(), 4800);
    effect.bypassed = true;
    p.setEffect(effect);
    std::fill(L.begin(), L.end(), 0.0f);
    std::fill(R.begin(), R.end(), 0.0f);
    p.process(L.data(), R.data(), 4800);
    effect.bypassed = false;
    p.setEffect(effect);
    p.process(L.data(), R.data(), 4800);
    for (const float v : L) REQUIRE(v == 0.0f);
}

TEST_CASE("multiband solo fades in over a few ms at any block size") {
    auto effect = pluginrack::makeDefaultMultibandEffect(1);
    effect.bands[0].freqHz = 200.0f;
    effect.bands[0].rangeDb = -12.0f;
    effect.bands[0].thresholdDb = -30.0f;
    auto solo = effect;
    solo.bands[0].soloed = true;
    for (const int block : {1, 16, 128, 1000}) {
        CAPTURE(block);
        // One is switched to solo after a while, the others are as before and
        // soloed from the start.
        pluginrack::MultibandProcessor switched, mixed, soloed;
        for (auto* p : {&switched, &mixed, &soloed}) p->prepare(48000.0, 1000);
        switched.setEffect(effect);
        mixed.setEffect(effect);
        soloed.setEffect(solo);
        std::vector<float> a(19200);
        for (std::size_t i = 0; i < a.size(); ++i)
            a[i] = 0.25f * static_cast<float>(std::sin(2.0 * pluginrack::dsp::kPi * 200.0 * i / 48000.0));
        auto b = a, c = a, aR = a, bR = a, cR = a;
        constexpr int kAt = 9660; // a crest
        const auto play = [block](pluginrack::MultibandProcessor& p, std::vector<float>& l, std::vector<float>& r,
                                  int from, int to) {
            for (int at = from; at < to; at += block)
                p.process(l.data() + at, r.data() + at, std::min(block, to - at));
        };
        play(switched, a, aR, 0, kAt);
        switched.setEffect(solo);
        play(switched, a, aR, kAt, 19200);
        play(mixed, b, bR, 0, 19200);
        play(soloed, c, cR, 0, 19200);
        REQUIRE(std::fabs(b[kAt] - c[kAt]) > 0.02f); // or the switch changes nothing
        REQUIRE(std::fabs(a[kAt] - b[kAt]) < 0.05f * std::fabs(b[kAt] - c[kAt]));
        for (int i = kAt + 480; i < 19200; ++i) REQUIRE(a[static_cast<std::size_t>(i)] == c[static_cast<std::size_t>(i)]);
    }
}
