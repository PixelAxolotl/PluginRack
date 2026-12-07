# Stability and Isolation Fixes Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Move all third-party VST3 code out of the PluginRack app process for normal operation, keep side-chained inserts child-rendered, bound state capture, and add a rendered-audio CI gate.

**Architecture:** The DSP child gains a second stereo input bus for side-chain key audio. A per-slot UI host process owns the editor instance and an editor window embedded into the rack bay when cross-process embedding holds. The app keeps routing, scenes and devices, and never creates a plugin instance in its own process unless `--in-process-dsp` is set. State capture always goes through the child control channel with a 500 ms bound.

**Tech Stack:** Windows x64, MSVC C++20, JUCE 9.0.4 (AGPL-3.0), VST3 SDK 3.8.1, Catch2, CMake 3.28+.

**Spec:** `docs/superpowers/specs/2026-12-07-stability-isolation-fixes-design.md`

## Global Constraints

- Windows x64 first. Core headers stay portable; no Windows-only include in `core/`.
- Audio thread rules: no heap allocation, no blocking lock, no logging, no plugin code.
- Child DSP is the default. `--in-process-dsp` remains the only path that instantiates a plugin in the app, for one release.
- No silent fallback. A failed child leaves the slot dry or unavailable and reports why.
- IPC layout change bumps `SharedAudioBlock::formatVersion` to 2. Both sides reject a mismatch.
- Scene JSON changes are additive and bump `kSchemaVersion` to 19. Old scenes load with `pluginStateStale == false`.
- One UI host process per insert slot. It stops when the editor closes or the slot is removed.
- Every task ends with a commit. Do not squash task commits before review.
- Build and test on Windows from the repo root. Use `build/dev` for app work and `build/ci` for core work.

## Review Focus

1. A side-chain key routed to a plugin with no auxiliary input bus. The plugin should render its main input and ignore the key, not fail the slot. Pinned in Task 3.
2. Two slots loading the same plugin file. Their shared-memory names must not collide. Pinned in Task 2.
3. The DSP child dying while its UI host is open. The window must close, audio must go dry, and the app must stay alive. Pinned in Task 10.
4. Save or autosave while a child state request is wedged. The save must finish, mark the plugin state stale, and produce a loadable scene. Pinned in Task 13.
5. A slot removed while its UI host is still starting. No orphan process and no dangling editor pointer. Pinned in Task 10.

---

## Phase 1: Four-channel IPC

### Task 1: Version the shared audio block and add the key bus

**Files:**
- Modify: `app/src/PluginIpcLayout.h`
- Modify: `app/src/PluginHostIpc.h`
- Test: `tests/test_plugin_ipc_layout.cpp`

**Interfaces:**
- Produces: `pluginHostIpc::kMaxBlockFrames`, `pluginHostIpc::kSharedAudioFormatVersion`, `pluginHostIpc::SharedAudioBlock` with `formatVersion`, `keyChannels`, `key[kMaxBlockFrames * 2]`.
- Later tasks read `block.keyChannels == 2` to decide whether the key bus is live.

- [ ] **Step 1: Write the failing layout test**

Add to `tests/test_plugin_ipc_layout.cpp`:

```cpp
TEST_CASE("shared audio block v2 has a stereo key bus") {
    SharedAudioBlock block;
    CHECK(block.formatVersion == kSharedAudioFormatVersion);
    CHECK(block.keyChannels == 0);
    CHECK(sizeof(block.key) == sizeof(block.interleave));
    CHECK(offsetof(SharedAudioBlock, interleave) < offsetof(SharedAudioBlock, key));
}

TEST_CASE("shared audio block version rejects the old layout") {
    CHECK(kSharedAudioFormatVersion == 2);
}
```

- [ ] **Step 2: Run the test and verify it fails**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "shared audio block"`

Expected: compile failure because `SharedAudioBlock`, `kSharedAudioFormatVersion` or the key field does not exist.

- [ ] **Step 3: Move the block into the portable header and add the fields**

Move `kMaxBlockFrames` and `SharedAudioBlock` from `app/src/PluginHostIpc.h` into `app/src/PluginIpcLayout.h`. Keep the namespace. Add:

```cpp
inline constexpr std::uint32_t kSharedAudioFormatVersion = 2;

struct SharedAudioBlock {
    volatile std::uint64_t sequence = 0;
    volatile std::uint64_t responseSequence = 0;
    volatile std::uint64_t blockSequence = 0;
    int numFrames = 0;
    int bufferSize = 0;
    double sampleRate = 0.0;
    std::int32_t latencySamples = 0;
    std::uint32_t formatVersion = kSharedAudioFormatVersion;
    std::uint32_t keyChannels = 0;
    float interleave[kMaxBlockFrames * 2] = {};
    float key[kMaxBlockFrames * 2] = {};
};
```

`PluginHostIpc.h` keeps `#include "PluginIpcLayout.h"` and deletes the moved definitions.

- [ ] **Step 4: Run the test and verify it passes**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "shared audio block"`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginIpcLayout.h app/src/PluginHostIpc.h tests/test_plugin_ipc_layout.cpp
git commit -m "feat(ipc): add a versioned key bus to the shared audio block"
```

### Task 2: Carry the key bus through PluginProcessHost

**Files:**
- Modify: `app/src/PluginProcessHost.h`
- Modify: `app/src/PluginProcessHost.cpp`
- Test: `tests/test_named_event.cpp`

**Interfaces:**
- Produces: `bool submitBlock(const juce::AudioBuffer<float>& input, int numSamples, double sampleRate, int blockSize, const float* keyL = nullptr, const float* keyR = nullptr, int keySamples = 0)`.
- `block->keyChannels` is 2 only when both key pointers are non-null and `keySamples >= numSamples`.

- [ ] **Step 1: Write the failing source test**

Add to `tests/test_named_event.cpp`:

```cpp
TEST_CASE("child submit copies the key bus when present") {
    const auto source = readSource("app/src/PluginProcessHost.cpp");
    const auto body = functionBody(source, "bool PluginProcessHost::submitBlock");
    CHECK(contains(body, "keyChannels"));
    CHECK(contains(body, "block->key"));
    CHECK(contains(body, "keyL"));
    CHECK(contains(body, "keyR"));
}
```

- [ ] **Step 2: Run the test and verify it fails**

Run: `ctest --test-dir build/ci -R "child submit copies the key bus"`

Expected: FAIL because the body has no key handling.

- [ ] **Step 3: Extend the signature and copy the key**

Add the three optional parameters. In the body, after the interleave copy:

```cpp
const bool hasKey = keyL != nullptr && keyR != nullptr && keySamples >= numSamples;
block->keyChannels = hasKey ? 2u : 0u;
if (hasKey) {
    for (int i = 0; i < numSamples; ++i) {
        block->key[i * 2] = keyL[i];
        block->key[i * 2 + 1] = keyR[i];
    }
}
```

Callers that pass four arguments keep compiling. `submitBlock` still must not allocate and must leave the caller buffer untouched on failure.

- [ ] **Step 4: Run the test and verify it passes**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "child submit copies the key bus"`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginProcessHost.h app/src/PluginProcessHost.cpp tests/test_named_event.cpp
git commit -m "feat(ipc): carry a side-chain key bus to the child"
```

### Task 3: Render the key in the child and prove it

**Files:**
- Modify: `app/src/PluginHost.cpp`
- Modify: `app/src/RestrictedHost.cpp`
- Modify: `tests/fault_plugin/FaultPlugin.cpp`
- Modify: `app/src/Main.cpp`
- Modify: `app/CMakeLists.txt`
- Test: new diagnostic `--test-child-sidechain`

**Interfaces:**
- Consumes: `SharedAudioBlock::key`, `keyChannels`.
- Produces: `--test-child-sidechain <bundle>` which exits 0 only when the child output equals the key signal.

- [ ] **Step 1: Add the failing diagnostic**

Add a `--test-child-sidechain` branch in `Main.cpp` next to `--test-child-null`. It should:

