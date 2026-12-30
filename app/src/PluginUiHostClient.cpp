#include "PluginUiHostClient.h"

#include "SafeMode.h"

#include <atomic>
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
// Limit for commands nobody waits on: past it the editor counts as hung. Long,
// because it costs nothing: a healthy plugin has been seen to spend 6 s on
// drawing itself for the first time.
constexpr int kPostedTimeoutMs = 20000;
// A state restore after the load. Nothing waits on it, so it may be slow.
constexpr int kRestoreTimeoutMs = 10000;
// How long a poll lingers for the answer to that restore: most plugins need a
// millisecond or two, and catching it here saves a whole poll period.
constexpr int kRestoreLingerMs = 10;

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
        case pluginHostIpc::UiOp::prepare: return "prepare";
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

pluginHostIpc::UiSection* PluginUiHostClient::section() const {
    return channel_ != nullptr
        ? static_cast<pluginHostIpc::UiSection*>(channel_->ui.data()) : nullptr;
}

pluginHostIpc::UiParamSection* PluginUiHostClient::paramSection() const {
    return channel_ != nullptr
        ? static_cast<pluginHostIpc::UiParamSection*>(channel_->params.data()) : nullptr;
}

bool PluginUiHostClient::answered(const pluginHostIpc::UiSection& ui) {
    return ui.responseSeq.load(std::memory_order_acquire)
        == ui.requestSeq.load(std::memory_order_acquire);
}

std::uint64_t PluginUiHostClient::post(Channel& channel, pluginHostIpc::UiOp op) {
    auto& ui = *static_cast<pluginHostIpc::UiSection*>(channel.ui.data());
    ui.status.store(static_cast<std::uint32_t>(0), std::memory_order_release);
    ui.error[0] = '\0';
    ui.op.store(static_cast<std::uint32_t>(op), std::memory_order_release);
    const auto next = ui.requestSeq.load(std::memory_order_acquire) + 1;
    ui.requestSeq.store(next, std::memory_order_release);
    channel.request.signal();
    return next;
}

std::uint64_t PluginUiHostClient::send(pluginHostIpc::UiOp op) {
    lateState_ = false;
    lastSendMs_ = juce::Time::getMillisecondCounterHiRes();
    const auto sequence = post(*channel_, op);
    if (op == pluginHostIpc::UiOp::show || op == pluginHostIpc::UiOp::prepare)
        placeSeq_ = sequence;
    else if (op == pluginHostIpc::UiOp::hide)
        placeSeq_ = 0; // also cancels a reveal that has not happened yet
    return sequence;
}

