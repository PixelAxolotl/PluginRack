#include "PluginUiHostClient.h"

#include "SafeMode.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>

namespace {

// Five-second start deadline shared with the design doc; the caller passes it
// in, this is only the fallback when it passes nonsense.
constexpr int kDefaultStartTimeoutMs = 5000;
// A close that needs killing must not park the message thread: ask, wait
// briefly, then kill.
constexpr int kCloseTimeoutMs = 2000;
constexpr int kCommandTimeoutMs = 2000;

bool payloadFits(const char* text, std::size_t length) {
    return text != nullptr && length <= sizeof(pluginHostIpc::UiSection::payload) - 1;
}

const char* uiOperationName(pluginHostIpc::UiOp op) {
    switch (op) {
        case pluginHostIpc::UiOp::show: return "show";
        case pluginHostIpc::UiOp::hide: return "hide";
        case pluginHostIpc::UiOp::setState: return "setState";
        case pluginHostIpc::UiOp::close: return "close";
        case pluginHostIpc::UiOp::ping: return "ping";
        case pluginHostIpc::UiOp::getState: return "getState";
        case pluginHostIpc::UiOp::none: return "none";
    }
    return "unknown";
}

} // namespace

std::atomic<bool> PluginUiHostClient::keepWarmAudio_{false};

void PluginUiHostClient::setKeepWarmAudioEnabled(bool enabled) {
    keepWarmAudio_.store(enabled, std::memory_order_release);
}

bool PluginUiHostClient::keepWarmAudioEnabled() {
    return keepWarmAudio_.load(std::memory_order_acquire);
}

PluginUiHostClient::~PluginUiHostClient() {
    close();
}

bool PluginUiHostClient::setUiPayload(pluginHostIpc::UiSection& ui, const juce::String& text,
                                      juce::String& error) {
    const auto bytes = text.getNumBytesAsUTF8();
    if (!payloadFits(text.toRawUTF8(), bytes)) {
        error = "The plugin state is larger than the UI channel.";
        return false;
    }
    if (bytes > 0) std::memcpy(ui.payload, text.toRawUTF8(), bytes);
    ui.payload[bytes] = '\0';
    return true;
}

bool PluginUiHostClient::start(const juce::File& file, int uniqueId,
                               const juce::String& channelName,
                               const juce::String& stateBase64, void* parentHwnd,
                               int timeoutMs, juce::String& error) {
    if (!beginStart(file, uniqueId, channelName, stateBase64, parentHwnd, timeoutMs, error))
        return false;
    for (;;) {
        const int result = pollStart(error);
        if (result < 0) return false;
        if (result > 0) return true;
        juce::Thread::sleep(20);
    }
}

bool PluginUiHostClient::beginStart(const juce::File& file, int uniqueId,
                                    const juce::String& channelName,
                                    const juce::String& stateBase64, void* parentHwnd,
                                    int timeoutMs, juce::String& error) {
    error.clear();
    if (!safeMode::allowsPluginEditor()) {
        error = safeMode::kEditorBlockedMessage;
        return false;
    }
    close();
    starting_ = false;
    pendingStateBase64_.clear();
    lastHostPid_.store(0, std::memory_order_relaxed);
    if (timeoutMs <= 0) timeoutMs = kDefaultStartTimeoutMs;

    const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    if (!executable.existsAsFile()) {
        error = "The plugin UI host process is missing.";
        return false;
    }
    if (!file.exists()) {
        error = "The plugin file no longer exists.";
        return false;
    }

    // Per hosted slot, never per plugin file: a scene can show the same VST3
    // in several bays, and two hosts must never share one channel.
    static std::atomic<unsigned> channelCounter{0};
    channelName_ = channelName.isNotEmpty()
        ? channelName
        : pluginHostIpc::sharedNameFor(file.getFullPathName()) + "-ui-"
            + juce::String(static_cast<int>(++channelCounter));

    if (!uiSection.create(pluginHostIpc::uiSectionNameFor(channelName_).toWideCharPointer(),
                          sizeof(pluginHostIpc::UiSection))) {
        error = "Could not create the plugin editor channel.";
        teardown();
        return false;
    }
    if (!uiParamSection.create(
            pluginHostIpc::uiParamSectionNameFor(channelName_).toWideCharPointer(),
            sizeof(pluginHostIpc::UiParamSection))) {
        error = "Could not create the plugin editor channel.";
        teardown();
        return false;
    }
    const auto requestName = pluginHostIpc::uiRequestEventNameFor(channelName_);
    const auto responseName = pluginHostIpc::uiResponseEventNameFor(channelName_);
    if (!requestEvent.create(requestName.toWideCharPointer())
        || !responseEvent.create(responseName.toWideCharPointer())) {
        error = "Could not create the plugin editor events.";
        teardown();
        return false;
    }

    const pluginHostIpc::UiLaunch launch{file, uniqueId, channelName_, parentHwnd};
    child = std::make_unique<juce::ChildProcess>();
    if (!child->start(launch.toArguments(executable.getFullPathName()),
                      juce::ChildProcess::wantStdOut)) {
        error = "The plugin editor process could not start.";
        teardown();
        return false;
    }
    launched = true;
    alive_.store(true, std::memory_order_release);
    cachedEditorHwndValue_.store(0, std::memory_order_relaxed);
    startWatcher();

    // Poll the shared ready flag, never stdout: reading the child's output
    // pipe blocks when there is nothing buffered (see
    // ControlSection::hostReady).
    pendingFile_ = file;
    pendingStateBase64_ = stateBase64;
    startDeadlineMs_ = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    startTimeoutMs_ = timeoutMs;
    starting_ = true;
    return true;
}

