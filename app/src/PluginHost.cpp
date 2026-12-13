#include "PluginHost.h"

#include "AppPaths.h"
#include "PluginPrepare.h"
#include "Theme.h"

#include <pluginrack/SceneLimits.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>
#include <functional>

namespace {
class PluginWindow final : public juce::DocumentWindow {
public:
    PluginWindow(PluginHost& ownerRef, juce::AudioProcessorEditor* editorRef)
        : juce::DocumentWindow(editorRef != nullptr ? editorRef->getName() : juce::String("Plugin"),
                               juce::Colours::lightgrey, juce::DocumentWindow::allButtons),
          owner(ownerRef), editor(editorRef) {
        setUsingNativeTitleBar(true);
        setContentOwned(editorRef, true);
        setResizable(true, true);
        setResizeLimits(200, 150, 10000, 10000);

        int width = 320;
        int height = 240;
        if (editorRef != nullptr) {
            width = juce::jmax(240, editorRef->getWidth());
            height = juce::jmax(180, editorRef->getHeight());
        }
        // Open over the app window on the screen the app is on, not on the
        // primary display; oversized editors are capped to that screen.
        theme::ui::placeWindowOverApp(*this, width, height);
        setVisible(true);
    }

    void closeButtonPressed() override {
        // Deleting a window from inside its own close-button callback is fragile:
        // defer so the button can finish dispatching first. The owner may destroy
        // the window before the message arrives, so guard with a weak pointer.
        juce::Component::SafePointer<PluginWindow> safe(this);
        juce::MessageManager::callAsync([safe] {
            if (safe != nullptr) safe->owner.closeEditorWindow(safe.getComponent());
        });
    }

    ~PluginWindow() override {
        owner.editorBeingDeleted(editor);
        owner.clearEditorWindow(this);
        editor = nullptr;
    }

private:
    PluginHost& owner;
    juce::AudioProcessorEditor* editor = nullptr;
};

// One VST3 format manager for the whole app: the scene loader instantiates on
// the message thread while the Add-VST path instantiates on a worker, and the
// manager caches the opened bundle per format instance. Serialise the calls
// because it is not thread-safe.
juce::AudioPluginFormatManager& sharedFormatManager() {
    // Deliberately process-lifetime: the format manager caches opened VST3
    // bundles, so it must outlive every host and worker that uses it.
    static auto* manager = [] {
        auto* registered = new juce::AudioPluginFormatManager();
        registered->addFormat(std::make_unique<juce::VST3PluginFormat>());
        return registered;
    }();
    return *manager;
}

juce::CriticalSection& sharedFormatLock() {
    static juce::CriticalSection lock;
    return lock;
}

// Serialises the crash-tracking slot writes: two workers loading plugins at
// once must never copy into the same path buffer concurrently. The crash
// handler (currentLoadingPlugin) stays lock-free - it can fire while this
// lock is held, and it only reads published counters.
juce::CriticalSection& loadGuardLock() {
    static juce::CriticalSection lock;
    return lock;
}

// Double-buffered so the crash handler can read the path while a worker writes
// the next one: no allocation, no lock, and never a half-written string.
constexpr std::size_t kMaxTrackedPath = 1024;
char trackedPaths[2][kMaxTrackedPath] = {};
std::atomic<int> trackedIndex{0};
std::atomic<bool> tracking{false};

struct ScopedPluginLoadMark {
    explicit ScopedPluginLoadMark(const juce::File& file) : path(file) {
        if (path.getFullPathName().isNotEmpty()) {
            PluginLoadGuard::begin(path);
            armed = true;
        }
    }
    ~ScopedPluginLoadMark() {
        if (armed) PluginLoadGuard::end();
    }

    juce::File path;
    bool armed = false;
};

// Control ops (load, state, prepare) may take half a second; status queries
// (latency, meters) must answer inside a tenth of that or the caller uses its
// cached value.
constexpr int kChildControlTimeoutMs = 500;
constexpr int kChildQueryTimeoutMs = 100;
} // namespace

namespace PluginLoadGuard {

void begin(const juce::File& file) {
    const auto path = file.getFullPathName();
    const juce::ScopedLock lock(loadGuardLock());
    const int next = 1 - trackedIndex.load(std::memory_order_relaxed);
    tracking.store(false, std::memory_order_release);
    const auto* utf8 = path.toRawUTF8();
    const auto length = std::min<std::size_t>(std::strlen(utf8), kMaxTrackedPath - 1);
    std::memcpy(trackedPaths[next], utf8, length);
    trackedPaths[next][length] = '\0';
    trackedIndex.store(next, std::memory_order_release);
    tracking.store(true, std::memory_order_release);
}

void end() {
    const juce::ScopedLock lock(loadGuardLock());
    tracking.store(false, std::memory_order_release);
}

juce::String currentLoadingPlugin() {
    if (!tracking.load(std::memory_order_acquire)) return {};
    const auto index = trackedIndex.load(std::memory_order_acquire);
    return juce::String::fromUTF8(trackedPaths[index]);
}

juce::File blockedListFile() {
    return appPaths::file("plugins/blocked-plugin-loads.txt");
}

bool isBlocked(const juce::File& file) {
    const auto list = blockedListFile();
    if (!list.existsAsFile()) return false;
    const auto target = file.getFullPathName();
    juce::StringArray lines;
    lines.addLines(list.loadFileAsString());
    for (const auto& line : lines) {
        if (line.trim() == target) return true;
    }
    return false;
}

void block(const juce::File& file) {
    const auto path = file.getFullPathName();
    if (path.isEmpty() || isBlocked(file)) return;
    auto list = blockedListFile();
    list.getParentDirectory().createDirectory();
    list.appendText(path + "\n");
}

int clearBlocked() {
    auto list = blockedListFile();
    if (!list.existsAsFile()) return 0;
    juce::StringArray lines;
    lines.addLines(list.loadFileAsString());
    lines.removeEmptyStrings();
    const int count = lines.size();
    list.deleteFile();
    return count;
}

} // namespace PluginLoadGuard

namespace PluginFaultGuard {

juce::File faultsFile() {
    return appPaths::file("plugins/faults.json");
}

bool record(const juce::String& path, int exitCode, std::uint32_t insertId) {
    if (path.isEmpty()) return false;
    // Serialises the read-modify-write below: two fault reports must not
    // interleave. The only caller (AudioEngine::drainChildFaults, message
    // thread) never holds this lock, so nothing can invert against it.
    const juce::ScopedLock lock(loadGuardLock());
    auto file = faultsFile();
    file.getParentDirectory().createDirectory();

    juce::var root;
    if (file.existsAsFile()) {
        root = juce::JSON::parse(file.loadFileAsString());
        const bool usable = root.getDynamicObject() != nullptr
            && root.getDynamicObject()->getProperty("faults").getArray() != nullptr;
        if (!usable) {
            // Keep the evidence instead of silently replacing it.
            juce::File bad(file.getFullPathName() + ".bad");
            (void) bad.deleteFile();
            (void) file.copyFileTo(bad);
            auto* o = new juce::DynamicObject();
            o->setProperty("faults", juce::var(juce::Array<juce::var>{}));
            root = juce::var(o);
        }
    } else {
        auto* o = new juce::DynamicObject();
        o->setProperty("faults", juce::var(juce::Array<juce::var>{}));
        root = juce::var(o);
    }
    auto* obj = root.getDynamicObject();
    if (obj == nullptr) return false;
    auto faultsVar = obj->getProperty("faults");
    juce::Array<juce::var> faults;
    if (auto* arr = faultsVar.getArray()) faults = *arr;

    auto* entry = new juce::DynamicObject();
    entry->setProperty("path", path);
    entry->setProperty("exitCode", "0x" + juce::String::toHexString(exitCode).paddedLeft('0', 8).toUpperCase());
    entry->setProperty("insertId", (int)insertId);
    entry->setProperty("time", juce::Time::getCurrentTime().toISO8601(true));
    faults.add(juce::var(entry));

    while (faults.size() > 100) faults.remove(0);

    auto* out = new juce::DynamicObject();
    out->setProperty("faults", juce::var(faults));
    return file.replaceWithText(juce::JSON::toString(juce::var(out), true));
}

int clear() {
    auto file = faultsFile();
    if (!file.existsAsFile()) return 0;
    juce::var root = juce::JSON::parse(file.loadFileAsString());
    int count = 0;
    if (auto* obj = root.getDynamicObject()) {
        if (auto* arr = obj->getProperty("faults").getArray()) count = arr->size();
    }
    file.deleteFile();
    return count;
}

} // namespace PluginFaultGuard

PluginHost::PluginHost() {
    // Allocate the child scratch once, here, and never again: prepareToPlay can
    // run on the audio thread at device start, so resizing it there raced a
    // message-thread prepare and corrupted the heap (0xC0000374 at device open
    // with the child host enabled). 8192 frames stereo is 64 KB per insert.
    childScratch_.setSize(2, pluginHostIpc::kMaxBlockFrames, false, true, true);
    sideChainComposite_.setSize(4, pluginHostIpc::kMaxBlockFrames, false, true, true);
    lastWet_.setSize(2, pluginHostIpc::kMaxBlockFrames, false, true, true);
}

PluginHost::~PluginHost() {
    // PluginHost is message-thread owned: every member below, the editor
    // window and the parameter bindings assume that. The only off-thread code
    // is the parameter resync, which reads this object on the message thread
    // and then runs its blocking push on a detached worker that holds nothing
    // but a shared_ptr to the child host. Flip the token first so a queued
    // callback drops instead of touching a half-destroyed host.
    paramResyncAlive_->store(false, std::memory_order_release);
    stopTimer();
    stopChildParamForwarding();
    stopUiHost();
    stopChildHost();
    delete editorWindow;
    editorWindow = nullptr;
    const juce::ScopedLock lock(pluginLock);
    if (plugin != nullptr) {
        // The parameters belong to the instance, so the listener relationship
        // must not outlive it.
        detachParameterListeners();
        plugin->removeListener(this);
        plugin->releaseResources();
    }
}

void PluginHost::parameterValueChanged(int parameterIndex, float newValue) {
    // Called from the plugin's UI or audio thread. The counter is only read by
    // the message-thread autosave, so a relaxed increment is enough.
    parameterRevision_.fetch_add(1, std::memory_order_relaxed);
    // Child forwarding: one atomic store when armed (child published), nothing
    // otherwise. The timer is the only producer into the parameter ring, so
    // this stays realtime-safe even when the plugin reports from its audio
    // thread.
    paramMirror_.markDirty(parameterIndex, newValue);
}

void PluginHost::parameterGestureChanged(int, bool) {
    // Some plugins commit a knob only on release, and a gesture is still a
    // user edit even if the value has not moved yet.
    parameterRevision_.fetch_add(1, std::memory_order_relaxed);
}

void PluginHost::audioProcessorChanged(juce::AudioProcessor*, const ChangeDetails& details) {
    // May run on the plugin's audio or UI thread. Nothing here may allocate or
    // take pluginLock: the owner polls the revision and queries elsewhere.
    if (details.latencyChanged)
        latencyRevision_.fetch_add(1, std::memory_order_relaxed);
}

void PluginHost::attachParameterListeners() {
    // Requires pluginLock (the instance must not be replaced mid-iteration).
    if (plugin == nullptr) return;
    // Size the child-forwarding mirror to this instance's parameter list while
    // no callback can be in flight (detach happens first, and the listener lock
    // serialises the two).
    paramMirror_.resize(static_cast<std::size_t>(plugin->getParameters().size()));
    for (auto* parameter : plugin->getParameters())
        if (parameter != nullptr) parameter->addListener(this);
}