bool PluginUiHostClient::commandRefused(juce::String& reason) const {
    const auto& ui = *section();
    if (ui.status.load(std::memory_order_acquire)
        == static_cast<std::uint32_t>(pluginHostIpc::ControlStatus::ok))
        return false;
    reason = juce::String::fromUTF8(ui.error).trim();
    if (reason.isEmpty()) reason = "The plugin editor refused the command.";
    return true;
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
    closeAsync();
    showError_.clear();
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
    channelName_ = channelName.isNotEmpty()
        ? channelName
        : pluginHostIpc::uniqueChannelNameFor(file.getFullPathName(), "-ui");

    channel_ = std::make_unique<Channel>();
    if (!channel_->ui.create(pluginHostIpc::uiSectionNameFor(channelName_).toWideCharPointer(),
                             sizeof(pluginHostIpc::UiSection))
        || !channel_->params.create(
            pluginHostIpc::uiParamSectionNameFor(channelName_).toWideCharPointer(),
            sizeof(pluginHostIpc::UiParamSection))) {
        error = "Could not create the plugin editor channel.";
        teardown();
        return false;
    }
    const auto requestName = pluginHostIpc::uiRequestEventNameFor(channelName_);
    const auto responseName = pluginHostIpc::uiResponseEventNameFor(channelName_);
    if (!channel_->request.create(requestName.toWideCharPointer())
        || !channel_->response.create(responseName.toWideCharPointer())) {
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
    phase_ = Phase::loading;
    return true;
}

int PluginUiHostClient::failStart(const juce::String& reason, juce::String& error) {
    error = reason;
    abort();
    return -1;
}

int PluginUiHostClient::pollStart(juce::String& error) {
    error.clear();
    if (!isStarting()) {
        if (isReady()) return 1;
        error = "The plugin editor is not running.";
        return -1;
    }
    auto* ui = section();
    if (ui == nullptr) return failStart("The plugin editor channel is gone.", error);
    // Snapshot the host PID every poll: a failed start tears the section
    // down, and the caller still needs the PID for the orphan check.
    lastHostPid_.store(static_cast<int>(ui->hostPid.load(std::memory_order_acquire)),
                       std::memory_order_relaxed);
    const auto handshake = ui->hostReady.load(std::memory_order_acquire);
    if (handshake == pluginHostIpc::kUiReadyFailed) {
        const juce::String note = juce::String::fromUTF8(ui->error).trim();
        return failStart("The plugin editor could not load '" + pendingFile_.getFileName() + "'."
                             + (note.isNotEmpty() ? " " + note : ""), error);
    }
    if (!isAlive())
        return failStart("The plugin editor exited before it was ready. " + outputAfterExit(),
                         error);

    const double now = juce::Time::getMillisecondCounterHiRes();
    if (phase_ == Phase::loading) {
        if (handshake != pluginHostIpc::kUiReadyLoaded) {
            if (now < startDeadlineMs_) return 0;
            return failStart("The plugin editor did not load '" + pendingFile_.getFileName()
                                 + "' within " + juce::String(startTimeoutMs_ / 1000) + " s.",
                             error);
        }
        cachedEditorHwndValue_.store(
            static_cast<std::uintptr_t>(ui->editorHwnd.load(std::memory_order_acquire)),
            std::memory_order_relaxed);
        cachedEditorWidth_ = ui->editorWidth.load(std::memory_order_acquire);
        cachedEditorHeight_ = ui->editorHeight.load(std::memory_order_acquire);
        if (pendingStateBase64_.isEmpty()) {
            phase_ = Phase::ready;
            return 1;
        }
        // The launch carries no state (a megabyte of base64 does not fit on a
        // Windows command line), so it travels as the first command instead.
        juce::String payloadError;
        if (!setUiPayload(*ui, pendingStateBase64_, payloadError))
            return failStart(payloadError, error);
        pendingStateBase64_.clear();
        send(pluginHostIpc::UiOp::setState);
        phase_ = Phase::restoring;
        startDeadlineMs_ = now + kRestoreTimeoutMs;
        channel_->response.wait(kRestoreLingerMs);
    }

    if (!answered(*ui)) {
        if (now < startDeadlineMs_) return 0;
        return failStart("The plugin editor did not restore the plugin's settings in time.",
                         error);
    }
    juce::String reason;
    if (commandRefused(reason)) return failStart(reason, error);
    phase_ = Phase::ready;
    return 1;
}

void PluginUiHostClient::setShowFields(void* parentHwnd, int x, int y, int width, int height) {
    auto* ui = section();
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
    if (!isReady()) {
        error = isStarting() ? "The plugin editor is still loading."
                             : "The plugin editor is not running.";
        return false;
    }
    // Physical client coordinates arrive ready: the caller (RackView)
    // converted the logical screen bay with peer->globalToLocal and the
    // platform scale, because SetParent parents in the window's client pixels.
    // The previous command reads the same fields, so it must be done first.
    if (!awaitAnswer(kCommandTimeoutMs, true, error)) return false;
    setShowFields(parentHwnd, clientX, clientY, width, height);
    if (!uiCall(pluginHostIpc::UiOp::show, kCommandTimeoutMs, error)) return false;
    audioOpen_.store(true, std::memory_order_release);
    auto* ui = section();
    cachedEditorWidth_ = ui->editorWidth.load(std::memory_order_acquire);
    cachedEditorHeight_ = ui->editorHeight.load(std::memory_order_acquire);
    return true;
}

bool PluginUiHostClient::prepare(void* parentHwnd, int clientX, int clientY, int width,
                                 int height, juce::String& error) {
    error.clear();
    if (!isReady()) {
        error = "The plugin editor is not running.";
        return false;
    }
    if (!answered(*section())) {
        error = "The plugin editor is still answering its previous command.";
        return false;
    }
    setShowFields(parentHwnd, clientX, clientY, width, height);
    send(pluginHostIpc::UiOp::prepare);
    // The host stays prepared after hide(); publishAudio decides whether that
    // alone is enough to keep feeding it, so the setting applies to hosts that
    // are already warm.
    prepared_.store(true, std::memory_order_release);
    return true;
}

bool PluginUiHostClient::hide(juce::String& error) {
    error.clear();
    // Docked state only. A prepared host keeps prepared_ and publishAudio
    // decides from the setting whether it stays fed.
    audioOpen_.store(false, std::memory_order_release);
    if (isStarting()) return true;
    if (!isReady()) {
        error = "The plugin editor is not running.";
        return false;
    }
    return uiCall(pluginHostIpc::UiOp::hide, kCommandTimeoutMs, error);
}

bool PluginUiHostClient::beginShow(void* parentHwnd, int clientX, int clientY, int width,
                                   int height, juce::String& error) {
    error.clear();
    if (!isReady()) {
        error = isStarting() ? "The plugin editor is still loading."
                             : "The plugin editor is not running.";
        return false;
    }
    if (isBusy()) {
        error = "The plugin editor is still answering its previous command.";
        return false;
    }
    hideQueued_ = false;
    showError_.clear();
    setShowFields(parentHwnd, clientX, clientY, width, height);
    send(pluginHostIpc::UiOp::show);
    showInFlight_ = true;
    audioOpen_.store(true, std::memory_order_release);
    return true;
}

void PluginUiHostClient::beginHide() {
    audioOpen_.store(false, std::memory_order_release);
    if (!isReady()) return; // still loading, so it is not on screen
    hideQueued_ = true;
    pump();
}

bool PluginUiHostClient::isBusy() const {
    if (!isReady()) return false;
    const auto& ui = *section();
    return !answered(ui) || ui.placedSeq.load(std::memory_order_acquire) < placeSeq_;
}

void PluginUiHostClient::pump() {
    if (!isReady()) return;
    auto* ui = section();
    if (isBusy() && juce::Time::getMillisecondCounterHiRes() - lastSendMs_ >= kPostedTimeoutMs) {
        const auto op = static_cast<pluginHostIpc::UiOp>(ui->op.load(std::memory_order_acquire));
        const auto reason = "The plugin editor did not answer '"
            + juce::String(uiOperationName(op)) + "' in time.";
        juce::Logger::writeToLog("plugin: closing a hung editor. " + reason);
        closeAsync();
        showError_ = reason;
        return;
    }
    if (!answered(*ui)) return;
    juce::String refusal;
    if (placeSeq_ == ui->requestSeq.load(std::memory_order_acquire) && commandRefused(refusal)) {
        // Nothing will be placed, so there is nothing to wait for either.
        placeSeq_ = 0;
        if (showInFlight_) {
            showError_ = refusal;
            audioOpen_.store(false, std::memory_order_release);
        }
    }
    showInFlight_ = false;
    // One command at a time; the rest goes out on a later call. Off screen
    // first: that is the one the user sees.
    if (hideQueued_) {
        hideQueued_ = false;
        send(pluginHostIpc::UiOp::hide);
        return;
    }
    if (queuedStateBase64_.isEmpty()) return;
    juce::String error;
    if (!setUiPayload(*ui, queuedStateBase64_, error)) {
        // An editor left on the old settings would write them back over the
        // restored ones. Better no editor than that one.
        juce::Logger::writeToLog("plugin: editor closed, its new settings do not fit ("
                                 + error + ")");
        closeAsync();
        return;
    }
    queuedStateBase64_.clear();
    send(pluginHostIpc::UiOp::setState);
}

void PluginUiHostClient::queueState(const juce::String& stateBase64) {
    if (stateBase64.isEmpty()) return;
    if (phase_ == Phase::loading) {
        pendingStateBase64_ = stateBase64;
        return;
    }
    if (phase_ == Phase::idle) return; // the next start reads the live state
    // A read still in flight answers with the settings this state replaces.
    lateState_ = false;
    queuedStateBase64_ = stateBase64;
    pump();
}

bool PluginUiHostClient::pushParameterToHost(int parameterIndex, float normalisedValue) {
    // Refused while the editor loads, so the caller keeps the edit: one that
    // got in now would be overwritten by the saved state that follows.
    if (parameterIndex < 0 || !isReady()) return false;
    auto* params = paramSection();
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
    auto* params = paramSection();
    if (params == nullptr) return false;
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
    const auto* ui = section();
    return lateState_ && ui != nullptr && answered(*ui);
}

juce::String PluginUiHostClient::stateAsBase64(int timeoutMs, juce::String& error) {
    error.clear();
    if (!isReady()) {
        error = isStarting() ? "The plugin editor is still loading."
                             : "The plugin editor is not running.";
        return {};
    }
    if (queuedStateBase64_.isNotEmpty()) {
        error = "The plugin editor is taking over new settings.";
        return {};
    }
    if (!uiCall(pluginHostIpc::UiOp::getState, timeoutMs, error)) return {};
    auto* ui = section();
    ui->payload[sizeof(ui->payload) - 1] = '\0'; // clamp a torn writer
    return juce::String::fromUTF8(ui->payload);
}

bool PluginUiHostClient::awaitAnswer(int timeoutMs, bool killOnTimeout, juce::String& error) {
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    while (!answered(*section())) {
        if (!isAlive()) {
            error = "The plugin editor exited.";
            abort();
            return false;
        }
        if (juce::Time::getMillisecondCounterHiRes() >= deadline) {
            error = "The plugin editor is still answering its previous command.";
            if (killOnTimeout) abort();
            return false;
        }
        channel_->response.wait(10);
    }
    return true;
}

bool PluginUiHostClient::uiCall(pluginHostIpc::UiOp op, int timeoutMs, juce::String& error) {
    if (!isReady() || section() == nullptr) {
        error = "The plugin editor is not running.";
        return false;
    }
    // One command at a time: the host refuses a request that arrives more than
    // one ahead of its last answer, so wait for the catch-up first.
    if (!awaitAnswer(timeoutMs, op != pluginHostIpc::UiOp::getState, error)) return false;

    // Only the next read may consume a late reply. A different command
    // supersedes it, but never writes the slot until the host has finished.
    auto* ui = section();
    const bool reuse = lateState_ && op == pluginHostIpc::UiOp::getState;
    const auto next = reuse ? ui->requestSeq.load(std::memory_order_acquire) : send(op);
    lateState_ = false;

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
        channel_->response.wait(static_cast<unsigned long>(juce::jmin(remaining, 100.0)));
    }
    return !commandRefused(error);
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
    if (auto* ui = section()) {
        pluginHostIpc::uiAudioWrite(ui->audio, audioScratch_.data(), safeFrames, sampleRate,
                                    blockSize);
    }
    audioWriters_.fetch_sub(1, std::memory_order_acq_rel);
}

