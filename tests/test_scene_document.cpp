#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>

#include <nlohmann/json.hpp>

#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneDocument.h"

namespace {

pluginrack::Scene makeSession() {
    pluginrack::Scene scene;
    scene.name = "Session";
    scene.sampleRate = 96000;
    scene.bufferFrames = 128;

    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "Vox";
    channel.sourceKind = pluginrack::SourceKind::Hardware;
    channel.sourceDeviceId = "dev-A";
    channel.inputChannels = {2};
    channel.layout = pluginrack::ChannelLayout::Mono;
    channel.colourHue = 10.0f;
    channel.gainDb = 0.0f;
    channel.trimDb = 0.0f;
    scene.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "Mains";
    output.kind = pluginrack::OutputKind::Physical;
    output.deviceId = "out-A";
    output.firstChannel = 2;
    scene.outputs.push_back(output);

    pluginrack::Bus bus;
    bus.id = 9;
    bus.name = "Reverb";
    scene.buses.push_back(bus);

    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);

    pluginrack::BusSend send;
    send.channelId = 1;
    send.busId = 9;
    scene.busSends.push_back(send);

    pluginrack::AudioSettings audio;
    audio.inputBuffer = 128;
    audio.outputBuffer = 128;
    scene.audio = audio;
    return scene;
}

} // namespace

TEST_CASE("capturing a scene keeps the mix and drops device settings") {
    auto session = makeSession();
    session.channels[0].gainDb = -6.0f;
    session.channels[0].pan = 0.25f;
    pluginrack::InsertSlot slot;
    slot.id = 3;
    slot.pluginPath = "C:/plugins/eq.dll";
    slot.pluginName = "EQ";
    slot.pluginState = "AAECAwQ=";
    session.channels[0].inserts.push_back(slot);
    session.outputs[0].gainDb = -3.0f;

    const pluginrack::Scene mix = pluginrack::captureSceneMix(session, "Clean");

    REQUIRE(mix.name == "Clean");
    REQUIRE(mix.channels.size() == 1);
    REQUIRE(mix.channels[0].gainDb == -6.0f);
    REQUIRE(mix.channels[0].pan == 0.25f);
    REQUIRE(mix.channels[0].recordName.empty());
    REQUIRE(mix.channels[0].inserts.size() == 1);
    REQUIRE(mix.channels[0].inserts[0].pluginState == "AAECAwQ=");
    REQUIRE(mix.outputs[0].gainDb == -3.0f);
    REQUIRE(mix.buses.size() == 1);
    REQUIRE(mix.routes.size() == 1);
    REQUIRE(mix.busSends.size() == 1);
    REQUIRE(!mix.audio.has_value());

    pluginrack::SceneDocument document;
    document.base = session;
    document.scenes.push_back(mix);
    document.activeScene = 0;
    const std::string json = pluginrack::toJson(document);
    const auto parsed = nlohmann::json::parse(json);
    const auto& sceneJson = parsed["scenes"][0];
    REQUIRE(sceneJson.find("sourceDeviceId") == sceneJson.end());
    REQUIRE(sceneJson.find("sourceKind") == sceneJson.end());
    REQUIRE(sceneJson.find("inputChannels") == sceneJson.end());
    REQUIRE(sceneJson["channels"][0].find("deviceId") == sceneJson["channels"][0].end());
    REQUIRE(sceneJson["outputs"][0].find("deviceId") == sceneJson["outputs"][0].end());
    REQUIRE(sceneJson["outputs"][0].find("firstChannel") == sceneJson["outputs"][0].end());
    REQUIRE(sceneJson.find("bufferFrames") == sceneJson.end());
    // The base keeps the device settings; only the scene omits them.
    REQUIRE(parsed.contains("base"));
    REQUIRE(parsed["base"].contains("bufferFrames"));
    REQUIRE(parsed["base"]["channels"][0].contains("sourceDeviceId"));
}

TEST_CASE("scene document survives a JSON round trip") {
    pluginrack::SceneDocument document;
    document.name = "Live Rig";
    document.sourceSave = "Hostel setup";
    document.base = makeSession();
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Verse"));
    auto chorus = makeSession();
    chorus.channels[0].gainDb = -12.0f;
    chorus.outputs[0].muted = true;
    document.scenes.push_back(pluginrack::captureSceneMix(chorus, "Chorus"));
    document.activeScene = 1;

    const std::string json = pluginrack::toJson(document);
    const auto loaded = pluginrack::fromJsonDocument(json);

    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.document.has_value());
    REQUIRE(loaded.document->name == "Live Rig");
    REQUIRE(loaded.document->sourceSave == "Hostel setup");
    REQUIRE(loaded.document->scenes.size() == 2);
    REQUIRE(loaded.document->scenes[1].name == "Chorus");
    REQUIRE(loaded.document->scenes[1].channels[0].gainDb == -12.0f);
    REQUIRE(loaded.document->scenes[1].outputs[0].muted == true);
    REQUIRE(loaded.document->activeScene == 1);
    REQUIRE(loaded.document->base.channels[0].sourceDeviceId == "dev-A");
    REQUIRE(loaded.document->base.sampleRate == 96000);
}

