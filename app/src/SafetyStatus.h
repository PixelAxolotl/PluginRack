#pragma once

#include <JuceHeader.h>

#include <pluginrack/SafetyWarnings.h>

class AudioEngine;

// Reads the live engine's cached clip latches, assigned devices, mute/solo
// flags and active routing. Message thread; never mutates the engine or mix.
// resolvedDefaultOutputName defaults to the cached device-enumeration value.
pluginrack::SafetyWarnings evaluateLiveWarnings(
    const AudioEngine& engine, const juce::String& resolvedDefaultOutputName = {});

// Accessible text status for clipping and feedback warnings. A Label so
// assistive technology reads the warning text; it changes nothing else.
class SafetyWarningBar final : public juce::Label {
public:
    SafetyWarningBar();

    bool setWarnings(const pluginrack::SafetyWarnings& warnings);
    int preferredHeight() const;

    void paint(juce::Graphics& g) override;

private:
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SafetyWarningBar)
};
