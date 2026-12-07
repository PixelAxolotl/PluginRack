# Stability and isolation fixes design

Date: 2026-12-07
Status: awaiting approval
Scope: PluginRack app (`app/`), core IPC layout (`app/src/PluginHostIpc.h`), tests, CI

## Context

A December 2026 reliability review found three fault-containment gaps and two smaller gaps. Verified against `e445a7f`:

1. The app still creates every plugin instance in-process on the message thread (`app/src/AudioEngine.cpp:1893`, `:2584`). Scan runs out of process, but instance creation does not. A plugin that hangs while loading freezes the GUI.
2. Side-chained inserts demote to in-process rendering because the IPC block is stereo only (`app/src/PluginHostIpc.h:46`, `app/src/PluginHost.h:165-170`). A crash in that plugin ends the app.
3. Exit and autosave capture call `getStateInformation` for in-process slots with no timeout (`app/src/PluginHost.cpp:359`, `:665`). A wedged plugin blocks shutdown.
4. CI runs fault tests but no rendered-audio soak. `tools/render_cli` exists and is not exercised.
5. `MeterBank::findSlot` is a linear scan over 64 slots (`core/src/Meters.cpp:142-160`). It is only a candidate fix after measurement.

The user chose full isolation over a probe-only guard. The app should stop running third-party plugin code in its own process for normal operation.

## Intent

Make child-process hosting the only normal rendering path, including side-chained inserts, and move plugin editors out of the app process. The app keeps ownership of routing, scenes and devices. Plugin code runs only in disposable processes.

## Goals

- App message thread never calls `createPluginInstance`, `createEditor`, `getStateInformation` or plugin `processBlock` on a third-party VST3.
- Side-chained inserts render in the child with main and key audio over IPC.
- Save, autosave and exit complete within a fixed bound even when a plugin is wedged.
- Editor crash or hang leaves audio running.
- CI renders real fixture scenes for several seconds on every push.
- No changes to scene JSON semantics.

## Non-goals

- AppContainer or sandbox hardening. Process isolation only, as today.
- VST2, AU, macOS or Linux support.
- New third-party dependencies.
- A general plugin automation system.
- Retiring `--in-process-dsp` immediately.

## Anti-goals

- Audio-thread blocking, allocation, or new locks.
- Silent fallback to in-process rendering when a child fails.
- Losing saved plugin state because a save deadline expired; mark it unavailable instead.
- Two processes writing the DSP child's parameter ring.

## Constraints

- Windows x64, MSVC C++20, JUCE 9.0.4 (AGPL-3.0), VST3 SDK 3.8.1.
- Audio thread rules from `AGENTS.md`: no allocation, no blocking, bounded try-locks.
- Control channel is one request in flight at a time (`app/src/PluginIpcLayout.h:144-188`).
- Shared mapping sizes are pagefile-backed; keep growth modest.
- Existing scene files must load unchanged.

## Approaches considered

1. **Probe then create.** Keep in-process creation, but instantiate once in a throwaway child with a timeout first. Small, but a plugin that passes the probe can still hang later, and editors still run in-process.
2. **Keep demotion, document it.** No work, but leaves the crash path and blocks child-default claims.
3. **Full isolation.** Child renders, a separate UI process owns editors, app owns neither instance. Selected by the user.

## Design

### Phase 1: Four-channel IPC

Extend `pluginHostIpc::SharedAudioBlock`:

- Keep `float interleave[kMaxBlockFrames * 2]` for the main stereo bus.
- Add `float key[kMaxBlockFrames * 2]` for the side-chain key bus.
- Add `std::uint32_t formatVersion = 2` and `std::uint32_t keyChannels = 0`. Both sides reject a mismatch in `waitReady`.
- `submitBlock`/`fetchBlock` take an optional key buffer and sample count. Existing callers pass no key.
- `RestrictedHost` sets the plugin bus layout to two stereo input buses when a key is present, copies the key into bus 2, and clears it when absent.
- If the child refuses the layout, the slot becomes unavailable with a clear error. There is no demotion in the default path. `PluginHost::demoteToInProcess` remains only for `--in-process-dsp`.

Tests: static layout offsets in `tests/test_plugin_ipc_layout.cpp`, a four-channel round-trip test, and a fault test with a side-chained insert. Update `tools/render_cli` only if its scenes use side-chains.

### Phase 2: UI host process

Add a `--plugin-ui-host` mode to the same executable, launched per slot with a control channel name. It owns a plugin instance for editing only. It never opens a device and never renders.

Flow:

1. Add or restore: scan (already out of process), start the DSP child, request parameter metadata, publish the slot. No app-side `createPluginInstance`.
2. First editor open: app starts the UI host, sends plugin path, class id, current state and window owner handle.
3. UI host loads the instance, creates the editor, and first tries cross-process `SetParent` embedding into the rack's editor bay. A short spike gates this. If embedding fails focus, DPI or airspace checks, the host falls back to an owned top-level window (`GWLP_HWNDPARENT` set to the app window) and the bay shows an "Open editor" placeholder.
4. App sends position, size, show, hide and close messages. UI host reports size changes and window death.
5. Parameter edits flow UI host to app, then app to the DSP child through the existing ring. The app remains the only writer of the DSP ring.
6. Editor close stops the UI host after a short idle timeout; reopening reloads it.

Parameter metadata (`getParameters` control op) returns index, name, minimum, maximum, default, step and unit. The rack knobs use it instead of an in-process instance.

Failure rules:

- Five-second start deadline. On timeout the app kills the UI host and shows "editor unavailable".
- UI host death closes only its window. Rendering and state continue in the DSP child.
- A hung editor never blocks the message thread; all waits are bounded.

