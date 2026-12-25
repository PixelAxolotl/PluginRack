// Focused safe-mode checks: plugin entry points refuse without spawning or
// loading third-party code, scene restore keeps inserts without plugins, and
// session writers refuse before touching disk.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"
#include "PluginHost.h"
#include "PluginProcessHost.h"
#include "PluginUiHostClient.h"
#include "SafeMode.h"
#include "SceneBridge.h"

#include <pluginrack/SceneDocument.h>

namespace {

struct SafeModeReset {
    ~SafeModeReset() { safeMode::setEnabledForSession(false); }
};

juce::File missingPluginFile() {
    return juce::File::getSpecialLocation(juce::File::tempDirectory)
        .getChildFile("pluginrack-safe-mode-missing.vst3");
}

pluginrack::SceneDocument emptyDocument() {
    pluginrack::SceneDocument document;
    document.name = "Safe";
    document.base.name = "Default";
    return document;
}

} // namespace

TEST_CASE("safe mode blocks plugin scan and load entry points") {
    SafeModeReset reset;
    safeMode::setEnabledForSession(false);
    const auto file = missingPluginFile();
    const auto allowedError = juce::String("The selected VST3 does not exist.");

    juce::String error;
    CHECK(PluginHost::scanFile(file, error).isEmpty());
    CHECK(error == allowedError);

    safeMode::setEnabledForSession(true);
    error.clear();
    CHECK(PluginHost::scanFile(file, error).isEmpty());
    CHECK(error == safeMode::kPluginBlockedMessage);
    error.clear();
    CHECK(PluginHost::scanFileInProcess(file, error).isEmpty());
    CHECK(error == safeMode::kPluginBlockedMessage);

    PluginHost host;
    CHECK(host.loadPlugin(file).contains("Safe mode"));
    CHECK(host.loadPlugin(file).contains("this session"));
    CHECK_FALSE(host.loadChildHost(file, 0, {}, 48000.0, 256, 100, error));
    CHECK(error == safeMode::kPluginBlockedMessage);
    CHECK(host.createEditorForDock() == nullptr);
    error.clear();
    CHECK_FALSE(host.beginStartUiHost({}, nullptr, 100, error));
    CHECK(error == safeMode::kEditorBlockedMessage);

    PluginProcessHost processHost;
    error.clear();
    CHECK_FALSE(processHost.start(file, 0, 48000.0, 256, error));
    CHECK(error == safeMode::kPluginBlockedMessage);

    PluginUiHostClient uiClient;
    error.clear();
    CHECK_FALSE(uiClient.beginStart(file, 0, {}, {}, nullptr, 100, error));
    CHECK(error == safeMode::kEditorBlockedMessage);
}

TEST_CASE("safe mode restores a scene without instantiating its plugins") {
    SafeModeReset reset;
    AudioEngine engine;
    auto scene = engine.makeScene(false);
    REQUIRE(!scene.channels.empty());
    const auto path = missingPluginFile().getFullPathName();
    pluginrack::InsertSlot slot;
    slot.id = 7;
    slot.pluginPath = path.toStdString();
    slot.pluginName = "Missing";
    slot.pluginUniqueId = 1234;
    slot.pluginState = "c2F2ZWQ=";
    scene.channels.front().inserts.push_back(slot);
    scene.channels.front().chain.insert(
        scene.channels.front().chain.begin(),
        {pluginrack::ChainItemType::Insert, slot.id});

    safeMode::setEnabledForSession(false);
    const auto normalError = engine.restoreScene(scene, false);
    CHECK(normalError.contains("does not exist"));
    CHECK(normalError.isNotEmpty());
    CHECK(engine.getChannels().front()->inserts.size() == 1);
    CHECK_FALSE(engine.getChannels().front()->inserts.front()->pluginHost.hasPlugin());

    safeMode::setEnabledForSession(true);
    const auto safeError = engine.restoreScene(scene, false);
    CHECK(safeError.isEmpty());
    REQUIRE(engine.getChannels().front()->inserts.size() == 1);
    const auto& insert = *engine.getChannels().front()->inserts.front();
    CHECK(insert.pluginPath == path);
    CHECK(insert.savedPluginState == "c2F2ZWQ=");
    CHECK_FALSE(insert.pluginHost.hasPlugin());
}

TEST_CASE("safe mode refuses session writes before touching disk") {
    SafeModeReset reset;
    safeMode::setEnabledForSession(true);

    auto document = emptyDocument();
    const auto documentError = SceneBridge::saveDocumentNamed(document, "SafeModeMustNotWrite");
    CHECK(documentError == safeMode::kWriteBlockedMessage);
    CHECK(SceneBridge::saveDocumentLast(document) == safeMode::kWriteBlockedMessage);
    CHECK(SceneBridge::save(document.base) == safeMode::kWriteBlockedMessage);
    CHECK(SceneBridge::saveNamed(document.base, "SafeModeMustNotWrite")
          == safeMode::kWriteBlockedMessage);
    CHECK(SceneBridge::saveLast(document.base) == safeMode::kWriteBlockedMessage);
    CHECK_FALSE(SceneBridge::deleteSave("SafeModeMustNotWrite"));
    CHECK(SceneBridge::renameSave("SafeModeMustNotWrite", "Other")
          == safeMode::kWriteBlockedMessage);
    CHECK(SceneBridge::quarantineCrashedAutosave() == juce::File());
    CHECK(SceneBridge::takeSaveFailureNote().isEmpty());
    // Crash-recovery marker and note writers are no-ops in safe mode.
    SceneBridge::writeCleanExitMarker();
    SceneBridge::writeRestoreAttemptMarker();
    SceneBridge::clearRestoreAttemptMarker();
    SceneBridge::writeSaveFailureNote("must not write");
    // Read-only naming validation still works.
    juce::String clean;
    CHECK(SceneBridge::checkSaveName("Mix", clean).isEmpty());
    CHECK(clean == "Mix");
}
