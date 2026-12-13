# Device Loading & Channel/Bus/Output Creation Speedup (Approach B)

**Date:** 2026-12-13
**Scope:** Full speedup across strip creation (UI + engine allocation/locking) and audio device enumeration/opening/reloading, including incremental `MixerComponent` strip updates and cached backend hints in `DeviceStream::openWithPreferredType()`.

---

## Goals & Non-Goals

### Goals
1. Make `+ Ch`, `+ Bus`, and `+ Out` (and strip removal) feel instantaneous even on large mixers, without blocking the audio thread or closing open floating effect windows / resetting scroll position.
2. Cut cold and warm audio device startup, buffer-size changes, and device reloads by eliminating redundant backend scans, sequential reloads, overly broad clock serialization, per-endpoint disk writes, and polling sleeps.

### Non-Goals
- No changes to the scene JSON schema or `DeviceCache` schema version (`kSchemaVersion = 1`).
- No changes to `DeviceOpenDeadline` timeouts, `DeviceThreading` message-thread teardown rules, or single-client ASIO ownership invariants.
- No speculative fallback loops in `openWithPreferredType()`: if a device open fails, it still fails cleanly without retrying every backend.

---

## Phase 1 — Channel / Bus / Output Creation & UI Rebuild Speedup

### 1.1 Dirty-View Tracking in `ViewRouter`
**Current problem:** `MainComponent::refreshViews()` calls `router.refreshViews()`, which unconditionally rebuilds all 5 views (`RackView`, `PatchesView`, `IoView`, `SavesView`, `SettingsView`) even when they are hidden. On every `+ Ch` / `+ Bus` / `+ Out` click:
- `IoView::rebuild()` tears down and recreates all 3 `MixerComponent` boards (`inputsBoard`, `outputsBoard`, `busesBoard`).
- `SavesView::rebuild()` reads and JSON-parses every save file on disk on the message thread.
- `SettingsView::refresh()` calls `audioEngine.getAsioDeviceNames()`, which can block the message thread for a synchronous ASIO driver scan whenever the 5-second cache expires.

**Design:**
- Track a per-view dirty bitmask in `ViewRouter` (`dirtyViews_`, covering `Rack`, `Mixer`, `Patches`, `IO`, `Saves`, `Settings`).
- Split `ViewRouter::refreshViews()` into:
  - `refreshStructureViews()` (default for mixer/rack/engine structure changes): marks `Rack`, `Patches`, `IO`, and `Settings` dirty (not `Saves`, since mixer strip changes do not modify save files on disk), and immediately refreshes **only** `currentView` if it is marked dirty.
  - `refreshSavesView()` (called only when saves/autosaves/scene files actually change): marks `Saves` dirty and rebuilds it only if `currentView == AppView::Saves`.
- In `ViewRouter::setView(AppView view)`: rebuild/refresh the target view if it is dirty (or always for `Settings` live telemetry), then clear its dirty bit.
- Inside `IoView`: track dirty flags per tab (`Inputs`, `Outputs`, `Buses`) so `IoView::rebuild()` only rebuilds the active tab immediately and defers hidden tabs until `selectTab()`.

### 1.2 Incremental `MixerComponent` Strip Insertion & Removal (No Double Rebuild)
**Current problem:**
- Clicking `+ Ch`, `+ Bus`, or `+ Out` in `MixerComponent` calls `rebuild()` (tearing down every strip on the board), then fires `onStructureChanged` -> `MainComponent::refreshViews()` -> `mixer.rebuild()` a **second** time.
- Rebuilding the whole board destroys and recreates every `ChannelStrip` and `OutputStrip`, resetting scroll position and closing open floating effect windows on untouched strips.

