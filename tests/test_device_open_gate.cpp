// Device-open gate behaviour, moved verbatim from
// tests/test_underrun_paths.cpp (Task 6: the one behavioural case in that
// file; the 128 source-text pins around it are deleted). The gate serializes
// the supervisor's cancel/timeout against the device worker's beginInstall:
// exactly one of them owns the decision.

#include <catch2/catch_test_macros.hpp>

#include "DeviceOpenGate.h"

#include <atomic>
#include <thread>

TEST_CASE("cancel and beginInstall cannot both win the device open gate",
          "[devices][gate]") {
    for (int run = 0; run < 500; ++run) {
        pluginrack::DeviceOpenGate gate;
        std::atomic<bool> go{false};
        std::atomic<int> installWins{0};
        std::atomic<int> cancelWins{0};
        std::thread installer([&] {
            while (!go.load(std::memory_order_acquire)) {}
            if (gate.beginInstall()) installWins.fetch_add(1, std::memory_order_relaxed);
        });
        std::thread supervisor([&] {
            while (!go.load(std::memory_order_acquire)) {}
            if (gate.cancel()) cancelWins.fetch_add(1, std::memory_order_relaxed);
        });
        go.store(true, std::memory_order_release);
        installer.join();
        supervisor.join();

        // Exactly one of them owns the decision; the loser cannot move it.
        CHECK(installWins.load() + cancelWins.load() == 1);
        if (cancelWins.load() == 1) {
            CHECK(gate.timedOut());
            CHECK_FALSE(gate.beginInstall());
            CHECK(gate.state() == pluginrack::DeviceOpenGate::State::Cancelled);
        } else {
            CHECK_FALSE(gate.timedOut());
            CHECK_FALSE(gate.cancel());
            CHECK(gate.state() == pluginrack::DeviceOpenGate::State::Installing);
        }
    }

    // A refusal after a cancel never overwrites it: the supervisor's timeout
    // stays the reported outcome.
    pluginrack::DeviceOpenGate cancelled;
    CHECK(cancelled.cancel());
    cancelled.fail();
    cancelled.finish();
    CHECK(cancelled.state() == pluginrack::DeviceOpenGate::State::Cancelled);

    // A refusal after the install gate is terminal; finish lands in Done.
    pluginrack::DeviceOpenGate refused;
    CHECK(refused.beginInstall());
    refused.fail();
    CHECK(refused.state() == pluginrack::DeviceOpenGate::State::Failed);
    pluginrack::DeviceOpenGate done;
    CHECK(done.beginInstall());
    done.finish();
    CHECK(done.state() == pluginrack::DeviceOpenGate::State::Done);
}
