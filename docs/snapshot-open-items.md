# Snapshot open items

Last updated: 2026-12-27 (entries are dated individually; the file header was stale)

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
covered. Hardware-verified 2026-12-10: opening the AMD Display endpoint at
48000 against its 44100 default journaled the original, and the shutdown
restore put 44100 back (`ok`) and cleared the entry. Crash survival is proven
by a ghost entry for a permanently unplugged M-Audio instance that persists
across kills; that entry retries `failed` every launch and never clears, so
an expiry for gone endpoints is the open follow-up.

## Autosave and exit state capture

Manual Save, Save As, and Snapshot capture plugin state one insert at a time on
the message loop and mark a timed-out child stale. Autosave and exit still take
the synchronous path because they must finish during shutdown, but all child
captures in one `makeScene` share a 2 s total budget (500 ms per insert), so a
rig full of wedged children cannot multiply the wait by its insert count.
In-process instances still call `getStateInformation` directly and are not
bounded by that budget.

For an in-process plugin the capture calls the plugin's `getStateInformation`
under the host's plugin lock with no timeout, so the 500 ms child control
timeout does not bound it; a hung in-process plugin can repeat the last wet block
and freeze the UI indefinitely. Bounding in-process plugin code requires a
separate isolation design (F08) and is not claimed here. In child mode the
staged restore can also wait up to 20 seconds for a child to start, one insert
per message-loop turn.

## Child DSP mode

Child-process rendering is the default since 2026-12-06. The isolation covers
the plugin's **audio callback**: if a child dies or stops answering, its insert
plays dry until it is reloaded, and the rest of the session keeps running.
The default path also scans in a child process (`PluginHost::scanFile`) and
starts the DSP child on a worker, so a large VST3 load no longer blocks the
message thread; the default child add creates no app-side instance. Editors
for child slots live only in the UI host docked by the rack bay: the
in-process floating and docked editor paths are unreachable for a child slot
and remain only behind `--in-process-dsp` and for diagnostic probes, which
have no child host. Save capture for a child slot is bounded (the child
answer, 500 ms, with a last-known fallback); the editor resync state comes
from the UI host (500 ms). Neither falls back to the in-process instance; with
`--in-process-dsp` the capture calls the plugin's `getStateInformation`
under the host's plugin lock with no timeout, so a hung in-process plugin can
repeat the last wet block and freeze the UI indefinitely. Bounding in-process
plugin code requires a separate isolation design (F08) and is not claimed
here. In child mode the staged restore can also wait up to 20 seconds for a
child to start, one insert per message-loop turn.

Its audio IPC carries the main stereo bus plus the side-chain key, so a keyed
insert stays on its child renderer. The side-chain bar no longer warns about
in-process fallback, and reloading a keyed slot relaunches the child from the
detached child's state. `--in-process-dsp` restores the old whole-app rendering.

All child inserts in a block share one deadline of half a block (clamped to
1-20 ms), so the number of child inserts no longer multiplies the wait. A child
that misses the deadline returns dry for that block. A nonblocking pipelined IPC
path is still required before the mode can claim hard real-time safety (F09/F10).

Soak evidence (2026-12-06): `tools/soak-child-dsp.ps1 -Runs 30 -SoakSeconds 20`
launched the restored live scene (7 VST3 inserts, 48 kHz, 480-frame buffers,
USB PnP + YA USB outputs) and closed it with a real quit each run. Result:
**30/30 ok, 0 crashes, exit code 0 every run**, window ready in ~6.07 s. The
scene was saved with child rendering forced for every insert, so it also covers
the child path's add, render and teardown; the side-chain in-process path is
covered separately by a recall with the default build.

A default-build check of the same scene (2026-12-06, superseded by the keyed-child
change below) adopted six inserts as
child hosts and logged `Waveform Compressor renders in-process (external
side-chain is not sent to a child host)` for the bus-keyed insert, then opened
the devices and exited with code 0. Keyed inserts now stay on the child, so that
log line no longer occurs.