**Design:**
- Have `AudioEngine::addChannel()`, `addOutput()`, and `addBus()` return the newly created strip's `std::uint32_t` ID (`0` on refusal/cap).
- Add helper methods on `MixerComponent`:
  - `appendChannelStrip(std::uint32_t id)` / `removeChannelStrip(std::uint32_t id)`
  - `appendOutputStrip(std::uint32_t id)` / `removeOutputStrip(std::uint32_t id)`
  - `appendBusStrip(std::uint32_t id)` / `removeBusStrip(std::uint32_t id)`
  - Extract strip construction + callback wiring from `rebuildChannelStrips()`, `rebuildOutputStrips()`, `rebuildBusStrips()` into single-strip factories (`createChannelStrip()`, `createOutputStrip()`, `createBusStrip()`).
  - For drag-reorder (`sourceIndex`), look up the strip's current index dynamically from `strips` / `outputStrips` by `id` at drag-finish time instead of capturing a stale `sourceIndex` at construction time.
  - When an output strip is added or removed, call `strip->rebuildRoutingButtons()` in place on existing `ChannelStrip`s (matching the existing `onRenamed` pattern) so routing chips stay in sync without destroying channel strips.
- Eliminate the double rebuild:
  - When `MixerComponent` itself handles `+ Ch`, `+ Bus`, `+ Out`, or strip removal incrementally, it notifies `MainComponent` via a callback (e.g. `onStripStructureChanged` or passing a `rebuildMixer = false` flag to `refreshViews(bool rebuildMixer = true)`) so `MainComponent` releases orphaned editors and marks/refreshes other views **without** tearing down `mixer` again.
  - Full `mixer.rebuild()` remains available for scene loads, channel splits, and drag-reorders.

### 1.3 Construct Strips Outside `stateLock`
**Current problem:** `AudioEngine::addChannel()`, `addOutput()`, and `addBus()` allocate buffers (`AudioBuffer`, `DelayRing::prepare(16384 + block + 2)` ~135 KB) and initialize DSP objects (`EqEngine`, `DynamicsEffect`, `MultibandEffect`, `DeEsserEffect`, `LimiterEffect`, `FeedbackSuppressorEffect`) while holding `stateLock`, stalling the audio render thread.

**Design:**
- Snapshot `currentSampleRate` and `currentBufferSize` (via atomics or a brief lock), check `isOpeningDevices()`, and construct + prepare the `std::unique_ptr<Channel>` / `Output` / `Bus` **before** acquiring `stateLock`.
- Acquire `stateLock` only to:
  1. Re-check the strip cap (`kMaxChannels` / `kMaxOutputs` / `kMaxBuses`).
  2. Assign the strip ID and default name/colour if needed, and if `currentBufferSize` changed concurrently, resize the small block buffers.
  3. Insert the strip into `channels` / `outputs` / `buses`, rebuild the strip's render plan, refresh latency alignment, and bump `structureRevision`.
- If the cap was hit concurrently, destroy the unused `unique_ptr` after releasing `stateLock`.

### 1.4 Lazy `AnalyzerTap` Buffer Allocation
**Current problem:** Every `Channel`, `Output`, and `Bus` contains 7 `AnalyzerTap` members (`analyzerTap`, `eqTap`, `dynamicsTap`, `multibandTap`, `deEsserTap`, `limiterTap`, `feedbackTap`). Each `AnalyzerTap` eagerly allocates and zeroes two `2 × 8192` float buffers (~128 KB × 7 = **~896 KB** per strip) even when no spectrum window is ever opened.

**Design:**
- Default-construct `AnalyzerTap` with empty `pre` and `post` buffers (`0 × 0`, zero heap allocation) and `mode == kOff`.
- In `AnalyzerTap::setMode(std::uint32_t newMode)` (always called on the message/UI thread):
  - If `newMode != kOff` and `pre.getNumSamples() < kSamples`:
    - Allocate and zero `pre` (`2 × kSamples`) and `post` (`2 × kSamples`) under `ringLock` **before** storing `mode.set(newMode)`.
  - Store `mode.set(newMode)` with release semantics (or under `ringLock` before releasing, then atomic store).
- In `AnalyzerTap::writeTap(...)` (audio thread, strictly allocation-free):
  - Fast-path check: if `mode.get() == kOff`, return immediately (already the case).
  - Under `ringLock` try-lock: guard `if (buf.getNumSamples() < kSamples) return;` so it can never touch an unallocated buffer even under races.
- In `AnalyzerTap::snapshot(...)` (UI thread):
  - Under `ringLock`: if `buf.getNumSamples() < kSamples`, zero-fill `destL`/`destR` and return.
- Note: `setMode` drops `noexcept` since lazy allocation may allocate on first activation (UI thread only). `writeTap` and `snapshot` remain `noexcept` and allocation-free.

