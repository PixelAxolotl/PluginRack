# PluginRack — current status

Live status of this repository. Keep it short: the task list of record is the
audit at [`plans/2026-11-30-repo-audit.md`](plans/2026-11-30-repo-audit.md), and
the code review behind it is
[`plans/2026-11-30-handoff-verification-and-sequencing.md`](plans/2026-11-30-handoff-verification-and-sequencing.md).
Anything here that disagrees with those two is stale.

## What the app is today

A Windows x64 JUCE/VST3 mixer with seven views: **Rack**, **Mixer**, **I/O**,
**Saves**, **Settings**, **Patches**, **Record** (`AppView` in `app/src/MainComponent.h`).
Insert racks host up to 64 VST3 slots per strip in-process, with built-in EQ,
Dynamics, Multiband, De-esser and Limiter in the same chain. Scenes are JSON and
carry device, buffer, latency and plugin state.

There is no separate Routing view and no `RoutingMatrixComponent`. Routing is
edited per strip; the component was removed on 2026-11-28.

## Build and tests

```powershell
# App + core, then copy PluginRack.exe to the repo root
powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1

# Core and tests only (no JUCE, no VST3 SDK)
cmake -B build/audit -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLUGINRACK_BUILD_APP=OFF
cmake --build build/audit --parallel
.\build\audit\tests\pluginrack_tests.exe
```

Last verified 2026-12-22: **737 test cases, 1633135 assertions** in the core
suite and **68 cases** (assertion count not re-run) in `pluginrack_app_tests`, all passing
(MSVC x64). The `core-linux` CI job keeps the core building with GCC/Clang.

## 2026-12-22 fix pass

Whole-tree trace followed by a fix pass (audited by a second model before it
started). Behavior changes worth knowing:

- EQ Low/High shelf bands were swapped in the RBJ factories; a saved session
  with shelf bands now sounds the way the band names say (it was inverted).
- Removing a VST insert retargets its Item taps to Output and prunes the tap
  point, so saving no longer fails validation afterwards.
- Scene load and "Reset to Defaults" release every docked editor and effect
  window on both windows right before the engine swaps or removes strips.
- WASAPI loopback decodes packets in the format it opened (float32, at most two
  channels), not the endpoint mix format; multichannel endpoints no longer read
  past a packet.
- User-added plugin folders are session-only: the cache no longer writes them
  because the loader never trusts scan roots from user-writable XML.

## Open items

Statuses refer to the audit's sections. The next session's plan is
[`plans/2026-12-01-hang-investigation.md`](plans/2026-12-01-hang-investigation.md):
the exit report is resolved there (close-to-tray, not a defect); the
staged-load stall is now bounded, and the AMD HDMI follow-up is closed as an
endpoint fault.

