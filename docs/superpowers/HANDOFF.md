# PluginRack: current status

Live status of this repository. Keep it short. Open work is listed in
[`plans/2026-11-30-repo-audit.md`](plans/2026-11-30-repo-audit.md) and
[`../performance-backlog.md`](../performance-backlog.md).

## What the app is today

A Windows x64 JUCE/VST3 mixer (Linux x64 is experimental) with seven views: **Rack**, **Mixer**, **I/O**,
**Saves**, **Settings**, **Patches**, **Record** (`AppView` in `app/src/MainComponent.h`).
Insert racks host up to 64 VST3 slots per strip, in child processes by default,
with the built-in effects in the same chain. Scenes are JSON and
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

The `core-linux` CI job keeps the core building with GCC/Clang. Take test counts
from a run, not from a document.

## Verified on hardware

Details and logs are in [`../snapshot-open-items.md`](../snapshot-open-items.md).
The release hardware matrix in [`../release-validation.md`](../release-validation.md)
is still **not run**.

- Headless recall on the healthy rig, and live unplug/reconnect of a USB output.
- WASAPI loopback capture of the default endpoint.
- Endpoint-format journal restore on a clean quit.
- Four live input switches with no deadlock.

## Decisions not to reopen without new evidence

- Closing the window goes to the tray by default. A process that stays alive is
  not a hang.
- Do not move or bound exit-time plugin state capture off the message thread:
  `getStateInformation` only returns there.
- `--staged-recall` stays off; per-strip recall showed no measurable win
  ([`plans/2026-12-10-shadow-swap.md`](plans/2026-12-10-shadow-swap.md)).
- The AMD HDMI open stall is an endpoint/driver fault. Each endpoint open is
  bounded to 20 s.

## The engine's file layout

`app/src/AudioEngine.cpp` used to be one 7,764-line unit. It is now:

| File | Holds |
| --- | --- |
| `AudioEngine.cpp` | Constructor, `render()`, `prepareToPlayImpl`, output publication, analyzer taps, child faults, strip edit commands, and the `audioengine_detail` helpers whose bodies are pinned by tests. |
| `AudioEngineScene.cpp` | `makeScene`, `applySceneValues`, and the staged restore: `restoreScene`, `beginSceneRestore`, `prepareRestoreStrips`, `loadNextPendingInsert`, both commit shapes. |
| `AudioEngineDevices.cpp` | Device open and reload, clock failover, health, device settings. |
| `AudioEngineLatency.cpp` | Latency profile and report, plugin latency polling, alignment and plan rebuilds, tap/strip latency. |
| `AudioEngineInternal.h` / `.cpp` | Helpers shared across those units, in `namespace audioengine_detail`. |

Engine behaviour is covered by executed tests in `app/tests/`, so a function can
move between these files without breaking a test.

## Retired documents

Finished plans are deleted once the code confirms they shipped; git history has
them. Last done on 2027-01-02: the audit backlog, the handoff verification, the
hang investigation, the Windows release plan, the snapshot plan, the fault
containment plan, `improvement.md` and the 2026-12-10 code review (its unfixed
findings moved to the audit).
