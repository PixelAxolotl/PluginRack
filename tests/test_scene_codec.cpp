#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "pluginrack/SceneCodec.h"

TEST_CASE("scene survives a JSON round trip") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "roundtrip";
    original.sampleRate = 48000;
    original.bufferFrames = 256;

    pluginrack::Channel ch1;
    ch1.id = 1;
    ch1.name = "mic";
    ch1.sourceKind = pluginrack::SourceKind::Hardware;
    ch1.sourceDeviceId = "mic-1";
    ch1.layout = pluginrack::ChannelLayout::Mono;
    ch1.gainDb = 0.0f;
    ch1.trimDb = -3.0f;
    ch1.pan = 0.0f;
    ch1.muted = false;
    ch1.soloed = false;
    ch1.colourHue = 190.0f;
    ch1.eqPhaseFlip = true;

    pluginrack::Channel ch2;
    ch2.id = 2;
    ch2.name = "loopback";
    ch2.sourceKind = pluginrack::SourceKind::SystemLoopback;
    ch2.sourceDeviceId = "loop-1";
    ch2.layout = pluginrack::ChannelLayout::Stereo;
    ch2.gainDb = -6.0f;
    ch2.pan = 0.5f;
    ch2.muted = false;
    ch2.soloed = false;

    pluginrack::InsertSlot slot;
    slot.id = 7;
    slot.pluginPath = "/plugins/echo.dll";
    slot.pluginName = "Echo";
    slot.bypassed = true;
    slot.pluginState = "AAECAwQ="; // base64 of 00 01 02 03 04
    ch2.inserts.push_back(slot);

    original.channels.push_back(ch1);
    original.channels.push_back(ch2);

    pluginrack::Output out1;
    out1.id = 1;
    out1.name = "mains";
    out1.kind = pluginrack::OutputKind::Physical;
    out1.deviceId = "out-1";
    out1.gainDb = -6.0f;
    out1.muted = true;

    pluginrack::Output out2;
    out2.id = 2;
    out2.name = "stream";
    out2.kind = pluginrack::OutputKind::VirtualOutput;
    out2.deviceId = "virt-1";
    out2.colourHue = 270.0f;
    out2.eqPhaseFlip = true;

    original.outputs.push_back(out1);
    original.outputs.push_back(out2);

    pluginrack::Route r1;
    r1.channelId = 1;
    r1.outputId = 1;
    r1.sendGainDb = 0.0f;
    pluginrack::Route r2;
    r2.channelId = 1;
    r2.outputId = 2;
    r2.sendGainDb = -12.0f;
    pluginrack::Route r3;
    r3.channelId = 2;
    r3.outputId = 1;
    r3.sendGainDb = -6.0f;
    original.routes.push_back(r1);
    original.routes.push_back(r2);
    original.routes.push_back(r3);

    const std::string json = pluginrack::toJson(original);
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
}

TEST_CASE("unsupported schema version is rejected") {
    const std::string text =
        R"({"schemaVersion": )" + std::to_string(pluginrack::kSchemaVersion + 1) + "}";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(text);
    REQUIRE(!loaded.scene.has_value());
    REQUIRE(loaded.errors.size() == 1);
    REQUIRE_THAT(loaded.errors[0], Catch::Matchers::ContainsSubstring("schemaVersion"));
    // The codec's upper bound must follow the single constant, not a literal.
    REQUIRE_THAT(loaded.errors[0], Catch::Matchers::ContainsSubstring(
        "expected 1 to " + std::to_string(pluginrack::kSchemaVersion)));
}

TEST_CASE("v2 scene with output inserts round-trips") {
    pluginrack::Scene original;
    original.schemaVersion = 2;
    original.name = "outfx";
    original.sampleRate = 48000;
    original.bufferFrames = 256;

    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "mic";
    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    output.kind = pluginrack::OutputKind::Physical;
    output.deviceId = "out-1";

    pluginrack::InsertSlot slot1;
    slot1.id = 7;
    slot1.pluginPath = "/plugins/echo.dll";
    slot1.pluginName = "Echo";
    slot1.bypassed = true;
    output.inserts.push_back(slot1);

    pluginrack::InsertSlot slot2;
    slot2.id = 8;
    slot2.pluginPath = "/plugins/gain.dll";
    slot2.pluginName = "Gain";
    slot2.bypassed = false;
    output.inserts.push_back(slot2);

    original.outputs.push_back(output);

    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = 0.0f;
    original.routes.push_back(route);

    const std::string json = pluginrack::toJson(original);
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    // Old files auto-migrate: loading keeps the file's version, saving writes today's.
    pluginrack::Scene expected = original;
    expected.schemaVersion = pluginrack::kSchemaVersion;
    REQUIRE(*loaded.scene == expected);
    REQUIRE(loaded.scene->outputs.front().inserts.size() == 2);
    REQUIRE(loaded.scene->outputs.front().inserts[0].pluginPath == "/plugins/echo.dll");
    REQUIRE(loaded.scene->outputs.front().inserts[1].bypassed == false);
}

