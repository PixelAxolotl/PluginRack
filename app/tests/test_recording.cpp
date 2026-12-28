// Live recording through the engine: the tracks of a take stay in step.

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cmath>
#include <thread>

#include <JuceHeader.h>

#include "support/EngineHarness.h"

#include <pluginrack/WavReader.h>
#include <pluginrack/WavWriter.h>

namespace {

pluginrack::Scene sceneWithStrips(std::initializer_list<std::uint32_t> ids) {
    pluginrack::Scene scene;
    scene.schemaVersion = 1;
    scene.sampleRate = 48000;
    scene.bufferFrames = 64;
    for (const auto id : ids) {
        pluginrack::Channel channel;
        channel.id = id;
        channel.name = "Strip " + std::to_string(id);
        channel.layout = pluginrack::ChannelLayout::Mono;
        scene.channels.push_back(channel);
    }
    pluginrack::Output output;
    output.id = 1;
    output.name = "Main";
    scene.outputs.push_back(output);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);
    return scene;
}

std::vector<float> leftOf(const juce::File& file) {
    pluginrack::WavReader reader;
    REQUIRE(reader.open(file.getFullPathName().toStdString()));
    const auto frames = static_cast<std::size_t>(reader.info().numFrames);
    const auto channels = static_cast<std::size_t>(reader.info().numChannels);
    std::vector<float> interleaved(frames * channels);
    REQUIRE(reader.read(interleaved.data(), frames) == frames);
    std::vector<float> left(frames);
    for (std::size_t i = 0; i < frames; ++i) left[i] = interleaved[i * channels];
    return left;
}

struct TakeFolder {
    juce::File folder = juce::File::getSpecialLocation(juce::File::tempDirectory)
                            .getChildFile("pluginrack_take_" + juce::Uuid().toString());
    TakeFolder() { REQUIRE(folder.createDirectory().wasOk()); }
    ~TakeFolder() { folder.deleteRecursively(); }
};

} // namespace

TEST_CASE("switching scenes during a take keeps every track in step") {
    const TakeFolder takes;
    EngineHarness harness(sceneWithStrips({1, 2}), 64);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    engine.setRecordFormat({pluginrack::WavSampleFormat::Float32, pluginrack::RecordTapPoint::PreFader});
    engine.setChannelRecordArmed(1, true);
    engine.setChannelRecordArmed(2, true);
    REQUIRE(engine.startRecording().ok);

    int block = 0;
    const auto render = [&](int count) {
        for (int i = 0; i < count; ++i) {
            const std::vector<float> x(64, static_cast<float>(++block) / 1024.0f);
            harness.renderBlock({{{x, x}}, {{x, x}}});
        }
    };
    render(10);
    REQUIRE(engine.restoreScene(sceneWithStrips({1}), false).isEmpty());
    render(10);
    REQUIRE(engine.restoreScene(sceneWithStrips({1, 2}), false).isEmpty());
    render(10);
    REQUIRE(engine.isRecording());
    REQUIRE(engine.stopRecording());

    const auto one = leftOf(engine.getLastTakeFolder().getChildFile("Strip 1.wav"));
    const auto two = leftOf(engine.getLastTakeFolder().getChildFile("Strip 2.wav"));
    REQUIRE(one.size() == 30u * 64u);
    REQUIRE(two.size() == one.size());
    for (std::size_t i = 0; i < one.size(); i += 64) {
        CAPTURE(i / 64);
        CHECK(one[i] > 0.0f);
        CHECK(two[i] == (i / 64 >= 10 && i / 64 < 20 ? 0.0f : one[i]));
    }
}

TEST_CASE("a take starts on the same block for strips and outputs") {
    // Record can be pressed at any moment, also between the strips of a block
    // and its outputs. The engine renders without a pause here, so most of the
    // takes begin in the middle of one.
    const TakeFolder takes;
    EngineHarness harness(sceneWithStrips({1}), 64);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    engine.setRecordFormat({pluginrack::WavSampleFormat::Float32, pluginrack::RecordTapPoint::PostFader});
    engine.setChannelRecordArmed(1, true);
    engine.setOutputRecordArmed(1, true);

    std::atomic<bool> quit{false};
    std::thread audio([&] {
        int block = 0;
        while (!quit.load()) {
            const std::vector<float> x(64, static_cast<float>(block++ % 64 + 1) / 64.0f);
            harness.renderBlock({{{x, x}}});
        }
    });
    int apart = 0;
    int heard = 0;
    for (int take = 0; take < 200 && heard < 12; ++take) {
        const bool started = engine.startRecording().ok;
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        const bool stopped = engine.stopRecording();
        if (!started || !stopped) {
            ++apart;
            continue;
        }
        const auto strip = leftOf(engine.getLastTakeFolder().getChildFile("Strip 1.wav"));
        const auto output = leftOf(engine.getLastTakeFolder().getChildFile("Main.wav"));
        // On a busy machine the engine may not have run at all in that time.
        if (strip.empty() && output.empty()) continue;
        ++heard;
        bool same = strip.size() == output.size();
        // The last block may be cut short for one of the two. The start is enough:
        // this runs far faster than real time, and when more than two seconds
        // pile up in front of the disk, each track loses what does not fit.
        for (std::size_t i = 0; same && i + 64 < std::min<std::size_t>(strip.size(), 48000); ++i)
            same = std::abs(strip[i] - output[i]) < 1.0e-3f;
        if (!same) ++apart;
    }
    quit.store(true);
    audio.join();
    CHECK(heard == 12);
    CHECK(apart == 0);
}

