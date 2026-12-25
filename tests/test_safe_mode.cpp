#include <catch2/catch_test_macros.hpp>

#include "SafeMode.h"

#include <string>
#include <vector>

TEST_CASE("safe mode is off unless the startup switch is present") {
    safeMode::setEnabledForSession(false);
    CHECK_FALSE(safeMode::isEnabled());
    CHECK_FALSE(safeMode::isRequested(std::vector<std::string>{"PluginRack.exe"}));
    CHECK(safeMode::isRequested(std::vector<std::string>{"PluginRack.exe", "--safe-mode"}));
    CHECK_FALSE(safeMode::isRequested(std::vector<std::string>{"--safe-mode-extra"}));
    CHECK(safeMode::allowsPluginScan());
    CHECK(safeMode::allowsPluginLoad());
    CHECK(safeMode::allowsPluginEditor());
    CHECK(safeMode::allowsSessionWrites());
}

TEST_CASE("safe mode blocks plugins and session writes for this session only") {
    safeMode::setEnabledForSession(false);
    safeMode::setEnabledForSession(true);
    CHECK(safeMode::isEnabled());
    CHECK_FALSE(safeMode::allowsPluginScan());
    CHECK_FALSE(safeMode::allowsPluginLoad());
    CHECK_FALSE(safeMode::allowsPluginEditor());
    CHECK_FALSE(safeMode::allowsSessionWrites());
    CHECK(std::string(safeMode::kStatusText).find("this session only") != std::string::npos);
    CHECK(std::string(safeMode::kScanBlockedMessage).find("Safe mode") != std::string::npos);
    CHECK(std::string(safeMode::kPluginBlockedMessage).find("Safe mode") != std::string::npos);
    CHECK(std::string(safeMode::kEditorBlockedMessage).find("Safe mode") != std::string::npos);
    CHECK(std::string(safeMode::kWriteBlockedMessage).find("Safe mode") != std::string::npos);
    // A fresh process starts off; only a launch switch turns it on again.
    safeMode::setEnabledForSession(false);
    CHECK_FALSE(safeMode::isEnabled());
    CHECK_FALSE(safeMode::isRequested(std::vector<std::string>{"PluginRack.exe"}));
}