TEST_CASE("applying a scene mix keeps the live device fields") {
    auto session = makeSession();
    session.channels[0].recordName = "Live Vox";
    session.outputs[0].recordName = "Live Mains";
    auto mix = makeSession();
    mix.channels[0].name = "Renamed";
    mix.channels[0].recordName = "Lead";
    mix.outputs[0].recordName = "Main mix";
    mix.channels[0].sourceDeviceId = "dev-B";
    mix.channels[0].sourceKind = pluginrack::SourceKind::SystemLoopback;
    mix.channels[0].inputChannels = {5, 6};
    mix.channels[0].layout = pluginrack::ChannelLayout::Stereo;
    mix.channels[0].colourHue = 200.0f;
    mix.channels[0].gainDb = -9.0f;
    mix.channels[0].trimDb = 4.0f;
    mix.channels[0].pan = -0.5f;
    mix.outputs[0].deviceId = "out-B";
    mix.outputs[0].kind = pluginrack::OutputKind::VirtualOutput;
    mix.outputs[0].firstChannel = 0;
    mix.outputs[0].gainDb = -3.0f;
    mix.outputs[0].flipped = true;
    mix.buses.clear();
    mix.busSends.clear();

    const pluginrack::Scene merged = pluginrack::applySceneMix(session, mix);

    REQUIRE(merged.channels[0].name == "Vox");
    REQUIRE(merged.channels[0].sourceDeviceId == "dev-A");
    REQUIRE(merged.channels[0].sourceKind == pluginrack::SourceKind::Hardware);
    REQUIRE(merged.channels[0].inputChannels == std::vector<int>{2});
    REQUIRE(merged.channels[0].layout == pluginrack::ChannelLayout::Stereo);
    REQUIRE(merged.channels[0].colourHue == 10.0f);
    REQUIRE(merged.channels[0].recordName == "Lead");
    REQUIRE(merged.outputs[0].recordName == "Main mix");
    REQUIRE(merged.channels[0].gainDb == -9.0f);
    REQUIRE(merged.channels[0].trimDb == 4.0f);
    REQUIRE(merged.channels[0].pan == -0.5f);
    REQUIRE(merged.outputs[0].deviceId == "out-A");
    REQUIRE(merged.outputs[0].kind == pluginrack::OutputKind::Physical);
    REQUIRE(merged.outputs[0].firstChannel == 2);
    REQUIRE(merged.outputs[0].gainDb == -3.0f);
    REQUIRE(merged.outputs[0].flipped == true);
    REQUIRE(merged.buses.empty());
    REQUIRE(merged.sampleRate == 96000);
    REQUIRE(merged.bufferFrames == 128);
    REQUIRE(merged.audio.has_value());
}

TEST_CASE("applying a scene mix carries record names onto a bus") {
    auto session = makeSession();
    session.buses[0].recordName = "Live Reverb";
    auto mix = makeSession();
    mix.buses[0].recordName = "Plate";
    const auto merged = pluginrack::applySceneMix(session, mix);
    REQUIRE(merged.buses.size() == 1);
    REQUIRE(merged.buses[0].recordName == "Plate");
}

TEST_CASE("a scene keeps live bus routes to outputs it never saw") {
    auto session = makeSession();
    pluginrack::Output extra;
    extra.id = 2;
    extra.name = "Stage";
    session.outputs.push_back(extra);
    pluginrack::BusRoute liveRoute;
    liveRoute.busId = 9;
    liveRoute.outputId = 2;
    session.busRoutes.push_back(liveRoute);

    auto mix = pluginrack::captureSceneMix(session, "Old");
    mix.outputs.erase(std::remove_if(mix.outputs.begin(), mix.outputs.end(),
                                     [](const pluginrack::Output& output) {
                                         return output.id == 2;
                                     }),
                      mix.outputs.end());
    mix.busRoutes.clear();

    const auto merged = pluginrack::applySceneMix(session, mix);
    REQUIRE(merged.busRoutes.size() == 1);
    REQUIRE(merged.busRoutes[0].busId == 9);
    REQUIRE(merged.busRoutes[0].outputId == 2);
}

