#include "PluginUiHost.h"

#include "NamedEvent.h"
#include "NamedSection.h"
#include "PluginHost.h"

#include <iostream>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
#endif

// The UI host process: owns the plugin instance and its editor window, and
// nothing else. No audio device, no render path.

namespace {

void setUiError(pluginHostIpc::UiSection& ui, const juce::String& text) {
    const auto clipped = text.substring(0, 511);
    strncpy_s(ui.error, clipped.toRawUTF8(), _TRUNCATE);
}

juce::String hwndText(HWND h) {
    return juce::String(static_cast<juce::int64>(reinterpret_cast<std::uintptr_t>(h)));
}

// Detaches the editor peer from the app's window before it is destroyed.
// Tearing down a child window notifies its parent, which lives in another
// process on a thread that never pumps — staying parented would wedge this
// thread inside DestroyWindow. Detaching first makes destruction local.
void detachEditor(HWND editorHwnd) {
    if (editorHwnd != nullptr && ::GetParent(editorHwnd) != nullptr)
        ::SetParent(editorHwnd, nullptr);
}

// Reparents a top-level editor window into the app's window. The style change
// must land before SetParent, and SetWindowPos with SWP_FRAMECHANGED applies
// it; without that flag the old frame sticks around a child window. Returns
// the SetParent result and its error for the caller to report.
BOOL embedEditor(HWND editorHwnd, HWND parent, int x, int y, int w, int h,
                 DWORD& setError) {
    auto style = ::GetWindowLongPtrW(editorHwnd, GWL_STYLE);
    style &= ~static_cast<LONG_PTR>(WS_POPUP);
    style |= WS_CHILD;
    ::SetWindowLongPtrW(editorHwnd, GWL_STYLE, style);
    // SetParent returns the previous parent, which is NULL both when the
    // window was top-level and when the call fails: preset the error so the
    // two cases stay apart.
    ::SetLastError(0);
    const HWND previous = ::SetParent(editorHwnd, parent);
    setError = ::GetLastError();
    ::SetWindowPos(editorHwnd, nullptr, x, y, w, h,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    return previous != nullptr || setError == 0;
}

struct UiHostState {
    juce::AudioPluginInstance* plugin = nullptr;
    juce::AudioProcessorEditor* editor = nullptr;
    HWND editorHwnd = nullptr;
    HWND requestedParent = nullptr;
    bool steadyChecked = false;
    pluginHostIpc::UiSection* ui = nullptr;
    pluginHostIpc::UiParamSection* params = nullptr;
    pluginHostIpc::NamedEvent* responseEvent = nullptr;
    bool closeRequested = false;
};

// Forwards every editor-side parameter edit to the app. The listener may fire
// on the plugin's audio or UI thread; the ring is the single-producer handoff
// the app drains on its message thread. A message dropped because the ring is
// full still consumes a sequence number, so the app sees the gap and repairs
// it with a full state push.
//
// No echo guard here: the drain below applies app-side edits with
// setValueNotifyingHost, which fires this listener, and that echo is the
// acknowledgement the app waits for. It cannot loop: the app drain never
// pushes back into toHost (see PluginHost::timerCallback).
struct UiParamListener final : public juce::AudioProcessorParameter::Listener {
    UiParamListener(pluginHostIpc::UiParamSection* target, juce::AudioPluginInstance* instance)
        : params(target), plugin(instance) {}

    void parameterValueChanged(int parameterIndex, float newValue) override {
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
        const juce::ScopedLock lock(pushLock);
        pluginHostIpc::ParamMsg msg;
        msg.id = static_cast<std::uint32_t>(parameterIndex);
        msg.value = juce::jlimit(0.0f, 1.0f, value);
        msg.flags = flags;
        pluginHostIpc::paramRingPush(params->toApp, msg);
    }

    float currentValue(int parameterIndex) const {
        if (plugin == nullptr) return 0.0f;
        const auto& parameters = plugin->getParameters();
        if (parameterIndex < 0 || parameterIndex >= parameters.size()) return 0.0f;
        const auto* parameter = parameters[parameterIndex];
        return parameter != nullptr ? parameter->getValue() : 0.0f;
    }

    pluginHostIpc::UiParamSection* params = nullptr; // owned by the shared mapping
    juce::AudioPluginInstance* plugin = nullptr; // owned by run()
    // The ring is single-producer, but the plugin may deliver listener
    // callbacks on more than one thread: serialise pushes here. The host has
    // no audio callback, so a short section is acceptable.
    juce::CriticalSection pushLock;
};

void serviceUiCommand(UiHostState& state) {
    auto* ui = state.ui;
    const auto op = static_cast<pluginHostIpc::UiOp>(ui->op.load(std::memory_order_acquire));
    auto status = pluginHostIpc::ControlStatus::ok;

    switch (op) {
        case pluginHostIpc::UiOp::show: {
            const auto parent = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(
                ui->parentHwnd.load(std::memory_order_acquire)));
            if (parent == nullptr) {
                status = pluginHostIpc::ControlStatus::refused;
                setUiError(*ui, "show needs a parent window");
                break;
            }
            if (state.editor == nullptr || state.editorHwnd == nullptr) {
                status = pluginHostIpc::ControlStatus::failed;
                setUiError(*ui, "no editor window");
                break;
            }
            int w = ui->width.load(std::memory_order_acquire);
            int h = ui->height.load(std::memory_order_acquire);
            if (w <= 0) w = state.editor->getWidth();
            if (h <= 0) h = state.editor->getHeight();
            DWORD setError = 0;
            const BOOL setOk = embedEditor(state.editorHwnd, parent,
                                           ui->x.load(std::memory_order_acquire),
                                           ui->y.load(std::memory_order_acquire), w, h, setError);
            const HWND gotParent = ::GetAncestor(state.editorHwnd, GA_PARENT);
            if (!setOk || gotParent != parent) {
                status = pluginHostIpc::ControlStatus::failed;
                setUiError(*ui, "show could not embed: setParent="
                                    + juce::String(static_cast<int>(setOk)) + " err="
                                    + juce::String(static_cast<int>(setError))
                                    + " want=" + hwndText(parent)
                                    + " got=" + hwndText(gotParent));
                break;
            }
            break;
        }
        case pluginHostIpc::UiOp::hide: {
            if (state.editorHwnd == nullptr) {
                status = pluginHostIpc::ControlStatus::failed;
                setUiError(*ui, "no editor window");
                break;
            }
            ::ShowWindow(state.editorHwnd, SW_HIDE);
            break;
        }
        case pluginHostIpc::UiOp::setState: {
            ui->payload[sizeof(ui->payload) - 1] = '\0'; // clamp a torn writer
            const juce::String encoded = juce::String::fromUTF8(ui->payload);
            if (encoded.isEmpty()) {
                status = pluginHostIpc::ControlStatus::refused;
                setUiError(*ui, "empty state");
                break;
            }
            juce::MemoryBlock decoded;
            if (!decoded.fromBase64Encoding(encoded) || decoded.getSize() == 0) {
                status = pluginHostIpc::ControlStatus::failed;
                setUiError(*ui, "state could not be decoded");
                break;
            }
            state.plugin->setStateInformation(decoded.getData(),
                                              static_cast<int>(decoded.getSize()));
            break;
        }
        case pluginHostIpc::UiOp::getState: {
            juce::MemoryBlock saved;
            state.plugin->getStateInformation(saved);
            if (saved.getSize() == 0) {
                status = pluginHostIpc::ControlStatus::refused;
                setUiError(*ui, "the plugin exposes no state");
                break;
            }
            const auto encoded = saved.toBase64Encoding();
            const auto bytes = std::strlen(encoded.toRawUTF8());
            if (bytes + 1 > sizeof(ui->payload)) {
                status = pluginHostIpc::ControlStatus::refused;
                setUiError(*ui, "the state is larger than the UI channel");
                break;
            }
            std::memcpy(ui->payload, encoded.toRawUTF8(), bytes);
            ui->payload[bytes] = '\0';
            break;
        }
        case pluginHostIpc::UiOp::close:
            state.closeRequested = true;
            break;
        case pluginHostIpc::UiOp::ping:
        case pluginHostIpc::UiOp::none:
            break;
        default:
            status = pluginHostIpc::ControlStatus::refused;
            setUiError(*ui, "unknown UI command");
            break;
    }

    ui->status.store(static_cast<std::uint32_t>(status), std::memory_order_release);
}

// Applies every app-side edit queued in toHost to the instance. Runs on the
// message thread with every other plugin call in this process. Applying with
// setValueNotifyingHost fires the listener above, and that echo is the
// acknowledgement the app waits for (see PluginHost::timerCallback).
void drainHostParameters(UiHostState& state) {
    if (state.params == nullptr || state.plugin == nullptr) return;
    pluginHostIpc::ParamMsg msg;
    while (pluginHostIpc::paramRingPop(state.params->toHost, msg)) {
        const auto& parameters = state.plugin->getParameters();
        const auto index = static_cast<int>(msg.id);
        if (index < 0 || index >= parameters.size()) continue;
        if (auto* parameter = parameters[index]) {
            parameter->setValueNotifyingHost(juce::jlimit(0.0f, 1.0f, msg.value));
        }
    }
}

// Message-thread timer: services at most one command per tick. Every Win32
// window call and every plugin call stays on the message thread; no worker
// ever touches the editor.
class UiCommandTimer final : public juce::Timer {
public:
    explicit UiCommandTimer(UiHostState& state) : state_(state) {}

