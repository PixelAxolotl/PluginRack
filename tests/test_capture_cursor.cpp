#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "pluginrack/CaptureCursor.h"
#include "pluginrack/InputDelayPlan.h"

namespace {

constexpr int kFrames = 256;
constexpr int kCapacity = 2048;
constexpr int kTarget = 512;

} // namespace

TEST_CASE("a one-block read delay is the smallest survivable target") {
    // The adaptive read-delay controller grows on `underrun`, so the floor it
    // is given must be a delay the cursor can actually serve. A target below
    // one block plus its look-ahead sample reports underrun on every callback,
    // which used to feed the controller a starvation event per block and walk
    // the delay up to the ring limit.
    constexpr int kBlock = 128;
    constexpr int kTooSmall = kBlock / 4;
    constexpr int kFloor = kBlock + 32;

    {
        pluginrack::CaptureReadCursor cursor;
        cursor.prepare(kCapacity, kTooSmall);
        std::uint64_t written = static_cast<std::uint64_t>(kTooSmall);
        int underruns = 0;
        for (std::uint64_t epoch = 1; epoch < 50; ++epoch) {
            const auto window = cursor.nextBlock(written, kBlock, epoch);
            underruns += window.underrun ? 1 : 0;
            written += static_cast<std::uint64_t>(kBlock);
        }
        CHECK(underruns > 0);
    }
    {
        pluginrack::CaptureReadCursor cursor;
        cursor.prepare(kCapacity, kFloor);
        std::uint64_t written = static_cast<std::uint64_t>(kFloor);
        int underruns = 0;
        for (std::uint64_t epoch = 1; epoch < 500; ++epoch) {
            const auto window = cursor.nextBlock(written, kBlock, epoch);
            underruns += window.underrun ? 1 : 0;
            written += static_cast<std::uint64_t>(kBlock);
        }
        // A steady writer at the floor must be quiet, or the controller would
        // keep growing the delay forever.
        CHECK(underruns == 0);
    }
}

TEST_CASE("a capture opened while audio runs waits for its delay") {
    // One block plus headroom, the low-latency delay. Starting at the writer
    // position instead left every block one look-ahead sample short.
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kFrames + 32);

    std::uint64_t written = 0;
    for (std::uint64_t epoch = 1; epoch < 100; ++epoch) {
        const auto window = cursor.nextBlock(written, kFrames, epoch);
        REQUIRE_FALSE(window.underrun);
        const bool delayBuilt = epoch > 2; // 0 and 256 samples are too few
        REQUIRE(window.available == (delayBuilt ? kFrames : 0));
        if (delayBuilt) REQUIRE(written - window.start == kFrames + 32);
        written += static_cast<std::uint64_t>(kFrames);
    }
}

TEST_CASE("a stalled writer is one underrun and stays silent") {
    // Reading on from "delay behind the writer" replays the same samples for as
    // long as the stall lasts, and counts every second block as a new underrun.
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kFrames + 32);
    std::uint64_t written = 1000;
    std::uint64_t epoch = 1;
    REQUIRE(cursor.nextBlock(written, kFrames, epoch++).available == kFrames);

    const auto starved = cursor.nextBlock(written, kFrames, epoch++);
    REQUIRE(starved.underrun);
    CHECK(starved.available == 32);
    // The owner may ask for more margin after a starvation.
    cursor.setTargetDelay(kFrames + 96);
    for (int block = 0; block < 20; ++block) {
        const auto window = cursor.nextBlock(written, kFrames, epoch++);
        REQUIRE_FALSE(window.underrun);
        REQUIRE(window.available == 0);
    }

    for (int block = 0; block < 300; ++block) {
        written += static_cast<std::uint64_t>(kFrames);
        const auto window = cursor.nextBlock(written, kFrames, epoch++);
        REQUIRE_FALSE(window.underrun);
        REQUIRE(written - window.start == kFrames + 96);
    }
}

