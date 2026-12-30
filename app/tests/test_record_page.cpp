// The Record page and its patch bay, built without a window.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include <memory>
#include <optional>

#include "support/EngineHarness.h"

#include "RecordView.h"

namespace {

struct Takes {
    juce::File folder = juce::File::getSpecialLocation(juce::File::tempDirectory)
                            .getChildFile("pluginrack_page_" + juce::Uuid().toString());
    Takes() { REQUIRE(folder.createDirectory().wasOk()); }
    ~Takes() { folder.deleteRecursively(); }
};

pluginrack::Scene oneStrip() {
    pluginrack::Scene scene;
    scene.schemaVersion = 1;
    scene.sampleRate = 48000;
    scene.bufferFrames = 64;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "Strip 1";
    channel.layout = pluginrack::ChannelLayout::Stereo;
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "Main";
    scene.outputs.push_back(output);
    return scene;
}

bool showsText(const juce::Component& root, const juce::String& text) {
    if (const auto* label = dynamic_cast<const juce::Label*>(&root))
        if (label->getText().containsIgnoreCase(text)) return true;
    for (const auto* child : root.getChildren())
        if (showsText(*child, text)) return true;
    return false;
}

} // namespace

TEST_CASE("the record page still says after the stop that the take has gaps") {
    const juce::ScopedJuceInitialiser_GUI gui;
    const Takes takes;
    EngineHarness harness(oneStrip(), 8192);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    engine.setRecordFormat({pluginrack::WavSampleFormat::Pcm24, pluginrack::RecordTapPoint::PreFader});
    engine.setChannelRecordArmed(1, true);
    engine.setOutputRecordArmed(1, true);
    REQUIRE(engine.startRecording().ok);
    // Far faster than real time, so the disk falls behind.
    const std::vector<float> x(8192, 0.25f);
    // Bounded, so a very fast disk cannot fill itself.
    for (int i = 0; i < 20000 && engine.getRecordDroppedFrames() == 0; ++i)
        harness.renderBlock({{{x, x}}});
    REQUIRE(engine.stopRecording());
    REQUIRE(engine.getRecordDroppedFrames() > 0);
    {
        RecordView view(engine);
        CHECK(showsText(view, "has gaps"));
    }

    // The next take starts clean.
    REQUIRE(engine.startRecording().ok);
    REQUIRE(engine.stopRecording());
    RecordView view(engine);
    CHECK_FALSE(showsText(view, "has gaps"));
}

namespace {

// The patch bay's card area: it grows with the cards it was last built from.
const juce::Component* canvasOf(const juce::Component& patch) {
    for (const auto* child : patch.getChildren())
        if (const auto* viewport = dynamic_cast<const juce::Viewport*>(child))
            return viewport->getViewedComponent();
    return nullptr;
}

double millisecondsSince(double start) {
    return juce::Time::getMillisecondCounterHiRes() - start;
}

void fillTakes(const juce::File& folder, int count) {
    for (int i = 0; i < count; ++i) {
        const auto take = folder.getChildFile("take " + juce::String(i));
        REQUIRE(take.createDirectory().wasOk());
        REQUIRE(take.getChildFile("a.wav").create().wasOk());
    }
}

const juce::ComboBox* takeComboOf(const juce::Component& patch) {
    for (const auto* child : patch.getChildren())
        if (const auto* combo = dynamic_cast<const juce::ComboBox*>(child)) return combo;
    return nullptr;
}

} // namespace

TEST_CASE("the patch bay rests while the page around it is not showing") {
    const juce::ScopedJuceInitialiser_GUI gui;
    EngineHarness harness(oneStrip(), 64);
    auto& engine = harness.engine();
    juce::Component page; // never on screen
    PatchView patch(engine);
    page.addChildComponent(patch);
    patch.setSize(800, 600);
    patch.setVisible(true);
    const int before = canvasOf(patch)->getHeight();

    engine.setChannelRecordArmed(1, true);
    engine.setOutputRecordArmed(1, true);
    juce::MessageManager::getInstance()->runDispatchLoopUntil(800);
    CHECK(canvasOf(patch)->getHeight() == before);
}

TEST_CASE("listing takes does not hold up the window on a slow folder") {
    const juce::ScopedJuceInitialiser_GUI gui;
    const Takes takes;
    fillTakes(takes.folder, 3000);
    EngineHarness harness(oneStrip(), 64);
    auto& engine = harness.engine();

    const auto start = juce::Time::getMillisecondCounterHiRes();
    engine.setRecordFolder(takes.folder.getFullPathName());
    engine.listRecordedTakes(1000);
    const double first = millisecondsSince(start);
    CAPTURE(first);
    CHECK(first < 150.0);

    int listed = 0;
    for (int i = 0; i < 600 && listed != 1000; ++i) {
        juce::Thread::sleep(50);
        listed = engine.listRecordedTakes(1000).size();
    }
    CHECK(listed == 1000);
}

