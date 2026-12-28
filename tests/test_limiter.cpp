#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "pluginrack/DspMath.h"
#include "pluginrack/LimiterEffect.h"
#include "pluginrack/SceneCodec.h"

TEST_CASE("limiter clamps above ceiling") {
    auto effect = pluginrack::makeDefaultLimiterEffect();
    effect.ceilingDb = -1.0f;
    effect.inputGainDb = 12.0f;
    effect.lookaheadMs = 2.0f;
    pluginrack::LimiterProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    std::vector<float> L(48000, 0.9f), R(48000, 0.9f);
    p.process(L.data(), R.data(), (int)L.size());
    float peak = 0.0f;
    for (int i = 10000; i < 20000; ++i) peak = std::max(peak, std::fabs(L[(std::size_t)i]));
    const float ceiling = std::pow(10.0f, -1.0f / 20.0f);
    REQUIRE(peak <= ceiling * 1.02f);
    REQUIRE(p.gainReductionDb() > 0.0f);
}

TEST_CASE("limiter detects inter-sample peaks") {
    // fs/4 sine at 45 degrees: every sample reads 0.7071, but the true peak
    // between samples is 1.0. A sample-peak detector would not move; the 4x
    // oversampled detector must open the gain.
    auto effect = pluginrack::makeDefaultLimiterEffect();
    effect.ceilingDb = -1.0f;
    effect.lookaheadMs = 1.5f;
    pluginrack::LimiterProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    constexpr int frames = 4800;
    constexpr double twoPi = 2.0 * pluginrack::dsp::kPi;
    std::vector<float> L(frames);
    std::vector<float> R(frames);
    for (int i = 0; i < frames; ++i) {
        const float value = static_cast<float>(
            std::sin(twoPi * 12000.0 * i / 48000.0 + twoPi / 8.0));
        L[static_cast<std::size_t>(i)] = value;
        R[static_cast<std::size_t>(i)] = value;
    }
    p.process(L.data(), R.data(), frames);
    REQUIRE(p.gainReductionDb() > 0.25f);
    for (const float sample : L) REQUIRE(std::isfinite(sample));
}

TEST_CASE("limiter passes quiet audio") {
    auto effect = pluginrack::makeDefaultLimiterEffect();
    pluginrack::LimiterProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);
    std::vector<float> L(4800, 0.1f), R(4800, 0.1f);
    p.process(L.data(), R.data(), (int)L.size());
    REQUIRE(L.back() == Catch::Approx(0.1f).epsilon(0.05));
}

TEST_CASE("limiter effect settings serialize") {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.limiterEffects = {pluginrack::makeDefaultLimiterEffect(4)};
    channel.chain = {{pluginrack::ChainItemType::Limiter, 4}};
    scene.channels.push_back(channel);
    scene.outputs.push_back({1, "Out"});
    const auto json = pluginrack::toJson(scene);
    REQUIRE(json.find("Limiter") != std::string::npos);
    const auto loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->channels.front().limiterEffects.front().id == 4);
}

TEST_CASE("limiter recovers from a non-finite sample") {
    // The poison sample used to be written straight into the look-ahead ring
    // and re-emerged a block later, so the strip output stayed NaN forever.
    auto effect = pluginrack::makeDefaultLimiterEffect();
    pluginrack::LimiterProcessor p;
    p.prepare(48000.0);
    p.setEffect(effect);

    std::vector<float> L(256, 0.0f);
    std::vector<float> R(256, 0.0f);
    L[0] = std::numeric_limits<float>::quiet_NaN();
    R[3] = -std::numeric_limits<float>::infinity();
    p.process(L.data(), R.data(), 256);
    for (int i = 0; i < 256; ++i) {
        REQUIRE(std::isfinite(L[static_cast<std::size_t>(i)]));
        REQUIRE(std::isfinite(R[static_cast<std::size_t>(i)]));
    }
    REQUIRE(std::isfinite(p.gainReductionDb()));

    // Quiet audio afterwards must pass untouched at the look-ahead delay.
    std::vector<float> quiet(4800, 0.1f);
    std::vector<float> quietR = quiet;
    p.process(quiet.data(), quietR.data(), static_cast<int>(quiet.size()));
    REQUIRE(quiet.back() == Catch::Approx(0.1f).epsilon(0.05));
}

