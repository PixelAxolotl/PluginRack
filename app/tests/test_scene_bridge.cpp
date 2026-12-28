// Task 6 port of the save/load validation pins. SceneBridge::load must
// validate what it reads, not just what it writes: a file that parses but
// fails validation (or exceeds the size bound) is refused instead of
// reaching restoreScene(). Save names keep the reserved-device and length
// rules at the public checkSaveName boundary.

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include <JuceHeader.h>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
#endif

#include "SceneBridge.h"
#include "AppPaths.h"

#include <pluginrack/SceneCodec.h>
#include <pluginrack/SceneDocument.h>
#include <pluginrack/SceneLimits.h>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace {

pluginrack::Scene oneChannelSession() {
    pluginrack::Scene session;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch";
    session.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    session.outputs.push_back(output);
    return session;
}

juce::File writeTempFile(const std::string& name, const std::string& text) {
    auto file = juce::File::getSpecialLocation(juce::File::tempDirectory)
                    .getChildFile(name + ".json");
    file.deleteFile();
    REQUIRE(file.replaceWithText(text));
    return file;
}

juce::File makeTempScenesDir(const std::string& name) {
    auto dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                   .getChildFile("pluginrack-scene-bridge-" + name);
    dir.deleteRecursively();
    REQUIRE(dir.createDirectory().wasOk());
    return dir;
}

pluginrack::SceneDocument sessionDocument(float gainDb) {
    pluginrack::SceneDocument document;
    document.base = oneChannelSession();
    pluginrack::Scene mix = document.base;
    mix.channels[0].gainDb = gainDb;
    document.scenes.push_back(mix);
    document.defaultScene = 0;
    document.activeScene = 0;
    return document;
}

void writeFileAt(const juce::File& file, const std::string& text, juce::Time when) {
    REQUIRE(file.replaceWithText(text));
    REQUIRE(file.setLastModificationTime(when));
}