int PluginUiHostClient::pollStart(juce::String& error) {
    error.clear();
    if (!starting_) {
        if (isAlive()) return 1;
        error = "The plugin editor is not running.";
        return -1;
    }
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    if (ui == nullptr) {
        error = "The plugin editor channel is gone.";
        starting_ = false;
        return -1;
    }
    // Snapshot the host PID every poll: a failed start tears the section
    // down, and the caller still needs the PID for the orphan check.
    lastHostPid_.store(static_cast<int>(ui->hostPid.load(std::memory_order_acquire)),
                       std::memory_order_relaxed);
    const auto state = ui->hostReady.load(std::memory_order_acquire);
    if (state == pluginHostIpc::kUiReadyFailed) {
        const juce::String note = juce::String::fromUTF8(ui->error).trim();
        error = "The plugin editor could not load '"
            + pendingFile_.getFileName() + "'."
            + (note.isNotEmpty() ? " " + note : "");
        starting_ = false;
        abort();
        return -1;
    }
    if (!isAlive()) {
        error = "The plugin editor exited before it was ready. " + outputAfterExit();
        starting_ = false;
        abort();
        return -1;
    }
    if (juce::Time::getMillisecondCounterHiRes() >= startDeadlineMs_) {
        error = "The plugin editor did not load '" + pendingFile_.getFileName()
            + "' within " + juce::String(startTimeoutMs_ / 1000) + " s.";
        starting_ = false;
        abort();
        return -1;
    }
    if (state != pluginHostIpc::kUiReadyLoaded) return 0;

    cachedEditorHwndValue_.store(
        static_cast<std::uintptr_t>(ui->editorHwnd.load(std::memory_order_acquire)),
        std::memory_order_relaxed);
    cachedEditorWidth_ = ui->editorWidth.load(std::memory_order_acquire);
    cachedEditorHeight_ = ui->editorHeight.load(std::memory_order_acquire);

    // The launch carries no state (a megabyte of base64 does not fit on a
    // Windows command line), so it travels as the first command instead.
    if (pendingStateBase64_.isNotEmpty()) {
        if (!setUiPayload(*ui, pendingStateBase64_, error)) {
            starting_ = false;
            abort();
            return -1;
        }
        if (!uiCall(pluginHostIpc::UiOp::setState, kCommandTimeoutMs, error)) {
            starting_ = false;
            abort();
            return -1;
        }
    }
    pendingStateBase64_.clear();
    starting_ = false;
    return 1;
}

void PluginUiHostClient::setShowFields(void* parentHwnd, int x, int y, int width, int height) {
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    ui->parentHwnd.store(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parentHwnd)),
                         std::memory_order_release);
    ui->x.store(x, std::memory_order_release);
    ui->y.store(y, std::memory_order_release);
    ui->width.store(width, std::memory_order_release);
    ui->height.store(height, std::memory_order_release);
}