void PluginHost::detachParameterListeners() {
    // Requires pluginLock. Detaching before the instance is replaced keeps a
    // stale listener from firing into a destroyed host.
    if (plugin == nullptr) return;
    for (auto* parameter : plugin->getParameters())
        if (parameter != nullptr) parameter->removeListener(this);
}

bool PluginHost::hasPlugin() const {
    const juce::ScopedLock lock(pluginLock);
    return plugin != nullptr;
}

juce::AudioPluginInstance* PluginHost::getInstance() const {
    const juce::ScopedLock lock(pluginLock);
    return plugin.get();
}

PluginHost::StateCapture PluginHost::captureState(int timeoutMs) const {
    // One child timeout/fallback path: the child is the instance that
    // actually renders, so its state is the one that matters. Bounded wait
    // on the calling (message) thread; a timeout falls back to the last
    // state the child confirmed, never to a truncated or in-process blob.
    if (auto host = childHost_.load(std::memory_order_acquire)) {
        juce::String childError;
        const auto live = host->getState(juce::jmax(0, timeoutMs), childError);
        // A successful fetch can legitimately be empty (a plugin with no
        // state); only an error means the child did not answer.
        if (childError.isEmpty()) {
            return {live, false, false, juce::Time::currentTimeMillis()};
        }
        if (childError == pluginHostIpc::kNoStateReply) {
            // The child answered; the plugin simply has no state. This is not
            // a timeout, so it must not be marked stale.
            return {{}, false, true, 0};
        }
        juce::Logger::writeToLog("plugin: child state fetch failed (" + childError
                                 + "); using the last known state");
        const auto lastKnown = host->lastKnownState();
        const auto lastKnownAt = host->lastKnownStateAtMs();
        if (lastKnown.isNotEmpty()) {
            return {lastKnown, true, false, lastKnownAt};
        }
        return {{}, true, true, lastKnownAt};
    }

    // No child (in-process fallback slot): capture from the live instance.
    // This path enters plugin code directly and is not time-bounded; the
    // caller (save) documents that.
    const juce::ScopedLock lock(pluginLock);
    if (plugin == nullptr) return {};
    juce::MemoryBlock state;
    plugin->getStateInformation(state);
    if (state.getSize() == 0) return {{}, false, true, 0};
    return {state.toBase64Encoding(), false, false, juce::Time::currentTimeMillis()};
}

juce::String PluginHost::getStateAsBase64() const {
    return captureState().base64;
}

int PluginHost::getLatencySamples() const {
    return cachedLatencySamples_.load(std::memory_order_relaxed);
}

bool PluginHost::applyState(const juce::String& stateBase64, int timeoutMs,
                            juce::String& error) {
    error.clear();
    if (stateBase64.isEmpty()) return true;
    if (auto host = childHost_.load(std::memory_order_acquire)) {
        if (!host->setState(stateBase64, timeoutMs, error)) return false;
        refreshLatencyCache();
        return true;
    }

    juce::MemoryBlock state;
    if (!state.fromBase64Encoding(stateBase64)) {
        error = "plugin state is not valid base64";
        return false;
    }
    const juce::ScopedLock lock(pluginLock);
    if (plugin == nullptr) {
        error = "plugin is not loaded";
        return false;
    }
    plugin->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    // The lock is released before the latency probe takes its own.
    return true;
}

bool PluginHost::refreshLatencyCache() {
    // Child-backed slots ask the child (bounded, message thread); the answer is
    // written into the same lock-free cache the audio path never reads
    // directly. A control timeout keeps the previous value.
    auto host = childHost_.load(std::memory_order_acquire);
    if (host != nullptr && host->isAlive()) {
        const int childLatency = host->latencySamples(kChildQueryTimeoutMs);
        if (childLatency >= 0) {
            cachedLatencySamples_.store(childLatency, std::memory_order_relaxed);
            return true;
        }
    }

    const juce::ScopedTryLock lock(pluginLock);
    if (!lock.isLocked()) return false;
    cachedLatencySamples_.store(plugin != nullptr ? plugin->getLatencySamples() : 0,
                                std::memory_order_relaxed);
    return true;
}

std::vector<PluginHost::ParameterInfo> PluginHost::parameterInfo() const {
    const juce::ScopedLock lock(pluginLock);
    return parameterInfo_;
}

bool PluginHost::requestParameterInfo(int timeoutMs, juce::String& error) {
    error.clear();
    // Metadata never changes for a loaded instance, and the rack refreshes on
    // every dock: serve the stored list after the first success instead of
    // parking the message thread on another child round trip. The generation
    // pins the fetch to this load: a reload that lands mid-fetch bumps it, so
    // the stale reply below is dropped instead of published.
    std::uint64_t fetchGeneration = 0;
    {
        const juce::ScopedLock lock(pluginLock);
        if (parameterInfoLoaded_) return true;
        fetchGeneration = parameterInfoGeneration_.load(std::memory_order_relaxed);
    }
    std::vector<ParameterInfo> info;
    if (auto host = childHost_.load(std::memory_order_acquire)) {
        if (!host->isAlive()) {
            error = "The plugin host is not running.";
            return false;
        }
        juce::String json;
        if (!host->getParameters(timeoutMs, json, error)) return false;
        if (!pluginrack::parseParameterMetadataJson(json, info, error)) return false;
    } else {
        const juce::ScopedLock lock(pluginLock);
        if (plugin == nullptr) {
            error = "plugin is not loaded";
            return false;
        }
        const auto& parameters = plugin->getParameters();
        for (int i = 0; i < parameters.size(); ++i) {
            auto* p = parameters[i];
            if (p == nullptr) continue;
            ParameterInfo entry;
            entry.index = i;
            entry.name = p->getName(128);
            entry.minText = p->getText(0.0f, 32);
            entry.maxText = p->getText(1.0f, 32);
            entry.defaultValue = p->getDefaultValue();
            entry.numSteps = p->getNumSteps();
            entry.unit = p->getLabel();
            info.push_back(entry);
        }
    }
    const juce::ScopedLock lock(pluginLock);
    if (parameterInfoGeneration_.load(std::memory_order_relaxed) != fetchGeneration) {
        // A reload landed while the fetch was in flight: this metadata
        // describes the old plugin.
        error = "The plugin was reloaded while its parameters were listed.";
        return false;
    }
    parameterInfo_ = info;
    parameterInfoLoaded_ = true;
    return true;
}

void PluginHost::invalidateParameterInfoCache() {
    // Takes pluginLock so a concurrent requestParameterInfo either served the
    // old cache before this ran or fails its generation check after it.
    const juce::ScopedLock lock(pluginLock);
    parameterInfoGeneration_.fetch_add(1, std::memory_order_relaxed);
    parameterInfoLoaded_ = false;
}

bool PluginHost::loadChildHost(const juce::File& file, int pluginUniqueId,
                               const juce::String& stateBase64, double sampleRate,
                               int bufferSize, int readyTimeoutMs, juce::String& error) {
    stopChildHost();
    stopUiHost();
    invalidateParameterInfoCache();
    pendingUiHostParams_.clear();
    uiPluginFile_ = file;
    uiPluginUniqueId_ = pluginUniqueId;

    auto host = std::make_unique<PluginProcessHost>();
    if (!host->start(file, pluginUniqueId, sampleRate, bufferSize, error)) {
        return false;
    }

    if (!host->waitReady(readyTimeoutMs, error)) {
        juce::Logger::writeToLog("plugin: child host not ready for " + file.getFileName() + " ("
                                 + error + ")");
        host->killAndReap();
        return false;
    }

    return adoptChildHost(std::move(host), stateBase64, sampleRate, bufferSize, kChildControlTimeoutMs, error);
}

bool PluginHost::adoptChildHost(std::unique_ptr<PluginProcessHost> host,
                                const juce::String& stateBase64, double sampleRate,
                                int bufferSize, int timeoutMs, juce::String& error) {
    if (host == nullptr) {
        error = "No child host was handed over.";
        return false;
    }
    invalidateParameterInfoCache();
    pendingUiHostParams_.clear();

    // State before the first block: a scene with settings must not render with
    // the plugin's defaults. A failure here is a launch failure, so the caller
    // publishes an in-process slot rather than a half-wired child.
    if (!host->setState(stateBase64, timeoutMs, error)) {
        juce::Logger::writeToLog("plugin: child host refused the saved state (" + error + ")");
        host->killAndReap();
        return false;
    }
    if (!host->prepare(sampleRate, bufferSize, timeoutMs, error)) {
        juce::Logger::writeToLog("plugin: child host refused the format (" + error + ")");
        host->killAndReap();
        return false;
    }

    const int latency = juce::jmax(0, host->latencySamples(kChildQueryTimeoutMs));
    publishPreparedChildHost(std::shared_ptr<PluginProcessHost>(std::move(host)), sampleRate,
                             bufferSize, latency);
    return true;
}

void PluginHost::publishPreparedChildHost(std::shared_ptr<PluginProcessHost> host, double sampleRate,
                                          int bufferSize, int latencySamples) {
    // The shared publication half: reset the miss counters, store the play
    // format and latency, publish the host, set child renderer mode, and arm
    // parameter forwarding. Never blocks: no setState/prepare/latencySamples
    // here. The worker already ran the blocking handshake for a prepared
    // child, and this runs on the message thread.
    childFailed_.store(false, std::memory_order_relaxed);
    childConsecutiveMisses_.store(0, std::memory_order_relaxed);
    childMissRunMs_.store(0, std::memory_order_relaxed);
    childRetryCountdown_.store(0, std::memory_order_relaxed);
    playSampleRate_.store(sampleRate, std::memory_order_relaxed);
    playBufferSize_.store(bufferSize, std::memory_order_relaxed);
    cachedLatencySamples_.store(juce::jmax(0, latencySamples), std::memory_order_relaxed);
    // Baseline for noteChildLatency: the worker already asked the child for this
    // value, so the first fetched block matches and no false revision is raised.
    childLatencySeen_.store(juce::jmax(0, latencySamples), std::memory_order_relaxed);
    {
        const juce::ScopedLock lock(pluginLock);
        currentSampleRate = sampleRate;
        currentBufferSize = bufferSize;
        prepared = true;
    }
    childHost_.store(std::move(host), std::memory_order_release);
    auto published = childHost_.load(std::memory_order_acquire);
    rendererMode_.store(1, std::memory_order_release);
    // The state push above already carries every edit made so far, so nothing
    // is pending; arming after it keeps a stale entry from replaying over the
    // restored state.
    startChildParamForwarding();
    juce::Logger::writeToLog("plugin: child host ready (" + juce::String(published->childProcessId())
                             + ")");
}

bool PluginHost::adoptPreparedChildHost(std::unique_ptr<PluginProcessHost> host, double sampleRate,
                                        int bufferSize, int latencySamples, juce::String& error) {
    // Message thread only. The worker already ran waitReady, prepare, and the
    // latency query, so this only publishes: no setState, no prepare, no
    // latencySamples. Anything blocking here stalls the message thread for up
    // to ~600 ms.
    if (host == nullptr) {
        error = "No child host was handed over.";
        return false;
    }
    if (host->isDead()) {
        error = "The child host exited before it could be adopted.";
        host->killAndReap();
        return false;
    }
    publishPreparedChildHost(std::shared_ptr<PluginProcessHost>(std::move(host)), sampleRate,
                             bufferSize, latencySamples);
    return true;
}