#if JUCE_WINDOWS
// Default lock denies moving and copying; allowRead lets a copy read the
// file while still denying its deletion/rename.
struct LockedFile {
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit LockedFile(const juce::File& file, bool allowRead = false) {
        const DWORD access = allowRead ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
        const DWORD share = allowRead ? FILE_SHARE_READ : 0;
        handle = ::CreateFileW(file.getFullPathName().toWideCharPointer(), access, share,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    ~LockedFile() {
        if (handle != INVALID_HANDLE_VALUE) ::CloseHandle(handle);
    }
    bool ok() const { return handle != INVALID_HANDLE_VALUE; }
};
#endif

pluginrack::SceneDocument oneChannelDocument(float gainDb) {
    pluginrack::SceneDocument document;
    document.base = oneChannelSession();
    document.base.channels[0].gainDb = gainDb;
    return document;
}

enum class DocumentSaveKind { named, last };

juce::File documentSaveFile(DocumentSaveKind kind) {
    return kind == DocumentSaveKind::named
        ? SceneBridge::getSaveFile("history_retention")
        : SceneBridge::getScenesDirectory().getChildFile("last.json");
}

juce::String saveDocument(DocumentSaveKind kind,
                          const pluginrack::SceneDocument& document) {
    return kind == DocumentSaveKind::named
        ? SceneBridge::saveDocumentNamed(document, "history_retention")
        : SceneBridge::saveDocumentLast(document);
}

struct ScopedDocumentSaveFiles {
    explicit ScopedDocumentSaveFiles(DocumentSaveKind kind)
        : primary(documentSaveFile(kind)) {
        primary.getParentDirectory().createDirectory();
        clear();
    }
    ~ScopedDocumentSaveFiles() { clear(); }

    void clear() const {
        for (const auto& entry : primary.getParentDirectory().findChildFiles(
                 juce::File::findFilesAndDirectories, false, primary.getFileName() + "*"))
            entry.deleteRecursively();
    }

    juce::File primary;
};

#if JUCE_WINDOWS
struct DenyShareFileHandle {
    explicit DenyShareFileHandle(const juce::File& file)
        : handle(CreateFileW(file.getFullPathName().toWideCharPointer(), GENERIC_READ, 0,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~DenyShareFileHandle() {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
    bool isOpen() const { return handle != INVALID_HANDLE_VALUE; }
    HANDLE handle = INVALID_HANDLE_VALUE;
};
#endif

} // namespace

TEST_CASE("app tests keep scene and crash files out of the user's PluginRack folder") {
    const auto live = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
                          .getChildFile("PluginRack");
    REQUIRE(appPaths::dataRoot() != live);
    REQUIRE_FALSE(appPaths::dataRoot().isAChildOf(live));
    REQUIRE(appPaths::file("logs").isAChildOf(appPaths::dataRoot()));
}

TEST_CASE("soak profiles must be single generated names under temp") {
    const juce::String id = "PluginRack-soak-0123456789abcdef0123456789abcdef";
    REQUIRE(appPaths::validSoakProfile(id));
    REQUIRE_FALSE(appPaths::validSoakProfile("../" + id));
    REQUIRE_FALSE(appPaths::validSoakProfile("PluginRack"));
    REQUIRE_FALSE(appPaths::validSoakProfile(id.dropLastCharacters(1) + "/"));
    juce::PropertiesFile::Options options;
    options.applicationName = "PluginRack";
    options.filenameSuffix = ".settings";
    options.folderName = appPaths::dataRoot().getFullPathName();
    REQUIRE(options.getDefaultFile() == appPaths::file("PluginRack.settings"));
}

TEST_CASE("a saved session loads back through validation") {
    pluginrack::SceneDocument document;
    document.base = oneChannelSession();
    // A stored mix: loading must apply the Default scene, not just the base.
    pluginrack::Scene mix = oneChannelSession();
    mix.channels[0].gainDb = 6.0f;
    document.scenes.push_back(mix);
    const auto json = pluginrack::toJson(document);
    auto file = writeTempFile("scene_bridge_valid", json);

    juce::String error;
    const auto loaded = SceneBridge::load(file, error);
    file.deleteFile();

    REQUIRE(loaded.has_value());
    CHECK(error.isEmpty());
    CHECK(loaded->channels.size() == 1);
    CHECK(loaded->outputs.size() == 1);
    CHECK(loaded->channels[0].gainDb == 6.0f);
}

TEST_CASE("unloadable saves are refused before they reach the engine") {
    // Parses as JSON but fails validation: 40 outputs over the cap.
    pluginrack::SceneDocument tooWide;
    tooWide.base = oneChannelSession();
    for (std::uint32_t id = 2; id <= 40; ++id) {
        pluginrack::Output output;
        output.id = id;
        tooWide.base.outputs.push_back(output);
    }
    REQUIRE(tooWide.base.outputs.size() == 40);
    auto wideFile = writeTempFile("scene_bridge_wide", pluginrack::toJson(tooWide));
    juce::String wideError;
    CHECK_FALSE(SceneBridge::load(wideFile, wideError).has_value());
    CHECK(wideError.isNotEmpty());
    wideFile.deleteFile();

    // Not JSON at all.
    auto garbageFile = writeTempFile("scene_bridge_garbage", "not a session {{{");
    juce::String garbageError;
    CHECK_FALSE(SceneBridge::load(garbageFile, garbageError).has_value());
    CHECK(garbageError.isNotEmpty());
    garbageFile.deleteFile();

    // Valid but over the size bound (trailing whitespace still parses, so
    // only the bound can refuse it).
    pluginrack::SceneDocument document;
    document.base = oneChannelSession();
    std::string padded = pluginrack::toJson(document);
    padded.append(static_cast<std::size_t>(pluginrack::kMaxSceneDocumentBytes) + 1
                      - padded.size(),
                  ' ');
    auto bigFile = writeTempFile("scene_bridge_big", padded);
    REQUIRE(bigFile.getSize() > pluginrack::kMaxSceneDocumentBytes);
    juce::String bigError;
    CHECK_FALSE(SceneBridge::load(bigFile, bigError).has_value());
    CHECK(bigError.isNotEmpty());
    bigFile.deleteFile();
}

TEST_CASE("save names reject Windows devices and excessive lengths") {
    juce::String clean;
    CHECK(SceneBridge::checkSaveName("Mix", clean).isEmpty());
    CHECK(clean == "Mix");
    CHECK(SceneBridge::checkSaveName("com1", clean).contains("reserved"));
    CHECK(SceneBridge::checkSaveName(std::string(65, 'x'), clean).contains("64"));
    CHECK(SceneBridge::checkSaveName("", clean).isNotEmpty());
}

TEST_CASE("a failed crash recovery sets aside each failing autosave once and keeps the backup") {
    auto dir = makeTempScenesDir("failed-recovery-twice");
    const auto now = juce::Time::getCurrentTime();
    writeFileAt(SceneBridge::getCleanExitMarkerFile(dir), "clean",
                now - juce::RelativeTime::seconds(120));
    auto last = dir.getChildFile("last.json");
    writeFileAt(last, "not a session {{{", now - juce::RelativeTime::seconds(60));
    auto backup = dir.getChildFile("last.json.bak");
    writeFileAt(backup, "also not a session", now - juce::RelativeTime::seconds(50));
    REQUIRE(SceneBridge::hasUncleanAutosave(dir));

    // First attempt fails on the primary autosave. Only that candidate moves
    // aside; the older generation stays as the backup.
    auto first = SceneBridge::beginStartupRecovery(dir);
    CHECK(first.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    CHECK(SceneBridge::hasRestoreAttemptMarker(dir));
    const auto failed = SceneBridge::loadCrashedSession(dir);
    CHECK_FALSE(failed.scene.has_value());
    CHECK(failed.error.isNotEmpty());
    const auto setAside = SceneBridge::finishRestoreAttempt(false, dir);
    REQUIRE(setAside.existsAsFile());
    CHECK(setAside.getFileName().startsWith("last-crashed-"));
    CHECK(setAside.getFileName().endsWith("-last.json"));
    CHECK(setAside.loadFileAsString().toStdString() == "not a session {{{");
    CHECK_FALSE(last.existsAsFile());
    REQUIRE(backup.existsAsFile());
    CHECK(backup.loadFileAsString().toStdString() == "also not a session");
    CHECK_FALSE(SceneBridge::hasRestoreAttemptMarker(dir));

    // The next launch attempts the preserved backup, which fails too and is
    // set aside the same way; the launch after that starts normally.
    auto second = SceneBridge::beginStartupRecovery(dir);
    CHECK(second.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto secondFailed = SceneBridge::loadCrashedSession(dir);
    CHECK_FALSE(secondFailed.scene.has_value());
    const auto secondSetAside = SceneBridge::finishRestoreAttempt(false, dir);
    REQUIRE(secondSetAside.existsAsFile());
    CHECK(secondSetAside.getFileName().endsWith("-last.json.bak"));
    CHECK(secondSetAside.loadFileAsString().toStdString() == "also not a session");
    CHECK_FALSE(backup.existsAsFile());

    const auto third = SceneBridge::beginStartupRecovery(dir);
    CHECK(third.action == SceneBridge::StartupRecovery::Action::StartNormal);
    CHECK_FALSE(SceneBridge::hasRestoreAttemptMarker(dir));
    CHECK(dir.findChildFiles(juce::File::findFiles, false, "last-crashed-*").size() == 2);
    dir.deleteRecursively();
}

TEST_CASE("a restore that died mid-load is set aside on the next launch and keeps the backup") {
    auto dir = makeTempScenesDir("restore-died");
    const auto now = juce::Time::getCurrentTime();
    writeFileAt(SceneBridge::getCleanExitMarkerFile(dir), "clean",
                now - juce::RelativeTime::seconds(120));
    auto last = dir.getChildFile("last.json");
    const auto lastText = pluginrack::toJson(sessionDocument(-3.0f));
    writeFileAt(last, lastText, now - juce::RelativeTime::seconds(60));
    auto backup = dir.getChildFile("last.json.bak");
    const auto backupText = pluginrack::toJson(sessionDocument(-6.0f));
    writeFileAt(backup, backupText, now - juce::RelativeTime::seconds(50));

    // The first launch opens an attempt and crashes before closing it.
    auto first = SceneBridge::beginStartupRecovery(dir);
    REQUIRE(first.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    REQUIRE(SceneBridge::hasRestoreAttemptMarker(dir));

    // The next launch sets the failing autosave aside, keeps the backup, and
    // starts with the backup still available as the normal fallback.
    auto second = SceneBridge::beginStartupRecovery(dir);
    CHECK(second.action == SceneBridge::StartupRecovery::Action::SetAsideFailed);
    REQUIRE(second.quarantined.existsAsFile());
    CHECK(second.quarantined.loadFileAsString().toStdString() == lastText);
    CHECK_FALSE(last.existsAsFile());
    REQUIRE(backup.existsAsFile());
    CHECK(backup.loadFileAsString().toStdString() == backupText);
    CHECK_FALSE(SceneBridge::hasRestoreAttemptMarker(dir));
    juce::String error;
    const auto fallback = SceneBridge::loadLast(error, dir);
    REQUIRE(fallback.has_value());
    CHECK(fallback->channels[0].gainDb == -6.0f);

    // A crash after that normal start attempts the backup through the guarded
    // path; a successful restore closes its attempt again.
    auto third = SceneBridge::beginStartupRecovery(dir);
    CHECK(third.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto restored = SceneBridge::loadCrashedSession(dir);
    REQUIRE(restored.scene.has_value());
    CHECK(restored.scene->channels[0].gainDb == -6.0f);
    SceneBridge::finishRestoreAttempt(true, dir);
    CHECK_FALSE(SceneBridge::hasRestoreAttemptMarker(dir));
    dir.deleteRecursively();
}

TEST_CASE("a successful restore closes its attempt so a later crash recovers") {
    auto dir = makeTempScenesDir("restore-then-crash");
    const auto now = juce::Time::getCurrentTime();
    writeFileAt(SceneBridge::getCleanExitMarkerFile(dir), "clean",
                now - juce::RelativeTime::seconds(120));
    auto last = dir.getChildFile("last.json");
    writeFileAt(last, pluginrack::toJson(sessionDocument(-3.0f)),
                now - juce::RelativeTime::seconds(60));
    auto backup = dir.getChildFile("last.json.bak");
    writeFileAt(backup, pluginrack::toJson(sessionDocument(-9.0f)),
                now - juce::RelativeTime::seconds(90));

    auto first = SceneBridge::beginStartupRecovery(dir);
    REQUIRE(first.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto restored = SceneBridge::loadCrashedSession(dir);
    REQUIRE(restored.scene.has_value());
    CHECK(restored.scene->channels[0].gainDb == -3.0f);

    // Completion closes the attempt; the backup is untouched by success.
    const auto done = SceneBridge::finishRestoreAttempt(true, dir);
    CHECK_FALSE(done.existsAsFile());
    CHECK_FALSE(SceneBridge::hasRestoreAttemptMarker(dir));
    REQUIRE(last.existsAsFile());
    REQUIRE(backup.existsAsFile());

    // Later work autosaves over last.json and the app crashes; that is a new
    // crash and must still recover instead of setting the autosave aside.
    writeFileAt(last, pluginrack::toJson(sessionDocument(4.0f)),
                now - juce::RelativeTime::seconds(10));
    auto later = SceneBridge::beginStartupRecovery(dir);
    CHECK(later.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto laterRestored = SceneBridge::loadCrashedSession(dir);
    REQUIRE(laterRestored.scene.has_value());
    CHECK(laterRestored.scene->channels[0].gainDb == 4.0f);
    SceneBridge::finishRestoreAttempt(true, dir);
    dir.deleteRecursively();
}

TEST_CASE("crash recovery falls back to the backup and keeps its save identity") {
    auto dir = makeTempScenesDir("backup-fallback");
    const auto now = juce::Time::getCurrentTime();
    writeFileAt(SceneBridge::getCleanExitMarkerFile(dir), "clean",
                now - juce::RelativeTime::seconds(120));
    auto last = dir.getChildFile("last.json");
    writeFileAt(last, "damaged", now - juce::RelativeTime::seconds(60));
    auto backup = dir.getChildFile("last.json.bak");
    auto backupDoc = sessionDocument(-6.0f);
    backupDoc.sourceSave = "Mix A";
    writeFileAt(backup, pluginrack::toJson(backupDoc), now - juce::RelativeTime::seconds(50));
    writeFileAt(dir.getChildFile("Mix A.json"), pluginrack::toJson(sessionDocument(-1.0f)),
                now - juce::RelativeTime::seconds(200));

    auto plan = SceneBridge::beginStartupRecovery(dir);
    REQUIRE(plan.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto restored = SceneBridge::loadCrashedSession(dir);
    REQUIRE(restored.scene.has_value());
    CHECK(restored.scene->channels[0].gainDb == -6.0f);
    CHECK(restored.sourceSave == "Mix A");
    SceneBridge::finishRestoreAttempt(true, dir);
    CHECK_FALSE(SceneBridge::hasRestoreAttemptMarker(dir));
    REQUIRE(backup.existsAsFile());
    dir.deleteRecursively();
}

TEST_CASE("a healthy restore attempt still loads its selected autosave document") {
    auto dir = makeTempScenesDir("healthy-restore-document");
    const auto now = juce::Time::getCurrentTime();
    writeFileAt(SceneBridge::getCleanExitMarkerFile(dir), "clean",
                now - juce::RelativeTime::seconds(120));
    auto last = dir.getChildFile("last.json");
    writeFileAt(last, pluginrack::toJson(sessionDocument(-3.0f)),
                now - juce::RelativeTime::seconds(60));
    auto backup = dir.getChildFile("last.json.bak");
    writeFileAt(backup, pluginrack::toJson(sessionDocument(-9.0f)),
                now - juce::RelativeTime::seconds(50));

    auto plan = SceneBridge::beginStartupRecovery(dir);
    REQUIRE(plan.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto restored = SceneBridge::loadCrashedSession(dir);
    REQUIRE(restored.scene.has_value());
    CHECK(restored.scene->channels[0].gainDb == -3.0f);

    // The attempt is open and its candidate recorded, but the candidate is
    // not blocked: the markup snapshots must come from the same autosave.
    CHECK(SceneBridge::hasRestoreAttemptMarker(dir));
    juce::String error;
    const auto document = SceneBridge::loadDocumentLast(error, dir);
    REQUIRE(document.has_value());
    REQUIRE(document->scenes.size() == 1);
    CHECK(document->scenes[0].channels[0].gainDb == -3.0f);
    const auto scene = SceneBridge::loadLast(error, dir);
    REQUIRE(scene.has_value());
    CHECK(scene->channels[0].gainDb == -3.0f);
    SceneBridge::finishRestoreAttempt(true, dir);
    dir.deleteRecursively();
}

TEST_CASE("quarantine keeps the candidate when a copy is made but deleting the original fails") {
#if JUCE_WINDOWS
    auto dir = makeTempScenesDir("quarantine-copy-delete-fails");
    const auto now = juce::Time::getCurrentTime();
    writeFileAt(SceneBridge::getCleanExitMarkerFile(dir), "clean",
                now - juce::RelativeTime::seconds(120));
    auto last = dir.getChildFile("last.json");
    writeFileAt(last, pluginrack::toJson(sessionDocument(-3.0f)),
                now - juce::RelativeTime::seconds(60));
    auto backup = dir.getChildFile("last.json.bak");
    writeFileAt(backup, pluginrack::toJson(sessionDocument(-9.0f)),
                now - juce::RelativeTime::seconds(200));

    auto plan = SceneBridge::beginStartupRecovery(dir);
    REQUIRE(plan.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto restored = SceneBridge::loadCrashedSession(dir);
    REQUIRE(restored.scene.has_value());
    CHECK(restored.scene->channels[0].gainDb == -3.0f);

    {
        LockedFile lock(last, /*allowRead=*/true);
        REQUIRE(lock.ok());
        const auto quarantined = SceneBridge::finishRestoreAttempt(false, dir);
        CHECK_FALSE(quarantined.existsAsFile());
        // A copy was written, but the source remains, so the candidate stays
        // recorded and blocked instead of being cleared.
        REQUIRE(last.existsAsFile());
        CHECK(dir.findChildFiles(juce::File::findFiles, false, "last-crashed-*-last.json").size()
              == 1);
        CHECK(SceneBridge::hasRestoreAttemptMarker(dir));
        REQUIRE(backup.existsAsFile());

        juce::String error;
        const auto scene = SceneBridge::loadLast(error, dir);
        REQUIRE(scene.has_value());
        CHECK(scene->channels[0].gainDb == -9.0f);
        const auto document = SceneBridge::loadDocumentLast(error, dir);
        REQUIRE(document.has_value());
        REQUIRE(document->scenes.size() == 1);
        CHECK(document->scenes[0].channels[0].gainDb == -9.0f);
        const auto blockedPlan = SceneBridge::beginStartupRecovery(dir);
        CHECK(blockedPlan.action == SceneBridge::StartupRecovery::Action::SetAsideFailed);
        CHECK(last.existsAsFile());
        CHECK(SceneBridge::hasRestoreAttemptMarker(dir));
    }

    // Once the original can be removed the set-aside succeeds and clears the
    // attempt, leaving the backup in place.
    const auto recoveredPlan = SceneBridge::beginStartupRecovery(dir);
    CHECK(recoveredPlan.action == SceneBridge::StartupRecovery::Action::SetAsideFailed);
    REQUIRE(recoveredPlan.quarantined.existsAsFile());
    CHECK_FALSE(last.existsAsFile());
    REQUIRE(backup.existsAsFile());
    CHECK_FALSE(SceneBridge::hasRestoreAttemptMarker(dir));
    const auto next = SceneBridge::beginStartupRecovery(dir);
    CHECK(next.action == SceneBridge::StartupRecovery::Action::StartNormal);
    dir.deleteRecursively();
#endif
}

TEST_CASE("quarantine moves the selected backup after a corrupt primary, not an unrelated file") {
    auto dir = makeTempScenesDir("quarantine-selected-backup");
    const auto now = juce::Time::getCurrentTime();
    writeFileAt(SceneBridge::getCleanExitMarkerFile(dir), "clean",
                now - juce::RelativeTime::seconds(120));
    auto last = dir.getChildFile("last.json");
    writeFileAt(last, "damaged", now - juce::RelativeTime::seconds(60));
    auto backup = dir.getChildFile("last.json.bak");
    writeFileAt(backup, pluginrack::toJson(sessionDocument(-6.0f)),
                now - juce::RelativeTime::seconds(50));

    auto plan = SceneBridge::beginStartupRecovery(dir);
    REQUIRE(plan.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto restored = SceneBridge::loadCrashedSession(dir);
    REQUIRE(restored.scene.has_value());
    CHECK(restored.scene->channels[0].gainDb == -6.0f);

    // The backup supplied the restored session, so a failed restore sets the
    // backup aside and leaves the damaged primary for its own set-aside.
    const auto setAside = SceneBridge::finishRestoreAttempt(false, dir);
    REQUIRE(setAside.existsAsFile());
    CHECK(setAside.getFileName().endsWith("-last.json.bak"));
    CHECK_FALSE(backup.existsAsFile());
    CHECK(last.existsAsFile());

    // The damaged primary is set aside on the next failed recovery; the moved
    // backup copy stays recoverable.
    auto second = SceneBridge::beginStartupRecovery(dir);
    REQUIRE(second.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto failed = SceneBridge::loadCrashedSession(dir);
    CHECK_FALSE(failed.scene.has_value());
    const auto secondSetAside = SceneBridge::finishRestoreAttempt(false, dir);
    REQUIRE(secondSetAside.existsAsFile());
    CHECK(secondSetAside.getFileName().endsWith("-last.json"));
    CHECK_FALSE(last.existsAsFile());
    CHECK(setAside.existsAsFile());
    CHECK(dir.findChildFiles(juce::File::findFiles, false, "last-crashed-*").size() == 2);
    dir.deleteRecursively();
}

TEST_CASE("quarantine ignores unsafe recorded names and only trusts autosave candidates") {
    auto dir = makeTempScenesDir("quarantine-marker-safety");
    auto last = dir.getChildFile("last.json");
    auto backup = dir.getChildFile("last.json.bak");
    writeFileAt(last, "primary", juce::Time::getCurrentTime());
    writeFileAt(backup, "backup", juce::Time::getCurrentTime());

    // A marker naming anything outside the candidate list is ignored.
    REQUIRE(dir.getChildFile("restore-candidate.txt").replaceWithText("../last.json.bak"));
    const auto fallback = SceneBridge::quarantineCrashedAutosave(dir);
    REQUIRE(fallback.existsAsFile());
    CHECK(fallback.getFileName().endsWith("-last.json"));
    CHECK_FALSE(last.existsAsFile());
    REQUIRE(backup.existsAsFile());
    CHECK(backup.loadFileAsString().toStdString() == "backup");

    // A valid recorded candidate is the one moved; its neighbour is untouched.
    writeFileAt(last, "primary", juce::Time::getCurrentTime());
    REQUIRE(dir.getChildFile("restore-candidate.txt").replaceWithText("last.json.bak"));
    const auto selected = SceneBridge::quarantineCrashedAutosave(dir);
    REQUIRE(selected.existsAsFile());
    CHECK(selected.getFileName().endsWith("-last.json.bak"));
    CHECK(last.existsAsFile());
    CHECK_FALSE(backup.existsAsFile());
    dir.deleteRecursively();
}

TEST_CASE("a failed quarantine keeps the attempt open and never normal-loads the failing autosave") {
#if JUCE_WINDOWS
    auto dir = makeTempScenesDir("quarantine-failure");
    const auto now = juce::Time::getCurrentTime();
    writeFileAt(SceneBridge::getCleanExitMarkerFile(dir), "clean",
                now - juce::RelativeTime::seconds(120));
    auto last = dir.getChildFile("last.json");
    writeFileAt(last, pluginrack::toJson(sessionDocument(-3.0f)),
                now - juce::RelativeTime::seconds(60));
    auto backup = dir.getChildFile("last.json.bak");
    writeFileAt(backup, pluginrack::toJson(sessionDocument(-9.0f)),
                now - juce::RelativeTime::seconds(200));

    auto plan = SceneBridge::beginStartupRecovery(dir);
    REQUIRE(plan.action == SceneBridge::StartupRecovery::Action::RestoreCrash);
    const auto restored = SceneBridge::loadCrashedSession(dir);
    REQUIRE(restored.scene.has_value());
    CHECK(restored.scene->channels[0].gainDb == -3.0f);

    {
        LockedFile lock(last);
        REQUIRE(lock.ok());
        const auto quarantined = SceneBridge::finishRestoreAttempt(false, dir);
        CHECK_FALSE(quarantined.existsAsFile());
        CHECK(last.existsAsFile());
        REQUIRE(backup.existsAsFile());
        CHECK(SceneBridge::hasRestoreAttemptMarker(dir));

        // The blocked primary is skipped by both normal loaders; the backup
        // remains the fallback.
        juce::String error;
        const auto scene = SceneBridge::loadLast(error, dir);
        REQUIRE(scene.has_value());
        CHECK(scene->channels[0].gainDb == -9.0f);
        const auto document = SceneBridge::loadDocumentLast(error, dir);
        REQUIRE(document.has_value());
        REQUIRE(document->scenes.size() == 1);
        CHECK(document->scenes[0].channels[0].gainDb == -9.0f);

        // The next launch stays in set-aside and never retries the restore.
        const auto blockedPlan = SceneBridge::beginStartupRecovery(dir);
        CHECK(blockedPlan.action == SceneBridge::StartupRecovery::Action::SetAsideFailed);
        CHECK_FALSE(blockedPlan.quarantined.existsAsFile());
        CHECK(last.existsAsFile());
        REQUIRE(backup.existsAsFile());
        CHECK(SceneBridge::hasRestoreAttemptMarker(dir));
        const auto stillNormal = SceneBridge::loadLast(error, dir);
        REQUIRE(stillNormal.has_value());
        CHECK(stillNormal->channels[0].gainDb == -9.0f);
    }

    // Once the file can be moved, the set-aside completes and closes the attempt.
    const auto recoveredPlan = SceneBridge::beginStartupRecovery(dir);
    CHECK(recoveredPlan.action == SceneBridge::StartupRecovery::Action::SetAsideFailed);
    REQUIRE(recoveredPlan.quarantined.existsAsFile());
    CHECK(recoveredPlan.quarantined.getFileName().endsWith("-last.json"));
    CHECK_FALSE(last.existsAsFile());
    REQUIRE(backup.existsAsFile());
    CHECK_FALSE(SceneBridge::hasRestoreAttemptMarker(dir));
    const auto next = SceneBridge::beginStartupRecovery(dir);
    CHECK(next.action == SceneBridge::StartupRecovery::Action::StartNormal);
    juce::String error;
    const auto backupScene = SceneBridge::loadLast(error, dir);
    REQUIRE(backupScene.has_value());
    CHECK(backupScene->channels[0].gainDb == -9.0f);
    dir.deleteRecursively();
#endif
}

TEST_CASE("undo restores the previous save identity and snapshots for named and unnamed sessions") {
    SceneBridge::SessionUndoSlot slot;
    pluginrack::Scene rig = oneChannelSession();
    rig.channels[0].gainDb = 3.0f;

    SceneBridge::SessionUndo named;
    named.scene = rig;
    named.saveName = "Mix A";
    named.scenes.push_back(oneChannelSession());
    named.scenes[0].name = "Default";
    pluginrack::Scene verse = oneChannelSession();
    verse.name = "Verse";
    verse.channels[0].gainDb = -6.0f;
    named.scenes.push_back(verse);
    named.activeScene = 1;
    named.defaultScene = 0;
    named.namedSaveDirty = true;
    slot.commit(std::move(named));

    juce::String saveName = "Mix B";
    std::vector<pluginrack::Scene> scenes(1);
    int activeScene = 0;
    int defaultScene = 0;
    bool dirty = false;
    SceneBridge::applySessionUndo(slot.snapshot(), saveName, scenes, activeScene, defaultScene,
                                  dirty);
    CHECK(saveName == "Mix A");
    REQUIRE(scenes.size() == 2);
    CHECK(scenes[0].name == "Default");
    CHECK(scenes[1].name == "Verse");
    CHECK(scenes[1].channels[0].gainDb == -6.0f);
    CHECK(activeScene == 1);
    CHECK(defaultScene == 0);
    CHECK(dirty);

    // An unnamed session comes back untitled with its Default snapshot, not
    // under the save that was loaded over it.
    SceneBridge::SessionUndo unnamed;
    unnamed.scene = oneChannelSession();
    unnamed.scenes.push_back(oneChannelSession());
    unnamed.scenes[0].name = "Default";
    unnamed.activeScene = 0;
    unnamed.defaultScene = 0;
    unnamed.namedSaveDirty = false;
    slot.commit(std::move(unnamed));

    saveName = "Mix B";
    scenes.assign(1, pluginrack::Scene {});
    activeScene = -1;
    defaultScene = 2;
    dirty = true;
    SceneBridge::applySessionUndo(slot.snapshot(), saveName, scenes, activeScene, defaultScene,
                                  dirty);
    CHECK(saveName.isEmpty());
    REQUIRE(scenes.size() == 1);
    CHECK(scenes[0].name == "Default");
    CHECK(activeScene == 0);
    CHECK(defaultScene == 0);
    CHECK_FALSE(dirty);
}

TEST_CASE("only a restore that ran replaces the rig") {
    // The Saves page gives the rig the new save's name on this answer. Taking a
    // refused load for a finished one pointed Save at a file the rig never came
    // from, and the next Save overwrote it.
    CHECK(SceneBridge::rigWasReplaced({}));
    CHECK(SceneBridge::rigWasReplaced("Some Plugin: the plugin file is missing"));
    CHECK_FALSE(SceneBridge::rigWasReplaced(SceneBridge::kLoadCancelled));
    CHECK_FALSE(SceneBridge::rigWasReplaced(SceneBridge::kRecallCancelled));

    const juce::String refused =
        SceneBridge::kNotStarted + juce::String("Audio is still starting up.");
    CHECK_FALSE(SceneBridge::rigWasReplaced(refused));
    CHECK(SceneBridge::whyNotStarted(refused) == "Audio is still starting up.");
    CHECK(SceneBridge::whyNotStarted(SceneBridge::kLoadCancelled).isEmpty());
    CHECK(SceneBridge::whyNotStarted({}).isEmpty());
}

TEST_CASE("a cancelled restore keeps the previous undo target") {
    SceneBridge::SessionUndoSlot slot;
    REQUIRE_FALSE(slot.available());

    SceneBridge::SessionUndo first;
    first.scene = oneChannelSession();
    first.saveName = "Mix A";
    first.scenes.push_back(oneChannelSession());
    first.scenes[0].name = "Default";
    first.activeScene = 0;
    slot.commit(std::move(first));
    REQUIRE(slot.available());

    SceneBridge::SessionUndo pending;
    pending.scene = oneChannelSession();
    pending.scene.channels[0].gainDb = 9.0f;
    pending.saveName = "Mix B";
    pending.scenes.push_back(pending.scene);
    pending.scenes[0].name = "Default";

    // Until the restore commits, the old undo entry stays active.
    slot.beginRestore(pending);
    CHECK(slot.available());
    CHECK(slot.snapshot().saveName == "Mix A");

    // Cancelled recall and a restore that cannot start both leave it intact.
    CHECK_FALSE(slot.finishRestore(SceneBridge::kRecallCancelled));
    CHECK(slot.snapshot().saveName == "Mix A");
    slot.beginRestore(pending);
    slot.cancelRestore();
    CHECK(slot.snapshot().saveName == "Mix A");

    // A committed restore becomes the new undo target.
    slot.beginRestore(pending);
    CHECK(slot.finishRestore(""));
    REQUIRE(slot.available());
    CHECK(slot.snapshot().saveName == "Mix B");
    CHECK(slot.snapshot().scene.channels[0].gainDb == 9.0f);
}

TEST_CASE("overwriting a save keeps one generation of the original") {
    const auto original = oneChannelSession();
    auto file = writeTempFile("scene_bridge_retain_valid", pluginrack::toJson(original));
    auto backup = file.getSiblingFile(file.getFileName() + ".bak");
    backup.deleteFile();

    auto changed = original;
    changed.channels[0].gainDb = 3.0f;
    CHECK(SceneBridge::save(changed, file).isEmpty());

    REQUIRE(backup.existsAsFile());
    CHECK(backup.loadFileAsString() == juce::String(pluginrack::toJson(original)));
    file.deleteFile();
    backup.deleteFile();
}

TEST_CASE("an unreadable save is set aside before it is overwritten") {
    // Parses as a document but fails validation (no channels), so the old
    // content would previously have been overwritten with no copy at all.
    const std::string broken = R"({"schemaVersion":18,"base":{"channels":[]}})";
    auto file = writeTempFile("scene_bridge_retain_broken", broken);
    auto readable = file.getSiblingFile(file.getFileName() + ".bak");
    auto unreadable = file.getSiblingFile(file.getFileName() + ".unreadable.bak");
    readable.deleteFile();
    unreadable.deleteFile();

    CHECK(SceneBridge::save(oneChannelSession(), file).isEmpty());

    REQUIRE(unreadable.existsAsFile());
    CHECK(unreadable.loadFileAsString() == juce::String(broken));
    CHECK_FALSE(readable.existsAsFile());
    file.deleteFile();
    unreadable.deleteFile();
}

TEST_CASE("document saves rotate a readable generation before overwriting") {
    auto check = [](DocumentSaveKind kind) {
        ScopedDocumentSaveFiles files(kind);
        const auto original = oneChannelDocument(-3.0f);
        const auto changed = oneChannelDocument(3.0f);
        REQUIRE(saveDocument(kind, original).isEmpty());
        CHECK(saveDocument(kind, changed).isEmpty());

        const auto backup =
            files.primary.getSiblingFile(files.primary.getFileName() + ".bak");
        REQUIRE(backup.existsAsFile());
        CHECK(backup.loadFileAsString() == juce::String(pluginrack::toJson(original)));
        CHECK(files.primary.loadFileAsString() ==
              juce::String(pluginrack::toJson(changed)));
    };
    SECTION("named") { check(DocumentSaveKind::named); }
    SECTION("autosave") { check(DocumentSaveKind::last); }
}

TEST_CASE("document saves keep unreadable originals under free numbered backups") {
    const std::string firstBroken =
        R"({"schemaVersion":18,"base":{"channels":[]},"broken":1})";
    const std::string secondBroken =
        R"({"schemaVersion":18,"base":{"channels":[]},"broken":2})";
    auto check = [&](DocumentSaveKind kind) {
        ScopedDocumentSaveFiles files(kind);
        REQUIRE(files.primary.replaceWithText(firstBroken));
        const auto saved = oneChannelDocument(1.0f);
        CHECK(saveDocument(kind, saved).isEmpty());

        const auto firstBackup =
            files.primary.getSiblingFile(files.primary.getFileName() + ".unreadable.bak");
        REQUIRE(firstBackup.existsAsFile());
        CHECK(firstBackup.loadFileAsString() == juce::String(firstBroken));
        CHECK(files.primary.loadFileAsString() == juce::String(pluginrack::toJson(saved)));

        REQUIRE(files.primary.replaceWithText(secondBroken));
        const auto savedAgain = oneChannelDocument(2.0f);
        CHECK(saveDocument(kind, savedAgain).isEmpty());

        const auto secondBackup =
            files.primary.getSiblingFile(files.primary.getFileName() + ".unreadable.2.bak");
        REQUIRE(secondBackup.existsAsFile());
        CHECK(firstBackup.loadFileAsString() == juce::String(firstBroken));
        CHECK(secondBackup.loadFileAsString() == juce::String(secondBroken));
        CHECK(files.primary.loadFileAsString() ==
              juce::String(pluginrack::toJson(savedAgain)));
    };
    SECTION("named") { check(DocumentSaveKind::named); }
    SECTION("autosave") { check(DocumentSaveKind::last); }
}

TEST_CASE("a failed readable rotation keeps the old backup and still saves") {
#if JUCE_WINDOWS
    auto check = [](DocumentSaveKind kind) {
        ScopedDocumentSaveFiles files(kind);
        const auto first = oneChannelDocument(-3.0f);
        const auto second = oneChannelDocument(0.0f);
        const auto third = oneChannelDocument(3.0f);
        REQUIRE(saveDocument(kind, first).isEmpty());
        REQUIRE(saveDocument(kind, second).isEmpty());
        const auto backup =
            files.primary.getSiblingFile(files.primary.getFileName() + ".bak");
        REQUIRE(backup.existsAsFile());

        juce::String error;
        {
            DenyShareFileHandle lock(backup);
            REQUIRE(lock.isOpen());
            error = saveDocument(kind, third);
        }
        CHECK(error.isEmpty());
        CHECK(backup.loadFileAsString() == juce::String(pluginrack::toJson(first)));
        CHECK(files.primary.loadFileAsString() == juce::String(pluginrack::toJson(third)));
        CHECK(files.primary.getParentDirectory()
                  .findChildFiles(juce::File::findFiles, false,
                                  files.primary.getFileName() + ".retain-*")
                  .isEmpty());
    };
    SECTION("named") { check(DocumentSaveKind::named); }
    SECTION("autosave") { check(DocumentSaveKind::last); }
#endif
}

TEST_CASE("an unreadable original that cannot be retained refuses the save") {
#if JUCE_WINDOWS
    const std::string broken =
        R"({"schemaVersion":18,"base":{"channels":[]},"broken":1})";
    auto check = [&](DocumentSaveKind kind) {
        ScopedDocumentSaveFiles files(kind);
        REQUIRE(files.primary.replaceWithText(broken));

        juce::String error;
        {
            DenyShareFileHandle lock(files.primary);
            REQUIRE(lock.isOpen());
            error = saveDocument(kind, oneChannelDocument(1.0f));
        }
        CHECK(error.containsIgnoreCase("retained"));
        CHECK(files.primary.loadFileAsString() == juce::String(broken));
        const auto directory = files.primary.getParentDirectory();
        CHECK_FALSE(directory
                        .getChildFile(files.primary.getFileName() + ".unreadable.bak")
                        .exists());
        CHECK(directory
                  .findChildFiles(juce::File::findFiles, false,
                                  files.primary.getFileName() + ".retain-*")
                  .isEmpty());
    };
    SECTION("named") { check(DocumentSaveKind::named); }
    SECTION("autosave") { check(DocumentSaveKind::last); }
#endif
}