```cpp
PluginHost host;
juce::String error;
if (!host.loadChildHost(bundle, 0, {}, 48000.0, 256, 20000, error)) {
    std::cerr << "child load failed: " << error << "\n";
    return 1;
}
juce::AudioBuffer<float> block(2, 256);
block.clear();
float keyL[256], keyR[256];
std::fill(std::begin(keyL), std::end(keyL), 0.75f);
std::fill(std::begin(keyR), std::end(keyR), -0.25f);
host.processBlock(block, false, keyL, keyR, 256);
const float left = block.getSample(0, 0);
const float right = block.getSample(1, 0);
std::cout << "SIDECHAIN left=" << left << " right=" << right << "\n";
return (std::abs(left - 0.75f) < 0.01f && std::abs(right + 0.25f) < 0.01f) ? 0 : 1;
```

Register it in `app/CMakeLists.txt` and add `--test-child-sidechain` to the headless switch list and the diagnostics gate list in `Main.cpp`:

```cmake
add_test(NAME pluginrack_child_sidechain
         COMMAND $<TARGET_FILE:pluginrack_app>
                 --test-child-sidechain "${fault_plugin_bundle}")
set_tests_properties(pluginrack_child_sidechain PROPERTIES
                     TIMEOUT 120
                     ENVIRONMENT "PLUGINRACK_TEST_FAULT=sidechain")
```

The environment selects the fault plugin's side-chain mode in the child process.

- [ ] **Step 2: Run it and verify it fails**

Run: `ctest --test-dir build/dev -R pluginrack_child_sidechain --output-on-failure`

Expected: FAIL, because the child still reads and writes a two-channel scratch and never touches `block.key`.

- [ ] **Step 3: Make the fault plugin expose the key and make the child feed it**

In `tests/fault_plugin/FaultPlugin.cpp`, add a second stereo input bus to `BusesProperties` and a `sidechain` fault mode. Accept a 4-input/2-output layout when that bus is enabled. In that mode, before the trigger counter, `processBlock` copies input channels 2 and 3 to output channels 0 and 1.

In `PluginHost.cpp`, the child path must forward the key: pass `sideChainL`, `sideChainR` and `sideChainFrames` to `submitBlock` when `sideChainFrames >= frames`, otherwise pass nothing. Without this, the diagnostic can never reach the child even though `submitBlock` supports the key.

In `RestrictedHost.cpp`:

- Allocate `scratch(4, kMaxBlockFrames)`.
- Read the main interleave into channels 0 and 1.
- When `block->keyChannels == 2`, read `block->key` into channels 2 and 3, otherwise clear them.
- Before the first read, reject `block->formatVersion != kSharedAudioFormatVersion` and exit the child so a stale shared mapping cannot be misread.
- Build the process view with `plugin->getTotalNumInputChannels()` clamped to `[2, 4]` and that many channels from `scratch`.
- Write back only channels 0 and 1.

A plugin with no auxiliary bus reports two input channels and ignores the key, which is the expected behavior.

- [ ] **Step 4: Run it and verify it passes**

Run: `cmake --build build/dev --target pluginrack_app pluginrack_fault_plugin_VST3 && ctest --test-dir build/dev -R pluginrack_child_sidechain --output-on-failure`

Expected: PASS with `SIDECHAIN left=0.75 right=-0.25`.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginHost.cpp app/src/RestrictedHost.cpp tests/fault_plugin/FaultPlugin.cpp app/src/Main.cpp app/CMakeLists.txt
git commit -m "feat(dsp): render the side-chain key in the child host"
```

### Task 4: Keep side-chained slots in the child

**Files:**
- Modify: `app/src/AudioEngine.cpp`
- Modify: `app/src/AudioEngineScene.cpp`
- Modify: `app/src/SideChainBar.cpp`
- Test: `tests/test_underrun_paths.cpp`

**Interfaces:**
- `AudioEngine::setPluginSideChain` no longer calls `demoteToInProcess` in the default path.
- `AudioEngine::loadNextPendingInsert` calls `loadChildHost` for side-chained slots too.

- [ ] **Step 1: Write the failing source test**

Add to `tests/test_underrun_paths.cpp`:

```cpp
TEST_CASE("side-chained inserts stay on the child renderer") {
    const auto engine = readSource("app/src/AudioEngine.cpp");
    const auto setSideChain = functionBody(engine, "void AudioEngine::setPluginSideChain");
    CHECK_FALSE(contains(setSideChain, "demoteToInProcess"));

    const auto scene = readSource("app/src/AudioEngineScene.cpp");
    CHECK_FALSE(contains(scene, "external side-chain is not sent to a child host"));
}
```

- [ ] **Step 2: Run the test and verify it fails**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "side-chained inserts stay"`

Expected: FAIL, because the demotion call and the log line are still present.

- [ ] **Step 3: Remove the demotion branch and update the UI copy**

Delete the `if (source != None) { retired = demote... }` block, the unused `retired` local, and the trailing `retired->killAndReap()`. Keep the rest of `setPluginSideChain` unchanged.

Change `loadNextPendingInsert` so the child load branch runs for every insert when `getChildProcessDsp()` is true.

In `SideChainBar.cpp`, replace the in-process warning with a neutral caption. Do not promise child rendering if the slot is on the fallback flag.

- [ ] **Step 4: Run the test and verify it passes**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "side-chained inserts stay"`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/AudioEngine.cpp app/src/AudioEngineScene.cpp app/src/SideChainBar.cpp tests/test_underrun_paths.cpp
git commit -m "fix(dsp): keep side-chained inserts in the child host"
```

---

## Phase 2: UI Host Process

### Task 5: Define the UI host IPC layout and launch arguments

**Files:**
- Modify: `app/src/PluginIpcLayout.h`
- Modify: `app/src/PluginHostIpc.h`
- Test: `tests/test_plugin_ipc_layout.cpp`

**Interfaces:**
- Produces: `pluginHostIpc::UiOp`, `UiSection`, `UiParamSection`, `UiLaunch`, `kUiHostSwitch`, `kUiReadyLoaded`, `kUiReadyFailed`.
- `UiSection` carries one command at a time, the editor HWND, the window rect, and a 1 MiB payload for state.

- [ ] **Step 1: Write the failing test**

Add to `tests/test_plugin_ipc_layout.cpp`:

```cpp
TEST_CASE("ui host section exposes distinct command values") {
    CHECK(static_cast<std::uint32_t>(UiOp::show) != static_cast<std::uint32_t>(UiOp::close));
    CHECK(static_cast<std::uint32_t>(UiOp::setState) != static_cast<std::uint32_t>(UiOp::hide));
    auto section = std::make_unique<UiSection>();
    CHECK(section->hostReady.load() == 0);
    CHECK(section->editorHwnd.load() == 0);
    CHECK(section->payload[0] == '\0');
}

```

`UiLaunch` needs JUCE, so the core suite covers only the layout. Task 6's diagnostic covers the argument round trip.

- [ ] **Step 2: Run it and verify it fails**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "ui host section"`

Expected: compile failure because the types do not exist.

- [ ] **Step 3: Add the layout**

Add to `PluginIpcLayout.h`:

```cpp
enum class UiOp : std::uint32_t { none = 0, show = 1, hide = 2, setState = 3, close = 4, ping = 5, getState = 6 };

struct UiSection {
    std::atomic<std::uint32_t> hostPid{0};
    std::atomic<std::uint32_t> hostReady{0};
    std::atomic<std::uint64_t> requestSeq{0};
    std::atomic<std::uint64_t> responseSeq{0};
    std::atomic<std::uint64_t> editorHwnd{0};
    std::atomic<std::int32_t> editorWidth{0};
    std::atomic<std::int32_t> editorHeight{0};
    std::atomic<std::uint64_t> parentHwnd{0};
    std::atomic<std::int32_t> x{0};
    std::atomic<std::int32_t> y{0};
    std::atomic<std::int32_t> width{0};
    std::atomic<std::int32_t> height{0};
    std::atomic<std::uint32_t> op{0};
    std::atomic<std::uint32_t> status{0};
    char payload[kControlPayloadBytes] = {};
    char error[512] = {};
};

