# Release validation

This page records how the release stress targets and hardware cases are checked,
and what has actually been observed. Nothing here is marked as passing until it
has been run and its output kept.

Status values: **observed** (ran, evidence named), **covered by tests** (an
automated test exercises the behaviour, but not at release duration/load), and
**not run** (needs the app, real hardware, or a long unattended window).

## What was observed in this worktree

Environment: Windows, no audio hardware opened, no app launch. The checks below
exercise the soak harness itself, not PluginRack's audio path.

| Check | Command | Result |
| --- | --- | --- |
| Harness parses | `[Parser]::ParseFile` on `tools/soak-child-dsp.ps1` | `parse ok` |
| Dry run, default profile | `.\tools\soak-child-dsp.ps1 -Exe <stub> -OutDir <tmp>\out -DryRun` | exit 0, `soak-plan.json` written; profile basename matched `PluginRack-soak-[0-9a-f]{32}` directly under `[IO.Path]::GetTempPath()`; no profile directory created |
| Dry run, explicit profile | same with `-AppDataDir <temp>\PluginRack-soak-<32 hex>` | exit 0, the given profile was kept |
| Rejected profiles | `-AppDataDir` set to the live profile, uppercase hex, a wrong prefix, 31 hex, or a nested directory | each threw: `must be named PluginRack-soak-<32 lowercase hex>` or `must be directly under <temp>` |
| Profile reaches the child | `.cmd` stub echoing `%PLUGINRACK_SOAK_PROFILE%` and `%PLUGINRACK_ENABLE_DIAGNOSTICS%` | child saw the plan's basename and `1` |
| Environment restored | same run with previous values set in the shell | `PLUGINRACK_SOAK_PROFILE` and `PLUGINRACK_ENABLE_DIAGNOSTICS` were back to their previous values afterwards |
| Already-running guard | a process named `PluginRack` started from a copied stub, then a soak run | threw `PluginRack is already running (PID ...); close it before a soak` before launching |
| Marker refresh is read | stub that writes `<profile>\scenes\clean-exit.txt`, and a run with a one-hour-old marker | CSV showed `markerRefreshed=True` for the fresh marker and `False` for the stale one |
| Invalid `-Runs` | `-Runs 0 -DryRun` | threw `Runs must be at least 1 (got 0)` |
| Negative duration | `-SoakSeconds -1 -DryRun` | threw `LoadSeconds and SoakSeconds must not be negative` |
| Negative `-MaxFailures` | `-MaxFailures -2 -DryRun` | threw `MaxFailures must not be negative` |
| Missing executable | `-Exe <tmp>\nope.exe -DryRun` | threw `Executable not found: ...` |
| Failure reporting and fail-fast | `.\tools\soak-child-dsp.ps1 -Exe <stub-fail.cmd> -Runs 2 -MaxFailures 1 -ReadyTimeoutSeconds 2 -LoadSeconds 0 -SoakSeconds 0` | run 1 `exited-during-load exit=3`; stopped after 1 failure; summary `status=completed passed=false completedRuns=1 failures=1 skippedRuns=1`; process exit 1 |
| Stale output and aborted run | a stale passing `soak-summary.json`/`soak-results.csv` in `-OutDir`, then a run whose failure-log read throws (`logs\PluginRack.log` is a directory) | stale CSV and summary were removed before the loop; a new summary was written from `finally` with `status=aborted passed=false aborted=true abortReason` and exit was nonzero; no stale pass was left |

The stub runs prove the harness validates the profile, passes both variables to
the child, restores them, refuses to launch over a running app, and classifies a
dead child. They do not prove PluginRack's own shutdown path: no run reached a
ready window, so the `ok` to `marker-missing`/`marker-stale` transition is
implemented but unobserved here. The unkillable-child abort path (process still
running after `Kill()` + `WaitForExit(10000)`) is implemented but also unobserved
with a stub, because a stub of this user's is always killable.

## Automated checks in the repository

Build first (the full build and copy is the release task's job; `dev` is the
configure/build/test preset whose tree is `build/dev`):

```powershell
cmake --preset dev
cmake --build --preset dev
ctest --test-dir build/dev --output-on-failure
```

| Area | Automated test(s) | Limit |
| --- | --- | --- |
| Plugin fault containment | `pluginrack_child_fault_crash`, `pluginrack_child_fault_hang`, `pluginrack_child_sidechain`, `pluginrack_child_latency`, `pluginrack_ui_host_fault_editor_crash`, `pluginrack_ui_host_fault_editor_hang` | one fault per process, not a 100-fault run |
| Recorder and WAV writes | `test_recorder`, `test_capture_cursor` | seconds of audio in memory, not an 8 h take on disk |
| Recall and save identity | `test_scene_codec`, `test_scene_document`, `test_scene_validator`, `test_staged_commit` | one recall per case, not 1,000 in a row |
| Render soak | `pluginrack_render_soak_unity-440`, `pluginrack_render_soak_soak-bus`, `pluginrack_render_soak_soak-chain` | 10 s headless renders |
| Soak harness | `tools/soak-child-dsp.ps1 -DryRun` | validates arguments and the temp profile only; no audio path |