TEST_CASE("steady writer yields contiguous full blocks") {
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);

    std::uint64_t written = static_cast<std::uint64_t>(kTarget);
    std::int64_t previousStart = -1;
    for (std::uint64_t epoch = 1; epoch < 200; ++epoch) {
        const auto window = cursor.nextBlock(written, kFrames, epoch);
        REQUIRE_FALSE(window.underrun);
        REQUIRE_FALSE(window.overrun);
        REQUIRE(window.available == kFrames);
        REQUIRE(window.ratio == 1.0);
        if (previousStart >= 0) {
            REQUIRE(window.start == previousStart + kFrames);
        }
        previousStart = window.start;
        written += static_cast<std::uint64_t>(kFrames);
    }
}

TEST_CASE("callback jitter never repeats or skips a whole block") {
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);

    std::uint64_t written = static_cast<std::uint64_t>(kTarget);
    std::int64_t previousStart = -1;
    int underruns = 0;
    int overruns = 0;
    for (std::uint64_t epoch = 1; epoch < 200; ++epoch) {
        const auto window = cursor.nextBlock(written, kFrames, epoch);
        underruns += window.underrun ? 1 : 0;
        overruns += window.overrun ? 1 : 0;
        if (previousStart >= 0) {
            const auto start = static_cast<double>(window.start) + window.fraction;
            const auto previousEnd =
                static_cast<double>(previousStart) + kFrames;
            // A few samples of overlap/gap from the rate correction are fine;
            // repeating or skipping an entire block is not.
            REQUIRE(start >= previousEnd - 4.0);
            REQUIRE(start <= previousEnd + 4.0);
        }
        previousStart = window.start;
        // Input callbacks arrive 128 or 384 frames apart, not 256.
        written += ((epoch % 2) == 0) ? 128u : 384u;
    }
    REQUIRE(underruns == 0);
    REQUIRE(overruns == 0);
}

TEST_CASE("slow input clock stays locked to the target delay") {
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);
    REQUIRE(cursor.targetDelay() == kTarget);

    std::uint64_t written = static_cast<std::uint64_t>(kTarget);
    std::uint64_t epoch = 1;
    // Prime, then run 2000 blocks where the input produces 255 frames per
    // output block (about 390 ppm slow).
    for (int block = 0; block < 2000; ++block) {
        const auto window = cursor.nextBlock(written, kFrames, epoch++);
        if (block > 1) {
            REQUIRE_FALSE(window.underrun);
            REQUIRE_FALSE(window.overrun);
        }
        written += 255;
    }

    const auto last = cursor.nextBlock(written, kFrames, epoch);
    REQUIRE_FALSE(last.underrun);
    REQUIRE_FALSE(last.overrun);
    const auto delay = static_cast<double>(written) - last.start - last.fraction;
    REQUIRE(delay > kTarget - 8.0);
    REQUIRE(delay < kTarget + 8.0);
}

TEST_CASE("repeated pulls in one epoch return the same window") {
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);
    std::uint64_t written = static_cast<std::uint64_t>(kTarget);

    const auto first = cursor.nextBlock(written, kFrames, 1);
    const auto second = cursor.nextBlock(written, kFrames, 1);
    // The owner counts glitches on fresh windows only: once per capture, not
    // once per strip that shares it.
    REQUIRE(first.fresh);
    REQUIRE_FALSE(second.fresh);
    REQUIRE(first.start == second.start);
    REQUIRE(first.fraction == second.fraction);
    REQUIRE(first.ratio == second.ratio);

    const auto next = cursor.nextBlock(written, kFrames, 2);
    REQUIRE(next.start > first.start);
}

TEST_CASE("writer lapping the ring is reported and resynced") {
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);
    std::uint64_t written = static_cast<std::uint64_t>(kTarget);
    REQUIRE_FALSE(cursor.nextBlock(written, kFrames, 1).overrun);
    written += static_cast<std::uint64_t>(kCapacity * 4);
    const auto window = cursor.nextBlock(written, kFrames, 3);
    REQUIRE(window.overrun);
    REQUIRE(window.available == kFrames);
    // Resynced to the configured delay instead of reading overwritten data.
    const auto delay = static_cast<double>(written) - window.start - window.fraction;
    REQUIRE(delay <= static_cast<double>(kTarget));
    REQUIRE(delay > static_cast<double>(kTarget) - 2.0);
}