TEST_CASE("v1 scene loads with empty output racks and no errors") {
    const std::string json = R"({)"
                             R"("schemaVersion": 1,)"
                             R"("name": "legacy",)"
                             R"("sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [])"
                             R"(})";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->outputs.size() == 1);
    REQUIRE(loaded.scene->outputs.front().inserts.empty());

    // Task 6 Step 2 gap fill: v1 predates the EQ, so loading it must yield
    // the same flat default bands as v2 (mirrors "v2 scene loads flat EQ").
    const pluginrack::Channel& channel = loaded.scene->channels.front();
    REQUIRE(channel.eqEnabled == false);
    REQUIRE(channel.eqBands == pluginrack::defaultEqBands());
    REQUIRE(channel.eqDelayMs == 0.0f);
    REQUIRE(channel.trimDb == 0.0f);
    REQUIRE(loaded.scene->outputs.front().eqEnabled == false);
    REQUIRE(loaded.scene->outputs.front().eqBands == pluginrack::defaultEqBands());
    REQUIRE(loaded.scene->outputs.front().eqDelayMs == 0.0f);
    REQUIRE(loaded.scene->outputs.front().gainDb == 0.0f);
    REQUIRE(loaded.scene->outputs.front().muted == false);
}

TEST_CASE("every published schema generation loads at its own version") {
    // A cheap acceptance fixture for the whole public range: a scene saved by
    // any generation must not be rejected just because it is old. Feature
    // migrations (EQ defaults, output racks, plugin state, class ids, crossover
    // bands) have their own cases below and above.
    for (int version = 1; version <= pluginrack::kSchemaVersion; ++version) {
        const std::string json =
            R"({"schemaVersion": )" + std::to_string(version) +
            R"(, "name": "legacy", "channels": [{"id": 1}], )"
            R"("outputs": [{"id": 1}], "routes": []})";
        const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
        INFO("schema generation " << version);
        REQUIRE(loaded.errors.empty());
        REQUIRE(loaded.scene.has_value());
        REQUIRE(loaded.scene->schemaVersion == version);
        REQUIRE(loaded.scene->channels.size() == 1);
        REQUIRE(loaded.scene->outputs.size() == 1);
    }
}

TEST_CASE("slot plugin state is optional and survives a round trip") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "state";

    pluginrack::Channel channel;
    channel.id = 1;

    pluginrack::InsertSlot withState;
    withState.id = 4;
    withState.pluginPath = "/plugins/eq.dll";
    withState.pluginName = "EQ";
    withState.pluginState = "AAECAwQFBgc=";
    channel.inserts.push_back(withState);

    pluginrack::InsertSlot withoutState;
    withoutState.id = 5;
    withoutState.pluginPath = "/plugins/gain.dll";
    withoutState.pluginName = "Gain";
    channel.inserts.push_back(withoutState);

    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    pluginrack::InsertSlot outputSlot;
    outputSlot.id = 6;
    outputSlot.pluginPath = "/plugins/limiter.dll";
    outputSlot.pluginName = "Limiter";
    outputSlot.pluginState = "bnVsbA==";
    output.inserts.push_back(outputSlot);
    original.outputs.push_back(output);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("pluginState") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
    REQUIRE(loaded.scene->channels.front().inserts[0].pluginState == "AAECAwQFBgc=");
    REQUIRE(loaded.scene->channels.front().inserts[1].pluginState.empty());
    REQUIRE(loaded.scene->outputs.front().inserts[0].pluginState == "bnVsbA==");
}

TEST_CASE("slot plugin class id is optional and survives a round trip") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "class-id";

    pluginrack::Channel channel;
    channel.id = 1;

    pluginrack::InsertSlot known;
    known.id = 4;
    known.pluginPath = "/plugins/drums.vst3";
    known.pluginName = "Kick";
    known.pluginUniqueId = 0x4B69636B;
    channel.inserts.push_back(known);

    pluginrack::InsertSlot unknown;
    unknown.id = 5;
    unknown.pluginPath = "/plugins/eq.dll";
    unknown.pluginName = "EQ";
    channel.inserts.push_back(unknown);

    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    original.outputs.push_back(output);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("pluginUniqueId") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
    REQUIRE(loaded.scene->channels.front().inserts[0].pluginUniqueId == 0x4B69636B);
    REQUIRE(loaded.scene->channels.front().inserts[1].pluginUniqueId == 0);
    // 0 is the "unknown" marker, so it is not written out.
    REQUIRE(pluginrack::toJson(*loaded.scene).find("\"pluginUniqueId\":0") == std::string::npos);
}

TEST_CASE("slots written before the class id existed load as unknown") {
    const std::string json = R"({
        "schemaVersion": 3,
        "name": "legacy-class",
        "sampleRate": 48000,
        "bufferFrames": 256,
        "channels": [{"id": 1, "inserts": [
            {"id": 9, "pluginPath": "/plugins/drums.vst3", "pluginName": "Kick"}
        ]}],
        "outputs": [{"id": 1, "name": "mains"}],
        "routes": []
    })";

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->channels.front().inserts.front().pluginUniqueId == 0);
}