TEST_CASE("recall drops a live bus-bus cable between buses the scene owns") {
    // The scene owns its bus set and the routing between the strips it
    // contains: a cable patched after the snapshot must not survive recall.
    // The live destination carries a Dynamics row the snapshot predates, so
    // the kept cable would also fail validation; the test asserts the live
    // session validates first, proving the fixture models a legal newer row
    // rather than an already-broken scene.
    auto session = makeSession();
    pluginrack::Bus extra;
    extra.id = 10;
    extra.name = "Delay";
    session.buses.push_back(extra);
    // A Gate row (id 2, present in the default effects) added to the live
    // destination since the snapshot below.
    session.buses[1].chain.push_back(
        {pluginrack::ChainItemType::Dynamics, 2});

    auto mix = pluginrack::captureSceneMix(session, "Old");
    mix.buses[1].effects.clear();
    mix.buses[1].chain.clear();
    mix.busBusSends.clear();

    pluginrack::BusBusSend live;
    live.fromBusId = 9;
    live.toBusId = 10;
    live.destTap.kind = pluginrack::Tap::Kind::Item;
    live.destTap.itemId = 2;
    live.destTap.hasItemType = true;
    live.destTap.itemType = pluginrack::ChainItemType::Dynamics;
    session.busBusSends.push_back(live);
    REQUIRE(pluginrack::validate(session).empty());

    const auto merged = pluginrack::applySceneMix(session, mix);
    REQUIRE(merged.busBusSends.empty());
    REQUIRE(pluginrack::validate(merged).empty());
}

TEST_CASE("a scene drops strips and routing the session no longer has") {
    pluginrack::Scene session = makeSession();
    pluginrack::Scene mix = makeSession();

    pluginrack::Channel extra;
    extra.id = 2;
    extra.name = "Gone";
    mix.channels.push_back(extra);

    pluginrack::Route staleRoute;
    staleRoute.channelId = 2;
    staleRoute.outputId = 1;
    mix.routes.push_back(staleRoute);

    pluginrack::BusSend staleSend;
    staleSend.channelId = 2;
    staleSend.busId = 9;
    mix.busSends.push_back(staleSend);

    pluginrack::InsertSlot slot;
    slot.id = 4;
    slot.pluginName = "Gate";
    slot.sideChainSource = pluginrack::SideChainSource::Channel;
    slot.sideChainSourceId = 2;
    mix.channels[0].inserts.push_back(slot);

    const pluginrack::Scene pruned = pluginrack::pruneSceneMix(session, mix);
    REQUIRE(pruned.channels.size() == 1);
    REQUIRE(pruned.routes.size() == 1);
    REQUIRE(pruned.routes[0].channelId == 1);
    REQUIRE(pruned.busSends.size() == 1);
    REQUIRE(pruned.busSends[0].channelId == 1);
    REQUIRE(pruned.channels[0].inserts.size() == 1);
    REQUIRE(pruned.channels[0].inserts[0].sideChainSource ==
            pluginrack::SideChainSource::None);

    const pluginrack::Scene merged = pluginrack::applySceneMix(session, mix);
    REQUIRE(merged.channels.size() == 1);
    REQUIRE(merged.routes.size() == 1);
    REQUIRE(merged.busSends.size() == 1);
    REQUIRE(pluginrack::validate(merged).empty());
}

TEST_CASE("recall widening a mono strip with a one-channel mapping is refused") {
    auto session = makeSession();
    REQUIRE(session.channels[0].layout == pluginrack::ChannelLayout::Mono);

    auto mix = pluginrack::captureSceneMix(session, "Wide");
    mix.channels[0].layout = pluginrack::ChannelLayout::Stereo;

    const auto result = pluginrack::tryApplySceneMix(session, mix);
    REQUIRE(!result.errors.empty());
    REQUIRE(!result.scene.has_value());
    REQUIRE(result.errors.front().message.find("inputChannels") != std::string::npos);
    // The live session is untouched, so the next save still validates.
    REQUIRE(session.channels[0].layout == pluginrack::ChannelLayout::Mono);
    REQUIRE(pluginrack::validate(session).empty());
}

TEST_CASE("a legal widen with a two-channel mapping is applied") {
    auto session = makeSession();
    session.channels[0].inputChannels = {0, 1};

    auto mix = pluginrack::captureSceneMix(session, "Wide");
    mix.channels[0].layout = pluginrack::ChannelLayout::Stereo;

    const auto result = pluginrack::tryApplySceneMix(session, mix);
    REQUIRE(result.errors.empty());
    REQUIRE(result.scene.has_value());
    REQUIRE(result.scene->channels[0].layout == pluginrack::ChannelLayout::Stereo);
}

