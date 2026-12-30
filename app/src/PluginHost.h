#pragma once

#include <JuceHeader.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "ParameterMetadata.h"
#include "PluginProcessHost.h"
#include "PluginParamMirror.h"
#include "PluginUiHostClient.h"

// Tracks the plugin file currently inside plugin code so a crash can be blamed
// on it, and remembers plugins that crashed the app while loading. A plugin
// that faults in its own DllMain cannot be caught in-process, so a crashed
// plugin is recorded and refused on later loads until the list is cleared.
namespace PluginLoadGuard {
void begin(const juce::File& file);   // any thread
void end();                           // any thread
juce::String currentLoadingPlugin();  // empty when nothing is loading
juce::File blockedListFile();
bool isBlocked(const juce::File& file);
void block(const juce::File& file);
int clearBlocked();                   // returns how many entries were dropped
} // namespace PluginLoadGuard

// Records plugin faults that killed a child host, persisted in faults.json.
// Unlike the load blocklist (which refuses to load), fault records only warn.
namespace PluginFaultGuard {
juce::File faultsFile();
// Appends one record (idempotent on path within a short window is not required;
// the caller dedupes via InsertSlot::faultRecorded). Returns true on success.
bool record(const juce::String& path, int exitCode, std::uint32_t insertId);
int clear(); // returns how many entries dropped
} // namespace PluginFaultGuard

