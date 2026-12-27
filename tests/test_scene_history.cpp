// Historical save compatibility: one labelled fixture per scene generation
// from the tags v1.2.0-beta through v2.3.0-beta (1.2.1 and 2.0.0 both wrote
// schema 5, so they share the first fixture). Every fixture is synthetic and
// carries no user data; the reader must still open it and the writer must
// upgrade it in memory.

#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <iterator>
#include <string>

#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneDocument.h"

namespace {

std::string readFixture(const std::string& name) {
    const std::string path = std::string(PLUGINRACK_FIXTURES_DIR) + "/" + name;
    std::ifstream input(path, std::ios::binary);
    REQUIRE(input.good());
    return std::string(std::istreambuf_iterator<char>(input),
                       std::istreambuf_iterator<char>());
}

// The full path SceneBridge uses: parse the document, normalize the scene list
// and validate it as it would be recalled.
pluginrack::SceneDocument loadAndNormalize(const std::string& name) {
    auto loaded = pluginrack::fromJsonDocument(readFixture(name));
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.document.has_value());
    pluginrack::normalizeDocumentScenes(*loaded.document, false);
    const auto errors = pluginrack::validateDocument(*loaded.document);
    for (const auto& error : errors) INFO(error.message);
    REQUIRE(errors.empty());
    return std::move(*loaded.document);
}

} // namespace

TEST_CASE("schema 5 save from v1.2.0 through v2.0.0 keeps devices and plugins") {
    auto loaded = pluginrack::fromJsonDocument(
        readFixture("v1.2.0-thru-v2.0.0-schema5-session.json"));
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.document.has_value());
    const pluginrack::Scene& base = loaded.document->base;
    REQUIRE(base.schemaVersion == 5);

    REQUIRE(base.channels.size() == 2);
    CHECK(base.channels[0].sourceDeviceId == "wasapi-input-1");
    CHECK(base.channels[0].inputChannels == std::vector<int>{0});
    CHECK(base.channels[1].sourceKind == pluginrack::SourceKind::SystemLoopback);
    CHECK(base.channels[1].inputChannels == std::vector<int>{2, 3});

    REQUIRE(base.channels[0].inserts.size() == 1);
    CHECK(base.channels[0].inserts[0].pluginName == "Pro-Q 3");
    CHECK(base.channels[0].inserts[0].pluginUniqueId == 1177681973);
    CHECK(base.channels[0].inserts[0].pluginState == "AAECAwQFBgcICQ==");
    REQUIRE(base.channels[1].inserts.size() == 1);
    CHECK(base.channels[1].inserts[0].pluginState == "bnVsbA==");
    REQUIRE(base.channels[1].effects.size() == 1);
    CHECK(base.channels[1].effects[0].thresholdDb == -18.0f);

    REQUIRE(base.outputs.size() == 2);
    CHECK(base.outputs[0].deviceId == "wasapi-output-1");
    CHECK(base.outputs[1].flipped);
    REQUIRE(base.routes.size() == 3);
    REQUIRE(base.routes[1].sendGainDbR.has_value());
    CHECK(*base.routes[1].sendGainDbR == -12.0f);

    REQUIRE(base.audio.has_value());
    REQUIRE(base.audio->watchedDevices.size() == 2);
    CHECK(base.audio->watchedDevices[0].isInput);
    CHECK(base.audio->watchedDevices[1].stripId == 2);

    // Saving upgrades the file in memory; the fixture on disk stays at v5.
    const auto upgraded = pluginrack::fromJsonDocument(pluginrack::toJson(*loaded.document));
    REQUIRE(upgraded.errors.empty());
    REQUIRE(upgraded.document.has_value());
    CHECK(upgraded.document->base.schemaVersion == pluginrack::kSchemaVersion);
}

TEST_CASE("schema 8 save from v2.1.0 migrates aux buses and side chains") {
    auto loaded = pluginrack::fromJsonDocument(
        readFixture("v2.1.0-schema8-buses-sidechain.json"));
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.document.has_value());
    const pluginrack::Scene& base = loaded.document->base;
    REQUIRE(base.schemaVersion == 8);

    REQUIRE(base.buses.size() == 1);
    CHECK(base.buses[0].id == 2);
    CHECK(base.buses[0].name == "Drum bus");
    CHECK(base.buses[0].gainDb == -3.0f);
    REQUIRE(base.busSends.size() == 2);
    CHECK(base.busSends[0].channelId == 1);
    CHECK(base.busSends[1].channelId == 2);
    CHECK(base.busSends[0].busId == 2);
    CHECK(base.busRoutes.empty());

    REQUIRE(base.channels[0].inserts.size() == 1);
    CHECK(base.channels[0].inserts[0].pluginState == "AAECAwQ=");
    CHECK(base.channels[0].inserts[0].sideChainSource == pluginrack::SideChainSource::Bus);
    CHECK(base.channels[0].inserts[0].sideChainSourceId == 2);
    // A v8 bus side chain always used the post-gain signal.
    CHECK(base.channels[0].inserts[0].sideChainTap == pluginrack::SideChainTap::PostFader);
    CHECK(base.channels[0].inserts[0].sideChainGainDb == -4.5f);

    REQUIRE(base.routes.size() == 1);
    REQUIRE(base.routes[0].sendGainDbR.has_value());
    CHECK(*base.routes[0].sendGainDbR == -7.0f);
    REQUIRE(base.audio.has_value());
    CHECK(base.audio->wasapiProbeCapChannels == 16);
}

