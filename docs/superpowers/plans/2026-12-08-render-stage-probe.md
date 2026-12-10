# Render-Stage Timing Probe Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Attribute render p99 overruns past 100% of a block under normal (<50% CPU) load to one render stage (input pull, child IPC wait, in-process plugin DSP, mixdown/publish) with a temporary tagged probe, then fix the proven stage.

**Architecture:** Same prove-then-fix method as the child-budget round: a temporary `[DEBUG-stage]` per-stage max-hold timing probe added to the render path, a user-driven capture of a real spike, then a fix for the named stage plus removal of every probe line. Render runs inside the MMCSS-registered device callback, so priority is covered and the stall is something render waits on.

**Tech Stack:** C++17, JUCE audio path, existing `AudioTelemetry`/`FifoDiagnostics` aggregation, static source-pin tests in `tests/test_underrun_paths.cpp`.

**Spec:** docs/superpowers/specs/2026-12-08-static-pop-design.md (temporary tagged probe method, audio-thread allocation-free/lock-free rules, full probe removal before merge).

## Global Constraints

- Audio thread stays allocation-free and lock-free: relaxed atomics only, no logging on the audio thread.
- Every added probe line carries the `[DEBUG-stage]` tag; Task 3 removes all of them and greps to prove zero remain in `app/src`.
- No change to saved scenes, device selection, or buffer settings.
- Build (`tools/build-and-copy.ps1`) stops the live app, so the implementer never builds; the controller runs the build after explicit user go-ahead.
- No separate git worktree: work happens on branch `fix/render-stage-probe` in this tree.

## Review Focus

- Spike with an empty scene (no inserts): stage timers must still publish sane zeros, and the empty render must not overrun.
- Spike while a scene restore is in flight: message-thread prepare work must not corrupt max-hold values read under the existing try lock.
- Spike with child hosting disabled: child stage must read zero, not stale.
- Spike in duplex mode: input-pull timing must cover the duplex pull path, not only capture rings.
- Spike during device reopen: oversized/skipped blocks must not poison the max-hold with a one-off outlier the fix then chases.

Each line above is a Task 2 capture condition, not a code acceptance test: the Task 2 spike capture records which of these conditions held, and the Task 3 fix must not chase a stage that only dominates under one of them.

---
### Task 1: Add the temporary render-stage timing probe

**Files:**
- Modify: `app/src/PluginHost.h`, `app/src/PluginHost.cpp` (per-block child-wait and local-DSP nanos), `app/src/AudioEngine.cpp` (stage boundaries in `AudioEngine::render`), `app/src/AudioEngineLatency.cpp` (max-hold aggregation under the existing try lock), `app/src/SettingsView.cpp` (one temporary stage line)
- Test: `tests/test_underrun_paths.cpp` (pin the probe exists and is tagged)

**Interfaces:**
- Consumes: `AudioEngine::render` elapsed timing (`app/src/AudioEngine.cpp` near line 775), `PluginHost::processBlock` child/local split, `getFifoDiagnostics` aggregation pattern from the previous round.
- Produces: `std::uint64_t PluginHost::lastBlockChildWaitNanos() const noexcept`; `std::uint64_t PluginHost::lastBlockLocalNanos() const noexcept`; temporary `FifoDiagnostics` fields `stageInputNs`, `stageChildNs`, `stageDspNs`, `stageMixNs`, and `stageOtherNs`; one temporary Settings line showing them as ms. Publish all five stage values from the same render sample.

- [ ] **Step 1: Write the failing pin test**

```cpp
TEST_CASE("render stage probe is tagged and temporary", "[underrun]") {
    const auto host = readSource("app/src/PluginHost.cpp");
    CHECK(contains(host, "[DEBUG-stage]"));
    CHECK(contains(host, "lastBlockChildWaitNanos"));
}
```

- [ ] **Step 2: Run test to verify it fails**

Run: the core test binary for the underrun tag suite
Expected: FAIL, probe names absent

- [ ] **Step 3: Implement the probe with the exact names above**

Measure `lastBlockChildWaitNanos` around only `fetchBlock`; measure `lastBlockLocalNanos` around only the in-process plugin call. Reset both on every `processBlock` entry, including bypass and early returns. In `render`, measure input pull, chain processing, and mixdown/publish as non-overlapping intervals. `stageDspNs` covers the full chain interval minus measured child waits, including built-in processors. Compute `stageOtherNs` per render as total elapsed time minus the four measured stages. Preserve one coherent five-stage snapshot for each slow render sample. Use relaxed atomics only; do not log on the audio thread.

- [ ] **Step 4: Run test to verify it passes**

Run: the core test binary for the underrun tag suite
Expected: PASS

- [ ] **Step 5: Commit**

```bash
git add app/src/PluginHost.h app/src/PluginHost.cpp app/src/AudioEngine.cpp app/src/AudioEngineLatency.cpp app/src/SettingsView.cpp tests/test_underrun_paths.cpp
git commit -m "feat(probe): add temporary render-stage timing probe"
```

