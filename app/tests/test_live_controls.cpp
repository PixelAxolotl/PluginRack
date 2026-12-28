// Solo clearing, recording continuity, the small console button and the plugin
// search: controls used while the rig is live.

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <vector>

#include <JuceHeader.h>

#include "EffectEdits.h"
#include "MiniButton.h"
#include "PluginMenu.h"
#include "support/EngineHarness.h"

namespace {

constexpr int kFrames = 256;

pluginrack::Scene twoChannelScene() {
    pluginrack::Scene scene;
    for (std::uint32_t id : {1u, 2u}) {
        pluginrack::Channel channel;
        channel.id = id;
        channel.name = "ch" + std::to_string(id);
        channel.layout = pluginrack::ChannelLayout::Mono;
        channel.inputChannels = {0};
        scene.channels.push_back(channel);
    }
    pluginrack::Output output;
    output.id = 1;
    output.name = "A1";
    scene.outputs.push_back(output);
    return scene;
}

std::array<std::vector<float>, 2> level(float value) {
    return {std::vector<float>(kFrames, value), std::vector<float>(kFrames, 0.0f)};
}

juce::MouseEvent mouseAt(juce::Component& target, juce::Point<float> position) {
    const auto now = juce::Time::getCurrentTime();
    return {juce::Desktop::getInstance().getMainMouseSource(), position,
            juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),
            juce::MouseInputSource::defaultPressure, 0.0f, 0.0f, 0.0f, 0.0f,
            &target, &target, now, position, now, 1, false};
}

juce::PluginDescription plugin(const juce::String& name, const juce::String& vendor) {
    juce::PluginDescription description;
    description.name = name;
    description.manufacturerName = vendor;
    description.pluginFormatName = "VST3";
    description.fileOrIdentifier = "C:/plugins/" + name + ".vst3";
    description.uniqueId = name.hashCode();
    return description;
}

} // namespace

TEST_CASE("clearing solos releases every channel at once") {
    EngineHarness harness(twoChannelScene(), kFrames);
    auto& engine = harness.engine();
    REQUIRE(engine.getSoloedChannelCount() == 0);
    engine.setChannelSoloed(1, true);
    engine.setChannelSoloed(2, true);
    REQUIRE(engine.getSoloedChannelCount() == 2);
    engine.clearAllSolos();
    REQUIRE(engine.getSoloedChannelCount() == 0);
    for (const auto& channel : engine.getChannels()) REQUIRE_FALSE(channel->soloed.get());
}

TEST_CASE("turning a send on creates the route when the channel has none") {
    // The Rack's output buttons and "reset mix" both come through setSendGain.
    // A channel that only fed a bus had no route to reuse, so the click did
    // nothing at all.
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "Input";
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "Main";
    scene.outputs.push_back(output);
    AudioEngine engine;
    REQUIRE(engine.restoreScene(scene, false).isEmpty());
    REQUIRE(engine.makeScene(false).routes.empty());

    engine.setSendGain(1, 1, AudioEngine::kSendOffDb);
    CHECK(engine.makeScene(false).routes.empty()); // off needs no route

    const auto before = engine.getStructureRevision();
    engine.setSendGain(1, 1, 0.0f);
    CHECK(engine.getSendGain(1, 1) == 0.0f);
    REQUIRE(engine.makeScene(false).routes.size() == 1);
    CHECK(engine.getStructureRevision() == before + 1);

    engine.setSendGain(1, 1, -6.0f); // reuses the route it made
    CHECK(engine.makeScene(false).routes.size() == 1);
    CHECK(engine.getSendGain(1, 1) == -6.0f);

    engine.setSendGain(1, 99, 0.0f); // no such output
    engine.setSendGain(99, 1, 0.0f); // no such channel
    CHECK(engine.makeScene(false).routes.size() == 1);
}