bool PluginUiHostClient::show(void* parentHwnd, int clientX, int clientY, int width,
                              int height, juce::String& error) {
    error.clear();
    if (!isAlive() || uiSection.data() == nullptr) {
        error = "The plugin editor is not running.";
        return false;
    }
    // Physical client coordinates arrive ready: the caller (RackView)
    // converted the logical screen bay with peer->globalToLocal and the
    // platform scale, because SetParent parents in the window's client pixels.
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    setShowFields(parentHwnd, clientX, clientY, width, height);
    if (!uiCall(pluginHostIpc::UiOp::show, kCommandTimeoutMs, error)) return false;
    audioOpen_.store(true, std::memory_order_release);
    cachedEditorWidth_ = ui->editorWidth.load(std::memory_order_acquire);
    cachedEditorHeight_ = ui->editorHeight.load(std::memory_order_acquire);
    return true;
}

bool PluginUiHostClient::prepare(void* parentHwnd, int clientX, int clientY, int width,
                                 int height, juce::String& error) {
    error.clear();
    if (!isAlive() || uiSection.data() == nullptr) {
        error = "The plugin editor is not running.";
        return false;
    }
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    setShowFields(parentHwnd, clientX, clientY, width, height);
    if (!uiCall(pluginHostIpc::UiOp::prepare, kCommandTimeoutMs, error)) return false;
    // The host stays prepared after hide(); publishAudio decides whether that
    // alone is enough to keep feeding it, so the setting applies to hosts that
    // are already warm.
    prepared_.store(true, std::memory_order_release);
    cachedEditorWidth_ = ui->editorWidth.load(std::memory_order_acquire);
    cachedEditorHeight_ = ui->editorHeight.load(std::memory_order_acquire);
    return true;
}

bool PluginUiHostClient::hide(juce::String& error) {
    error.clear();
    // Docked state only. A prepared host keeps prepared_ and publishAudio
    // decides from the setting whether it stays fed.
    audioOpen_.store(false, std::memory_order_release);
    if (!isAlive() || uiSection.data() == nullptr) {
        error = "The plugin editor is not running.";
        return false;
    }
    return uiCall(pluginHostIpc::UiOp::hide, kCommandTimeoutMs, error);
}

bool PluginUiHostClient::pushParameterToHost(int parameterIndex, float normalisedValue) {
    if (parameterIndex < 0 || uiParamSection.data() == nullptr) return false;
    if (!isAlive()) return false;
    auto* params = static_cast<pluginHostIpc::UiParamSection*>(uiParamSection.data());
    pluginHostIpc::ParamMsg msg;
    msg.id = static_cast<std::uint32_t>(parameterIndex);
    msg.value = juce::jlimit(0.0f, 1.0f, normalisedValue);
    msg.flags = 0;
    // A full ring drops the edit and the gap counter asks for a state resync;
    // the caller (the rack knob) retries on its next move.
    return pluginHostIpc::paramRingPush(params->toHost, msg);
}

bool PluginUiHostClient::drainParameterEdits(
    const std::function<void(int, float, bool gestureStart, bool gestureEnd,
                             const juce::String& text)>& sink) {
    if (uiParamSection.data() == nullptr) return false;
    auto* params = static_cast<pluginHostIpc::UiParamSection*>(uiParamSection.data());
    bool loss = false;
    if (sink != nullptr) {
        pluginHostIpc::ParamMsg msg;
        while (pluginHostIpc::paramRingPop(params->toApp, msg)) {
            if (pluginHostIpc::paramSeqGapped(lastToAppSeq_, msg.seq)) {
                // A drop between two delivered edits: one count, the same
                // convention the child uses for its own drain gaps.
                params->toApp.paramGapCount.fetch_add(1, std::memory_order_release);
                loss = true;
            }
            lastToAppSeq_ = msg.seq;
            // The field is fixed-width and paramTextSet always terminates it;
            // clamp anyway so a corrupted mapping cannot read past the slot.
            const juce::String text(msg.text, static_cast<std::size_t>(pluginHostIpc::kParamTextBytes - 1));
            sink(static_cast<int>(msg.id), msg.value,
                 (msg.flags & pluginHostIpc::kParamFlagGestureActive) != 0,
                 (msg.flags & pluginHostIpc::kParamFlagGestureEnd) != 0, text);
        }
    }
    // A drop with no later message leaves produced ahead of consumed with
    // nothing to pop. Report it once per pending count; the baseline resets
    // when the count returns to 0 (a resync drained past it).
    const auto pending = pluginHostIpc::paramRingLostMessages(params->toApp);
    if (pending == 0) {
        reportedToAppPending_ = 0;
    } else if (pending != reportedToAppPending_) {
        reportedToAppPending_ = pending;
        params->toApp.paramGapCount.fetch_add(1, std::memory_order_release);
        loss = true;
    }
    return loss;
}