struct UiParamSection {
    ParamRing toApp;
    ParamRing toHost;
};
```

Add the layout to `PluginIpcLayout.h`. Add `--plugin-ui-host` and `UiLaunch` to `PluginHostIpc.h`, the JUCE-side header, because `UiLaunch` holds a `juce::File`. Order: file, unique id, channel name, parent HWND. `UiLaunch::toArguments` and `parse` mirror `HostLaunch`.

- [ ] **Step 4: Run the test and verify it passes**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "ui host section"`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginIpcLayout.h app/src/PluginHostIpc.h tests/test_plugin_ipc_layout.cpp
git commit -m "feat(ipc): define the plugin UI host channel"
```

### Task 6: Start a UI host, create an editor, embed it

**Files:**
- Create: `app/src/PluginUiHost.h`
- Create: `app/src/PluginUiHost.cpp`
- Modify: `app/src/Main.cpp`
- Modify: `tests/fault_plugin/FaultPlugin.cpp`
- Test: new diagnostic `--test-ui-host-embed`

**Interfaces:**
- Produces: `int PluginUiHost::run(const pluginHostIpc::UiLaunch& launch)`.
- Produces: `--test-ui-host-embed <bundle>` which starts a UI host and asserts `GetParent(editorHwnd) == parentHwnd`.

- [ ] **Step 1: Add the failing diagnostic**

In `Main.cpp`, create a hidden Win32 parent window. Create the UI section, UI parameter section and both events with the shared name helpers before launching, then start the UI host with `juce::ChildProcess`, wait for `hostReady`, read `editorHwnd`, then check `::GetParent((HWND)editorHwnd) == parent`. Also round-trip `UiLaunch::toArguments` and `parse` and check the file path, unique id and channel name survive, including a path with spaces and a null parent; assert `parse` rejects a missing field, an extra field and non-numeric id/HWND text. Send `UiOp::close`, wait for exit, and return 0 only when every check held.

Register `pluginrack_ui_host_embed` in `app/CMakeLists.txt` with the fault bundle, `PLUGINRACK_ENABLE_DIAGNOSTICS=1`, and `TIMEOUT 60`.

- [ ] **Step 2: Run it and verify it fails**

Run: `ctest --test-dir build/dev -R pluginrack_ui_host_embed --output-on-failure`

Expected: FAIL because `--plugin-ui-host` is not handled.

- [ ] **Step 3: Implement the host mode**

Add the shared name helpers to `PluginHostIpc.h` next to the control helpers, so the host and the client can never drift:
`uiSectionNameFor(name) = name + "-ui"`, `uiParamSectionNameFor(name) = name + "-ui-param"`, `uiRequestEventNameFor(name) = name + "-ui-req"`, `uiResponseEventNameFor(name) = name + "-ui-rsp"`.

`PluginUiHost::run`:

- Open the UI section, the UI parameter section, and both events, following the `RestrictedHost` open/error pattern.
- Give `FaultPlugin` a minimal editor: return `new juce::GenericAudioProcessorEditor(*this)` from `createEditor` and `hasEditor()` true. The UI host needs a real editor window to embed.
- Scan and instantiate the plugin on the message thread.
- Call `plugin->createEditorIfNeeded()`. If null, set `hostReady = kUiReadyFailed`.
- `editor->addToDesktop(0)` to get a native peer, then record `editor->getPeer()->getNativeHandle()` in `editorHwnd`.
- Publish `hostReady = kUiReadyLoaded`, then run the JUCE dispatch loop.
- A timer on the message thread services commands: `show` clears `WS_POPUP`, sets `WS_CHILD` before `SetParent(editorHwnd, parent)`, then moves the window with `SetWindowPos`; `hide` calls `ShowWindow(SW_HIDE)`; `setState` decodes and applies; `getState` serializes the editor's state into `payload`; `close` stops the dispatch loop. Keep every Win32 window call and every plugin call on the message thread; do not service commands from a worker thread.
- On exit, destroy the editor before the instance.

In `Main.cpp`, branch to `PluginUiHost::run` before the scanner branch. Add `kUiHostSwitch` to `moreThanOneInstanceAllowed`.

The `show` path is the embedding spike. If `SetParent` fails focus, DPI or painting checks at 100% and 150%, record the result in the spec and switch the `show` implementation to an owned window (`GWLP_HWNDPARENT`) before Task 7. Keep the diagnostic's parent check only in the embedding variant.

- [ ] **Step 4: Run it and verify it passes**

Run: `cmake --build build/dev --target pluginrack_app pluginrack_fault_plugin_VST3 && ctest --test-dir build/dev -R pluginrack_ui_host_embed --output-on-failure`

Expected: PASS. Also run the app, open an editor on the fault plugin at 100% and 150% scaling, type into it, and close it. Record the manual result in the task notes. If the agent has no interactive desktop, say so in the report; the diagnostic is the acceptance gate.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginUiHost.h app/src/PluginUiHost.cpp app/src/Main.cpp tests/fault_plugin/FaultPlugin.cpp app/CMakeLists.txt
git commit -m "feat(ui): run plugin editors in a separate UI host process"
```

### Task 7: Own the UI host from the app and wire the rack bay

**Files:**
- Create: `app/src/PluginUiHostClient.h`
- Create: `app/src/PluginUiHostClient.cpp`
- Modify: `app/src/PluginHost.h`
- Modify: `app/src/PluginHost.cpp`
- Modify: `app/src/RackView.cpp`
- Modify: `app/CMakeLists.txt`
- Test: `tests/test_underrun_paths.cpp` plus `--test-ui-host-embed`

**Interfaces:**
- Produces: `bool PluginUiHostClient::start(const juce::File& file, int uniqueId, const juce::String& channelName, const juce::String& stateBase64, void* parentHwnd, int timeoutMs, juce::String& error)`, `bool show(void* parentHwnd, int screenX, int screenY, int width, int height, juce::String& error)`, `bool hide(juce::String& error)`, `void close()`, `bool isAlive() const`, `void* editorHwnd() const`, `int editorWidth() const`, `int editorHeight() const`, `int processId() const`.
- Produces: `bool PluginHost::showEditorInBay(void* parentHwnd, int screenX, int screenY, int width, int height)`, `void hideEditorInBay()`, `bool hasRemoteEditor() const`, `bool startUiHost(const juce::String& stateBase64, void* parentHwnd, int timeoutMs, juce::String& error)`, `void stopUiHost()`, `juce::String remoteEditorError() const`, `int remoteEditorWidth() const`, `int remoteEditorHeight() const`.

- [ ] **Step 1: Write the failing source test**

```cpp
TEST_CASE("the rack uses the remote editor path") {
    const auto rack = readSource("app/src/RackView.cpp");
    const auto host = readSource("app/src/PluginHost.cpp");
    CHECK(contains(rack, "showEditorInBay"));
    CHECK(contains(rack, "hasRemoteEditor"));
    CHECK(contains(rack, "hideEditorInBay"));
    CHECK(contains(rack, "stopUiHost"));
    CHECK(contains(host, "PluginUiHostClient"));
}
```

