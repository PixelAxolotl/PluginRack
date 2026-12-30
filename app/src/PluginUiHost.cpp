#include "PluginUiHost.h"

#include "NamedEvent.h"
#include "NamedSection.h"
#include "PluginHost.h"
#include "RestrictedHost.h"

#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <memory>
#include <unordered_map>
#ifndef _WIN32
#include <unistd.h>
#endif

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
 #include <dwmapi.h>
#else
 #include "UiWindowX11.h"

// The host's window logic is written against Win32 names. Off Windows these
// aliases keep its state structs and signatures unchanged, and a window handle
// carries an X11 window id (the value JUCE reports as a peer's native handle).
using HWND = void*;
using DWORD = unsigned long;
using BOOL = int;
struct RECT {
    long left;
    long top;
    long right;
    long bottom;
};

namespace {
inline unsigned long xid(HWND window) {
    return static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(window));
}
} // namespace
#endif

// The UI host process: owns the plugin instance and its editor window, and
// nothing else. No audio device, no render path.

namespace {

#if JUCE_WINDOWS
// A plugin owns its HWND and some walk it on their own (Harrison 3D Delay
// moves its window in a loop: the rack watchdog watched it alternate between
// three screen positions). The host subclasses the editor window and drops any
// move/size that does not come from the host itself. Legit resizes still get
// through: the editor's resize callback republishes the natural size, the app
// re-fits the bay, and the next show/enforce applies it with the guard held.
thread_local int hostMoveDepth = 0;
std::unordered_map<HWND, WNDPROC> gatedEditors;
pluginHostIpc::UiSection* gateUi = nullptr;
// While an enforce pin is in flight, only a move/size to this rect is ours:
// the plugin re-moves its window re-entrantly from inside our SetWindowPos
// (Harrison: the post-call rect never matches what we asked for), and the
// plain depth guard waves that through. A target-aware strip ends the loop.
HWND gateTargetHwnd = nullptr;
RECT gateTargetRect{};

struct HostMoveGuard {
    HostMoveGuard() { ++hostMoveDepth; }
    ~HostMoveGuard() { --hostMoveDepth; }
};

struct EnforceMoveGuard {
    EnforceMoveGuard(HWND h, RECT target) : prevHwnd(gateTargetHwnd), prevRect(gateTargetRect) {
        ++hostMoveDepth;
        gateTargetHwnd = h;
        gateTargetRect = target;
    }
    ~EnforceMoveGuard() {
        gateTargetHwnd = prevHwnd;
        gateTargetRect = prevRect;
        --hostMoveDepth;
    }
    HWND prevHwnd;
    RECT prevRect;
};

LRESULT CALLBACK editorMoveGate(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_WINDOWPOSCHANGING) {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        const bool foreign = hostMoveDepth == 0;
        bool offTarget = false;
        if (!foreign && h != nullptr && h == gateTargetHwnd) {
            const bool moves = (pos->flags & SWP_NOMOVE) == 0;
            const bool sizes = (pos->flags & SWP_NOSIZE) == 0;
            offTarget = (moves && (pos->x != gateTargetRect.left || pos->y != gateTargetRect.top))
                || (sizes && (pos->cx != gateTargetRect.right - gateTargetRect.left
                    || pos->cy != gateTargetRect.bottom - gateTargetRect.top));
        }
        if (foreign || offTarget) {
            pos->flags |= SWP_NOMOVE | SWP_NOSIZE;
            if (gateUi != nullptr)
                gateUi->gateStrips.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const auto it = gatedEditors.find(h);
    if (it != gatedEditors.end() && it->second != nullptr)
        return ::CallWindowProcW(it->second, h, msg, wp, lp);
    return ::DefWindowProcW(h, msg, wp, lp);
}

void gateEditorMoves(HWND h) {
    if (h == nullptr || gatedEditors.count(h) != 0) return;
    auto* prev = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(
        h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&editorMoveGate)));
    if (prev != nullptr) gatedEditors[h] = prev;
}

void ungateEditorMoves(HWND h) {
    const auto it = gatedEditors.find(h);
    if (it == gatedEditors.end()) return;
    ::SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(it->second));
    gatedEditors.erase(it);
}
#endif

void setUiError(pluginHostIpc::UiSection& ui, const juce::String& text) {
    const auto clipped = text.substring(0, 511);
#if JUCE_WINDOWS
    strncpy_s(ui.error, clipped.toRawUTF8(), _TRUNCATE);
#else
    std::memset(ui.error, 0, sizeof(ui.error));
    std::strncpy(ui.error, clipped.toRawUTF8(), sizeof(ui.error) - 1);
#endif
}

juce::String hwndText(HWND h) {
    return juce::String(static_cast<juce::int64>(reinterpret_cast<std::uintptr_t>(h)));
}

// Detaches the editor peer from the app's window before it is destroyed.
// Tearing down a child window notifies its parent, which lives in another
// process on a thread that never pumps — staying parented would wedge this
// thread inside DestroyWindow. Detaching first makes destruction local.
#if JUCE_WINDOWS
void detachEditor(HWND editorHwnd) {
#if JUCE_WINDOWS
    ungateEditorMoves(editorHwnd);
#endif
    if (editorHwnd != nullptr && ::GetParent(editorHwnd) != nullptr)
        ::SetParent(editorHwnd, nullptr);
}