TEST_CASE("limiter latency helper reports the look-ahead delay") {
    // Core and app share this one function for compensation math: bypassed
    // strips add nothing, and the look-ahead is clamped exactly like the
    // processor's delay ring.
    auto effect = pluginrack::makeDefaultLimiterEffect(); // lookaheadMs 1.5
    REQUIRE(pluginrack::limiterLatencySamples(effect, 48000.0) == 72);
    effect.bypassed = true;
    REQUIRE(pluginrack::limiterLatencySamples(effect, 48000.0) == 0);
    effect.bypassed = false;
    effect.lookaheadMs = 10.0f;
    REQUIRE(pluginrack::limiterLatencySamples(effect, 96000.0) == 960);
    effect.lookaheadMs = 50.0f; // clamped to the 10 ms cap
    REQUIRE(pluginrack::limiterLatencySamples(effect, 48000.0) == 480);
    effect.lookaheadMs = 0.0f;
    REQUIRE(pluginrack::limiterLatencySamples(effect, 48000.0) == 0);
    // No usable rate means no delay line was ever sized; report nothing.
    effect.lookaheadMs = 1.5f;
    REQUIRE(pluginrack::limiterLatencySamples(effect, 0.0) == 0);
}

TEST_CASE("limiter holds the ceiling until a peak leaves the look-ahead") {
    // Review 01-E1: the gain dropped when a peak entered the detector but
    // started releasing at once, so with a short release it had recovered
    // before the peak left the look-ahead line (+14.5 dB over ceiling at
    // 1 ms release). The gain must stay down for the whole look-ahead.
    for (const float releaseMs : {1.0f, 5.0f, 20.0f, 100.0f}) {
        for (const float lookaheadMs : {0.5f, 1.5f, 10.0f}) {
            CAPTURE(releaseMs, lookaheadMs);
            auto effect = pluginrack::makeDefaultLimiterEffect();
            effect.ceilingDb = -1.0f;
            effect.lookaheadMs = lookaheadMs;
            effect.releaseMs = releaseMs;
            pluginrack::LimiterProcessor p;
            p.prepare(48000.0);
            p.setEffect(effect);

            // A 4-sample burst well over the ceiling, then a second smaller
            // burst while the gain is still held, then silence.
            constexpr int frames = 4096;
            std::vector<float> L(frames, 0.0f);
            std::vector<float> R(frames, 0.0f);
            for (int i = 1000; i < 1004; ++i) L[static_cast<std::size_t>(i)] = 6.0f;
            for (int i = 1010; i < 1013; ++i) R[static_cast<std::size_t>(i)] = -2.0f;

            // Odd block sizes so the hold has to survive block boundaries.
            for (int start = 0; start < frames;) {
                const int n = std::min(37, frames - start);
                p.process(L.data() + start, R.data() + start, n);
                start += n;
            }
            // Measured against the sample-peak ceiling; the detector also
            // reads inter-sample peaks, so this has a little headroom.
            const float ceiling = std::pow(10.0f, -1.0f / 20.0f);
            float peak = 0.0f;
            for (int i = 0; i < frames; ++i) {
                peak = std::max(peak, std::fabs(L[static_cast<std::size_t>(i)]));
                peak = std::max(peak, std::fabs(R[static_cast<std::size_t>(i)]));
            }
            REQUIRE(peak <= ceiling * 1.0001f);
            REQUIRE(peak > ceiling * 0.5f); // the burst still came through
        }
    }
}

TEST_CASE("limiter covers a smaller peak that enters during a larger peak's hold") {
    // The hold was only restarted by a peak that lowered the gain further. A
    // smaller peak behind a larger one was left uncovered: the hold ended when
    // the first peak left, and a fast release was back up before the second.
    for (const int gap : {24, 120, 240, 360, 470}) {
        CAPTURE(gap);
        auto effect = pluginrack::makeDefaultLimiterEffect();
        effect.ceilingDb = -1.0f;
        effect.lookaheadMs = 10.0f; // 480 samples at 48 kHz
        effect.releaseMs = 1.0f;
        pluginrack::LimiterProcessor p;
        p.prepare(48000.0);
        p.setEffect(effect);

        constexpr int frames = 4096;
        std::vector<float> L(frames, 0.0f);
        std::vector<float> R(frames, 0.0f);
        for (int i = 1000; i < 1004; ++i) L[static_cast<std::size_t>(i)] = 6.0f;
        for (int i = 1004 + gap; i < 1008 + gap; ++i) L[static_cast<std::size_t>(i)] = 2.0f;
        for (int start = 0; start < frames;) {
            const int n = std::min(37, frames - start);
            p.process(L.data() + start, R.data() + start, n);
            start += n;
        }
        const float ceiling = std::pow(10.0f, -1.0f / 20.0f);
        float peak = 0.0f;
        for (const float v : L) peak = std::max(peak, std::fabs(v));
        REQUIRE(peak <= ceiling * 1.0001f);
    }
}

