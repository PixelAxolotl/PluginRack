// What the isolated editor's process reports to the app as an edit. Every report
// ends in a full state restore at the DSP child, so the wrong ones are audible.

#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <thread>
#include <vector>

#include <JuceHeader.h>

#include "UiParamListener.h"

namespace {

// A real processor with a knob and a gain-reduction meter, wired to an in-memory
// ring instead of the shared section.
struct Editor {
    Editor() {
        plugin.addParameter(knob);
        plugin.addParameter(meter);
        knob->addListener(&listener);
        meter->addListener(&listener);
    }
    ~Editor() {
        knob->removeListener(&listener);
        meter->removeListener(&listener);
    }

    std::vector<pluginHostIpc::ParamMsg> received() {
        std::vector<pluginHostIpc::ParamMsg> messages;
        pluginHostIpc::ParamMsg message;
        while (pluginHostIpc::paramRingPop(section->toApp, message)) messages.push_back(message);
        return messages;
    }

    juce::ScopedJuceInitialiser_GUI gui; // this thread is the message thread
    juce::AudioProcessorGraph plugin; // owns both parameters
    juce::AudioParameterFloat* knob =
        new juce::AudioParameterFloat(juce::ParameterID{"gain", 1}, "Gain", 0.0f, 1.0f, 0.5f);
    juce::AudioParameterFloat* meter = new juce::AudioParameterFloat(
        juce::ParameterID{"gr", 1}, "Gain Reduction", juce::NormalisableRange<float>(0.0f, 1.0f),
        0.0f, juce::AudioParameterFloatAttributes().withAutomatable(false));
    std::unique_ptr<pluginHostIpc::UiParamSection> section =
        std::make_unique<pluginHostIpc::UiParamSection>();
    UiParamListener listener{section.get(), &plugin};
};

} // namespace

TEST_CASE("a knob turned in the isolated editor reaches the app") {
    Editor editor;
    editor.knob->beginChangeGesture();
    editor.knob->setValueNotifyingHost(0.75f);
    editor.knob->endChangeGesture();

    const auto messages = editor.received();
    REQUIRE(messages.size() == 3);
    CHECK(messages[0].flags == pluginHostIpc::kParamFlagGestureActive);
    CHECK(messages[1].flags == 0);
    CHECK(messages[1].value == 0.75f);
    CHECK(messages[1].text[0] != '\0');
    CHECK(messages[2].flags == pluginHostIpc::kParamFlagGestureEnd);
}

TEST_CASE("restoring a state into the isolated editor is not an edit") {
    Editor editor;
    {
        const UiParamListener::Quiet quiet(&editor.listener);
        editor.knob->setValueNotifyingHost(0.25f);
    }
    CHECK(editor.received().empty());
    // Nor does the app take it for a lost edit, which would cost the same push.
    CHECK(pluginHostIpc::paramRingLostMessages(editor.section->toApp) == 0);

    editor.knob->setValueNotifyingHost(0.75f);
    CHECK(editor.received().size() == 1);
}

TEST_CASE("a meter that moves while the plugin renders is not an edit") {
    Editor editor;
    std::thread([&] { editor.meter->setValueNotifyingHost(0.4f); }).join();
    CHECK(editor.received().empty());

    // Some plugins report real edits from their audio thread as well.
    std::thread([&] { editor.knob->setValueNotifyingHost(0.4f); }).join();
    CHECK(editor.received().size() == 1);

    // On the message thread it is a setting the user changed that the plugin
    // keeps out of automation.
    editor.meter->setValueNotifyingHost(0.6f);
    CHECK(editor.received().size() == 1);
}
