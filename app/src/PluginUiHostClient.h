#pragma once

#include <JuceHeader.h>

#include "NamedEvent.h"
#include "NamedSection.h"
#include "PluginHostIpc.h"

#include <functional>

// App-side owner of one out-of-process plugin editor (stability isolation,
// UI side). The UI host process owns the plugin instance and its editor
// window; this class starts it, forwards show/hide/close/state commands and
// reaps it. It never renders audio and never opens a device.
//
// Threading contract: message thread only. Every command is one request in
// flight: it waits for responseSeq to catch up before publishing the next
// one (the host refuses more than one outstanding command), then waits for
// the answer inside a bounded timeout. Nothing here ever runs on the audio
// thread, and nothing allocates there either.
class PluginUiHostClient {
public:
    PluginUiHostClient() = default;
    ~PluginUiHostClient();

    // Starts the same executable with --plugin-ui-host for `file`, passing
    // the app parent HWND so the host embeds the editor during startup, then
    // waits up to timeoutMs for hostReady. Pushes stateBase64 when non-empty
    // once the host is ready. Message thread only (bounded wait).
    // A channelName that is empty gets a per-process unique one.
    bool start(const juce::File& file, int uniqueId, const juce::String& channelName,
               const juce::String& stateBase64, void* parentHwnd, int timeoutMs,
               juce::String& error);
    // Moves/resizes the embedded editor. Physical client coordinates: the
    // caller converts with peer->globalToLocal, then scales, before passing
    // them here; they are published as-is. Message thread.
    bool show(void* parentHwnd, int clientX, int clientY, int width, int height,
              juce::String& error);
    // Hides the editor window; the host process stays alive. Message thread.
    bool hide(juce::String& error);
    // Pushes an automation/program edit into the UI host's instance. The host
    // applies it on its message thread and its parameter listener echoes it
    // back over the toApp ring, so the app must never feed that echo back
    // here. Lock-free; message thread.
    bool pushParameterToHost(int parameterIndex, float normalisedValue);
    // Drains every editor-side edit the UI host pushed into the toApp ring,
    // calling sink(index, normalisedValue) once per edit. Lock-free; the only
    // consumer must be the app message thread (PluginHost::timerCallback).
    void drainParameterEdits(const std::function<void(int, float)>& sink);
    // Asks the UI host for UiOp::getState and returns the base64 blob, or
    // empty with error set. Message thread (bounded wait).
    juce::String stateAsBase64(int timeoutMs, juce::String& error);
    // Asks the host to exit, waits briefly, kills and reaps it. Idempotent.
    // Message thread only (bounded wait).
    void close();
    bool isAlive() const;
    void* editorHwnd() const;
    int editorWidth() const;
    int editorHeight() const;
    int processId() const;

private:
    bool uiCall(pluginHostIpc::UiOp op, int timeoutMs, juce::String& error);
    void setShowFields(void* parentHwnd, int x, int y, int width, int height);
    static bool setUiPayload(pluginHostIpc::UiSection& ui, const juce::String& text,
                             juce::String& error);
    juce::String outputAfterExit();
    void teardown();
    // Kills a running child, waits briefly, then tears everything down.
    // Safe when nothing is running. Message thread.
    void abort();

    std::unique_ptr<juce::ChildProcess> child;
    juce::String channelName_;
    pluginHostIpc::NamedSection uiSection;
    pluginHostIpc::NamedSection uiParamSection;
    pluginHostIpc::NamedEvent requestEvent;
    pluginHostIpc::NamedEvent responseEvent;
    bool launched = false;
    void* cachedEditorHwnd_ = nullptr;
    int cachedEditorWidth_ = 0;
    int cachedEditorHeight_ = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PluginUiHostClient)
};
