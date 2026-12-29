#pragma once
#include <JuceHeader.h>
#include <pluginrack/GeneratorEffect.h>
#include "PresetSelector.h"
#include "ValueEditSlider.h"
#include "Theme.h"

// Editor for the built-in test-tone generator: waveform, level in dBFS, tone
// frequency, sweep range/length, replace-or-add and mute. Same callback
// contract as the other built-in windows (whole effect + "bypass changed").
class GeneratorWindow final : public juce::DocumentWindow {
public:
    using ApplyCallback = std::function<void(const pluginrack::GeneratorEffect&, bool bypassChanged)>;
    static constexpr int kWidth = theme::ui::kEffectWindowW;
    static constexpr int kHeight = 264;

    GeneratorWindow(const juce::String& title, const pluginrack::GeneratorEffect& initialEffect,
                    ApplyCallback apply);
    ~GeneratorWindow() override = default;

    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void setBypassed(bool b);
    void closeButtonPressed() override { if (onClose) onClose(); }
    std::function<void()> onClose;
    const pluginrack::GeneratorEffect& getEffect() const { return effect; }
    void setEffect(const pluginrack::GeneratorEffect& newEffect); // see effectedit::follow

private:
    pluginrack::GeneratorEffect effect;
    ApplyCallback apply;
    juce::Component content;
    juce::Label modeLabel{"GENERATOR", "GENERATOR"};
    juce::TextButton enableButton{"Enable"};
    PresetSelector presetSelector;
    juce::ComboBox waveformCombo;
    juce::TextButton muteButton{"Mute"};
    juce::TextButton addButton{"Add to signal"};
    ValueEditSlider level, frequency, sweepStart, sweepEnd, sweepSeconds;
    juce::Label levelLabel{"", "Level"}, frequencyLabel{"", "Frequency"},
        sweepStartLabel{"", "Sweep from"}, sweepEndLabel{"", "Sweep to"},
        sweepSecondsLabel{"", "Sweep time"};
    juce::Label hintLabel;

    void syncControls();
    void updateVisibility();
    void push(bool bypassChanged = false) { if (apply) apply(effect, bypassChanged); }
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(GeneratorWindow)
};
