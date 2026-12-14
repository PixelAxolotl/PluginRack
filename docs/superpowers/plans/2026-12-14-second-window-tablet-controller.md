# Second Window Tablet Controller Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add one optional in-process second window that mirrors desktop views and controls the same live session, with audio owned only by main.

**Architecture:** One process, one `AudioEngine`. Main keeps `MainWindow` + `MainComponent`. Second is a new `SecondWindow : DocumentWindow` owning its own `MixerComponent` + `ViewRouter` + `ToolbarComponent` bound to the *same* `AudioEngine&` from main. Structure changes fan out to both routers; selection/view stay local; scene writes stay main-only.

**Tech Stack:** JUCE native desktop (MSVC x64), existing `AudioEngine`, `ViewRouter`, `MixerComponent`, `PropertiesFile` for layout.

**Spec:** `docs/superpowers/specs/2026-12-14-second-window-tablet-controller.md`

## Global Constraints

- Windows 10/11 x64 JUCE app, not a web surface (`PRODUCT.md:9-11`).
- One device clock for the whole app (`PRODUCT.md:41-42`). Second window never opens devices, never calls `setRenderActive`, never runs `DeviceStream::restoreOriginalEndpointFormats`.
- Real-time binding: audio thread must not allocate; UI reads meters via lock-free taps (`PRODUCT.md:52-53`).
- One GUI session per machine; helper switches stay outside the lock (`app/src/Main.cpp:327-364`).
- Scenes recall exactly including plugin state and routing (`PRODUCT.md:103-104`).

## Review Focus

- Same fader moved in both windows at once leaves a torn value or crashes: last write wins, no torn read, both windows converge on poll.
- Scene store pressed from second window overwrites a save: control is disabled and the write path refuses with a message.
- Closing second window stops audio or closes editors on main: main keeps rendering, main docked editor untouched.
- Second window opened twice creates two controllers fighting focus: open is idempotent, existing window is focused.
- Autosave fires from both windows and double-writes `last.json`: only main autosaves.

---

## Task 1: Second-window shell with main-only audio

**Files:**
- Modify: `app/src/Main.cpp:248-320` (add `SecondWindow`, menu entry, layout persist)
- Modify: `app/src/MainComponent.h:178-200` (expose `AudioEngine& engine()`, add `refreshAllViews()` fan-out hook)
- Test: `app/tests/test_second_window.cpp` (new, window-guard logic + single-open rule)

**Interfaces:**
- Consumes: `AudioEngine& MainComponent::engine()` (new accessor, returns `audioEngine`).
- Produces: `class SecondWindow` with `SecondWindow(AudioEngine& engine)`, `bool isMain() const { return false; }`, `void refreshViews()`; `MainComponent::openSecondWindow()`, `MainComponent::closeSecondWindow()`, `bool MainComponent::hasSecondWindow() const`; Window menu item plus toolbar pop-out button (idempotent open/focus), bounds persisted in `PropertiesFile`, `closeToTray` applies to main only.

- [ ] **Step 1: Write the failing test**

```cpp
TEST_CASE("second window is not-main and single-open") {
  SecondWindowPolicy p;
  CHECK(p.isMainWindow(false) == false);
  CHECK(p.canOpenSecond(false) == true);
  CHECK(p.canOpenSecond(true) == false);
}
```

- [ ] **Step 2: Run test to verify it fails**

Run: `cmake -B build/audit -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLUGINRACK_BUILD_APP=OFF && cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[second-window]"`
Expected: FAIL with "SecondWindowPolicy not defined"

- [ ] **Step 3: Implement `SecondWindowPolicy` + `SecondWindow` shell in `app/src/Main.cpp`**

Add minimal `SecondWindow : DocumentWindow` holding its own `MixerComponent` + `ViewRouter` on the shared `AudioEngine&`; title suffix " — Controller (not-main)", muted badge; `closeButtonPressed()` hides only itself; no `initialiseAudio`, no device restore.

- [ ] **Step 4: Run test to verify it passes**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[second-window]"`
Expected: PASS

- [ ] **Step 5: Commit**

```bash
git add app/src/Main.cpp app/src/MainComponent.h docs/superpowers/specs/2026-12-14-second-window-tablet-controller.md
git commit -m "feat: add in-process second window shell, main owns audio"
```

## Task 2: Dual-router view fan-out with local selection

**Files:**
- Modify: `app/src/MainComponent.h:95-176` (`ViewRouter` stays per-window; add `markOtherViewsDirty` reuse)
- Modify: `app/src/MainComponent.cpp:673-797` (wire `router.onStructureChanged` to refresh both routers)
- Test: extend `app/tests/test_second_window.cpp` (router dirty flags stay local)

