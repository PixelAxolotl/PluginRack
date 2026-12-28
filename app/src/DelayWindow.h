#pragma once

#include <JuceHeader.h>
#include <pluginrack/DelayEffect.h>
#include "EffectGraphs.h"
#include "Theme.h"
#include "PresetSelector.h"
#include "ValueEditSlider.h"

#include <functional>

// Editor for the built-in delay. Every control edits a copy of the
// effect and hands the whole struct back through ApplyCallback, like the other
// built-in windows.
class DelayWindow final : public juce::DocumentWindow {
public:
    using ApplyCallback = std::function<void(const pluginrack::DelayEffect&, bool bypassChanged)>;

    static constexpr int kWidth = theme::ui::kEffectWindowW;
    static constexpr int kGraphHeight = 170;
    static constexpr int kHeight = 360 + kGraphHeight + 8;

    DelayWindow(const juce::String& title, const pluginrack::DelayEffect& initialEffect, ApplyCallback apply);
    ~DelayWindow() override = default;

    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void setBypassed(bool b);
    const pluginrack::DelayEffect& getEffect() const { return effect; }
    void setEffect(const pluginrack::DelayEffect& newEffect); // see effectedit::follow
    void closeButtonPressed() override;

    std::function<void()> onClose;

private:
    void syncControls();
    void setupKnob(ValueEditSlider& slider, juce::Label& label, const juce::String& name,
                   double min, double max, double step, double value, double defaultValue,
                   float pluginrack::DelayEffect::*field, const juce::String& suffix, double scale);

    pluginrack::DelayEffect effect;
    ApplyCallback apply;

    juce::Component content;
    effectgraphs::EffectGraphComponent graph;
    juce::Label modeLabel{"", "DELAY"};
    juce::TextButton enableButton{"Enable"};
    PresetSelector presetSelector;
    ValueEditSlider time;
    juce::Label timeLabel{"", "Time"};
    ValueEditSlider feedback;
    juce::Label feedbackLabel{"", "Feedback"};
    ValueEditSlider lowCut;
    juce::Label lowCutLabel{"", "Low Cut"};
    ValueEditSlider highCut;
    juce::Label highCutLabel{"", "High Cut"};
    ValueEditSlider mix;
    juce::Label mixLabel{"", "Mix"};
    juce::TextButton pingPongButton{"Ping-Pong"};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(DelayWindow)
};