- [ ] **Step 2: Run it and verify it fails**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "remote editor path"`

Expected: FAIL.

- [ ] **Step 3: Implement the client and branch RackView**

`PluginUiHostClient` starts the same executable with `UiLaunch::toArguments`, passing the app parent HWND so the host embeds the editor during startup. It waits for `hostReady` with the 5 s start deadline, and every command waits for `responseSeq` to catch up before publishing the next one (the host refuses more than one outstanding command). `RackView` converts the bay to physical client pixels with `peer->globalToLocal(bounds)` and `peer->getPlatformScaleFactor()`, then passes that rectangle to `show`; `SetParent` uses those client coordinates directly, so no `ScreenToClient` second conversion. The client allocates nothing on the audio thread and never blocks the audio thread.

`PluginHost` owns one client per slot. `hasRemoteEditor()` returns true for every child-hosted slot, not only an already-started client. `showEditorInBay` starts the UI host on demand when none is running: use `getStateAsBase64()` (fall back to `lastKnownState()` when empty), call `startUiHost` with the parent and the 5 s deadline, then show. `startUiHost` sends the current child state. On failure it stores the error in `remoteEditorError()` and returns false; there is no in-process fallback outside `--in-process-dsp`. `stopUiHost` closes and reaps the process after the slot is unreachable.

In `RackView::updateDockedEditor` (around the `dockedHost->createEditorForDock()` call at `app/src/RackView.cpp:1553`), branch:

```cpp
if (dockedHost->hasRemoteEditor()) {
    dockedEditor = nullptr;
    const auto bounds = editorHolder.getScreenBounds();
    const auto* parent = getPeer() != nullptr ? getPeer()->getNativeHandle() : nullptr;
    if (dockedHost->showEditorInBay(parent, bounds.getX(), bounds.getY(),
                                    bounds.getWidth(), bounds.getHeight())) {
        dockedEditorNaturalSize = { dockedHost->remoteEditorWidth(),
                                    dockedHost->remoteEditorHeight() };
        noEditorLabel.setVisible(false);
        noEditorBypass.setVisible(false);
    } else {
        noEditorLabel.setText("Editor unavailable: " + dockedHost->remoteEditorError(),
                              juce::dontSendNotification);
        noEditorLabel.setVisible(true);
    }
    resized();
    return;
}
dockedEditor = dockedHost->createEditorForDock();
```

The early return keeps the later `dockedEditor->getBounds()` call at `app/src/RackView.cpp:1572` from dereferencing null. Add remote branches to the other three dock helpers:
- `hideDockedEditor` (`app/src/RackView.cpp:2209`) calls `dockedHost->hideEditorInBay()` and keeps the process alive.
- `showDockedEditor` (`app/src/RackView.cpp:2216`) returns early only when there is no remote host; otherwise calls `showEditorInBay` with the current bay bounds.
- `closeDockedEditor` (`app/src/RackView.cpp:2169`) calls `dockedHost->stopUiHost()` before clearing `dockedHost`, so the process is reaped when the bay closes.
- `resized` (`app/src/RackView.cpp:3331`) handles the remote case before the `dockedEditor != nullptr` condition: keep `editorHolder` at the visible size, re-send `show` only when the bay bounds changed, and keep the placeholder label sized to the bay.

Keep the in-process path for `--in-process-dsp`.

- [ ] **Step 4: Run the test and verify it passes**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "remote editor path"`, then `cmake --build build/dev --target pluginrack_app --config Debug && cmake --build build/dev --target pluginrack_app_tests --config Debug` and `ctest --test-dir build/dev -R pluginrack_ui_host_embed --output-on-failure`.

Expected: PASS. Manual: add the fault plugin, click its card, confirm the editor appears in the bay, resize the window, close it, and reopen it.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginUiHostClient.h app/src/PluginUiHostClient.cpp app/src/PluginHost.h app/src/PluginHost.cpp app/src/RackView.cpp app/CMakeLists.txt tests/test_underrun_paths.cpp
git commit -m "feat(ui): dock the isolated editor in the rack bay"
```

### Task 8: Ask the child for parameter metadata

**Files:**
- Modify: `app/src/PluginIpcLayout.h`
- Modify: `app/src/RestrictedHost.cpp`
- Modify: `app/src/PluginHost.h`
- Modify: `app/src/PluginHost.cpp`
- Modify: `app/src/PluginProcessHost.h`
- Modify: `app/src/PluginProcessHost.cpp`
- Modify: `tests/fault_plugin/FaultPlugin.cpp`
- Test: new diagnostic `--test-child-parameters`

**Interfaces:**
- Produces: `ControlOp::getParameters = 6`.
- Produces: `struct PluginHost::ParameterInfo { int index; juce::String name; float defaultValue; int numSteps; juce::String minText; juce::String maxText; juce::String unit; }`. Values are normalised 0..1; the text fields are display strings.
- Produces: `bool PluginHost::requestParameterInfo(int timeoutMs, juce::String& error)`.

- [ ] **Step 1: Add the failing diagnostic**

`--test-child-parameters <bundle>` loads the fault plugin child, calls `requestParameterInfo`, and exits 0 only when at least one parameter has a non-empty name and `0 <= defaultValue <= 1`.

Add one `juce::AudioParameterFloat` named `gain` (range 0..1, default 0.5) to `FaultPlugin` so the metadata and parameter tests have a stable index 0.

Register `pluginrack_child_parameters` in `app/CMakeLists.txt` with `TIMEOUT 60`.

- [ ] **Step 2: Run it and verify it fails**

Run: `ctest --test-dir build/dev -R pluginrack_child_parameters --output-on-failure`

Expected: FAIL because the op and method do not exist.

- [ ] **Step 3: Implement the op and the parser**

In `RestrictedHost`, add:

```cpp
case pluginHostIpc::ControlOp::getParameters: {
    juce::Array<juce::var> list;
    const auto& parameters = plugin->getParameters();
    for (int i = 0; i < parameters.size(); ++i) {
        auto* p = parameters[i];
        if (p == nullptr) continue;
        auto* item = new juce::DynamicObject();
        item->setProperty("index", i);
        item->setProperty("name", p->getName(128));
        item->setProperty("min", p->getText(0.0f, 32));
        item->setProperty("max", p->getText(1.0f, 32));
        item->setProperty("default", p->getDefaultValue());
        item->setProperty("steps", p->getNumSteps());
        item->setProperty("unit", p->getLabel());
        list.add(juce::var(item));
    }
    reply = juce::JSON::toString(juce::var(list), true);
    break;
}
```

Add `PluginProcessHost::getParameters(int timeoutMs, juce::String& json, juce::String& error)` using the same one-request-in-flight control path as `getLatency`.

Parse the JSON in `PluginHost::requestParameterInfo` into `std::vector<ParameterInfo>`. For the in-process fallback, build the same list from `plugin->getParameters()`.

- [ ] **Step 4: Run it and verify it passes**

Run: `cmake --build build/dev --target pluginrack_app pluginrack_fault_plugin_VST3 && ctest --test-dir build/dev -R pluginrack_child_parameters --output-on-failure`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginIpcLayout.h app/src/RestrictedHost.cpp app/src/PluginHost.h app/src/PluginHost.cpp app/src/PluginProcessHost.h app/src/PluginProcessHost.cpp app/src/Main.cpp app/CMakeLists.txt tests/fault_plugin/FaultPlugin.cpp
git commit -m "feat(plugin): report parameter metadata from the child"
```

### Task 9: Bridge parameter edits both ways

**Files:**
- Modify: `app/src/PluginIpcLayout.h`
- Modify: `app/src/PluginUiHost.cpp`
- Modify: `app/src/PluginUiHostClient.h`
- Modify: `app/src/PluginUiHostClient.cpp`
- Modify: `app/src/PluginHost.cpp`
- Modify: `app/src/PluginKnobWatcher.h`
- Modify: `app/src/PluginKnobWatcher.cpp`
- Modify: `app/src/RackView.cpp`
- Modify: `app/src/Main.cpp`
- Modify: `app/CMakeLists.txt`
- Test: `tests/test_underrun_paths.cpp` plus `--test-ui-host-param`