TEST_CASE("input stall reports an underrun and recovers") {
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);
    std::uint64_t written = static_cast<std::uint64_t>(kTarget);
    REQUIRE_FALSE(cursor.nextBlock(written, kFrames, 1).underrun);
    // The second pull drains the remaining delay; still a full block.
    REQUIRE_FALSE(cursor.nextBlock(written, kFrames, 2).underrun);

    // Writer stayed stalled: less than a full block is available now.
    const auto starved = cursor.nextBlock(written, kFrames, 3);
    REQUIRE(starved.underrun);
    REQUIRE(starved.available < kFrames);

    // Writer resumes; the cursor continues without replaying a stale block.
    written += static_cast<std::uint64_t>(kFrames * 4);
    const auto recovered = cursor.nextBlock(written, kFrames, 4);
    REQUIRE_FALSE(recovered.underrun);
    REQUIRE_FALSE(recovered.overrun);
    REQUIRE(recovered.start >= starved.start);
}

TEST_CASE("a few ppm of drift stays on the exact whole-sample read path") {
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);

    // The writer delivers 256 frames per block plus one extra frame every 20
    // blocks (about 195 ppm fast would engage; 1 in 80 is ~49 ppm and must not),
    // with a few frames of callback jitter (248/264 around 256).
    std::uint64_t written = static_cast<std::uint64_t>(kTarget);
    int exact = 0;
    int counted = 0;
    // The long-baseline rate estimate carries the callback phase offset as
    // 1/N, so it needs a few thousand blocks (seconds) to fall under the
    // deadband; only the settled tail is held to the exact path.
    for (std::uint64_t epoch = 1; epoch < 20000; ++epoch) {
        const auto window = cursor.nextBlock(written, kFrames, epoch);
        REQUIRE_FALSE(window.underrun);
        REQUIRE_FALSE(window.overrun);
        if (epoch > 15000) {
            ++counted;
            if (window.ratio == 1.0 && window.fraction == 0.0) ++exact;
        }
        written += ((epoch % 2) == 0) ? 248u : 264u;
        if (epoch % 80 == 0) written += 1;
    }
    // Drift is corrected in short bursts when the delay error builds up; the
    // rest of the time the read is whole-sample. Before the deadband this
    // was 0%.
    REQUIRE(exact * 100 >= counted * 50);
}

TEST_CASE("drift beyond the deadband still corrects and holds the delay") {
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);
    std::uint64_t written = static_cast<std::uint64_t>(kTarget);
    int interpolated = 0;
    for (std::uint64_t epoch = 1; epoch < 4000; ++epoch) {
        const auto window = cursor.nextBlock(written, kFrames, epoch);
        REQUIRE_FALSE(window.overrun);
        if (epoch > 50 && (window.ratio != 1.0 || window.fraction != 0.0)) ++interpolated;
        written += 255; // ~390 ppm slow
    }
    REQUIRE(interpolated > 0);
    const auto last = cursor.nextBlock(written, kFrames, 4000);
    const auto delay = static_cast<double>(written) - last.start - last.fraction;
    REQUIRE(delay > kTarget - 8.0);
    REQUIRE(delay < kTarget + 8.0);
}

