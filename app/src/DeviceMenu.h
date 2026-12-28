#pragma once

#include <JuceHeader.h>

#include <functional>

namespace DeviceMenu {
// "Recording" source entries for a channel input menu: play a
// recorded WAV instead of a device. Pass nullptr for outputs.
struct RecordingChoices {
    // Take folders under the record folder, newest first
    // (<record folder>/<yyyymmdd_hhmmss>/<channel>.wav). Split parts in one
    // take are listed once, under their canonical track file.
    juce::Array<juce::File> takes;
    // The list is still being read, so it may be short or empty.
    bool stillReading = false;
    // Full path of the strip's current recording source, or empty.
    juce::String currentFile;
    std::function<void()> onBrowse;
    std::function<void(juce::File)> onChooseFile;
};

// The list is the same for both directions; only the header differs.
void showDeviceMenu(bool forInput, juce::Component& target, const juce::String& current,
                    const juce::StringArray& devices,
                    std::function<void(juce::String)> onChoose,
                    const RecordingChoices* recording = nullptr);
}
