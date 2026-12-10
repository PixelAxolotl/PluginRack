// Task 6 port of the stream-sizing pins. The FIFO/ring depth formulas live
// in DeviceStream.h as pure helpers shared with the opens; these cases run
// them, plus the two device-free-observable stream behaviours (a closed FIFO
// drops and counts, the fill target retargets from the message thread).

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "DeviceStream.h"

TEST_CASE("the clock FIFO holds eight device buffers and starts primed") {
    const auto layout = outputFifoLayout(/*bufferSize=*/480, /*targetFillBlocks=*/8,
                                         /*primeBlocks=*/-1, /*renderBlockFrames=*/0);
    CHECK(layout.targetFrames == 8 * 480);
    // The ring must hold the target plus headroom; the primed start leaves
    // room for one more rendered block so the first push is never dropped.
    CHECK(layout.capacity >= layout.targetFrames + layout.renderHeadroom);
    CHECK(layout.primeFrames == layout.targetFrames);
    CHECK(layout.primeFrames <= layout.capacity - 480);
}

TEST_CASE("a closed output FIFO drops pushes and counts them") {
    OutputPlayback playback;
    juce::AudioBuffer<float> block(2, 64);
    playback.push(block, 64);
    playback.push(block, 64);
    CHECK(playback.getOutputDroppedFrames() == 128);
}

TEST_CASE("the input ring clamps to the same depth and reserves outside the delay") {
    CHECK(inputRingBlockFrames(32, 4096) == 4096);
    CHECK(inputRingBlockFrames(512, 0) == 512);
    CHECK(inputRingBlockFrames(512, 256) == 512);
    // Depth clamp: four to eight times the block, capped at 64K.
    CHECK(inputRingCapacity(256, 0) == 2048);
    CHECK(inputRingCapacity(480, 0) == 3840);
    // A probe-sized reserve widens the ring without touching the read delay's
    // block base: the delay below is derived from blockFrames, not capacity.
    CHECK(inputRingCapacity(256, 4096) == 32768);
}

TEST_CASE("the clock FIFO retargets to its running depth from the message thread") {
    OutputPlayback playback;
    playback.setTargetFillBlocks(2);
    CHECK(playback.getTargetFillFrames() == 2 * 256);
    playback.setTargetFillBlocks(1);
    CHECK(playback.getTargetFillFrames() == 1 * 256);
    playback.setTargetFillBlocks(-1);
    CHECK(playback.getTargetFillFrames() == 0);
}
