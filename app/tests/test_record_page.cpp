// The Record page and its patch bay, built without a window.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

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
