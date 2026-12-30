// Task 6 port of the stream-sizing pins. The queue/ring depth formulas live
// in DeviceStream.h as pure helpers shared with the opens; these cases run
// them, plus the two device-free-observable stream behaviours (a closed stream
// drops and counts, the depth follows the role and the render block).

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "DeviceStream.h"

TEST_CASE("an output queue holds a whole render block and spare device blocks") {
    CHECK(outputQueueFrames(/*deviceBlock=*/480, /*renderBlock=*/480, /*blocks=*/4) == 4 * 480);
    // Two equal blocks have nothing to spare while the clocks drift past each
    // other, so a quarter block comes on top.
    CHECK(outputQueueFrames(480, 480, 2) == 2 * 480 + 120);
    CHECK(outputQueueFrames(480, 128, 2) == 2 * 480);
    // A larger render block arrives all at once, so it has to fit on top.
    CHECK(outputQueueFrames(480, 1024, 2) == 1024 + 480);
    for (const int device : {32, 480, 4096})
        for (const int render : {32, 480, 4096})
            for (const int blocks : {2, 4})
                CHECK(outputRingCapacity(device, render, blocks)
                      >= outputQueueFrames(device, render, blocks) + device + 2);
}

TEST_CASE("a closed output drops pushes and counts them") {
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

TEST_CASE("an output keeps a queue only while another one drives the engine") {
    OutputPlayback playback;
    playback.openForTest(48000.0, 256, 256, 2);
    CHECK(playback.getTargetFillFrames() == 2 * 256 + 64);
    playback.setRenderBlockFrames(1024);
    CHECK(playback.getTargetFillFrames() == 1024 + 256);
    playback.setRenderActive(true);
    CHECK(playback.getTargetFillFrames() == 0);
}

TEST_CASE("an output that got another size than requested is not reopened for it") {
    OutputPlayback playback;
    playback.setTestOpenState(48000.0, 480, 2, 0, /*requestedBuffer=*/128);
    CHECK(playback.suitsBufferRequest(0));   // Auto takes what runs
    CHECK(playback.suitsBufferRequest(480));
    CHECK(playback.suitsBufferRequest(128)); // asking again changes nothing
    CHECK_FALSE(playback.suitsBufferRequest(256));
}

TEST_CASE("an output whose buffer was made smaller can go back to the size before") {
    OutputPlayback playback;
    playback.setTestOpenState(48000.0, 512, 2, 0, /*requestedBuffer=*/512);
    playback.setTestDriverStub(TestDriverStub{512, 256});
    REQUIRE(playback.applyBufferSize(256).isEmpty());
    CHECK(playback.suitsBufferRequest(256));
    CHECK_FALSE(playback.suitsBufferRequest(512));
}

TEST_CASE("Auto keeps a stream it opened at a size only Auto could get") {
    // JACK pinned at 16: Auto opened it, so Auto still suits it.
    OutputPlayback autoAt16;
    autoAt16.setTestOpenState(48000.0, 16, 2, 0, /*requestedBuffer=*/0);
    CHECK(autoAt16.suitsBufferRequest(0));

    // A cached hint in range is what Auto asked for and still suits it.
    OutputPlayback autoCached;
    autoCached.setTestOpenState(48000.0, 256, 2, 0, /*requestedBuffer=*/256);
    CHECK(autoCached.suitsBufferRequest(0));

    // A manual 16, opened directly or reached in place, does not suit Auto.
    OutputPlayback manual16;
    manual16.setTestOpenState(48000.0, 16, 2, 0, /*requestedBuffer=*/16);
    CHECK_FALSE(manual16.suitsBufferRequest(0));

    OutputPlayback shrunk16;
    shrunk16.setTestOpenState(48000.0, 32, 2, 0, /*requestedBuffer=*/32);
    shrunk16.setTestDriverStub(TestDriverStub{32, 16});
    REQUIRE(shrunk16.applyBufferSize(16).isEmpty());
    CHECK_FALSE(shrunk16.suitsBufferRequest(0));
}
