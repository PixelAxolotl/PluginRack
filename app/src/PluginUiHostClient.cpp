#include "PluginUiHostClient.h"

#include <atomic>
#include <cstring>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
#endif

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

} // namespace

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
    error.clear();
    close();
    if (timeoutMs <= 0) timeoutMs = kDefaultStartTimeoutMs;

    const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    if (!executable.existsAsFile()) {
        error = "The plugin UI host process is missing.";
        return false;
    }
    if (!file.existsAsFile()) {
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

    // Poll the shared ready flag, never stdout: reading the child's output
    // pipe blocks when there is nothing buffered (see
    // ControlSection::hostReady).
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    for (;;) {
        const auto state = ui->hostReady.load(std::memory_order_acquire);
        if (state == pluginHostIpc::kUiReadyLoaded) break;
        if (state == pluginHostIpc::kUiReadyFailed) {
            const juce::String note = juce::String::fromUTF8(ui->error).trim();
            error = "The plugin editor could not load '"
                + file.getFileName() + "'."
                + (note.isNotEmpty() ? " " + note : "");
            teardown();
            return false;
        }
        if (!isAlive()) {
            error = "The plugin editor exited before it was ready. " + outputAfterExit();
            teardown();
            return false;
        }
        if (juce::Time::getMillisecondCounterHiRes() >= deadline) {
            error = "The plugin editor did not load '" + file.getFileName()
                + "' within " + juce::String(timeoutMs / 1000) + " s.";
            teardown();
            return false;
        }
        juce::Thread::sleep(20);
    }

    cachedEditorHwnd_ = reinterpret_cast<void*>(
        static_cast<std::uintptr_t>(ui->editorHwnd.load(std::memory_order_acquire)));
    cachedEditorWidth_ = ui->editorWidth.load(std::memory_order_acquire);
    cachedEditorHeight_ = ui->editorHeight.load(std::memory_order_acquire);

    // The launch carries no state (a megabyte of base64 does not fit on a
    // Windows command line), so it travels as the first command instead.
    if (stateBase64.isNotEmpty()) {
        if (!setUiPayload(*ui, stateBase64, error)) {
            teardown();
            return false;
        }
        if (!uiCall(pluginHostIpc::UiOp::setState, kCommandTimeoutMs, error)) {
            teardown();
            return false;
        }
    }
    return true;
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

bool PluginUiHostClient::show(void* parentHwnd, int screenX, int screenY, int width,
                              int height, juce::String& error) {
    error.clear();
    if (!isAlive() || uiSection.data() == nullptr) {
        error = "The plugin editor is not running.";
        return false;
    }
    // The host embeds with SetParent, which parents in client coordinates:
    // translate the bay's screen rectangle first.
    int clientX = screenX;
    int clientY = screenY;
#if JUCE_WINDOWS
    if (parentHwnd != nullptr) {
        POINT topLeft{static_cast<LONG>(screenX), static_cast<LONG>(screenY)};
        if (::ScreenToClient(static_cast<HWND>(parentHwnd), &topLeft) == FALSE) {
            error = "The editor bay position could not be resolved.";
            return false;
        }
        clientX = topLeft.x;
        clientY = topLeft.y;
    }
#endif
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    setShowFields(parentHwnd, clientX, clientY, width, height);
    if (!uiCall(pluginHostIpc::UiOp::show, kCommandTimeoutMs, error)) return false;
    cachedEditorWidth_ = ui->editorWidth.load(std::memory_order_acquire);
    cachedEditorHeight_ = ui->editorHeight.load(std::memory_order_acquire);
    return true;
}

bool PluginUiHostClient::hide(juce::String& error) {
    error.clear();
    if (!isAlive() || uiSection.data() == nullptr) {
        error = "The plugin editor is not running.";
        return false;
    }
    return uiCall(pluginHostIpc::UiOp::hide, kCommandTimeoutMs, error);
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
            return false;
        }
        if (juce::Time::getMillisecondCounterHiRes() >= catchUpDeadline) {
            error = "The plugin editor is still answering its previous command.";
            return false;
        }
        responseEvent.wait(10);
    }

    ui->status.store(static_cast<std::uint32_t>(0), std::memory_order_release);
    ui->error[0] = '\0';
    ui->op.store(static_cast<std::uint32_t>(op), std::memory_order_release);
    const auto next = ui->requestSeq.load(std::memory_order_acquire) + 1;
    ui->requestSeq.store(next, std::memory_order_release);
    requestEvent.signal();

    const auto deadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    for (;;) {
        if (ui->responseSeq.load(std::memory_order_acquire) == next) break;
        if (!isAlive()) {
            error = "The plugin editor exited during the command. " + outputAfterExit();
            return false;
        }
        const double remaining = deadline - juce::Time::getMillisecondCounterHiRes();
        if (remaining <= 0.0) {
            error = "The plugin editor did not answer in time.";
            return false;
        }
        responseEvent.wait(static_cast<unsigned long>(juce::jmin(remaining, 100.0)));
    }

    if (ui->responseSeq.load(std::memory_order_acquire) != next) {
        error = "The plugin editor did not answer in time.";
        return false;
    }
    if (ui->status.load(std::memory_order_acquire)
        != static_cast<std::uint32_t>(pluginHostIpc::ControlStatus::ok)) {
        const juce::String note = juce::String::fromUTF8(ui->error).trim();
        error = note.isNotEmpty() ? note : "The plugin editor refused the command.";
        return false;
    }
    return true;
}

void PluginUiHostClient::close() {
    if (!launched && child == nullptr) return;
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
    return launched && child != nullptr && child->isRunning();
}

void* PluginUiHostClient::editorHwnd() const {
    return cachedEditorHwnd_;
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
    if (uiSection.data() == nullptr) return 0;
    const auto* ui = static_cast<const pluginHostIpc::UiSection*>(uiSection.data());
    return static_cast<int>(ui->hostPid.load(std::memory_order_acquire));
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
    launched = false;
    child.reset();
    uiSection.close();
    uiParamSection.close();
    requestEvent.close();
    responseEvent.close();
    cachedEditorHwnd_ = nullptr;
}