TEST_CASE("recall narrowing a stereo strip keeps the first input") {
    auto session = makeSession();
    session.channels[0].layout = pluginrack::ChannelLayout::Stereo;
    session.channels[0].inputChannels = {0, 1};

    // The saved snapshot still names both inputs; the layout it carries is
    // mono, so recall must truncate instead of refusing the legal narrowing.
    auto mix = pluginrack::captureSceneMix(session, "Narrow");
    mix.channels[0].layout = pluginrack::ChannelLayout::Mono;

    const auto result = pluginrack::tryApplySceneMix(session, mix);
    REQUIRE(result.errors.empty());
    REQUIRE(result.scene.has_value());
    REQUIRE(result.scene->channels[0].layout == pluginrack::ChannelLayout::Mono);
    REQUIRE(result.scene->channels[0].inputChannels ==
            std::vector<int>{0});
}

TEST_CASE("a value-only recall through tryApplySceneMix applies the value") {
    auto session = makeSession();

    auto mix = pluginrack::captureSceneMix(session, "Louder");
    mix.channels[0].gainDb = -6.0f;

    const auto result = pluginrack::tryApplySceneMix(session, mix);
    REQUIRE(result.errors.empty());
    REQUIRE(result.scene.has_value());
    REQUIRE(result.scene->channels[0].gainDb == -6.0f);
}

TEST_CASE("document validator rejects a scene that names an unknown strip") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    auto mix = pluginrack::captureSceneMix(document.base, "Bad");
    mix.channels[0].id = 99;
    document.scenes.push_back(mix);

    const auto errors = pluginrack::validateDocument(document);
    REQUIRE(!errors.empty());
    bool found = false;
    for (const auto& error : errors)
        if (error.message.find("unknown channel 99") != std::string::npos) found = true;
    REQUIRE(found);
}

TEST_CASE("a multibyte scene name is measured in characters, not bytes") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    std::string name;
    for (int i = 0; i < 40; ++i) name += "\xC3\xA9";
    REQUIRE(name.size() == 80);
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, name));
    document.defaultScene = 0;
    document.activeScene = 0;

    REQUIRE(pluginrack::validateDocument(document).empty());
}

TEST_CASE("document validator enforces the scene limit and active index") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    for (std::size_t i = 0; i < pluginrack::kMaxSceneDocumentScenes + 1; ++i)
        document.scenes.push_back(
            pluginrack::captureSceneMix(document.base, "Scene " + std::to_string(i)));
    document.activeScene = static_cast<int>(document.scenes.size());

    const auto errors = pluginrack::validateDocument(document);
    REQUIRE(!errors.empty());
    bool limit = false;
    bool active = false;
    for (const auto& error : errors) {
        if (error.message.find("at most") != std::string::npos) limit = true;
        if (error.message.find("activeScene") != std::string::npos) active = true;
    }
    REQUIRE(limit);
    REQUIRE(active);
}

TEST_CASE("a legacy single scene file loads as a document with no scenes") {
    pluginrack::Scene scene = makeSession();
    const std::string json = pluginrack::toJson(scene);

    const auto loaded = pluginrack::fromJsonDocument(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.document.has_value());
    REQUIRE(loaded.document->scenes.empty());
    REQUIRE(loaded.document->base == scene);
    REQUIRE(loaded.document->activeScene == -1);
}

TEST_CASE("document scenes may not carry device keys") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Clean"));
    document.activeScene = 0;

    auto json = nlohmann::json::parse(pluginrack::toJson(document));
    json["scenes"][0]["channels"][0]["sourceDeviceId"] = "sneaky";
    json["scenes"][0]["sampleRate"] = 44100.0;

    const auto loaded = pluginrack::fromJsonDocument(json.dump());
    REQUIRE(!loaded.errors.empty());
    REQUIRE(loaded.errors[0].find("sourceDeviceId") != std::string::npos);
}

TEST_CASE("a named save with no scenes gains Default from its base") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    document.base.channels[0].gainDb = -4.0f;

    pluginrack::normalizeDocumentScenes(document, false);

    REQUIRE(document.scenes.size() == 1);
    REQUIRE(document.scenes[0].name == "Default");
    REQUIRE(document.scenes[0].channels[0].gainDb == -4.0f);
    REQUIRE(document.activeScene == 0);
    REQUIRE(pluginrack::validateDocument(document).empty());
}

