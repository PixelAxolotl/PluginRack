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
#include "AppPaths.h"

#include <pluginrack/SceneDocument.h>
#include <pluginrack/SceneLimits.h>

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