std::uint64_t PluginUiHostClient::audioBlocksProcessed() const noexcept {
    const auto* ui = section();
    if (ui == nullptr) return 0;
    return ui->audioBlocksProcessed.load(std::memory_order_acquire);
}

void PluginUiHostClient::close() {
    if (!launched && child == nullptr) {
        teardown();
        return;
    }
    // A loading host cannot answer and holds nothing worth keeping, so asking
    // it first would only sit out the timeout.
    if (isReady()) {
        juce::String ignored;
        uiCall(pluginHostIpc::UiOp::close, kCloseTimeoutMs, ignored);
    } else if (child != nullptr) {
        child->kill();
    }
    if (child != nullptr && child->isRunning()) {
        if (!child->waitForProcessToFinish(kCloseTimeoutMs)) {
            child->kill();
            child->waitForProcessToFinish(kCloseTimeoutMs);
        }
    }
    teardown();
}

// A host on its way out, with the channel it still answers on.
struct PluginUiHostClient::Retired {
    std::unique_ptr<juce::ChildProcess> child;
    std::unique_ptr<Channel> channel;
    bool asked = false; // the close command is already in the slot
};

void PluginUiHostClient::reap(Retired& retired) {
    if (!retired.asked) {
        // A state read was still in the slot: let it finish, then ask.
        const auto* ui = static_cast<const pluginHostIpc::UiSection*>(retired.channel->ui.data());
        const auto deadline = juce::Time::getMillisecondCounterHiRes() + kCloseTimeoutMs;
        while (!answered(*ui) && retired.child->isRunning()
               && juce::Time::getMillisecondCounterHiRes() < deadline)
            retired.channel->response.wait(20);
        if (answered(*ui)) post(*retired.channel, pluginHostIpc::UiOp::close);
    }
    if (retired.child->waitForProcessToFinish(kCloseTimeoutMs)) return;
    retired.child->kill();
    retired.child->waitForProcessToFinish(kCloseTimeoutMs);
}

