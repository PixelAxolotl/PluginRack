# Static pop prove-then-fix Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Prove which fallback path causes static pops under load, fix it, and show the same load run clean.

**Architecture:** Reuse the existing 20 second multi worker CPU load as the fixed loop. Read the existing telemetry first, add one temporary tagged probe for the one path with no counter, then fix the mover and delete the probe.

**Tech Stack:** C++17, JUCE audio callbacks, Catch2 static source pins in tests/test_underrun_paths.cpp.

**Spec:** docs/superpowers/specs/2026-12-08-static-pop-design.md

## Global Constraints

- Audio thread stays allocation free and lock free in any probe, with one tag prefix on all temporary instrumentation, removed before the final build.
- Shared machine rules hold: announce before launching the app, touching windows, or applying load, and wait for the go ahead. The running instance stays alive.
- After any source change, run powershell -ExecutionPolicy Bypass -File tools/build-and-copy.ps1 and report the result. Docs only changes need no build.
- No change to saved scenes, device selection, or buffer settings without a separate go ahead.

## Review Focus

- Repeated back to back load spikes: counters must not wrap or latch permanently after the run ends.
- USB clock unplug mid render: clock loss path must still report instead of silently rendering nowhere.
- Single oversized device block: oversized counter moves, partial counter does not.
- Child host death mid session: dry fallback stays bounded and the latch still heals on probe.
- Mono strips and buses: any fade or fill fix covers 1 channel and 2 channel buffers alike.

---

### Task 1: Capture the baseline numbers

**Files:**
- Modify: none (read only)
- Test: manual Settings status line read

**Interfaces:**
- Consumes: getRenderTelemetry Summary fields renderP99Ms, renderWorstOverBlockPercent, renderMaxMs; getFifoDiagnostics fields outputUnderruns, outputDroppedFrames, outputLowWatermarks, renderMisses, inputUnderruns, inputOverruns
- Produces: baseline table with before and after values for one fixed 20 second load run

- [ ] **Step 1: Record before values from the Settings status line**

Write down Render p99 percent of block and max ms, Glitches over/under, Output low/render, with audio playing normally.

- [ ] **Step 2: Run the fixed load with the app playing**

Run: the 20 second multi worker CPU load used on 2026-12-08 (worker count = ProcessorCount minus 1, 20 seconds, app playing, no settings change)
Expected: pops audible during the window

- [ ] **Step 3: Record after values and name the mover**

Write down the same counters after the window. Done when one counter family clearly moves with the pops: partial renders (render p99 percent toward 70 plus), FIFO (Output low/render), render misses, or none of the above (points at child budget flap).

- [ ] **Step 4: Commit the baseline table**

```bash
git add docs/superpowers/specs/2026-12-08-static-pop-design.md
git commit -m "docs(static-pop): baseline counters for load run"
```

### Task 2: Add the temporary child budget probe

**Files:**
- Modify: `app/src/PluginHost.h`, `app/src/PluginHost.cpp`, `app/src/AudioEngineLatency.cpp` (aggregation in getFifoDiagnostics), `app/src/SettingsView.cpp` (one temporary display line)
- Test: `tests/test_underrun_paths.cpp` (pin the probe exists and is tagged)

**Interfaces:**
- Consumes: PluginHost::processBlock child path where remainingChildBudgetMs returns 0 (app/src/PluginHost.cpp near the waitMs clamp)
- Produces: `std::uint64_t PluginHost::childBudgetExhaustions() const noexcept`; `FifoDiagnostics::childBudgetExhaustions` temporary field; one temporary Settings line showing it; every added line carries the `[DEBUG-pop]` tag

- [ ] **Step 1: Write the failing pin test**

```cpp
TEST_CASE("child budget probe is tagged and temporary", "[underrun]") {
    const auto host = readSource("app/src/PluginHost.cpp");
    CHECK(contains(host, "[DEBUG-pop]"));
    CHECK(contains(host, "childBudgetExhaustions"));
}
```

- [ ] **Step 2: Run test to verify it fails**

Run: the core test binary for the underrun tag suite
Expected: FAIL, probe names absent

- [ ] **Step 3: Implement the probe with exact names above**

Atomic increment on the audio thread only, in the branch where the shared block budget is already spent and the slot plays dry. Getter is lock free. Aggregation reads it under the existing try lock in getFifoDiagnostics. No logging on the audio thread.

- [ ] **Step 4: Run test to verify it passes**

Run: the core test binary for the underrun tag suite
Expected: PASS

- [ ] **Step 5: Build and copy the executable**

Run: `powershell -ExecutionPolicy Bypass -File tools/build-and-copy.ps1`
Expected: fresh PluginRack.exe in the repo root, no errors

- [ ] **Step 6: Commit**

```bash
git add app/src/PluginHost.h app/src/PluginHost.cpp app/src/AudioEngineLatency.cpp app/src/SettingsView.cpp tests/test_underrun_paths.cpp
git commit -m "feat(static-pop): temporary child budget probe"
```

### Task 3: Rerun load and name the cause

**Files:**
- Modify: none
- Test: the fixed 20 second load run against the probed build

**Interfaces:**
- Consumes: Task 1 baseline table; Task 2 probe counter
- Produces: one sentence naming the dominant path plus the counter deltas that prove it

- [ ] **Step 1: Rerun the identical load on the probed build**

Run: same worker count and duration as Task 1, app playing
Expected: pops reproduce; exactly one family (partial, child budget, FIFO, render miss) moves with them

- [ ] **Step 2: Record the decision checkpoint with the user**

Report the deltas and the named cause. Done when the user confirms the reading before any fix is written.

### Task 4: Fix the mover, pin it, clean up

**Files:**
- Modify: the file owning the proven path; `tests/test_underrun_paths.cpp` (permanent regression pin)
- Test: permanent invariant pin plus the Task 1 load run

**Interfaces:**
- Consumes: Task 3 named cause
- Produces: minimal fix on the proven path only; permanent test pinning the fixed behavior; removal of every `[DEBUG-pop]` line verified by grep

- [ ] **Step 1: Write the failing regression test first**

Pin the fixed invariant the way test_underrun_paths.cpp pins the others (source contains check on the fixed behavior, e.g. faded tail, rebalanced budget, or primed FIFO). Show it failing.

- [ ] **Step 2: Implement the minimal fix on the proven path only**

Likely candidates, chosen by evidence: fade the partial render tail instead of a hard clear; rebalance the child block budget so late inserts do not flap; deepen the FIFO prime for the USB clock. One path only, no bundled changes.

- [ ] **Step 3: Remove all temporary instrumentation**

Delete every `[DEBUG-pop]` line including the Task 2 probe and its Settings line.

- [ ] **Step 4: Verify grep shows no tagged lines remain**

Run: `grep -r "DEBUG-pop" app/src core/src core/include tests`
Expected: no matches

- [ ] **Step 5: Build, copy, and rerun the load clean**

Run: `powershell -ExecutionPolicy Bypass -File tools/build-and-copy.ps1`, then the fixed 20 second load
Expected: build succeeds; load run shows no pops and flat counters

- [ ] **Step 6: Commit**

```bash
git add -A
git commit -m "fix(audio): remove static pops under high system load"
```