TEST_CASE("v3 slots without plugin state load with empty state") {
    const std::string json = R"({
        "schemaVersion": 3,
        "name": "legacy-state",
        "sampleRate": 48000,
        "bufferFrames": 256,
        "channels": [{"id": 1, "inserts": [
            {"id": 9, "pluginPath": "/plugins/eq.dll", "pluginName": "EQ", "bypassed": false}
        ]}],
        "outputs": [{"id": 1, "name": "mains"}],
        "routes": []
    })";

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->channels.front().inserts.size() == 1);
    REQUIRE(loaded.scene->channels.front().inserts.front().pluginState.empty());
    // No empty key is emitted for slots that never had state.
    REQUIRE(pluginrack::toJson(*loaded.scene).find("pluginState") == std::string::npos);
}

TEST_CASE("unknown fields are ignored on load and dropped on save") {
    const std::string json = R"({)"
                             R"("schemaVersion": 1,)"
                             R"("name": "future",)"
                             R"("sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [],)"
                             R"("outputs": [],)"
                             R"("routes": [],)"
                             R"("futureThing": {"a": 1}})";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(pluginrack::toJson(*loaded.scene).find("futureThing") == std::string::npos);
}


TEST_CASE("inputChannels round-trips with the channel layout") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "mapping";

    pluginrack::Channel mono;
    mono.id = 1;
    mono.name = "kick";
    mono.layout = pluginrack::ChannelLayout::Mono;
    mono.inputChannels = {2};

    pluginrack::Channel stereo;
    stereo.id = 2;
    stereo.name = "keys";
    stereo.layout = pluginrack::ChannelLayout::Stereo;
    stereo.inputChannels = {4, 3};

    original.channels.push_back(mono);
    original.channels.push_back(stereo);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("inputChannels") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
    REQUIRE(loaded.scene->channels[0].inputChannels == std::vector<int>{2});
    REQUIRE(loaded.scene->channels[1].inputChannels == std::vector<int>{4, 3});
}

TEST_CASE("scenes without inputChannels load with layout defaults") {
    const std::string json = R"({)"
                             R"("schemaVersion": 2,)"
                             R"("name": "legacy",)"
                             R"("sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [)"
                             R"({"id": 1, "name": "mic", "layout": "Mono"},)"
                             R"({"id": 2, "name": "synth", "layout": "Stereo"},)"
                             R"({"id": 3, "name": "default"})"
                             R"(],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": []})";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->channels.size() == 3);
    REQUIRE(loaded.scene->channels[0].inputChannels == std::vector<int>{0});
    REQUIRE(loaded.scene->channels[1].inputChannels == std::vector<int>{0, 1});
    REQUIRE(loaded.scene->channels[2].inputChannels == std::vector<int>{0});
}

TEST_CASE("a v2 file loads at its own version and saves at today's") {
    const std::string json = R"({)"
                             R"("schemaVersion": 2,)"
                             R"("name": "legacy-eq",)"
                             R"("sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1, "name": "mic"}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [])"
                             R"(})";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->schemaVersion == 2);
    // Defaults for a file that predates a field are covered by the v1 case; this
    // one pins the version handoff only.
    REQUIRE(pluginrack::toJson(*loaded.scene)
                .find("\"schemaVersion\":" + std::to_string(pluginrack::kSchemaVersion)) !=
            std::string::npos);
}

TEST_CASE("scene v3 round-trip preserves eq bands") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "eq";
    original.sampleRate = 48000;
    original.bufferFrames = 256;

    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "mic";
    channel.eqEnabled = true;
    channel.eqBands = pluginrack::defaultEqBands();
    channel.eqBands[0].enabled = false;
    channel.eqBands[3].freqHz = 1250.5f;
    channel.eqBands[3].gainDb = 6.0f;
    channel.eqBands[3].q = 1.2f;
    channel.eqBands[3].solo = true;
    channel.eqDelayMs = 12.5f;
    channel.eqRtaOffsetDb = -6.0f;
    channel.eqRtaWeighting = 2;
    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    output.eqEnabled = true;
    output.eqBands = pluginrack::defaultEqBands();
    output.eqBands[1].freqHz = 150.25f;
    output.eqBands[5].gainDb = -3.0f;
    output.eqDelayMs = 480.0f;
    output.eqRtaOffsetDb = 9.0f;
    output.eqRtaWeighting = 1;
    original.outputs.push_back(output);

    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    original.routes.push_back(route);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("\"schemaVersion\":" + std::to_string(pluginrack::kSchemaVersion)) !=
            std::string::npos);
    REQUIRE(json.find("eqBands") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
    REQUIRE(loaded.scene->channels.front().eqBands[3].gainDb == 6.0f);
    REQUIRE(loaded.scene->channels.front().eqBands[3].solo == true);
    REQUIRE(loaded.scene->channels.front().eqBands[0].enabled == false);
    REQUIRE(loaded.scene->channels.front().eqDelayMs == 12.5f);
    REQUIRE(loaded.scene->channels.front().eqRtaOffsetDb == -6.0f);
    REQUIRE(loaded.scene->channels.front().eqRtaWeighting == 2);
    REQUIRE(loaded.scene->outputs.front().eqEnabled == true);
    REQUIRE(loaded.scene->outputs.front().eqBands[5].gainDb == -3.0f);
    REQUIRE(loaded.scene->outputs.front().eqDelayMs == 480.0f);
    REQUIRE(loaded.scene->outputs.front().eqRtaOffsetDb == 9.0f);
    REQUIRE(loaded.scene->outputs.front().eqRtaWeighting == 1);
}