TEST_CASE("a bus send that is switched off and on again keeps where it taps") {
    auto scene = twoChannelScene();
    EngineHarness harness(scene, kFrames);
    auto& engine = harness.engine();
    const auto bus = engine.addBus({});
    engine.setBusSend(1, bus, 0.0f, 0.0f);
    const pluginrack::Tap before{pluginrack::Tap::Kind::Input};
    const pluginrack::Tap after{pluginrack::Tap::Kind::Output};
    engine.setBusSendTap(1, bus, before);
    engine.setBusSendDestTap(1, bus, after);

    const auto toggle = [&] {
        engine.setBusSend(1, bus, AudioEngine::kSendOffDb, AudioEngine::kSendOffDb);
        for (int block = 0; block < 20; ++block) harness.renderBlock({level(0.5f)}); // fades out
        juce::MessageManager::getInstance()->runDispatchLoopUntil(600);              // is cleared away
        REQUIRE(engine.getBusSends().empty());
        engine.setBusSend(1, bus, 0.0f, 0.0f);
    };
    toggle();
    CHECK(engine.getBusSendTap(1, bus) == before);
    CHECK(engine.getBusSendDestTap(1, bus) == after);
    // The strip sends before its fader, so pulling that down changes nothing.
    engine.setChannelGain(1, -60.0f);
    for (int block = 0; block < 60; ++block) harness.renderBlock({level(0.5f)});
    CHECK(harness.bus(0).getMagnitude(0, kFrames) > 0.4f);
}

TEST_CASE("a new strip can key a plugin at once") {
    using Source = pluginrack::SideChainSource;
    EngineHarness harness(twoChannelScene(), kFrames);
    auto& engine = harness.engine();
    const auto tap = pluginrack::SideChainTap::PostFader;
    const auto channel = engine.addChannel();
    const auto output = engine.addOutput();
    const auto bus = engine.addBus({});
    engine.setBusSend(channel, bus, 0.0f, 0.0f);
    engine.setSendGain(channel, output, 0.0f);
    const auto fromChannel = harness.addSideChainProbe(1, Source::Channel, channel, tap);
    const auto fromOutput = harness.addSideChainProbe(1, Source::Output, output, tap);
    const auto fromBus = harness.addSideChainProbe(1, Source::Bus, bus, tap);
    const std::vector<float> sound(kFrames, 0.5f);
    for (int block = 0; block < 60; ++block) harness.renderBlock({level(0.0f), level(0.0f), {sound, sound}});
    for (const auto probe : {fromChannel, fromOutput, fromBus}) {
        const auto* key = harness.insertKey(1, probe);
        REQUIRE(key != nullptr);
        CHECK(key->getMagnitude(0, kFrames) > 0.3f);
    }
}

TEST_CASE("the notches of a bus can be shown like those of an output") {
    EngineHarness harness(twoChannelScene(), kFrames);
    auto& engine = harness.engine();
    const auto bus = engine.addBus({});
    engine.setBusSend(1, bus, 0.0f, 0.0f);
    auto suppressor = pluginrack::makeDefaultFeedbackSuppressorEffect(1);
    suppressor.detectionDelayMs = 0.0f;
    engine.setOutputFeedbackSuppressors(bus, {suppressor});
    engine.setOutputChain(bus, {{pluginrack::ChainItemType::FeedbackSuppressor, 1}});
    float notches[8] = {};
    int shown = 0;
    for (int block = 0; block < 200 && shown == 0; ++block) {
        std::vector<float> ringing(kFrames);
        for (int i = 0; i < kFrames; ++i)
            ringing[static_cast<std::size_t>(i)] =
                0.4f * std::sin(juce::MathConstants<float>::twoPi * 1000.0f
                                * static_cast<float>((block * kFrames + i) % 48000) / 48000.0f);
        harness.renderBlock({{{ringing, ringing}}});
        shown = engine.getOutputFeedbackNotches(bus, notches, 8);
    }
    REQUIRE(shown > 0);
    CHECK(std::abs(notches[0] - 1000.0f) < 50.0f);
}