TEST_CASE("normalizing a legacy named save renames its first scene Default") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Intro"));
    auto loud = pluginrack::captureSceneMix(document.base, "Loud");
    loud.channels[0].gainDb = -12.0f;
    document.scenes.push_back(loud);
    document.activeScene = 1;

    pluginrack::normalizeDocumentScenes(document, false);

    REQUIRE(document.scenes.size() == 2);
    REQUIRE(document.scenes[0].name == "Default");
    REQUIRE(document.scenes[1].name == "Loud");
    REQUIRE(document.activeScene == 1);
    REQUIRE(pluginrack::validateDocument(document).empty());
}

TEST_CASE("normalizing an autosave collapses it to the active mix") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Quiet"));
    auto loud = pluginrack::captureSceneMix(document.base, "Loud");
    loud.channels[0].gainDb = -12.0f;
    loud.channels[0].pan = 0.5f;
    document.scenes.push_back(loud);
    document.activeScene = 1;

    pluginrack::normalizeDocumentScenes(document, true);

    REQUIRE(document.scenes.size() == 1);
    REQUIRE(document.scenes[0].name == "Default");
    REQUIRE(document.scenes[0].channels[0].gainDb == -12.0f);
    REQUIRE(document.scenes[0].channels[0].pan == 0.5f);
    REQUIRE(document.activeScene == 0);
    REQUIRE(document.scenes[0].channels[0].sourceDeviceId == "dev-A");
    REQUIRE(pluginrack::validateDocument(document).empty());
}

TEST_CASE("normalizing an autosave ignores stale scenes before validation") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Default"));
    auto stale = pluginrack::captureSceneMix(document.base, "Old");
    stale.channels[0].id = 99;
    stale.routes[0].channelId = 99;
    stale.busSends[0].channelId = 99;
    document.scenes.push_back(std::move(stale));
    document.activeScene = 0;
    REQUIRE(!pluginrack::validateDocument(document).empty());

    pluginrack::normalizeDocumentScenes(document, true);

    REQUIRE(document.scenes.size() == 1);
    REQUIRE(document.scenes[0].name == "Default");
    REQUIRE(pluginrack::validateDocument(document).empty());
}

TEST_CASE("what a snapshot does not store counts as unsaved") {
    const auto saved = makeSession();
    auto live = saved;
    REQUIRE_FALSE(live.channels.empty());
    REQUIRE_FALSE(live.outputs.empty());
    // The snapshot has the mix, and the device decides these two.
    live.channels[0].gainDb = -7.0f;
    live.outputs[0].muted = !live.outputs[0].muted;
    live.sampleRate = 96000.0;
    live.bufferFrames = 64;
    CHECK(pluginrack::sameSessionSetup(saved, live));

    const auto differs = [&](auto change) {
        auto other = saved;
        change(other);
        return !pluginrack::sameSessionSetup(saved, other) && !pluginrack::sameSessionSetup(other, saved);
    };
    CHECK(differs([](auto& s) { s.channels[0].name += " 2"; }));
    CHECK(differs([](auto& s) { s.channels[0].sourceDeviceId = "another"; }));
    CHECK(differs([](auto& s) { s.channels[0].inputChannels = {14, 15}; }));
    CHECK(differs([](auto& s) { s.outputs[0].deviceId = "another"; }));
    CHECK(differs([](auto& s) { s.outputs[0].firstChannel += 2; }));
    CHECK(differs([](auto& s) { s.audio = pluginrack::AudioSettings{}; s.audio->inputBuffer = 32; }));
}

TEST_CASE("normalizing moves a late Default to the front and remaps indices") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Verse"));
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Chorus"));
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Default"));
    document.activeScene = 2;
    document.defaultScene = 2;

    pluginrack::normalizeDocumentScenes(document, false);

    REQUIRE(document.scenes.size() == 3);
    REQUIRE(document.scenes[0].name == "Default");
    REQUIRE(document.scenes[1].name == "Verse");
    REQUIRE(document.scenes[2].name == "Chorus");
    REQUIRE(document.activeScene == 0);
    REQUIRE(document.defaultScene == 0);
}

TEST_CASE("normalizing an object with a Default keeps later scene names") {
    pluginrack::SceneDocument document;
    document.base = makeSession();
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Default"));
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Scene 2"));
    document.activeScene = -1;

    pluginrack::normalizeDocumentScenes(document, false);

    REQUIRE(document.scenes.size() == 2);
    REQUIRE(document.scenes[0].name == "Default");
    REQUIRE(document.scenes[1].name == "Scene 2");
    REQUIRE(document.activeScene == -1);
}