void PluginUiHostClient::drainParameterEdits(const std::function<void(int, float)>& sink) {
    if (sink == nullptr) return;
    drainParameterEdits(
        std::function<void(int, float, bool, bool, const juce::String&)>(
            [&sink](int index, float value, bool, bool, const juce::String&) {
                sink(index, value);
            }));
}

bool PluginUiHostClient::stateReplyReady() const {
    const auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
    return lateState_ && ui != nullptr && ui->responseSeq.load(std::memory_order_acquire)
        == ui->requestSeq.load(std::memory_order_acquire);
}

juce::String PluginUiHostClient::stateAsBase64(int timeoutMs, juce::String& error) {
    error.clear();
    if (!isAlive() || uiSection.data() == nullptr) {
        error = "The plugin editor is not running.";
        return {};
    }
    if (!uiCall(pluginHostIpc::UiOp::getState, timeoutMs, error)) return {};
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    ui->payload[sizeof(ui->payload) - 1] = '\0'; // clamp a torn writer
    return juce::String::fromUTF8(ui->payload);
}

bool PluginUiHostClient::uiCall(pluginHostIpc::UiOp op, int timeoutMs, juce::String& error) {
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    if (ui == nullptr || !requestEvent.isOpen() || !responseEvent.isOpen()) {
        error = "The plugin editor channel is not open.";
        return false;
    }
    if (!isAlive()) {
        error = "The plugin editor is not running.";
        return false;
    }

    // One command at a time: the host refuses a request that arrives more than
    // one ahead of its last answer, so wait for the catch-up first.
    const auto catchUpDeadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    for (;;) {
        const auto request = ui->requestSeq.load(std::memory_order_acquire);
        const auto responded = ui->responseSeq.load(std::memory_order_acquire);
        if (responded == request) break;
        if (!isAlive()) {
            error = "The plugin editor exited.";
            abort();
            return false;
        }
        if (juce::Time::getMillisecondCounterHiRes() >= catchUpDeadline) {
            error = "The plugin editor is still answering its previous command.";
            if (op != pluginHostIpc::UiOp::getState) abort();
            return false;
        }
        responseEvent.wait(10);
    }

    // Only the next read may consume a late reply. A different command
    // supersedes it, but never writes the slot until the host has finished.
    const bool reuse = lateState_ && op == pluginHostIpc::UiOp::getState;
    lateState_ = false;
    auto next = ui->requestSeq.load(std::memory_order_acquire);
    if (!reuse) {
        ui->status.store(static_cast<std::uint32_t>(0), std::memory_order_release);
        ui->error[0] = '\0';
        ui->op.store(static_cast<std::uint32_t>(op), std::memory_order_release);
        ui->requestSeq.store(++next, std::memory_order_release);
        requestEvent.signal();
    }

    const auto deadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    for (;;) {
        if (ui->responseSeq.load(std::memory_order_acquire) == next) break;
        if (!isAlive()) {
            error = "The plugin editor exited during the command. " + outputAfterExit();
            abort();
            return false;
        }
        const double remaining = deadline - juce::Time::getMillisecondCounterHiRes();
        if (remaining <= 0.0) {
            error = "The plugin editor did not answer '"
                + juce::String(uiOperationName(op)) + "' in time.";
            if (op == pluginHostIpc::UiOp::getState) lateState_ = true;
            else abort();
            return false;
        }
        responseEvent.wait(static_cast<unsigned long>(juce::jmin(remaining, 100.0)));
    }
    if (ui->status.load(std::memory_order_acquire)
        != static_cast<std::uint32_t>(pluginHostIpc::ControlStatus::ok)) {
        const juce::String note = juce::String::fromUTF8(ui->error).trim();
        error = note.isNotEmpty() ? note : "The plugin editor refused the command.";
        return false;
    }
    return true;
}

