# Plan: the two hangs and the recall measurement

Date: 2026-12-01
Status: written from evidence collected on a live session; nothing here is
implemented yet.
Related: [`../snapshot-open-items.md`](../../snapshot-open-items.md) (evidence),
[`HANDOFF.md`](../HANDOFF.md) (current status).

## Why this plan exists

The audit follow-up closed its own items. Two defects surfaced while trying to
measure the last one, and neither is diagnosed. They outrank the measurement
that found them: a load that never finishes and an exit that never exits are
worse than a recall that is a few milliseconds slower.

Everything below happened on one scene: a single channel carrying four VST3s
(True Panner, Ripeness, KERN CHECK, Waveform Compressor).

## 1. The app hangs on exit — RESOLVED 2026-12-01: not a defect

> **Outcome, before the work below was done.** This was close-to-tray, not a
> hang. `closeToTray` is on by default and `MainWindow::closeButtonPressed`
> hides the window and returns without quitting, so the process is *meant* to
> stay alive and no exit save is due. With close-to-tray off, a real quit runs
> `shutdown()`, captures every insert and rewrites `last.json` in 0.26 s.
> Do not bound the capture and do not move it off the message thread:
> `getStateInformation` returns only on the message thread, and a worker-thread
> capture blocks in every plugin. Evidence in
> [`../../snapshot-open-items.md`](../../snapshot-open-items.md). The original
> text is kept below for history.

### Original text

**Observed twice.** The window closes, the process stays alive for over 50 s
with ~65 threads and ~69 MB, and `scenes/last.json` is never rewritten. Both
times the process had to be killed. The second time it left a "closed
unexpectedly" marker that produced a recovery prompt on the next launch.

**What that already tells us.** `saveSceneOnExit` runs before the process ends,
and `last.json` keeps its old timestamp, so the hang is *before* the write:
state capture or teardown, not file I/O.

**Order of work.**

1. Reproduce under the debugger and look at *every* thread, not just the faulting
   one. The window close does not crash, so nothing breaks automatically; break
   in manually after the close and dump all stacks:
   `cdb -g -G -o PluginRack.exe` then close the window, `Ctrl+Break`, `~*kb`.
   The message thread's stack names the call it is stuck in.
2. If it is plugin state capture (the documented limit: in-process
   `getStateInformation` under `pluginLock` with no timeout), confirm by
   isolating the plugin: `PluginRack.exe --test-plugin "<path to .vst3>"` for
   each of the four in turn. A hang there reproduces it without the rig.
3. Only then decide: a bounded capture (timeout + skip the state, log it) is a
   small change; running plugins out of process is the real fix and is a scope
   change to the hosting model.

**Done when** closing the window always terminates the process within a couple
of seconds, and a plugin that refuses to answer cannot prevent that.

## 2. The staged load stalled (device-specific, once)

> **Bounded 2026-12-02; hardened 2026-12-06.** The device pass joined every
> endpoint thread with no deadline, and the scene restore waits for
> `isOpeningDevices()`, so one driver `open()` that never returned stalled the
> commit. Each probe now has a shared deadline and runs its driver open, and
> the replaced stream's close, on a helper bounded by it; the pass waits at most
> **20 s per endpoint**, cancels a probe that has not committed, and always
> joins the probe thread. A probe that won its `beginInstall()` gate is joined
> and finishes the commit, so no detached worker can mutate routing after a
> timeout. Last references to retired streams are destroyed on a helper too, so
> the join never runs a destructor that closes a stream. The strip is marked and
> reported against its endpoint. Toolbar shows elapsed time; Settings lists
> per-endpoint outcomes. Hardware verification on the AMD HDMI endpoint is still
> pending.
> See [`../../snapshot-open-items.md`](../../snapshot-open-items.md).

**Observed once.** Loading the same scene showed "Loading…" for 35+ s with no
device reopen, ~13 % CPU, no child process. The identical load completed when
the clock was `Speakers (Realtek(R) Audio)` instead of the AMD HDMI endpoint,
with the device change visible in the toolbar within ~20 s.

**Not a diagnosis.** It may simply have needed longer. The difference is worth
one hour, not a day.

**Order of work.**

1. Reproduce with the AMD HDMI clock and read the run log. The staged loader
   already logs `scene: instantiating <file> (n of total)` per insert, so a
   stalled load names the plugin it stopped on — no code change needed to find
   out where it stopped.
2. Compare that name against the `--test-plugin` hangs from §1. If they match,
   this is the same bug and §1 covers it.
3. If it does not reproduce, close it as a timing artefact and note the clock in
   the evidence.

**Done when** either the stall is reproduced with a named culprit, or three
consecutive loads on the AMD endpoint complete.

## 3. Measure per-strip recall on a rig that can show a difference

The path is correct, crash-free, and currently **proves nothing**: on two
channels with one strip changing it measured 1.38 s versus 1.37 s, ~325 MB in
both, zero render misses in both runs. Per-strip staging trades total time for
peak memory; a one-strip change cannot show either.

**Order of work.**

1. Build a scene with **8+ channels whose chains all differ** between the two
   scenes. Built-in effect rows count as chain changes, so this needs no extra
   plugins: add a Limiter/Multiband row to each channel in scene 2 only.
2. Measure with the probe already in the tree, three runs each:

   ```powershell
   .\PluginRack.exe --recall-probe "Large rig" 1
   .\PluginRack.exe --staged-recall --recall-probe "Large rig" 1
   ```

   It prints elapsed ms, peak working set, render p99, render misses and
   underruns as one line.
3. Decide from the numbers: if peak working set does not fall, per-strip staging
   has no reason to exist and the spec should say so and the code should go.

**Do not** flip `--staged-recall` to a default before that, and do not measure
seam audibility by instrumentation — it needs ears and a loopback recording.

## 4. Left as they are, deliberately

- `--child-dsp` stays opt-in; the §11 soak is still outstanding.
- WASAPI loopback and the endpoint-format journal still need real hardware.
- `MeterBank`'s id→slot index: not worth an audio-thread hazard for a bounded
  scan of an L1-resident table. The reasoning is in `HANDOFF.md`.
- Virtual endpoint kinds stay planned; see
  [`../specs/2026-12-01-virtual-device-kinds.md`](../specs/2026-12-01-virtual-device-kinds.md).

## Tools already in the tree

- `--recall-probe "<save>" <sceneIndex>` — two-pass timed recall, prints
  telemetry, quits. Use this instead of driving the UI.
- `--test-plugin "<vst3>"`, `--test-load-save "<name>"`, `--list-devices`,
  `--list-plugins` — the existing headless switches.
- cdb at `C:\Program Files (x86)\Windows Kits\10\Debuggers\x64\cdb.exe`, with
  the matching PDB copied next to the exe by `tools/build-and-copy.ps1`.
- `SceneBridge` scene files live in `%APPDATA%\PluginRack\scenes`; a save is one
  JSON document with `base` plus a `scenes` array, so test scenes can be
  prepared and edited outside the UI.

## Test scenes on this machine

`Staged recall test.json` is a copy of "Hostel setup" with its outputs pointed at
`Speakers (Realtek(R) Audio)` and `1 - LS32D39xG (AMD High Definition Audio
Device)`, and Scene 2 has Waveform Compressor removed so the two scenes differ
structurally. Delete it once the measurements are recorded.