---

## Phase 2 — Device Loading Speedup

### 2.1 Unified Single-Pass `DeviceEnumeration`
**Current problem:** `DeviceEnumeration::inputs()`, `outputs()`, and `asioDevices()` each scan `AudioIODeviceType` backends independently with separate 5-second caches. Startup and `refreshDeviceAvailability()` call `inputs()` and `outputs()` back-to-back, doubling WASAPI/DirectSound/ASIO scans.

**Design:**
- Replace the separate `inputs` / `outputs` / `asio` caches in `DeviceStream.cpp` with a single snapshot struct (`inputs`, `outputs`, `asio`, `endpointBackends`, `scannedAtMs`) protected by one lock and one 5-second TTL.
- In a single scan pass, iterate each available `AudioIODeviceType` once, call `scanForDevices()` once, and collect both `getDeviceNames(true)` (inputs) and `getDeviceNames(false)` (outputs), plus ASIO names when scanning `ASIO`.
- Record a lightweight in-memory map of `(wantInput, deviceName) -> first matching typeName` during the scan (respecting backend precedence) so warm enumeration already knows which backend owns each endpoint.
- Keep `DeviceEnumeration::inputs()`, `outputs()`, and `asioDevices()` signatures unchanged so callers require no signature churn.

### 2.2 Cached Backend Hint in `openWithPreferredType()`
**Current problem:** Each `InputCapture` and `OutputPlayback` owns its own `juce::AudioDeviceManager`. In `openWithPreferredType()`, `ensureTypeRegistered()` instantiates and runs `scanForDevices()` for every backend in `typeOrder` until it finds `preferredDeviceName`. On warm opens (or multi-strip startup), this repeatedly scans backends that don't contain the endpoint.

**Design:**
- Extend `openWithPreferredType()` (and `InputCapture::open` / `OutputPlayback::open`) with an optional `preferredBackendHint` (`juce::String`, empty by default).
- Sources for the hint (checked in order):
  1. `DeviceCache` fresh entry's `mode` mapped to a `DeviceTypeNames` string (only if that type is allowed by `deviceTypeOrder(role, preferExclusive, asioAvailable)` — preserving the policy that non-clock streams never use Exclusive mode and `preferExclusive` / ASIO policy is respected).
  2. Otherwise, the in-memory `DeviceEnumeration` snapshot's backend hint if present and allowed by `typeOrder`.
- When a valid hint is present and appears in `typeOrder`, move that `typeName` to the front of `typeOrder` (keeping the rest of `typeOrder` behind it).
- `openWithPreferredType()` registers and checks the hinted type first:
  - **Hit:** endpoint is found on the first `ensureTypeRegistered()` call — skips creating and scanning all other `AudioIODeviceType`s.
  - **Miss (device moved or cache stale):** naturally falls through to the remaining types in `typeOrder` with zero extra open attempts (still only one actual `manager.initialise()` call).

### 2.3 Deduplicated `setInputBufferSize()` & Parallel `reloadDevicesAsync()`
**Current problem:**
- `setInputBufferSize()` loops over every channel and calls `setChannelInputDeviceImpl(..., /*forceReopen=*/true)` without deduplicating by `inputDeviceName`. Four channels sharing one interface reopen the same hardware device 4 times sequentially.
- `reloadDevicesAsync()` loops over outputs and inputs sequentially on one worker thread instead of opening independent devices in parallel like `openAllDevicesPass()`.

**Design:**
- In `setInputBufferSize()`: deduplicate active channels by `inputDeviceName` (preserving the first channel ID per unique device name or reusing the shared capture reopen path). Since channels sharing an `inputDeviceName` share or reopen the same capture endpoint, only reopen each unique hardware input once (and update any sibling channels' references cleanly if they don't already share the capture instance—verify sharing semantics during implementation).
- In `reloadDevicesAsync()`: reuse the same bounded parallel probe helper (`runProbesParallel` / `settleProbes`) used by `openAllDevicesPass()`, keeping single-client ASIO outputs/inputs serialized when required and opening independent WASAPI endpoints concurrently.

### 2.4 Narrow `serializeForClock` in `openAllDevicesPass()`
**Current problem:** In `openAllDevicesPass()`, if *any* input shares the clock endpoint or *any* output is ASIO, `serializeForClock` becomes `true` globally and delays **all** input opens until **all** output opens complete.