void PluginHost::setPluginIdentity(const juce::File& file, int pluginUniqueId) {
    // A fresh slot owns no client yet, so there is nothing to stop; just
    // record what the UI host must open. The cache clear matches every other
    // load path, so a re-added slot cannot serve the previous plugin's list.
    invalidateParameterInfoCache();
    pendingUiHostParams_.clear();
    uiPluginFile_ = file;
    uiPluginUniqueId_ = pluginUniqueId;
}

void PluginHost::startChildParamForwarding() {
    // Arming is a single atomic store, so this is safe on the worker that
    // finished the child handshake. Starting the timer is not: JUCE timers
    // belong to the message thread, so the start hops there under the lifetime
    // token (a slot torn down before the callback runs drops it).
    paramMirror_.clear();
    observedParamGapCount_ = 0;
    if (auto host = childHost_.load(std::memory_order_acquire))
        observedParamGapCount_ = host->paramGapCount();
    paramMirror_.setArmed(true);
    const auto alive = paramResyncAlive_;
    juce::MessageManager::callAsync([this, alive] {
        if (!alive->load(std::memory_order_acquire)) return;
        if (!childHostEnabled()) return;
        startTimerHz(30);
    });
}

void PluginHost::stopChildParamForwarding() {
    // Disarm only: the timer stops itself on its next tick once the child is
    // gone, which keeps this callable from the worker that detaches a child.
    paramMirror_.setArmed(false);
    paramMirror_.clear();
}

void PluginHost::timerCallback() {
    // Isolated-editor edits ride the UI host's toApp ring, not the child
    // parameter mirror: drain them first, while the UI host is alive, even
    // when the DSP child is already gone. setChildParameter tolerates a
    // missing child, and the rack knob still follows the editor. A drained
    // gap means an editor edit was lost, which only a full state push
    // repairs. The sink must never call pushParameterToHost: that would echo
    // the editor's own change back into it.
    if (uiClient_ != nullptr) {
        const bool uiParamGap = uiClient_->drainParameterEdits(
            [this](int parameterIndex, float normalisedValue, bool gestureStart,
                   bool gestureEnd, const juce::String& text) {
                setChildParameter(parameterIndex, normalisedValue);
                noteRemoteEditorEdit(gestureEnd);
                if (remoteParamObserver_)
                    remoteParamObserver_(parameterIndex, normalisedValue, gestureStart,
                                         gestureEnd, text);
            });
        if (uiParamGap) {
            // A lost edit may be the gesture end itself: release the strip's
            // held knob before the resync, or it stays bound forever.
            if (remoteGestureResetObserver_) remoteGestureResetObserver_();
            scheduleParamResync();
        }
        if (uiClient_->stateReplyReady() && !paramResyncState_->active.load())
            scheduleParamResync();
        else if (!uiClient_->stateReplyPending())
            maybeResyncStateFromEditor(false);
        retryPendingUiHostParameters();
    }
    // A dead UI host leaves a stale client behind: the watcher already marked
    // it, so retire it here on the message thread. The object itself stays
    // alive for the slot, only the process is gone.
    if (uiClient_ != nullptr && !uiClient_->isAlive()) {
        stopUiHost();
    }
    // The DSP child latched dead on the audio thread (noteChildMiss): retire
    // the editor here, on the message thread, never on the audio thread. The
    // foreign window dies with its process; keeping the client would pin a
    // dead host in the bay. Audio already falls through the child-miss path
    // and plays dry.
    if (childFailed_.load(std::memory_order_acquire) && uiClient_ != nullptr) {
        if (uiClient_->isAlive())
            juce::Logger::writeToLog("plugin: stopping editor after audio stall: " + uiPluginFile_.getFileName());
        stopUiHost();
    }
    auto host = childHost_.load(std::memory_order_acquire);
    if (host == nullptr || !host->isAlive()) {
        // Nothing to push to: a dead child is repaired by the load path, not by
        // parameter traffic. But while the UI host is alive the timer still
        // owns the editor drain and the pending rack-edit retry above, so only
        // stop when both are gone. Message thread, so stopping here is legal
        // even though the publish-side start had to hop.
        if (uiClient_ == nullptr || !uiClient_->isAlive()) {
            stopTimer();
            paramMirror_.setArmed(false);
        }
        return;
    }
    if (childFailed_.load(std::memory_order_acquire)) {
        // A latched slot is dry but still probing, and the audio thread may
        // heal it - keep the forwarding armed so params reach the child again
        // once blocks land. Edits made meanwhile stay in the mirror.
        return;
    }
    // A gap the child counted while draining means an edit it never applied.
    // Edits are coalesced, so nothing else would notice it until the next knob
    // move - and a plugin can sit untouched for hours.
    const auto gaps = host->paramGapCount();
    if (gaps != observedParamGapCount_) {
        observedParamGapCount_ = gaps;
        scheduleParamResync();
    }
    pushPendingChildParameters();
}

void PluginHost::pushPendingChildParameters() {
    if (paramMirror_.empty()) return;
    // A refused push (ring full) leaves the entry dirty, so the next tick
    // retries the latest value; the same refusal also booked a state resync.
    paramMirror_.drain([this](int index, float value) {
        return setChildParameter(index, value);
    });
}

void PluginHost::noteRemoteEditorEdit(bool gestureEnd) {
    // An isolated-editor edit is the truth for a plugin whose controls live
    // only inside its own model: Ozone's EQ rejects host parameter writes
    // (setParamNormalized returns kResultFalse, the audio and the plugin state
    // both stay unchanged) while the identical move made in its editor works.
    // Such an edit reaches the DSP child only as state, so every completed
    // editor edit books one push of the editor instance's state.
    editorStatePushPending_ = true;
    lastRemoteEditorEditMs_ = juce::Time::getMillisecondCounterHiRes();
    if (gestureEnd) maybeResyncStateFromEditor(true);
}

void PluginHost::maybeResyncStateFromEditor(bool force) {
    if (!editorStatePushPending_) return;
    const auto now = juce::Time::getMillisecondCounterHiRes();
    // While the user is still moving, the gesture end (or the quiet period
    // below, for plugins that never report one) is the one push that counts.
    // A restore costs this child tens of milliseconds (Ozone's 3.7 kB blob
    // took 40-56 ms to apply), so pushes must not follow every tick of a drag.
    if (!force && now - lastRemoteEditorEditMs_ < 400.0) return;
    if (now - lastEditorStatePushMs_ < 400.0) return;
    editorStatePushPending_ = false;
    lastEditorStatePushMs_ = now;
    scheduleParamResync();
}

bool PluginHost::setChildParameter(int parameterIndex, float normalisedValue) {
    auto host = childHost_.load(std::memory_order_acquire);
    if (host == nullptr || parameterIndex < 0) return false;
    const auto result = host->setParameter(static_cast<std::uint32_t>(parameterIndex),
                                           juce::jlimit(0.0f, 1.0f, normalisedValue));
    // The edit counts as made the moment it entered the ring: the autosave
    // must not miss a gesture just because the same call also queued a resync.
    if (result.pushed) parameterRevision_.fetch_add(1, std::memory_order_relaxed);
    if (result.resyncNeeded) scheduleParamResync();
    return result.pushed;
}

void PluginHost::scheduleParamResync() {
    // One round at a time, and never on the audio thread: the ring overflow or
    // the child-reported gap is noticed by a message-thread setChildParameter
    // call. PluginHost is message-thread owned, so the snapshot (the editor
    // instance's state, the child host pointer) is taken there; the blocking
    // control request is then handed to a detached worker that never sees
    // `this`. setChildParameter has no production caller while the
    // fault-containment plan is parked (§6.0), so this path is exercised only
    // by tests until that gate opens.
    const auto state = paramResyncState_;
    // The request is recorded before the gate is tested: a round that is already
    // in flight sees the bumped generation when it ends and books one more
    // round, so there is no window between "notice a round" and "tell it".
    state->neededGen.fetch_add(1, std::memory_order_acq_rel);
    if (state->active.exchange(true, std::memory_order_acq_rel)) {
        // A round is queued or running. Its snapshot may predate this edit, but
        // its end-of-round recheck will not.
        return;
    }
    const auto alive = paramResyncAlive_;
    juce::MessageManager::callAsync([this, alive] {
        // The lifetime token is the first read: once the destructor flipped
        // it, even paramResyncState_ on this may already be gone.
        if (!alive->load(std::memory_order_acquire)) return;
        startParamResyncRound();
    });
}

void PluginHost::startParamResyncRound() {
    // Message thread, and `active` is held by this round (scheduleParamResync
    // set it, or the previous round's rearm ran with it still set). Both entry
    // points reach this same body, so a booked round always takes a fresh
    // snapshot - reusing the worker's would miss the edit that booked it.
    const auto state = paramResyncState_;
    const auto alive = paramResyncAlive_;
    // Read the generation before anything else the round covers: every request
    // counted so far is included in this snapshot, and a later one differs
    // here and is caught when the round ends.
    const auto targetGen = state->neededGen.load(std::memory_order_acquire);

    const std::function<void()> rearm = [this, alive] {
        // Hops to the message thread first, so the worker never touches
        // PluginHost: a rearm queued behind the destructor drops on the token.
        if (!alive->load(std::memory_order_acquire)) return;
        startParamResyncRound();
    };

    // Ends the round: either hand `active` back so the next request can post a
    // round, or book the next round when one already arrived. Clearing active
    // *then* rechecking is what closes the race: a requester that bumped a
    // generation either saw active == true (this recheck then sees its bump) or
    // exchanged it from false and posted a round of its own. Both orders end
    // with exactly one round owed, so a request cannot be dropped between the
    // two reads the old pending/again flag pair needed.
    const auto endRound = [state, targetGen, rearm] {
        if (state->neededGen.load(std::memory_order_acquire) != targetGen) {
            // A request arrived while this round was in flight: its snapshot
            // predates it, so one more round is owed. active stays set, which
            // is what keeps a third requester from posting a duplicate.
            juce::MessageManager::callAsync(rearm);
            return;
        }
        state->active.store(false, std::memory_order_release);
        if (state->neededGen.load(std::memory_order_acquire) != targetGen
            && !state->active.exchange(true, std::memory_order_acq_rel)) {
            juce::MessageManager::callAsync(rearm);
        }
    };

    auto host = childHost_.load(std::memory_order_acquire);
    if (host == nullptr || host->isDead()) {
        // No child to push to: a resync would be a no-op, so the request is
        // dropped rather than retried against a dead host. endRound still keeps
        // the generation handshake intact for a request that raced this round.
        endRound();
        return;
    }
    // Sequence before state: an edit published between the two reads is
    // then still queued at the child (and applied after the push), never
    // silently dropped, because the blob cannot be newer than the cutoff
    // it travels with.
    const auto currentSeq = host->paramProducerSeq();
    const bool late = uiClient_ != nullptr && uiClient_->stateReplyPending();
    if (late && !uiClient_->stateReplyReady()) {
        // The timer will pick up the reply without another blocking wait.
        editorStatePushPending_ = true;
        endRound();
        return;
    }
    const auto snapshotSeq = late ? lateStateSeq_ : currentSeq;
    // Read the state now, at push time, so every edit that arrived while
    // the resync was coalescing is covered by this single snapshot.
    const auto stateBase64 = editorStateAsBase64();
    if (!late && uiClient_ != nullptr && uiClient_->stateReplyPending()) {
        lateStateSeq_ = snapshotSeq;
        // If a show/hide command supersedes the reply, request a fresh snapshot.
        editorStatePushPending_ = true;
    }
    if (late && currentSeq != snapshotSeq) {
        // An edit overtook the reply. Never restore stale plugin state.
        editorStatePushPending_ = true;
        endRound();
        return;
    }
    if (late) editorStatePushPending_ = false;
    if (stateBase64.isEmpty()) { // no instance to take state from
        endRound();
        return;
    }
    // From here the worker owns the round: an edit that needs a re-push while
    // this one runs bumps the generation and endRound books one more round.
    // The booking asks for that round through the rearm callable, which hops to
    // the message thread first, so the worker itself never holds a PluginHost
    // pointer or touches a member.
    //
    // The push waits up to 5 s on a wedged child, which is exactly the
    // wait the message thread must not take. Everything the worker needs is
    // captured by value; its own shared_ptr keeps the child's channels
    // alive if the slot is torn down first, and killAndReap makes the call
    // return promptly instead of sitting out the timeout.
    juce::Thread::launch([host, stateBase64, snapshotSeq, endRound] {
        juce::String error;
        if (!host->setState(stateBase64, 5000, error, snapshotSeq)) {
            juce::Logger::writeToLog("plugin: child param resync failed (" + error + ")");
        }
        endRound();
    });
}

