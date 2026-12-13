# Device Loading & Strip Creation Speedup (Approach B) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Speed up channel/bus/output creation and audio device loading across PluginRack via lazy analyzer buffers, lock-minimized strip construction, dirty-view + incremental mixer UI updates, unified device enumeration, cached backend hints, parallel reloads, narrowed clock serialization, batched device-cache writes, and event-driven waits.

**Architecture:** Phase 1 optimizes the UI and engine strip-creation path (`AnalyzerTap`, `AudioEngine`, `ViewRouter`, `IoView`, `MixerComponent`) without changing scene schemas or audio-thread allocation guarantees. Phase 2 optimizes device discovery and opening (`DeviceTypePolicy`, `DeviceStream`, `AudioEngineDevices`) while preserving `DeviceOpenDeadline`, `DeviceThreading`, and single-client ASIO invariants.

**Tech Stack:** C++20, JUCE, MSVC x64 (`/W4 /WX /utf-8`), CMake + Ninja, Catch2 (`pluginrack_tests`, `pluginrack_app_tests`).

**Spec:** `docs/superpowers/specs/2026-12-13-device-loading-and-strip-creation-speedup-design.md`

## Global Constraints

- C++20 compiled with `/W4 /WX /utf-8` on MSVC x64 — zero warnings allowed.
- No scene JSON schema changes and no `DeviceCache::kSchemaVersion` change (`kSchemaVersion = 1`).
- Audio render thread must remain strictly allocation-free and wait-free (`AnalyzerTap::writeTap` uses try-lock only and never allocates).
- Preserve `DeviceOpenDeadline` timeouts, `DeviceThreading::runOnMessageThreadAndWait` teardown rules, and single-client ASIO ownership invariants.
- No speculative retry loops in `openWithPreferredType()` — still one `manager.initialise()` attempt per open.
- Core tests run via `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe`. App tests run via the app build (`pluginrack_app_tests`). Full app build & copy runs via `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1`.

## Review Focus

1. **Dangling strip references in hidden views:** `ChannelStrip` and `OutputStrip` hold `AudioEngine::Channel&` / `Output&` references; when a strip is removed or a scene is restored while `IoView` (or an inactive `IoView` tab) is hidden, clearing hidden boards when marking them dirty prevents dangling references on destruction or timer ticks. (Pinned in Task 3 & Task 4.)
2. **Stale drag-reorder `sourceIndex` after incremental strip removal:** Incremental removal shifts strip positions in `strips` / `outputStrips`, so drag-finish handlers must resolve `sourceIndex` dynamically by `id` rather than capturing a construction-time index. (Pinned in Task 4.)
3. **Explicit Reload bypassing cached backend hint:** `reloadDevicesAsync()` sets `modeCacheBypass_ = true`; the backend hint lookup must skip `deviceCache_` when `modeCacheBypass_` is true so an explicit reload re-probes the live backend order. (Pinned in Task 6.)
4. **Non-clock streams never promoted to Exclusive mode by a stale cache hint:** Even if `device-cache.json` recorded `"exclusive"` for an endpoint (when it was previously the clock), `deviceTypeOrderWithHint()` must refuse to promote Exclusive for `StreamRole::Input` or `StreamRole::Output`. (Pinned in Task 5.)
5. **Concurrent strip-cap race when constructing outside `stateLock`:** If two calls race near `kMaxChannels` / `kMaxOutputs` / `kMaxBuses`, the second call must re-check the cap inside `stateLock`, return `0`, and destroy its pre-built strip outside `stateLock`. (Pinned in Task 2.)

---

## Phase 1 — Channel / Bus / Output Creation & UI Rebuild Speedup

### Task 1: Lazy `AnalyzerTap` Buffer Allocation

**Files:**
- Modify: `app/src/AudioEngine.h:142-170`
- Modify: `app/src/AudioEngine.cpp:678-727`
- Create: `app/tests/test_analyzer_tap.cpp`
- Modify: `app/CMakeLists.txt:194-225` (register `tests/test_analyzer_tap.cpp` in `pluginrack_app_tests`)

**Interfaces:**
- Consumes: `analyzer::kFftSize` (`app/src/AnalyzerConfig.h`)
- Produces: `AudioEngine::AnalyzerTap` with default empty `pre`/`post` (`getNumSamples() == 0`), `void setMode(std::uint32_t newMode)` (UI thread; lazy-allocates & clears `pre`/`post` to `2 x kSamples` on first non-`kOff`), `writeTap(...) noexcept` (safe no-op if unallocated), `snapshot(...) const noexcept` (zero-fills `destL`/`destR` if unallocated).

