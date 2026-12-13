#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include <algorithm>
#include <array>
#include <vector>

#include "AudioEngine.h"

TEST_CASE("AnalyzerTap starts unallocated and stays unallocated while off", "[analyzer_tap]") {
    AudioEngine::AnalyzerTap tap;
    CHECK(tap.pre.getNumSamples() == 0);
    CHECK(tap.post.getNumSamples() == 0);
    CHECK(tap.mode.get() == AudioEngine::AnalyzerTap::kOff);

    const std::array<float, 8> srcL{ 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f };
    const std::array<float, 8> srcR{ -1.0f, -2.0f, -3.0f, -4.0f, -5.0f, -6.0f, -7.0f, -8.0f };
    tap.writeTap(false, srcL.data(), srcR.data(), static_cast<int>(srcL.size()));
    tap.writeTap(true, srcL.data(), srcR.data(), static_cast<int>(srcL.size()));

    CHECK(tap.pre.getNumSamples() == 0);
    CHECK(tap.post.getNumSamples() == 0);
}

TEST_CASE("AnalyzerTap snapshot before activation zero-fills destination buffers", "[analyzer_tap]") {
    AudioEngine::AnalyzerTap tap;
    std::array<float, 16> destL;
    std::array<float, 16> destR;
    destL.fill(99.0f);
    destR.fill(99.0f);

    tap.snapshot(false, destL.data(), destR.data(), static_cast<int>(destL.size()));
    for (float sample : destL) CHECK(sample == 0.0f);
    for (float sample : destR) CHECK(sample == 0.0f);

    destL.fill(99.0f);
    destR.fill(99.0f);
    tap.snapshot(true, destL.data(), destR.data(), static_cast<int>(destL.size()));
    for (float sample : destL) CHECK(sample == 0.0f);
    for (float sample : destR) CHECK(sample == 0.0f);
}

TEST_CASE("AnalyzerTap setMode allocates zeroed rings and round-trips samples", "[analyzer_tap]") {
    AudioEngine::AnalyzerTap tap;
    tap.setMode(AudioEngine::AnalyzerTap::kPost);

    REQUIRE(tap.mode.get() == AudioEngine::AnalyzerTap::kPost);
    REQUIRE(tap.pre.getNumChannels() == 2);
    REQUIRE(tap.pre.getNumSamples() == AudioEngine::AnalyzerTap::kSamples);
    REQUIRE(tap.post.getNumChannels() == 2);
    REQUIRE(tap.post.getNumSamples() == AudioEngine::AnalyzerTap::kSamples);

    // Newly allocated rings must be zero-cleared.
    std::vector<float> initialL(static_cast<std::size_t>(AudioEngine::AnalyzerTap::kSamples), 99.0f);
    std::vector<float> initialR(static_cast<std::size_t>(AudioEngine::AnalyzerTap::kSamples), 99.0f);
    tap.snapshot(true, initialL.data(), initialR.data(), AudioEngine::AnalyzerTap::kSamples);
    CHECK(std::all_of(initialL.begin(), initialL.end(), [](float v) { return v == 0.0f; }));
    CHECK(std::all_of(initialR.begin(), initialR.end(), [](float v) { return v == 0.0f; }));

    // Write known samples and verify snapshot returns them accurately.
    constexpr int kBlock = 8;
    std::array<float, kBlock> inL{};
    std::array<float, kBlock> inR{};
    for (int i = 0; i < kBlock; ++i) {
        inL[static_cast<std::size_t>(i)] = static_cast<float>(i + 1) * 0.25f;
        inR[static_cast<std::size_t>(i)] = static_cast<float>(i + 1) * -0.5f;
    }
    tap.writeTap(true, inL.data(), inR.data(), kBlock);

    std::array<float, kBlock> outL{};
    std::array<float, kBlock> outR{};
    outL.fill(99.0f);
    outR.fill(99.0f);
    tap.snapshot(true, outL.data(), outR.data(), kBlock);

    for (int i = 0; i < kBlock; ++i) {
        CHECK(outL[static_cast<std::size_t>(i)] == inL[static_cast<std::size_t>(i)]);
        CHECK(outR[static_cast<std::size_t>(i)] == inR[static_cast<std::size_t>(i)]);
    }

    // Turning off keeps the allocated buffers without deallocating.
    tap.setMode(AudioEngine::AnalyzerTap::kOff);
    CHECK(tap.mode.get() == AudioEngine::AnalyzerTap::kOff);
    CHECK(tap.pre.getNumSamples() == AudioEngine::AnalyzerTap::kSamples);
    CHECK(tap.post.getNumSamples() == AudioEngine::AnalyzerTap::kSamples);
}