bool PluginHost::pushParameterToHost(int parameterIndex, float normalisedValue) {
    if (parameterIndex < 0) return false;
    if (uiClient_ != nullptr && uiClient_->isAlive()
        && uiClient_->pushParameterToHost(parameterIndex, normalisedValue)) {
        // The edit reached the ring: forget any older value parked for retry,
        // or the timer would replay it over this one.
        pendingUiHostParams_.erase(parameterIndex);
        return true;
    }
    // Full ring or no live host: remember the latest value per index for the
    // timer to retry. No DSP state resync here: the UI host is the stale
    // side, so a resync would push stale UI state over the correct child.
    pendingUiHostParams_[parameterIndex] = normalisedValue;
    return false;
}

void PluginHost::retryPendingUiHostParameters() {
    if (pendingUiHostParams_.empty()) return;
    if (uiClient_ == nullptr || !uiClient_->isAlive()) return;
    for (auto it = pendingUiHostParams_.begin(); it != pendingUiHostParams_.end();) {
        if (uiClient_->pushParameterToHost(it->first, it->second)) {
            it = pendingUiHostParams_.erase(it);
        } else {
            ++it;
        }
    }
}

void PluginHost::setRemoteParameterObserver(
    std::function<void(int, float, bool gestureStart, bool gestureEnd,
                       const juce::String& text)> observer) {
    remoteParamObserver_ = std::move(observer);
}

void PluginHost::setRemoteGestureResetObserver(std::function<void()> observer) {
    remoteGestureResetObserver_ = std::move(observer);
}

juce::String PluginHost::editorStateAsBase64() {
    // A slot can hold both an in-process instance and an isolated editor, and
    // remote editor edits land only in the UI host: its state is the truth a
    // child with missed edits must be returned to. Deliberately not the
    // child-first capture: that asks the child first, and the child is exactly
    // the side holding the stale parameters.
    if (hasRemoteEditor()) {
        juce::String uiState;
        if (uiClient_ != nullptr && uiClient_->isAlive()) {
            juce::String error;
            uiState = uiClient_->stateAsBase64(500, error);
            if (error.isNotEmpty())
                juce::Logger::writeToLog("plugin: editor state read failed for "
                    + uiPluginFile_.getFileName() + ": " + error);
        }
        // The UI host answer wins even when it is empty (uiState.isNotEmpty()
        // is not the gate): empty means no state, and the in-process instance
        // on a child slot never saw the remote edits, so falling through to
        // it would resync the wrong blob.
        return uiState;
    }
    {
        const juce::ScopedLock lock(pluginLock);
        if (plugin != nullptr) {
            juce::MemoryBlock state;
            plugin->getStateInformation(state);
            if (state.getSize() > 0) return state.toBase64Encoding();
            return {};
        }
    }
    return {};
}

std::shared_ptr<PluginProcessHost> PluginHost::detachChildHost() {
    // Deliberately no killAndReap(): the returned pointer may still be in use by
    // the audio thread, and reaping closes the events and unmaps the views it
    // renders through. The caller reaps once it knows the audio thread is out
    // (AudioEngine::reloadInsert does it after leaving stateLock).
    stopChildParamForwarding();
    invalidateParameterInfoCache();
    return childHost_.exchange(nullptr, std::memory_order_acq_rel);
}

void PluginHost::stopChildHost() {
    stopChildParamForwarding();
    invalidateParameterInfoCache();
    auto host = childHost_.exchange(nullptr, std::memory_order_acq_rel);
    if (host != nullptr) {
        host->killAndReap();
    }
    childFailed_.store(false, std::memory_order_relaxed);
    childConsecutiveMisses_.store(0, std::memory_order_relaxed);
    childMissRunMs_.store(0, std::memory_order_relaxed);
    childRetryCountdown_.store(0, std::memory_order_relaxed);
}

PluginHost::ChildHostStatus PluginHost::childHostStatus() const {
    ChildHostStatus status;
    auto host = childHost_.load(std::memory_order_acquire);
    if (host == nullptr) return status;
    status.enabled = true;
    status.exitCode = host->exitCode();
    status.failed =
        childFailed_.load(std::memory_order_acquire) || host->isDead();
    return status;
}

int PluginHost::childProcessId() const {
    auto host = childHost_.load(std::memory_order_acquire);
    return host != nullptr ? host->childProcessId() : 0;
}

bool PluginHost::hasRemoteEditor() const {
    return childHost_.load(std::memory_order_acquire) != nullptr;
}

bool PluginHost::startUiHost(const juce::String& stateBase64, void* parentHwnd, int timeoutMs,
                             juce::String& error) {
    error.clear();
    if (remoteEditorRunning()) return true;
    if (!beginStartUiHost(stateBase64, parentHwnd, timeoutMs, error)) return false;
    for (;;) {
        const int result = pollStartUiHost(error);
        if (result < 0) return false;
        if (result > 0) return true;
        juce::Thread::sleep(20);
    }
}

bool PluginHost::beginStartUiHost(const juce::String& stateBase64, void* parentHwnd,
                                  int timeoutMs, juce::String& error) {
    error.clear();
    if (remoteEditorRunning()) return true;
    // Retire any previous host first, then capture the generation: a
    // stopUiHost that lands while this start is pending (slot removed, timer
    // on a dead child) bumps it, and the client below must then be dropped,
    // never installed.
    stopUiHost();
    const auto generation = uiGeneration_.load(std::memory_order_acquire);
    if (uiPluginFile_.getFullPathName().isEmpty()) {
        error = "The plugin file for this slot is unknown.";
        remoteEditorError_ = error;
        return false;
    }
    if (uiClient_ == nullptr) uiClient_ = std::make_unique<PluginUiHostClient>();
    if (!uiClient_->beginStart(uiPluginFile_, uiPluginUniqueId_, {}, stateBase64, parentHwnd,
                               timeoutMs, error)) {
        remoteEditorError_ = error;
        uiAudioClient_.store(nullptr, std::memory_order_release);
        return false;
    }
    uiStartGeneration_ = generation;
    return true;
}

int PluginHost::pollStartUiHost(juce::String& error) {
    error.clear();
    if (uiClient_ == nullptr) {
        error = "The plugin editor is not running.";
        return -1;
    }
    const int result = uiClient_->pollStart(error);
    if (result < 0) {
        remoteEditorError_ = error;
        uiAudioClient_.store(nullptr, std::memory_order_release);
        return -1;
    }
    if (result == 0) return 0;
    if (uiStartGeneration_ != uiGeneration_.load(std::memory_order_acquire)) {
        // A stop landed mid-start: close the client we just started and report
        // stopped, so no UI host outlives the stop. The client object itself
        // stays alive for the slot lifetime.
        error = "The plugin editor was stopped while it started.";
        remoteEditorError_ = error;
        uiClient_->close();
        uiAudioClient_.store(nullptr, std::memory_order_release);
        return -1;
    }
    uiAudioClient_.store(uiClient_.get(), std::memory_order_release);
    remoteEditorError_.clear();
    // Rack edits made while no UI host ran wait in pendingUiHostParams_:
    // flush them now that the client is alive. The running child timer covers
    // the retry from here, so never start one just for this.
    if (isTimerRunning()) retryPendingUiHostParameters();
    return 1;
}

bool PluginHost::remoteEditorStarting() const {
    return uiClient_ != nullptr && uiClient_->isStarting();
}

bool PluginHost::ensureUiHostStarted(const juce::String& stateBase64, void* parentHwnd,
                                     int timeoutMs, juce::String& error) {
    error.clear();
    if (remoteEditorRunning()) return true;
    if (remoteEditorStarting()) {
        // A preload is already loading this slot: wait for it instead of
        // stopping it and paying the load again.
        for (;;) {
            const int result = pollStartUiHost(error);
            if (result < 0) return false;
            if (result > 0) return true;
            juce::Thread::sleep(20);
        }
    }
    return startUiHost(stateBase64, parentHwnd, timeoutMs, error);
}

void PluginHost::stopUiHost() {
    editorStatePushPending_ = false;
    // Idempotent and safe while a start is pending: the generation bump makes
    // the pending start drop its client. Never call this while holding
    // AudioEngine::stateLock (close/kill can block); every caller runs outside
    // it on the message thread. The client object outlives the stop so the
    // audio thread keeps a stable pointer: only close it.
    uiGeneration_.fetch_add(1, std::memory_order_acq_rel);
    uiAudioClient_.store(nullptr, std::memory_order_release);
    // Keep pending edits: closing an editor must not discard the strip's last
    // value, and load paths clear them explicitly when the plugin changes.
    if (uiClient_ != nullptr) uiClient_->close();
}

bool PluginHost::showEditorInBay(void* parentHwnd, int clientX, int clientY, int width,
                                 int height) {
    // Starts the UI host on demand: the first dock pays the 5 s load, later
    // docks reuse the running editor. The state is the live child state with
    // the last-known fallback, never a truncated or in-process blob.
    if (!remoteEditorRunning()) {
        juce::String error;
        if (remoteEditorStarting()) {
            // A hover prewarm is already loading this slot: wait for it
            // instead of starting a second host (startUiHost would stop it).
            for (;;) {
                const int result = pollStartUiHost(error);
                if (result < 0) return false;
                if (result > 0) break;
                juce::Thread::sleep(20);
            }
        } else {
            // The live child state, falling back to the last state it
            // confirmed (getStateAsBase64 already does both).
            const juce::String state = getStateAsBase64();
            if (!startUiHost(state, parentHwnd, 5000, error)) return false;
        }
    }
    juce::String error;
    if (uiClient_ == nullptr
        || !uiClient_->show(parentHwnd, clientX, clientY, width, height, error)) {
        remoteEditorError_ = error;
        return false;
    }
    remoteEditorError_.clear();
    return true;
}

void PluginHost::hideEditorInBay() {
    // Keeps the process alive: reopening re-sends show instead of reloading
    // the plugin, which is what makes panel switches cheap.
    if (uiClient_ != nullptr && uiClient_->isAlive()) {
        juce::String ignored;
        uiClient_->hide(ignored);
    }
}