- [ ] **Step 1: Write the failing test in `app/tests/test_analyzer_tap.cpp` and register it in `app/CMakeLists.txt`**

Add `tests/test_analyzer_tap.cpp` to `target_sources(pluginrack_app_tests PRIVATE ...)` in `app/CMakeLists.txt`, testing:
1. Default-constructed `AudioEngine::AnalyzerTap` has `pre.getNumSamples() == 0`, `post.getNumSamples() == 0`, and `mode.get() == AudioEngine::AnalyzerTap::kOff`.
2. Calling `writeTap(true, ...)` while `kOff` does not allocate (`pre.getNumSamples() == 0`) and does not crash.
3. Calling `snapshot(true, outL, outR, 64)` before activation zero-fills `outL` and `outR` (pre-filled with `99.0f` before the call).
4. Calling `setMode(AudioEngine::AnalyzerTap::kPost)` allocates `pre` and `post` to `2 x kSamples`, zeroes them, and subsequent `writeTap` + `snapshot` round-trips known sample values accurately.

- [ ] **Step 2: Build and run `pluginrack_app_tests` to verify the new test fails**

Run: `cmake --build build/app-tests --target pluginrack_app_tests --parallel && .\build\app-tests\app\pluginrack_app_tests.exe "[analyzer_tap]"` (configure `build/app-tests` with `-DPLUGINRACK_BUILD_APP_TESTS=ON` if not already configured).
Expected: FAIL because `AnalyzerTap` currently allocates `kSamples` in its member initializers.

- [ ] **Step 3: Implement lazy allocation in `AudioEngine::AnalyzerTap`**

In `app/src/AudioEngine.h`:
- Default-initialize `juce::AudioBuffer<float> pre;` and `juce::AudioBuffer<float> post;` (no `{ 2, kSamples }`).
- Default constructor `AnalyzerTap() = default;`.
- Declare `void setMode(std::uint32_t newMode);` (defined in `app/src/AudioEngine.cpp` or inline): when `newMode != kOff`, acquire `ringLock`, if `pre.getNumSamples() < kSamples` call `pre.setSize(2, kSamples, false, true, false)` and `post.setSize(2, kSamples, false, true, false)`, then release and store `mode.set(newMode)`. When `newMode == kOff`, store `mode.set(kOff)` without deallocating.

In `app/src/AudioEngine.cpp`:
- In `AnalyzerTap::writeTap`: after acquiring `ringLock`, check `const int total = ring.getNumSamples(); if (total < kSamples || frames <= 0) return;` before writing.
- In `AnalyzerTap::snapshot`: after acquiring `ringLock`, if `total <= 0`, zero-fill `destL` and `destR` for `maxFrames` (`if (maxFrames > 0) { std::fill_n(destL, maxFrames, 0.0f); std::fill_n(destR, maxFrames, 0.0f); }`) and return.

- [ ] **Step 4: Run `pluginrack_app_tests` to verify pass**

Run: `cmake --build build/app-tests --target pluginrack_app_tests --parallel && .\build\app-tests\app\pluginrack_app_tests.exe "[analyzer_tap]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/AudioEngine.h app/src/AudioEngine.cpp app/tests/test_analyzer_tap.cpp app/CMakeLists.txt
git commit -m "perf(audio): lazy-allocate AnalyzerTap ring buffers on first activation"
```

---

### Task 2: Construct `Channel`, `Output`, and `Bus` Outside `stateLock` & Return Created IDs

**Files:**
- Modify: `app/src/AudioEngine.h` (update `addChannel()` and `addOutput()` return types to `std::uint32_t`)
- Modify: `app/src/AudioEngine.cpp:1917-2025, 2627-2668`
- Create: `app/tests/test_strip_creation.cpp`
- Modify: `app/CMakeLists.txt` (register `tests/test_strip_creation.cpp` in `pluginrack_app_tests`)

**Interfaces:**
- Consumes: `AudioEngine::AnalyzerTap` (Task 1)
- Produces:
  - `std::uint32_t AudioEngine::addChannel()` (returns new channel ID, or `0` if opening devices or at `kMaxChannels`)
  - `std::uint32_t AudioEngine::addOutput()` (returns new output ID, or `0` if opening devices or at `kMaxOutputs`)
  - `std::uint32_t AudioEngine::addBus(const juce::String& name = {})` (returns new bus ID, or `0` if at `kMaxBuses`)

- [ ] **Step 1: Write the failing test in `app/tests/test_strip_creation.cpp` and register it in `app/CMakeLists.txt`**

