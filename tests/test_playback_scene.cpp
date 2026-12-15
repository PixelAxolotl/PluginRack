#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "pluginrack/AudioBlock.h"
#include "pluginrack/DeviceRegistry.h"
#include "pluginrack/FilePlayer.h"
#include "pluginrack/MixerEngine.h"
#include "pluginrack/OfflineRenderer.h"
#include "pluginrack/SceneAvailability.h"
#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneDocument.h"
#include "pluginrack/SceneValidator.h"
#include "pluginrack/StreamingWav.h"

using namespace pluginrack;
namespace fs = std::filesystem;

namespace {

class AllPresent : public DeviceRegistry {
public:
    bool hasInput(const std::string&) const override { return true; }
    bool hasOutput(const std::string&) const override { return true; }
};

struct TempDir {
    fs::path path;
    TempDir() {
        static int counter = 0;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("pluginrack_pbscene_" + std::to_string(stamp) + "_" + std::to_string(counter++));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    std::string file(const std::string& name) const { return (path / name).string(); }
};

bool writeSine(const std::string& path, int frames, int channels, int rate, WavSampleFormat format) {
    std::vector<float> samples(static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels));
    for (int i = 0; i < frames; ++i) {
        for (int c = 0; c < channels; ++c) {
            samples[static_cast<std::size_t>(i * channels + c)] =
                0.6f * std::sin(static_cast<float>(i) * 0.031f * static_cast<float>(c + 1));
        }
    }
    StreamingWavWriter writer;
    return writer.open(path, channels, rate, format) && writer.append(samples) && writer.finalize();
}

Scene makeScene(const std::string& file, bool loop) {
    Scene scene;
    scene.schemaVersion = kSchemaVersion;
    scene.name = "playback";
    scene.sampleRate = 48000;
    scene.bufferFrames = 256;
    Channel channel;
    channel.id = 1;
    channel.name = "take";
    channel.layout = ChannelLayout::Stereo;
    channel.inputChannels = {0, 1};
    channel.sourceKind = SourceKind::Recording;
    channel.playbackFile = file;
    channel.playbackLoop = loop;
    channel.gainDb = -6.0f;
    channel.pan = 0.25f;
    scene.channels.push_back(channel);
    Output output;
    output.id = 1;
    output.name = "main";
    scene.outputs.push_back(output);
    Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);
    return scene;
}

bool waitFor(const std::function<bool()>& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!predicate()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// The live path: a FilePlayer feeds the MixerEngine block by block, exactly as
// the app's render() does with a channel's input buffer.
std::vector<float> renderLive(const Scene& scene, int numFrames, int block) {
    const AllPresent registry;
    const SceneAvailability availability = resolveAvailability(scene, registry);
    MixerEngine engine;
    std::string error;
    REQUIRE(engine.prepare(scene, availability, block, &error));
    FilePlayer player;
    REQUIRE(player.open(scene.channels[0].playbackFile, static_cast<int>(scene.sampleRate), block, &error));
    player.setLoop(scene.channels[0].playbackLoop);
    REQUIRE(waitFor([&] { return player.isReady(); }));
    player.play();

    std::vector<float> inL(static_cast<std::size_t>(block));
    std::vector<float> inR(static_cast<std::size_t>(block));
    std::vector<float> outL(static_cast<std::size_t>(block));
    std::vector<float> outR(static_cast<std::size_t>(block));
    float* inPtrs[2] = {inL.data(), inR.data()};
    float* outPtrs[2] = {outL.data(), outR.data()};
    std::vector<float> result;
    int rendered = 0;
    while (rendered < numFrames) {
        const int n = std::min(block, numFrames - rendered);
        REQUIRE(waitFor([&] { return player.queuedSlots() >= 2 || !player.isPlaying(); }));
        player.pull(inL.data(), inR.data(), n);
        if (scene.channels[0].layout == ChannelLayout::Mono) foldToMono(inL.data(), inR.data(), n);
        AudioBlock input{inPtrs, 2, n};
        AudioBlock output{outPtrs, 2, n};
        engine.render(std::span<const AudioBlock>(&input, 1), std::span<AudioBlock>(&output, 1));
        for (int i = 0; i < n; ++i) {
            result.push_back(outL[static_cast<std::size_t>(i)]);
            result.push_back(outR[static_cast<std::size_t>(i)]);
        }
        rendered += n;
    }
    REQUIRE(player.underrunCount() == 0);
    return result;
}

} // namespace