    void timerCallback() override {
        auto* ui = state_.ui;
        // The app owns the parent window. When it is gone the host has no
        // reason to live: stop the loop (run() then detaches and exits 0).
        // Never re-embed into a dead parent.
        if (state_.requestedParent != nullptr && !::IsWindow(state_.requestedParent)) {
            if (auto* mm = juce::MessageManager::getInstance()) mm->stopDispatchLoop();
            return;
        }
        // One-shot steady check on the first tick after ready: if the peer
        // recreated or unparented the window behind the startup embed, put it
        // back once and say so in ui->error for the diagnostic. Never spams:
        // steadyChecked flips on the first tick whatever the outcome.
        if (!state_.steadyChecked) {
            state_.steadyChecked = true;
            if (state_.requestedParent != nullptr && state_.editorHwnd != nullptr
                && state_.editor != nullptr) {
                if (::GetAncestor(state_.editorHwnd, GA_PARENT) != state_.requestedParent) {
                    DWORD setError = 0;
                    embedEditor(state_.editorHwnd, state_.requestedParent, 0, 0,
                                state_.editor->getWidth(), state_.editor->getHeight(), setError);
                    setUiError(*ui, "re-embedded after peer change");
                } else {
                    setUiError(*ui, "parent steady after first tick");
                }
            }
        }
        const auto request = ui->requestSeq.load(std::memory_order_acquire);
        const auto responded = ui->responseSeq.load(std::memory_order_acquire);
        // App-side edits ride the toHost ring, not the command slot: drain
        // them every tick, including ticks with no command outstanding.
        drainHostParameters(state_);
        if (request == responded) return;
        if (request - responded > 1) {
            // More than one command outstanding: the client published without
            // waiting (see UiSection::requestSeq), so one op was overwritten.
            // Refuse instead of running whatever happens to be in the slot.
            setUiError(*ui, "one command at a time");
            ui->status.store(static_cast<std::uint32_t>(pluginHostIpc::ControlStatus::refused),
                             std::memory_order_release);
            ui->responseSeq.store(request, std::memory_order_release);
            state_.responseEvent->signal();
            return;
        }
        serviceUiCommand(state_);
        ui->responseSeq.store(request, std::memory_order_release);
        state_.responseEvent->signal();
        if (state_.closeRequested) {
            std::cout << "UICLOSE stopping dispatch loop\n";
            std::cout.flush();
            if (auto* mm = juce::MessageManager::getInstance()) mm->stopDispatchLoop();
        }
    }

private:
    UiHostState& state_;
};

} // namespace