TEST_CASE("a strip is announced while it is still there, and only if it goes") {
    AudioEngine engine;
    while (engine.getChannels().size() > 1)
        REQUIRE(engine.removeChannel(engine.getChannels().back()->id).isEmpty());
    const auto last = engine.getChannels().front()->id;
    const auto channel = engine.addChannel();
    const auto output = engine.addOutput();
    const auto bus = engine.addBus({});

    std::vector<std::pair<std::uint32_t, bool>> announced;
    engine.onStripRemoving = [&](std::uint32_t id, bool isChannel) {
        announced.emplace_back(id, isChannel);
        const auto has = [id](const auto& strips) {
            return std::any_of(strips.begin(), strips.end(), [id](const auto& strip) { return strip->id == id; });
        };
        CHECK((isChannel ? has(engine.getChannels()) : has(engine.getOutputs()) || has(engine.getBuses())));
    };
    CHECK(engine.removeChannel(channel).isEmpty());
    CHECK(engine.removeOutput(output).isEmpty());
    engine.removeBus(bus);
    const std::vector<std::pair<std::uint32_t, bool>> expected{{channel, true}, {output, false}, {bus, false}};
    CHECK(announced == expected);

    // Refused, or gone already: the pages keep what they show.
    CHECK(engine.removeChannel(last).isNotEmpty());
    CHECK(engine.removeChannel(channel).isNotEmpty());
    CHECK(engine.removeOutput(output).isNotEmpty());
    engine.removeBus(bus);
    CHECK(announced == expected);
}

TEST_CASE("the denoiser stops playing only the noise when its editor goes") {
    AudioEngine engine;
    const auto channel = engine.getChannels().front()->id;
    const auto bus = engine.addBus({});
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect(1);
    effect.listen = true;
    effect.reductionDb = 7.0f;
    engine.setChannelSpectralDenoisers(channel, {effect});
    engine.setOutputSpectralDenoisers(bus, {effect});
    engine.endDenoiserListen(channel, false);
    engine.endDenoiserListen(bus, true);
    engine.endDenoiserListen(999, false); // the strip can be gone by then
    for (const auto& now : {engine.getChannels().front()->spectralDenoiserEffects,
                            engine.getBuses().front()->spectralDenoiserEffects}) {
        REQUIRE(now.size() == 1);
        CHECK_FALSE(now.front().listen);
        CHECK(now.front().reductionDb == 7.0f);
    }
    // Nothing to end, nothing to rebuild.
    const auto before = engine.getStructureRevision();
    engine.endDenoiserListen(channel, false);
    CHECK(engine.getStructureRevision() == before);
}

TEST_CASE("an open effect window follows what its strip holds") {
    struct Window {
        pluginrack::LimiterEffect effect;
        int updates = 0;
        const pluginrack::LimiterEffect& getEffect() const { return effect; }
        void setEffect(const pluginrack::LimiterEffect& next) {
            effect = next;
            ++updates;
        }
    };
    std::vector<pluginrack::LimiterEffect> strip{pluginrack::makeDefaultLimiterEffect(1),
                                                 pluginrack::makeDefaultLimiterEffect(2)};
    Window window{strip[1]};
    effectedit::follow(&window, strip);
    CHECK(window.updates == 0); // nothing changed, no knob is touched

    strip[0].ceilingDb = -3.0f; // the other limiter of the strip
    effectedit::follow(&window, strip);
    CHECK(window.updates == 0);

    // A snapshot changes it, then somebody turns one knob in the window.
    strip[1].ceilingDb = -6.0f;
    strip[1].bypassed = true;
    effectedit::follow(&window, strip);
    CHECK(window.updates == 1);
    window.effect.releaseMs = 321.0f;
    effectedit::applyEdit(strip, window.effect, false);
    CHECK(strip[1].ceilingDb == -6.0f);
    CHECK(strip[1].releaseMs == 321.0f);
    CHECK(strip[1].bypassed);
    CHECK(strip[0].ceilingDb == -3.0f);

    strip.pop_back(); // removed, the window is about to close
    effectedit::follow(&window, strip);
    effectedit::follow(static_cast<Window*>(nullptr), strip);
    CHECK(window.updates == 1);
}

TEST_CASE("a window that is still open keeps its analyzer running") {
    // The Rack switches the analyzers of a strip off when it is left, also
    // under a window that was opened from the mixer.
    AudioEngine::AnalyzerTap tap;
    std::vector<float> in(256, 0.5f), left(256), right(256);
    tap.setMode(AudioEngine::AnalyzerTap::kOff);
    tap.snapshotArmed(true, left.data(), right.data(), 256);
    CHECK(tap.mode.get() == AudioEngine::AnalyzerTap::kPost);
    tap.writeTap(true, in.data(), in.data(), 256);
    tap.snapshotArmed(true, left.data(), right.data(), 256);
    CHECK(left == in);
}

