#pragma once

#include <JuceHeader.h>

#include "NamedEvent.h"
#include "NamedSection.h"
#include "PluginHostIpc.h"

#include <array>
#include <cstdint>
#include <functional>
#include <thread>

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

    // Warm hosts normally stop consuming audio when they leave the bay. With
    // this on, a prepared host keeps the feed, so its meters and elapsed-clock
    // state stay live while another editor is docked. Costs each hidden plugin
    // its prepared DSP buffers (measured ~90 MB per plugin in the test scene).
    static void setKeepWarmAudioEnabled(bool enabled);
    static bool keepWarmAudioEnabled();

    // Starts the same executable with --plugin-ui-host for `file`, passing
    // the app parent HWND for lifetime tracking, then waits up to timeoutMs for
    // hostReady. Pushes non-empty stateBase64 once ready. The editor stays
    // hidden until show() supplies its bay rect. Message thread only (bounded wait).
    // A channelName that is empty gets a per-process unique one.
    bool start(const juce::File& file, int uniqueId, const juce::String& channelName,
               const juce::String& stateBase64, void* parentHwnd, int timeoutMs,
               juce::String& error);
    // Launches the host process and returns once it exists, without waiting
    // for hostReady. The caller polls pollStart() from a timer so a warm-up
    // never blocks the message thread for the plugin's load time.
    bool beginStart(const juce::File& file, int uniqueId, const juce::String& channelName,
                    const juce::String& stateBase64, void* parentHwnd, int timeoutMs,
                    juce::String& error);
    // Completes beginStart: 1 = ready (state pushed), 0 = still loading,
    // -1 = failed with error set. Idempotent after a failure.
    int pollStart(juce::String& error);
    bool isStarting() const { return starting_; }
    // Moves/resizes the embedded editor. Physical client coordinates: the
    // caller converts with peer->globalToLocal, then scales, before passing
    // them here; they are published as-is. Message thread.
    bool show(void* parentHwnd, int clientX, int clientY, int width, int height,
              juce::String& error);
    // Positions and scales the hidden editor without revealing it, so the
    // plugin settles its size before the first show. Same rect contract as
    // show(); the editor stays hidden and no audio is fed. Message thread.
    bool prepare(void* parentHwnd, int clientX, int clientY, int width, int height,
                 juce::String& error);
    // Hides the editor window; the host process stays alive. Message thread.
    bool hide(juce::String& error);
    // Pushes an automation/program edit into the UI host's instance. The host
    // applies it on its message thread and its parameter listener echoes it
    // back over the toApp ring, so the app must never feed that echo back
    // here. Lock-free; message thread.
    bool pushParameterToHost(int parameterIndex, float normalisedValue);
    // Drains every editor-side edit the UI host pushed into the toApp ring,
    // calling sink(index, normalisedValue, gestureStart, gestureEnd, text) once
    // per edit, where text is the plugin's own display string for that value
    // (empty when the host could not format it) and the gesture flags mirror
    // kParamFlagGestureActive / kParamFlagGestureEnd on the message. Returns
    // true when it observed a new loss: a sequence gap between two delivered
    // edits, or a pending drop with no later message
    // (paramRingLostMessages(toApp)). Each detected loss bumps the ring's
    // paramGapCount once, the same convention the child uses for its own
    // drain gaps. A pending drop is reported once per pending count: the
    // baseline resets when the count returns to 0. Lock-free; the only
    // consumer must be the app message thread (PluginHost::timerCallback).
    bool drainParameterEdits(
        const std::function<void(int, float, bool gestureStart, bool gestureEnd,
                                 const juce::String& text)>& sink);
    // 2-arg wrapper for callers that ignore gestures (diagnostics). Drops the
    // flags and the loss report.
    void drainParameterEdits(const std::function<void(int, float)>& sink);
    // Asks the UI host for UiOp::getState and returns the base64 blob, or
    // empty with error set. Message thread (bounded wait).
    juce::String stateAsBase64(int timeoutMs, juce::String& error);
    bool stateReplyPending() const { return lateState_; }
    bool stateReplyReady() const;
    // Publishes pre-insert stereo audio into the isolated editor's ring. Audio
    // thread safe: never allocates, blocks, or logs. A no-op unless the editor
    // is shown.
    void publishAudio(const juce::AudioBuffer<float>& buffer, int frames, double sampleRate,
                      int blockSize) noexcept;
    // Count of audio blocks the isolated editor has processed, or 0 when the
    // channel is not mapped. Message thread while the client is alive; do not
    // call concurrently with close().
    std::uint64_t audioBlocksProcessed() const noexcept;
    // Asks the host to exit, waits briefly, kills and reaps it. Idempotent.
    // Message thread only (bounded wait).
    void close();
    bool isAlive() const;
    void* editorHwnd() const;
    int editorWidth() const;
    int editorHeight() const;
    int processId() const;
    // Move-gate telemetry from the child (0 when unmapped). Message thread.
    std::uint64_t gateStrips() const;
    std::uint64_t gateRegates() const;
    std::uint64_t gateReentrant() const;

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
    void startWatcher();
    void stopWatcher();
    juce::String channelName_;
    // toApp drain state (message thread only): the last delivered sequence
    // for gap detection, and the last reported pending-drop count so one
    // pending drop is not reported on every tick.
    std::uint64_t lastToAppSeq_ = 0;
    std::uint64_t reportedToAppPending_ = 0;
    pluginHostIpc::NamedSection uiSection;
    pluginHostIpc::NamedSection uiParamSection;
    std::atomic<bool> audioOpen_{false};
    std::atomic<bool> prepared_{false};
    static std::atomic<bool> keepWarmAudio_;
    std::atomic<int> audioWriters_{0};
    std::array<float, pluginHostIpc::kMaxBlockFrames * 2> audioScratch_{};
    pluginHostIpc::NamedEvent requestEvent;
    pluginHostIpc::NamedEvent responseEvent;
    bool launched = false;
    bool lateState_ = false; // Message thread; the timed-out read still owns the command slot.
    // Death watch: the child can die without a command in flight (a crash in
    // its editor), and isAlive() must go false within ~100 ms of the exit so
    // the rack never shows a dead editor. The watcher only touches atomics
    // and the raw child handle: it never joins, closes or deletes, so it
    // cannot block the message thread it reports to. teardown()/close() stop
    // and join it, never from inside itself.
    std::thread watchThread_;
    std::atomic<bool> watchStop_{false};
    std::atomic<bool> alive_{false};
    std::atomic<std::uintptr_t> cachedEditorHwndValue_{0};
    // Last host PID seen in the section, kept after teardown closes the
    // mapping so a failed start can still name (and the caller can probe) the
    // process it started. Reset on every start.
    std::atomic<int> lastHostPid_{0};
    int cachedEditorWidth_ = 0;
    int cachedEditorHeight_ = 0;
    // beginStart/pollStart state: the host is loading until pollStart sees
    // kUiReadyLoaded (and pushes pendingStateBase64_) or fails.
    bool starting_ = false;
    juce::File pendingFile_;
    juce::String pendingStateBase64_;
    double startDeadlineMs_ = 0.0;
    int startTimeoutMs_ = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PluginUiHostClient)
};