TEST_CASE("scene round-trip preserves the eq slope") {
    pluginrack::Scene original;
    original.name = "slopes";
    original.sampleRate = 48000;
    original.bufferFrames = 256;

    pluginrack::Channel channel;
    channel.id = 1;
    channel.eqEnabled = true;
    channel.eqBands = pluginrack::defaultEqBands();
    channel.eqBands[0].slopeDbPerOct = 48;
    channel.eqBands[6].slopeDbPerOct = 24;
    channel.eqBands[6].enabled = true;
    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    original.outputs.push_back(output);

    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    original.routes.push_back(route);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("\"slopeDbPerOct\":48") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
    REQUIRE(loaded.scene->channels.front().eqBands[0].slopeDbPerOct == 48);
    REQUIRE(loaded.scene->channels.front().eqBands[6].slopeDbPerOct == 24);
    REQUIRE(loaded.scene->channels.front().eqBands[1].slopeDbPerOct == 12);
}

TEST_CASE("a v12 scene without the slope field loads 12 dB/oct") {
    const std::string json = R"({)"
                             R"("schemaVersion": 12,)"
                             R"("name": "pre-slope",)"
                             R"("sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1, "name": "mic", "eqBands": [)"
                             R"({"type": "HighPass", "freqHz": 80, "gainDb": 0, "q": 0.707, "enabled": true, "solo": false},)"
                             R"({"type": "LowPass", "freqHz": 12000, "gainDb": 0, "q": 0.707, "enabled": false, "solo": false})"
                             R"(]}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [])"
                             R"(})";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());

    const auto& bands = loaded.scene->channels.front().eqBands;
    REQUIRE(bands.size() == 2);
    REQUIRE(bands[0].slopeDbPerOct == 12);
    REQUIRE(bands[1].slopeDbPerOct == 12);
}

TEST_CASE("scene audio settings round-trip") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "tuned";

    pluginrack::AudioSettings audio;
    audio.inputBuffer = 128;
    audio.outputBuffer = 512;
    audio.latencyTuningOptIn = true;
    audio.lowLatencyInput = true;
    audio.minimalClockFifo = true;
    audio.autoReloadDevices = true;
    audio.rackThumbnailFps = 24;
    audio.watchedDevices.push_back(pluginrack::WatchedDevice{false, 2});
    audio.watchedDevices.push_back(pluginrack::WatchedDevice{true, 1});
    original.audio = audio;

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("\"audio\"") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->audio.has_value());
    REQUIRE(*loaded.scene->audio == audio);
    REQUIRE(*loaded.scene == original);
}

TEST_CASE("scene v6 audio hardening round-trips") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "hardened";

    pluginrack::AudioSettings audio;
    audio.slicedRender = true;
    audio.nonFiniteScrub = true;
    audio.healthReload = true;
    audio.healthYellowUnderrunsPerMinute = 2.5;
    audio.healthRedUnderrunsPerMinute = 12.0;
    audio.healthPinnedToEdgeMs = 7500.0;
    original.audio = audio;

    const std::string json = pluginrack::toJson(original);
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->audio.has_value());
    REQUIRE(*loaded.scene->audio == audio);
}

TEST_CASE("scene v7 audio probe cap round-trips") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    pluginrack::AudioSettings audio;
    audio.wasapiProbeCapEnabled = true;
    audio.wasapiProbeCapChannels = 16;
    original.audio = audio;

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("\"schemaVersion\":" + std::to_string(pluginrack::kSchemaVersion)) !=
            std::string::npos);
    REQUIRE(json.find("\"wasapiProbeCapChannels\":16") != std::string::npos);
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->audio.has_value());
    REQUIRE(*loaded.scene->audio == audio);
}

TEST_CASE("scene latency compensation switch round-trips only when set") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    pluginrack::AudioSettings audio;
    audio.latencyCompensation = false;
    original.audio = audio;

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("\"latencyCompensation\":false") != std::string::npos);
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->audio.has_value());
    REQUIRE(loaded.scene->audio->latencyCompensation.has_value());
    CHECK_FALSE(*loaded.scene->audio->latencyCompensation);
    REQUIRE(*loaded.scene->audio == audio);

    // A scene saved before the switch travelled with the session carries no
    // key; loading it must leave the live setting unknown, not force it off.
    const pluginrack::SceneLoadResult legacy = pluginrack::fromJson(
        R"({"schemaVersion": 8, "audio": {"inputBuffer": 64}})");
    REQUIRE(legacy.errors.empty());
    REQUIRE(legacy.scene.has_value());
    REQUIRE(legacy.scene->audio.has_value());
    CHECK_FALSE(legacy.scene->audio->latencyCompensation.has_value());
}

TEST_CASE("pre-v7 scenes never enable the wasapi probe cap") {
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(R"({
        "schemaVersion": 6,
        "audio": {"wasapiProbeCapEnabled": true, "wasapiProbeCapChannels": 16}
    })");
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->audio.has_value());
    CHECK_FALSE(loaded.scene->audio->wasapiProbeCapEnabled);
    CHECK(loaded.scene->audio->wasapiProbeCapChannels == 8);
}