Executed containment evidence (2026-12-07): `ctest -R pluginrack_child_fault`
runs the in-repo `PluginRackFault` VST3 through the real child host. In `crash`
mode it raises `0xC0000005` inside `processBlock`; in `hang` mode it blocks the
callback for 10 s. Both cases passed: 19 wet blocks before the trigger, 101
consecutive dry blocks after it, longest block 3.23 ms, parent alive. The test
also guards against the insert silently replaying stale wet audio.

## Structural recall staging

Changed strips are rebuilt in one staged pass. Exact-match strips are reused, and
value-only changes never rebuild plugins. The plan's one-strip-at-a-time shadow
swap is still not implemented.

Measured 2026-12-10, headless `--recall-probe` on "Staged recall test" scene 1
over scene 0 (ch0 loses Waveform Compressor — structural; ch1 plus 2 carried
strips value-only), same live clock (System Default) both ways, three runs
each, alternating flag:

| | elapsed (ms) | peak working set | render p99 | render misses | underruns |
| --- | --- | --- | --- | --- | --- |
| wholesale (flag off) | 6699.9 / 6595.0 / 6563.9 | 122 / 124 / 123 MB | 0.10-0.26 ms | 0 | 0 |
| per-strip (`--staged-recall`) | 6622.5 / 6697.5 / 6696.2 | 123 / 123 / 125 MB | 0.16-0.25 ms | 0 | 0 |

Verdict: **no-go** — per-strip staging shows no memory or time bound at this
size (+0.8% elapsed, inside run-to-run noise; peak working set identical). Both
shapes instantiate the same plugins; the commit mechanics are noise next to
that. F12 stays will-not-do unless a larger structural recall shows otherwise.

Notes: (1) the 8-channel saves (`recall-8ch-heavy/test`) are value-only pairs
per `diffSceneMix` (insert identity is id+path+uid; `pluginState` is a value),
so a same-save recall takes the value-push path and never reaches either
commit — they cannot gate F12. A derived 8-channel structural save
(`recall-8ch-structural`, 4 of 8 strips swap plugin) exists in the scenes dir
for any retry. (2) The probe wedges (no output; process must be killed) when
the clock switches mid-run (System Default -> Realtek ~21-34 s after start);
all clean runs finished inside ~22 s wall. That is the
clock-reopen-mid-recall risk the plan already flags — worth a look before any
re-measurement.

## Observed hangs (2026-12-01, live session)

Recorded while trying to measure a recall on a real session.

- **Exit — resolved 2026-12-01: not a defect.** Closing the window left the
  process alive for over 50 s with ~65 threads, and `scenes/last.json` was
  never rewritten. That is **close-to-tray**, which is on by default
  (`closeToTray` in `PluginRack.settings`; `MainWindow::closeButtonPressed`
  hides the window and returns instead of quitting). No exit was ever
  requested, so nothing hung and no exit save was due. The process was killed
  because it was sitting in the tray, which is also what produced the
  "closed unexpectedly" prompt on the next launch.

  Verified on 2026-12-01 with close-to-tray turned off: a real `WM_CLOSE` to
  the main window reaches `shutdown()`, captures every insert and rewrites
  `last.json` in **0.26 s** (the capture itself ~42 ms, seven in-process
  VST3s). The exit path is sound. **Do not** bound the capture or move it off
  the message thread: `getStateInformation` returns only on the message
  thread, and a worker-thread capture blocked in every plugin (all seven
  stalled inside the call, keeping their last saved state) - it trades a
  working exit for total state loss. The requested 5 s exit watchdog was
  therefore not added: before the save it would discard exactly the state the
  save exists to keep, and after the save `TerminateProcess` is the next
  statement, so it would never fire.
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

## Staged-load stall: cause and bound (2026-12-02)

The stall was the device pass, not plugin instantiation. `AudioEngineScene.cpp`
keeps `restoreActive_` set while `audioEngine.isOpeningDevices()` is true, so a
device pass that never returns also stops the scene commit: the toolbar stays on
"Loading scene..." and the old stream keeps naming the old device.

`openAllDevicesPass` launched one thread per endpoint and then joined every one
with no deadline. A WASAPI `open()` that never returns wedged the join, and the
pass never cleared `openingDevices_`. The AMD HDMI clock is the observed case.

