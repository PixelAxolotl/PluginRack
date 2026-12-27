// Per-app loopback devices are identified by name, and the name is what a saved
// scene stores, so the round trip and the "is this a loopback device" test
// must stay exact.

#include <catch2/catch_test_macros.hpp>

#include <string>

#include "WasapiLoopbackNames.h"

TEST_CASE("app loopback names round-trip the executable name") {
    const auto name = wasapiloopback::appDeviceName("chrome.exe");
#if defined(_WIN32)
    CHECK(name == "App audio: chrome.exe (WASAPI)");
#else
    CHECK(name == "App audio: chrome.exe (PipeWire)");
#endif
    CHECK(wasapiloopback::appExeFromName(name) == "chrome.exe");
}

TEST_CASE("an app name saved on the other platform is still an app name") {
    CHECK(wasapiloopback::appExeFromName("App audio: firefox (PipeWire)") == "firefox");
    CHECK(wasapiloopback::appExeFromName("App audio: firefox.exe (WASAPI)") == "firefox.exe");
    CHECK(wasapiloopback::isLoopbackDeviceName("App audio: firefox (PipeWire)"));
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