void PluginUiHostClient::publishAudio(const juce::AudioBuffer<float>& buffer, int frames,
                                        double sampleRate, int blockSize) noexcept {
    // Audio thread: no allocation, no locks, no logging. The open flag is
    // cleared before the section is unmapped, and close() waits out in-flight
    // writers, so the mapping below stays valid.
    // A docked host is always fed. A warm host is fed only while the setting
    // asks for it, read per block so toggling it applies to hosts that are
    // already prepared.
    // seq_cst pairs with teardown's seq_cst clear + writer drain: either the
    // writer sees the closed gate, or teardown sees its counter.
    const auto feedOpen = [this] {
        return audioOpen_.load(std::memory_order_seq_cst)
               || (prepared_.load(std::memory_order_seq_cst) && keepWarmAudioEnabled());
    };
    if (!feedOpen()) return;
    audioWriters_.fetch_add(1, std::memory_order_acq_rel);
    if (!feedOpen()) {
        audioWriters_.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }
    int safeFrames = frames;
    if (safeFrames > pluginHostIpc::kMaxBlockFrames) safeFrames = pluginHostIpc::kMaxBlockFrames;
    if (safeFrames > buffer.getNumSamples()) safeFrames = buffer.getNumSamples();
    if (safeFrames <= 0) {
        audioWriters_.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }
    const int channels = buffer.getNumChannels();
    const float* left = channels > 0 ? buffer.getReadPointer(0) : nullptr;
    const float* right = channels > 1 ? buffer.getReadPointer(1) : left;
    for (int i = 0; i < safeFrames; ++i) {
        audioScratch_[static_cast<std::size_t>(i) * 2] = left != nullptr ? left[i] : 0.0f;
        audioScratch_[static_cast<std::size_t>(i) * 2 + 1] =
            right != nullptr ? right[i] : (left != nullptr ? left[i] : 0.0f);
    }
    if (auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data())) {
        pluginHostIpc::uiAudioWrite(ui->audio, audioScratch_.data(), safeFrames, sampleRate,
                                    blockSize);
    }
    audioWriters_.fetch_sub(1, std::memory_order_acq_rel);
}

std::uint64_t PluginUiHostClient::audioBlocksProcessed() const noexcept {
    auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
    if (ui == nullptr) return 0;
    return ui->audioBlocksProcessed.load(std::memory_order_acquire);
}

void PluginUiHostClient::close() {
    // A close during a pending beginStart cancels it: pollStart must not
    // report the host ready after the caller asked for it to stop.
    starting_ = false;
    if (!launched && child == nullptr) {
        teardown();
        return;
    }
    if (isAlive() && uiSection.data() != nullptr && requestEvent.isOpen()
        && responseEvent.isOpen()) {
        juce::String ignored;
        uiCall(pluginHostIpc::UiOp::close, kCloseTimeoutMs, ignored);
    }
    if (child != nullptr && child->isRunning()) {
        if (!child->waitForProcessToFinish(kCloseTimeoutMs)) {
            child->kill();
            child->waitForProcessToFinish(kCloseTimeoutMs);
        }
    }
    teardown();
}

bool PluginUiHostClient::isAlive() const {
    // alive_ falls within ~100 ms of the exit through the watcher even when
    // no command is in flight; the direct poll covers the window before the
    // watcher's first check.
    return launched && alive_.load(std::memory_order_acquire) && child != nullptr
        && child->isRunning();
}

void* PluginUiHostClient::editorHwnd() const {
    return reinterpret_cast<void*>(cachedEditorHwndValue_.load(std::memory_order_acquire));
}

int PluginUiHostClient::editorWidth() const {
    if (uiSection.data() != nullptr) {
        const auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
        const int live = ui->editorWidth.load(std::memory_order_acquire);
        if (live > 0) return live;
    }
    return cachedEditorWidth_;
}