void PluginUiHostClient::closeAsync() {
    if (child == nullptr || section() == nullptr) {
        close();
        return;
    }
    const bool ready = isReady();
    closeAudioFeed();
    stopWatcher();
    auto retired = std::make_shared<Retired>();
    retired->child = std::move(child);
    retired->channel = std::move(channel_);
    if (!ready) {
        retired->child->kill();
        retired->asked = true;
    } else if (answered(*static_cast<pluginHostIpc::UiSection*>(retired->channel->ui.data()))) {
        post(*retired->channel, pluginHostIpc::UiOp::close);
        retired->asked = true;
    }
    teardown();
    if (!juce::Thread::launch([retired] { reap(*retired); })) reap(*retired);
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
    if (const auto* ui = section()) {
        const int live = ui->editorWidth.load(std::memory_order_acquire);
        if (live > 0) return live;
    }
    return cachedEditorWidth_;
}

int PluginUiHostClient::editorHeight() const {
    if (const auto* ui = section()) {
        const int live = ui->editorHeight.load(std::memory_order_acquire);
        if (live > 0) return live;
    }
    return cachedEditorHeight_;
}

int PluginUiHostClient::processId() const {
    // Live while the section is mapped; the last snapshot after teardown so
    // a failed start can still name its process.
    if (const auto* ui = section())
        return static_cast<int>(ui->hostPid.load(std::memory_order_acquire));
    return lastHostPid_.load(std::memory_order_acquire);
}

