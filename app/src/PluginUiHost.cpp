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

// Reparents a top-level editor window into the app's window. The style change
// must land before SetParent, and SetWindowPos with SWP_FRAMECHANGED applies
// it; without that flag the old frame sticks around a child window.
void embedEditor(HWND editorHwnd, HWND parent, int x, int y, int w, int h) {
    auto style = ::GetWindowLongPtrW(editorHwnd, GWL_STYLE);
    style &= ~static_cast<LONG_PTR>(WS_POPUP);
    style |= WS_CHILD;
    ::SetWindowLongPtrW(editorHwnd, GWL_STYLE, style);
    ::SetParent(editorHwnd, parent);
    ::SetWindowPos(editorHwnd, nullptr, x, y, w, h,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
}

struct UiHostState {
    juce::AudioPluginInstance* plugin = nullptr;
    juce::AudioProcessorEditor* editor = nullptr;
    HWND editorHwnd = nullptr;
    pluginHostIpc::UiSection* ui = nullptr;
    pluginHostIpc::NamedEvent* responseEvent = nullptr;
    bool closeRequested = false;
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
            embedEditor(state.editorHwnd, parent, ui->x.load(std::memory_order_acquire),
                        ui->y.load(std::memory_order_acquire), w, h);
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

// Message-thread timer: services at most one command per tick. Every Win32
// window call and every plugin call stays on the message thread; no worker
// ever touches the editor.
class UiCommandTimer final : public juce::Timer {
public:
    explicit UiCommandTimer(UiHostState& state) : state_(state) {}

    void timerCallback() override {
        auto* ui = state_.ui;
        const auto request = ui->requestSeq.load(std::memory_order_acquire);
        if (request == ui->responseSeq.load(std::memory_order_acquire)) return;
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

    // Failures after this point also publish the ready flag: the app polls the
    // flag, never the stdout pipe (which blocks while it has no data).
    const auto hostFail = [&](const juce::String& reason) {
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
        embedEditor(editorHwnd, static_cast<HWND>(launch.parentHwnd), 0, 0, editor->getWidth(),
                    editor->getHeight());
        if (::GetParent(editorHwnd) != static_cast<HWND>(launch.parentHwnd)) {
            hostFail("The editor could not be embedded (err "
                     + juce::String(static_cast<int>(::GetLastError())) + ").");
            return 1;
        }
    }

    ui->hostReady.store(pluginHostIpc::kUiReadyLoaded, std::memory_order_release);
    std::cout << "HOSTREADY " << launch.pluginFile.getFullPathName().toStdString() << "\n";
    std::cout.flush();

    UiHostState state;
    state.plugin = loaded.instance.get();
    state.editor = editor.get();
    state.editorHwnd = editorHwnd;
    state.ui = ui;
    state.responseEvent = &responseEvent;
    UiCommandTimer timer(state);
    timer.startTimer(30);
    if (auto* mm = juce::MessageManager::getInstance()) mm->runDispatchLoop();
    std::cout << "UILOOP exited dispatch loop\n";
    std::cout.flush();
    timer.stopTimer();

    // Destroy the editor before the instance that owns the DSP side.
    editor->removeFromDesktop();
    editor.reset();
    return 0;
}