// Reparents a top-level editor window into the app's window. The style change
// must land before SetParent, and SetWindowPos with SWP_FRAMECHANGED applies
// it; without that flag the old frame sticks around a child window. Returns
// the SetParent result and its error for the caller to report.
BOOL embedEditor(HWND editorHwnd, HWND parent, int x, int y, int w, int h,
                 DWORD& setError, bool showWindow = true) {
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
#if JUCE_WINDOWS
    gateEditorMoves(editorHwnd);
#endif
    // JUCE's peer believes it is a top-level window and moves itself to screen
    // coordinates from inside this call; the gate lets only our rect through.
    const EnforceMoveGuard target(editorHwnd, { x, y, x + w, y + h });
    ::SetWindowPos(editorHwnd, nullptr, x, y, w, h,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED
                       | (showWindow ? SWP_SHOWWINDOW : 0));
    return previous != nullptr || setError == 0;
}
#else
void detachEditor(HWND editorHwnd) {
    if (editorHwnd != nullptr) uix11::detach(xid(editorHwnd));
}

// Reparents the editor's top-level window into the app's window. The X server
// owns no frame style to swap, so this is a reparent, a move and an optional
// map; `setError` carries the X error code when the server refuses.
BOOL embedEditor(HWND editorHwnd, HWND parent, int x, int y, int w, int h, DWORD& setError,
                 bool showWindow = true) {
    int error = 0;
    const bool ok = uix11::embed(xid(editorHwnd), xid(parent), x, y, w, h, showWindow, error);
    setError = static_cast<DWORD>(error);
    return ok ? 1 : 0;
}

#endif

struct UiHostState;
class UiAudioWorker;

struct UiHostState {
    juce::AudioPluginInstance* plugin = nullptr;
    juce::AudioProcessorEditor* editor = nullptr;
    // Serialises the editor instance's audio/state calls: the render worker's
    // processBlock against the message thread's setState/getState commands.
    juce::CriticalSection renderLock;
    // The render worker drives the editor-only instance from the audio the app
    // publishes. It starts with the host and only stops at teardown; hide/show
    // changes what the app feeds, not whether this thread exists.
    std::unique_ptr<UiAudioWorker> audioWorker;
    // Renders the published ring through the editor-only instance with the
    // same in-process path the --test-plugin probe uses (bus composite,
    // prepare sequence), instead of calling the instance directly.
    std::unique_ptr<PluginHost> audioHost;
    HWND editorHwnd = nullptr;
    HWND requestedParent = nullptr;
    bool steadyChecked = false;
    // The editor's size at scale 1.0, captured before any host scaling: once a
    // scale is applied the component reports its scaled size, so the natural
    // size the fit is measured from has to be kept separately.
    int naturalEditorWidth = 0;
    int naturalEditorHeight = 0;
    // The last content scale handed to the editor (0 = never applied): repeated
    // shows at the same fit would otherwise re-scale on every bay move. This is
    // the scale we asked for, and a VST3 view adopts the size it is given, so
    // it is also what the plugin's reported size is measured against.
    float appliedEditorScale = 0.0f;
    // Set while this host sizes the editor (content scale + embed). Every
    // resize that lands in that window is the host's own, so the size watcher
    // must not report it as the plugin choosing a new UI size.
    bool applyingEditorLayout = false;
    // The client rect the editor is meant to occupy inside its parent, in the
    // parent's physical pixels: what the last show asked for. Re-applied every
    // tick, because a plugin can resize or move its own window after the show
    // and nothing else would put it back inside the bay.
    HWND embedParent = nullptr;
    RECT embedRect{};
    bool editorShown = false;
    pluginHostIpc::UiSection* ui = nullptr;
    pluginHostIpc::UiParamSection* params = nullptr;
    pluginHostIpc::NamedEvent* responseEvent = nullptr;
    bool closeRequested = false;
    // After a reveal the plugin may activate one of its own top-level windows
    // (Ozone, Ripeness), which steals the app's foreground while the first
    // frame paints. For a short window after each reveal the host hands
    // activation back to the app window.
    juce::int64 keepForegroundUntilMs = 0;
    // A show that arrives while the editor is not yet embedded is revealed on
    // the next tick, after the ack. The first SetWindowPos(SWP_SHOWWINDOW) on a
    // cross-process child waits on the app thread, which is blocked waiting for
    // this very command; answering first breaks that cycle.
    bool pendingReveal = false;
    // Likewise for the first drawing of a prepared editor (see stageEditor).
    bool pendingStage = false;
    bool staged = false;
    HWND stage = nullptr;
    int stageW = 0; // the bay's size: the plugin may still grow into it
    int stageH = 0;
    std::uint64_t pendingSeq = 0; // the request that asked for either
    HWND pendingParent = nullptr;
    int pendingX = 0;
    int pendingY = 0;
    int pendingW = 0;
    int pendingH = 0;
};

// What the editor actually shows: a content-scaled editor reports its scaled
// size, a transform-scaled (software-drawn) one scales through its transform.
// Same measure as RackView::dockedEditorVisualBounds on the in-process side.
void visualEditorSize(const UiHostState& state, int& width, int& height) {
    width = 0;
    height = 0;
    if (state.editor == nullptr) return;
    const auto& transform = state.editor->getTransform();
    width = juce::roundToInt(static_cast<float>(state.editor->getWidth()) * transform.mat00);
    height = juce::roundToInt(static_cast<float>(state.editor->getHeight()) * transform.mat11);
}