namespace {

juce::File recordedTrack(const TakeFolder& takes, const juce::String& take, const juce::String& name) {
    const auto file = takes.folder.getChildFile(take).getChildFile(name + ".wav");
    REQUIRE(file.getParentDirectory().createDirectory().wasOk());
    const std::vector<float> samples(4800, 0.25f);
    REQUIRE(pluginrack::writeWav(file.getFullPathName().toStdString(), samples, 1, 48000));
    return file;
}

juce::String trackOn(AudioEngine& engine, std::uint32_t channelId) {
    return juce::File(engine.getChannelPlaybackState(channelId).file).getRelativePathFrom(
        engine.getRecordFolder()).replaceCharacter('\\', '/');
}

} // namespace

TEST_CASE("playing another take unlinks the tracks the last play linked") {
    const TakeFolder takes;
    EngineHarness harness(sceneWithStrips({1, 2, 3}), 64);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    const auto a1 = recordedTrack(takes, "a", "one");
    const auto a2 = recordedTrack(takes, "a", "two");
    const auto a3 = recordedTrack(takes, "a", "three");
    const auto b1 = recordedTrack(takes, "b", "one");
    const auto b2 = recordedTrack(takes, "b", "two");

    // Strip 3's track is chosen by hand.
    REQUIRE(engine.setChannelPlaybackFile(3, a3).isEmpty());

    CHECK(engine.linkPlayTracks({{1, a1}, {2, a2}}).linked == 2);
    CHECK(engine.getLinkedPlaybackCount() == 3);

    CHECK(engine.linkPlayTracks({{1, b1}}).linked == 1);
    CHECK(trackOn(engine, 1) == "b/one.wav");
    CHECK_FALSE(engine.getChannelPlaybackState(2).isRecordingSource);
    CHECK(trackOn(engine, 3) == "a/three.wav");
    CHECK(engine.getLinkedPlaybackCount() == 2);

    // A track changed by hand after a play is no longer the play's to unlink.
    CHECK(engine.linkPlayTracks({{1, a1}, {2, a2}}).linked == 2);
    REQUIRE(engine.setChannelPlaybackFile(2, b2).isEmpty());
    CHECK(engine.linkPlayTracks({{1, b1}}).linked == 1);
    CHECK(trackOn(engine, 2) == "b/two.wav");

    // Nor is one that was already there when a play asked for it.
    CHECK(engine.linkPlayTracks({{3, a3}}).linked == 1);
    CHECK(engine.linkPlayTracks({{1, a1}}).linked == 1);
    CHECK(trackOn(engine, 3) == "a/three.wav");

    // A play that links nothing leaves the last one as it is.
    CHECK(engine.linkPlayTracks({{99, b1}}).linked == 0);
    CHECK(trackOn(engine, 1) == "a/one.wav");
}

TEST_CASE("a play links every track when it takes tracks away from live strips") {
    const TakeFolder takes;
    EngineHarness harness(sceneWithStrips({1, 2, 3, 4}), 64);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    const auto one = recordedTrack(takes, "a", "one");
    const auto two = recordedTrack(takes, "a", "two");

    // Both tracks sit on strips that had a live input, so unlinking them has a
    // device to reopen. No such device exists here.
    engine.assignChannelInputDevice(1, "Test input nobody has");
    engine.assignChannelInputDevice(2, "Test input nobody has");
    REQUIRE(engine.setChannelPlaybackFile(1, one).isEmpty());
    REQUIRE(engine.setChannelPlaybackFile(2, two).isEmpty());

    const auto result = engine.linkPlayTracks({{3, one}, {4, two}});
    INFO(result.errors.joinIntoString(" | "));
    CHECK(result.linked == 2);
    CHECK(trackOn(engine, 3) == "a/one.wav");
    CHECK(trackOn(engine, 4) == "a/two.wav");
    CHECK_FALSE(engine.getChannelPlaybackState(1).isRecordingSource);
    CHECK_FALSE(engine.getChannelPlaybackState(2).isRecordingSource);
}