TEST_CASE("adding or removing an effect leaves the others of its kind playing") {
    auto scene = twoChannelScene();
    auto echo = pluginrack::makeDefaultDelayEffect(5);
    echo.timeMs = 100.0f;
    echo.feedback = 0.0f;
    echo.mix = 1.0f;
    auto other = pluginrack::makeDefaultDelayEffect(6);
    other.mix = 0.0f;
    scene.channels[0].chain = {{pluginrack::ChainItemType::Delay, 5}};
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);

    using Effects = std::vector<pluginrack::DelayEffect>;
    for (const auto& [before, after] : {std::pair<Effects, Effects>{{echo}, {other, echo}},
                                        std::pair<Effects, Effects>{{other, echo}, {echo}}}) {
        scene.channels[0].delayEffects = before;
        EngineHarness harness(scene, kFrames);
        // The smoothers settle, then a click goes in.
        for (int block = 0; block < 200; ++block) harness.renderBlock({});
        auto click = level(0.0f);
        click[0][0] = 1.0f;
        harness.renderBlock({click});
        harness.engine().setChannelDelays(1, after);
        // It comes back a tenth of a second later.
        float loudest = 0.0f;
        for (int block = 0; block < 30; ++block) {
            harness.renderBlock({});
            loudest = juce::jmax(loudest, harness.output(0).getMagnitude(0, 0, kFrames));
        }
        REQUIRE(loudest > 0.2f);
    }
}

TEST_CASE("disarming a track mid-take leaves the running take whole") {
    const juce::TemporaryFile temp("take");
    const auto folder = temp.getFile();
    REQUIRE(folder.createDirectory().wasOk());

    EngineHarness harness(twoChannelScene(), kFrames);
    auto& engine = harness.engine();
    engine.setRecordFolder(folder.getFullPathName());
    pluginrack::RecordFormat format;
    format.sample = pluginrack::WavSampleFormat::Float32;
    format.tap = pluginrack::RecordTapPoint::PreFader;
    engine.setRecordFormat(format);
    engine.setChannelRecordArmed(1, true);
    const auto started = engine.startRecording();
    INFO(started.error);
    REQUIRE(started.ok);

    const auto channelKind = pluginrack::RecordSourceKind::Channel;
    // Ten blocks each: armed, disarmed, armed again, with a level per phase.
    // Channel 2 is armed mid-take and belongs to the next take only.
    for (int phase = 0; phase < 3; ++phase) {
        engine.setChannelRecordArmed(1, phase != 1);
        engine.setChannelRecordArmed(2, phase != 0);
        CHECK(engine.isInRunningTake(channelKind, 1));
        CHECK_FALSE(engine.isInRunningTake(channelKind, 2));
        for (int block = 0; block < 10; ++block)
            harness.renderBlock({level(0.1f * static_cast<float>(phase + 1)), level(0.0f)});
    }
    CHECK(engine.getRecordDroppedFrames() == 0);
    REQUIRE(engine.stopRecording());
    CHECK_FALSE(engine.isInRunningTake(channelKind, 1));

    const juce::File take(started.folder);
    REQUIRE(take.findChildFiles(juce::File::findFiles, false, "*.wav").size() == 1);
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::AudioFormatReader> reader(
        wav.createReaderFor(take.getChildFile("ch1.wav").createInputStream().release(), true));
    REQUIRE(reader != nullptr);
    REQUIRE(reader->lengthInSamples == 30 * kFrames);
    juce::AudioBuffer<float> audio(1, 30 * kFrames);
    REQUIRE(reader->read(&audio, 0, 30 * kFrames, 0, true, false));
    for (int phase = 0; phase < 3; ++phase) {
        CAPTURE(phase);
        const float middle = audio.getSample(0, (10 * phase + 5) * kFrames);
        CHECK(std::abs(middle - 0.1f * static_cast<float>(phase + 1)) < 1.0e-4f);
    }
    reader.reset();
    folder.deleteRecursively();
}