The pass now gives every probe a shared `DeviceOpenDeadline` and an absolute
**20 s** deadline per endpoint. The driver call itself runs on a helper bounded
by the remaining deadline (`runBoundedOpen`), and the replaced stream's
`close()` runs on that same helper, so the supervisor's join never waits on the
message thread. The probe hands the last reference to any retired stream to a
helper that waits for the bounded open to stop, so a stream destructor never
runs on the joined probe thread either. The probe waits on the helper up to the
deadline and then leaves it behind, so a driver that never returns cannot hold
the pass open. If the
deadline passes first, the supervisor cancels a probe
that has not committed and always joins the probe thread itself. `setOutputDeviceImpl` /
`setChannelInputDeviceImpl` take an
irrevocable `beginInstall()` CAS inside `stateLock` immediately before the first
destructive teardown; `cancel()` settles the same state, so a cancelled probe
returns at the gate without touching strips or streams, and a probe that won the
gate is joined and finishes its commit. A timed-out endpoint is not retried in
the same pass; Reload All / auto-reload remains the retry path.

The strip shows `Timed out after 20 s opening "<endpoint>".`; clock failover
then promotes a live output or the internal clock. The toolbar appends elapsed
seconds to each in-flight label, and Settings lists the last pass's per-endpoint
result (opened, refused, or timed out) with the elapsed time.

Limit: a single-client ASIO stream must be released before the new client opens,
so the previous stream cannot be kept alive through a timed-out reload. On
timeout the strip is marked failed and clock failover takes over. The WASAPI
paths could defer the close, but that is a separate driver-behaviour change.

Hardware status: the AMD HDMI stall is closed as an endpoint/driver fault, not
an app defect (2026-12-07). A live USB unplug passed on 2026-12-07: clock
promoted to the second output, the endpoint reopened after 11.9 s, the clock was
reclaimed, and the session kept running.

## Input-device change deadlock (2026-12-03)

A live session stopped responding after a successful M-Audio input open. The
process stayed at 0% CPU with the window alive, and the log ended on:

```
7540634.3 ms  device: open endpoint="Line 1/2 (3- M-Audio M-Track Solo and Duo)" role=input cached=0 probe_ms=1079 err=none
```

A cdb attach showed a lock inversion, not a driver stall. The message thread
was in `AudioEngine::refreshDeviceAvailability` waiting for `stateLock`:

```
RtlpWaitOnCriticalSection -> juce::GenericScopedLock<juce::CriticalSection>::{ctor}
  -> PluginRack!AudioEngine::refreshDeviceAvailability+0x43
  -> PluginRack!MainComponent::timerCallback+0x5b1
```

A device worker held that lock in `setChannelInputDeviceImpl` and was inside
`pruneUnusedCaptures` -> `std::_Tree::erase` -> `InputCapture::~InputCapture` ->
`InputCapture::close`. `close()` posts the device teardown to the message thread
and waits, and the message thread could not run it because it was waiting for
the same lock.

`pruneUnusedCaptures` now moves the last capture reference into a caller-owned
`retired` vector before erasing the map entry. Every caller destroys that vector
after releasing `stateLock`, so the close runs outside the lock. The direct
duplex erase in `setOutputDeviceImpl` uses the same pattern, and
`retargetInputsToClockDevice` now takes the lock for the prune and retires
outside it. `removeChannel` and the scene restore already deferred their
captures; their paths are unchanged.

Originally pinned by a source-text case in `tests/test_underrun_paths.cpp`
(since deleted; the pin suite was removed after the 2026-12-10 review). Full suite after the fix: **571 test cases,
1,151,729 assertions, all passed**. Nine headless `--recall-probe` runs,
including the 8-channel `recall-8ch-test` save, completed with exit 0, zero
render misses and zero input/output underruns. The `Staged recall test` runs
took 7.7-11.3 s wall.

Limit: the deadlock needs a live input change while the availability timer
runs, so the headless recall cannot reproduce that exact interleaving. The fix
is a lock-scope change and the regression is pinned at the source level.
**Live check passed 2026-12-07:** switching a channel's input four times
between `Line 1/2 (M-Audio M-Track Solo and Duo)` and `Microphone (USB PnP Audio
Device)` opened each endpoint with `err=none`, left the window responding, and
logged no wait or timeout.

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