TEST_CASE("pre-v6 scenes never opt into audio hardening") {
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(R"({
        "schemaVersion": 5,
        "audio": {
            "slicedRender": true,
            "nonFiniteScrub": true,
            "healthReload": true
        }
    })");
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->audio.has_value());
    CHECK_FALSE(loaded.scene->audio->slicedRender);
    CHECK_FALSE(loaded.scene->audio->nonFiniteScrub);
    CHECK_FALSE(loaded.scene->audio->healthReload);
}

TEST_CASE("legacy audio tuning keys do not opt into beta latency modes") {
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(R"({
        "schemaVersion": 4,
        "audio": {
            "lowLatencyInput": true,
            "preferExclusive": true,
            "lowLatencyOutputs": true,
            "minimalClockFifo": true,
            "fullDuplexInput": true
        }
    })");
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->audio.has_value());
    const auto& audio = *loaded.scene->audio;
    CHECK_FALSE(audio.latencyTuningOptIn);
    CHECK_FALSE(audio.lowLatencyInput);
    CHECK_FALSE(audio.preferExclusive);
    CHECK_FALSE(audio.lowLatencyOutputs);
    CHECK_FALSE(audio.minimalClockFifo);
    CHECK_FALSE(audio.fullDuplexInput);
}

TEST_CASE("legacy ladder-recovery and preview-mode keys still load") {
    // Scenes saved before the fallback ladder and background previews were
    // deleted still carry these keys. They are ignored, not rejected, so the
    // rest of the scene must come back intact.
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(R"({
        "schemaVersion": 11,
        "name": "legacy",
        "sampleRate": 44100,
        "bufferFrames": 512,
        "channels": [{"id": 1, "name": "mic"}],
        "outputs": [{"id": 1, "name": "mains"}],
        "audio": {
            "inputBuffer": 128,
            "rackThumbnailFps": 24,
            "ladderRecovery": true,
            "rackPreviewMode": "Rotate"
        }
    })");
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    CHECK(loaded.scene->name == "legacy");
    CHECK(loaded.scene->sampleRate == 44100.0);
    CHECK(loaded.scene->bufferFrames == 512);
    REQUIRE(loaded.scene->channels.size() == 1);
    CHECK(loaded.scene->channels.front().id == 1);
    CHECK(loaded.scene->channels.front().name == "mic");
    REQUIRE(loaded.scene->outputs.size() == 1);
    CHECK(loaded.scene->outputs.front().name == "mains");
    REQUIRE(loaded.scene->audio.has_value());
    CHECK(loaded.scene->audio->inputBuffer == 128);
    CHECK(loaded.scene->audio->rackThumbnailFps == 24);
}

TEST_CASE("v5 scenes keep their tuning without the legacy opt-in gate") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    pluginrack::AudioSettings audio;
    audio.lowLatencyInput = true;
    audio.lowLatencyOutputs = true;
    original.audio = audio;

    const auto loaded = pluginrack::fromJson(pluginrack::toJson(original));
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->audio.has_value());
    CHECK(loaded.scene->audio->lowLatencyInput);
    CHECK(loaded.scene->audio->lowLatencyOutputs);
    // The two aggressive modes still need their own opt-in.
    CHECK_FALSE(loaded.scene->audio->minimalClockFifo);
    CHECK_FALSE(loaded.scene->audio->preferExclusive);
}

TEST_CASE("a scene written with the retired stream class still loads") {
    // The stream/monitor class is gone, but scenes saved with it must keep
    // loading: unknown keys are ignored, so the output comes back as a monitor.
    const auto loaded = pluginrack::fromJson(R"({
        "schemaVersion": 5,
        "outputs": [{"id": 1, "name": "mains", "streamOutput": true}]
    })");
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->outputs.size() == 1);
    CHECK(loaded.scene->outputs[0].name == "mains");

    pluginrack::Scene fresh;
    fresh.schemaVersion = pluginrack::kSchemaVersion;
    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    fresh.outputs = {output};
    CHECK(pluginrack::toJson(fresh).find("streamOutput") == std::string::npos);
}

TEST_CASE("a scene without an audio block leaves the tuning unset") {    const pluginrack::SceneLoadResult loaded =
        pluginrack::fromJson(R"({"schemaVersion": 3})");
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(!loaded.scene->audio.has_value());
}

TEST_CASE("a split left and right send survives a round trip") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "split-send";

    pluginrack::Channel channel;
    channel.id = 1;
    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    original.outputs.push_back(output);

    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = -6.0f;
    route.sendGainDbR = -18.0f;
    original.routes.push_back(route);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("\"sendGainDbR\":-18") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->routes.front().sendGainDb == -6.0f);
    REQUIRE(loaded.scene->routes.front().sendGainDbR.has_value());
    REQUIRE(*loaded.scene->routes.front().sendGainDbR == -18.0f);
    REQUIRE(*loaded.scene == original);
}