class PluginHost : private juce::AudioProcessorParameter::Listener,
                   private juce::AudioProcessorListener,
                   private juce::Timer {
public:
    // Result of instantiating a VST3 file. The instance is shared so it can be
    // built on a worker thread (instantiation blocks for as long as the plugin
    // takes to initialise) and then adopted on the message thread, where
    // prepareToPlay must run: some plugins synchronise with it.
    struct LoadedPlugin {
        std::shared_ptr<juce::AudioPluginInstance> instance;
        juce::String path;
        juce::String name;
        juce::String error;
        // 2 when a side-chain input bus was enabled at instantiate time, 0
        // when the plugin offers none or refused it. processBlock uses this
        // to decide whether a four-channel composite is legal.
        int sideChainChannels = 0;
    };

    PluginHost();
    ~PluginHost();

    // Reads a bundle's descriptions. The enumeration loads the plugin binary and
    // asks its factory for its classes, which takes seconds for some VST3s
    // (Native Instruments' Raum needs ~3.3 s) and runs in a child process so the
    // message thread never waits and a plugin that faults while scanning cannot
    // take the app down. Any thread.
    static juce::Array<juce::PluginDescription> scanFile(const juce::File& file,
                                                         juce::String& error);

    // The scan itself. Loads the plugin into the calling process: only the
    // --scan-plugin child process uses this.
    static juce::Array<juce::PluginDescription> scanFileInProcess(const juce::File& file,
                                                                  juce::String& error);

    // A description as one line of JSON, for the child-process handover.
    static juce::String describeAsJson(const juce::PluginDescription& description);

    // Creates the instance for an already scanned description and configures its
    // buses and state. Message thread only: JUCE creates instances there, and
    // loading the plugin's DLL on one thread and using it on another faults
    // inside some VST3s (Native Instruments' Raum and Replika).
    static LoadedPlugin instantiate(const juce::PluginDescription& description,
                                    const juce::File& file, double sampleRate, int bufferSize,
                                    const juce::String& stateBase64 = {});

    // scanFile plus instantiate, for callers already on the message thread.
    // pluginUniqueId selects the class inside a multi-class bundle; 0 falls
    // back to the bundle's first class.
    static LoadedPlugin loadFromFile(const juce::File& file, double sampleRate,
                                     int bufferSize, const juce::String& stateBase64 = {},
                                     int pluginUniqueId = 0);
    // Message thread: takes over the instance and prepares it to play.
    // The instance renders in this process, so its editor and parameters are
    // the ones the rack shows and edits. UniqueId and state are accepted for
    // the callers that already resolved them; loadFromFile selected the class
    // by id and instantiate applied the state before adoption.
    void adopt(const LoadedPlugin& loaded, const juce::String& stateBase64 = {},
               int pluginUniqueId = 0);

    // stateBase64 is an opaque blob previously returned by getStateAsBase64;
    // when non-empty it is applied before the plugin is prepared to play, so
    // a restored slot comes back with the settings it was saved with.
    // pluginUniqueId names the class inside a multi-class bundle.
    juce::String loadPlugin(const juce::File& file, const juce::String& stateBase64 = {},
                            int pluginUniqueId = 0);
    // Captures the plugin's own state (parameters, programs) as base64 text.
    // Empty when no plugin is loaded or the plugin exposes no state.
    juce::String getStateAsBase64() const;
    // Bounded capture of the plugin's state. Child slots ask the child with
    // the 500 ms control timeout; a timeout keeps the last known blob and
    // marks it stale, or unavailable when no blob was ever known. Slots
    // without a child use the in-process instance directly; that path enters
    // plugin code and is not time-bounded.
    struct StateCapture {
        juce::String base64;
        bool stale = false;
        bool unavailable = false;
        std::int64_t capturedAtMs = 0;
    };
    // timeoutMs bounds the child control call; the default is the save budget
    // of 500 ms. A zero timeout still returns the last confirmed state.
    StateCapture captureState(int timeoutMs = 500) const;
    // Pushes a saved state into the live instance. Used by value-only scene
    // recall: the instance and its editor stay alive, only its settings change.
    // Message thread. Returns false with `error` when the state cannot be
    // decoded or the child does not answer.
    bool applyState(const juce::String& stateBase64, int timeoutMs, juce::String& error);
    // One shared wall-clock budget for every child insert in the current render
    // block. render() calls this once per block, so N child slots cannot each
    // spend half a block and overrun it N times. Without a call, each slot keeps
    // its own per-block deadline.
    static void beginChildBlockBudget(double sampleRate, int frames) noexcept;
    // Child-fetch wait summed over the current render block, ns. Feeds the
    // slow-render stage timing in AudioEngine::render.
    static std::uint64_t childWaitNanosThisBlock() noexcept;
    void prepareToPlay(double sampleRate, int samplesPerBlock);
    void releaseResources();
    // Renders the instance that owns the editor and the parameters the rack
    // exposes. A helper process would receive the audio instead, leaving the
    // visible plugin with dead meters and every edit inaudible, so this class
    // never hands a block to another process.
    void processBlock(juce::AudioBuffer<float>& buffer, bool bypassed = false);
    // Side-chained render: channels 2 and 3 of the composite are the side-chain
    // input. A plugin without an enabled side-chain bus ignores the pointers
    // and renders the main stereo block, so the caller can always pass them.
    void processBlock(juce::AudioBuffer<float>& buffer, bool bypassed, const float* sideChainL,
                      const float* sideChainR, int sideChainFrames);
    // Two-phase child render for parallel wavefront execution across independent
    // strips. submitChildBlock copies audio and wakes the child without waiting;
    // when it returns true, the caller must call finishChildBlock with the same
    // buffer view once sibling strips have submitted. Zero added latency.
    bool submitChildBlock(juce::AudioBuffer<float>& buffer, bool bypassed, const float* sideChainL,
                          const float* sideChainR, int sideChainFrames);
    void finishChildBlock(juce::AudioBuffer<float>& buffer);

    // --- Fault containment: child-process DSP ------------------------------
    // Off unless loadChildHost() is called. Once a slot is published its
    // renderer is fixed: a launch failure leaves it in-process (the caller just
    // does not call loadChildHost), and a later child death leaves it DRY until
    // the slot is rebuilt. Nothing here ever switches a live slot to the
    // in-process instance; see
    // docs/superpowers/specs/2026-11-13-fault-containment-ipc.md §3.2.
    struct ChildHostStatus {
        bool enabled = false;
        bool failed = false;
        int exitCode = 0;
        };

    // Spawns the child, waits for HOSTREADY, pushes the saved state and the
    // current format. Worker thread only (it waits for the plugin to load).
    // Returns false with `error` set; the caller then publishes an in-process
    // slot, which is a launch failure, not a degraded child slot.
    bool loadChildHost(const juce::File& file, int pluginUniqueId, const juce::String& stateBase64,
                       double sampleRate, int bufferSize, int readyTimeoutMs,
                       juce::String& error);
    // Takes over a child that a worker already spawned and handshook, so the
    // insert load path never blocks the message thread on plugin loading.
    // Pushes state and the format; returns false if the child cannot take them.
    bool adoptChildHost(std::unique_ptr<PluginProcessHost> host, const juce::String& stateBase64,
                        double sampleRate, int bufferSize, int timeoutMs, juce::String& error);
    // Takes over a child the worker already handshook AND formatted: state was
    // empty for a new insert, prepare() ran on the worker, and latencySamples
    // was queried there. Message thread only. Publishes without blocking, so
    // it must not call setState, prepare, or latencySamples. Rejects (and
    // reaps) a null or dead child.
    bool adoptPreparedChildHost(std::unique_ptr<PluginProcessHost> host, double sampleRate,
                                int bufferSize, int latencySamples, juce::String& error);
    // Records the plugin file and class for the UI host without building an
    // instance. Message thread. A child-only slot never runs loadChildHost's
    // bookkeeping, so the add path calls this on both branches; adoptChildHost
    // itself leaves the identity alone.
    void setPluginIdentity(const juce::File& file, int pluginUniqueId);
    // Mirrors an editor-side parameter change into the child. The value is
    // normalised (0..1), the same domain the plugin reports.
    //
    // Wired since 25 Nov 2026: while a child is published, the message-thread
    // timer drains the edits parameterValueChanged recorded into paramMirror_
    // and pushes them here; a full ring or a gap the child counted is repaired
    // with a full state push (scheduleParamResync). The listener itself never
    // pushes - it may run on the plugin's audio thread and the ring is
    // single-producer - so the audio thread only pays one atomic store per edit.
    bool setChildParameter(int parameterIndex, float normalisedValue);
    // Forwards a rack-side edit to the isolated editor's instance (automation,
    // program change). The UI host applies it on its own message thread and
    // its listener echoes it back over the toApp ring, so the timer drain
    // below must never feed that echo back here. A full ring does not drop
    // the edit: the latest value per index waits in pendingUiHostParams_ and
    // the timer retries it while the UI host is alive. Message thread.
    // Returns false when no UI host is running or its ring refused the edit
    // (the value is still remembered for retry).
    bool pushParameterToHost(int parameterIndex, float normalisedValue);
    // Observes edits the isolated editor made (knobs turned in the embedded
    // window). The timer drain calls it once per edit, after pushing the edit
    // to the DSP child. The rack sets it to forward into
    // PluginKnobWatcher::setRemoteValue (including the gesture flag and the
    // plugin's own display text) so the touch strip follows the editor and
    // reads in the plugin's scale; it must never call back into
    // pushParameterToHost. Message thread. Empty by default.
    void setRemoteParameterObserver(
        std::function<void(int, float, bool gestureStart, bool gestureEnd,
                           const juce::String& text)> observer);
    // Clears a gesture the isolated editor holds when a UI gap proves an edit
    // was lost (the gesture-end message itself may be the loss). The rack sets
    // it to PluginKnobWatcher::resetRemoteGesture. Message thread. Empty by
    // default.
    void setRemoteGestureResetObserver(std::function<void()> observer);
    // Unpublishes the child and kills it. Only safe once the audio thread can no
    // longer reach this host: killAndReap() closes the Win32 events and unmaps
    // the shared views submitBlock/fetchBlock use. A caller that has not
    // unlinked the slot first must use detachChildHost().
    void stopChildHost();
    // Unpublishes the child without reaping it and returns the old pointer, so
    // the caller decides *when* the killAndReap() is safe. The audio thread
    // reads childHost_ with acquire and only dereferences the pointer it got,
    // so after this exchange it either holds nothing from this host or holds a
    // shared_ptr the caller owns too; a caller that detaches while holding the
    // engine stateLock (render() holds it across processBlock) knows the audio
    // thread is out of submitBlock/fetchBlock before it reaps. Null when the
    // slot had no child.
    std::shared_ptr<PluginProcessHost> detachChildHost();
    bool childHostEnabled() const {
        return childHost_.load(std::memory_order_acquire) != nullptr;
    }
    // Renderer mode is fixed for the life of the slot (spec §3.2). 0 = in-process, 1 = child.
    int rendererMode() const { return rendererMode_.load(std::memory_order_acquire); }
    ChildHostStatus childHostStatus() const;
    int childProcessId() const;

    double getSampleRate() const;
    int getBufferSize() const;

    bool hasPlugin() const;
    // The hosted instance (message thread only, may be null). The caller must
    // not keep it across insert removal - the rack's generic parameter panel
    // re-reads it on every refresh for exactly that reason.
    juce::AudioPluginInstance* getInstance() const;
    // Monotonic count of parameter edits made since the instance was adopted.
    // The autosave uses it to notice knobs turned inside a plugin editor
    // without capturing the (comparatively expensive) plugin state blob.
    std::uint64_t getParameterRevision() const {
        return parameterRevision_.load(std::memory_order_relaxed);
    }
    // Lock-free cached latency: refreshed on load/prepare/bypass so the
    // latency report never blocks on pluginLock.
    int getLatencySamples() const;
    // Bumped when the instance reports that its processing latency changed
    // (AudioProcessorListener). The callback may run on any thread and only
    // touches this counter; the owner queries and rebuilds elsewhere.
    std::uint64_t getLatencyRevision() const {
        return latencyRevision_.load(std::memory_order_acquire);
    }
    // Returns false when the plugin lock is held by the audio thread or a child
    // does not answer in time (the caller keeps the previous value and retries
    // later).
    bool refreshLatencyCache();
    // Parameter metadata for the rack's generic panel. Values are normalised
    // 0..1 (the domain AudioProcessorParameter reports); the text fields are
    // display strings. Message/worker thread only: it allocates and, for a
    // child slot, waits on the control channel.
    using ParameterInfo = pluginrack::ParameterMetadata;
    // Asks the child for its parameter list (a child slot) or builds the
    // same list from the in-process instance. Stores the result for
    // parameterInfo(). Returns false with `error` when the child does not
    // answer or no instance is loaded.
    bool requestParameterInfo(int timeoutMs, juce::String& error);
    // Same without holding up the caller: a child is asked on a worker. `done`
    // runs on the message thread, at once when the list is already stored, and
    // not at all when this host is destroyed first. Message thread.
    void requestParameterInfoAsync(int timeoutMs,
                                   std::function<void(bool, const juce::String&)> done);
    // Last list stored by requestParameterInfo. Copy; the caller may hold it
    // across threads while a later request replaces the stored list.
    std::vector<ParameterInfo> parameterInfo() const;
    void showEditor();
    // --- Remote editor: out-of-process UI host -----------------------------
    // True for every child-hosted slot, not only an already-started client:
    // the DSP child proves the slot renders out of process, so its editor
    // must live there too. In-process slots (--in-process-dsp) stay false.
    // Message thread.
    bool hasRemoteEditor() const;
    // The editor process goes through three states: not there, starting, and
    // running (loaded, restored, alive). Only a running one takes commands, and
    // no command waits for its answer: pumpRemoteEditor() collects it. The
    // rules for what to do in which state live in RemoteEditorPolicy.h.
    static constexpr int kEditorStartTimeoutMs = 20000;
    // Sends the editor to the given physical client rectangle in the app
    // (converted by the caller) and reveals it. Never starts one: false with
    // remoteEditorError() set unless it is running and not busy.
    bool showEditorInBay(void* parentHwnd, int clientX, int clientY, int width, int height);
    // Lays out and scales a running, hidden editor without revealing it, so a
    // preloaded host settles its size before the click. No-op when the host is
    // not running. Message thread.
    bool prepareEditorInBay(void* parentHwnd, int clientX, int clientY, int width, int height);
    // Takes the editor off screen; its process stays alive. Message thread.
    void hideEditorInBay();
    // Collects finished commands and sends queued ones. The parameter timer
    // calls it too; the rack calls it to react sooner. Message thread.
    void pumpRemoteEditor();
    bool remoteEditorRunning() const;
    // Running, sent to a bay, and not hidden since.
    bool remoteEditorShown() const;
    // Running, but still working on its last command.
    bool remoteEditorBusy() const;
    // The last showEditorInBay() was refused by the plugin or timed out.
    bool remoteEditorRefusedShow() const;
    // Launches the UI host and returns once the process exists; the caller
    // polls pollStartUiHost() from a timer, so nothing waits for the plugin's
    // load. True when it already runs or loads. A stopUiHost that lands during
    // the load drops the client instead of installing it. Message thread.
    bool beginStartUiHost(const juce::String& stateBase64, void* parentHwnd, int timeoutMs,
                          juce::String& error);
    // 1 = ready (client installed), 0 = still loading, -1 = failed. Message
    // thread.
    int pollStartUiHost(juce::String& error);
    // True while beginStartUiHost's host is still loading.
    bool remoteEditorStarting() const;
    // Asks the UI host to exit; a worker waits for it. Idempotent. Message
    // thread.
    void stopUiHost();
    juce::String remoteEditorError() const;
    int remoteEditorWidth() const;
    int remoteEditorHeight() const;
    // Native HWND of the isolated editor, or null while its host is down.
    // Lets the rack thumbnail the remote editor the same way it did the
    // in-process one. Message thread.
    void* remoteEditorHwnd() const;
    // Move-gate telemetry from the UI host (0 while its host is down).
    std::uint64_t remoteGateStrips() const;
    std::uint64_t remoteGateRegates() const;
    std::uint64_t remoteGateReentrant() const;
    // Channel-view docking: create an editor the caller owns and embeds inline
    // (addAndMakeVisible). Hides any floating window first. Returns null when
    // the plugin has no editor; destroy with destroyDockEditor.
    juce::AudioProcessorEditor* createEditorForDock();
    void destroyDockEditor(juce::AudioProcessorEditor* editor);
    void closeFloatingEditor();
    void editorBeingDeleted(juce::AudioProcessorEditor* editor);
    void clearEditorWindow(juce::DocumentWindow* window);
    void closeEditorWindow(juce::DocumentWindow* window);

private:
    void parameterValueChanged(int parameterIndex, float newValue) override;
    void parameterGestureChanged(int parameterIndex, bool gestureIsStarting) override;
    void audioProcessorChanged(juce::AudioProcessor* processor,
                               const ChangeDetails& details) override;
    // Parameter values already arrive through the per-parameter listeners;
    // these three exist only to satisfy juce::AudioProcessorListener.
    void audioProcessorParameterChanged(juce::AudioProcessor*, int, float) override {}
    void audioProcessorParameterChangeGestureBegin(juce::AudioProcessor*, int) override {}
    void audioProcessorParameterChangeGestureEnd(juce::AudioProcessor*, int) override {}
    void attachParameterListeners();
    void detachParameterListeners();

    // Child parameter forwarding (see setChildParameter). The listener records
    // into paramMirror_; this timer is the only producer into the IPC ring, so
    // both are message thread and the ring's single-producer contract holds.
    void timerCallback() override;
    void pushPendingChildParameters();
    void startChildParamForwarding();
    void stopChildParamForwarding();
    PluginParamMirror paramMirror_;
    // Baseline for the gap counter the child maintains: a new value means it
    // dropped an edit while draining, which only a full state push repairs.
    std::uint64_t observedParamGapCount_ = 0;

    std::shared_ptr<juce::AudioPluginInstance> plugin;
    mutable juce::CriticalSection pluginLock;
    std::atomic<std::uint64_t> parameterRevision_{0};
    std::atomic<std::uint64_t> latencyRevision_{0};
    juce::MidiBuffer midiBuffer;
    double currentSampleRate = 48000.0;
    int currentBufferSize = 256;
    bool prepared = false;
    std::atomic<int> cachedLatencySamples_{0};
    // Last latency the child reported in a fetched block header. The audio
    // thread compares the header against this and bumps latencyRevision_ on a
    // change, which is what makes AudioEngine::pollPluginLatencyChanges see a
    // child slot's live latency change at all (an in-process slot is covered by
    // audioProcessorChanged). Raw value, not clamped, so a plugin that reports
    // the same invalid number every block cannot bump the revision each block.
    std::atomic<int> childLatencySeen_{0};
    // Last parameter list stored by requestParameterInfo, guarded by
    // pluginLock like the instance it describes. parameterInfoLoaded_ is the
    // cache flag: metadata never changes for a loaded instance, so a second
    // call serves the stored list with no child round trip. A reload clears it
    // through invalidateParameterInfoCache, which also bumps
    // parameterInfoGeneration_ so a fetch that raced the reload refuses to
    // publish stale metadata. Reset whenever a different instance/child is
    // loaded.
    std::vector<ParameterInfo> parameterInfo_;
    bool parameterInfoLoaded_ = false;
    std::atomic<std::uint64_t> parameterInfoGeneration_{0};
    void invalidateParameterInfoCache();
    static bool fetchChildParameterInfo(PluginProcessHost& host, int timeoutMs,
                                        std::vector<ParameterInfo>& info, juce::String& error);
    // Refuses a list fetched before a reload.
    bool storeParameterInfo(std::vector<ParameterInfo> info, std::uint64_t fetchGeneration,
                            juce::String& error);

    // Child-process DSP state. childScratch_ is sized in prepareToPlay and is
    // the only buffer the audio thread hands to the child, so a failed block
    // can never have mutated the caller's live audio.
    // Published atomically so the audio thread can never observe a
    // half-torn pointer (fix 2 of the resume gate). A slot whose renderer
    // mode is "child" keeps reading dry when this is null.
    //
    // Two ways out, and the difference is the caller's lock discipline:
    // stopChildHost() unpublishes *and* reaps in one call, so it requires that
    // the audio thread can no longer reach this slot (the insert is unlinked,
    // or the audio device is stopped); detachChildHost() only unpublishes and
    // hands the caller the pointer, which is what a reload needs because the
    // slot stays live while its child is replaced.
    std::atomic<std::shared_ptr<PluginProcessHost>> childHost_{};
    std::atomic<int> rendererMode_{0}; // 0 = in-process, 1 = child (fix 1)
    juce::AudioBuffer<float> childScratch_;
    // Four-channel working buffer for the side-chained in-process render: 0/1
    // are the main block, 2/3 the side-chain. Allocated once in the
    // constructor like childScratch_, never on the audio thread.
    juce::AudioBuffer<float> sideChainComposite_;
    // Last processed stereo block. If a state capture or apply is holding
    // pluginLock, repeat it for one block instead of letting dry audio through
    // and clicking the level. Audio-thread owned; never resized after the
    // constructor.
    juce::AudioBuffer<float> lastWet_;
    int lastWetFrames_ = 0;
    std::atomic<bool> hasLastWet_{false};
    std::atomic<int> sideChainChannels_{0};
    std::atomic<double> playSampleRate_{48000.0};
    std::atomic<int> playBufferSize_{256};
    std::atomic<int> childBlockDeadlineMs_{10};
    std::atomic<int> childConsecutiveMisses_{0};
    // Continuous time the slot has been missing blocks, in block durations. A
    // latch needs the run to span a second: three consecutive misses is 10-30 ms
    // of wall time and one scheduling hiccup (page fault, autosave, a plugin
    // state push) would otherwise bury the slot for the session.
    std::atomic<int> childMissRunMs_{0};
    std::atomic<bool> childFailed_{false};
    // Blocks to skip before probing a failed child again. A latched slot renders
    // dry and waits this long between attempts, so a wedge costs one deadline
    // wait per second instead of one per block - and a hiccup is not terminal.
    std::atomic<int> childRetryCountdown_{0};

    // Continuous-miss budget before a slot is declared failed, in milliseconds
    // of block time (see noteChildMiss).
    static constexpr int kChildMissLatchMs = 1000;
    // Floor wait for a slot whose shared block budget is already spent: long
    // enough for a ready child to answer. It can overrun the shared budget
    // by up to ~1 ms per late slot; that bounded overrun buys no dry click.
    // Matches the 1 ms granularity of remainingChildBudgetMs.
    static constexpr int kChildBudgetFloorMs = 1;

    void noteChildMiss();
    // Records the latency a just-fetched child block carried. Audio thread:
    // one relaxed read, and a store plus a revision bump only when the child's
    // report changed. Keeping childLatencySeen_ raw means a plugin that keeps
    // reporting an invalid value settles after one bump instead of one per block.
    void noteChildLatency(const PluginProcessHost& host);
    // Shared publication half of adoptChildHost/adoptPreparedChildHost: reset
    // the miss counters, store the play format and latency, publish the host,
    // set child renderer mode, and arm parameter forwarding. Never blocks.
    void publishPreparedChildHost(std::shared_ptr<PluginProcessHost> host, double sampleRate,
                                  int bufferSize, int latencySamples);

    // Full-state recovery for parameter traffic the child could not receive.
    // Coalesced: one pending push, one snapshot, one push per round. The
    // snapshot has to read this object (the editor instance's state, the child
    // host pointer), so it is taken on the message thread; only the blocking
    // control request runs on a detached worker, which is handed the child host
    // by shared_ptr and value copies of the snapshot and never touches `this`.
    // paramResyncAlive_ keeps a queued callback off a destroyed host.
    //
    // Ticket protocol (no second flag, so no lost wakeup): a request is one
    // bump of neededGen; `active` says who owes the round. A requester that
    // finds a round in flight never has to signal it directly - the round
    // compares neededGen against the generation it snapshotted when it ends and
    // books one more round when they differ. Leaving active set while that
    // rearm is queued, and clearing it before the closing recheck, is what
    // makes a preemption between the two impossible to lose a request to.
    struct ResyncState {
        std::atomic<std::uint64_t> neededGen{0};
        std::atomic<bool> active{false};
    };
    void scheduleParamResync();
    // The round body, message thread only: snapshot and hand the blocking push
    // to the worker. Called by scheduleParamResync and by the rearm, which is
    // why it re-reads the generation instead of taking one from its caller.
    void startParamResyncRound();
    juce::String editorStateAsBase64();
    std::shared_ptr<ResyncState> paramResyncState_{std::make_shared<ResyncState>()};
    std::shared_ptr<std::atomic<bool>> paramResyncAlive_{
        std::make_shared<std::atomic<bool>>(true)};

    juce::DocumentWindow* editorWindow = nullptr;

    // --- Remote editor state (message thread only) --------------------------
    // The plugin file and class the DSP child was started for: the UI host
    // needs both, and the child host itself does not expose them.
    juce::File uiPluginFile_;
    int uiPluginUniqueId_ = 0;
    std::unique_ptr<PluginUiHostClient> uiClient_;
    // Stable audio-thread pointer to the slot's client. The client object
    // outlives stopUiHost (which only closes it), so the render tap never
    // observes a destroyed client. Null while no client exists. The section
    // itself stays mapped until in-flight writers drain in close().
    std::atomic<PluginUiHostClient*> uiAudioClient_{nullptr};
    juce::String remoteEditorError_;
    // Bumps on every stopUiHost: a start that was already pending must not
    // install its client after the stop. stopUiHost never runs on the audio
    // thread; the timer calls it on the message thread.
    std::atomic<std::uint64_t> uiGeneration_{0};
    // Generation captured by beginStartUiHost; pollStartUiHost drops the
    // client when a stopUiHost landed during the load.
    std::uint64_t uiStartGeneration_ = 0;
    // Rack edits the toHost ring refused (full ring or dead client), latest
    // value per index, retried by the timer while the UI host is alive.
    // Message thread only. Cleared when the UI host stops or a new plugin
    // loads. Deliberately not a DSP state resync: the UI host is the stale
    // side, so a resync would push stale UI state over the correct child.
    std::map<int, float> pendingUiHostParams_;
    void retryPendingUiHostParameters();
    // Editor edits sometimes exist only inside the plugin's own model and are
    // rejected as host parameter writes (Ozone's EQ: setParamNormalized returns
    // kResultFalse, the audio and the state stay unchanged, while the same move
    // inside its editor works). For those, the editor instance's state is the
    // only route to the DSP child, so a completed editor edit schedules a state
    // push. Debounced and throttled: a drag pushes once, at the end.
    void noteRemoteEditorEdit(bool gestureEnd);
    void maybeResyncStateFromEditor(bool force);
    bool editorStatePushPending_ = false;
    std::uint64_t lateStateSeq_ = 0;
    double lastRemoteEditorEditMs_ = 0.0;
    double lastEditorStatePushMs_ = 0.0;
    // Sees isolated-editor edits after the timer drain pushed them to the
    // child (see timerCallback). Set by the rack to the knob watcher; never
    // calls pushParameterToHost.
    std::function<void(int, float, bool gestureStart, bool gestureEnd,
                       const juce::String& text)> remoteParamObserver_;
    std::function<void()> remoteGestureResetObserver_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PluginHost)
};