bool PluginHost::prepareEditorInBay(void* parentHwnd, int clientX, int clientY, int width,
                                    int height) {
    if (uiClient_ == nullptr || !uiClient_->isAlive()) return false;
    juce::String ignored;
    return uiClient_->prepare(parentHwnd, clientX, clientY, width, height, ignored);
}

juce::String PluginHost::remoteEditorError() const {
    return remoteEditorError_;
}

bool PluginHost::remoteEditorRunning() const {
    return uiClient_ != nullptr && uiClient_->isAlive();
}

int PluginHost::remoteEditorWidth() const {
    return uiClient_ != nullptr ? uiClient_->editorWidth() : 0;
}

int PluginHost::remoteEditorHeight() const {
    return uiClient_ != nullptr ? uiClient_->editorHeight() : 0;
}

void* PluginHost::remoteEditorHwnd() const {
    return uiClient_ != nullptr ? uiClient_->editorHwnd() : nullptr;
}

std::uint64_t PluginHost::remoteGateStrips() const {
    return uiClient_ != nullptr ? uiClient_->gateStrips() : 0;
}

std::uint64_t PluginHost::remoteGateRegates() const {
    return uiClient_ != nullptr ? uiClient_->gateRegates() : 0;
}

std::uint64_t PluginHost::remoteGateReentrant() const {
    return uiClient_ != nullptr ? uiClient_->gateReentrant() : 0;
}

void PluginHost::editorBeingDeleted(juce::AudioProcessorEditor* ed) {
    const juce::ScopedLock lock(pluginLock);
    if (plugin != nullptr && ed != nullptr) {
        plugin->editorBeingDeleted(ed);
    }
}

void PluginHost::clearEditorWindow(juce::DocumentWindow* window) {
    if (editorWindow == window) editorWindow = nullptr;
}

void PluginHost::closeEditorWindow(juce::DocumentWindow* window) {
    if (window == nullptr || window != editorWindow) return;
    auto* doomed = editorWindow;
    editorWindow = nullptr;
    delete doomed;
}

void PluginHost::showEditor() {
    // A child-hosted slot (childHostEnabled) edits only through the rack bay:
    // hasRemoteEditor is true, the UI host refuses show without a parent, and
    // the slot holds no in-process editor to float.
    if (hasRemoteEditor()) return; // bay owns the isolated editor
    if (!hasPlugin()) return;

    if (editorWindow != nullptr) {
        editorWindow->toFront(true);
        return;
    }

    {
        // Single-editor rule: the processor allows only one active editor.
        // The rack dock may already own it — never create a second owner
        // (reparenting the docked editor into a floating window leaves the
        // dock with a dangling pointer and double-deletes on remove).
        const juce::ScopedLock lock(pluginLock);
        if (plugin != nullptr && plugin->getActiveEditor() != nullptr) return;
    }

    juce::AudioProcessorEditor* ed = nullptr;
    {
        const juce::ScopedLock lock(pluginLock);
        if (plugin != nullptr && plugin->hasEditor()) {
            ed = plugin->createEditorAndMakeActive();
        }
    }

    if (ed == nullptr) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::InfoIcon, "PluginRack",
                                              "This plugin has no editor.");
        return;
    }

    auto* window = new PluginWindow(*this, ed);
    editorWindow = window;
}

juce::AudioProcessorEditor* PluginHost::createEditorForDock() {
    // Child-hosted slots (childHostEnabled) have no in-process editor to
    // dock: hasRemoteEditor is true and the rack already branches to the
    // remote bay, so null guards any stale caller. Slots without a child
    // (fallback flag, diagnostic probes) keep the legacy path below.
    if (hasRemoteEditor()) return nullptr;
    closeFloatingEditor();
    const juce::ScopedLock lock(pluginLock);
    if (plugin != nullptr && plugin->hasEditor()) {
        const auto start = juce::Time::getMillisecondCounterHiRes();
        auto* editor = plugin->createEditorAndMakeActive();
        juce::Logger::writeToLog("plugin: editor "
                                 + juce::String(
                                       juce::Time::getMillisecondCounterHiRes() - start, 1)
                                 + " ms");
        return editor;
    }
    return nullptr;
}

void PluginHost::destroyDockEditor(juce::AudioProcessorEditor* editor) {
    if (editor == nullptr) return;
    // The editor may have been reparented into a floating window, which
    // owns it now: don't delete it out from under the window, just let the
    // window keep sole ownership.
    if (editor->getParentComponent() != nullptr) return;
    editorBeingDeleted(editor);
    delete editor;
}

void PluginHost::closeFloatingEditor() {
    if (editorWindow == nullptr) return;
    closeEditorWindow(editorWindow);
}

juce::String PluginHost::loadPlugin(const juce::File& file, const juce::String& stateBase64,
                                    int pluginUniqueId) {
    double sampleRate = 0.0;
    int bufferSize = 0;
    {
        const juce::ScopedLock lock(pluginLock);
        sampleRate = currentSampleRate;
        bufferSize = currentBufferSize;
    }

    const auto loaded = loadFromFile(file, sampleRate, bufferSize, stateBase64, pluginUniqueId);
    if (loaded.error.isNotEmpty()) {
        return loaded.error;
    }
    adopt(loaded, stateBase64, pluginUniqueId);
    return {};
}

juce::String PluginHost::describeAsJson(const juce::PluginDescription& description) {
    juce::DynamicObject::Ptr object = new juce::DynamicObject();
    object->setProperty("name", description.name);
    object->setProperty("descriptiveName", description.descriptiveName);
    object->setProperty("format", description.pluginFormatName);
    object->setProperty("category", description.category);
    object->setProperty("manufacturer", description.manufacturerName);
    object->setProperty("version", description.version);
    object->setProperty("file", description.fileOrIdentifier);
    object->setProperty("uniqueId", (juce::int64) description.uniqueId);
    object->setProperty("isInstrument", description.isInstrument);
    object->setProperty("numInputs", description.numInputChannels);
    object->setProperty("numOutputs", description.numOutputChannels);
    object->setProperty("hasARA", description.hasARAExtension);
    return juce::JSON::toString(juce::var(object.get()), true);
}

namespace {

bool describeFromJson(const juce::String& text, juce::PluginDescription& description) {
    const auto parsed = juce::JSON::parse(text);
    if (!parsed.isObject()) {
        return false;
    }
    description = juce::PluginDescription{};
    description.name = parsed.getProperty("name", {}).toString();
    description.descriptiveName = parsed.getProperty("descriptiveName", {}).toString();
    description.pluginFormatName = parsed.getProperty("format", {}).toString();
    description.category = parsed.getProperty("category", {}).toString();
    description.manufacturerName = parsed.getProperty("manufacturer", {}).toString();
    description.version = parsed.getProperty("version", {}).toString();
    description.fileOrIdentifier = parsed.getProperty("file", {}).toString();
    description.uniqueId = (int) (juce::int64) parsed.getProperty("uniqueId", 0);
    description.isInstrument = (bool) parsed.getProperty("isInstrument", false);
    description.numInputChannels = (int) parsed.getProperty("numInputs", 0);
    description.numOutputChannels = (int) parsed.getProperty("numOutputs", 0);
    description.hasARAExtension = (bool) parsed.getProperty("hasARA", false);
    return description.name.isNotEmpty() && description.fileOrIdentifier.isNotEmpty();
}

constexpr const char* kScanResultPrefix = "PLUGINDESC ";
constexpr const char* kScanErrorPrefix = "PLUGINSCANERROR ";
constexpr int kMaxPluginStateBase64Chars = pluginrack::kMaxPluginStateBase64Chars;

// Scanner bounds (PR-02): a hung plugin must not hold the scan worker
// forever, and a chatty one must not grow the captured output without end.
// 30 s is far above the slowest known good scan (~3 s for big libraries).
constexpr int kScanTimeoutMs = 30000;
constexpr int kMaxScanOutputBytes = 1 * 1024 * 1024;

bool isRemotePath(const juce::File& file) {
    return file.getFullPathName().startsWith("\\\\");
}

} // namespace

juce::Array<juce::PluginDescription> PluginHost::scanFile(const juce::File& file,
                                                          juce::String& error) {
    juce::Array<juce::PluginDescription> descriptions;

    if (isRemotePath(file)) {
        error = "Network plugin paths are not supported.";
        return descriptions;
    }
    if (!file.exists()) {
        error = "The selected VST3 does not exist.";
        return descriptions;
    }

    if (PluginLoadGuard::isBlocked(file)) {
        error = "This plugin crashed PluginRack while it was loading, so it is blocked. "
                "Delete " + PluginLoadGuard::blockedListFile().getFullPathName()
                + " to let it load again.";
        juce::Logger::writeToLog("plugin: blocked " + file.getFileName());
        return descriptions;
    }

    const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    juce::ChildProcess child;
    const juce::StringArray arguments { executable.getFullPathName(), pluginHostIpc::kScanSwitch,
                                        file.getFullPathName() };
    if (!executable.existsAsFile()
        || !child.start(arguments, juce::ChildProcess::wantStdOut)) {
        // Fail closed: scanning runs plugin code, and running it in the main
        // app would give a plugin the app's privileges. Refuse instead.
        juce::Logger::writeToLog("plugin: scan process unavailable, refusing in-process scan");
        error = "Plugin scanning is unavailable right now. The plugin was not loaded.";
        return descriptions;
    }

    const auto scanStart = juce::Time::getMillisecondCounterHiRes();
    juce::String output;
    bool scanTimedOut = false;
    bool outputCapped = false;
    while (child.isRunning()) {
        char chunk[4096];
        const int read = child.readProcessOutput(chunk, sizeof(chunk));
        if (read > 0) {
            output += juce::String::fromUTF8(chunk, read);
            if (output.length() >= kMaxScanOutputBytes) {
                outputCapped = true;
                break;
            }
        }
        if (juce::Time::getMillisecondCounterHiRes() - scanStart > kScanTimeoutMs) {
            scanTimedOut = true;
            break;
        }
        juce::Thread::sleep(25);
    }
    if (scanTimedOut || outputCapped || child.isRunning()) {
        // Stuck or flooding child: kill it and reap it so the worker frees up.
        child.kill();
        child.waitForProcessToFinish(5000);
        juce::Logger::writeToLog("plugin: scan aborted "
                                 + juce::String(scanTimedOut ? "timeout" : "output limit"));
        error = scanTimedOut ? "The plugin took too long to scan. It was not loaded."
                             : "The plugin produced too much scan output. It was not loaded.";
        return descriptions;
    }
    output += child.readAllProcessOutput();
    juce::Logger::writeToLog("plugin: scan "
                             + juce::String(
                                   juce::Time::getMillisecondCounterHiRes() - scanStart, 1)
                             + " ms");

    juce::StringArray lines;
    lines.addLines(output);
    for (const auto& line : lines) {
        const auto trimmed = line.trim();
        if (trimmed.startsWith(kScanErrorPrefix)) {
            error = trimmed.fromFirstOccurrenceOf(kScanErrorPrefix, false, false).trim();
        } else if (trimmed.startsWith(kScanResultPrefix)) {
            juce::PluginDescription description;
            if (describeFromJson(trimmed.fromFirstOccurrenceOf(kScanResultPrefix, false, false),
                                 description)) {
                descriptions.add(description);
            }
        }
    }

    if (descriptions.isEmpty() && error.isEmpty()) {
        error = child.getExitCode() == 0
                    ? "No VST3 plugin was found in the selected file."
                    : "The plugin failed while being scanned. It was added to the blocked list.";
    }
    return descriptions;
}