**Interfaces:**
- Produces: `PluginUiHostClient::drainParameterEdits(const std::function<void(int, float, bool gestureStart, bool gestureEnd)>& sink)` returning `bool` loss, plus the 2-arg `drainParameterEdits(const std::function<void(int, float)>&)` wrapper that drops the flags and the report.
- Produces: `PluginUiHostClient::pushParameterToHost(int index, float normalisedValue)`.
- Produces: `PluginUiHostClient::stateAsBase64(int timeoutMs, juce::String& error)`.
- Consumes: `paramSeqGapped` / `paramRingLostMessages` on `UiParamSection::toApp`, bumping `toApp.paramGapCount` once per detected loss.
- Produces: `PluginHost::setRemoteParameterObserver(std::function<void(int, float, bool gestureStart, bool gestureEnd)>)`.
- Produces: `PluginHost::retryPendingUiHostParameters()` backed by `pendingUiHostParams_` (`std::map<int, float>`), cleared in `stopUiHost` and on every new plugin load.
- Produces: `PluginHost::parameterInfoLoaded_` metadata cache in `requestParameterInfo`.
- Produces: `struct PluginKnobWatcher::RemoteParameter { int index; juce::String name; float defaultValue; int numSteps; }`.
- Produces: `PluginKnobWatcher::setRemote(std::vector<RemoteParameter>, std::function<void(int, float)>)`, `setRemoteValue(int, float, bool gestureStart, bool gestureEnd = false)`, and `resetRemoteGesture()`.
- Produces: `PluginHost::setRemoteGestureResetObserver(std::function<void()>)`; the timer calls it on a UI gap before `scheduleParamResync()`.
- Recovery rules: `editorStateAsBase64` prefers the live UI host state and falls back to the in-process instance; `pushParameterToHost` erases the pending entry on a successful push; `timerCallback` keeps the timer armed while the UI host is alive even when the DSP child is dead; `UiParamListener` serialises pushes with a `pushLock`; `requestParameterInfo` is generation-guarded (`parameterInfoGeneration_`, `invalidateParameterInfoCache()`), refusing to publish a fetch that raced a reload.

- [ ] **Step 1: Add the failing round-trip diagnostic**

`--test-ui-host-param <bundle>` starts a UI host, pushes parameter 0 with value 0.25 through `pushParameterToHost`, then waits up to 500 ms for `drainParameterEdits` to report parameter 0 near 0.25. Exit 0 only on a match.

Register `pluginrack_ui_host_param` with `TIMEOUT 60`.

- [ ] **Step 2: Run it and verify it fails**

Run: `ctest --test-dir build/dev -R pluginrack_ui_host_param --output-on-failure`

Expected: FAIL because the rings and client methods do not exist.

- [ ] **Step 3: Implement the relay**

In the UI host, attach an `AudioProcessorParameter::Listener` to the editor instance. On value change push a `ParamMsg` with flags 0 into `UiParamSection::toApp`; on gesture start push `kParamFlagGestureActive`, on gesture end push `kParamFlagGestureEnd` (each with the current value). A timer drains `toHost` and calls `setValueNotifyingHost`.

In `PluginHost::timerCallback`, drain `client.drainParameterEdits` before the dead-child early return, and call `setChildParameter` for each edit. The drain is the 4-arg form returning a loss flag: a sequence gap between two delivered edits (`paramSeqGapped`) or a pending drop with no later message (`paramRingLostMessages(toApp)`), each bumping `toApp.paramGapCount` once. A pending drop reports once per pending count (baseline resets at 0). When the drain reports a loss, call `scheduleParamResync`. The drain sink forwards each edit to the rack observer with both gesture flags and must not call `pushParameterToHost`: that would echo the editor's own change back into the editor. The rack observer forwards `(index, value, gestureStart, gestureEnd)` into `PluginKnobWatcher::setRemoteValue`, which binds the strip only on `gestureStart` and releases it on `gestureEnd`. `setRemoteValue` updates the stored remote value first, then on a matching `gestureEnd` clears `gestureIndex` and returns; ordinary value changes never clear the held gesture. `setRemoteValue` suppresses the watcher's user callback while it applies the remote value. Rack edits that the `toHost` ring refuses wait in `PluginHost::pendingUiHostParams_` (latest value per index); the timer retries them via `retryPendingUiHostParameters` while the UI host is alive, cleared in `stopUiHost` and on every new plugin load. Never repair this direction with a DSP state resync: the UI host is the stale side. Keep the 30 Hz timer and the existing gap repair.

`PluginKnobWatcher` gains a remote mode. `setRemote` fills `parameters` with descriptors and uses a `setValue` callback instead of `AudioProcessorParameter*`. `bind` reads name, default, and step count from the descriptor. The rack builds the descriptors from `PluginHost::requestParameterInfo` (cached after the first successful fetch per loaded plugin, so dock refreshes cost no child round trip) and sends user edits to `pushParameterToHost` only: the UI host is the single entry point for remote rack edits, so the app drain stays the only child writer and a resync blob cannot disagree with the child ring. `startUiHost` flushes `pendingUiHostParams_` once the client is alive (no new timer; the running child timer covers the rest).

`PluginUiHostClient::stateAsBase64` asks the UI host for `UiOp::getState`, and `PluginHost::editorStateAsBase64` prefers that live UI-host state whenever the UI host is alive (remote edits land only there), falling back to the in-process instance when the UI host is absent or returns empty. The UI-host listener serialises its ring pushes with a `pushLock`, since the plugin may deliver callbacks on more than one thread.

A UI gap may itself be the lost gesture end, so on a gap the timer calls the gesture-reset observer (wired by the rack to `PluginKnobWatcher::resetRemoteGesture()`, cleared wherever the remote parameter observer is cleared) before `scheduleParamResync()`. `pushParameterToHost` erases the pending entry on a successful push so the timer cannot replay an older value. The timer no longer stops when only the DSP child is dead: while the UI host is alive it keeps draining editor edits and retrying pending rack edits. `requestParameterInfo` serves the cache under `pluginLock`, captures the cache generation before a fetch, and refuses to publish when a reload bumped the generation mid-fetch (all load/stop/detach paths invalidate through `invalidateParameterInfoCache()`).

- [ ] **Step 4: Run it and verify it passes**

Run: `cmake --build build/dev --target pluginrack_app pluginrack_fault_plugin_VST3 && ctest --test-dir build/dev -R "pluginrack_(ui_host_param|ui_host_embed|child_parameters|child_parameters_many|child_sidechain|app_tests)" --output-on-failure`

Expected: PASS. Manual: turn a knob in the fault plugin editor and confirm the touch strip follows it.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginUiHost.cpp app/src/PluginUiHostClient.h app/src/PluginUiHostClient.cpp app/src/PluginHost.cpp app/src/PluginKnobWatcher.h app/src/PluginKnobWatcher.cpp app/src/RackView.cpp app/src/Main.cpp app/CMakeLists.txt tests/test_underrun_paths.cpp
git commit -m "feat(ui): relay isolated editor parameter edits"
```

### Task 10: Contain UI host crashes, hangs and slot removal

**Files:**
- Modify: `app/src/PluginUiHostClient.cpp`
- Modify: `app/src/PluginHost.cpp`
- Modify: `app/src/AudioEngine.cpp`
- Modify: `app/src/Main.cpp`
- Modify: `tests/fault_plugin/FaultPlugin.cpp`
- Modify: `app/CMakeLists.txt`
- Test: `tests/test_underrun_paths.cpp` plus fault diagnostics

**Interfaces:**
- `PluginUiHostClient::start` fails after 5000 ms and leaves no child process.
- `PluginUiHostClient::isAlive` becomes false within 100 ms of a host exit.
- `PluginHost::stopUiHost` is idempotent and safe while a start is pending.

- [ ] **Step 1: Add the failing tests**

Add fault modes `editorCrash` and `editorHang` to `FaultPlugin::createEditor`. Register:

```cmake
foreach(ui_fault editor_crash editor_hang)
    add_test(NAME pluginrack_ui_host_fault_${ui_fault}
             COMMAND ${CMAKE_COMMAND} -E env
                     PLUGINRACK_TEST_FAULT=${ui_fault}
                     $<TARGET_FILE:pluginrack_app>
                     --test-ui-host-fault "${fault_plugin_bundle}")
    set_tests_properties(pluginrack_ui_host_fault_${ui_fault}
                         PROPERTIES TIMEOUT 60)
