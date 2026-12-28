#pragma once

#include <JuceHeader.h>

#include <atomic>

#include "ParameterEvents.h"
#include "PluginIpcLayout.h"

// Lives in the isolated editor's process and forwards every edit made there to
// the app. The listener may fire on the plugin's audio or UI thread; the ring is
// the single-producer handoff the app drains on its message thread. A message
// dropped because the ring is full still consumes a sequence number, so the app
// sees the gap and repairs it with a full state push.
//
// Only edits may pass: the app answers each one by reading the editor's whole
// state and restoring it into the DSP child, which stops that plugin's audio for
// as long as the restore takes. It also marks the session as changed.
//
// An edit the app itself sent is echoed on purpose: that echo is the
// acknowledgement it waits for. It cannot loop, because the app drain never
// pushes back into toHost (see PluginHost::timerCallback).
class UiParamListener final : public juce::AudioProcessorParameter::Listener {
public:
    UiParamListener(pluginHostIpc::UiParamSection* target, juce::AudioProcessor* instance)
        : params(target), plugin(instance) {}

    // Nothing is forwarded while one of these lives. Restoring a state into the
    // editor makes the plugin report every parameter it moved, and the app
    // already has that state: it sent it.
    class Quiet {
    public:
        explicit Quiet(UiParamListener* listener) : owner(listener) { set(true); }
        ~Quiet() { set(false); }

    private:
        void set(bool quiet) {
            if (owner != nullptr) owner->quiet_.store(quiet, std::memory_order_relaxed);
        }

        UiParamListener* owner;
        JUCE_DECLARE_NON_COPYABLE(Quiet)
    };

    void parameterValueChanged(int parameterIndex, float newValue) override {
        if (plugin != nullptr && isMeterTick(*plugin, parameterIndex)) return;
        push(parameterIndex, newValue, 0);
    }

    void parameterGestureChanged(int parameterIndex, bool gestureIsStarting) override {
        push(parameterIndex, currentValue(parameterIndex),
             gestureIsStarting ? pluginHostIpc::kParamFlagGestureActive
                               : pluginHostIpc::kParamFlagGestureEnd);
    }

private:
    void push(int parameterIndex, float value, std::uint32_t flags) {
        if (params == nullptr || parameterIndex < 0) return;
        if (quiet_.load(std::memory_order_relaxed)) return;
        // The plugin's own text for this value travels with it: the app has no
        // instance to format the normalised value with. getText is a plugin
        // call that can take the message manager lock, so it stays on the
        // message thread - the editor's own gestures and the app drain both
        // arrive there, and a note from any other thread carries no text.
        const juce::String text =
            juce::MessageManager::existsAndIsCurrentThread()
                ? textFor(parameterIndex, value)
                : juce::String();
        const juce::ScopedLock lock(pushLock);
        pluginHostIpc::ParamMsg msg;
        msg.id = static_cast<std::uint32_t>(parameterIndex);
        msg.value = juce::jlimit(0.0f, 1.0f, value);
        msg.flags = flags;
        pluginHostIpc::paramTextSet(msg, text.toRawUTF8());
        pluginHostIpc::paramRingPush(params->toApp, msg);
    }

    juce::String textFor(int parameterIndex, float value) const {
        if (plugin == nullptr) return {};
        const auto* parameter = plugin->getParameters()[parameterIndex];
        if (parameter == nullptr) return {};
        return parameter->getText(value, pluginHostIpc::kParamTextBytes - 1);
    }

    float currentValue(int parameterIndex) const {
        if (plugin == nullptr) return 0.0f;
        const auto* parameter = plugin->getParameters()[parameterIndex];
        return parameter != nullptr ? parameter->getValue() : 0.0f;
    }

    pluginHostIpc::UiParamSection* params = nullptr; // owned by the shared mapping
    juce::AudioProcessor* plugin = nullptr; // owned by PluginUiHost::run()
    std::atomic<bool> quiet_{false};
    // The ring is single-producer, but the plugin may deliver listener
    // callbacks on more than one thread: serialise pushes here. The host has
    // no audio callback, so a short section is acceptable.
    juce::CriticalSection pushLock;
};
