// Task 6 port of the save/load validation pins. SceneBridge::load must
// validate what it reads, not just what it writes: a file that parses but
// fails validation (or exceeds the size bound) is refused instead of
// reaching restoreScene(). Save names keep the reserved-device and length
// rules at the public checkSaveName boundary.

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include <JuceHeader.h>

#include "SceneBridge.h"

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