TEST_CASE("opening a take with many files does not hold up the window") {
    const juce::ScopedJuceInitialiser_GUI gui;
    const Takes takes;
    const auto take = takes.folder.getChildFile("take");
    REQUIRE(take.createDirectory().wasOk());
    for (int i = 0; i < 600; ++i)
        REQUIRE(take.getChildFile("track " + juce::String(i) + ".wav").create().wasOk());
    EngineHarness harness(oneStrip(), 64);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    PatchView patch(engine);
    patch.setSize(800, 600);

    const auto start = juce::Time::getMillisecondCounterHiRes();
    patch.showPlayback(take);
    const double opening = millisecondsSince(start);
    CAPTURE(opening);
    CHECK(opening < 200.0);
}

TEST_CASE("the patch bay drops a take that turned out to be gone") {
    const juce::ScopedJuceInitialiser_GUI gui;
    const Takes takes;
    fillTakes(takes.folder, 3);
    EngineHarness harness(oneStrip(), 64);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    PatchView patch(engine);
    patch.setSize(800, 600);

    patch.showPlayback(takes.folder.getChildFile("deleted take"));
    patch.catchUp();
    REQUIRE(takeComboOf(patch) != nullptr);
    CHECK(takeComboOf(patch)->getNumItems() == 3);
}

TEST_CASE("takes are listed when the strip menu is first opened") {
    const juce::ScopedJuceInitialiser_GUI gui;
    const Takes takes;
    fillTakes(takes.folder, 3000);
    EngineHarness harness(oneStrip(), 64);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    juce::Thread::sleep(4000);
    CHECK(engine.listRecordedTakes(1000).size() == 1000);
}

TEST_CASE("the list of takes says when it is not complete yet") {
    const juce::ScopedJuceInitialiser_GUI gui;
    const Takes takes;
    fillTakes(takes.folder, 3000);
    EngineHarness harness(oneStrip(), 64);
    auto& engine = harness.engine();
    const auto waitForList = [&engine] {
        for (int i = 0; i < 600 && !engine.recordedTakesListed(); ++i) {
            juce::Thread::sleep(50);
            engine.listRecordedTakes();
        }
        return engine.recordedTakesListed();
    };
    engine.setRecordFolder(takes.folder.getFullPathName());
    CHECK_FALSE(engine.recordedTakesListed());
    REQUIRE(waitForList());

    // A take that has just ended is not in the old list.
    engine.setChannelRecordArmed(1, true);
    REQUIRE(engine.startRecording().ok);
    harness.renderBlock({});
    REQUIRE(engine.stopRecording());
    CHECK_FALSE(engine.recordedTakesListed());
    CHECK(waitForList());
}

TEST_CASE("closing does not wait for a long listing of takes") {
    const juce::ScopedJuceInitialiser_GUI gui;
    const Takes takes;
    fillTakes(takes.folder, 6000);
    std::optional<EngineHarness> harness;
    harness.emplace(oneStrip(), 64);
    harness->engine().setRecordFolder(takes.folder.getFullPathName());
    harness->engine().listRecordedTakes();

    const auto start = juce::Time::getMillisecondCounterHiRes();
    harness.reset();
    const double closing = millisecondsSince(start);
    CAPTURE(closing);
    CHECK(closing < 250.0);
}

TEST_CASE("closing does not wait for a long read of a take") {
    const juce::ScopedJuceInitialiser_GUI gui;
    const Takes takes;
    const auto take = takes.folder.getChildFile("take");
    REQUIRE(take.createDirectory().wasOk());
    for (int i = 0; i < 3000; ++i)
        REQUIRE(take.getChildFile("track " + juce::String(i) + ".wav").create().wasOk());
    EngineHarness harness(oneStrip(), 64);
    auto& engine = harness.engine();
    engine.setRecordFolder(takes.folder.getFullPathName());
    auto patch = std::make_unique<PatchView>(engine);
    patch->setSize(800, 600);
    patch->showPlayback(take);

    const auto start = juce::Time::getMillisecondCounterHiRes();
    patch.reset();
    const double closing = millisecondsSince(start);
    CAPTURE(closing);
    CHECK(closing < 250.0);
}