Test:
1. `addChannel()`, `addOutput()`, and `addBus("FX")` each return a non-zero `std::uint32_t` ID matching the newly appended strip in `getChannels()` / `getOutputs()` / `getBuses()`.
2. Adding up to `pluginrack::kMaxChannels`, `pluginrack::kMaxOutputs`, and `pluginrack::kMaxBuses` succeeds, and one additional call past each cap returns `0` without growing the vector.
3. Newly created strips have `analyzerTap.pre.getNumSamples() == 0` (verifying Task 1 integration) and valid prepared `buffer` / `renderSteps`.

- [ ] **Step 2: Build and run `pluginrack_app_tests` to verify failure**

Run: `cmake --build build/app-tests --target pluginrack_app_tests --parallel`
Expected: Compile error because `addChannel()` and `addOutput()` currently return `void`.

- [ ] **Step 3: Refactor `addChannel()`, `addOutput()`, and `addBus()` to allocate & prepare outside `stateLock`**

In `app/src/AudioEngine.h` and `app/src/AudioEngine.cpp`:
- Change `addChannel()` and `addOutput()` to return `std::uint32_t` (`0` on early return).
- Before acquiring `stateLock`:
  1. Check `if (isOpeningDevices()) return 0;` (for `addChannel` and `addOutput`).
  2. Snapshot `sampleRate` and `blockSize` under a tiny lock (or atomics if already atomic; verify `currentSampleRate` / `currentBufferSize` access).
  3. Construct `std::unique_ptr<Channel>` / `Output` / `Bus` outside `stateLock`: allocate `buffer`, `preInsertTap`, `postFaderTap`, `outputTapRing`/`compensation` `DelayRing::prepare(pluginrack::kMaxTapDelaySamples + blockSize + 2)`, assign `defaultChain()`, and prepare `eq` and default effect processors at `sampleRate`.
- Inside `stateLock`:
  1. Re-check cap (`channels.size() >= kMaxChannels`, etc.). If full, unlock and let the `unique_ptr` destroy outside `stateLock`, returning `0`.
  2. If `currentBufferSize != blockSize` or `currentSampleRate != sampleRate`, resize/re-prepare to match live values.
  3. Assign `id`, `name`, `colourHue`, call `meters.observe...`, create default `Route`s, push into vector, call `rebuildRenderPlan(...)`, `refreshAllSideChainCachesLocked()`, `bumpStructureRevision()`.
  4. Return `id`.

- [ ] **Step 4: Build and run `pluginrack_app_tests` to verify pass**

Run: `cmake --build build/app-tests --target pluginrack_app_tests --parallel && .\build\app-tests\app\pluginrack_app_tests.exe "[strip_creation]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add app/src/AudioEngine.h app/src/AudioEngine.cpp app/tests/test_strip_creation.cpp app/CMakeLists.txt
git commit -m "perf(audio): construct strips outside stateLock and return created strip IDs"
```

---

### Task 3: Dirty-View Tracking in `ViewRouter` and `IoView`

**Files:**
- Modify: `app/src/MainComponent.h:85-155, 210-250`
- Modify: `app/src/MainComponent.cpp:458-505, 540-670, 2665-2675` (plus callers that mutate save files on disk)
- Modify: `app/src/IoView.h:17-63`
- Modify: `app/src/IoView.cpp:1-90`

**Interfaces:**
- Consumes: `MixerComponent::clearStrips()` (forward-declared or added in this task as a thin `strips.clear(); outputStrips.clear(); busStrips.clear();` helper in `MixerComponent.h`/`.cpp` if not yet present — add `clearStrips()` here so Task 3 compiles cleanly on its own).
- Produces:
  - `void MixerComponent::clearStrips()`
  - `void ViewRouter::refreshViews()` (marks `Rack`, `Patches`, `IO`, `Settings` dirty; clears hidden `IoView` boards; rebuilds only `currentView`)
  - `void ViewRouter::refreshSavesView()` (marks `Saves` dirty; rebuilds immediately only if `currentView == AppView::Saves`)
  - `void MainComponent::refreshViews(bool rebuildMixer = true)`

- [ ] **Step 1: Add `MixerComponent::clearStrips()` and per-tab dirty tracking in `IoView`**

In `app/src/MixerComponent.h` / `.cpp`:
- Add `void clearStrips();` that clears `strips`, `outputStrips`, `busStrips`, and resets drag insert indices.

In `app/src/IoView.h` / `.cpp`:
- Add `bool inputsDirty_ = true; bool outputsDirty_ = true; bool busesDirty_ = true;`.
- Add `void markDirtyAndClearHidden();` that marks all 3 tabs dirty and calls `clearStrips()` on all 3 boards (preventing dangling `Channel&` / `Output&` references when `IoView` is hidden during strip removal or scene restore).
- In `IoView::rebuild()`: mark all 3 tabs dirty, clear the two non-active boards (`clearStrips()`), rebuild only `currentTab`'s board, and clear that tab's dirty flag.
- In `IoView::selectTab(Tab tab)`: if the newly selected tab is dirty, rebuild that tab's board and clear its dirty flag.