## Stress targets

Each target needs a result recorded in its own section before release. A run is
only a pass if the named output (CSV, JSON, log, screenshot) exists and shows no
failure.

### 24 h mixing

```powershell
$soakProfile = Join-Path ([IO.Path]::GetTempPath()) ("PluginRack-soak-" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path (Join-Path $soakProfile "scenes") | Out-Null
# Copy the mix under test in as the autosave the app opens at startup.
Copy-Item -LiteralPath <mix.json> -Destination (Join-Path $soakProfile "scenes\last.json") -ErrorAction Stop
.\tools\soak-child-dsp.ps1 -Runs 1 -LoadSeconds 30 -SoakSeconds 86400 -MaxFailures 1 `
    -AppDataDir $soakProfile -OutDir build\soak\mix-24h
```

Always pass `-AppDataDir`: without it every invocation, dry runs included, makes
a new empty profile, and the soak would pass on the default rig instead of the
mix. Check that the window shows the mix before leaving it. The harness never
reads or writes the live profile. Watch for a rising `readyMs`, `renderMisses`/underruns in the app
log, memory growth and any crash file. Then confirm `soak-summary.json` has
`status="completed"`, `passed=true`, `failures=0` and the single
`soak-results.csv` row is `ok` with `markerRefreshed=True`. A summary with
`status="aborted"` is a harness failure, never a pass.

Status: **not run** (needs the app and the reference rig for 24 h).

### 8 h recording

Arm a recording on real inputs, leave it for 8 h, then stop and verify every take
folder opens and every split part has a valid RIFF header and complete frames.
Force the split limit down for a short repeatable version of the same path (the
small test limit built into the WAV splitter tests). Check the reported drop
counter against the input stream's own counts.

Status: **not run** (needs real inputs and 8 h). Unit coverage: `test_recorder`,
`test_capture_cursor`.

### 1,000 recalls

Use a save with representative scenes. The app's headless probe does one timed
recall per launch after warming the save:

```powershell
Remove-Item build\soak\recall-probe.log, build\soak\recall-failures.log -ErrorAction SilentlyContinue
1..1000 | ForEach-Object {
    $lines = & .\PluginRack.exe --recall-probe "<save>" <sceneIndex> 2>&1
    $probeExit = $LASTEXITCODE
    $probe = $lines | Select-String '^recall-probe:' | Select-Object -Last 1
    $failed = ($probeExit -ne 0) -or
              ($lines | Select-String 'could not start') -or
              (-not $probe) -or
              ($probe.Line -notmatch ' result=""\s*$')
    if ($failed) {
        "iteration $_ exit $probeExit" | Add-Content build\soak\recall-failures.log
        $lines | Add-Content build\soak\recall-failures.log
        throw "recall probe failed at iteration $_ (exit $probeExit)"
    }
    $probe.Line | Add-Content build\soak\recall-probe.log
}
```

Every iteration requires exit code 0, no `recall-probe: could not start` line,
and one `recall-probe:` line whose `result=""` is empty. `MainComponent.cpp`
(`startRecallProbeIfRequested`, `finishRecallProbe`) quits on a start failure
through `JUCEApplication::quit()`, which does not reliably set a failing exit
code, so matching `result=""` is what catches it; a non-empty result or a
missing line also fails. Then check the log has exactly 1,000 lines, flat
`peakWorkingSetMb`, and `renderMisses`/underruns that do not grow. Repeat with
`--staged-recall` and compare. As an interactive alternative, cycle the scenes in
the UI and watch for a stuck spinner or an increasing recall time.

Status: **not run** (needs the app and a scene fixture). One-recall coverage:
`test_staged_commit`.

### 100 plugin failures

```powershell
1..100 | ForEach-Object {
    ctest --test-dir build/dev --output-on-failure -R "pluginrack_child_fault"
    if ($LASTEXITCODE -ne 0) { break }
}
```

Each iteration must leave the insert dry, the app process alive and no orphaned
plugin-host process behind. Also repeat the UI-host fault pair 100 times if an
editor is in the loop. Record the iteration count reached and the first failure.

Status: **not run** (needs the built app tests). Single-fault coverage:
`pluginrack_child_fault_*`, `pluginrack_ui_host_fault_*`.

### 100 reconnects

This is a hardware case; see the matrix below. Use one device, unplug and replug
it 100 times while audio runs, and confirm the app reopens the stream, keeps the
session and does not multiply device entries. Record the number that reopened
cleanly and the first failure.

Status: **not run** (needs real devices).

### Editor cycling

Open and close a plugin editor 100 times per plugin, including while audio runs,
then minimise/restore the window. Confirm the editor window count returns to zero
when closed, the UI host exits, and memory does not climb. Automated anchor:
`pluginrack_ui_host_embed`, `pluginrack_ui_host_audio`.

Status: **not run** (needs the app and installed plugins).

### Disk failures

Run a recording and a save against a removable or deliberately constrained
volume, then: unplug it mid-take, fill it until writes fail, and make the target
folder read-only. Expected: the write failure is reported, the app stays
responsive, existing takes and saves are untouched, and no truncated file is
presented as complete.

Status: **not run** (needs the app and a removable/full volume). Header and
alignment coverage: `test_recorder`.

### Interrupted saves

Kill the app (task manager) during a save and during shutdown, then restart. The
recovery prompt must offer the last autosave, a failed restore must be set aside
without a retry loop, and the previous save must still open. Repeat with a
power-cut simulation if one is available.

Status: **not run** (needs the app). Round-trip coverage: `test_scene_codec`,
`test_scene_document`.

## Hardware matrix

Fill this in on the reference machine. Every row starts as **not run**; do not
change it without a recorded result (device name, driver version, sample rate,
buffer, duration, log or screenshot).

| Case | Procedure | What must hold | Observed |
| --- | --- | --- | --- |
| WASAPI shared | Default Windows output, play 1 h | stream opens, no dropouts, meters move | not run |
| WASAPI exclusive | Exclusive mode at 48 kHz | stream opens, other apps lose the device as expected, no crash | not run |
| ASIO | ASIO driver, 64/128/256-sample buffers | opens, latency reported, buffer changes apply without a stuck stream | not run |
| Sample-rate change | Change the device rate in Windows while running | app follows or reports clearly; no hang, no silent stream | not run |
| Unplug/reconnect | Pull the USB interface and replug it | app reopens the device, session and scene survive, no crash loop | not run |
| Sleep/resume | Sleep mid-playback and resume | stream recovers or reports; no crash, no frozen meters | not run |
| Bluetooth | Bluetooth headset/headphones | opens and reopens after a dropout; latency is reported honestly | not run |
| Virtual cable | VB-Cable or similar loopback | input and output route correctly, no feedback surprise | not run |
| Multiple devices | Two inputs and two outputs at once | each device is listed once, routes stay correct, no cross-talk | not run |

## Save compatibility 1.2 through 2.3

The current reader is exercised against every published schema generation by
`test_scene_codec` ("every published schema generation loads at its own
version") and the legacy fixtures in `tests/fixtures`. Branch `release/rack-history`
adds the labelled 1.2-2.3 fixtures under `tests/fixtures/history/` (schema 5 from
v1.2.0 through v2.0.0, schema 8 from v2.1.0, schema 18 snapshots from v2.2.0,
schema 19 from v2.3.0) and `tests/test_scene_history.cpp`, whose cases cover
loading and upgrading each fixture in memory, restoring v2.2.0/v2.3.0 snapshots
over the base session, and "a failed conversion reports an error and leaves the
file untouched". That test checks conversion failure does not rewrite the
fixture; a retained backup before conversion on a save path still needs its own
recorded evidence when the branch is integrated.

Status: **not run** in this worktree; the history branch tests were not executed
here.

## Recording results

- Append harness output under the matching section; keep `soak-results.csv`,
  `soak-summary.json`, crash files and log excerpts next to the command.
- One line per run: command, date, machine/device, duration, result, evidence
  path.
- Never turn a **not run** row into a pass from memory or from a shorter run.
  A 10-minute proxy is recorded as a proxy, not as the 24 h result.
- A failure is recorded with its first bad run number and the log tail; the
  harness already writes per-run logs for failed runs.
- Only a summary with `status="completed"` and `passed=true` is a pass. The
  harness removes its own previous CSV/summary/plan/run-log files before the
  loop and always rewrites the summary from `finally`; an exception leaves
  `status="aborted"`, `passed=false` and the reason.

## Known limits

- `tools/soak-child-dsp.ps1` launches the real app and opens real audio devices.
  `-DryRun` only validates arguments and the profile; it exercises none of the
  audio path.
- The harness measures launch/ready/soak/close cycles. It does not record audio,
  cycle a physical device, or repeat recalls; those procedures above are manual
  or separate until a harness exists.
- The harness only accepts a `PluginRack-soak-<32 lowercase hex>` directory
  directly under the system temp directory, and never the live profile. It sets
  `PLUGINRACK_SOAK_PROFILE` (basename) and `PLUGINRACK_ENABLE_DIAGNOSTICS=1` for
  the child and restores the previous values in `finally`. The app side must
  resolve that basename under its temp directory and keep `closeToTray` off; that
  part is implemented in the app, not by this script.
- The harness never writes settings or the clean-exit marker. It only reads the
  marker and requires each run's to be newer than that run's start.
- A run whose child will not exit after `Kill()` and `WaitForExit` aborts the
  soak as a harness failure instead of launching another run.
- No hardware result can be produced in a headless build environment.