juce::Array<juce::PluginDescription> PluginHost::scanFileInProcess(const juce::File& file,
                                                                   juce::String& error) {
    juce::Array<juce::PluginDescription> descriptions;

    if (isRemotePath(file)) {
        error = "Network plugin paths are not supported.";
        return descriptions;
    }
    if (!file.exists()) {
        error = "The selected VST3 does not exist.";
        return descriptions;
    }

    // Scanning runs plugin code, so a crash here is attributed to this plugin.
    const ScopedPluginLoadMark loadMark(file);

    // Phase timings go to the run log: a plugin that stalls the UI is otherwise
    // only visible as a gap between two lines.
    const auto scanStart = juce::Time::getMillisecondCounterHiRes();
    const juce::ScopedLock lock(sharedFormatLock());
    auto& manager = sharedFormatManager();
    if (manager.getNumFormats() == 0) {
        error = "No VST3 plugin format is available.";
        return descriptions;
    }

    juce::OwnedArray<juce::PluginDescription> found;
    manager.getFormat(0)->findAllTypesForFile(found, file.getFullPathName());
    juce::Logger::writeToLog("plugin: scan "
                             + juce::String(
                                   juce::Time::getMillisecondCounterHiRes() - scanStart, 1)
                             + " ms");
    if (found.isEmpty()) {
        error = "No VST3 plugin was found in the selected file.";
        return descriptions;
    }

    for (const auto* description : found) {
        descriptions.add(*description);
    }
    return descriptions;
}

PluginHost::LoadedPlugin PluginHost::instantiate(const juce::PluginDescription& description,
                                                 const juce::File& file, double sampleRate,
                                                 int bufferSize,
                                                 const juce::String& stateBase64) {
    LoadedPlugin loaded;
    loaded.path = file.getFullPathName();
    // Never configure or prepare an instance at 0 Hz / 0 frames: a restore can
    // run before the clock device reports its format, and plugins that size
    // internal buffers in prepareToPlay then fault on the first real block.
    if (sampleRate <= 0.0) sampleRate = 48000.0;
    if (bufferSize <= 0) bufferSize = 512;
    if (isRemotePath(file)) {
        loaded.error = "Network plugin paths are not supported.";
        return loaded;
    }
    if (!file.exists()) {
        loaded.error = "The selected VST3 does not exist.";
        return loaded;
    }

    if (PluginLoadGuard::isBlocked(file)) {
        loaded.error = "This plugin crashed PluginRack while it was loading, so it is blocked. "
                       "Delete " + PluginLoadGuard::blockedListFile().getFullPathName()
                       + " to let it load again.";
        juce::Logger::writeToLog("plugin: blocked " + file.getFileName());
        return loaded;
    }

    const auto createStart = juce::Time::getMillisecondCounterHiRes();
    const juce::ScopedLock lock(sharedFormatLock());
    auto& manager = sharedFormatManager();
    if (manager.getNumFormats() == 0) {
        loaded.error = "No VST3 plugin format is available.";
        return loaded;
    }

    juce::String errorMessage;
    const ScopedPluginLoadMark loadMark(file);
    auto candidate = manager.createPluginInstance(description, sampleRate, bufferSize,
                                                  errorMessage);
    juce::Logger::writeToLog("plugin: instantiate "
                             + juce::String(
                                   juce::Time::getMillisecondCounterHiRes() - createStart, 1)
                             + " ms");
    if (candidate == nullptr) {
        loaded.error = errorMessage.isNotEmpty() ? errorMessage
                                                 : "The VST3 could not be instantiated.";
        return loaded;
    }

    auto layout = candidate->getBusesLayout();
    if (layout.inputBuses.isEmpty() || layout.outputBuses.isEmpty()) {
        loaded.error = "The selected plugin is not an audio effect with input and output buses.";
        return loaded;
    }

    // Main I/O stays stereo. The plugin's first auxiliary *input* bus becomes
    // the side-chain; every other auxiliary bus is disabled. Leaving them all
    // active makes some VST3 processors interpret the two-channel block with
    // the wrong bus offsets, so the fallback is the old all-disabled layout.
    layout.inputBuses.getReference(0) = juce::AudioChannelSet::stereo();
    layout.outputBuses.getReference(0) = juce::AudioChannelSet::stereo();
    bool enabledSideChain = false;
    for (int bus = 1; bus < layout.inputBuses.size(); ++bus) {
        auto* busInfo = candidate->getBus(true, bus);
        auto target = busInfo != nullptr ? busInfo->getDefaultLayout()
                                         : juce::AudioChannelSet::stereo();
        if (!enabledSideChain && !target.isDisabled() && target.size() >= 1) {
            // The child IPC key bus is always stereo, so a mono aux bus is
            // widened and a wider one is narrowed. Activating the default
            // width of a 4/6-channel key bus would configure the plugin for
            // inputs the child never receives.
            layout.inputBuses.getReference(bus) = juce::AudioChannelSet::stereo();
            enabledSideChain = true;
        } else {
            layout.inputBuses.getReference(bus) = juce::AudioChannelSet::disabled();
        }
    }
    for (int bus = 1; bus < layout.outputBuses.size(); ++bus) {
        layout.outputBuses.getReference(bus) = juce::AudioChannelSet::disabled();
    }
    if (!candidate->setBusesLayout(layout)) {
        // Some plugins advertise an aux input but refuse it alongside a stereo
        // main bus. Retry with every aux bus disabled; only a plugin that also
        // refuses that is a load failure.
        enabledSideChain = false;
        for (int bus = 1; bus < layout.inputBuses.size(); ++bus) {
            layout.inputBuses.getReference(bus) = juce::AudioChannelSet::disabled();
        }
        if (!candidate->setBusesLayout(layout)) {
            loaded.error = "The selected plugin does not support stereo input and output.";
            return loaded;
        }
    }
    loaded.sideChainChannels = enabledSideChain ? 2 : 0;

    candidate->setRateAndBufferSizeDetails(sampleRate, bufferSize);
    // Apply saved state before activation: that is the host flow plugins see
    // when a project is reopened, and it avoids a default-parameters render
    // pass slipping through before the restore takes effect.
    if (stateBase64.isNotEmpty()) {
        if (stateBase64.length() > kMaxPluginStateBase64Chars) {
            loaded.error = "The saved plugin state is too large.";
            return loaded;
        }
        juce::MemoryBlock state;
        if (state.fromBase64Encoding(stateBase64)
            && state.getSize() <= static_cast<std::size_t>(INT_MAX)) {
            candidate->setStateInformation(state.getData(), (int) state.getSize());
        } else if (state.getSize() > static_cast<std::size_t>(INT_MAX)) {
            loaded.error = "The saved plugin state is too large.";
            return loaded;
        }
    }

    loaded.name = candidate->getName();
    loaded.instance = std::move(candidate);
    juce::Logger::writeToLog("plugin: configure "
                             + juce::String(
                                   juce::Time::getMillisecondCounterHiRes() - createStart, 1)
                             + " ms");
    return loaded;
}

PluginHost::LoadedPlugin PluginHost::loadFromFile(const juce::File& file, double sampleRate,
                                                  int bufferSize, const juce::String& stateBase64,
                                                  int pluginUniqueId) {
    juce::String error;
    const auto descriptions = scanFile(file, error);
    if (descriptions.isEmpty()) {
        LoadedPlugin loaded;
        loaded.path = file.getFullPathName();
        loaded.error = error.isNotEmpty() ? error : "No VST3 plugin was found in the selected file.";
        return loaded;
    }
    // A bundle can hold several classes; the scene records which one this slot
    // was created from. A saved id that matches no class must fail: falling
    // back to the first class would apply one plugin's state to a different
    // plugin, silently loading foreign parameters.
    for (const auto& description : descriptions) {
        if (pluginUniqueId != 0 && description.uniqueId == pluginUniqueId) {
            return instantiate(description, file, sampleRate, bufferSize, stateBase64);
        }
    }
    if (stateBase64.isNotEmpty() && (pluginUniqueId != 0 || descriptions.size() > 1)) {
        LoadedPlugin loaded;
        loaded.path = file.getFullPathName();
        loaded.error = "The saved plugin class is no longer installed in "
            + file.getFileName()
            + ". The insert is left empty instead of loading a different plugin.";
        return loaded;
    }
    return instantiate(descriptions.getReference(0), file, sampleRate, bufferSize, stateBase64);
}

void PluginHost::adopt(const LoadedPlugin& loaded, const juce::String& stateBase64,
                       int pluginUniqueId) {
    if (loaded.instance == nullptr) return;
    // prepareToPlay runs plugin code, so keep the load guard pointing at it.
    const ScopedPluginLoadMark loadMark(juce::File(loaded.path));
    // Both are already baked into the instance: instantiate() picked the class
    // by id and applied the saved state before prepareToPlay. Keep them in the
    // signature for callers that pass them, but there is nothing left to
    // forward - this instance is the one that renders.
    juce::ignoreUnused(stateBase64, pluginUniqueId);
    const juce::ScopedLock lock(pluginLock);
    // Already holding pluginLock; the helper re-enters it (same thread) to
    // bump the generation with the same discipline as every other load path.
    invalidateParameterInfoCache();
    pendingUiHostParams_.clear();
    if (plugin != nullptr) {
        detachParameterListeners();
        plugin->removeListener(this);
        plugin->releaseResources();
    }
    sideChainChannels_.store(loaded.sideChainChannels, std::memory_order_relaxed);
    plugin = loaded.instance;
    plugin->addListener(this);
    attachParameterListeners();
    const auto prepareStart = juce::Time::getMillisecondCounterHiRes();
    const double preparedRate = currentSampleRate > 0.0 ? currentSampleRate : 48000.0;
    const int preparedBlock = currentBufferSize > 0 ? currentBufferSize : 512;
    pluginprepare::prepareInstance(*plugin, preparedRate, preparedBlock);
    prepared = true;
    cachedLatencySamples_.store(plugin->getLatencySamples(), std::memory_order_relaxed);
    juce::Logger::writeToLog("plugin: prepare "
                             + juce::String(
                                   juce::Time::getMillisecondCounterHiRes() - prepareStart, 1)
                             + " ms (in-process)");
}

// One deadline per render block for all child inserts on the audio thread.
// Thread-local because rendering runs on one thread and the budget must not
// leak between the live device thread and an offline render.
thread_local bool childBudgetActive = false;
thread_local std::int64_t childBudgetDeadlineTicks = 0;
// Child-fetch wait summed over the current render block, ns. Reset by
// beginChildBlockBudget and read by AudioEngine::render for the stage split.
thread_local std::uint64_t childWaitNanosThisRenderBlock = 0;

int remainingChildBudgetMs() noexcept {
    if (!childBudgetActive) return -1; // no block budget: keep the per-slot one
    const auto now = juce::Time::getHighResolutionTicks();
    if (now >= childBudgetDeadlineTicks) return 0;
    const auto seconds =
        juce::Time::highResolutionTicksToSeconds(childBudgetDeadlineTicks - now);
    return juce::jmax(1, static_cast<int>(std::ceil(seconds * 1000.0)));
}

void PluginHost::beginChildBlockBudget(double sampleRate, int frames) noexcept {
    childWaitNanosThisRenderBlock = 0;
    childBudgetActive = sampleRate > 0.0 && frames > 0;
    if (!childBudgetActive) return;
    const double blockMs = 1000.0 * static_cast<double>(frames) / sampleRate;
    const double totalMs = juce::jlimit(1.0, 20.0, blockMs * 0.75);
    childBudgetDeadlineTicks =
        juce::Time::getHighResolutionTicks()
        + juce::Time::secondsToHighResolutionTicks(totalMs / 1000.0);
}

