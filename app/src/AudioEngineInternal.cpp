#include "AudioEngineInternal.h"

#include "AppPaths.h"
#include "CrashContext.h"
#include "DeviceBackend.h"

#include <pluginrack/AudioDeviceProbe.h>

#include <algorithm>
#include <cstdint>
#include <string>

namespace audioengine_detail {

// A removed insert or strip is stopped after stateLock is released:
// closeFloatingEditor must run on the message thread and stopChildHost joins
// the sandbox process, so neither may happen while render() holds the lock.
// The UI host stops here too: its close/kill can block, and a removed slot
// must not orphan its editor process.
void retireInsert(AudioEngine::InsertSlot& slot) {
    slot.pluginHost.closeFloatingEditor();
    slot.pluginHost.stopUiHost();
    slot.pluginHost.stopChildHost();
    slot.pluginHost.releaseResources();
}
template <typename Strip>
void retireStripInserts(Strip& strip) {
    for (auto& insert : strip.inserts) retireInsert(*insert);
}
// Text the audio thread publishes while it renders an insert, so a crash inside
// the plugin names the insert instead of just naming a module offset
// (CrashContext.h). Built once, on the message thread, when the insert is
// created; the registry keeps the text alive for the life of the process.
// When the child-process renderer lands, append its mode here ("child" vs
// "in-process") - see the parked plan, section 6.0.
const char* makeCrashLabel(const juce::String& stripName, std::uint32_t insertId,
                           const juce::String& pluginName, const juce::String& pluginPath) {
    const auto strip = stripName.isNotEmpty() ? stripName : juce::String("output");
    const auto text = strip.toStdString() + " insert " + std::to_string(insertId) + " \""
                      + pluginName.toStdString() + "\" ["
                      + juce::File(pluginPath).getFileName().toStdString() + "]";
    return crash_context::registerLabel(text);
}
template <typename Strip>
bool isStripNameTaken(const std::vector<std::unique_ptr<Strip>>& strips,
                      std::uint32_t selfId, const juce::String& trimmed) {
    for (const auto& strip : strips) {
        if (strip != nullptr && strip->id != selfId
            && strip->name.trim().equalsIgnoreCase(trimmed))
            return true;
    }
    return false;
}
// A single-client driver reports its own bare wording ("No such device");
// the engine's own message adds the endpoint after a colon. Both mean the same
// refusal, so the retry predicate has to accept either spelling.
bool isNoSuchDeviceError(const juce::String& message) {
    return message.containsIgnoreCase("No such device");
}

// The engine calls this template from more than one unit; instantiate every
// strip kind once so each caller links the same specialisation.
template void retireStripInserts(AudioEngine::Channel& strip);
template void retireStripInserts(AudioEngine::Output& strip);
template void retireStripInserts(AudioEngine::Bus& strip);

template bool isStripNameTaken(const std::vector<std::unique_ptr<AudioEngine::Channel>>& strips,
                               std::uint32_t selfId, const juce::String& trimmed);
template bool isStripNameTaken(const std::vector<std::unique_ptr<AudioEngine::Output>>& strips,
                               std::uint32_t selfId, const juce::String& trimmed);
template bool isStripNameTaken(const std::vector<std::unique_ptr<AudioEngine::Bus>>& strips,
                               std::uint32_t selfId, const juce::String& trimmed);
} // namespace audioengine_detail
