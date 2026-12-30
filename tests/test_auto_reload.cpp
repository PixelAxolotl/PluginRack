#include <catch2/catch_test_macros.hpp>

#include "pluginrack/AutoReload.h"

using pluginrack::AutoReload;
using pluginrack::StreamHealth;

namespace {

// Looks four times a second, as the app does, and returns how often it opened
// the device within `forMs`.
template <class State>
int rounds(AutoReload& retry, std::uint32_t& now, std::uint32_t forMs, State state) {
    int count = 0;
    for (std::uint32_t passed = 0; passed < forMs; passed += 250, now += 250) {
        const auto [error, health] = state(passed);
        if (!retry.due(error, health, now)) continue;
        retry.started(now);
        ++count;
    }
    return count;
}

struct State {
    bool error;
    StreamHealth health;
};

} // namespace

TEST_CASE("a device with an error is opened again three times, five seconds apart") {
    AutoReload retry;
    std::uint32_t now = 0xfffff000u; // the clock wraps around on the way
    const auto broken = [](std::uint32_t) { return State{true, StreamHealth::Green}; };
    CHECK(rounds(retry, now, 250, broken) == 1);
    CHECK(rounds(retry, now, 4500, broken) == 0);
    CHECK(rounds(retry, now, 60000, broken) == 2);
    // It worked for a moment, so the next error starts over.
    CHECK(rounds(retry, now, 250, [](std::uint32_t) { return State{false, StreamHealth::Green}; }) == 0);
    CHECK(rounds(retry, now, 60000, broken) == 3);
}

TEST_CASE("one dropout does not open the device again") {
    AutoReload retry;
    std::uint32_t now = 1000;
    // One dropout is yellow for the minute the telemetry looks back.
    for (int i = 0; i < 5; ++i) {
        CHECK(rounds(retry, now, 120000, [](std::uint32_t passed) {
                  return State{false, passed < 60000 ? StreamHealth::Yellow : StreamHealth::Green};
              }) == 0);
    }
}

TEST_CASE("a stream that stays yellow or red is opened again, with a limit") {
    AutoReload yellow;
    std::uint32_t now = 1000;
    CHECK(rounds(yellow, now, 70000, [](std::uint32_t) { return State{false, StreamHealth::Yellow}; }) == 1);

    AutoReload red;
    CHECK(rounds(red, now, 4000, [](std::uint32_t) { return State{false, StreamHealth::Red}; }) == 0);
    CHECK(rounds(red, now, 2000, [](std::uint32_t) { return State{false, StreamHealth::Red}; }) == 1);

    // Each reload makes the stream green for a while and then it starves again:
    // the limit must hold all the same.
    AutoReload relapsing;
    const auto relapse = [](std::uint32_t passed) {
        return State{false, passed % 60000 < 30000 ? StreamHealth::Green : StreamHealth::Red};
    };
    CHECK(rounds(relapsing, now, 1200000, relapse) == 3);
    // Five good minutes later it gets new chances, and an error gets them at once.
    CHECK(rounds(relapsing, now, 301000, [](std::uint32_t) { return State{false, StreamHealth::Green}; }) == 0);
    CHECK(rounds(relapsing, now, 60000, relapse) == 3);
    CHECK(rounds(relapsing, now, 60000, [](std::uint32_t) { return State{true, StreamHealth::Green}; }) == 3);
}
