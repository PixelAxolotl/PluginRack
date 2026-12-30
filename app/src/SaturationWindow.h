#pragma once

#include <JuceHeader.h>
#include <pluginrack/SaturationEffect.h>
#include "EffectGraphs.h"
#include "Theme.h"
#include "PresetSelector.h"
#include "ValueEditSlider.h"

#include <functional>

// Editor for the built-in saturation. Every control edits a copy of the
// effect and hands the whole struct back through ApplyCallback, like the other
// built-in windows.
class SaturationWindow final : public juce::DocumentWindow, private juce::Timer {
public:
    using ApplyCallback = std::function<void(const pluginrack::SaturationEffect&, bool bypassChanged)>;

    static constexpr int kWidth = theme::ui::kEffectWindowW;
    static constexpr int kGraphHeight = 170;
    static constexpr int kHeight = 380 + kGraphHeight + 8;

    SaturationWindow(const juce::String& title, const pluginrack::SaturationEffect& initialEffect, ApplyCallback apply);
    ~SaturationWindow() override = default;

    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void setBypassed(bool b);
    const pluginrack::SaturationEffect& getEffect() const { return effect; }
    void setEffect(const pluginrack::SaturationEffect& newEffect); // see effectedit::follow
    void closeButtonPressed() override;

    std::function<void()> onClose;
    // Owner-wired: the newest input/output peaks of this saturation, read from
    // the engine's lock-free meter. Left empty, the graph shows no live dot.
    std::function<pluginrack::SaturationLevels()> pullLevels;

private:
    void timerCallback() override;
    void syncControls();
    void setupKnob(ValueEditSlider& slider, juce::Label& label, const juce::String& name,
                   double min, double max, double step, double value, double defaultValue,
                   float pluginrack::SaturationEffect::*field, const juce::String& suffix, double scale);

    pluginrack::SaturationEffect effect;
    ApplyCallback apply;

    juce::Component content;
    effectgraphs::EffectGraphComponent graph;
    juce::Label modeLabel{"", "SATURATION"};
    juce::TextButton enableButton{"Enable"};
    PresetSelector presetSelector;
    ValueEditSlider drive;
    juce::Label driveLabel{"", "Drive"};
    ValueEditSlider tone;
    juce::Label toneLabel{"", "Tone"};
    ValueEditSlider mix;
    juce::Label mixLabel{"", "Mix"};
    ValueEditSlider output;
    juce::Label outputLabel{"", "Output"};
    juce::ComboBox curveCombo;
    juce::Label curveLabel{"", "Curve"};
    juce::ComboBox oversamplingCombo;
    juce::Label oversamplingLabel{"", "Oversampling"};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SaturationWindow)
};