std::uint64_t PluginHost::childWaitNanosThisBlock() noexcept {
    return childWaitNanosThisRenderBlock;
}

void PluginHost::prepareToPlay(double sampleRate, int samplesPerBlock) {
    // Audio-thread-visible format, plus the per-block IPC deadline: 75% of a
    // block, clamped to 1..20 ms, so multi-insert chains have headroom without
    // stalling past the hardware callback period.
    playSampleRate_.store(sampleRate, std::memory_order_relaxed);
    playBufferSize_.store(samplesPerBlock, std::memory_order_relaxed);
    if (sampleRate > 0.0 && samplesPerBlock > 0) {
        const double blockMs = 1000.0 * static_cast<double>(samplesPerBlock) / sampleRate;
        const double deadline = juce::jlimit(1.0, 20.0, blockMs * 0.75);
        childBlockDeadlineMs_.store(static_cast<int>(deadline + 0.5), std::memory_order_relaxed);
    }
    // The constructor sizes the scratch to kMaxBlockFrames. If a device ever
    // asks for more (it cannot: submit clamps to that constant too), the child
    // path plays dry rather than allocating here - prepareToPlay can run on the
    // audio thread, so it must not allocate.

    // One predicate decides for both renderers: the in-process plugin and the
    // child were both prepared at the same format, so a new format is the only
    // thing that needs a re-prepare (fix 3).
    bool unchanged = false;
    {
        const juce::ScopedLock lock(pluginLock);
        unchanged = prepared && currentSampleRate == sampleRate
            && currentBufferSize == samplesPerBlock;
    }

    auto host = childHost_.load(std::memory_order_acquire);
    int childLatency = -1;
    if (host != nullptr && host->isAlive() && !unchanged) {
        // Never run control traffic on a path the audio thread can be waiting
        // on: the child re-prepare happens before pluginLock is taken.
        juce::String childError;
        if (!host->prepare(sampleRate, samplesPerBlock, kChildControlTimeoutMs, childError)) {
            juce::Logger::writeToLog("plugin: child host could not re-prepare ("
                                     + childError + ")");
        } else {
            childLatency = host->latencySamples(kChildQueryTimeoutMs);
        }
    }

    const juce::ScopedLock lock(pluginLock);
    currentSampleRate = sampleRate;
    currentBufferSize = samplesPerBlock;
    hasLastWet_.store(false, std::memory_order_relaxed);
    if (plugin != nullptr && !unchanged) {
        pluginprepare::prepareInstance(*plugin, sampleRate, samplesPerBlock);
        prepared = true;
    } else if (host != nullptr) {
        prepared = true;
    }
    if (host != nullptr) {
        if (childLatency >= 0)
            cachedLatencySamples_.store(childLatency, std::memory_order_relaxed);
    } else {
        cachedLatencySamples_.store(plugin != nullptr ? plugin->getLatencySamples() : 0,
                                    std::memory_order_relaxed);
    }
}

void PluginHost::releaseResources() {
    const juce::ScopedLock lock(pluginLock);
    if (plugin != nullptr) {
        plugin->releaseResources();
    }
}

void PluginHost::processBlock(juce::AudioBuffer<float>& buffer, bool bypassed) {
    processBlock(buffer, bypassed, nullptr, nullptr, 0);
}

bool PluginHost::submitChildBlock(juce::AudioBuffer<float>& buffer, bool bypassed,
                                  const float* sideChainL, const float* sideChainR,
                                  int sideChainFrames) {
    if (bypassed || rendererMode_.load(std::memory_order_acquire) != 1) return false;
    auto host = childHost_.load(std::memory_order_acquire);
    if (host == nullptr || !host->isAlive()) return false;
    if (childFailed_.load(std::memory_order_acquire)) {
        const auto countdown = childRetryCountdown_.load(std::memory_order_relaxed);
        if (countdown > 0) {
            childRetryCountdown_.store(countdown - 1, std::memory_order_relaxed);
            return false;
        }
    }

    const int frames = buffer.getNumSamples();
    const int channels = buffer.getNumChannels();
    if (frames <= 0 || channels <= 0 || childScratch_.getNumSamples() < frames) return false;

    const int sourceChannels = juce::jmin(channels, 2);
    for (int channel = 0; channel < 2; ++channel) {
        const int source = juce::jmin(channel, sourceChannels - 1);
        childScratch_.copyFrom(channel, 0, buffer, source, 0, frames);
    }

    if (auto* client = uiAudioClient_.load(std::memory_order_acquire))
        client->publishAudio(childScratch_, frames,
                             playSampleRate_.load(std::memory_order_relaxed),
                             playBufferSize_.load(std::memory_order_relaxed));

    const bool hasKey = sideChainL != nullptr && sideChainR != nullptr
        && sideChainFrames >= frames;
    if (!host->submitBlock(childScratch_, frames, playSampleRate_.load(std::memory_order_relaxed),
                           playBufferSize_.load(std::memory_order_relaxed),
                           hasKey ? sideChainL : nullptr, hasKey ? sideChainR : nullptr,
                           hasKey ? sideChainFrames : 0)) {
        noteChildMiss();
        if (childConsecutiveMisses_.load(std::memory_order_relaxed) == 1
            && hasLastWet_.load(std::memory_order_relaxed)
            && lastWetFrames_ > 0 && lastWetFrames_ <= lastWet_.getNumSamples()) {
            const int fade = juce::jmin(64, frames);
            for (int channel = 0; channel < channels; ++channel) {
                const float prev = lastWet_.getSample(juce::jmin(channel, 1), lastWetFrames_ - 1);
                float* dst = buffer.getWritePointer(channel);
                for (int i = 0; i < fade; ++i) {
                    const float t = static_cast<float>(i + 1) / static_cast<float>(fade + 1);
                    dst[i] = prev * (1.0f - t) + dst[i] * t;
                }
            }
        }
        return false;
    }
    return true;
}

void PluginHost::finishChildBlock(juce::AudioBuffer<float>& buffer) {
    auto host = childHost_.load(std::memory_order_acquire);
    if (host == nullptr) return;
    const int frames = buffer.getNumSamples();
    const int channels = buffer.getNumChannels();
    if (frames <= 0 || channels <= 0 || childScratch_.getNumSamples() < frames) return;

    juce::AudioBuffer<float> view(childScratch_.getArrayOfWritePointers(), 2, 0, frames);
    int waitMs = childBlockDeadlineMs_.load(std::memory_order_relaxed);
    if (const int remaining = remainingChildBudgetMs(); remaining >= 0)
        waitMs = juce::jmin(waitMs, remaining);
    waitMs = juce::jmax(waitMs, kChildBudgetFloorMs);
    const auto childWaitStart = std::chrono::steady_clock::now();
    const bool childBlockReady = host->fetchBlock(view, waitMs);
    childWaitNanosThisRenderBlock += static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - childWaitStart)
            .count());
    if (!childBlockReady) {
        noteChildMiss();
        if (childConsecutiveMisses_.load(std::memory_order_relaxed) == 1
            && hasLastWet_.load(std::memory_order_relaxed)
            && lastWetFrames_ > 0 && lastWetFrames_ <= lastWet_.getNumSamples()) {
            const int fade = juce::jmin(64, frames);
            for (int channel = 0; channel < channels; ++channel) {
                const float prev = lastWet_.getSample(juce::jmin(channel, 1), lastWetFrames_ - 1);
                float* dst = buffer.getWritePointer(channel);
                for (int i = 0; i < fade; ++i) {
                    const float t = static_cast<float>(i + 1) / static_cast<float>(fade + 1);
                    dst[i] = prev * (1.0f - t) + dst[i] * t;
                }
            }
        }
        return;
    }

    noteChildLatency(*host);
    const bool recovering =
        childConsecutiveMisses_.load(std::memory_order_relaxed) > 0
        || childFailed_.load(std::memory_order_relaxed);
    childConsecutiveMisses_.store(0, std::memory_order_relaxed);
    childMissRunMs_.store(0, std::memory_order_relaxed);
    if (childFailed_.load(std::memory_order_relaxed)) {
        childFailed_.store(false, std::memory_order_release);
        childRetryCountdown_.store(0, std::memory_order_relaxed);
    }
    const int fade = recovering ? juce::jmin(64, frames) : 0;
    for (int channel = 0; channel < channels; ++channel) {
        const int srcCh = juce::jmin(channel, 1);
        if (fade > 0) {
            float* dst = buffer.getWritePointer(channel);
            const float* wet = childScratch_.getReadPointer(srcCh);
            for (int i = 0; i < fade; ++i) {
                const float t = static_cast<float>(i + 1) / static_cast<float>(fade + 1);
                dst[i] = dst[i] * (1.0f - t) + wet[i] * t;
            }
            if (frames > fade)
                buffer.copyFrom(channel, fade, childScratch_, srcCh, fade, frames - fade);
        } else {
            buffer.copyFrom(channel, 0, childScratch_, srcCh, 0, frames);
        }
    }
    if (frames > 0 && channels > 0 && lastWet_.getNumSamples() >= frames) {
        for (int channel = 0; channel < 2; ++channel)
            lastWet_.copyFrom(channel, 0, childScratch_, juce::jmin(channel, 1), 0, frames);
        lastWetFrames_ = frames;
        hasLastWet_.store(true, std::memory_order_relaxed);
    }
}