int PluginUiHost::run(const pluginHostIpc::UiLaunch& launch) {
    if (!launch.isValid()) return 1;

    const auto channel = launch.channelName;
    const auto uiName = pluginHostIpc::uiSectionNameFor(channel);
    const auto paramName = pluginHostIpc::uiParamSectionNameFor(channel);
    const auto requestName = pluginHostIpc::uiRequestEventNameFor(channel);
    const auto responseName = pluginHostIpc::uiResponseEventNameFor(channel);

    // The diagnostic (later the UI client) creates every channel; a host that
    // cannot talk to the app must say so instead of loading a plugin whose
    // editor it could never embed.
    pluginHostIpc::NamedSection uiSection;
    if (!uiSection.open(uiName.toWideCharPointer(), sizeof(pluginHostIpc::UiSection))) {
        std::cout << "HOSTERROR ui channel '" << channel.toStdString() << "' unavailable (err "
                  << uiSection.error() << ")\n";
        std::cout.flush();
        return 1;
    }
    auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());
    // Record the pid before anything can go wrong, so a fault record always
    // names the process that died.
    ui->hostPid.store(static_cast<std::uint32_t>(::GetCurrentProcessId()),
                      std::memory_order_release);

    pluginHostIpc::NamedSection paramSection;
    if (!paramSection.open(paramName.toWideCharPointer(),
                           sizeof(pluginHostIpc::UiParamSection))) {
        std::cout << "HOSTERROR ui param channel '" << channel.toStdString()
                  << "' unavailable (err " << paramSection.error() << ")\n";
        std::cout.flush();
        return 1;
    }

    pluginHostIpc::NamedEvent requestEvent;
    pluginHostIpc::NamedEvent responseEvent;
    if (!requestEvent.open(requestName.toWideCharPointer())
        || !responseEvent.open(responseName.toWideCharPointer())) {
        std::cout << "HOSTERROR ui events unavailable (err " << requestEvent.error() << "/"
                  << responseEvent.error() << ")\n";
        std::cout.flush();
        return 1;
    }

    // Failures after this point also publish the ready flag and the reason in
    // the section itself: the app polls the flag, never the stdout pipe (which
    // blocks while it has no data), and the pipe has proven lossy for a dead
    // child, so the section copy is the reliable record.
    const auto hostFail = [&](const juce::String& reason) {
        setUiError(*ui, reason);
        ui->hostReady.store(pluginHostIpc::kUiReadyFailed, std::memory_order_release);
        std::cout << "HOSTERROR " << reason.toStdString() << "\n";
        std::cout.flush();
    };

    std::cout << "HOSTSTEP opening plugin\n";
    std::cout.flush();
    juce::String scanError;
    const auto descriptions = PluginHost::scanFileInProcess(launch.pluginFile, scanError);
    if (descriptions.isEmpty()) {
        hostFail(scanError.isNotEmpty() ? scanError : juce::String("no plugin classes found"));
        return 1;
    }

    // Pick the class the app asked for. A saved id that matches no class must
    // fail: applying the saved state to the first class would load a
    // different plugin with foreign parameters.
    juce::PluginDescription chosen = descriptions.getReference(0);
    bool matched = launch.uniqueId == 0 && descriptions.size() == 1;
    if (launch.uniqueId != 0) {
        for (const auto& description : descriptions) {
            if (description.uniqueId == launch.uniqueId) {
                chosen = description;
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        hostFail("The saved plugin class is no longer installed in "
                 + launch.pluginFile.getFileName()
                 + ". The insert is left empty instead of loading a different plugin.");
        return 1;
    }

    // No format: this process never renders audio, so the instance is created
    // with a nominal rate that nothing reads back.
    auto loaded = PluginHost::instantiate(chosen, launch.pluginFile, 48000.0, 512);
    if (loaded.error.isNotEmpty() || loaded.instance == nullptr) {
        hostFail(loaded.error.isNotEmpty() ? loaded.error : juce::String("instantiate failed"));
        return 1;
    }

    // Editors may read prepared state (buffer sizes, rates) from timers or
    // paint. The DSP child prepares; this editor-only instance must too.
    loaded.instance->prepareToPlay(48000.0, 512);
    std::unique_ptr<juce::AudioProcessorEditor> editor(
        loaded.instance->createEditorAndMakeActive());
    if (editor == nullptr) {
        hostFail("The plugin exposes no editor.");
        return 1;
    }
    editor->addToDesktop(0);
    auto* peer = editor->getPeer();
    if (peer == nullptr) {
        hostFail("The editor created no window.");
        return 1;
    }
    const HWND editorHwnd = static_cast<HWND>(peer->getNativeHandle());
    if (editorHwnd == nullptr) {
        hostFail("The editor exposed no native window.");
        return 1;
    }
    ui->editorHwnd.store(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(editorHwnd)),
                         std::memory_order_release);
    ui->editorWidth.store(editor->getWidth(), std::memory_order_release);
    ui->editorHeight.store(editor->getHeight(), std::memory_order_release);

    // The launch-time parent is the embedding spike: the diagnostic passes its
    // hidden window here, so the editor is already parented when ready is
    // published. Later moves go through the show command instead.
    if (launch.parentHwnd != nullptr) {
        ui->parentHwnd.store(
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(launch.parentHwnd)),
            std::memory_order_release);
        const HWND wantParent = static_cast<HWND>(launch.parentHwnd);
        DWORD setError = 0;
        const BOOL setOk = embedEditor(editorHwnd, wantParent, 0, 0, editor->getWidth(),
                                       editor->getHeight(), setError);
        const HWND gotParent = ::GetParent(editorHwnd);
        if (gotParent != wantParent) {
            detachEditor(editorHwnd);
            hostFail("embed verify failed: setParent=" + juce::String(static_cast<int>(setOk))
                     + " err=" + juce::String(static_cast<int>(setError)) + " editor="
                     + hwndText(editorHwnd) + " want=" + hwndText(wantParent)
                     + " got=" + hwndText(gotParent));
            return 1;
        }
    }

    // The startup embed used SWP_SHOWWINDOW, so the editor can flash over the
    // app origin before the first show positions it. Hide it on every path,
    // including a null launch parent; the first show re-embeds with
    // SWP_SHOWWINDOW and reveals it.
    ::ShowWindow(editorHwnd, SW_HIDE);

    ui->hostReady.store(pluginHostIpc::kUiReadyLoaded, std::memory_order_release);
    std::cout << "HOSTREADY " << launch.pluginFile.getFullPathName().toStdString() << "\n";
    std::cout.flush();

    UiHostState state;
    state.plugin = loaded.instance.get();
    state.editor = editor.get();
    state.editorHwnd = editorHwnd;
    state.requestedParent =
        launch.parentHwnd != nullptr ? static_cast<HWND>(launch.parentHwnd) : nullptr;
    state.ui = ui;
    state.params = static_cast<pluginHostIpc::UiParamSection*>(paramSection.data());
    state.responseEvent = &responseEvent;

    // From here every knob the user turns in the embedded editor travels to
    // the app over the toApp ring (see UiParamListener).
    UiParamListener paramListener(state.params, state.plugin);
    for (auto* parameter : state.plugin->getParameters())
        if (parameter != nullptr) parameter->addListener(&paramListener);

    UiCommandTimer timer(state);
    timer.startTimer(30);
    if (auto* mm = juce::MessageManager::getInstance()) mm->runDispatchLoop();
    std::cout << "UILOOP exited dispatch loop\n";
    std::cout.flush();
    timer.stopTimer();

    // The instance dies below: a stale listener firing into this stack frame
    // would fault the host on its way out.
    for (auto* parameter : state.plugin->getParameters())
        if (parameter != nullptr) parameter->removeListener(&paramListener);

    // Every exit path after the editor exists runs through here detached:
    // see detachEditor — staying parented would wedge this thread inside
    // DestroyWindow against a foreign thread that never pumps.
    detachEditor(editorHwnd);
    editor->removeFromDesktop();
    editor.reset();
    return 0;
}
