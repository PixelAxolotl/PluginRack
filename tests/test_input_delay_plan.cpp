#include <catch2/catch_test_macros.hpp>

#include <pluginrack/InputDelayPlan.h>

#include <algorithm>
#include <limits>

namespace {

pluginrack::InputDelayPlan::Config lowLatency() {
    pluginrack::InputDelayPlan::Config config;
    config.readDelayBlocks = 1;
    return config;
}

} // namespace

TEST_CASE("the read delay is the same whatever order the devices opened in",
          "[latency][input]") {
    // The bug: a capture that opens before the clock has negotiated used a
    // placeholder render block, so the same setup produced a shorter delay when
    // the clock was ready first and a longer one otherwise.
    pluginrack::InputDelayPlan clockFirst;
    clockFirst.open(480, 960, lowLatency());
    const int afterClockFirst = clockFirst.applyRenderBlock(960);

    pluginrack::InputDelayPlan captureFirst;
    captureFirst.open(480, 256, lowLatency());   // clock not negotiated yet
    const int afterCaptureFirst = captureFirst.applyRenderBlock(960);

    CHECK(afterClockFirst == afterCaptureFirst);
}

TEST_CASE("one block plus headroom is the minimum every load lands on",
          "[latency][input]") {
    pluginrack::InputDelayPlan plan;
    plan.open(960, 256, lowLatency());
    CHECK(plan.applyRenderBlock(960) == 960 + 32);
    // Never below what CaptureReadCursor can actually serve.
    CHECK(plan.delay() >= plan.blockFrames() + 1);
}

TEST_CASE("the conservative start holds two blocks", "[latency][input]") {
    pluginrack::InputDelayPlan::Config twoBlocks;
    pluginrack::InputDelayPlan plan;
    plan.open(480, 960, twoBlocks);
    CHECK(plan.applyRenderBlock(960) == 1920);
}

TEST_CASE("a smaller capture device never drags the delay below the render block",
          "[latency][input]") {
    pluginrack::InputDelayPlan plan;
    plan.open(128, 480, lowLatency());
    CHECK(plan.blockFrames() == 480);
    CHECK(plan.applyRenderBlock(480) >= 480 + 32);
}

TEST_CASE("a render block is there at every step of two block sizes", "[latency][input]") {
    // The delay is an average. The level at the moment of a read swings around it
    // because the two sides count in different blocks.
    const int sizes[][2] = {{128, 480}, {480, 128}, {480, 512}, {512, 480}, {441, 512},
                            {1024, 480}, {480, 1024}, {144, 256}, {256, 256}, {512, 256}};
    for (const auto& [device, render] : sizes) {
        pluginrack::InputDelayPlan plan;
        plan.open(device, render, lowLatency());
        CAPTURE(device, render, plan.delay());
        for (int phase = 0; phase < device; phase += 7) {
            long long lowest = std::numeric_limits<long long>::max();
            long long sum = 0;
            for (long long read = 0; read < device; ++read) {
                const long long written = (read * render + phase) / device * device;
                const long long level = written - read * render;
                lowest = std::min(lowest, level);
                sum += level;
            }
            const double average = static_cast<double>(sum) / device;
            REQUIRE(plan.delay() + static_cast<double>(lowest) - average >= render);
        }
    }
}

TEST_CASE("equal and matching block sizes keep the shortest delay", "[latency][input]") {
    for (const int device : {120, 240, 480}) {
        pluginrack::InputDelayPlan plan;
        plan.open(device, 480, lowLatency());
        CHECK(plan.delay() == 480 + 32);
        CHECK(plan.swing() == 0);
    }
}
