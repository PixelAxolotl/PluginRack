// The loopback stream is opened for float32 at the device's channel count
// (AUTOCONVERTPCM), so the decode must step by the opened channel count - not
// by GetMixFormat's layout, which on a 5.1/7.1 endpoint read past the packet.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <vector>

#include "WasapiLoopbackDecode.h"

TEST_CASE("loopback frame decode steps by the opened channel count") {
    // 8 interleaved stereo float frames; a decode that used an 8-channel mix
    // layout would read past the buffer after the first frame.
    constexpr int kFrames = 8;
    std::vector<float> samples(static_cast<std::size_t>(kFrames) * 2);
    for (std::size_t i = 0; i < samples.size(); ++i)
        samples[i] = 0.01f * static_cast<float>(i + 1);
    const auto* data = reinterpret_cast<const unsigned char*>(samples.data());
    for (int frame = 0; frame < kFrames; ++frame) {
        float s0 = 0.0f, s1 = 0.0f;
        wasapiloopback::decodeFrame(data, frame, 2, 3, 32, s0, s1);
        CHECK(s0 == samples[static_cast<std::size_t>(frame) * 2]);
        CHECK(s1 == samples[static_cast<std::size_t>(frame) * 2 + 1]);
    }
}

TEST_CASE("loopback frame decode duplicates a mono stream") {
    const std::array<float, 4> samples{0.25f, -0.5f, 0.75f, -1.0f};
    const auto* data = reinterpret_cast<const unsigned char*>(samples.data());
    for (int frame = 0; frame < 4; ++frame) {
        float s0 = 0.0f, s1 = 0.0f;
        wasapiloopback::decodeFrame(data, frame, 1, 3, 32, s0, s1);
        CHECK(s0 == samples[static_cast<std::size_t>(frame)]);
        CHECK(s1 == samples[static_cast<std::size_t>(frame)]);
    }
}

TEST_CASE("loopback frame decode reads 16-bit PCM") {
    const std::array<std::int16_t, 4> samples{16384, -16384, 32767, -32768};
    const auto* data = reinterpret_cast<const unsigned char*>(samples.data());
    float s0 = 0.0f, s1 = 0.0f;
    wasapiloopback::decodeFrame(data, 0, 2, 1, 16, s0, s1);
    CHECK(s0 == 0.5f);
    CHECK(s1 == -0.5f);
    wasapiloopback::decodeFrame(data, 1, 2, 1, 16, s0, s1);
    CHECK(s0 > 0.999f);
    CHECK(s1 == -1.0f);
}