- [ ] **Step 2: Add dirty-view bitmask in `ViewRouter` and `rebuildMixer` flag in `MainComponent::refreshViews`**

In `app/src/MainComponent.h` / `.cpp`:
- Add `std::uint32_t dirtyViews_ = 0x3Fu;` (6 views) and helpers `markViewDirty(AppView)`, `isViewDirty(AppView)`, `clearViewDirty(AppView)`.
- Update `ViewRouter::refreshViews()`:
  - Mark `Rack`, `Patches`, `IO`, and `Settings` dirty (do **not** mark `Saves` dirty).
  - If `currentView != AppView::IO`, call `ioView.markDirtyAndClearHidden()` so hidden I/O strips never hold dangling references.
  - Rebuild/refresh **only** `currentView` (and clear its dirty bit):
    - `Rack` -> `rackView.rebuild()`
    - `Patches` -> `patchesView.rebuild()`
    - `IO` -> `ioView.rebuild()`
    - `Settings` -> `settingsView.refresh()`
    - `Mixer` / `Saves` -> no-op here (`mixer` is handled by `MainComponent::refreshViews`; `Saves` by `refreshSavesView()`).
- Add `ViewRouter::refreshSavesView()`: mark `Saves` dirty; if `currentView == AppView::Saves`, call `savesView.rebuild()` and clear its dirty bit.
- Call `router.refreshSavesView()` from `MainComponent` save/autosave/snapshot write paths (where `SceneBridge` writes or deletes save files on disk — grep `SceneBridge::save` / `autosave` in `MainComponent.cpp`).
- Update `ViewRouter::setView(AppView view)`:
  - Always rebuild `Settings` on switch (live telemetry) or if dirty; for `Rack`, `Mixer`, `Patches`, `IO`, `Saves`, rebuild if `isViewDirty(view)` and clear its dirty bit.
- Update `MainComponent::refreshViews(bool rebuildMixer = true)`:
  - `router.releaseOrphanedEditor();`
  - `if (rebuildMixer) mixer.rebuild();`
  - `router.refreshViews();`

- [ ] **Step 3: Build app + app tests to verify clean compilation and no regressions**

Run: `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1` and `cmake --build build/app-tests --target pluginrack_app_tests --parallel && .\build\app-tests\app\pluginrack_app_tests.exe`
Expected: Zero warnings/errors, all tests PASS.

- [ ] **Step 4: Commit**

```bash
git add app/src/MixerComponent.h app/src/MixerComponent.cpp app/src/IoView.h app/src/IoView.cpp app/src/MainComponent.h app/src/MainComponent.cpp
git commit -m "perf(ui): lazily rebuild hidden views and clear hidden I/O boards on structure changes"
```

---

### Task 4: Incremental `MixerComponent` Strip Insertion & Removal

**Files:**
- Modify: `app/src/MixerComponent.h`
- Modify: `app/src/MixerComponent.cpp:1069-1135, 1387-1518`
- Modify: `app/src/MainComponent.cpp:650-665`

**Interfaces:**
- Consumes:
  - `std::uint32_t AudioEngine::addChannel()`, `addOutput()`, `addBus()` (Task 2)
  - `void MainComponent::refreshViews(bool rebuildMixer)` (Task 3)
- Produces:
  - `std::function<void()> MixerComponent::onStripStructureChanged` (notifies host that `MixerComponent` already updated itself incrementally, so host skips `mixer.rebuild()`)
  - `void MixerComponent::appendChannelStrip(std::uint32_t id)` / `removeChannelStrip(std::uint32_t id)`
  - `void MixerComponent::appendOutputStrip(std::uint32_t id)` / `removeOutputStrip(std::uint32_t id)`
  - `void MixerComponent::appendBusStrip(std::uint32_t id)` / `removeBusStrip(std::uint32_t id)`

- [ ] **Step 1: Extract single-strip factory helpers with dynamic drag-index lookup**

In `app/src/MixerComponent.h` / `.cpp`:
- Extract `ChannelStrip* createChannelStrip(AudioEngine::Channel& ch)`, `OutputStrip* createOutputStrip(AudioEngine::Output& out)`, and `OutputStrip* createBusStrip(AudioEngine::Bus& bus)` from `rebuildChannelStrips()`, `rebuildOutputStrips()`, `rebuildBusStrips()`.
- In `onDragHandleFinished` for both channel and output strips, resolve `sourceIndex` dynamically by scanning `strips` / `outputStrips` for `id` instead of capturing a stale `sourceIndex` at construction time.
- Have `rebuildChannelStrips()`, `rebuildOutputStrips()`, and `rebuildBusStrips()` call these single-strip factories.

