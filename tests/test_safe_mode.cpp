#include <catch2/catch_test_macros.hpp>

#include "SafeMode.h"

#include <string>
#include <vector>

TEST_CASE("safe mode parses the real command-line switch tokens") {
    safeMode::setEnabledForSession(false);
    CHECK(safeMode::commandLineRequestsSafeMode("PluginRack.exe --safe-mode"));
    CHECK(safeMode::commandLineRequestsSafeMode(
        "\"C:\\Program Files\\PluginRack\\PluginRack.exe\" --safe-mode"));
    CHECK(safeMode::commandLineRequestsSafeMode("--theme dark --safe-mode --other"));
    CHECK(safeMode::commandLineRequestsSafeMode("\"--safe-mode\""));
    CHECK_FALSE(safeMode::commandLineRequestsSafeMode("PluginRack.exe"));
    CHECK_FALSE(safeMode::commandLineRequestsSafeMode("PluginRack.exe --safe-mode-extra"));
    CHECK_FALSE(safeMode::commandLineRequestsSafeMode("--safe-mode=1"));
    CHECK_FALSE(safeMode::commandLineRequestsSafeMode("--theme=--safe-mode"));
    CHECK(safeMode::isStartupSwitchToken("--safe-mode"));
    CHECK_FALSE(safeMode::isStartupSwitchToken("--safe-mode extra"));
}

TEST_CASE("startup recovery transitions gate scans and writes explicitly") {
    using Phase = safeMode::RecoveryPhase;
    auto phase = safeMode::initialRecoveryPhase(false);
    CHECK(phase == Phase::StartupPending);
    CHECK(safeMode::defersPluginScan(phase, false));
    CHECK(safeMode::blocksSessionWrites(phase, false));
    CHECK_FALSE(safeMode::allowsRecoveryWrites(phase, false));

    phase = safeMode::resolveStartup(phase);
    CHECK(phase == Phase::Normal);
    CHECK(safeMode::allowsRecoveryWrites(phase, false));
    CHECK(safeMode::allowsPluginScan(phase, false));
    CHECK_FALSE(safeMode::blocksSessionWrites(phase, false));

    phase = safeMode::beginRecovery(safeMode::initialRecoveryPhase(false));
    CHECK(phase == Phase::Recovering);
    CHECK(safeMode::defersPluginScan(phase, false));
    CHECK(safeMode::blocksSessionWrites(phase, false));

    phase = safeMode::recoverySucceeded(phase);
    CHECK(phase == Phase::NormalAfterRecovery);
    CHECK(safeMode::allowsPluginScan(phase, false));
    CHECK_FALSE(safeMode::blocksSessionWrites(phase, false));

    phase = safeMode::recoveryFailed(safeMode::beginRecovery(Phase::StartupPending));
    CHECK(phase == Phase::DecisionPending);
    CHECK(safeMode::defersPluginScan(phase, false));
    CHECK(safeMode::blocksSessionWrites(phase, false));
    CHECK_FALSE(safeMode::allowsRecoveryWrites(phase, false));

    phase = safeMode::chooseNormalAfterDecision(phase);
    CHECK(phase == Phase::NormalAfterRecovery);
    CHECK(safeMode::allowsPluginScan(phase, false));
    CHECK_FALSE(safeMode::blocksSessionWrites(phase, false));

    const auto safePhase = safeMode::chooseSafeMode(Phase::DecisionPending);
    CHECK(safePhase == Phase::SafeMode);
    CHECK(safeMode::defersPluginScan(safePhase, true));
    CHECK(safeMode::blocksSessionWrites(safePhase, true));
    CHECK(safeMode::blocksRecoveryWrites(safePhase, true));
    CHECK_FALSE(safeMode::allowsPluginScan(safePhase, true));
    CHECK(safeMode::initialRecoveryPhase(true) == Phase::SafeMode);
}

TEST_CASE("pending plugin scans survive startup deferral and resolve with the decision") {
    using Phase = safeMode::RecoveryPhase;

    safeMode::PendingPluginScan deferred;
    CHECK_FALSE(deferred.request(Phase::StartupPending, false));
    CHECK(deferred.isPending());
    // Paint re-entry cannot start the scan while startup is unresolved.
    CHECK_FALSE(deferred.request(Phase::StartupPending, false));
    CHECK(deferred.isPending());
    CHECK_FALSE(deferred.advance(Phase::Recovering, false));
    CHECK(deferred.isPending());
    CHECK_FALSE(deferred.advance(Phase::DecisionPending, false));
    CHECK(deferred.isPending());
    CHECK(deferred.advance(Phase::NormalAfterRecovery, false));
    CHECK_FALSE(deferred.isPending());
    CHECK_FALSE(deferred.advance(Phase::NormalAfterRecovery, false));

    safeMode::PendingPluginScan safeDecision;
    CHECK_FALSE(safeDecision.request(Phase::DecisionPending, false));
    CHECK(safeDecision.isPending());
    CHECK_FALSE(safeDecision.advance(Phase::SafeMode, true));
    CHECK_FALSE(safeDecision.isPending());
    CHECK_FALSE(safeDecision.advance(Phase::SafeMode, true));

    safeMode::PendingPluginScan safeStartup;
    CHECK_FALSE(safeStartup.request(Phase::Normal, true));
    CHECK_FALSE(safeStartup.isPending());
    CHECK_FALSE(safeStartup.advance(Phase::SafeMode, true));

    safeMode::PendingPluginScan normal;
    CHECK(normal.request(Phase::Normal, false));
    CHECK_FALSE(normal.isPending());
}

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

TEST_CASE("quitting before a crash restore lands is not a clean exit") {
    using Phase = safeMode::RecoveryPhase;
    CHECK_FALSE(safeMode::exitCountsAsClean(Phase::StartupPending, false));
    CHECK_FALSE(safeMode::exitCountsAsClean(Phase::Recovering, false));
    CHECK_FALSE(safeMode::exitCountsAsClean(Phase::DecisionPending, false));
    CHECK_FALSE(safeMode::exitCountsAsClean(Phase::Normal, true));
    CHECK(safeMode::exitCountsAsClean(Phase::Normal, false));
    CHECK(safeMode::exitCountsAsClean(Phase::NormalAfterRecovery, false));
}

TEST_CASE("recovery markers stay untouched until startup has made a decision") {
    using Phase = safeMode::RecoveryPhase;
    CHECK(safeMode::blocksRecoveryWrites(Phase::StartupPending, false));
    CHECK(safeMode::blocksRecoveryWrites(Phase::DecisionPending, false));
    CHECK_FALSE(safeMode::blocksRecoveryWrites(Phase::Recovering, false));
    CHECK_FALSE(safeMode::blocksRecoveryWrites(Phase::Normal, false));
    CHECK_FALSE(safeMode::blocksRecoveryWrites(Phase::NormalAfterRecovery, false));
}