TEST_CASE("auto trim reads a mono strip the same from a mic and from a file") {
    // A mic fills only the left side of a mono strip; a recorded file folded
    // to mono fills both. The learner must hear one channel either way.
    const auto measure = [](bool bothSides) {
        EngineHarness harness(twoChannelScene(), kFrames);
        auto& engine = harness.engine();
        engine.startChannelAutoTrim(1);
        double phase = 0.0;
        const double step = juce::MathConstants<double>::twoPi * 1000.0 / engine.getSampleRate();
        for (int block = 0; block < 4000; ++block) {
            std::array<std::vector<float>, 2> feed{std::vector<float>(kFrames),
                                                   std::vector<float>(kFrames, 0.0f)};
            for (auto& sample : feed[0]) {
                sample = 0.1f * static_cast<float>(std::sin(phase));
                phase += step;
            }
            if (bothSides) feed[1] = feed[0];
            harness.renderBlock({feed});
            const auto status = engine.getChannelAutoTrim(1);
            if (status.state == AudioEngine::AutoTrimState::Done) {
                REQUIRE(status.result.valid);
                return status.result.measuredLufs;
            }
        }
        FAIL("auto trim never finished");
        return 0.0f;
    };
    const float mic = measure(false);
    // One channel at -20 dBFS peak: 3 dB under the stereo reference tone.
    CHECK(std::abs(mic - -23.0f) < 0.15f);
    CHECK(std::abs(measure(true) - mic) < 0.05f);
}

TEST_CASE("a mini button acts on release and can be dragged off") {
    MiniButton button("x");
    button.setBounds(0, 0, 20, 20);
    int clicks = 0;
    button.setClickAction([&clicks] { ++clicks; });
    const auto inside = juce::Point<float>(10.0f, 10.0f);
    const auto outside = juce::Point<float>(60.0f, 10.0f);
    auto& component = static_cast<juce::Component&>(button);

    component.mouseDown(mouseAt(button, inside));
    CHECK(clicks == 0);
    component.mouseUp(mouseAt(button, inside));
    CHECK(clicks == 1);

    component.mouseDown(mouseAt(button, inside));
    component.mouseUp(mouseAt(button, outside));
    CHECK(clicks == 1);

    CHECK(component.keyPressed(juce::KeyPress(juce::KeyPress::spaceKey)));
    CHECK(clicks == 2);
    // A click must not leave the focus behind for the next space bar.
    CHECK_FALSE(button.getMouseClickGrabsKeyboardFocus());
    button.setEnabledState(false);
    CHECK_FALSE(component.keyPressed(juce::KeyPress(juce::KeyPress::spaceKey)));
    CHECK(clicks == 2);
}

TEST_CASE("plugin search matches words in any order across name and vendor") {
    const auto description = plugin("Pro-Q 4", "FabFilter");
    CHECK(PluginMenu::matchesSearch(description, ""));
    CHECK(PluginMenu::matchesSearch(description, "pro-q"));
    CHECK(PluginMenu::matchesSearch(description, "  FAB   q "));
    CHECK_FALSE(PluginMenu::matchesSearch(description, "fab reverb"));
}

TEST_CASE("plugin search adds the selected match once") {
    juce::Array<juce::PluginDescription> plugins{plugin("Alpha", "One"), plugin("Beta", "Two"),
                                                 plugin("Beta Max", "Two")};
    int calls = 0;
    juce::File chosen;
    int chosenId = 0;
    const auto panel = PluginMenu::createSearchPanel(
        plugins, [&](const juce::File& file, int uniqueId) {
            ++calls;
            chosen = file;
            chosenId = uniqueId;
        });
    auto* editor = dynamic_cast<juce::TextEditor*>(panel->getChildComponent(0));
    REQUIRE(editor != nullptr);
    editor->setText("beta", juce::dontSendNotification);
    editor->onTextChange();
    // Optional look at the panel: set the variable to a .png path.
    const auto image = juce::SystemStats::getEnvironmentVariable("PLUGINRACK_SEARCH_PNG", {});
    if (image.isNotEmpty()) {
        juce::FileOutputStream stream{juce::File(image)};
        juce::PNGImageFormat().writeImageToStream(
            panel->createComponentSnapshot(panel->getLocalBounds()), stream);
    }
    editor->onReturnKey();
    editor->onReturnKey();
    CHECK(calls == 1);
    CHECK(chosen.getFileName() == "Beta.vst3");
    CHECK(chosenId == plugin("Beta", "Two").uniqueId);
}