**Design:**
- Replace the single global `serializeForClock` boolean with per-input dependency classification:
  - **Dependent inputs:** inputs that share the clock endpoint name (or any ASIO input when an ASIO output is opening, or when duplex ASIO is active). These wait for the clock/ASIO output pass to finish before starting.
  - **Independent inputs:** non-ASIO WASAPI inputs whose endpoint does not match the clock endpoint. These launch in parallel with the output probes immediately.
- Preserves the single-client ASIO and clock-endpoint serialization invariants while eliminating unnecessary serial waiting for unrelated microphones/loopbacks.

### 2.5 Batch `device-cache.json` Writes & Replace Polling Sleeps with `juce::WaitableEvent`
**Current problem:**
- `recordDeviceCapabilities()` writes `device-cache.json` to disk inside `deviceCacheLock_` once per endpoint during parallel startup, causing lock contention and N redundant JSON serializations + file writes.
- `runBoundedOpen()` sleeps in 10 ms increments (`Thread::sleep(10)`) and `settleProbes()` sleeps in 20 ms increments (`Thread::sleep(20)`) while polling `done.load()`.

**Design:**
- **Batched cache persistence:**
  - Add a scoped batch counter / RAII guard (`DeviceCacheBatchGuard` on `AudioEngine`) used by `openAllDevicesPass()` and `reloadDevicesAsync()`.
  - While a batch is active, `recordDeviceCapabilities()` updates `deviceCache_` in memory under `deviceCacheLock_` and sets `deviceCacheDirty_ = true` without writing to disk.
  - When the outermost batch guard exits (and `deviceCacheDirty_` is true), flush `deviceCache_.saveToFile(...)` **once**.
  - Outside a batch (single ad-hoc device change from the UI), `recordDeviceCapabilities()` flushes immediately as before.
- **Event-driven completion waits:**
  - Add a `juce::WaitableEvent` to `runBoundedOpen()`'s shared state and to `settleProbes()` (shared across the probe batch; each probe signals it right after setting `done.store(true, std::memory_order_release)`).
  - Replace `Thread::sleep(10)` / `Thread::sleep(20)` with `event.wait(sliceMs)` (capped to remaining deadline / `shouldExit` check interval, e.g. 50 ms), so completion wakes the supervisor immediately in <1 ms instead of waiting out the rest of a 10–20 ms sleep slice.

---

## Verification & Testing Plan

1. **Core & App Unit Tests (`pluginrack_tests`, `pluginrack_app_tests`):**
   - Add unit tests for `AnalyzerTap` lazy allocation: default-constructed tap has zero allocated samples, `writeTap` and `snapshot` are safe when `kOff`, `setMode(kPost)` allocates and subsequent `writeTap`/`snapshot` round-trip audio accurately.
   - Add unit tests for `DeviceTypePolicy` / hint reordering: cached backend hint moves to front **only** when allowed by `deviceTypeOrder()`, never promoting `Exclusive` for non-clock roles, and preserving all fallback types on a miss.
   - Add unit tests for `DeviceCache` batching behavior (dirty flag flushed once on batch exit, immediate flush outside batch).
   - Add unit tests for `ViewRouter` dirty-view logic (if testable headlessly) and `AudioEngine::addChannel`/`addBus`/`addOutput` returning valid IDs and respecting caps.
   - Run full `pluginrack_tests` and `pluginrack_app_tests` suites to verify zero regressions in `test_device_threading`, `test_device_type_policy`, `test_device_cache`, `test_device_open_gate`, `test_staged_commit`, `test_scene_guards`, etc.
2. **Build & Manual Verification:**
   - Build via `.\tools\build-and-copy.ps1`.
   - Manually verify in `PluginRack.exe`:
     - Rapidly clicking `+ Ch`, `+ Bus`, `+ Out` and removing strips keeps scroll position and open effect windows intact, with no UI hitch.
     - Switching to `I/O`, `Rack`, `Patches`, `Saves`, `Settings` after adding strips reflects the new strips immediately.
     - Cold and warm device startup, buffer-size change with shared input channels, and "Reload devices" complete cleanly without ASIO/WASAPI errors.