std::uint64_t PluginUiHostClient::gateStrips() const {
    const auto* ui = section();
    if (ui == nullptr) return 0;
    return ui->gateStrips.load(std::memory_order_acquire);
}

std::uint64_t PluginUiHostClient::gateRegates() const {
    const auto* ui = section();
    if (ui == nullptr) return 0;
    return ui->gateRegates.load(std::memory_order_acquire);
}

std::uint64_t PluginUiHostClient::gateReentrant() const {
    const auto* ui = section();
    if (ui == nullptr) return 0;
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

void PluginUiHostClient::closeAudioFeed() {
    // Every path that lets the channel go must stop the audio feed and wait
    // out in-flight writers first: the tap holds the client pointer across
    // close. The flags are cleared first (seq_cst so a writer that read them
    // before the clear is ordered before the drain) and each writer is a
    // bounded memcpy, so the wait is short.
    audioOpen_.store(false, std::memory_order_seq_cst);
    prepared_.store(false, std::memory_order_seq_cst);
    while (audioWriters_.load(std::memory_order_seq_cst) != 0) {
        juce::Thread::sleep(1);
    }
}

void PluginUiHostClient::teardown() {
    closeAudioFeed();
    stopWatcher();
    phase_ = Phase::idle;
    pendingStateBase64_.clear();
    queuedStateBase64_.clear();
    hideQueued_ = false;
    showInFlight_ = false;
    placeSeq_ = 0;
    lateState_ = false;
    launched = false;
    alive_.store(false, std::memory_order_release);
    child.reset();
    channel_.reset();
    lastToAppSeq_ = 0;
    reportedToAppPending_ = 0;
    cachedEditorHwndValue_.store(0, std::memory_order_relaxed);
    // The next plugin's size is unknown until it loads; the old one must not
    // stand in for it.
    cachedEditorWidth_ = 0;
    cachedEditorHeight_ = 0;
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
            watchWake_.wait(20);
        }
    });
}

void PluginUiHostClient::stopWatcher() {
    watchStop_.store(true, std::memory_order_release);
    watchWake_.signal();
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