TEST_CASE("schema 18 snapshot from v2.2.0 restores scenes over the base session") {
    const pluginrack::SceneDocument document =
        loadAndNormalize("v2.2.0-schema18-snapshot.json");

    REQUIRE(document.scenes.size() == 2);
    CHECK(document.defaultScene == 0);
    CHECK(document.activeScene == 1);
    CHECK(document.name == "v2.2.0 snapshot session");
    CHECK(document.sourceSave == "Studio A");

    const pluginrack::Scene& base = document.base;
    REQUIRE(base.schemaVersion == 18);
    CHECK(base.outputs[0].firstChannel == 2);
    CHECK(base.channels[1].sourceKind == pluginrack::SourceKind::SystemLoopback);
    // The table is inlined back into each insert on load.
    REQUIRE(base.channels[0].inserts.size() == 1);
    CHECK(base.channels[0].inserts[0].pluginState == "AAECAwQFBgcICQ==");
    CHECK(base.channels[1].inserts[0].pluginState == "bnVsbA==");

    CHECK(document.scenes[0].name == "Default");
    CHECK(document.scenes[0].channels[0].gainDb == -6.0f);
    CHECK(document.scenes[0].channels[0].inserts[0].pluginState == "AAECAwQFBgcICQ==");
    REQUIRE(document.base.routes.size() == 1);
    CHECK(document.base.routes[0].tap.hasItemType);
    CHECK(document.base.routes[0].tap.itemType == pluginrack::ChainItemType::Insert);
    CHECK(document.scenes[1].name == "Chorus");
    CHECK(document.scenes[1].channels[0].muted);
}

TEST_CASE("schema 19 snapshot from v2.3.0 keeps capture markers and bus routing") {
    const pluginrack::SceneDocument document =
        loadAndNormalize("v2.3.0-schema19-snapshot.json");

    REQUIRE(document.scenes.size() == 1);
    const pluginrack::Scene& base = document.base;
    REQUIRE(base.schemaVersion == 19);
    REQUIRE(base.channels.size() == 2);
    REQUIRE(base.channels[0].inserts.size() == 1);
    CHECK(base.channels[0].inserts[0].pluginState == "AAECAwQFBgcICQ==");
    CHECK(base.channels[0].inserts[0].pluginStateStale);
    CHECK(base.channels[0].inserts[0].pluginStateCapturedAtMs == 1700000000000);
    REQUIRE(base.channels[1].inserts.size() == 1);
    CHECK(base.channels[1].inserts[0].pluginStateUnavailable);
    CHECK(base.channels[1].inserts[0].pluginState.empty());

    REQUIRE(base.routes.size() == 1);
    CHECK(base.routes[0].tap.hasItemType);
    CHECK(base.routes[0].tap.itemType == pluginrack::ChainItemType::Insert);
    REQUIRE(base.busRoutes.size() == 1);
    CHECK(base.busRoutes[0].sendGainDb == -7.0f);
    REQUIRE(base.busRoutes[0].sendGainDbR.has_value());
    CHECK(*base.busRoutes[0].sendGainDbR == -8.0f);

    CHECK(document.scenes[0].channels[0].gainDb == -6.0f);
    CHECK(document.scenes[0].channels[0].inserts[0].pluginStateStale);
}

TEST_CASE("a failed conversion reports an error and leaves the file untouched") {
    const std::string before =
        readFixture("v2.2.0-schema18-broken-plugin-state.json");
    const auto loaded = pluginrack::fromJsonDocument(before);
    CHECK_FALSE(loaded.errors.empty());
    CHECK_FALSE(loaded.document.has_value());
    // The reader is read-only: conversion failure cannot rewrite the original.
    CHECK(readFixture("v2.2.0-schema18-broken-plugin-state.json") == before);
}
