# Snapshot open items

Last updated: 2026-11-30

Open work after commits `200a484`, `3b54542`, and the earlier snapshot
implementation. The feature is green; these are known limits, not unfinished
code paths.

## In-process plugin crash containment

A plugin running in-process still shares the app's process. If its audio callback
crashes, the app dies. The child host remains the isolation boundary; a slot
whose child dies renders dry until it is rebuilt.

Possible direction: run every plugin out of process, or add a watchdog that
rebuilds a slot after a child fault. This is a scope change to the hosting model,
not a snapshot fix.

## Endpoint-format journal hardware test

Windows endpoint formats are journaled before the system rewrite, and the
journal is restored before devices open on the next launch. Unit paths are
covered, but the crash window needs a real endpoint: change format, crash the
app before shutdown, relaunch, and confirm the original format comes back.

## Autosave and exit state capture

Manual Save, Save As, and Snapshot capture plugin state one insert at a time on
the message loop. Autosave and exit still take the synchronous path because they
must finish during shutdown. A wedged plugin can therefore delay an autosave or
exit by its state-capture timeout.

For an in-process plugin the capture calls the plugin's `getStateInformation`
under the host's plugin lock with no timeout, so the 500 ms child control
timeout does not bound it; a hung in-process plugin can repeat the last wet block
and freeze the UI indefinitely. Bounding in-process plugin code requires a
separate isolation design (F08) and is not claimed here. In child mode the
staged restore can also wait up to 20 seconds for a child to start, one insert
per message-loop turn.

## Child DSP mode

`--child-dsp` remains experimental. Its audio IPC carries the main stereo bus
only, so an external side-chain selection is not delivered to the child; the
side-chain bar greys its routing controls and says so while the mode is on.
Each child insert blocks its render callback for up to half a block (clamped to
1-20 ms) waiting for the child, so several child inserts can exceed a small
buffer. A nonblocking pipelined IPC path is required before the mode can claim
hard real-time safety (F09/F10).

## Structural recall staging

Changed strips are rebuilt in one staged pass. Exact-match strips are reused, and
value-only changes never rebuild plugins. The plan's one-strip-at-a-time shadow
swap is still not implemented. That shadow swap should only be built after
measuring peak memory, recall time, and render misses for large changed scenes;
the present all-or-nothing commit keeps cancel semantics simple (F12).

## Observed hangs (2026-12-01, live session)

Recorded while trying to measure a recall on a real session. Not diagnosed.

- **Exit.** Closing the window left the process alive for over 50 s with 65
  threads and 69 MB, and `scenes/last.json` was never rewritten, so the
  exit-time save had not run. The process had to be terminated. This is the
  limit described under "Autosave and exit state capture" above, seen live
  rather than inferred.
- **Staged load.** Loading a saved scene then showed "Loading..." for more than
  35 s with no completion, no device reopen (the toolbar still named the old
  device) and no child process. CPU sat at about 13% of a core, so a timer was
  still running rather than the process being deadlocked in a spin.

Scene in both cases: one channel with four VST3s (True Panner, Ripeness, KERN
CHECK, Waveform Compressor). Both episodes involve the same plugin set, which
makes a wedged plugin the first hypothesis, but nothing here proves it — the
next session should instrument the staged loader (`loadNextPendingInsert`) with
the plugin name it is currently instantiating before concluding otherwise.

**Follow-up, same scene, same plugins, different clock.** With `Speakers
(Realtek(R) Audio)` as the clock instead of the AMD HDMI endpoint, the identical
load completed: all four VST3s, both outputs and the full strip came back, and
the working set settled around 140 MB. So the stalled load is not reproduced on
every device — the AMD HDMI endpoint is the difference, though that run simply
lasting longer is still a possible explanation. The clock change itself is
visible in the toolbar within ~20 s, which is the part that never happened on the
AMD endpoint. Re-test both endpoints before concluding the device is at fault.

Automation note for the next session: driving this UI through the Windows
accessibility layer works for the toolbar, view tabs and dialogs, but the Saves
list's `Load` / `DEF` / `Delete` buttons and the scene-recall combo expose no
actionable affordance — clicks land as hover and `performSecondaryAction` is
rejected with "node has no actionable affordance or bounds". Measure these by
hand, or add a headless switch (`--recall-scene <name>`) instead of automating
the click.

Context that is *not* the cause: the session's configured outputs (USB PnP
"Speakers", "Sub (YA USB Audio)") were absent from the machine. With a live
device (`1 - LS32D39xG (AMD High Definition Audio Device)`, 48 kHz / 480 smp)
audio ran normally: render p99 1.67 ms, 16.7% of a block, with the session's
glitches all on the input side (92 input underruns, zero render misses).

## Per-strip recall: crash found, fixed and measured (2026-12-01)

The first headless probe run of `--staged-recall` faulted with **0xC0000005**.
The stack named the cause outright:

```
PluginRack!audioengine_detail::buildRenderPlan<AudioEngine::Output>+0x14
  mov rax,qword ptr [r15]  ds:0000000000000530
```

`prepareSceneRestore` stores a **null placeholder** for every strip it intends to
reuse, and `commitSceneRestorePerStrip` moved the job's output and bus vectors
straight into the live rig. The wholesale commit replaces those placeholders
with the live strips first; the per-strip commit did not, so `buildRenderPlan`
dereferenced a null `Output`. Fixed by merging placeholders by id before any
plan rebuild, and by rebuilding **every** plan after the route vectors are
swapped, since each plan caches route and tap indexes into them.

Measured after the fix, three runs each, same save and scene, clock
`Speakers (Realtek(R) Audio)` at 48 kHz / 480 smp:

| | elapsed (ms) | peak working set | render p99 | render misses | underruns |
| --- | --- | --- | --- | --- | --- |
| wholesale (flag off) | 1364.7 / 1415.3 / 1342.7 | 324 / 325 / 325 MB | 0.29 ms | 0 | 0 |
| per-strip (`--staged-recall`) | 1384.6 / 1378.6 / 1383.7 | 291 / 326 / 325 MB | 0.30 ms | 0 | 0 |

Verdict: **no measurable difference at this size.** The test rig has two
channels and one channel changing, so per-strip staging has almost nothing to
save; the ~8 ms difference is inside run-to-run noise. It is correct and it does
not regress, but nothing here justifies making it the default. A rig with many
changed strips is the case that would show the memory bound — measure that
before flipping anything.

## Documentation

`docs/snapshot-plan.md` records these limits under "Implementation notes" and
"Deviations from this plan".