endforeach()
```

`--test-ui-host-fault` starts the host, waits for it to die or time out, asserts the app process is still alive, and exits 0.

Add a source test that `PluginHost::stopUiHost` appears in the insert removal path:

```cpp
TEST_CASE("removing an insert stops its UI host") {
    const auto body = functionBody(readSource("app/src/AudioEngine.cpp"),
                                   "void AudioEngine::removePlugin");
    CHECK(contains(body, "stopUiHost"));
}
```

- [ ] **Step 2: Run them and verify they fail**

Run: `ctest --test-dir build/dev -R pluginrack_ui_host_fault --output-on-failure` and `ctest --test-dir build/ci -R "removing an insert stops"`

Expected: FAIL.

- [ ] **Step 3: Implement bounded start, death watch and teardown**

`PluginUiHostClient::start` keeps the deadline at 5000 ms and calls `killAndReap` on timeout. A 100 ms watcher thread sets `alive = false` on exit and closes the editor window handle.

`PluginHost::stopUiHost` exchanges the client pointer with null, then closes and reaps it. Call it from `removePlugin`, `removeOutputPlugin`, and slot teardown, outside `stateLock`. Guard against a start still in flight with a generation counter.

When the DSP child latches failed (`PluginHost::noteChildMiss` sets `childFailed_` on the audio thread), the existing message-thread timer observes it and calls `stopUiHost` so the editor window closes; audio already passes dry through the child-miss path. Do not call `stopUiHost` from the audio thread.

The rack's editor bay closes when `hasRemoteEditor()` turns false and shows "Editor unavailable".

- [ ] **Step 4: Run them and verify they pass**

Run: `cmake --build build/dev --target pluginrack_app pluginrack_fault_plugin_VST3 && ctest --test-dir build/dev -R "pluginrack_ui_host_fault|pluginrack_child_fault" --output-on-failure` and `ctest --test-dir build/ci -R "removing an insert stops"`

Expected: PASS. Manual: remove a slot while its editor is opening; no orphan `PluginRack.exe` remains in Task Manager. Also kill the DSP child for an open editor and confirm the editor closes, audio passes dry, and the app stays alive.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginUiHostClient.cpp app/src/PluginHost.cpp app/src/AudioEngine.cpp tests/fault_plugin/FaultPlugin.cpp app/src/Main.cpp app/CMakeLists.txt tests/test_underrun_paths.cpp
git commit -m "fix(ui): bound and contain the plugin UI host"
```

---

## Phase 3: Child-only Default and Bounded Capture

### Task 11: Load new inserts without an app-side instance

**Files:**
- Modify: `app/src/AudioEngine.cpp`
- Modify: `app/src/PluginHost.h`
- Modify: `app/src/PluginHost.cpp`
- Test: `tests/test_underrun_paths.cpp`

**Interfaces:**
- Produces: private `AudioEngine::startChildInsert(const juce::File&, int uniqueId, double rate, int block, int timeoutMs, std::unique_ptr<PluginProcessHost>& out, juce::String& error)`.
- `addPluginAsync` and `addOutputPluginAsync` never call `PluginHost::instantiate` when `getChildProcessDsp()` is true.

- [ ] **Step 1: Write the failing source test**

```cpp
TEST_CASE("new inserts start on the child") {
    const auto body = functionBody(readSource("app/src/AudioEngine.cpp"),
                                   "void AudioEngine::addPluginAsync");
    CHECK(contains(body, "startChildInsert"));
    CHECK(contains(body, "adoptChildHost"));
    CHECK(contains(body, "getChildProcessDsp"));
}
```

- [ ] **Step 2: Run it and verify it fails**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "new inserts start on the child"`

Expected: FAIL.

- [ ] **Step 3: Move child startup to the worker and publish an adopted host**

In `addPluginAsync` and `addOutputPluginAsync`, the worker does scan, choose description, then `PluginProcessHost::start` and `waitReady`. Do not push state on the worker. Post one message back with `std::unique_ptr<PluginProcessHost>`. The message creates `InsertSlot`, calls `adoptChildHost` (which pushes state and the format, then publishes atomically), and installs it.

Keep the `--in-process-dsp` branch unchanged, including `PluginHost::instantiate` and `adopt`. When the child fails, still install the `InsertSlot` with its path and name, leave the host without a live renderer, surface the error, and let render pass dry. Do not create an in-process instance as a fallback.

- [ ] **Step 4: Run it and verify it passes**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "new inserts start on the child"` and `ctest --test-dir build/dev -R pluginrack_child_sidechain --output-on-failure`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/AudioEngine.cpp app/src/PluginHost.h app/src/PluginHost.cpp tests/test_underrun_paths.cpp
git commit -m "fix(plugin): load new inserts in the child first"
```

### Task 12: Restore scenes without an app-side instance

**Files:**
- Modify: `app/src/AudioEngineScene.cpp`
- Modify: `app/src/AudioEngine.h`
- Modify: `app/src/AudioEngine.cpp`
- Test: `tests/test_underrun_paths.cpp`

**Interfaces:**
- `loadNextPendingInsert` starts one child load on a worker and polls its result on the next timer tick; it never waits on the message thread.
- `loadNextPendingInsertBlocking` keeps the synchronous contract for `restoreScene` and diagnostics, using the same child-first handshake.
- Restore completion still fires after every pending insert resolves or fails. `restoreJob_->loading` holds the one in-flight result; `commitSceneRestore` runs only when `pending` and `loading` are both empty.
- The worker owns the child and a result object. It never captures `this`; abort sets `cancelled`, and a worker that finishes after abort kills its child instead of publishing.

- [ ] **Step 1: Write the failing source test**

```cpp
TEST_CASE("scene restore starts inserts on the child") {
    const auto file = readSource("app/src/AudioEngineScene.cpp");
    const auto body = functionBody(file, "bool AudioEngine::loadNextPendingInsert");
    CHECK(contains(body, "startChildInsert"));
    CHECK(contains(body, "getChildProcessDsp"));
    CHECK(contains(body, "loading"));
    const auto blocking = functionBody(file, "bool AudioEngine::loadNextPendingInsertBlocking");
    CHECK(contains(blocking, "startChildInsert"));
    CHECK(contains(blocking, "adoptPreparedChildHost"));
    CHECK(contains(blocking, "prepareToPlay"));
    CHECK_FALSE(contains(body, "loadPlugin"));
}
```

- [ ] **Step 2: Run it and verify it fails**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "scene restore starts"`

Expected: FAIL.

- [ ] **Step 3: Make the staged loader asynchronous**

Extend `AudioEngine::startChildInsert` with the saved state: after `waitReady`, push non-empty state with `setState`, then `prepare`, then query latency. New-insert callers pass an empty string. This is the only child handshake; it stays static and worker-only.

Add an `AsyncInsertLoad` result owned by `restoreJob_->loading`:
- `PendingInsertLoad load`
- `std::unique_ptr<PluginProcessHost> child`
- `int latencySamples`
- `juce::String error`
- `std::atomic<bool> done`, `std::atomic<bool> cancelled`

`loadNextPendingInsert` behaves as a small state machine:
1. If `loading` exists and `done` is false, return true: the timer tick has nothing else to do.
2. If `loading` is done, consume it on the message thread: on success set identity, `pluginHost.prepareToPlay(rate, buffer)`, call `adoptPreparedChildHost`, clear `savedPluginState`, store latency; on failure append the owner/plugin error and leave the saved state in place. Clear `loading`, bump `restoreDone_`, return true.
3. Otherwise pop one entry, create `AsyncInsertLoad`, store it in `loading`, and launch a worker that captures the shared result and `prepareAliveToken_`. The worker calls static `startChildInsert` with the saved state, checks `cancelled` and the alive token, kills the child and returns if either says stop, then publishes the result and sets `done`. It never calls `callAsync` and never touches `AudioEngine*`.

`loadNextPendingInsertBlocking` runs the same pop/start/adopt sequence synchronously for `restoreScene`. It does not build an app-side instance. `restoreScene` calls the blocking variant in its drain loop.

