#include <catch2/catch_test_macros.hpp>

#include <set>
#include <string>

#include "GettingStarted.h"

#include <pluginrack/SceneValidator.h>

TEST_CASE("first-run guide only greets a fresh install after startup", "[guide]") {
  using guide::FirstRunDecision;
  // Fresh install, startup resolved: show.
  CHECK(guide::firstRunDecision(/*markerSeen=*/false, /*hasSession=*/false,
                                /*diagnosticRun=*/false, /*safeMode=*/false,
                                /*sessionWritesBlocked=*/false)
        == FirstRunDecision::Show);
  // Marker written: never again automatically.
  CHECK(guide::firstRunDecision(true, false, false, false, false)
        == FirstRunDecision::AlreadySeen);
  // Returning user: suppress and let the caller record the marker.
  CHECK(guide::firstRunDecision(false, true, false, false, false)
        == FirstRunDecision::SuppressExistingSession);
  // Diagnostic run or safe mode: suppress this run without a marker.
  CHECK(guide::firstRunDecision(false, false, true, false, false)
        == FirstRunDecision::SuppressThisRun);
  CHECK(guide::firstRunDecision(false, false, false, true, false)
        == FirstRunDecision::SuppressThisRun);
  // Recovery or its safe-mode dialog is pending: retry once it resolves.
  CHECK(guide::firstRunDecision(false, false, false, false, true)
        == FirstRunDecision::WaitForRecovery);
}

TEST_CASE("diagnostic switches never show the first-run guide", "[guide]") {
  CHECK_FALSE(guide::isDiagnosticRun({}));
  for (const char* flag : {"--screenshot", "--recall-probe", "--list-devices",
                           "--list-plugins", "--scan-plugin", "--plugin-host",
                           "--plugin-ui-host", "--clear-blocked-plugins",
                           "--test-crash-report", "--test-add", "--test-load-save"}) {
    INFO(flag);
    CHECK(guide::isDiagnosticRun({flag}));
  }
  // Any future gated test switch is covered by the prefix.
  CHECK(guide::isDiagnosticRun({"--test-something-new"}));
  // Normal and safe-mode launches are not diagnostic runs.
  CHECK_FALSE(guide::isDiagnosticRun({"--safe-mode"}));
  CHECK_FALSE(guide::isDiagnosticRun({"--in-process-dsp", "--staged-recall"}));
}

TEST_CASE("every guide topic has a title and content", "[guide]") {
  std::set<std::string> titles;
  for (const auto topic : guide::topics()) {
    const std::string title = guide::topicTitle(topic);
    CHECK_FALSE(title.empty());
    CHECK(titles.insert(title).second);
  }
  CHECK(guide::topics().size() == 4);

  const auto sections = guide::gettingStartedSections();
  REQUIRE_FALSE(sections.empty());
  for (const auto& section : sections) {
    CHECK_FALSE(section.heading.empty());
    CHECK_FALSE(section.lines.empty());
    for (const auto& line : section.lines) CHECK_FALSE(line.empty());
  }
  CHECK_FALSE(std::string(guide::firstRunIntro()).empty());

  CHECK_FALSE(guide::shortcuts().empty());
  CHECK_FALSE(std::string(guide::shortcutsNote()).empty());
  CHECK_FALSE(guide::compatibility().empty());
  CHECK(guide::exampleRigs().size() >= 2);
}

TEST_CASE("shortcut reference lists each key once", "[guide]") {
  std::set<std::string> keys;
  for (const auto& shortcut : guide::shortcuts()) {
    CHECK_FALSE(shortcut.keys.empty());
    CHECK_FALSE(shortcut.action.empty());
    CHECK(keys.insert(shortcut.keys).second);
  }
}

TEST_CASE("compatibility reference separates verified from unknown", "[guide]") {
  bool verified = false;
  bool unknown = false;
  std::set<std::string> items;
  for (const auto& entry : guide::compatibility()) {
    CHECK_FALSE(entry.item.empty());
    CHECK_FALSE(entry.note.empty());
    CHECK(items.insert(entry.item).second);
    verified = verified || entry.support == guide::Support::Verified;
    unknown = unknown || entry.support == guide::Support::Unknown;
  }
  CHECK(verified);
  CHECK(unknown);
  CHECK(std::string(guide::supportLabel(guide::Support::Verified)) == "Verified");
  CHECK(std::string(guide::supportLabel(guide::Support::Unknown)) == "Unknown");
}

TEST_CASE("example rigs are valid and start silent", "[guide]") {
  std::set<std::string> names;
  for (const auto& example : guide::exampleRigs()) {
    INFO(example.name);
    CHECK_FALSE(example.name.empty());
    CHECK(names.insert(example.name).second);
    CHECK_FALSE(example.summary.empty());
    CHECK(pluginrack::validate(example.scene).empty());
    REQUIRE_FALSE(example.scene.channels.empty());
    REQUIRE_FALSE(example.scene.outputs.empty());
    for (const auto& output : example.scene.outputs) {
      CHECK(output.muted); // nothing is heard until the user unmutes one
    }
    for (const auto& channel : example.scene.channels) {
      CHECK(channel.inserts.empty()); // no plugin state, no missing plugins
      CHECK_FALSE(channel.soloed);
      CHECK_FALSE(channel.muted);
    }
  }
}

TEST_CASE("examples always confirm and never overlap a restore", "[guide]") {
  using guide::ExampleRequest;
  CHECK(guide::exampleRequest(/*isController=*/true, /*sessionWritesBlocked=*/false,
                              /*sceneLoading=*/false)
        == ExampleRequest::RefuseController);
  CHECK(guide::exampleRequest(true, true, true) == ExampleRequest::RefuseController);
  // Safe mode and pending recovery block session writes: refuse with a reason.
  CHECK(guide::exampleRequest(false, true, false) == ExampleRequest::RefuseWriteBlocked);
  CHECK(guide::exampleRequest(false, true, true) == ExampleRequest::RefuseWriteBlocked);
  CHECK(guide::exampleRequest(false, false, true) == ExampleRequest::RefuseLoading);
  // An idle main window still only gets a confirmation, never a direct load.
  CHECK(guide::exampleRequest(false, false, false) == ExampleRequest::Confirm);
}

TEST_CASE("a cancelled example restore keeps the session identity", "[guide]") {
  // Only a committed restore replaces the save identity; a cancel leaves the
  // rig, snapshots, dirty state and undo entry alone (pinned by the
  // SessionUndoSlot tests in the app suite).
  CHECK_FALSE(guide::exampleReplacedRig("Scene recall cancelled."));
  CHECK(guide::exampleReplacedRig("")); // committed
  CHECK(guide::exampleReplacedRig("a plugin could not be restored")); // committed with errors
}