void PluginHost::processBlock(juce::AudioBuffer<float>& buffer, bool bypassed,
                              const float* sideChainL, const float* sideChainR,
                              int sideChainFrames) {
    if (bypassed) {
        return;
    }

    // Child-process path. The renderer mode is fixed for the life of the slot
    // (fix 1): a child-mode slot never falls through to the in-process
    // instance, even when the host pointer is null (before adoption completes
    // or after teardown) - it plays dry instead. See spec §3.2.
    if (rendererMode_.load(std::memory_order_acquire) == 1) {
        auto host = childHost_.load(std::memory_order_acquire);
        if (host == nullptr || !host->isAlive()) {
            return; // dry, explained by childHostStatus()
        }
        if (childFailed_.load(std::memory_order_acquire)) {
            // Latched after a sustained miss run: keep rendering dry but probe
            // again once a second, so a hiccup that outlived the latch heals
            // instead of silencing the insert until a manual reload.
            const auto countdown = childRetryCountdown_.load(std::memory_order_relaxed);
            if (countdown > 0) {
                childRetryCountdown_.store(countdown - 1, std::memory_order_relaxed);
                return; // dry
            }
        }

        const int frames = buffer.getNumSamples();
        const int channels = buffer.getNumChannels();
        if (frames <= 0 || channels <= 0 || childScratch_.getNumSamples() < frames) {
            return; // dry: prepareToPlay has not sized the scratch for this block
        }

        const int sourceChannels = juce::jmin(channels, 2);
        for (int channel = 0; channel < 2; ++channel) {
            const int source = juce::jmin(channel, sourceChannels - 1);
            childScratch_.copyFrom(channel, 0, buffer, source, 0, frames);
        }

        // Pre-insert tap for the isolated editor: dry stereo input, published
        // before the block is handed to the child. A full ring drops the block
        // rather than delaying audio.
        if (auto* client = uiAudioClient_.load(std::memory_order_acquire))
            client->publishAudio(childScratch_, frames,
                                 playSampleRate_.load(std::memory_order_relaxed),
                                 playBufferSize_.load(std::memory_order_relaxed));

        // Forward the side-chain key when it covers this block; otherwise
        // pass nothing so the child renders main-only (keyChannels = 0).
        const bool hasKey = sideChainL != nullptr && sideChainR != nullptr
            && sideChainFrames >= frames;
        if (!host->submitBlock(childScratch_, frames, playSampleRate_.load(std::memory_order_relaxed),
                               playBufferSize_.load(std::memory_order_relaxed),
                               hasKey ? sideChainL : nullptr, hasKey ? sideChainR : nullptr,
                               hasKey ? sideChainFrames : 0)) {
            noteChildMiss();
            // Crossfade from the last wet boundary sample into dry on the
            // first miss instead of looping the whole previous block (which
            // creates block-rate buzz/bit-crushing). Later misses stay dry.
            if (childConsecutiveMisses_.load(std::memory_order_relaxed) == 1
                && hasLastWet_.load(std::memory_order_relaxed)
                && lastWetFrames_ > 0 && lastWetFrames_ <= lastWet_.getNumSamples()) {
                const int fade = juce::jmin(64, frames);
                for (int channel = 0; channel < channels; ++channel) {
                    const float prev = lastWet_.getSample(juce::jmin(channel, 1), lastWetFrames_ - 1);
                    float* dst = buffer.getWritePointer(channel);
                    for (int i = 0; i < fade; ++i) {
                        const float t = static_cast<float>(i + 1) / static_cast<float>(fade + 1);
                        dst[i] = prev * (1.0f - t) + dst[i] * t;
                    }
                }
            }
            return; // dry
        }

        juce::AudioBuffer<float> view(childScratch_.getArrayOfWritePointers(), 2, 0, frames);
        int waitMs = childBlockDeadlineMs_.load(std::memory_order_relaxed);
        if (const int remaining = remainingChildBudgetMs(); remaining >= 0)
            waitMs = juce::jmin(waitMs, remaining);
        // The block's shared budget may be spent before a late slot waits:
        // still give the child a brief floor wait instead of playing dry, so
        // the slot keeps contributing instead of clicking out.
        waitMs = juce::jmax(waitMs, kChildBudgetFloorMs);
        const auto childWaitStart = std::chrono::steady_clock::now();
        const bool childBlockReady = host->fetchBlock(view, waitMs);
        childWaitNanosThisRenderBlock += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - childWaitStart)
                .count());
        if (!childBlockReady) {
            noteChildMiss();
            // Crossfade from the last wet boundary sample into dry on the
            // first miss instead of looping the whole previous block.
            if (childConsecutiveMisses_.load(std::memory_order_relaxed) == 1
                && hasLastWet_.load(std::memory_order_relaxed)
                && lastWetFrames_ > 0 && lastWetFrames_ <= lastWet_.getNumSamples()) {
                const int fade = juce::jmin(64, frames);
                for (int channel = 0; channel < channels; ++channel) {
                    const float prev = lastWet_.getSample(juce::jmin(channel, 1), lastWetFrames_ - 1);
                    float* dst = buffer.getWritePointer(channel);
                    for (int i = 0; i < fade; ++i) {
                        const float t = static_cast<float>(i + 1) / static_cast<float>(fade + 1);
                        dst[i] = prev * (1.0f - t) + dst[i] * t;
                    }
                }
            }
            return;
        }

        noteChildLatency(*host);
        // Healthy block: forget the miss run. A slot that latched during a
        // stall and has been probing since heals the moment a probe lands.
        const bool recovering =
            childConsecutiveMisses_.load(std::memory_order_relaxed) > 0
            || childFailed_.load(std::memory_order_relaxed);
        childConsecutiveMisses_.store(0, std::memory_order_relaxed);
        childMissRunMs_.store(0, std::memory_order_relaxed);
        if (childFailed_.load(std::memory_order_relaxed)) {
            childFailed_.store(false, std::memory_order_release);
            childRetryCountdown_.store(0, std::memory_order_relaxed);
        }
        const int fade = recovering ? juce::jmin(64, frames) : 0;
        for (int channel = 0; channel < channels; ++channel) {
            const int srcCh = juce::jmin(channel, 1);
            if (fade > 0) {
                float* dst = buffer.getWritePointer(channel);
                const float* wet = childScratch_.getReadPointer(srcCh);
                for (int i = 0; i < fade; ++i) {
                    const float t = static_cast<float>(i + 1) / static_cast<float>(fade + 1);
                    dst[i] = dst[i] * (1.0f - t) + wet[i] * t;
                }
                if (frames > fade)
                    buffer.copyFrom(channel, fade, childScratch_, srcCh, fade, frames - fade);
            } else {
                buffer.copyFrom(channel, 0, childScratch_, srcCh, 0, frames);
            }
        }
        // Remember the wet block for the continuity repeat above: the scratch
        // is preallocated, so this copies without allocating or locking.
        if (frames > 0 && channels > 0 && lastWet_.getNumSamples() >= frames) {
            for (int channel = 0; channel < 2; ++channel)
                lastWet_.copyFrom(channel, 0, childScratch_, juce::jmin(channel, 1), 0, frames);
            lastWetFrames_ = frames;
            hasLastWet_.store(true, std::memory_order_relaxed);
        }
        return;
    }

    // In-process path: only slots that were never published with a child host.

    const int frames = buffer.getNumSamples();
    const int channels = buffer.getNumChannels();
    auto rememberWet = [&] {
        const int copyChannels = juce::jmin(2, channels);
        for (int channel = 0; channel < copyChannels; ++channel)
            lastWet_.copyFrom(channel, 0, buffer, channel, 0, frames);
        hasLastWet_.store(copyChannels > 0 && frames > 0, std::memory_order_relaxed);
    };

    const juce::ScopedTryLock lock(pluginLock);
    if (!lock.isLocked() || plugin == nullptr) {
        // A state capture or apply holds the plugin lock. Repeating the last
        // wet block for one block avoids the level jump a dry block makes.
        if (hasLastWet_.load(std::memory_order_relaxed) &&
            frames > 0 && lastWet_.getNumSamples() >= frames) {
            for (int channel = 0; channel < channels; ++channel)
                buffer.copyFrom(channel, 0, lastWet_, juce::jmin(channel, 1), 0, frames);
        }
        return;
    }

    // The rack's editor and parameter bindings point at this instance, so this
    // is the instance that renders - unless the slot was published with a child
    // host, in which case the branch above owns rendering and this path is only
    // ever used by slots that never had a child.
    midiBuffer.clear();
    // A block larger than the one this instance was prepared for overruns the
    // plugin's internal buffers. The device-reopen path keeps the render
    // ceiling below the prepared size, but stay dry if a callback slips through.
    if (prepared && currentBufferSize > 0 && frames > currentBufferSize) {
        return;
    }
    const int sideChannels = sideChainChannels_.load(std::memory_order_relaxed);
    // A VST3 with an active side-chain bus has four input channels. JUCE maps
    // the plugin's buses straight onto the buffer we hand it, so an undersized
    // buffer makes the plugin write past the channel array (0xC0000005 inside
    // processAudio). The composite below is therefore used whenever the plugin
    // wants more inputs than the engine block carries - side-chain source or
    // not - and a plugin that wants more channels than the composite holds is
    // left dry instead of being given a short buffer.
    const int pluginInputs = juce::jmax(1, plugin->getTotalNumInputChannels());
    const int compositeChannels = sideChainComposite_.getNumChannels();
    const bool sideChainReady = sideChannels >= 2 && sideChainL != nullptr
                                && sideChainR != nullptr && sideChainFrames >= frames;
    const bool useComposite = pluginInputs > channels || sideChainReady;
    if (frames > 0 && channels > 0 && compositeChannels >= pluginInputs
        && frames <= sideChainComposite_.getNumSamples() && useComposite) {
        // One contiguous buffer: 0/1 main, 2/3 side-chain key, any further
        // channels silent. Cleared first so a stale key can never leak into a
        // block whose source changed mid-stream.
        sideChainComposite_.clear(0, frames);
        for (int channel = 0; channel < juce::jmin(2, compositeChannels); ++channel) {
            sideChainComposite_.copyFrom(channel, 0, buffer,
                                         juce::jmin(channel, channels - 1), 0, frames);
        }
        if (sideChainReady && compositeChannels >= 4) {
            sideChainComposite_.copyFrom(2, 0, sideChainL, frames);
            sideChainComposite_.copyFrom(3, 0, sideChainR, frames);
        }
        juce::AudioBuffer<float> composite(sideChainComposite_.getArrayOfWritePointers(),
                                           compositeChannels, 0, frames);
        plugin->processBlock(composite, midiBuffer);
        for (int channel = 0; channel < channels; ++channel) {
            buffer.copyFrom(channel, 0, sideChainComposite_, juce::jmin(channel, 1), 0, frames);
        }
        rememberWet();
        return;
    }
    if (pluginInputs > channels) {
        return; // dry: never hand a VST3 fewer channels than its active buses
    }
    plugin->processBlock(buffer, midiBuffer);
    rememberWet();
}

void PluginHost::noteChildMiss() {
    // Audio thread: no allocation, no locks, no logging. A miss on its own is
    // not a fault - the block plays dry and the next one may be fine - so the
    // failure latch needs a run that spans a second of continuous misses. A
    // three-block run is 10-30 ms of wall time and one scheduling hiccup
    // (a page fault, autosave, a plugin state push) used to bury the slot for
    // the rest of the session.
    if (childConsecutiveMisses_.fetch_add(1, std::memory_order_relaxed) + 1 < 3) return;
    const auto rate = playSampleRate_.load(std::memory_order_relaxed);
    const auto frames = playBufferSize_.load(std::memory_order_relaxed);
    const int blockMs = rate > 0.0 && frames > 0
                            ? juce::jlimit(1, 100, static_cast<int>(1000.0 * frames / rate))
                            : 10;
    const auto runMs = childMissRunMs_.fetch_add(blockMs, std::memory_order_relaxed) + blockMs;
    if (runMs >= kChildMissLatchMs) {
        childFailed_.store(true, std::memory_order_release);
        // Probe again in about a second of blocks instead of on every block.
        childRetryCountdown_.store(juce::jmax(8, kChildMissLatchMs / blockMs),
                                   std::memory_order_relaxed);
    }
}

void PluginHost::noteChildLatency(const PluginProcessHost& host) {
    // Audio thread: one relaxed load, and a store pair only when the child's
    // report moved. The child stamps AudioProcessor::getLatencySamples() into
    // every block header, so a plugin that enables oversampling, lookahead or a
    // linear-phase mode mid-session is visible here without a reload. Nothing is
    // rebuilt from the audio thread: bumping the revision is all this does, and
    // AudioEngine::pollPluginLatencyChanges (250 ms) does the bounded control
    // query and the plan rebuild on the message thread.
    const int reported = host.lastFetchLatencySamples();
    if (reported == childLatencySeen_.load(std::memory_order_relaxed)) return;
    childLatencySeen_.store(reported, std::memory_order_relaxed);
    cachedLatencySamples_.store(juce::jmax(0, reported), std::memory_order_relaxed);
    latencyRevision_.fetch_add(1, std::memory_order_relaxed);
}

double PluginHost::getSampleRate() const {
    const juce::ScopedLock lock(pluginLock);
    return currentSampleRate;
}

int PluginHost::getBufferSize() const {
    const juce::ScopedLock lock(pluginLock);
    return currentBufferSize;
}
