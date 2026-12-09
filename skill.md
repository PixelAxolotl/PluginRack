# Skill: Debugging PluginRack

A general debugging playbook for this project. Use it for any bug, instability,
regression, crash, hang, or "it works without X but breaks with X" report.
Replace `<goal>` below with the concrete symptom.

## The generic prompt

> Debug this in the PluginRack repository: `<goal>`.
>
> Work the full loop: reproduce, locate the failing path, form concrete
> hypotheses, prove or kill each one with evidence, fix the root cause, and
> verify. Do not stop at a plausible cause without evidence. Preserve existing
> scene/schema compatibility, per-strip chain order, taps, latency compensation,
> and fault containment. Add a regression test for every fix, run the full
> suite, and review the diff before reporting.
>
> Report: the root cause with the code path and evidence, the fix, what you
> verified, and anything you could not verify (e.g. needs a Windows device).

## 0. Ground rules

- Reproduce before fixing. If you cannot reproduce, say so and report the
  evidence you do have; never claim a fix works without a check.
- Change one thing at a time and re-verify.
- Prefer the smallest complete fix that fits the repo; follow existing
  conventions instead of introducing new patterns.
- Read the local docs first: `docs/superpowers/HANDOFF.md` (live status),
  `docs/superpowers/plans/*` (task lists), `docs/superpowers/specs/*` (designs),
  `docs/snapshot-open-items.md`, `improvement.md`, `README.md`, `PRODUCT.md`.
- Check for nested `AGENTS.md` / `CLAUDE.md` before editing a directory.

## 1. Build and test (get a green baseline first)

- Linux core only (no JUCE): `cmake -B build/ci-linux -DCMAKE_BUILD_TYPE=Release
  -DPLUGINRACK_BUILD_APP=OFF` then `cmake --build build/ci-linux --parallel 4`
  then `ctest --test-dir build/ci-linux --output-on-failure`.
- Windows app + full suite: `powershell -ExecutionPolicy Bypass -File
  .\tools\build-and-copy.ps1` (produces `PluginRack.exe` in repo root), then
  `ctest --test-dir build/app --output-on-failure`.
- Run the focused test first (`ctest -R "<name>" --output-on-failure -V`), then
  the whole suite. A change is not done until the full suite is green.
- CI jobs mirror this: `core` (Windows), `core-linux`, `core-sanitizers`
  (ASan/UBSan on the core), `app` (Windows MSVC, app tests, fault-containment,
  isolated editor, side-chain). Match the job that covers the area you touched.
- A stale binary is a false result: always rebuild before believing a run.

## 2. Layout map (where to look)

- `core/` — JUCE-free DSP, scene model/codec/validator, mixer engine, offline
  renderer. Covered by the portable test binary and by sanitizers.
- `app/` — JUCE application: `AudioEngine*` (render, devices, scene, latency),
  `DeviceStream.*` (input/output streams, FIFOs, declick), `PluginHost*` /
  `PluginProcessHost.*` / `RestrictedHost.*` (plugin loading and child-process
  DSP IPC), `PluginUiHost*` (out-of-process editors), `MainComponent.*` and
  `*View.*` / `*Window.*` (UI), `SceneBridge.*` (save/load).
- `tests/` — Catch2. Many tests are **source-inspection**: they read an app
  source file and `CHECK(contains(...))`. If you rename a symbol or reflow a
  call, those tests break on purpose — update them with the code.
- `tools/` — `render_cli` (headless render soak) and diagnostic scripts.

## 3. Symptom → first places to look

- **Audio glitch / pop / stutter / distortion:** the render path
  (`AudioEngine::render`, `DeviceStream.cpp`), any whole-block repeat or hard
  wet/dry switch, FIFO fill/target logic, drift resampling, and any blocking
  wait on the audio thread.
- **Works in one mode, breaks in another** (e.g. `--in-process-dsp` vs child,
  ASIO vs WASAPI): diff the two paths and find where they diverge, not just the
  broken one.
- **Crash:** read the crash report and `%APPDATA%\PluginRack\logs` first; the
  report names the faulting module, the rendering insert, and a backtrace. A
  plugin that faults while loading is added to `plugins/blocked-plugin-loads.txt`.
- **Hang / freeze:** find what holds a lock or blocks the message thread; check
  every "bounded wait" actually bounds (timeouts, `WaitForSingleObject`
  granularity, joins).
- **Save/load / scene corruption:** `SceneCodec`, `SceneValidator`,
  `SceneDocument`, `SceneDiff`, and the schema version gates; keep old scenes
  loading unchanged.
- **UI not updating / wrong value:** the value snapshot and lock discipline in
  `MainComponent`/`*View`, and the published atomics the engine exposes.
- **Device open failure:** `DeviceStream.cpp` open paths, the device cache, and
  the backend policy (`DeviceTypePolicy`); ASIO is single-client.

## 4. Invariants to check when touching the engine

- **Audio thread:** no allocation, no locks (only bounded try-locks), no
  logging, no `MessageManager::callAsync`, no unbounded waits. Buffers are
  preallocated in `prepareToPlay`.
- **Cross-process IPC:** single-producer/single-consumer rings; sequence and
  even/odd guards; events signal completion; a late/timed-out block must not
  leave a stale signal or a skipped block; keep healthy blocks bit-identical.
- **Determinism:** in-process and child rendering should agree sample-for-sample
  when nothing is late (`--test-child-null` proves this).
- **Compatibility:** scene JSON semantics and schema versions stay backward
  compatible; never silently change what a saved field means.

## 5. Diagnostic tools already in the repo

- Headless render soak: `tools/render_cli` (used by `pluginrack_render_soak_*`).
- Plugin diagnostics behind `PLUGINRACK_ENABLE_DIAGNOSTICS=1`: `--test-add`,
  `--test-load-save`, `--test-crash-report`, `--test-child-null`,
  `--test-child-host`, `--test-child-fault`, `--test-child-sidechain`,
  `--test-child-parameters`, `--test-ui-host-*`, `--test-plugin`,
  `--recall-probe`.
- Run log with per-line elapsed ms at `%APPDATA%\PluginRack\logs`.
- Live telemetry in Settings (render p99, FIFO fill, underrun/render-miss
  counters) — use it to distinguish a scheduling problem from a DSP problem.

## 6. Report format

- Root cause: the code path, the mechanism, and the evidence (log, test,
  measurement) that proves it.
- Fix: files and what changed; why this is the minimal correct change.
- Verification: exact commands run and their result; what remains unverified
  and why (e.g. needs a specific audio device on Windows).
- If the fix is a real-time/transport fix, classify it (scheduling, IPC
  latency, continuity/declick, correctness) so it is searchable later.

## 7. Conventions

- Conventional Commit messages, no AI-attribution trailers.
- Keep changes reviewable and scoped; don't bundle unrelated refactors.
- Update the relevant `docs/superpowers` plan/spec or `HANDOFF.md` when behavior
  or an open item changes.
