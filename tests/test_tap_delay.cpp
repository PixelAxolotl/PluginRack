// DelayRing behaviour for item taps (Task 6 port of the L452 pin's ring
// half; the billing half is covered by test_mixer_engine). A tap behind a
// latent chain item reads delayed audio out of this ring: push() appends,
// read() returns the block that arrived delaySamples ago. Delay requests
// past the capacity clamp instead of reading out of bounds.

#include <catch2/catch_test_macros.hpp>

#include <pluginrack/TapDelay.h>

#include <vector>

TEST_CASE("a tap ring replays the block pushed delaySamples ago", "[tap]") {
    pluginrack::DelayRing ring;
    ring.prepare(16);

    const std::vector<float> first(8, 1.0f);
    const std::vector<float> second(8, 2.0f);
    ring.push(first.data(), first.data(), 8);
    ring.push(second.data(), second.data(), 8);

    std::vector<float> left(8, 0.0f);
    std::vector<float> right(8, 0.0f);
    ring.read(8, left.data(), right.data(), 8);
    for (int i = 0; i < 8; ++i) {
        CHECK(left[i] == 1.0f);
        CHECK(right[i] == 1.0f);
    }

    ring.read(0, left.data(), right.data(), 8);
    for (int i = 0; i < 8; ++i) {
        CHECK(left[i] == 2.0f);
        CHECK(right[i] == 2.0f);
    }
}

TEST_CASE("a tap ring clamps the delay and wraps the write", "[tap]") {
    pluginrack::DelayRing ring;
    ring.prepare(8);

    // A delay past the capacity cannot read out of bounds: it clamps to the
    // oldest block the ring still holds.
    const std::vector<float> block(4, 3.0f);
    ring.push(block.data(), block.data(), 4);
    ring.push(block.data(), block.data(), 4);
    std::vector<float> left(4, 0.0f);
    std::vector<float> right(4, 0.0f);
    ring.read(1 << 20, left.data(), right.data(), 4);
    for (int i = 0; i < 4; ++i) {
        CHECK(left[i] == 3.0f);
        CHECK(right[i] == 3.0f);
    }

    // The write wraps: pushing past the capacity keeps the newest blocks.
    const std::vector<float> newer(8, 4.0f);
    ring.push(newer.data(), newer.data(), 8);
    ring.read(0, left.data(), right.data(), 4);
    for (int i = 0; i < 4; ++i) {
        CHECK(left[i] == 4.0f);
        CHECK(right[i] == 4.0f);
    }
}