**Interfaces:**
- Consumes: `SecondWindow::refreshViews()` from Task 1, `ViewRouter::refreshViews()`, `ViewRouter::setView(AppView)`.
- Produces: `MainComponent::refreshAllViews(bool rebuildMixer)` — refreshes main router + second router if open; selection callbacks (`onSelectionChanged`, `onDoubleClicked`) stay per-window and only call local `rackView.setSelectedChannel`.

- [ ] **Step 1: Write the failing test**

```cpp
TEST_CASE("selection stays local, structure fans out") {
  DualRouterSync s;
  s.structureChanged();
  CHECK(s.mainDirtyCleared() == true);
  CHECK(s.secondDirtyCleared() == true);
  CHECK(s.selectionMirrored() == false);
}
```

- [ ] **Step 2: Run test to verify it fails**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[second-window-sync]"`
Expected: FAIL with "DualRouterSync not defined"

- [ ] **Step 3: Implement `MainComponent::refreshAllViews` in `app/src/MainComponent.cpp`**

Replace direct `refreshViews()` calls on structure paths used by both windows with fan-out to main + second router; keep `rackView.setSelectedChannel`, `focusedInsertId`, `currentView` as members of each window's own views (no sharing). Reuse existing `markOtherViewsDirty` / `releaseOrphanedEditor` order so hidden boards never hold dangling strip refs.

- [ ] **Step 4: Run test to verify it passes**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[second-window-sync]"`
Expected: PASS

- [ ] **Step 5: Commit**

```bash
git add app/src/MainComponent.cpp app/src/MainComponent.h
git commit -m "feat: fan out structure changes to both windows, keep selection local"
```

## Task 3: Scene recall-only guard on controller

**Files:**
- Modify: `app/src/MainComponent.h:202-240` (guard entry points `recallSceneAt`, `writeActiveDocument`, `captureSnapshot`)
- Modify: `app/src/MainComponent.cpp` (toolbar wiring; disable Save/Snapshot/scene-store on second toolbar)
- Test: extend `app/tests/test_second_window.cpp` (write refused from second)

**Interfaces:**
- Consumes: `bool isMainWindow` from Task 1.
- Produces: `bool MainComponent::canWriteFrom(bool isMain)` — `true` only for main; `bool canAutosaveFrom(bool isMain)` — `true` only for main (`pollSceneChanges`/`autosaveIfChanged` run on main `MainComponent` timer only); second toolbar Save/Snapshot disabled with tooltip "Scenes save on the main window"; `recallSceneAt` stays enabled on both.

- [ ] **Step 1: Write the failing test**

```cpp
TEST_CASE("controller cannot overwrite saves") {
  CHECK(canWriteFrom(true) == true);
  CHECK(canWriteFrom(false) == false);
  CHECK(canAutosaveFrom(false) == false);
}
```

- [ ] **Step 2: Run test to verify it fails**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[second-window-guard]"`
Expected: FAIL with "canWriteFrom not defined"

- [ ] **Step 3: Implement `canWriteFrom` and wire second toolbar in `app/src/MainComponent.cpp`**

Second window's `onSave`, `onSnapshot`, `onSaveLoaded` rename/delete, `onSetDefaultSceneRequested`, `onRename/Duplicate/MoveSceneRequested` return `"Scenes save on the main window."` without touching the engine or files. Scene recall path (`onSceneSelected`, `onRecallSceneRequested`) stays shared.

- [ ] **Step 4: Run test to verify it passes**

Run: `cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe "[second-window-guard]"`
Expected: PASS

- [ ] **Step 5: Commit**

```bash
git add app/src/MainComponent.cpp app/src/MainComponent.h
git commit -m "feat: controller recalls scenes but cannot overwrite saves"
```

## Task 4: Build and two-window verification

**Files:**
- Modify: none (verification only)
- Test: manual checklist + existing suites

**Interfaces:**
- Consumes: Tasks 1-3 deliverables.
- Produces: passing suites + manual two-window sign-off in plan PR.

- [ ] **Step 1: Run core suites**

Run: `cmake -B build/audit -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLUGINRACK_BUILD_APP=OFF && cmake --build build/audit --parallel && .\build\audit\tests\pluginrack_tests.exe`
Expected: all passing (baseline 570 cases per `docs/superpowers/HANDOFF.md:31-34`)

- [ ] **Step 2: Build the app**

Run: `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1`
Expected: `PluginRack.exe` builds and copies to repo root, no new warnings on touched files

- [ ] **Step 3: Manual two-window check**

Open app, Window menu → Controller, move fader/mute/solo in each window (other follows), recall scene from second (works), confirm Save/Snapshot disabled on second, close second (audio continues), close main (app quits). Record result in PR.

- [ ] **Step 4: Commit verification notes**

```bash
git add docs/superpowers/plans/2026-12-14-second-window-tablet-controller.md
git commit -m "docs: verify second-window controller build and checks"
```
