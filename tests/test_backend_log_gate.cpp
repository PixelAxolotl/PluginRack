#include <catch2/catch_test_macros.hpp>

#include "BackendLogGate.h"

TEST_CASE("an unavailable backend reports each failure message once") {
    pluginrack::BackendLogGate gate;
    CHECK(gate.shouldLog("jack server is not running"));
    CHECK_FALSE(gate.shouldLog("jack server is not running"));
    CHECK(gate.shouldLog("a genuine new error"));
    CHECK_FALSE(gate.shouldLog("a genuine new error"));

    // Staying unavailable is not a state change.
    gate.setAvailable(false);
    CHECK_FALSE(gate.shouldLog("jack server is not running"));
}

TEST_CASE("an available backend logs every message and a later outage reports once") {
    pluginrack::BackendLogGate gate;
    gate.setAvailable(true);
    CHECK(gate.shouldLog("port error"));
    CHECK(gate.shouldLog("port error"));
    CHECK(gate.shouldLog("xrun"));

    gate.setAvailable(false);
    CHECK(gate.shouldLog("port error"));
    CHECK_FALSE(gate.shouldLog("port error"));
}
