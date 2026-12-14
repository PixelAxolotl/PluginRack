#pragma once

#include <JuceHeader.h>

#include <functional>

#include "AudioEngine.h"

// "Learn" button for a channel's trim control. A click listens to the channel
// for about ten seconds (progress shown on the button), then sets the trim to
// hit -18 LUFS without the peak exceeding -3 dBFS, as one change. The button
// then offers "Undo" for that change. A correction outside the trim range is
// reported in a message box. The host supplies the channel id (it can change
// with the selected strip) and is told the applied value so it can refresh its
// knob.
class AutoTrimButton final : public juce::TextButton, private juce::Timer {
public:
    AutoTrimButton(AudioEngine& engine, std::function<std::uint32_t()> channelIdSource);
    ~AutoTrimButton() override;

    // Called after the trim was changed by learn or undo.
    std::function<void(float newTrimDb)> onTrimApplied;

    // Re-reads engine state; call when the selected channel changes.
    void syncToChannel();

private:
    enum class Mode { Idle, Learning, CanUndo };

    void clicked() override;
    void timerCallback() override;
    void finish(const AudioEngine::AutoTrimStatus& status);
    void setMode(Mode m);
    static juce::String describe(const pluginrack::AutoTrimResult& result, float appliedTrimDb);

    AudioEngine& audioEngine;
    std::function<std::uint32_t()> channelIdSource;
    Mode mode = Mode::Idle;
    std::uint32_t watchedChannel = 0;
    float undoTrimDb = 0.0f;
    float appliedTrimDb = 0.0f;
    bool sawLearning = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(AutoTrimButton)
};