Tests: editor create hang and crash modes in `tests/fault_plugin/FaultPlugin.cpp`, a UI host launch test, and a test that a UI host kill leaves the child rendering.

### Phase 3: Child-only default and bounded capture

- Remove the app-side instantiate and adopt calls from add and restore paths. `PluginHost` supports a child-only slot with `plugin == nullptr`.
- If the child cannot start, publish an empty slot with an error. Do not fall back to in-process unless `--in-process-dsp` is set.
- `getStateAsBase64` always asks the child with the 500 ms control timeout and falls back to `lastKnownState`.
- Save never blocks. It persists `lastKnownState` with `stateStale: true` and `stateCapturedAt`. If no state was ever captured, it omits the blob and sets `stateUnavailable: true`. The scene loads either form; the UI shows a stale or unavailable marker.
- The in-process editor instance and `editorStateAsBase64` resync path become fallback-only, used when `--in-process-dsp` is set.
- Keep `--in-process-dsp` for one release as a rollback path, then decide.

Tests: existing child null and fault tests, plus a save test with a wedged in-process fallback that asserts the deadline.

### Phase 4: CI render soak

- Build `tools/render_cli` in the core CI job.
- Add ctest `pluginrack_render_soak` running three fixture scenes for 10 seconds each at 48 kHz.
- Assert exit 0, non-silent output RMS, and no NaN samples.
- Add UI host fault tests to the app job.

No audio device is required. This covers rendering, scene load and validation, not driver behavior.

### Phase 5: Meter lookup

Measure first with a release build and a full 64-slot rig. If `findSlot` shows in a profile, replace the scan with a fixed index table keyed by strip id, registered and cleared under the existing message-thread rule. Otherwise document the measurement and close the item.

#### Meter lookup measurement (Task 17, 2026-12-07)

Release build (`build/ci`, MSVC `/O2`), temporary uncommitted benchmark:
64 channel ids registered via `setTargets`, then 200,000 blocks of
`observeChannelRealtime` x 64 + `advance(256, 48000)`, timed with
`std::chrono::steady_clock`. Denominator: `MixerEngine` rendering 256-frame
blocks for a 64-channel / 8-output scene (20,000 blocks, same toolchain).

- Before: meter 1.96-2.05 us/block, render 90.5-95.5 us/block, ratio ~2.15%.
  Above the 1% bar, so the index was implemented.
- After: meter 0.57-0.59 us/block, render ~86.8 us/block, ratio ~0.66%.
- Decision: fixed direct-mapped index (`MeterBank::Index`, one packed
  `(id, slot+1)` atomic per row per table) with the linear prefix scan kept
  as the fallback. Writes happen only on the message thread (first
  activation in `observe`, `clear`, `reset`, move); the audio thread only
  reads. A miss or collision falls back to the scan, so the index can cost
  a scan but never misresolve an id.

## Order and dependencies

1. Phase 1 unblocks child rendering for side-chained inserts.
2. Phase 2 removes app-side plugin code from editor paths.
3. Phase 3 removes the remaining app-side instance and makes capture bounded. Depends on Phase 2 because the editor instance moves out.
4. Phase 4 can land in parallel after Phase 1.
5. Phase 5 is last and conditional.

Rough estimates: Phase 1, 3 to 5 days. Phase 2, 2 to 3 weeks. Phase 3, 3 to 5 days. Phase 4, 2 to 3 days. Phase 5, 1 day if needed. Estimates assume one developer familiar with the code.

## Migration and rollback

- IPC version field rejects old and new binaries mixed. Both sides ship together.
- Scene files do not change. Older builds still read new saves.
- `--in-process-dsp` restores current behavior for one release.
- Fault records keep the child PID and add the UI host PID.

## Risks

| Risk | Mitigation |
| --- | --- |
| Editors that assume processor and editor share a process | Keep both in the UI host instance. Test with the real plugin matrix. |
| Two instances (DSP and UI) diverge | Canonical state lives in the DSP child; state resync on editor open and after ring gaps. |
| Cross-process window focus, DPI and modal dialogs | Spike `SetParent` embedding first; fall back to an owned window and placeholder bay. Test on 100% and 150% scaling. |
| Cross-process airspace over the editor | The app cannot composite JUCE overlays over a foreign child HWND; verify the bay freeze and thumbnail paths tolerate it, or disable them in that mode. |
| Plugin activation or license dialogs | They run in the UI host; app only observes death or timeout. |
| Parameter metadata incomplete | Fall back to generic normalized knobs with index labels. |
| UI host process count | Per-slot host, stopped on editor close or slot removal. |
| State capture deadline loses late edits | Persist the last known blob with a stale marker; omit it and mark unavailable when none exists. |

## Verification

- Per-phase unit tests listed above.
- Fault plugin modes: audio crash, audio hang, editor crash, editor hang, state-get hang.
- Headless render soak on every CI run.
- Manual matrix: at least one Waves, one FabFilter, one free VST3 with a side-chain, one plugin with a slow editor.
- Sanitizer run for core changes.
- Live check: unplug and replug an output during a render soak; switch an input while a UI host is open.

## Calls made here

- One UI host per slot, not one shared host.
- Try cross-process `SetParent` embedding to keep the inline bay; fall back to an owned window with a placeholder.
- Keep the UI host alive until editor close or slot removal.
- Keep `--in-process-dsp` for one release.
- Meter work requires a profile first.
- No in-process fallback when a child refuses a layout.
- Save writes the last known state with a stale marker, or marks it unavailable.

## Open questions for the user

None blocking. The calls above can be overridden before the plan is written.
