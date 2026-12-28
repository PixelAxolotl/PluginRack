#pragma once

#include <JuceHeader.h>
#include <pluginrack/ReverbEffect.h>
#include "EffectGraphs.h"
#include "Theme.h"
#include "PresetSelector.h"
#include "ValueEditSlider.h"

#include <functional>

// Editor for the built-in reverb. Every control edits a copy of the
// effect and hands the whole struct back through ApplyCallback, like the other
// built-in windows.
class ReverbWindow final : public juce::DocumentWindow {
public:
    using ApplyCallback = std::function<void(const pluginrack::ReverbEffect&, bool bypassChanged)>;

    static constexpr int kWidth = theme::ui::kEffectWindowW;
    static constexpr int kGraphHeight = 170;
    static constexpr int kHeight = 360 + kGraphHeight + 8;

    ReverbWindow(const juce::String& title, const pluginrack::ReverbEffect& initialEffect, ApplyCallback apply);
    ~ReverbWindow() override = default;

    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void setBypassed(bool b);
    const pluginrack::ReverbEffect& getEffect() const { return effect; }
    void setEffect(const pluginrack::ReverbEffect& newEffect); // see effectedit::follow
    void closeButtonPressed() override;

    std::function<void()> onClose;

private:
    void syncControls();
    void setupKnob(ValueEditSlider& slider, juce::Label& label, const juce::String& name,
                   double min, double max, double step, double value, double defaultValue,
                   float pluginrack::ReverbEffect::*field, const juce::String& suffix, double scale);

    pluginrack::ReverbEffect effect;
    ApplyCallback apply;

    juce::Component content;
    effectgraphs::EffectGraphComponent graph;
    juce::Label modeLabel{"", "REVERB"};
    juce::TextButton enableButton{"Enable"};
    PresetSelector presetSelector;
    ValueEditSlider size;
    juce::Label sizeLabel{"", "Size"};
    ValueEditSlider damping;
    juce::Label dampingLabel{"", "Damping"};
    ValueEditSlider preDelay;
    juce::Label preDelayLabel{"", "Pre-delay"};
    ValueEditSlider width;
    juce::Label widthLabel{"", "Width"};
    ValueEditSlider mix;
    juce::Label mixLabel{"", "Mix"};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ReverbWindow)
};
