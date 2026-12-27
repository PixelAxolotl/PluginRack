// Per-app loopback devices are identified by name, and the name is what a saved
// scene stores, so the round trip and the "is this a loopback device" test
// must stay exact.

#include <catch2/catch_test_macros.hpp>

#include <string>

#include "WasapiLoopbackNames.h"

TEST_CASE("app loopback names round-trip the executable name") {
    const auto name = wasapiloopback::appDeviceName("chrome.exe");
    CHECK(name == "App audio: chrome.exe (WASAPI)");
    CHECK(wasapiloopback::appExeFromName(name) == "chrome.exe");
}

TEST_CASE("only loopback names are recognised as loopback devices") {
    CHECK(wasapiloopback::isLoopbackDeviceName("System loopback (WASAPI)"));
    CHECK(wasapiloopback::isLoopbackDeviceName("App audio: Spotify.exe (WASAPI)"));
    CHECK_FALSE(wasapiloopback::isLoopbackDeviceName("Speakers (Realtek Audio)"));
    CHECK_FALSE(wasapiloopback::isLoopbackDeviceName(""));
}

TEST_CASE("a malformed app name yields no executable") {
    CHECK(wasapiloopback::appExeFromName("App audio:  (WASAPI)").empty());
    CHECK(wasapiloopback::appExeFromName("App audio: (WASAPI)").empty());
    CHECK(wasapiloopback::appExeFromName("App audio: x.exe").empty());
    CHECK(wasapiloopback::appExeFromName("x.exe (WASAPI)").empty());
}