- [ ] **Step 2: Implement incremental append/remove methods and wire `+ Ch` / `+ Bus` / `+ Out` & remove buttons**

In `app/src/MixerComponent.cpp`:
- `appendChannelStrip(id)`: if `sections_ == Both || InputsOnly`, look up the `Channel` by `id` in `audioEngine.getChannels()`, create & add it to `strips` and `stripContent`, call `resized()`.
- `removeChannelStrip(id)`: find matching `ChannelStrip` in `strips` by channel ID, call `strips.remove(idx)`, call `resized()`.
- `appendOutputStrip(id)`: if `sections_ == Both || OutputsOnly`, look up `Output` by `id`, create & add to `outputStrips` and `masterContent`; refresh routing chips in place on every existing `ChannelStrip` (`strip->rebuildRoutingButtons()`); call `resized()`.
- `removeOutputStrip(id)`: find matching `OutputStrip` in `outputStrips`, remove it, call `strip->rebuildRoutingButtons()` on all `strips`, call `resized()`.
- `appendBusStrip(id)` / `removeBusStrip(id)`: analogous for `busStrips` and `busContent`.
- Update `addChannelButton.onClick`, `addOutputButton.onClick`, `addBusButton.onClick`:
  - Call `const auto id = audioEngine.addChannel();` (or `addOutput()` / `addBus()`). If `id == 0`, return.
  - Call `appendChannelStrip(id)` (or `appendOutputStrip(id)` / `appendBusStrip(id)`).
  - Fire `onStripStructureChanged` if set, else `onStructureChanged`.