// Republishes the editor's size at scale 1.0 after the plugin changed its own
// UI. The app re-fits the bay from this value, so a wall of published sizes is
// useless noise: only a real change is stored.
//
// The comparison is against the size the host itself expects (natural * the
// scale it asked for), never against a freshly measured "is it bigger now"
// test: a VST3 view adopts the size the host gives it, so any rule that reads
// the current size back as if the plugin chose it drifts a step per round
// trip. That is what made a docked editor creep out of the bay.
void publishNaturalEditorSize(UiHostState& state) {
    // Our own scale change or embed re-sizes the plugin synchronously; that is
    // not the plugin choosing a size (the in-process dock applies the same
    // rule through layingOutDockedEditor / applyingDockedEditorScale).
    if (state.applyingEditorLayout || state.ui == nullptr) return;
    if (state.editor == nullptr) return;
    int visualW = 0;
    int visualH = 0;
    visualEditorSize(state, visualW, visualH);
    if (visualW <= 0 || visualH <= 0) return;
    const float scale = state.appliedEditorScale > 0.0f ? state.appliedEditorScale : 1.0f;
    // The size this host expects to see if the plugin has not changed its own
    // UI: its natural size at the scale the host applied.
    const int expectedW = juce::roundToInt(static_cast<float>(state.naturalEditorWidth) * scale);
    const int expectedH = juce::roundToInt(static_cast<float>(state.naturalEditorHeight) * scale);
    // A plugin that honours the content scale sits exactly here: nothing new.
    if (std::abs(visualW - expectedW) <= juce::jmax(2, expectedW / 50)
        && std::abs(visualH - expectedH) <= juce::jmax(2, expectedH / 50))
        return;
    // A plugin that ignores content scaling never leaves its natural size, so
    // this is not a new size either: drop the remembered scale, exactly like
    // RackView::applyDockedEditorFit does when setScaleFactor() changes
    // nothing. Without this, a non-scaling editor would have the bay's fit
    // divided out of a size that never included it and would walk out of the
    // bay one round trip at a time.
    if (scale > 0.0f
        && std::abs(visualW - state.naturalEditorWidth) <= juce::jmax(2, state.naturalEditorWidth / 50)
        && std::abs(visualH - state.naturalEditorHeight) <= juce::jmax(2, state.naturalEditorHeight / 50)) {
        state.appliedEditorScale = 1.0f;
        return;
    }
    const int width = juce::jmax(1, juce::roundToInt(static_cast<float>(visualW) / scale));
    const int height = juce::jmax(1, juce::roundToInt(static_cast<float>(visualH) / scale));
    if (std::abs(width - state.naturalEditorWidth) <= 1
        && std::abs(height - state.naturalEditorHeight) <= 1)
        return;
    state.naturalEditorWidth = width;
    state.naturalEditorHeight = height;
    state.ui->editorWidth.store(width, std::memory_order_release);
    state.ui->editorHeight.store(height, std::memory_order_release);
}

// Puts the embedded editor back on the rect the last show asked for. A plugin
// may resize or move its own window at any time (it owns the HWND once
// embedded), and nothing else would pull it back inside the bay: the app only
// re-sends show when its own bay moves. Cheap enough for every timer tick -
// one GetWindowRect against a cached RECT, and a SetWindowPos only on drift.
#if JUCE_WINDOWS
void enforceEmbeddedBounds(UiHostState& state) {
    if (!state.editorShown || state.editorHwnd == nullptr || state.embedParent == nullptr)
        return;
    if (::GetParent(state.editorHwnd) != state.embedParent) return;
#if JUCE_WINDOWS
    // A plugin (or its framework peer) can re-subclass its window after the
    // embed, silently dropping the move gate. Reassert while someone else's
    // proc is on top; the counter tells the app it happened.
    if (::GetWindowLongPtrW(state.editorHwnd, GWLP_WNDPROC)
        != reinterpret_cast<LONG_PTR>(&editorMoveGate)) {
        auto* prev = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(
            state.editorHwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&editorMoveGate)));
        if (prev != nullptr && prev != &editorMoveGate)
            gatedEditors[state.editorHwnd] = prev;
        if (state.ui != nullptr)
            state.ui->gateRegates.fetch_add(1, std::memory_order_relaxed);
    }
#endif
    RECT current{};
    if (::GetWindowRect(state.editorHwnd, &current) == FALSE) return;
    ::MapWindowPoints(HWND_DESKTOP, state.embedParent,
                      reinterpret_cast<LPPOINT>(&current), 2);
    if (current.left == state.embedRect.left && current.top == state.embedRect.top
        && current.right == state.embedRect.right && current.bottom == state.embedRect.bottom)
        return;
#if JUCE_WINDOWS
    const EnforceMoveGuard moveGuard(state.editorHwnd, state.embedRect);
#endif
    ::SetWindowPos(state.editorHwnd, nullptr, state.embedRect.left, state.embedRect.top,
                   state.embedRect.right - state.embedRect.left,
                   state.embedRect.bottom - state.embedRect.top,
                   SWP_NOZORDER | SWP_NOACTIVATE);