The `--in-process-dsp` branch keeps the synchronous `loadPlugin` path. `abortSceneRestore` sets `cancelled` on any in-flight result before resetting the job; the worker then reaps its child. No thread object lives in the job, so reset never joins or blocks.

- [ ] **Step 4: Run it and verify it passes**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "scene restore starts"` and `ctest --test-dir build/dev -R "pluginrack_child_fault" --output-on-failure`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/AudioEngineScene.cpp app/src/AudioEngine.h app/src/AudioEngine.cpp tests/test_underrun_paths.cpp
git commit -m "fix(scene): restore inserts through the child host"
```

### Task 13: Bound state capture and mark stale saves

**Files:**
- Modify: `core/include/pluginrack/Scene.h`
- Modify: `core/src/SceneCodec.cpp`
- Modify: `core/src/SceneValidator.cpp`
- Modify: `app/src/PluginHost.h`
- Modify: `app/src/PluginHost.cpp`
- Modify: `app/src/PluginProcessHost.h`
- Modify: `app/src/PluginProcessHost.cpp`
- Modify: `app/src/AudioEngineScene.cpp`
- Modify: `app/src/AudioEngine.h`
- Test: `tests/test_scene_codec.cpp`, `tests/test_scene_validator.cpp`, `tests/test_underrun_paths.cpp`

**Interfaces:**
- Produces: `PluginHost::StateCapture { juce::String base64; bool stale = false; bool unavailable = false; std::int64_t capturedAtMs = 0; }`.
- Produces: `PluginHost::StateCapture captureState() const`.
- Produces: `pluginrack::InsertSlot::pluginStateStale`, `pluginStateUnavailable`, `pluginStateCapturedAtMs`.
- Produces: `PluginProcessHost::lastKnownStateAtMs()`.
- `kSchemaVersion` becomes 19.

- [ ] **Step 1: Write the failing tests**

Add to `tests/test_scene_codec.cpp`:

```cpp
TEST_CASE("plugin state capture flags round-trip") {
    pluginrack::Scene scene;
    scene.channels.resize(1);
    scene.channels[0].inserts.resize(1);
    scene.channels[0].inserts[0].pluginState = "AAAA";
    scene.channels[0].inserts[0].pluginStateStale = true;
    scene.channels[0].inserts[0].pluginStateUnavailable = true;
    scene.channels[0].inserts[0].pluginStateCapturedAtMs = 1700000000000;
    const auto json = pluginrack::toJson(scene);
    const auto loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.scene.has_value());
    const auto& insert = loaded.scene->channels[0].inserts[0];
    CHECK(insert.pluginStateStale);
    CHECK(insert.pluginStateUnavailable);
    CHECK(insert.pluginStateCapturedAtMs == 1700000000000);
}

TEST_CASE("old scenes default the capture flags off") {
    pluginrack::Scene scene;
    scene.sampleRate = 48000;
    pluginrack::Channel channel;
    channel.id = 1;
    pluginrack::InsertSlot insert;
    insert.id = 1;
    insert.pluginState = "AAAA";
    channel.inserts.push_back(insert);
    scene.channels.push_back(channel);
    auto json = pluginrack::toJson(scene);
    const auto at = json.find("\"schemaVersion\":19");
    REQUIRE(at != std::string::npos);
    json.replace(at, std::string("\"schemaVersion\":19").size(), "\"schemaVersion\":18");
    const auto loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.scene.has_value());
    const auto& loadedInsert = loaded.scene->channels[0].inserts[0];
    CHECK_FALSE(loadedInsert.pluginStateStale);
    CHECK_FALSE(loadedInsert.pluginStateUnavailable);
    CHECK(loadedInsert.pluginStateCapturedAtMs == 0);
}
```

Add to `tests/test_underrun_paths.cpp`:

```cpp
TEST_CASE("scene save captures state with the bounded path") {
    const auto body = functionBody(readSource("app/src/AudioEngineScene.cpp"),
                                   "pluginrack::Scene AudioEngine::makeScene");
    CHECK(contains(body, "captureState"));
}
```

- [ ] **Step 2: Run them and verify they fail**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "plugin state capture|scene save captures"`

Expected: FAIL.

- [ ] **Step 3: Add the flag, the codec field and the capture result**

`Scene.h`: add `bool pluginStateStale = false;`, `bool pluginStateUnavailable = false;` and `std::int64_t pluginStateCapturedAtMs = 0;` to `InsertSlot`. Bump `kSchemaVersion` to 19.

`SceneCodec.cpp`: write `pluginStateStale` and `pluginStateUnavailable` only when true; write `pluginStateCapturedAtMs` only when nonzero. Read each with `value("...", false)` or `value("...", 0)`.

`SceneValidator.cpp`: no new range rule. The fields are booleans and a timestamp.

`PluginProcessHost` records `juce::Time::currentTimeMillis()` in `lastKnownStateAtMs_` every time it stores `lastKnownState_`, and exposes it under the same control lock.

`PluginHost::captureState` asks the child with `kChildControlTimeoutMs` (500 ms). On success it returns `stale = false`, `unavailable = false`, `capturedAtMs = now`. On timeout it returns `lastKnownState` with `stale = true`, `capturedAtMs = lastKnownStateAtMs()`; if that is empty, it returns `unavailable = true` with an empty base64. With no child (fallback flag), it keeps the in-process capture and documents that this path is not time-bounded.

`AudioEngineScene.cpp`: in all three capture loops in `makeScene` (`app/src/AudioEngineScene.cpp:231`, `:238`, `:245`), replace the `hasPlugin()` guard with `hasPlugin() || childHostEnabled()` and call `captureState()`. When `unavailable` is set, clear `pluginState`. Always assign the three flags and the timestamp. Log one warning per save when any slot is stale or unavailable.

- [ ] **Step 4: Run them and verify they pass**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "plugin state capture|scene save captures|scene"`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add core/include/pluginrack/Scene.h core/src/SceneCodec.cpp core/src/SceneValidator.cpp app/src/PluginHost.h app/src/PluginHost.cpp app/src/PluginProcessHost.h app/src/PluginProcessHost.cpp app/src/AudioEngineScene.cpp app/src/AudioEngine.h tests/test_scene_codec.cpp tests/test_scene_validator.cpp tests/test_underrun_paths.cpp
git commit -m "fix(scene): bound plugin state capture and mark stale saves"
```

### Task 14: Retire the in-process editor paths behind the flag

**Files:**
- Modify: `app/src/PluginHost.cpp`
- Modify: `app/src/PluginHost.h`
- Modify: `app/src/MainComponent.cpp`
- Modify: `docs/snapshot-open-items.md`
- Test: `tests/test_underrun_paths.cpp`

**Interfaces:**
- `PluginHost::showEditor` and `createEditorForDock` are used only when the slot has no child host (legacy `--in-process-dsp` or a diagnostic probe). A child-only slot opens its editor through `RackView`/`showEditorInBay`.
- `editorStateAsBase64` asks the remote UI host when a child host exists; the in-process instance is the fallback only when the slot has no child.
- `MainComponent` logs the fallback warning once when `--in-process-dsp` is active.

- [ ] **Step 1: Write the failing source test**

```cpp
TEST_CASE("the default editor path is remote") {
    const auto host = readSource("app/src/PluginHost.cpp");
    const auto show = functionBody(host, "void PluginHost::showEditor");
    CHECK(contains(show, "childHostEnabled"));
    CHECK(contains(show, "hasRemoteEditor"));
    const auto dock = functionBody(host, "juce::AudioProcessorEditor* PluginHost::createEditorForDock");
    CHECK(contains(dock, "childHostEnabled"));
    CHECK(contains(dock, "return nullptr"));
}
```

- [ ] **Step 2: Run it and verify it fails**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "default editor path is remote"`

Expected: FAIL.

- [ ] **Step 3: Gate the old paths**