int PluginUiHostClient::editorHeight() const {
    if (uiSection.data() != nullptr) {
        const auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
        const int live = ui->editorHeight.load(std::memory_order_acquire);
        if (live > 0) return live;
    }
    return cachedEditorHeight_;
}

int PluginUiHostClient::processId() const {
    // Live while the section is mapped; the last snapshot after teardown so
    // a failed start can still name its process.
    if (uiSection.data() != nullptr) {
        const auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
        return static_cast<int>(ui->hostPid.load(std::memory_order_acquire));
    }
    return lastHostPid_.load(std::memory_order_acquire);
}

std::uint64_t PluginUiHostClient::gateStrips() const {
    if (uiSection.data() == nullptr) return 0;
    const auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
    return ui->gateStrips.load(std::memory_order_acquire);
}

std::uint64_t PluginUiHostClient::gateRegates() const {
    if (uiSection.data() == nullptr) return 0;
    const auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
    return ui->gateRegates.load(std::memory_order_acquire);
}

std::uint64_t PluginUiHostClient::gateReentrant() const {
    if (uiSection.data() == nullptr) return 0;
    const auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
    return ui->gateReentrant.load(std::memory_order_acquire);
}

juce::String PluginUiHostClient::outputAfterExit() {
    // Only safe once the child is gone: readProcessOutput blocks while the
    // pipe is still open and empty, so a live child would hang the caller.
    if (child == nullptr) return {};
    if (child->isRunning()) {
        child->kill();
        child->waitForProcessToFinish(1000);
    }
    return child->readAllProcessOutput().trim();
}

void PluginUiHostClient::teardown() {
    // Every teardown path, including abort() after a timed-out UI command, must
    // stop the audio feed and wait out in-flight writers before unmapping: the
    // tap holds the client pointer across close. The flags are cleared first
    // (seq_cst so a writer that read them before the clear is ordered before
    // the drain) and each writer is a bounded memcpy, so the wait is short.
    audioOpen_.store(false, std::memory_order_seq_cst);
    prepared_.store(false, std::memory_order_seq_cst);
    while (audioWriters_.load(std::memory_order_seq_cst) != 0) {
        juce::Thread::sleep(1);
    }
    stopWatcher();
    lateState_ = false;
    launched = false;
    alive_.store(false, std::memory_order_release);
    child.reset();
    lastToAppSeq_ = 0;
    reportedToAppPending_ = 0;
    uiSection.close();
    uiParamSection.close();
    requestEvent.close();
    responseEvent.close();
    cachedEditorHwndValue_.store(0, std::memory_order_relaxed);
}

void PluginUiHostClient::startWatcher() {
    stopWatcher();
    watchStop_.store(false, std::memory_order_release);
    // The raw handle stays valid until teardown joins this thread: the
    // unique_ptr is only reset after the join.
    juce::ChildProcess* const raw = child.get();
    watchThread_ = std::thread([this, raw] {
        for (;;) {
            if (watchStop_.load(std::memory_order_acquire)) return;
            if (raw == nullptr || !raw->isRunning()) {
                if (raw != nullptr && !watchStop_.load(std::memory_order_acquire))
                    juce::Logger::writeToLog("plugin: editor exited, channel " + channelName_
                        + " code 0x" + juce::String::toHexString((int) raw->getExitCode()));
                // The host is gone: clear the cached window handle (a foreign
                // window dies with its process) and report dead within one
                // poll period of the exit.
                cachedEditorHwndValue_.store(0, std::memory_order_release);
                alive_.store(false, std::memory_order_release);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
}

void PluginUiHostClient::stopWatcher() {
    watchStop_.store(true, std::memory_order_release);
    // Never join from inside the watcher itself: it never calls close,
    // teardown or abort, so this is always the message thread (or the
    // destructor on it).
    if (watchThread_.joinable()
        && std::this_thread::get_id() != watchThread_.get_id())
        watchThread_.join();
}

void PluginUiHostClient::abort() {
    // A timed-out or dead child must not stay open with an outstanding
    // request: kill it, wait briefly, then drop every handle. close() stays
    // safe afterwards: with nothing launched it returns immediately.
    if (child != nullptr && child->isRunning()) {
        child->kill();
        child->waitForProcessToFinish(kCloseTimeoutMs);
    }
    teardown();
}