#if JUCE_WINDOWS
    // A SetWindowPos on a JUCE-peer window runs the peer proc synchronously,
    // and the plugin can move its window re-entrantly from inside that call
    // (the guard is held, so the gate lets it through). Catch it red-handed:
    // after our own call returns the rect must be what we asked for.
    {
        RECT after{};
        if (::GetWindowRect(state.editorHwnd, &after) != FALSE) {
            ::MapWindowPoints(HWND_DESKTOP, state.embedParent,
                              reinterpret_cast<LPPOINT>(&after), 2);
            if (after.left != state.embedRect.left || after.top != state.embedRect.top
                || after.right != state.embedRect.right
                || after.bottom != state.embedRect.bottom) {
                if (state.ui != nullptr)
                    state.ui->gateReentrant.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
#endif
}
#else
void enforceEmbeddedBounds(UiHostState& state) {
    if (!state.editorShown || state.editorHwnd == nullptr || state.embedParent == nullptr)
        return;
    const auto window = xid(state.editorHwnd);
    if (uix11::parentOf(window) != xid(state.embedParent)) return;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    if (!uix11::rectInParent(window, left, top, right, bottom)) return;
    if (left == state.embedRect.left && top == state.embedRect.top
        && right == state.embedRect.right && bottom == state.embedRect.bottom)
        return;
    uix11::moveResize(window, static_cast<int>(state.embedRect.left),
                      static_cast<int>(state.embedRect.top),
                      static_cast<int>(state.embedRect.right - state.embedRect.left),
                      static_cast<int>(state.embedRect.bottom - state.embedRect.top));
}
#endif

// Mirrors RackView's component listener on the in-process editor: a plugin is
// free to pick a new UI size once it is on screen, and the app has to be told
// or the bay keeps fitting the stale baseline and the editor grows out of it.
class EditorSizeWatcher final : private juce::ComponentListener {
public:
    explicit EditorSizeWatcher(UiHostState& target) : state(target) {}

    void attach(juce::AudioProcessorEditor* editor) {
        if (editor != nullptr) editor->addComponentListener(this);
    }
    void detach(juce::AudioProcessorEditor* editor) {
        if (editor != nullptr) editor->removeComponentListener(this);
    }

private:
    void componentMovedOrResized(juce::Component&, bool, bool wasResized) override {
        if (wasResized) publishNaturalEditorSize(state);
    }

    UiHostState& state;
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
        const auto& parameters = plugin->getParameters();
        if (parameterIndex < 0 || parameterIndex >= parameters.size()) return {};
        const auto* parameter = parameters[parameterIndex];
        if (parameter == nullptr) return {};
        return parameter->getText(value, pluginHostIpc::kParamTextBytes - 1);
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

// Drains the app-published stereo ring and renders it through the editor-only
// instance so meters and visualisers move. Owned by UiHostState and started at
// host startup; whether audio is published at all is the app's decision, so a
// hidden warm host can be kept live or left silent without tearing the worker
// down. Every plugin call takes state.renderLock, which the message thread also
// holds for setState/getState. The block buffer is preallocated at the largest
// ring read, so the steady loop allocates nothing. No MIDI, no key bus, first
// two channels only.
class UiAudioWorker final : public juce::Thread {
public:
    explicit UiAudioWorker(UiHostState& state) : juce::Thread("UiAudioWorker"), state_(state) {}

    void run() override {
        const juce::ScopedNoDenormals noDenormals;
        std::array<float, pluginHostIpc::kMaxBlockFrames * 2> interleaved{};
        // Matches the format run() adopted the host with; PluginHost owns
        // preparation, this only forwards a genuine format change.
        double preparedRate = 48000.0;
        int preparedBlockSize = 480;
        while (!threadShouldExit()) {
            double rate = 0.0;
            int blockSize = 0;
            const int frames = pluginHostIpc::uiAudioRead(
                state_.ui->audio, interleaved.data(), pluginHostIpc::kMaxBlockFrames, rate,
                blockSize);
            if (frames <= 0) {
                // Idle hosts outnumber docked ones (up to 8 warm); 10 ms keeps
                // the empty-ring poll cheap without delaying the first block.
                wait(10);
                continue;
            }
            if (rate <= 0.0 || blockSize <= 0) continue;
            const juce::ScopedLock lock(state_.renderLock);
            if (state_.audioHost == nullptr) continue;
            if (rate != preparedRate || blockSize > preparedBlockSize) {
                state_.audioHost->prepareToPlay(rate, blockSize);
                preparedRate = rate;
                preparedBlockSize = blockSize;
            }
            // The ring may hand back several app blocks at once. PluginHost
            // drops a block larger than the prepared size, so split by the
            // published block size and count only chunks it actually renders.
            const int chunkFrames = juce::jlimit(1, block_.getNumSamples(), blockSize);
            for (int offset = 0; offset < frames; offset += chunkFrames) {
                const int useFrames = juce::jmin(chunkFrames, frames - offset);
                for (int channel = 0; channel < 2; ++channel) {
                    float* dst = block_.getWritePointer(channel);
                    for (int i = 0; i < useFrames; ++i)
                        dst[i] = interleaved[static_cast<std::size_t>(offset + i) * 2
                                             + static_cast<std::size_t>(channel)];
                }
                juce::AudioBuffer<float> view(block_.getArrayOfWritePointers(), 2, 0, useFrames);
                state_.audioHost->processBlock(view);
                state_.ui->audioBlocksProcessed.fetch_add(1, std::memory_order_release);
            }
        }
    }

private:
    UiHostState& state_;
    juce::AudioBuffer<float> block_{2, pluginHostIpc::kMaxBlockFrames};
};

void stopAudioWorker(UiHostState& state) {
    if (state.audioWorker == nullptr) return;
    state.audioWorker->signalThreadShouldExit();
    state.audioWorker->stopThread(5000);
    if (state.audioWorker->isThreadRunning()) {
        // A plugin that will not leave processBlock cannot be safely torn
        // down: its instance is shared with this worker. Contain it by
        // terminating this helper process; the app sees the host die.
#if JUCE_WINDOWS
        ::TerminateProcess(::GetCurrentProcess(), 1);
#else
        ::_exit(1);
#endif
        return;
    }
    state.audioWorker.reset();
}

constexpr int kParkedAt = -32000;

// Shows the editor for the first time in an invisible window of this process.
// Some plugins build their whole UI at that moment (Ozone: 3 to 6 s), and until
// then the bay would hold an empty hole. It also gives the app something to take
// a preview of. The window is cloaked, like those of another virtual desktop,
// and not just moved away: JUCE plugins repaint on the vblank of the monitor
// they are on, so off every monitor they keep their first, unscaled drawing.
void stageEditor(UiHostState& state, int w, int h) {
    if (state.staged) return;
    state.staged = true;
#if JUCE_WINDOWS
    const int stageW = juce::jmax(w, state.stageW);
    const int stageH = juce::jmax(h, state.stageH);
    state.stage = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"",
                                    WS_POPUP | WS_CLIPCHILDREN, kParkedAt, kParkedAt, stageW,
                                    stageH, nullptr, nullptr, nullptr, nullptr);
    if (state.stage == nullptr) return;
    const BOOL cloak = TRUE;
    MONITORINFO monitor{ sizeof(MONITORINFO) };
    // Uncloaked it would be seen: then it stays off screen.
    if (SUCCEEDED(::DwmSetWindowAttribute(state.stage, DWMWA_CLOAK, &cloak, sizeof(cloak)))
        && ::GetMonitorInfoW(::MonitorFromWindow(state.requestedParent, MONITOR_DEFAULTTOPRIMARY),
                             &monitor) != FALSE)
        ::SetWindowPos(state.stage, HWND_BOTTOM, monitor.rcWork.left, monitor.rcWork.top, 0, 0,
                       SWP_NOACTIVATE | SWP_NOSIZE);
    ::ShowWindow(state.stage, SW_SHOWNOACTIVATE);
    const juce::ScopedValueSetter<bool> guard(state.applyingEditorLayout, true);
    DWORD setError = 0;
    embedEditor(state.editorHwnd, state.stage, 0, 0, w, h, setError, true);
    state.editor->setVisible(true);
#else
    juce::ignoreUnused(w, h);
#endif
}

// The stage is needed once. Off every monitor nothing in it draws any more.
void retireStage(UiHostState& state) {
#if JUCE_WINDOWS
    if (state.stage != nullptr)
        ::SetWindowPos(state.stage, nullptr, kParkedAt, kParkedAt, 0, 0,
                       SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE);
#else
    juce::ignoreUnused(state);
#endif
}

// Takes the editor window off screen without destroying anything.
void parkEditor(UiHostState& state) {
    state.pendingReveal = false;
    state.pendingStage = false;
    // The clamp must not fight the hide: it is only re-applied by the next show.
    state.editorShown = false;
    // Hide by moving offscreen, never ShowWindow(SW_HIDE): some editor windows
    // fault on WM_SHOWWINDOW once they have rendered (Waveform: 0xC0000005 in
    // its D3D teardown on hide).
#if JUCE_WINDOWS
    // Its size stays: a plugin that resizes its window here reports a new
    // natural size, and the next show fits the editor to the wrong one.
    const EnforceMoveGuard target(state.editorHwnd,
                                  { kParkedAt, kParkedAt, kParkedAt, kParkedAt });
    ::SetWindowPos(state.editorHwnd, nullptr, kParkedAt, kParkedAt, 0, 0,
                   SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE);
    retireStage(state);
#else
    // No off-screen parking trick needed: an unmapped X window is simply not
    // shown, and the next show maps it again.
    uix11::unmap(xid(state.editorHwnd));
#endif
}

void serviceUiCommand(UiHostState& state) {
    auto* ui = state.ui;
    const auto op = static_cast<pluginHostIpc::UiOp>(ui->op.load(std::memory_order_acquire));
    auto status = pluginHostIpc::ControlStatus::ok;

    switch (op) {
        case pluginHostIpc::UiOp::show:
        case pluginHostIpc::UiOp::prepare: {
            const bool reveal = op == pluginHostIpc::UiOp::show;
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
            // Preparing is for a hidden editor: one on screen already has its size.
            if (!reveal && state.editorShown) {
                ui->placedSeq.store(ui->requestSeq.load(std::memory_order_acquire),
                                    std::memory_order_release);
                break;
            }
            int w = ui->width.load(std::memory_order_acquire);
            int h = ui->height.load(std::memory_order_acquire);
            if (w <= 0) w = state.editor->getWidth();
            if (h <= 0) h = state.editor->getHeight();
            const int reqX = ui->x.load(std::memory_order_acquire);
            const int reqY = ui->y.load(std::memory_order_acquire);
            int embedX = reqX;
            int embedY = reqY;
            int embedW = w;
            int embedH = h;
            // Everything from here to the embed is this host sizing the editor.
            // The size watcher must not read those resizes back as the plugin
            // choosing a new UI size (see publishNaturalEditorSize).
            const juce::ScopedValueSetter<bool> layoutGuard(state.applyingEditorLayout, true);
            // Resizing the window alone does not scale a plugin's content:
            // JUCE-based editors only re-render at a new size when the host
            // sets the content scale factor, which is exactly what the
            // in-process rack dock does (RackView::applyDockedEditorFit).
            // Apply the same fit here, inside the process that owns the
            // editor, then centre whatever size the editor actually came
            // back at: a fixed-size plugin ignores the scale and keeps its
            // natural size, so the centring is measured from the real
            // visual size, not the requested one.
            if (state.naturalEditorWidth > 0 && state.naturalEditorHeight > 0 && w > 0 && h > 0) {
                const auto* peer = state.editor->getPeer();
                const float uiScale = peer != nullptr
                    ? static_cast<float>(peer->getPlatformScaleFactor()) : 1.0f;
                if (uiScale > 0.0f) {
                    const float fit = juce::jmin(
                        static_cast<float>(w) / (static_cast<float>(state.naturalEditorWidth) * uiScale),
                        static_cast<float>(h) / (static_cast<float>(state.naturalEditorHeight) * uiScale));
                    const bool applyNow = fit > 0.0f
                        && std::abs(fit - state.appliedEditorScale) >= 0.01f;
                    if (applyNow) {
                        // The plugin re-sizes itself inside this call, and that
                        // resize must not be republished as its own new size
                        // (applyingEditorLayout covers the whole show).
                        state.editor->setScaleFactor(fit);
                        // Remember the scale that was asked for, not whether the
                        // size changed: a VST3 view applies the scale through an
                        // asynchronous onSize, and calling that "no rescale"
                        // would divide the next reported size by the wrong
                        // factor and drift the baseline out of the bay.
                        state.appliedEditorScale = fit;
                    }
                    int visualW = 0;
                    int visualH = 0;
                    visualEditorSize(state, visualW, visualH);
                    const int actualW = juce::roundToInt(static_cast<float>(visualW) * uiScale);
                    const int actualH = juce::roundToInt(static_cast<float>(visualH) * uiScale);
                    if (actualW > 0 && actualH > 0) {
                        // Never embed wider than the rect the bay asked for: a
                        // plugin that refuses to scale would otherwise spill
                        // over the neighbouring columns. The in-process dock
                        // clamps the same way (min(visual, bay), centred).
                        embedW = juce::jmin(actualW, w);
                        embedH = juce::jmin(actualH, h);
                        embedX = reqX + juce::jmax(0, (w - embedW) / 2);
                        embedY = reqY + juce::jmax(0, (h - embedH) / 2);
                    }
                }
            }
            state.pendingSeq = ui->requestSeq.load(std::memory_order_acquire);
            state.pendingW = embedW;
            state.pendingH = embedH;
            state.stageW = w;
            state.stageH = h;
            if (reveal) {
                // Defer the embed+show to the next tick. The first
                // SetWindowPos(SWP_SHOWWINDOW) on a child whose parent lives in
                // the app process waits on the app thread, and the app thread is
                // blocked waiting for this very response: answer first, reveal
                // after the tick.
                state.pendingReveal = true;
                state.pendingStage = false;
                state.pendingParent = parent;
                state.pendingX = embedX;
                state.pendingY = embedY;
            } else {
                // Prepare settles the plugin's size now and draws it off screen
                // after the answer: that part can take seconds.
                state.pendingStage = true;
#if JUCE_WINDOWS
                const HostMoveGuard moveGuard;
                ::SetWindowPos(state.editorHwnd, nullptr, 0, 0, embedW, embedH,
                               SWP_NOZORDER | SWP_NOACTIVATE);
#else
                uix11::moveResize(xid(state.editorHwnd), 0, 0, embedW, embedH);
#endif
            }
            // The rect the editor belongs on. A plugin that resizes or moves its
            // own window afterwards is put back here every timer tick
            // (enforceEmbeddedBounds), which is what keeps a docked UI inside
            // the bay no matter what the plugin does to its window.
            state.requestedParent = parent;
            state.embedParent = parent;
            state.embedRect = { embedX, embedY, embedX + embedW, embedY + embedH };
            // A prepared editor is still off screen: nothing may pin it there yet.
            if (reveal) state.editorShown = true;
            break;
        }
        case pluginHostIpc::UiOp::hide: {
            if (state.editorHwnd == nullptr) {
                status = pluginHostIpc::ControlStatus::failed;
                setUiError(*ui, "no editor window");
                break;
            }
            // The renderer keeps running while hidden: live metering for warm
            // editors is the point of this branch.
            parkEditor(state);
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
            {
                const juce::ScopedLock lock(state.renderLock);
                state.plugin->setStateInformation(decoded.getData(),
                                                  static_cast<int>(decoded.getSize()));
            }
            break;
        }
        case pluginHostIpc::UiOp::getState: {
            juce::MemoryBlock saved;
            {
                const juce::ScopedLock lock(state.renderLock);
                state.plugin->getStateInformation(saved);
            }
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
            // Off screen first: unloading a plugin can take seconds, and the
            // app has moved on to whatever comes next in the bay.
            if (state.editorHwnd != nullptr) parkEditor(state);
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

// The app is the active window the user clicked in; a plugin that activates
// its own top-level window after the reveal must not keep the foreground.
// Runs only for a short window after a reveal, so a real plugin dialog opened
// later is left alone.
#if JUCE_WINDOWS
void restoreAppForeground(UiHostState& state) {
    if (state.keepForegroundUntilMs == 0 || state.embedParent == nullptr) return;
    const auto now = juce::Time::getMillisecondCounter();
    if (now > state.keepForegroundUntilMs) {
        state.keepForegroundUntilMs = 0;
        return;
    }
    const HWND foreground = ::GetForegroundWindow();
    if (foreground == nullptr || foreground == state.embedParent) return;
    if (::IsChild(state.embedParent, foreground)) return;
    DWORD foregroundPid = 0;
    ::GetWindowThreadProcessId(foreground, &foregroundPid);
    if (foregroundPid != ::GetCurrentProcessId()) return;
    ::SetForegroundWindow(state.embedParent);
}
#else
// Focus handling is the window manager's job under X11: nothing to hand back.
void restoreAppForeground(UiHostState&) {}
#endif

constexpr int kUiTickMs = 30;
// How soon after its answer a show puts the editor on screen.
constexpr int kUiRevealMs = 5;

// Services the app's commands, one at a time. Every Win32 window call and every
// plugin call stays on the message thread; no worker ever touches the editor.
// The request event wakes it, so a command costs its own work and not a wait
// for the next tick; the tick does the periodic upkeep.
class UiCommandTimer final : public juce::Timer, private juce::AsyncUpdater {
public:
    explicit UiCommandTimer(UiHostState& state) : state_(state) {}
    ~UiCommandTimer() override { cancelPendingUpdate(); }

    // Any thread.
    void commandArrived() { triggerAsyncUpdate(); }

    void timerCallback() override {
        if (getTimerInterval() != kUiTickMs) startTimer(kUiTickMs);
        auto* ui = state_.ui;
        // The app owns the parent window. When it is gone the host has no
        // reason to live: stop the loop (run() then detaches and exits 0).
        // Never re-embed into a dead parent.
#if JUCE_WINDOWS
        const bool parentGone =
            state_.requestedParent != nullptr && !::IsWindow(state_.requestedParent);
#else
        const bool parentGone = state_.requestedParent != nullptr
                                && !uix11::windowExists(xid(state_.requestedParent));
#endif
        if (parentGone) {
            if (auto* mm = juce::MessageManager::getInstance()) mm->stopDispatchLoop();
            return;
        }
        // Never while a command is outstanding: the reveal waits on the app's
        // thread, and that thread may be waiting for the command.
        if (state_.pendingStage && !commandOutstanding()) {
            state_.pendingStage = false;
            stageEditor(state_, state_.pendingW, state_.pendingH);
            ui->placedSeq.store(state_.pendingSeq, std::memory_order_release);
        }
        if (state_.pendingReveal && !commandOutstanding()) {
            state_.pendingReveal = false;
            // Drawn before it appears, however it got here.
            stageEditor(state_, state_.pendingW, state_.pendingH);
            const juce::ScopedValueSetter<bool> guard(state_.applyingEditorLayout, true);
            DWORD setError = 0;
            const BOOL ok = embedEditor(state_.editorHwnd, state_.pendingParent,
                                        state_.pendingX, state_.pendingY,
                                        state_.pendingW, state_.pendingH, setError, true);
            retireStage(state_);
            if (ok && state_.editor != nullptr) {
                state_.editor->setVisible(true);
                state_.keepForegroundUntilMs = juce::Time::getMillisecondCounter() + 3000;
                if (state_.audioWorker == nullptr) {
                    state_.audioWorker = std::make_unique<UiAudioWorker>(state_);
                    state_.audioWorker->startThread();
                }
            } else {
                setUiError(*ui, "deferred show could not embed");
            }
            ui->placedSeq.store(state_.pendingSeq, std::memory_order_release);
        }
        restoreAppForeground(state_);
        // Keep the editor on the rect the bay gave it. A plugin can resize or
        // move its own window between shows, and only this loop notices; the
        // in-process rack does the same on its own timer.
        enforceEmbeddedBounds(state_);
        // Check after the first successful show, never while the editor is
        // still a hidden top-level window waiting for its bay rect.
        if (!state_.steadyChecked && state_.editorShown) {
            state_.steadyChecked = true;
            if (state_.embedParent != nullptr && state_.editorHwnd != nullptr
                && state_.editor != nullptr
#if JUCE_WINDOWS
                && ::GetAncestor(state_.editorHwnd, GA_PARENT) != state_.embedParent) {
#else
                && uix11::parentOf(xid(state_.editorHwnd)) != xid(state_.embedParent)) {
#endif
                DWORD setError = 0;
                embedEditor(state_.editorHwnd, state_.embedParent, state_.embedRect.left,
                            state_.embedRect.top,
                            state_.embedRect.right - state_.embedRect.left,
                            state_.embedRect.bottom - state_.embedRect.top, setError);
                setUiError(*ui, "re-embedded after peer change");
            }
        }
        // App-side edits ride the toHost ring, not the command slot: drain
        // them every tick, including ticks with no command outstanding.
        drainHostParameters(state_);
        serviceCommand();
    }

private:
    bool commandOutstanding() const {
        return state_.ui->requestSeq.load(std::memory_order_acquire)
            != state_.ui->responseSeq.load(std::memory_order_acquire);
    }

    void handleAsyncUpdate() override {
        // Edits first, as on a tick: they were made before this command.
        drainHostParameters(state_);
        serviceCommand();
    }

    void serviceCommand() {
        // A plugin may run its own message loop inside a command (a dialog in
        // its state restore). Ticks land here again then, and must not run the
        // same command a second time.
        if (servicing_) return;
        const juce::ScopedValueSetter<bool> guard(servicing_, true);
        auto* ui = state_.ui;
        const auto request = ui->requestSeq.load(std::memory_order_acquire);
        const auto responded = ui->responseSeq.load(std::memory_order_acquire);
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
        if (state_.pendingReveal || state_.pendingStage) startTimer(kUiRevealMs);
        if (state_.closeRequested) {
            std::cout << "UICLOSE stopping dispatch loop\n";
            std::cout.flush();
            if (auto* mm = juce::MessageManager::getInstance()) mm->stopDispatchLoop();
        }
    }

    UiHostState& state_;
    bool servicing_ = false;
};

// Waits on the app's request event and hands each signal to the message thread.
class UiCommandWaker final : private juce::Thread {
public:
    UiCommandWaker(const pluginHostIpc::NamedEvent& request, UiCommandTimer& commands)
        : juce::Thread("UiCommandWaker"), request_(request), commands_(commands) {
        startThread();
    }
    ~UiCommandWaker() override { stopThread(2000); }

private:
    void run() override {
        while (!threadShouldExit())
            if (request_.wait(100)) commands_.commandArrived();
    }

    const pluginHostIpc::NamedEvent& request_;
    UiCommandTimer& commands_;
};

} // namespace

int PluginUiHost::run(const pluginHostIpc::UiLaunch& launch) {
    if (!launch.isValid()) return 1;
    // The upkeep timer below only notices a dead app once the editor has been
    // given a parent window, so never while it loads.
    RestrictedHost::terminateWhenParentExits();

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
#if JUCE_WINDOWS
    ui->hostPid.store(static_cast<std::uint32_t>(::GetCurrentProcessId()),
                      std::memory_order_release);
#else
    ui->hostPid.store(static_cast<std::uint32_t>(::getpid()), std::memory_order_release);
#endif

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

    // The editor-only instance renders through a PluginHost, exactly like the
    // --test-plugin probe (prepare, adopt, in-process processBlock with the
    // bus composite), so its processBlock sees the configuration it was
    // written for.
    auto audioHost = std::make_unique<PluginHost>();
    audioHost->prepareToPlay(48000.0, 480);
    audioHost->adopt(loaded);
    if (audioHost->getInstance() == nullptr) {
        hostFail("The plugin instance could not be adopted.");
        return 1;
    }
    std::unique_ptr<juce::AudioProcessorEditor> editor(
        audioHost->getInstance()->createEditorAndMakeActive());
    if (editor == nullptr) {
        hostFail("The plugin exposes no editor.");
        return 1;
    }
    // JUCE addToDesktop calls peer->setVisible(isVisible()) (juce_Component.cpp:707).
    editor->setVisible(false);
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
    // A plugin may call SetForegroundWindow from its own show/paint path; this
    // window must never take activation from the app it is docked into.
    // WS_EX_NOACTIVATE makes that call a no-op.
#if JUCE_WINDOWS
    const auto editorExStyle = ::GetWindowLongPtrW(editorHwnd, GWL_EXSTYLE);
    ::SetWindowLongPtrW(editorHwnd, GWL_EXSTYLE,
                        editorExStyle | static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
#endif
    ui->editorHwnd.store(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(editorHwnd)),
                         std::memory_order_release);
    ui->editorWidth.store(editor->getWidth(), std::memory_order_release);
    ui->editorHeight.store(editor->getHeight(), std::memory_order_release);

    if (launch.parentHwnd != nullptr) {
        const HWND wantParent = static_cast<HWND>(launch.parentHwnd);
        DWORD setError = 0;
        const BOOL setOk = embedEditor(editorHwnd, wantParent, 0, 0, editor->getWidth(),
                                       editor->getHeight(), setError, false);
#if JUCE_WINDOWS
        const HWND gotParent = ::GetParent(editorHwnd);
#else
        const HWND gotParent =
            reinterpret_cast<HWND>(static_cast<std::uintptr_t>(uix11::parentOf(xid(editorHwnd))));
#endif
        if (gotParent != wantParent) {
            detachEditor(editorHwnd);
            hostFail("embed verify failed: setParent=" + juce::String(static_cast<int>(setOk))
                     + " err=" + juce::String(static_cast<int>(setError)) + " editor="
                     + hwndText(editorHwnd) + " want=" + hwndText(wantParent)
                     + " got=" + hwndText(gotParent));
            return 1;
        }
        ui->parentHwnd.store(
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(wantParent)),
            std::memory_order_release);
    }
    // Keep the startup embed hidden until the first show supplies the bay rect.
#if JUCE_WINDOWS
    ::ShowWindow(editorHwnd, SW_HIDE);
#else
    uix11::unmap(xid(editorHwnd));
#endif

    ui->hostReady.store(pluginHostIpc::kUiReadyLoaded, std::memory_order_release);
    std::cout << "HOSTREADY " << launch.pluginFile.getFullPathName().toStdString() << "\n";
    std::cout.flush();

    UiHostState state;
    state.audioHost = std::move(audioHost);
    state.plugin = state.audioHost->getInstance();
    state.editor = editor.get();
    state.editorHwnd = editorHwnd;
    state.naturalEditorWidth = editor->getWidth();
    state.naturalEditorHeight = editor->getHeight();
    state.requestedParent =
        launch.parentHwnd != nullptr ? static_cast<HWND>(launch.parentHwnd) : nullptr;
    state.ui = ui;
#if JUCE_WINDOWS
    gateUi = ui;
#endif
    state.params = static_cast<pluginHostIpc::UiParamSection*>(paramSection.data());
    state.responseEvent = &responseEvent;

    // The render worker lives for the whole host, not just while the editor is
    // visible: a hidden editor still processes the published input so its
    // meters, scopes and gain reduction read live. Costs one processBlock per
    // block per warm plugin (see the A/B CPU measurement).
    state.audioWorker = std::make_unique<UiAudioWorker>(state);
    state.audioWorker->startThread();

    // From here every knob the user turns in the embedded editor travels to
    // the app over the toApp ring (see UiParamListener).
    UiParamListener paramListener(state.params, state.plugin);
    for (auto* parameter : state.plugin->getParameters())
        if (parameter != nullptr) parameter->addListener(&paramListener);

    // A plugin that resizes its own UI after it is on screen publishes the new
    // size here; the app re-fits the bay from it (see publishNaturalEditorSize).
    EditorSizeWatcher sizeWatcher(state);
    sizeWatcher.attach(state.editor);

    UiCommandTimer timer(state);
    timer.startTimer(kUiTickMs);
    auto waker = std::make_unique<UiCommandWaker>(requestEvent, timer);
    if (auto* mm = juce::MessageManager::getInstance()) mm->runDispatchLoop();
    waker.reset();
    std::cout << "UILOOP exited dispatch loop\n";
    std::cout.flush();
    timer.stopTimer();

    // The worker must be stopped and joined before the editor is touched:
    // it may be inside processBlock while teardown runs.
    stopAudioWorker(state);

    // The instance dies below: a stale listener firing into this stack frame
    // would fault the host on its way out.
    sizeWatcher.detach(state.editor);
    for (auto* parameter : state.plugin->getParameters())
        if (parameter != nullptr) parameter->removeListener(&paramListener);

    // Every exit path after the editor exists runs through here detached:
    // see detachEditor — staying parented would wedge this thread inside
    // DestroyWindow against a foreign thread that never pumps.
    detachEditor(editorHwnd);
    editor->removeFromDesktop();
    editor.reset();
#if JUCE_WINDOWS
    if (state.stage != nullptr) ::DestroyWindow(state.stage);
#endif
    // Destroy the editor first, then the rendering host, then the shared
    // instance (a loaded local) drops last.
    state.audioHost.reset();
    return 0;
}
