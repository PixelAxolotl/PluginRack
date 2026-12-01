# PluginRack — current status

Live status of this repository. Keep it short: the task list of record is the
audit at [`plans/2026-11-30-repo-audit.md`](plans/2026-11-30-repo-audit.md), and
the code review behind it is
[`plans/2026-11-30-handoff-verification-and-sequencing.md`](plans/2026-11-30-handoff-verification-and-sequencing.md).
Anything here that disagrees with those two is stale.

## What the app is today

A Windows x64 JUCE/VST3 mixer with six views: **Rack**, **Mixer**, **I/O**,
**Saves**, **Settings**, **Patches** (`AppView` in `app/src/MainComponent.h`).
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

Last verified 2026-12-01: **567 test cases, 1151675 assertions, all passing**
(MSVC x64), plus one JUCE-linked app test (`pluginrack_app_tests`). The
`core-linux` CI job keeps the core building with GCC/Clang.

## Open items

Statuses refer to the audit's sections. The next session's plan is
[`plans/2026-12-01-hang-investigation.md`](plans/2026-12-01-hang-investigation.md):
it covers the two hangs below and the measurement that is still missing.

| Item | State |
| --- | --- |
| §1.1 Virtual input/output kinds | Pending design — see `specs/2026-12-01-virtual-device-kinds.md`. The validator keeps rejecting them and now says the feature is planned, not broken. |
| §1.2 Child-process DSP (`--child-dsp`) | Opt-in and experimental. The §11 soak is still outstanding, so it stays off by default. |
| §1.3 Structural snapshot recall | **Implemented and measured; opt-in, off by default.** `--staged-recall` swaps each rebuilt channel in its own short lock window. It crashed with `0xC0000005` on the first run (null strip placeholders reaching the plan rebuild); cause found with cdb, fixed, and re-measured. Three runs each on the test rig: wholesale 1364.7/1415.3/1342.7 ms, per-strip 1384.6/1378.6/1383.7 ms, both ~325 MB peak and **zero render misses**. No measurable win at this size, so the default is unchanged. Numbers and cause in `docs/snapshot-open-items.md`. |
| §1.4 WASAPI loopback | Code complete, not hardware-verified; the I/O page says so. |
| §1.5 Endpoint-format journal restore | Unit-tested only; the crash window is unverified. The I/O page says so. |
| §1.7 App-level tests | One JUCE-linked behavioural test (`pluginrack_app_tests`, off by default) covers the meter; the rest of the app is still pinned only by `tests/test_underrun_paths.cpp`. |
| §1.8 Stale docs | Retired on 2026-12-01 (see below). |
| §1.9 `pluginrack-render` | Documented in the README. |
| §2.1 Per-strip meter timers | **Done** — one `MeterTicker` per view. |
| §2.2 `MeterBank` per-block work | Multiplier cached and the realtime publishers return the peak, so the engine no longer looks a slot up twice per strip. The id→slot index was considered and not added: the remaining cost is a bounded scan of an L1-resident table, and every lock-free index design either spins on the audio thread or briefly mis-attributes a meter during a structural change. |
| §2.4 CI SDK cloning | **Done** — cached on the pinned commits, with the revision still verified. |
| §2.5 Checked-in debug PNGs | **Done** — removed. The thumbnail map was already bounded (focused insert only, pruned per chain), so no cap was added. |
| §2.7 `AudioEngine.cpp` size | **Done** — split into four units plus the shared internal helper unit. See "The engine's file layout" below. |
| Exit hang | **Open, highest priority.** The window closes and the process stays alive; `last.json` is never rewritten. See `docs/snapshot-open-items.md`. |
| Staged-load stall | **Open, once.** Stalled on the AMD HDMI clock, completed on Realtek. |

## The engine's file layout

`app/src/AudioEngine.cpp` used to be one 7,764-line unit. It is now:

| File | Holds |
| --- | --- |
| `AudioEngine.cpp` | Constructor, `render()`, `prepareToPlayImpl`, output publication, analyzer taps, child faults, strip edit commands, and the `audioengine_detail` helpers whose bodies are pinned by tests. |
| `AudioEngineScene.cpp` | `makeScene`, `applySceneValues`, and the staged restore: `restoreScene`, `beginSceneRestore`, `prepareRestoreStrips`, `loadNextPendingInsert`, both commit shapes. |
| `AudioEngineDevices.cpp` | Device open and reload, clock failover, health, device settings. |
| `AudioEngineLatency.cpp` | Latency profile and report, plugin latency polling, alignment and plan rebuilds, tap/strip latency. |
| `AudioEngineInternal.h` / `.cpp` | Helpers shared across those units, in `namespace audioengine_detail`. |

`tests/test_underrun_paths.cpp` reads all five engine sources through
`readAudioEngineSource()`, so a function can move between them without failing a
pin. That helper used to read one file name, which is what made this split
risky in the first place.

## Retired documents

- `docs/NEXT_SESSION_MIXER.md` — deleted. It described a routing view and an
  unrouted mixer layout that no longer exist, and listed channel renaming as
  "not started" long after it shipped.
- `docs/superpowers/plans/2026-10-29-pending-tasks.md` — superseded. Rack UI
  tasks 2–7 shipped; the file stays for history only.
- The former contents of this file (a 2026-10-29 handoff plus 2026-10-31
  stability notes) described placeholder views and a 57-test suite. Those notes
  were read and folded into the audit where they still applied.