- Update `onRemoveRequested` in `createChannelStrip`, `createOutputStrip`, `createBusStrip`:
  - After `audioEngine.remove...` succeeds, call `removeChannelStrip(id)` / `removeOutputStrip(id)` / `removeBusStrip(id)` asynchronously or after releasing any self-owned callback safely (use `juce::MessageManager::callAsync` with `SafePointer<MixerComponent>` if the remove button lives inside the strip being destroyed, so the button click callback doesn't destroy `this` mid-stack — or check how `rebuild()` currently handles it and match its safety!).
  - Fire `onStripStructureChanged` if set, else `onStructureChanged`.

In `app/src/MainComponent.cpp`:
- Wire `mixer.onStripStructureChanged = [this] { refreshViews(/*rebuildMixer=*/false); };` (keep `mixer.onStructureChanged = [this] { refreshViews(/*rebuildMixer=*/true); };` for splits/reorders).

- [ ] **Step 3: Build app and run tests**

Run: `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1` and `.\build\app-tests\app\pluginrack_app_tests.exe`
Expected: Clean build, all tests PASS.

- [ ] **Step 4: Commit**

```bash
git add app/src/MixerComponent.h app/src/MixerComponent.cpp app/src/MainComponent.cpp
git commit -m "perf(ui): add and remove MixerComponent strips incrementally without double rebuild"
```

---

## Phase 2 — Device Loading Speedup

### Task 5: Policy-Safe Backend Hint Helper in `DeviceTypePolicy`

**Files:**
- Modify: `core/include/pluginrack/DeviceTypePolicy.h:60-110`
- Modify: `tests/test_device_type_policy.cpp`

**Interfaces:**
- Consumes: `pluginrack::deviceTypeOrder`, `pluginrack::DeviceTypeNames`
- Produces:
  - `std::string_view pluginrack::deviceTypeNameForCacheMode(std::string_view mode)` (`"asio"` -> `DeviceTypeNames::asio`, `"exclusive"` -> `DeviceTypeNames::exclusive`, `"shared_low_latency"` / `"low_latency"` -> `DeviceTypeNames::sharedLowLatency`, `"shared"` -> `DeviceTypeNames::shared`, else `{}`)
  - `std::vector<std::string_view> pluginrack::deviceTypeOrderWithHint(StreamRole role, bool preferExclusive, bool asioAvailable, std::string_view hintTypeName)`

- [ ] **Step 1: Write failing unit tests in `tests/test_device_type_policy.cpp`**

Add test cases verifying:
1. `deviceTypeOrderWithHint(Clock, false, true, DeviceTypeNames::shared)` moves `shared` to index 0 while preserving `asio`, `sharedLowLatency`, `exclusive` behind it in original order.
2. `deviceTypeOrderWithHint(Input, true, true, DeviceTypeNames::exclusive)` ignores the Exclusive hint (never promotes Exclusive for non-clock roles; returns standard order).
3. `deviceTypeOrderWithHint(Clock, false, false, DeviceTypeNames::asio)` ignores the ASIO hint when `asioAvailable == false`.
4. Empty or unknown hint returns the exact `deviceTypeOrder(...)` result.
5. `deviceTypeNameForCacheMode` maps `"asio"`, `"exclusive"`, `"shared"`, `"shared_low_latency"`, and returns empty for unknown strings.

- [ ] **Step 2: Build and run `pluginrack_tests` to verify failure**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[device_type_policy]"`
Expected: Compile error (`deviceTypeOrderWithHint` not defined).

- [ ] **Step 3: Implement `deviceTypeNameForCacheMode` and `deviceTypeOrderWithHint` in `core/include/pluginrack/DeviceTypePolicy.h`**

Compute `auto order = deviceTypeOrder(role, preferExclusive, asioAvailable);`. If `!hintTypeName.empty()`, find `hintTypeName` in `order`; if found at `it != order.begin()`, `std::rotate(order.begin(), it, it + 1);`. Return `order`.

- [ ] **Step 4: Build and run `pluginrack_tests` to verify pass**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[device_type_policy]"`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add core/include/pluginrack/DeviceTypePolicy.h tests/test_device_type_policy.cpp
git commit -m "feat(core): add policy-safe deviceTypeOrderWithHint helper"
```

---

### Task 6: Unified Single-Pass `DeviceEnumeration` & Cached Backend Hint in `openWithPreferredType()`

**Files:**
- Modify: `app/src/DeviceStream.h:19-30, 120-260` (add `DeviceEnumeration::preferredTypeFor` and optional `preferredBackendHint` parameter on `InputCapture::open` / `OutputPlayback::open`)
- Modify: `app/src/DeviceStream.cpp:489-545, 760-850`
- Modify: `app/src/AudioEngineDevices.cpp` (pass cached hint from `deviceCache_` unless `modeCacheBypass_` is set, falling back to `DeviceEnumeration::preferredTypeFor`)

**Interfaces:**
- Consumes: `pluginrack::deviceTypeOrderWithHint`, `pluginrack::deviceTypeNameForCacheMode` (Task 5)
- Produces:
  - `juce::String DeviceEnumeration::preferredTypeFor(bool wantInput, const juce::String& deviceName)`
  - Optional `const juce::String& preferredBackendHint = {}` on `InputCapture::open(...)` and `OutputPlayback::open(...)`

- [ ] **Step 1: Unify `DeviceEnumeration` into a single 5-second cached scan pass in `app/src/DeviceStream.cpp`**

Replace the separate `inputs` / `outputs` / `asio` caches with one `EnumerationSnapshot` struct guarded by one `juce::CriticalSection` and one `5000 ms` TTL:
- On cache miss/expiry, iterate each available `AudioIODeviceType` once (using the existing type creation list including ASIO when `JUCE_ASIO`), call `scanForDevices()` once per type, collect `inputs`, `outputs`, `asio` names, and record `inputBackendByName[name]` / `outputBackendByName[name]` (first type that reports the device, preserving existing precedence).
- Keep `DeviceEnumeration::inputs()`, `outputs()`, and `asioDevices()` returning the cached lists, and add `DeviceEnumeration::preferredTypeFor(bool wantInput, const juce::String& deviceName)` (reads the cached map without forcing a scan if empty).

- [ ] **Step 2: Use `deviceTypeOrderWithHint` in `openWithPreferredType()` and wire hints from `AudioEngineDevices.cpp`**

In `app/src/DeviceStream.cpp`:
- Add `const juce::String& preferredBackendHint = {}` to `openWithPreferredType(...)`, `InputCapture::open(...)`, and `OutputPlayback::open(...)`.
- Build `typeOrder` using `pluginrack::deviceTypeOrderWithHint(role, preferExclusive, asioAvailable(), preferredBackendHint.toStdString())`.
- On a miss in the hinted type, the loop naturally continues to the remaining types in `typeOrder` without any extra `manager.initialise()` call.

In `app/src/AudioEngineDevices.cpp`:
- Add a small helper `lookupBackendHint(const juce::String& endpoint, bool wantInput) const`:
  1. If `!modeCacheBypass_.load(std::memory_order_relaxed)`, look up `deviceCache_.lookupUsable(endpoint, nowMs)` under `deviceCacheLock_` and map `entry->mode` via `pluginrack::deviceTypeNameForCacheMode(...)`.
  2. Otherwise (or if empty), fall back to `DeviceEnumeration::preferredTypeFor(wantInput, endpoint)`.
- Pass the hint into `InputCapture::open(...)` and `OutputPlayback::open(...)` in `setChannelInputDeviceImpl` and `setOutputDeviceImpl`.

- [ ] **Step 3: Build app and run all core + app tests**

Run: `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1` and `.\build\app-tests\app\pluginrack_app_tests.exe`
Expected: Clean build, all tests PASS.

- [ ] **Step 4: Commit**

```bash
git add app/src/DeviceStream.h app/src/DeviceStream.cpp app/src/AudioEngineDevices.cpp
git commit -m "perf(audio): unify DeviceEnumeration scan pass and use cached backend hints on open"
```

---

### Task 7: Event-Driven Waits (`juce::WaitableEvent`) & Batched `device-cache.json` Writes

**Files:**
- Modify: `app/src/AudioEngine.h` (add `deviceCacheBatchDepth_`, `deviceCacheDirty_`, `flushDeviceCacheLocked()`, and `DeviceCacheBatchGuard`)
- Modify: `app/src/AudioEngineDevices.cpp:81-116, 1583-1617, 2226-2271, 2273-2415, 2458-2485`

**Interfaces:**
- Consumes: `AudioEngine::deviceCache_`, `deviceCacheLock_`
- Produces: RAII `AudioEngine::DeviceCacheBatchGuard` (used by `openAllDevicesPass` and `reloadDevicesAsync`, and available to Task 9).

- [ ] **Step 1: Implement `DeviceCacheBatchGuard` in `AudioEngine.h` and `AudioEngineDevices.cpp`**

- Add `int deviceCacheBatchDepth_ = 0;` and `bool deviceCacheDirty_ = false;` (protected by `deviceCacheLock_`).
- In `recordDeviceCapabilities(...)`: update `deviceCache_.put(...)` and set `deviceCacheDirty_ = true`. If `deviceCacheBatchDepth_ == 0`, call `flushDeviceCacheLocked()` immediately; otherwise defer the disk write.
- Add `DeviceCacheBatchGuard` RAII struct: constructor increments `deviceCacheBatchDepth_` under `deviceCacheLock_`; destructor decrements `deviceCacheBatchDepth_` and, if it reaches `0` and `deviceCacheDirty_` is true, calls `flushDeviceCacheLocked()`.
- Instantiate `DeviceCacheBatchGuard cacheBatch(*this);` at the top of `openAllDevicesPass()` and `reloadDevicesAsync()`'s worker lambda.

- [ ] **Step 2: Replace polling sleeps with `juce::WaitableEvent` in `runBoundedOpen()` and `settleProbes()`**

In `app/src/AudioEngineDevices.cpp`:
- In `runBoundedOpen()`: bundle `std::atomic<bool> done{false}` and `juce::WaitableEvent finished{true}` (manual-reset) in a shared state struct. Right after `done.store(true, std::memory_order_release)`, call `finished.signal()`. Replace `juce::Thread::sleep(10)` with `state->finished.wait(juce::jmin(50, remainingMs))`.
- In `openAllDevicesPass()`: add `juce::WaitableEvent finished{true};` to `Probe`, signal `probe->finished.signal()` right after `probe->done.store(true, std::memory_order_release)`, and replace `juce::Thread::sleep(20)` in `settleProbes` with `probe.finished.wait(juce::jmin(50, remainingMs))`.

- [ ] **Step 3: Build app and run all tests**

Run: `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1` and `.\build\app-tests\app\pluginrack_app_tests.exe`
Expected: Clean build, all tests PASS.

- [ ] **Step 4: Commit**

```bash
git add app/src/AudioEngine.h app/src/AudioEngineDevices.cpp
git commit -m "perf(audio): batch device-cache writes and use WaitableEvent for probe completion"
```

---

### Task 8: Narrow `serializeForClock` in `openAllDevicesPass()`

**Files:**
- Modify: `core/include/pluginrack/DeviceTypePolicy.h`
- Modify: `tests/test_device_type_policy.cpp`
- Modify: `app/src/AudioEngineDevices.cpp:2348-2520`

**Interfaces:**
- Consumes: `DeviceEnumeration::asioDevices()`
- Produces: `bool pluginrack::inputDependsOnClockPass(std::string_view inputName, std::string_view clockName, bool inputIsAsio, bool inputIsSystemDefault, bool anyAsioOutput, bool defaultMayBeAsio)`

- [ ] **Step 1: Write failing unit tests in `tests/test_device_type_policy.cpp`**

Test `inputDependsOnClockPass`:
1. Independent WASAPI mic (`inputIsAsio=false, inputIsSystemDefault=false, inputName != clockName`) returns `false` even when `anyAsioOutput=true` or another input shares the clock.
2. Input matching `clockName` returns `true`.
3. ASIO input (`inputIsAsio=true`) when `anyAsioOutput=true` or `defaultMayBeAsio=true` returns `true`.
4. `"System Default"` input (`inputIsSystemDefault=true`) when `defaultMayBeAsio=true` or `clockName` is `"System Default"` returns `true`.

- [ ] **Step 2: Build and run `pluginrack_tests` to verify failure**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[device_type_policy]"`
Expected: Compile error (`inputDependsOnClockPass` not defined).

- [ ] **Step 3: Implement `inputDependsOnClockPass` and partition `inputsWanted` in `openAllDevicesPass()`**

In `core/include/pluginrack/DeviceTypePolicy.h`:
- Implement `inputDependsOnClockPass(...)`: returns `true` if `(!clockName.empty() && inputName == clockName)` OR `((inputIsAsio || inputIsSystemDefault) && (anyAsioOutput || defaultMayBeAsio))`.

In `app/src/AudioEngineDevices.cpp` (`openAllDevicesPass()`):
- Partition `inputsWanted` into `independentInputs` and `dependentInputs` using `pluginrack::inputDependsOnClockPass(...)`.
- Launch `independentInputs` in parallel with the output probes immediately; launch `dependentInputs` after the output probes settle.
- Preserve result ordering/reporting and `summary` collection for all inputs.

- [ ] **Step 4: Build and run `pluginrack_tests`, `pluginrack_app_tests`, and app build**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe` and `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1`
Expected: All tests PASS, clean build.

- [ ] **Step 5: Commit**

```bash
git add core/include/pluginrack/DeviceTypePolicy.h tests/test_device_type_policy.cpp app/src/AudioEngineDevices.cpp
git commit -m "perf(audio): open independent WASAPI inputs in parallel with clock/ASIO outputs"
```

---

### Task 9: Deduplicate `setInputBufferSize()` & Parallelize `reloadDevicesAsync()`

**Files:**
- Modify: `app/src/AudioEngineDevices.cpp:1213-1243, 2214-2271`

**Interfaces:**
- Consumes: `AudioEngine::DeviceCacheBatchGuard` (Task 7), `pluginrack::inputDependsOnClockPass` (Task 8)
- Produces: Deduplicated `setInputBufferSize()` and parallelized `reloadDevicesAsync()`.

- [ ] **Step 1: Deduplicate `setInputBufferSize()` by `inputDeviceName`**

In `app/src/AudioEngineDevices.cpp`:
- Check how `setChannelInputDeviceImpl(..., /*forceReopen=*/true)` handles shared `InputCapture` instances across channels with the same `inputDeviceName` (verify whether reopening one channel updates sibling channels' `channel->input` or whether sibling channels share the `inputCaptures` map entry — if sibling channels hold `std::shared_ptr<InputCapture>` pointers, rebind sibling channels' `channel->input` to the newly opened capture under `stateLock` so they don't keep pointing to the retired capture!).
- Track a `juce::StringArray seenDevices` in both the forward loop and rollback loop of `setInputBufferSize()` so each unique hardware `inputDeviceName` is reopened only once.

- [ ] **Step 2: Parallelize `reloadDevicesAsync()` while preserving ASIO/clock serialization**

In `app/src/AudioEngineDevices.cpp`:
- Inside `reloadDevicesAsync()`'s worker lambda (already wrapped in `DeviceCacheBatchGuard` from Task 7):
  - If `devices.size() <= 1`, keep the direct single-device path (zero thread overhead).
  - If `devices.size() > 1`, split `devices` into outputs and inputs; classify inputs against outputs using `inputDependsOnClockPass(...)` (or serialize outputs if multiple ASIO outputs are present), launch independent probes in parallel threads with `COM` init (`CoInitializeEx(nullptr, COINIT_MULTITHREADED)`), `DeviceOpenDeadline`, and `juce::WaitableEvent` wait/join, then run dependent inputs after outputs settle.
  - Keep `beginDeviceOpen` / `endDeviceOpen` / `deviceOpenProgress_` / `failures` / `checkClockHealth()` / `modeCacheBypass_` semantics identical.

- [ ] **Step 3: Run full verification suite**

Run:
1. `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe`
2. `cmake --build build/app-tests --target pluginrack_app_tests --parallel && .\build\app-tests\app\pluginrack_app_tests.exe`
3. `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1`

Expected: All core tests PASS, all app tests PASS, `PluginRack.exe` builds cleanly with zero warnings.

- [ ] **Step 4: Commit**

```bash
git add app/src/AudioEngineDevices.cpp
git commit -m "perf(audio): deduplicate setInputBufferSize and parallelize reloadDevicesAsync"
```