TEST_CASE("a matched send stores one level and stays compact") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.channels.push_back(pluginrack::Channel{});
    original.outputs.push_back(pluginrack::Output{});
    pluginrack::Route route;
    route.channelId = 0;
    route.outputId = 0;
    route.sendGainDb = -3.0f;
    original.routes.push_back(route);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("sendGainDbR") == std::string::npos);

    // A scene written before the split restores a matched pair.
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(!loaded.scene->routes.front().sendGainDbR.has_value());
}

TEST_CASE("side-chain routing and aux buses round-trip at schema 8") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;

    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "kick";
    pluginrack::InsertSlot slot;
    slot.id = 5;
    slot.pluginPath = "C:/plugins/comp.vst3";
    slot.pluginName = "Comp";
    slot.sideChainSource = pluginrack::SideChainSource::Bus;
    slot.sideChainSourceId = 2;
    slot.sideChainTap = pluginrack::SideChainTap::PreInsert;
    slot.sideChainGainDb = -4.5f;
    channel.inserts.push_back(slot);
    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    original.outputs.push_back(output);

    pluginrack::Bus bus;
    bus.id = 2;
    bus.name = "Drum bus";
    bus.gainDb = -3.0f;
    bus.trimDb = -2.5f;
    original.buses.push_back(bus);

    pluginrack::BusSend send;
    send.channelId = 1;
    send.busId = 2;
    send.sendGainDb = -6.0f;
    send.sendGainDbR = -7.0f;
    original.busSends.push_back(send);

    pluginrack::BusRoute busRoute;
    busRoute.busId = 2;
    busRoute.outputId = 1;
    busRoute.sendGainDb = -2.0f;
    original.busRoutes.push_back(busRoute);

    const std::string json = pluginrack::toJson(original);
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
}

TEST_CASE("v8 aux buses migrate to buses and sends") {
    const std::string json = R"({
        "schemaVersion": 8,
        "channels": [{"id": 1, "inserts": [{"id": 5,
            "sideChainSource": "Bus", "sideChainSourceId": 2, "sideChainTap": "PreInsert"}]}],
        "outputs": [{"id": 1}],
        "auxBuses": [{"id": 2, "name": "Drum bus", "gainDb": -3.0,
                      "sourceChannelIds": [1]}]
    })";

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    const pluginrack::Scene& scene = *loaded.scene;
    REQUIRE(scene.buses.size() == 1);
    REQUIRE(scene.buses.front().id == 2);
    REQUIRE(scene.buses.front().name == "Drum bus");
    REQUIRE(scene.buses.front().gainDb == -3.0f);
    REQUIRE(scene.busSends.size() == 1);
    REQUIRE(scene.busSends.front().channelId == 1);
    REQUIRE(scene.busSends.front().busId == 2);
    REQUIRE(scene.busSends.front().sendGainDb == 0.0f);
    REQUIRE(scene.busRoutes.empty());
    // A v8 bus key always used the post-gain signal.
    REQUIRE(scene.channels.front().inserts.front().sideChainTap ==
            pluginrack::SideChainTap::PostFader);
}

TEST_CASE("pre-v8 scenes drop side-chain routing and buses") {
    std::string json = R"({
        "schemaVersion": 8,
        "channels": [{"id": 1, "inserts": [{"id": 5,
            "sideChainSource": "Bus", "sideChainSourceId": 2, "sideChainTap": "PreInsert"}]}],
        "outputs": [{"id": 1}],
        "auxBuses": [{"id": 2, "name": "Drum bus", "sourceChannelIds": [1]}]
    })";
    const std::string eight = "\"schemaVersion\": 8";
    const std::string seven = "\"schemaVersion\": 7";
    const auto pos = json.find(eight);
    REQUIRE(pos != std::string::npos);
    json.replace(pos, eight.size(), seven);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->buses.empty());
    REQUIRE(loaded.scene->busSends.empty());
    REQUIRE(loaded.scene->busRoutes.empty());
    REQUIRE(loaded.scene->channels.front().inserts.front().sideChainSource ==
            pluginrack::SideChainSource::None);
    REQUIRE(loaded.scene->channels.front().inserts.front().sideChainSourceId == 0);
    REQUIRE(loaded.scene->channels.front().inserts.front().sideChainTap ==
            pluginrack::SideChainTap::PostFader);
    REQUIRE(loaded.scene->channels.front().inserts.front().sideChainGainDb == 0.0f);
}