### Task 2: Capture a real spike and name the stage

**Files:**
- None (manual observation; no code)

**Interfaces:**
- Consumes: Task 1 probe line in Settings.
- Produces: stage max-hold values at a p99 >100% spike, plus Glitches/Input/Output counters, plus what the user was doing (especially any new task starting).

- [ ] **Step 1: Controller builds with the probe after user go-ahead, restarts the app, waits one minute for scene load**
- [ ] **Step 2: Run the spec's fixed 20-second multi-worker CPU load with child hosting on (same worker count and duration as the previous round); treat spontaneous new-task starts during normal use as supplemental captures**
- [ ] **Step 3: Record the decision in this plan's ledger: all five stages from the same slow render sample, the dominant stage, and its delta against the other four**
- [ ] **Step 4: If `stageOtherNs` dominates, the stall is uninstrumented render work (lock acquisition, setup, built-in DSP outside the chain interval), not outside render; record that. Only if all five stages stay small while p99 still spikes is the stall outside render (callback lateness or driver)**

### Task 3: Fix the proven stage, pin it, keep the slim probe

(Task 3 completed with the keep-a-slim-probe user ruling — see ledger. What follows is the added UI task.)

### Task 4: Hold the last slow stage sample and left-align the status rows

**Files:**
- Modify: `app/src/SettingsView.cpp` (hold logic + row alignment; message thread only)
- Test: `tests/test_underrun_paths.cpp` (pin the hold behavior names and the permanent stage label)

**Interfaces:**
- Consumes: Task 1 consume/reset path (Settings-only `consumeRenderStageDiagnostics`), existing status row builders.
- Produces: stage line shows the last slow sample with an age marker when the current window had no slow render; CLOCK label, device line, counters line, and stage line all share one left inset.

- [ ] **Step 1: Write the failing pin test**

```cpp
TEST_CASE("stage line holds last slow sample and stays aligned", "[underrun]") {
    const auto view = readSource("app/src/SettingsView.cpp");
    CHECK(contains(view, "Stages ms (in/child/dsp/mix/other)"));
    CHECK(contains(view, "lastSlowStages"));
}
```

- [ ] **Step 2: Run test to verify it fails**

Run: the core test binary for the underrun tag suite
Expected: FAIL

- [ ] **Step 3: Implement the hold and the alignment**

When the consumed snapshot is all zeros (no slow render in the window), keep displaying the previous sample with an age marker (e.g. seconds since that sample); replace on a new non-zero sample. Align all four rows (CLOCK label, device line, counters line, stage line) to the same left inset using the existing layout helpers. Message thread only; no audio-thread rules apply beyond not touching the audio path.

- [ ] **Step 4: Run test to verify it passes**

Run: the core test binary for the underrun tag suite, then the full suite
Expected: PASS, no new failures

- [ ] **Step 5: Commit (no app build — the controller builds after user go-ahead)**

```bash
git add app/src/SettingsView.cpp tests/test_underrun_paths.cpp
git commit -m "feat(ui): hold last slow stage sample, align status rows"
```

**Files:**
- Modify: the file owning the proven stage (unknown until Task 2; same shape as the previous round's fix)
- Revert: every Task 1 probe line (`app/src/PluginHost.h`, `app/src/PluginHost.cpp`, `app/src/AudioEngine.cpp`, `app/src/AudioEngineLatency.cpp`, `app/src/SettingsView.cpp`)
- Test: `tests/test_underrun_paths.cpp` (permanent pin for the fix; extend the no-probe sweep to `[DEBUG-stage]`)

**Interfaces:**
- Consumes: Task 2 decision (named stage + deltas).
- Produces: bounded fix preserving the Task 2 behavior for the common case, permanent regression pin, zero `[DEBUG-stage]` lines in `app/src`.

- [ ] **Step 1: Write the failing test for the fix first (RED)**

Pin the fixed behavior with the Task 2 values. Extend the no-probe sweep to assert zero `[DEBUG-stage]` lines across `app/src`.

- [ ] **Step 2: Run test to verify it fails**

Run: the core test binary for the underrun tag suite
Expected: FAIL

- [ ] **Step 3: Implement the minimal fix for the named stage only**

One path only. Keep audio-thread rules (relaxed atomics, preallocated buffers, no alloc/log). Bound any new wait or repeat so a sustained fault degrades to the old behavior within a few blocks (lesson of the previous fix wave).

- [ ] **Step 4: Remove every Task 1 probe line and grep to prove zero remain**

Run: `Select-String -Path "app/src/*" -Pattern "\[DEBUG-stage\]"`
Expected: no matches in `app/src` (assertion-string literals in the test file itself are the exception and must be named in the commit)

- [ ] **Step 5: Run tests to verify they pass**

Run: the core test binary for the underrun tag suite, then the full suite
Expected: PASS, no new failures

- [ ] **Step 6: Commit**

```bash
git add <fix files> tests/test_underrun_paths.cpp
git commit -m "fix(audio): <what the stage needed>"
```