TEST_CASE("recording source round-trips through the scene codec") {
    Scene scene = makeScene("C:/takes/20261214_101500/vocal.wav", true);
    const SceneLoadResult loaded = fromJson(toJson(scene));
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    CHECK(*loaded.scene == scene);
    CHECK(loaded.scene->channels[0].sourceKind == SourceKind::Recording);
    CHECK(loaded.scene->channels[0].playbackFile == "C:/takes/20261214_101500/vocal.wav");
    CHECK(loaded.scene->channels[0].playbackLoop);
    CHECK(validate(*loaded.scene).empty());
}

TEST_CASE("a bus's recording stays with the session, not with snapshots") {
    Scene scene = makeScene("", false);
    Bus bus;
    bus.id = 7;
    bus.name = "group";
    bus.playbackFile = "C:/takes/20261215_082600/group.wav";
    bus.playbackLoop = true;
    scene.buses.push_back(bus);

    const SceneLoadResult loaded = fromJson(toJson(scene));
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->buses.size() == 1);
    CHECK(loaded.scene->buses[0] == bus);

    // Recalling a snapshot taken without the file leaves the file linked.
    Scene snapshot = captureSceneMix(scene, "dry");
    snapshot.buses[0].playbackFile.clear();
    snapshot.buses[0].playbackLoop = false;
    const Scene applied = applySceneMix(scene, snapshot);
    REQUIRE(applied.buses.size() == 1);
    CHECK(applied.buses[0].playbackFile == bus.playbackFile);
    CHECK(applied.buses[0].playbackLoop);
}

TEST_CASE("scenes without playback fields are unchanged and the schema is not bumped") {
    Scene scene = makeScene("", false);
    scene.channels[0].sourceKind = SourceKind::Hardware;
    const std::string text = toJson(scene);
    CHECK(text.find("playbackFile") == std::string::npos);
    CHECK(text.find("playbackLoop") == std::string::npos);
    const SceneLoadResult loaded = fromJson(text);
    REQUIRE(loaded.scene.has_value());
    CHECK(loaded.scene->channels[0].playbackFile.empty());
    CHECK_FALSE(loaded.scene->channels[0].playbackLoop);
    CHECK(loaded.scene->schemaVersion == kSchemaVersion);
    CHECK(kSchemaVersion == 20); // additive fields: no global bump
}

TEST_CASE("validator accepts a recording source even when the file does not exist") {
    Scene scene = makeScene("/definitely/not/there.wav", false);
    CHECK(validate(scene).empty());
    scene.channels[0].playbackFile = std::string(5000, 'a');
    CHECK_FALSE(validate(scene).empty()); // only an absurd path is refused
}

TEST_CASE("a missing recording file loads as silence with a warning") {
    TempDir dir;
    Scene scene = makeScene(dir.file("gone.wav"), false);
    const SceneLoadResult loaded = fromJson(toJson(scene));
    REQUIRE(loaded.scene.has_value()); // the scene still loads

    const AllPresent registry;
    const SceneAvailability availability = resolveAvailability(scene, registry);
    REQUIRE(availability.stoppedChannels.size() == 1);
    REQUIRE(availability.warnings.size() == 1);
    CHECK(availability.warnings[0].find("gone.wav") != std::string::npos);

    std::vector<std::string> warnings;
    const auto result = renderSine(scene, availability, 440.0f, 1.0f, 1024, nullptr, &warnings);
    REQUIRE(result.size() == 1);
    CHECK(std::all_of(result[0].begin(), result[0].end(), [](float v) { return v == 0.0f; }));
    CHECK(warnings.size() == 1);

    // No file chosen yet: silence, no warning.
    scene.channels[0].playbackFile.clear();
    const SceneAvailability empty = resolveAvailability(scene, registry);
    CHECK(empty.stoppedChannels.size() == 1);
    CHECK(empty.warnings.empty());
}

TEST_CASE("an existing recording file is not reported unavailable") {
    TempDir dir;
    REQUIRE(writeSine(dir.file("ok.wav"), 4800, 2, 48000, WavSampleFormat::Pcm24));
    const Scene scene = makeScene(dir.file("ok.wav"), false);
    const AllPresent registry;
    const SceneAvailability availability = resolveAvailability(scene, registry);
    CHECK(availability.stoppedChannels.empty());
    CHECK(availability.warnings.empty());
}