`showEditor` returns immediately for a child-only slot: the rack's bay is the only editor surface, and the UI host refuses a show without a parent window. Guard with `childHostEnabled()` and `hasRemoteEditor()` so the legacy floating path cannot run. `createEditorForDock` returns null for a child-only slot for the same reason. `editorStateAsBase64` asks `PluginUiHostClient::stateAsBase64(500, error)` whenever a child host exists; it returns the remote result even when empty, and falls back to the in-process instance only when there is no child. Add a log line at startup when `--in-process-dsp` is active: plugin editors and DSP run in the app process, so a plugin fault can end the session.

Update `docs/snapshot-open-items.md` items for Add-VST freeze, side-chain demotion and unbounded capture with their new status.

- [ ] **Step 4: Run it and verify it passes**

Run: `cmake --build build/ci --target pluginrack_tests && ctest --test-dir build/ci -R "default editor path is remote"` and `ctest --test-dir build/dev -R "pluginrack_ui_host|pluginrack_child" --output-on-failure`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginHost.cpp app/src/PluginHost.h app/src/MainComponent.cpp docs/snapshot-open-items.md tests/test_underrun_paths.cpp
git commit -m "refactor(plugin): make the isolated editor the default path"
```

---

## Phase 4: Rendered-Audio CI Gate

### Task 15: Add a signal check and a three-scene render soak

**Files:**
- Modify: `tools/render_cli/main.cpp`
- Create: `tests/fixtures/soak-bus.json`
- Create: `tests/fixtures/soak-chain.json`
- Modify: `tools/CMakeLists.txt`
- Test: new ctest `pluginrack_render_soak_*`

**Interfaces:**
- Produces: `--require-signal` which exits 1 when any output is all-zero, contains a non-finite sample, or clips at the WAV writer.
- Produces: three ctest entries running 10 seconds each at 48 kHz.

- [ ] **Step 1: Write the failing test**

Add to `tools/CMakeLists.txt`:

```cmake
foreach(soak_scene unity-440 soak-bus soak-chain)
    add_test(NAME pluginrack_render_soak_${soak_scene}
             COMMAND $<TARGET_FILE:pluginrack-render>
                     "${CMAKE_SOURCE_DIR}/tests/fixtures/${soak_scene}.json"
                     "${CMAKE_BINARY_DIR}/soak/${soak_scene}"
                     --seconds 10
                     --tone 440
                     --require-signal)
    set_tests_properties(pluginrack_render_soak_${soak_scene}
                         PROPERTIES TIMEOUT 120)
endforeach()
```

Create the two new fixtures by cloning `tests/fixtures/unity-440.json`. Set `schemaVersion` to **19**: the bus keys are dropped below schema 9. `soak-bus` routes the channel through one bus. `soak-chain` adds one built-in chain item (EQ) with **id 0** (id 1 is rejected) to the channel's `chain`, and sets `eqEnabled`. Keep both at 48 kHz with one output, and make sure every output carries signal. The negative silence fixture can be a muted clone.

- [ ] **Step 2: Run it and verify it fails**

Run: `cmake --build build/ci --target pluginrack-render && ctest --test-dir build/ci -R pluginrack_render_soak --output-on-failure`

Expected: FAIL because `--require-signal` is unknown and the fixtures are missing.

- [ ] **Step 3: Implement the signal check**

In `render_cli/main.cpp`, add a `bool requireSignal = false` parsed from `--require-signal`. After collecting `buffers`, before writing each WAV:

```cpp
float peak = 0.0f;
bool finite = true;
for (const float sample : buffers[o]) {
    finite = finite && std::isfinite(sample);
    peak = std::max(peak, std::fabs(sample));
}
if (requireSignal && (!finite || peak <= 1e-6f || peak > 1.0f)) {
    std::cerr << "error: output \"" << scene.outputs[o].name
              << "\" is silent, non-finite, or clips\n";
    return 1;
}
```

- [ ] **Step 4: Run it and verify it passes**

Run: `cmake --build build/ci --target pluginrack-render && ctest --test-dir build/ci -R pluginrack_render_soak --output-on-failure`

Expected: PASS, three tests, each printing a nonzero peak.

- [ ] **Step 5: Commit**

```bash
git add tools/render_cli/main.cpp tools/CMakeLists.txt tests/fixtures/soak-bus.json tests/fixtures/soak-chain.json
git commit -m "test(ci): soak three scenes through the offline renderer"
```

### Task 16: Run the app UI fault tests in CI

**Files:**
- Modify: `.github/workflows/ci.yml`
- Modify: `README.md`
- Test: CI run

**Interfaces:**
- App CI job runs `ctest -R "pluginrack_ui_host|pluginrack_child"` after the existing fault step.

- [ ] **Step 1: Add the failing CI step**

In the app job, after the existing `pluginrack_child_fault` step:

```yaml
      - name: Isolated editor and side-chain containment
        run: >
          ctest --test-dir build/dev --output-on-failure
          -R "pluginrack_ui_host|pluginrack_child_sidechain|pluginrack_child_parameters"
```

- [ ] **Step 2: Push a branch and verify the step runs**

Run the workflow on a branch. Expected: the new step executes and fails if any UI host test is missing or red.

- [ ] **Step 3: Update the README test section**

Document the new diagnostics, `--require-signal`, and the three soak tests under the build and test section. Do not describe the UI host as a sandbox; it is process isolation only.

- [ ] **Step 4: Run the full CI command locally**

Run: `ctest --test-dir build/dev --output-on-failure -R "pluginrack_ui_host|pluginrack_child"` and `ctest --test-dir build/ci --output-on-failure`

Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add .github/workflows/ci.yml README.md
git commit -m "ci: gate isolated editors and rendered audio"
```

---

## Phase 5: Meter Lookup, Only If Measured

### Task 17: Profile the meter lookup and close or implement the index

**Files:**
- Modify only if the profile shows the scan: `core/include/pluginrack/Meters.h`, `core/src/Meters.cpp`
- Test: `tests/test_meters.cpp`

**Interfaces:**
- No public API change. If implemented, `MeterBank::findSlot` becomes a fixed table lookup keyed by strip id.

- [ ] **Step 1: Measure**

Build Release. Create a scene with 64 observed meters and render 60 seconds through `pluginrack-render`. Capture a profile of `MeterBank::advance` and `MeterBank::findSlot`.

- [ ] **Step 2: Decide**

If `findSlot` is below 1% of the render profile, write the measurement and the decision in the spec and commit only the doc change. Do not rewrite the lookup.

- [ ] **Step 3: Implement only when the profile justifies it**

If it is above 1%, add a `std::array<int, kMaxMeterSlots>` index from strip id to slot. Register under the existing message-thread rule, clear on removal, and keep the linear scan as the fallback for an unregistered id.

- [ ] **Step 4: Test the table**

Add to `tests/test_meters.cpp`:

```cpp
TEST_CASE("meter index resolves a registered strip") {
    MeterBank bank;
    bank.observeChannel(7, 0.25f);
    CHECK(bank.channelPeak(7) > 0.0f);
    CHECK(bank.channelPeak(8) == 0.0f);
}
```

- [ ] **Step 5: Commit**

```bash
git add docs/superpowers/specs/2026-12-07-stability-isolation-fixes-design.md core/include/pluginrack/Meters.h core/src/Meters.cpp tests/test_meters.cpp
git commit -m "perf(meters): index meter slots when the profile justifies it"
```

---

## Completion Gate

Before declaring the work done:

- `ctest --test-dir build/ci --output-on-failure` passes.
- `ctest --test-dir build/dev --output-on-failure` passes, including UI host, side-chain and child fault tests.
- A manual run with the fault plugin covers: add, editor open, editor crash, editor hang, side-chain key, scene save during a wedged child, and slot removal during editor start.
- `--in-process-dsp` still builds and runs, with the warning visible.
- No `PluginHost::instantiate` call remains in the default add or restore path.
- The spec's open items for Add-VST freeze, side-chain demotion and unbounded capture are updated or closed.



