#pragma once

#include <JuceHeader.h>

// True for a meter that the plugin moved while it rendered, which is no edit.
// VST3 plugins publish gain reduction and levels as output parameters, and JUCE
// reports those from the audio thread, up to once per block. They cannot be
// automated. The thread matters: a plugin may also keep an ordinary setting out
// of automation, and turning that one in the editor is an edit.
inline bool isMeterTick(const juce::AudioProcessor& plugin, int parameterIndex) {
    if (juce::MessageManager::existsAndIsCurrentThread()) return false;
    const auto* parameter = plugin.getParameters()[parameterIndex];
    return parameter != nullptr && !parameter->isAutomatable();
}