TEST_CASE("an item tap carries its chain row type and older taps stay id-only") {
    // New saves name the row's type, so a Gate and a Feedback Suppressor that
    // both mint id 1 stay distinguishable.
    const std::string json = R"({
        "schemaVersion": 11,
        "channels": [{"id": 1, "chain": [{"type": "FeedbackSuppressor", "id": 1}]}],
        "outputs": [{"id": 1}],
        "routes": [{"channelId": 1, "outputId": 1, "sendGainDb": 0,
                    "tap": {"item": 1, "type": "FeedbackSuppressor"}}]
    })";
    const pluginrack::SceneLoadResult typed = pluginrack::fromJson(json);
    REQUIRE(typed.errors.empty());
    REQUIRE(typed.scene.has_value());
    const auto& typedTap = typed.scene->routes.front().tap;
    REQUIRE(typedTap.hasItemType);
    REQUIRE(typedTap.itemType == pluginrack::ChainItemType::FeedbackSuppressor);
    REQUIRE(pluginrack::toJson(*typed.scene).find(
                "\"tap\":{\"item\":1,\"type\":\"FeedbackSuppressor\"}")
            != std::string::npos);

    // A tap written before taps carried a type still loads and keeps the
    // historical meaning: the first row with that id.
    const std::string legacyJson = R"({
        "schemaVersion": 11,
        "channels": [{"id": 1, "chain": [{"type": "FeedbackSuppressor", "id": 1}]}],
        "outputs": [{"id": 1}],
        "routes": [{"channelId": 1, "outputId": 1, "sendGainDb": 0,
                    "tap": {"item": 1}}]
    })";
    const pluginrack::SceneLoadResult legacy = pluginrack::fromJson(legacyJson);
    REQUIRE(legacy.errors.empty());
    REQUIRE(legacy.scene.has_value());
    REQUIRE_FALSE(legacy.scene->routes.front().tap.hasItemType);
    REQUIRE(legacy.scene->routes.front().tap.itemId == 1u);
}

TEST_CASE("output firstChannel survives a round trip") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "pair";

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    output.firstChannel = 2;
    original.outputs.push_back(output);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("\"firstChannel\":2") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
    REQUIRE(loaded.scene->outputs.front().firstChannel == 2);
}

TEST_CASE("outputs saved before the pair picker load on 1/2") {
    // A v11 file carries no firstChannel key; it played 1/2 then and must
    // keep playing 1/2 now.
    const std::string json = R"({)"
                             R"("schemaVersion": 11,)"
                             R"("name": "legacy",)"
                             R"("sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1, "name": "mic"}],)"
                             R"("outputs": [{"id": 1, "name": "mains", "deviceId": "out-1"}],)"
                             R"("routes": [{"channelId": 1, "outputId": 1}]})";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->outputs.front().firstChannel == 0);
}

TEST_CASE("dynamics depth settings round-trip at schema 14") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "depth";
    original.sampleRate = 48000;
    original.bufferFrames = 256;

    pluginrack::DynamicsEffect effect;
    effect.id = 1;
    effect.holdMs = 250.0f;
    effect.hysteresisDb = 6.0f;
    effect.sidechainHz = 120.0f;
    effect.rmsDetector = true;
    effect.mixPercent = 37.5f;

    pluginrack::Channel channel;
    channel.id = 1;
    channel.effects = {effect};
    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    original.outputs.push_back(output);

    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    original.routes.push_back(route);

    const std::string json = pluginrack::toJson(original);
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);

    const pluginrack::DynamicsEffect& restored = loaded.scene->channels.front().effects.front();
    REQUIRE(restored.holdMs == 250.0f);
    REQUIRE(restored.hysteresisDb == 6.0f);
    REQUIRE(restored.sidechainHz == 120.0f);
    REQUIRE(restored.rmsDetector);
    REQUIRE(restored.mixPercent == 37.5f);
}

TEST_CASE("a v13 scene loads the pre-v14 dynamics defaults") {
    const std::string json = R"({)"
                             R"("schemaVersion": 13,)"
                             R"("name": "pre-v14",)"
                             R"("sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1, "name": "mic", "effects": [)"
                             R"({"id": 1, "type": "Compressor"},)"
                             R"({"id": 2, "type": "Gate"})"
                             R"(]}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [{"channelId": 1, "outputId": 1}]})";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    const auto& effects = loaded.scene->channels.front().effects;
    REQUIRE(effects.size() == 2);
    REQUIRE(effects[0].holdMs == 0.0f);
    REQUIRE(effects[0].hysteresisDb == 0.0f);
    REQUIRE(effects[0].sidechainHz == 0.0f);
    REQUIRE(effects[0].rmsDetector == false);
    REQUIRE(effects[0].mixPercent == 100.0f);
    // The gate shares the same absent-field defaults.
    REQUIRE(effects[1].holdMs == 0.0f);
    REQUIRE(effects[1].hysteresisDb == 0.0f);
    REQUIRE(effects[1].sidechainHz == 0.0f);
}

TEST_CASE("spectral denoiser fft size round-trips at schema 15") {
    pluginrack::Scene original;
    original.schemaVersion = pluginrack::kSchemaVersion;
    original.name = "denoiser fft";
    original.sampleRate = 48000;
    original.bufferFrames = 256;

    pluginrack::SpectralDenoiserEffect effect =
        pluginrack::makeDefaultSpectralDenoiserEffect(4);
    effect.mode = pluginrack::SpectralDenoiserMode::Learn;
    effect.fftSize = 2048;

    pluginrack::Channel channel;
    channel.id = 1;
    channel.spectralDenoiserEffects = {effect};
    channel.chain = {{pluginrack::ChainItemType::SpectralDenoiser, 4}};
    original.channels.push_back(channel);

    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    original.outputs.push_back(output);

    const std::string json = pluginrack::toJson(original);
    REQUIRE(json.find("\"fftSize\":2048") != std::string::npos);

    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == original);
    const auto& restored = loaded.scene->channels.front().spectralDenoiserEffects.front();
    REQUIRE(restored.fftSize == 2048);
}