TEST_CASE("the playback file belongs to the save's devices, not to a mix snapshot") {
    Scene session = makeScene("/takes/a.wav", true);
    const Scene mix = captureSceneMix(session, "mix");
    Scene other = session;
    other.channels[0].playbackFile = "/takes/b.wav";
    other.channels[0].playbackLoop = false;
    // A mix never carries or changes the source.
    const Scene applied = applySceneMix(other, mix);
    CHECK(applied.channels[0].playbackFile == "/takes/b.wav");
    CHECK_FALSE(applied.channels[0].playbackLoop);
    CHECK(sameMix(session, other));
}

TEST_CASE("offline render of a recording matches live playback sample for sample") {
    TempDir dir;
    struct Case {
        int fileRate;
        WavSampleFormat format;
        int channels;
        bool loop;
        int renderFrames;
        int block;
        ChannelLayout layout = ChannelLayout::Stereo;
    };
    const Case cases[] = {
        {48000, WavSampleFormat::Float32, 2, false, 20000, 256},
        {48000, WavSampleFormat::Pcm24, 1, true, 30000, 480},
        {44100, WavSampleFormat::Pcm24, 2, false, 20000, 256},
        {44100, WavSampleFormat::Float32, 1, true, 40000, 128}, // loops after resampling
        {22050, WavSampleFormat::Float32, 2, false, 12000, 512}, // ends mid-render: silence after
        {44100, WavSampleFormat::Pcm24, 2, true, 20000, 256, ChannelLayout::Mono}, // stereo file on a mono strip
    };
    int index = 0;
    for (const Case& c : cases) {
        INFO("case " << index);
        const std::string file = dir.file("take" + std::to_string(index++) + ".wav");
        REQUIRE(writeSine(file, 9000, c.channels, c.fileRate, c.format));
        Scene scene = makeScene(file, c.loop);
        scene.channels[0].layout = c.layout;
        if (c.layout == ChannelLayout::Mono) scene.channels[0].inputChannels = {0};

        const AllPresent registry;
        const SceneAvailability availability = resolveAvailability(scene, registry);
        std::vector<std::string> warnings;
        const auto offline =
            renderSine(scene, availability, 440.0f, 1.0f, c.renderFrames, nullptr, &warnings);
        REQUIRE(warnings.empty());
        REQUIRE(offline.size() == 1);
        const std::vector<float> live = renderLive(scene, c.renderFrames, c.block);
        REQUIRE(offline[0].size() == live.size());
        CHECK(std::memcmp(offline[0].data(), live.data(), live.size() * sizeof(float)) == 0);
        // And it is not trivially silent.
        float peak = 0.0f;
        for (const float v : live) peak = std::max(peak, std::fabs(v));
        CHECK(peak > 0.05f);
    }
}

TEST_CASE("a recording channel and a tone channel render side by side offline") {
    TempDir dir;
    REQUIRE(writeSine(dir.file("t.wav"), 2000, 2, 48000, WavSampleFormat::Float32));
    Scene scene = makeScene(dir.file("t.wav"), false);
    Channel tone;
    tone.id = 2;
    tone.name = "tone";
    scene.channels.push_back(tone);
    Route route;
    route.channelId = 2;
    route.outputId = 1;
    scene.routes.push_back(route);
    const AllPresent registry;
    const auto result = renderSine(scene, resolveAvailability(scene, registry), 440.0f, 0.5f, 4000);
    REQUIRE(result.size() == 1);
    // After the 2000-frame file ends only the tone remains.
    float tail = 0.0f;
    for (std::size_t i = 2500 * 2; i < result[0].size(); ++i) tail = std::max(tail, std::fabs(result[0][i]));
    CHECK(tail > 0.1f);
}

TEST_CASE("a strip's record name round-trips and is omitted when empty") {
    Scene scene = makeScene("", false);
    scene.channels[0].recordName = "Lead vocal";
    const std::string text = toJson(scene);
    const SceneLoadResult loaded = fromJson(text);
    REQUIRE(loaded.scene.has_value());
    CHECK(loaded.scene->channels[0].recordName == "Lead vocal");
    CHECK(*loaded.scene == scene);

    scene.channels[0].recordName.clear();
    CHECK(toJson(scene).find("recordName") == std::string::npos);
}