TEST_CASE("blocks of two sizes are read at a steady speed") {
    // 512-sample packets against a 480-sample render: the level swings by
    // hundreds of samples, and following it bent the pitch and ran dry.
    for (const int phase : {0, 100, 300}) {
        pluginrack::InputDelayPlan::Config config;
        config.readDelayBlocks = 1;
        pluginrack::InputDelayPlan plan;
        plan.open(512, 480, config);
        pluginrack::CaptureReadCursor cursor;
        cursor.prepare(16384, plan.delay());
        cursor.setLevelSwing(plan.swing());

        constexpr int kBlocks = 6000; // one minute
        int exact = 0;
        double worst = 0.0;
        for (int block = 0; block < kBlocks; ++block) {
            const auto written = static_cast<std::uint64_t>((block * 480 + phase) / 512 * 512);
            const auto window = cursor.nextBlock(written, 480, static_cast<std::uint64_t>(block) + 1);
            REQUIRE_FALSE(window.underrun);
            REQUIRE_FALSE(window.jumped);
            if (block < kBlocks / 3) continue;
            exact += window.ratio == 1.0 && window.fraction == 0.0 ? 1 : 0;
            worst = std::max(worst, std::abs(window.ratio - 1.0));
        }
        CHECK(exact > kBlocks * 2 / 3 * 9 / 10);
        CHECK(worst < 0.0015);
    }
}

TEST_CASE("a reader that stood still skips the backlog") {
    // The rate correction alone needed minutes to work off 300 ms, and the input
    // was late by that much all the while.
    constexpr int kDelay = kFrames + 32;
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(32768, kDelay);
    std::uint64_t written = 0;
    std::uint64_t epoch = 1;
    for (int block = 0; block < 1000; ++block) {
        written += kFrames;
        cursor.nextBlock(written, kFrames, epoch++);
    }
    written += 14400;
    int jumps = 0;
    for (int block = 0; block < 9600 / kFrames; ++block) {
        written += kFrames;
        const auto window = cursor.nextBlock(written, kFrames, epoch++);
        REQUIRE_FALSE(window.underrun);
        REQUIRE_FALSE(window.overrun);
        jumps += window.jumped ? 1 : 0;
    }
    CHECK(jumps == 1);
    const auto last = cursor.nextBlock(written, kFrames, epoch - 1);
    CHECK(written - static_cast<std::uint64_t>(last.start) == kDelay);
}

TEST_CASE("a capture restarted when the clock returns starts fresh without an overrun") {
    // The output was set to None or switched: the device kept writing while no
    // pull ran, so the reader is behind by seconds, not by blocks. Restarting
    // the cursor on resume drops that history instead of counting an overrun.
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(kCapacity, kTarget);
    std::uint64_t written = kTarget;
    REQUIRE_FALSE(cursor.nextBlock(written, kFrames, 1).overrun);

    written += static_cast<std::uint64_t>(kCapacity) * 8;
    cursor.restart(written);
    std::uint64_t epoch = 2;
    pluginrack::CaptureReadCursor::Window window;
    for (int block = 0; block < 3 && window.available == 0; ++block) {
        written += kFrames;
        window = cursor.nextBlock(written, kFrames, epoch++);
        REQUIRE_FALSE(window.overrun);
        REQUIRE_FALSE(window.underrun);
    }
    REQUIRE(window.available == kFrames);
    REQUIRE(written - static_cast<std::uint64_t>(window.start) == kTarget);
}

TEST_CASE("a reader that was only held up loses nothing") {
    // The render thread came 40 ms late and reads the missed blocks in a row.
    pluginrack::CaptureReadCursor cursor;
    cursor.prepare(32768, kFrames + 32);
    std::uint64_t written = 0;
    std::uint64_t epoch = 1;
    for (int block = 0; block < 1000; ++block) {
        written += kFrames;
        cursor.nextBlock(written, kFrames, epoch++);
    }
    const auto before = cursor.nextBlock(written, kFrames, epoch - 1);
    written += 8 * kFrames;
    for (int block = 0; block < 8; ++block) {
        const auto window = cursor.nextBlock(written, kFrames, epoch++);
        REQUIRE_FALSE(window.underrun);
        REQUIRE_FALSE(window.jumped);
        const auto expected = static_cast<double>(before.start + (block + 1) * kFrames);
        REQUIRE(std::abs(static_cast<double>(window.start) + window.fraction - expected) < 16.0);
    }
}