TEST_CASE("a v14 scene loads the 512-sample denoiser frame") {
    const std::string json = R"({)"
                             R"("schemaVersion": 14,)"
                             R"("name": "pre-v15",)"
                             R"("sampleRate": 48000,)"
                             R"("bufferFrames": 256,)"
                             R"("channels": [{"id": 1, "name": "mic",)"
                             R"("spectralDenoiserEffects": [)"
                             R"({"id": 1, "mode": "Adaptive", "reductionDb": 12.0,)"
                             R"("profileSampleRate": 0.0, "noiseProfile": []})"
                             R"(]}],)"
                             R"("outputs": [{"id": 1, "name": "mains"}],)"
                             R"("routes": [{"channelId": 1, "outputId": 1}]})";
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->schemaVersion == 14);
    const auto& effects = loaded.scene->channels.front().spectralDenoiserEffects;
    REQUIRE(effects.size() == 1);
    REQUIRE(effects.front().fftSize == 512);
}

TEST_CASE("plugin state capture flags round-trip") {
    pluginrack::Scene scene;
    scene.channels.resize(1);
    scene.channels[0].inserts.resize(1);
    scene.channels[0].inserts[0].pluginState = "AAAA";
    scene.channels[0].inserts[0].pluginStateStale = true;
    scene.channels[0].inserts[0].pluginStateUnavailable = true;
    scene.channels[0].inserts[0].pluginStateCapturedAtMs = 1700000000000;
    const auto json = pluginrack::toJson(scene);
    const auto loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.scene.has_value());
    const auto& insert = loaded.scene->channels[0].inserts[0];
    CHECK(insert.pluginStateStale);
    CHECK(insert.pluginStateUnavailable);
    CHECK(insert.pluginStateCapturedAtMs == 1700000000000);
}

TEST_CASE("schema 20 routing taps and destinations round-trip") {
    pluginrack::Scene scene;
    scene.name = "routing";
    pluginrack::Channel channel;
    channel.id = 1;
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    scene.outputs.push_back(output);
    pluginrack::Bus busA;
    busA.id = 10;
    pluginrack::Bus busB;
    busB.id = 20;
    scene.buses.push_back(busA);
    scene.buses.push_back(busB);

    auto itemTap = [](std::uint32_t id, pluginrack::ChainItemType type) {
        pluginrack::Tap tap;
        tap.kind = pluginrack::Tap::Kind::Item;
        tap.itemId = id;
        tap.hasItemType = true;
        tap.itemType = type;
        return tap;
    };

    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    route.sendGainDb = -3.0f;
    route.sendGainDbR = -3.5f;
    route.tap = itemTap(7, pluginrack::ChainItemType::Dynamics);
    route.destTap = itemTap(8, pluginrack::ChainItemType::Reverb);
    scene.routes.push_back(route);

    pluginrack::BusSend send;
    send.channelId = 1;
    send.busId = 10;
    send.sendGainDb = -6.0f;
    send.sendGainDbR = -6.5f;
    send.tap = itemTap(9, pluginrack::ChainItemType::Delay);
    send.destTap = pluginrack::Tap{pluginrack::Tap::Kind::Output};
    scene.busSends.push_back(send);

    pluginrack::BusRoute busRoute;
    busRoute.busId = 10;
    busRoute.outputId = 1;
    busRoute.sendGainDb = -5.0f;
    busRoute.sendGainDbR = -5.5f;
    busRoute.tap = pluginrack::Tap{pluginrack::Tap::Kind::Input};
    busRoute.destTap = itemTap(11, pluginrack::ChainItemType::Limiter);
    scene.busRoutes.push_back(busRoute);

    pluginrack::BusBusSend busSend;
    busSend.fromBusId = 10;
    busSend.toBusId = 20;
    busSend.sendGainDb = -7.0f;
    busSend.sendGainDbR = -7.5f;
    busSend.tap = itemTap(12, pluginrack::ChainItemType::Saturation);
    busSend.destTap = itemTap(13, pluginrack::ChainItemType::Generator);
    scene.busBusSends.push_back(busSend);

    const std::string json = pluginrack::toJson(scene);
    const pluginrack::SceneLoadResult loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    REQUIRE(*loaded.scene == scene);
}

TEST_CASE("old scenes default the capture flags off") {
    pluginrack::Scene scene;
    scene.sampleRate = 48000;
    pluginrack::Channel channel;
    channel.id = 1;
    pluginrack::InsertSlot insert;
    insert.id = 1;
    insert.pluginState = "AAAA";
    channel.inserts.push_back(insert);
    scene.channels.push_back(channel);
    auto json = pluginrack::toJson(scene);
    const auto at = json.find("\"schemaVersion\":20");
    REQUIRE(at != std::string::npos);
    json.replace(at, std::string("\"schemaVersion\":20").size(), "\"schemaVersion\":18");
    const auto loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.scene.has_value());
    const auto& loadedInsert = loaded.scene->channels[0].inserts[0];
    CHECK_FALSE(loadedInsert.pluginStateStale);
    CHECK_FALSE(loadedInsert.pluginStateUnavailable);
    CHECK(loadedInsert.pluginStateCapturedAtMs == 0);
}