| Item | State |
| --- | --- |
| §1.1 Virtual input/output kinds | Pending design — see `specs/2026-12-01-virtual-device-kinds.md`. The validator keeps rejecting them and now says the feature is planned, not broken. |
| §1.2 Child-process DSP | **Default since 2026-12-06; render-fault containment only.** A 30-run live soak (2026-12-06, `tools/soak-child-dsp.ps1`, 20 s per run, 7 third-party VST3 inserts in the restored scene) finished **30/30 ok, 0 crashes, exit code 0 every run**, window ready in ~6.07 s. Keyed inserts stay on the child renderer (the child IPC carries the key with the block), and loading, editors and state capture remain in-process. `--in-process-dsp` restores the old whole-app rendering. A shared per-block deadline bounds all child inserts to half a block in total. Pipelined IPC is still required before the mode can claim hard real-time safety. Live latency changes from a child slot are reported per block and realigned on the 250 ms poll (2026-12-10, [`plans/2026-12-10-child-latency-and-editor-audio.md`](plans/2026-12-10-child-latency-and-editor-audio.md)). |
| §1.3 Structural snapshot recall | **Implemented and measured; opt-in, off by default.** `--staged-recall` swaps each rebuilt channel in its own short lock window. It crashed with `0xC0000005` on the first run (null strip placeholders reaching the plan rebuild); cause found with cdb, fixed, and re-measured. Three runs each on the test rig: wholesale 1364.7/1415.3/1342.7 ms, per-strip 1384.6/1378.6/1383.7 ms, both ~325 MB peak and **zero render misses**. No measurable win at this size, so the default is unchanged. Numbers and cause in `docs/snapshot-open-items.md`. |
| §1.4 WASAPI loopback | **Hardware-verified 2026-12-07.** On the live rig, a channel fed by `System loopback (WASAPI)` metered with audio playing on the default multimedia output. It captures that default endpoint only, so playback sent to another endpoint (for example a VB-Audio cable) reads silence; the I/O page now says so. |
| §1.5 Endpoint-format journal restore | **Hardware-verified 2026-12-10.** Opening `Display (AMD High Definition Audio Device)` at 48000 against its 44100 default journaled the original, and the clean-quit shutdown restored 44100 (`ok`) and cleared the entry. A ghost entry for a permanently unplugged M-Audio instance proves the journal also survives abnormal death; it retries `failed` every launch and never clears (no expiry for gone endpoints — open follow-up). The I/O page caveat stands until that follow-up lands. |
| §1.7 App-level tests | `pluginrack_app_tests` (off by default) now executes the staged scene-restore commit headlessly (`app/tests/test_staged_commit.cpp`): sync restore roundtrips values and bus structure, and the staged path reuses unchanged strips while applying the rest, on both the wholesale and per-strip commit shapes. The meter test and the two executed child-fault containment tests (`pluginrack_child_fault_crash`, `pluginrack_child_fault_hang`) still run; CI runs all three. Two harness notes from the work: console test targets need `JUCE_MODAL_LOOPS_PERMITTED=1` for `runDispatchLoopUntil`, and a `stopDispatchLoop` wedges every later loop in the process (quit stays posted), so tests must bound by time instead. The rest of the app is still pinned only by `tests/test_underrun_paths.cpp`. |
| Add-VST instantiation stall | **Investigated 2026-12-07 - not fixable by thread choice.** JUCE's synchronous `createPluginInstance` posts a plugin-creation message to the message thread and waits for it, even when called from a worker. A stack taken during a `hang-load` fault showed `VST3ComponentHolder::initialise` running on the UI thread while the loader worker slept. The Add path therefore still freezes for the duration of a stuck loader; the wait cursor is the only feedback. True containment needs out-of-process creation plus an in-process proxy (not implemented). The scan itself stays in a child process. |
| §1.8 Stale docs | Retired on 2026-12-01 (see below). |
| §1.9 `pluginrack-render` | Documented in the README. |
| §2.1 Per-strip meter timers | **Done** — one `MeterTicker` per view. |
| §2.2 `MeterBank` per-block work | Multiplier cached and the realtime publishers return the peak, so the engine no longer looks a slot up twice per strip. The id→slot index was considered and not added: the remaining cost is a bounded scan of an L1-resident table, and every lock-free index design either spins on the audio thread or briefly mis-attributes a meter during a structural change. |
| §2.4 CI SDK cloning | **Done** — cached on the pinned commits, with the revision still verified. |
| §2.5 Checked-in debug PNGs | **Done** — removed. The thumbnail map was already bounded (focused insert only, pruned per chain), so no cap was added. |
| §2.7 `AudioEngine.cpp` size | **Done** — split into four units plus the shared internal helper unit. See "The engine's file layout" below. |
| Exit hang | **Resolved 2026-12-01 - not a defect.** It was close-to-tray (on by default): the window hides, the process is meant to stay alive, and no exit save is due. A real quit reaches `shutdown()`, captures every insert and rewrites `last.json` in 0.26 s. Do not bound the capture or move it off the message thread. See `docs/snapshot-open-items.md`. No 30-run soak was added: the reported hang never asked to exit, so the soak would only re-confirm close-to-tray. |
| Staged-load stall | **Bounded 2026-12-02; hardened 2026-12-06.** `openAllDevicesPass` joined one thread per endpoint with no deadline, so a driver open that never returned held the pass - and the scene restore waiting on `isOpeningDevices()` - open indefinitely. Each probe now has a shared deadline and runs its driver open, and the replaced stream's close, on a helper bounded by it; the pass waits at most **20 s per endpoint**, cancels a probe that has not committed, and always joins the probe thread. A probe that won its `beginInstall()` gate is joined and finishes the commit, so no detached worker can mutate routing after a timeout. The strip is marked with `Timed out after 20 s opening "<endpoint>".`. The toolbar appends elapsed seconds; Settings lists the last pass's per-endpoint outcome. Healthy-rig recall passed
on 2026-12-02 (7.3 s wall, no timeout line); the AMD HDMI endpoint itself is
closed as an endpoint/driver fault (2026-12-07), not an app defect. |
| Input-device change deadlock | **Fixed 2026-12-03.** A live session hung right after an M-Audio input opened. The message thread waited for `stateLock` in `refreshDeviceAvailability`; a device worker held it and erased the last `InputCapture`, whose destructor calls `close()`, which posts to the message thread and waits. `pruneUnusedCaptures` now returns retired captures in a caller-owned vector, destroyed after the lock; the duplex output erase and `retargetInputsToClockDevice` use the same pattern. Full suite passed (571 cases, 1,151,729 assertions); nine headless recalls passed, including the 8-channel save. **Live check passed 2026-12-07:** four switches between the M-Audio and USB microphone inputs, each opened with `err=none`, no hang, window responding. See `docs/snapshot-open-items.md`. |