TEST_CASE("limiter keeps under both ceilings while the ceiling moves") {
    for (const float lookaheadMs : {0.0f, 1.5f, 10.0f}) {
        for (const float from : {0.0f, -12.0f}) {
            CAPTURE(lookaheadMs, from);
            const float to = from == 0.0f ? -12.0f : 0.0f;
            auto effect = pluginrack::makeDefaultLimiterEffect();
            effect.ceilingDb = from;
            effect.lookaheadMs = lookaheadMs;
            effect.releaseMs = 1.0f;
            pluginrack::LimiterProcessor p;
            p.prepare(48000.0);
            p.setEffect(effect);
            std::vector<float> L(9600);
            for (std::size_t i = 0; i < L.size(); ++i)
                L[i] = 2.0f * static_cast<float>(std::sin(2.0 * pluginrack::dsp::kPi * 997.0 * i / 48000.0));
            auto R = L;
            p.process(L.data(), R.data(), 4800);
            effect.ceilingDb = to;
            p.setEffect(effect);
            p.process(L.data() + 4800, R.data() + 4800, 4800);
            const float either = pluginrack::dsp::dbToGain(std::max(from, to)) * 1.0001f;
            const float after = pluginrack::dsp::dbToGain(to);
            float peak = 0.0f;
            for (std::size_t i = 4800; i < L.size(); ++i) REQUIRE(std::fabs(L[i]) <= either);
            // The fade and the look-ahead together are 15 ms at most.
            for (std::size_t i = 4800 + 960; i < L.size(); ++i) peak = std::max(peak, std::fabs(L[i]));
            REQUIRE(peak <= after * 1.0001f);
            REQUIRE(peak >= after * 0.9f);
        }
    }
}

// A limiter that is only there for safety is not reducing when its ceiling is
// pulled down into the sound.
TEST_CASE("lowering a limiter's ceiling into the sound does not click") {
    constexpr int kEnd = 48000;
    const double turn = 2.0 * pluginrack::dsp::kPi * 100.0 / 48000.0;
    // After a tone over the ceiling the gain is still being let go.
    for (const bool afterHit : {false, true}) {
        for (const float to : {-6.0f, -12.0f}) {
            float biggest = 0.0f;
            for (int moment = 0; moment < 48; ++moment) {
                auto effect = pluginrack::makeDefaultLimiterEffect();
                effect.ceilingDb = -1.0f;
                pluginrack::LimiterProcessor p;
                p.prepare(48000.0);
                p.setEffect(effect);
                const int at = 24000 + moment * 10;
                std::vector<float> L(kEnd);
                for (int i = 0; i < kEnd; ++i)
                    L[i] = static_cast<float>((afterHit && i < 12000 ? 1.6 : 0.7) * std::sin(turn * i));
                auto R = L;
                p.process(L.data(), R.data(), at);
                effect.ceilingDb = to;
                p.setEffect(effect);
                p.process(L.data() + at, R.data() + at, kEnd - at);
                for (int i = at; i < at + 960; ++i) biggest = std::max(biggest, std::fabs(L[i] - L[i - 1]));
                for (int i = at + 960; i < kEnd; ++i)
                    REQUIRE(std::fabs(L[i]) <= pluginrack::dsp::dbToGain(to) * 1.0001f);
            }
            CAPTURE(afterHit, to);
            // Twice the tone's own biggest step between two samples.
            CHECK(biggest < 0.018f);
        }
    }
}

// A short release lets the gain go between two crests. The crest that passes the
// climbing ceiling must not find it there.
TEST_CASE("raising a limiter's ceiling with a short release does not click") {
    constexpr int kEnd = 28800;
    const double turn = 2.0 * pluginrack::dsp::kPi * 100.0 / 48000.0;
    for (const float releaseMs : {1.0f, 5.0f}) {
        for (const float lookaheadMs : {0.0f, 0.5f, 1.5f}) {
            for (const float from : {-12.0f, -6.0f}) {
                float biggest = 0.0f;
                for (int moment = 0; moment < 48; ++moment) {
                    auto effect = pluginrack::makeDefaultLimiterEffect();
                    effect.ceilingDb = from;
                    effect.lookaheadMs = lookaheadMs;
                    effect.releaseMs = releaseMs;
                    pluginrack::LimiterProcessor p;
                    p.prepare(48000.0);
                    p.setEffect(effect);
                    const int at = 24000 + moment * 10;
                    std::vector<float> L(kEnd);
                    for (int i = 0; i < kEnd; ++i)
                        L[i] = 1.1f * static_cast<float>(std::sin(turn * i));
                    auto R = L;
                    p.process(L.data(), R.data(), at);
                    effect.ceilingDb = 0.0f;
                    p.setEffect(effect);
                    p.process(L.data() + at, R.data() + at, kEnd - at);
                    for (int i = at; i < kEnd; ++i) biggest = std::max(biggest, std::fabs(L[i] - L[i - 1]));
                }
                CAPTURE(releaseMs, lookaheadMs, from, biggest);
                // Twice the tone's own biggest step between two samples.
                CHECK(biggest < 0.029f);
            }
        }
    }
}

TEST_CASE("limiter leaving bypass does not replay the look-ahead line") {
    auto effect = pluginrack::makeDefaultLimiterEffect();
    effect.lookaheadMs = 10.0f;
    pluginrack::LimiterProcessor p;
    p.prepare(48000.0);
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