## Hardware verification (2026-12-02)

- Healthy rig: **passed.** A headless `--recall-probe` recall of scene 1 in
  `Staged recall test` completed in 7.3 s wall (1125.2 ms measured recall),
  one clock output and one input opened, no `device: open timeout` line,
  render p99 0.26 ms, zero render misses and zero underruns. `--list-devices`
  enumerated the AMD endpoint (`1 - LS32D39xG (AMD High Definition Audio
  Device)`) and both ASIO drivers.
- AMD HDMI clock endpoint: **closed 2026-12-07 — external.** The stall follows
  the AMD endpoint/driver, not the app; the owner classifies it as the
  interface's fault. No app change is planned for it.
- One disconnected USB endpoint: **passed 2026-12-07.** With `Speakers (USB PnP
  Audio Device)` as clock and `Sub (YA USB Audio)` as the other output, the
  endpoint was unplugged live. The clock was promoted to the Sub, the missing
  endpoint reopened 11.9 s later, and the clock was reclaimed automatically; no
  crash, no child host lost, and the session kept rendering throughout.
- Exit soak was not rerun. The report was close-to-tray, and a real quit's
  save -> marker -> `TerminateProcess` order is already pinned by tests; a
  30-run soak would only re-confirm that closing hides the window.

## The engine's file layout

`app/src/AudioEngine.cpp` used to be one 7,764-line unit. It is now:

| File | Holds |
| --- | --- |
| `AudioEngine.cpp` | Constructor, `render()`, `prepareToPlayImpl`, output publication, analyzer taps, child faults, strip edit commands, and the `audioengine_detail` helpers whose bodies are pinned by tests. |
| `AudioEngineScene.cpp` | `makeScene`, `applySceneValues`, and the staged restore: `restoreScene`, `beginSceneRestore`, `prepareRestoreStrips`, `loadNextPendingInsert`, both commit shapes. |
| `AudioEngineDevices.cpp` | Device open and reload, clock failover, health, device settings. |
| `AudioEngineLatency.cpp` | Latency profile and report, plugin latency polling, alignment and plan rebuilds, tap/strip latency. |
| `AudioEngineInternal.h` / `.cpp` | Helpers shared across those units, in `namespace audioengine_detail`. |

`tests/test_underrun_paths.cpp` (the old source-text pin suite, which read these
sources through `readAudioEngineSource()`) has been deleted. Its one behavioural
case lives on in `tests/test_device_open_gate.cpp`, and the engine behaviours it
guarded are now covered by executed tests in `app/tests/`, so a function can
move between these files without breaking a test.

## Retired documents

- `docs/NEXT_SESSION_MIXER.md` — deleted. It described a routing view and an
  unrouted mixer layout that no longer exist, and listed channel renaming as
  "not started" long after it shipped.
- `docs/superpowers/plans/2026-10-29-pending-tasks.md` — superseded. Rack UI
  tasks 2–7 shipped; the file stays for history only.
- The former contents of this file (a 2026-10-29 handoff plus 2026-10-31
  stability notes) described placeholder views and a 57-test suite. Those notes
  were read and folded into the audit where they still applied.
