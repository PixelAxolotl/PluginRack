# One-Strip Shadow Swap (F12) Implementation Plan

**Status: CLOSED — no-go at the measurement gate (2026-12-10).** Task 1 ran and the
verdict is recorded in `docs/snapshot-open-items.md` ("Structural recall staging"):
per-strip staging showed no elapsed-time or peak-working-set bound at the measured
size (+0.8 % elapsed, inside noise; peak working set identical), because both shapes
instantiate the same plugins. The default stays wholesale and `--staged-recall`
stays a debug flag. Tasks 2-4 are not proceeding; Task 5's comment fix landed with
the verdict. Keep this file as the record of the gate and of what would have to
change (a larger structural recall showing a real bound) before it is reopened.

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Recall a scene one changed strip at a time (prepare → swap → release) so only one replacement chain is ever alive, instead of preparing the whole rig and swapping wholesale.

**Architecture:** Today's `--staged-recall` path (`AudioEngine::commitSceneRestorePerStrip` in `app/src/AudioEngineScene.cpp:1155`) prepares ALL rebuilt strips up front (`prepareRestoreStrips`, line 1161), merges outputs/buses wholesale (lines 1219-1228), and only swaps channels one by one. This plan moves the swap into the timer-driven load phase: each changed strip's inserts instantiate, the strip swaps under `stateLock`, the old strip releases, then the next strip starts. Order: channels, buses, outputs (plan §step 4).

**Tech Stack:** C++17, JUCE, existing `SceneRestoreJob` / `loadNextPendingInsert` / `commitSceneRestore` machinery. No new dependencies.

**Spec:** `docs/snapshot-plan.md` (steps 4-5, "Failure handling", "Tests", "Risks"), `docs/snapshot-open-items.md` ("Structural recall staging" — the F12 measurement gate).

## Global Constraints

- The recall never changes a device, input mapping, sample rate or buffer (`MainComponent.cpp:1682`): device assignment stays after the last swap (`AudioEngineScene.cpp:1292`).
- Cancel keeps today's semantics: abort only before the first swap; mid-recall abort is not offered (spec: rig would be left half-recalled with no undo).
- `getStateInformation` stays on the message thread; one insert per timer turn (`AudioEngine.h:1095`).
- Skipped/missing plugins omit the slot and report at the end; a swap never fails the whole recall.
- Conventional Commits, no AI trailers; after every source change run `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1` from the repo root.

## Review Focus

- A strip deleted from the rig while its turn is queued: the swap must drop its shadow, not crash (today's `slot == channels.end()` guard, line 1276).
- A clock reopen landing mid-recall: restage strips sized for the old block before swapping (today's lines 1177-1180 restage check).
- A plugin failing to instantiate after earlier strips already swapped: omit the slot, keep the swapped strips, report at end.
- Output/bus swap while channels still reference old route indexes: plan re-resolution must cover every swap, not just the final one.
- Recall with zero structural changes: must stay on the value-only path, no strip churn.

---

### Task 1: Measurement gate (F12 precondition)

**Files:**
- Modify: `docs/snapshot-open-items.md` ("Structural recall staging" section)
- Test: headless `--recall-probe` runs (see `app/src/Main.cpp:320`, probe handling nearby)

**Interfaces:**
- Consumes: existing `--recall-probe` + `--staged-recall` flags
- Produces: go/no-go numbers the later tasks argue from (peak working set, elapsed ms, render misses, input/output underruns, wholesale vs staged)

- [x] **Step 1: Measure wholesale vs staged on the largest scene available**
  Run the headless recall probe both ways (flag off / `--staged-recall`) on the same save and scene — prefer the multi-channel save used for `recall-8ch-test` — same clock (48 kHz), three runs each. Record: elapsed ms, peak working set MB, render p99/misses, underruns.
  *Done 2026-12-10 on "Staged recall test" scene 1 over scene 0. Result: 6.60-6.70 s both ways, 122-125 MB both ways, 0 render misses, 0 underruns.*
- [x] **Step 2: Record the verdict in `docs/snapshot-open-items.md`**
  Under "Structural recall staging", replace the "measure first" paragraph with the table and one line: go (staged shows a memory/time bound worth the rework) or no-go (no measurable win; close F12 as will-not-do).
  *Done — verdict: no-go (`8b65acc`).*
- [x] **Step 3: Commit**
  `git add docs/snapshot-open-items.md && git commit -m "docs(recall): F12 measurement gate verdict"`
  *Landed as `8b65acc`.*

### Task 2: Per-strip load-swap-release for channels — NOT PROCEEDING (gate was no-go)

> Blocked by the Task 1 no-go. Kept as the design record: this is the shape to
> build if a larger structural recall ever shows a memory or time bound.

**Files:**
- Modify: `app/src/AudioEngineScene.cpp` (`loadNextPendingInsert`, `commitSceneRestorePerStrip`, timer path `timerCallback:1321`)
- Modify: `app/src/AudioEngine.h` (`SceneRestoreJob:1148`, `PendingInsertLoad:1124`)

**Interfaces:**
- Consumes: Task 1 go decision
- Produces: `commitOneStrip(id)` semantics — one changed channel prepared, swapped under `stateLock` with plan rebuild + side-chain refresh + 3 ms ramp (today's lines 1270-1288), old channel released before the next strip starts

- [ ] **Step 1: Write the failing engine test**
  In `app/tests/test_staged_commit.cpp`, add `TEST_CASE("per-strip recall holds one replacement chain")`: build a 3-channel scene, change all three structurally, run the staged commit, assert every channel's final id/content matches the target AND that peak live rebuilt channels never exceeded one (instrument via a counter the test owns — e.g. count non-null entries in `job.channels` plus live `channels` during the swap loop).
- [ ] **Step 2: Run it, watch it fail** (all three rebuilt channels coexist in `pendingSwaps` today)
- [ ] **Step 3: Restructure the timer path to load-swap-release per channel**
  Group `job.pending` (`PendingInsertLoad`) by owning strip; after a strip's last insert loads, swap that strip immediately (same lock body as lines 1269-1290: slot find, move, `rebuildRenderPlan`, `refreshAllSideChainCachesLocked`, `publishRenderOutputsLocked`, fade arm), release the old strip, then continue with the next strip's inserts. Unchanged (null-placeholder) strips never enter the loop. Keep today's guards: missing slot drops the shadow; clock-reopen restages before the swap.
- [ ] **Step 4: Run the test plus `ctest -R pluginrack_app_tests`**
- [ ] **Step 5: Commit** `feat(recall): per-strip shadow swap for channels`

### Task 3: Extend the swap to outputs and buses

**Files:**
- Modify: `app/src/AudioEngineScene.cpp` (`commitSceneRestorePerStrip:1155`, `carryOverSceneDevicesLocked`)
- Test: `app/tests/test_staged_commit.cpp`

**Interfaces:**
- Consumes: Task 2 per-strip loop
- Produces: output/bus strips swap one at a time with the same lock body; routes/busSends/busRoutes publish once all swaps land (spec step 5); device carry-over still runs once at the end

- [ ] **Step 1: Write the failing engine test**
  `TEST_CASE("per-strip recall swaps a changed output and bus")`: change one output's chain and add/remove a bus; assert the output swap applied, added bus feeds, removed bus gone, and no null strip is ever published (every `rebuildRenderPlan` sees a complete vector).
- [ ] **Step 2: Run it, watch it fail** (outputs/buses merge wholesale today, lines 1219-1228)
- [ ] **Step 3: Swap outputs/buses per strip in the same loop**
  Move output/bus replacement out of the wholesale merge into the per-strip sequence (order: channels, buses, outputs). Plan re-resolution (`rebuildRenderPlan` for the swapped strip + `refreshAllSideChainCachesLocked` + `publishRenderOutputsLocked`) runs inside each swap; routes/sends publish once at the end as today (lines 1226-1228), then device settlement + `openStripsDevicesAsync` unchanged.
- [ ] **Step 4: Run the test plus `ctest -R pluginrack_app_tests` and the full `ctest` suite**
- [ ] **Step 5: Commit** `feat(recall): per-strip shadow swap for outputs and buses`

### Task 4: Latency re-read and render-plan pinning

**Files:**
- Modify: `app/tests/test_staged_commit.cpp` (or nearest engine test file if the assertion fits elsewhere)
- Modify: `app/src/AudioEngineScene.cpp` only if a test fails

**Interfaces:**
- Consumes: Tasks 2-3
- Produces: proof that a structural swap mid-recall re-reads insert latency and that every intermediate rig state renders (no stale plan)

- [ ] **Step 1: Write the failing test**
  `TEST_CASE("structural swap re-reads latency after each strip")`: change two strips' inserts to ones with different latency; after recall assert each strip's cached latency equals the fresh insert's latency (not the pre-recall value).
- [ ] **Step 2: Run it, watch it fail or pass** (if it passes, keep the test as the pin and skip to Step 4)
- [ ] **Step 3: Re-read latency in the per-strip swap** (same point where the wholesale path refreshes it today)
- [ ] **Step 4: Run `ctest -R pluginrack_app_tests`**
- [ ] **Step 5: Commit** `test(recall): pin per-strip latency re-read` (or `fix(recall): ...` if Step 3 changed code)

### Task 5: Close-out

**Status: done as part of the no-go, not as the post-implementation close-out.** The
comment fix landed (`AudioEngine.h:1012-1016` now says "re-measured since
(2026-12-10, no win at the measured sizes), so the default is unchanged"), and
`docs/snapshot-open-items.md` carries the verdict.

**Files:**
- Modify: `app/src/AudioEngine.h:1012-1016` (stale "refused in MainComponent" comment — `MainComponent.cpp:517` accepts `--staged-recall` today)
- Modify: `docs/snapshot-open-items.md`, `docs/snapshot-plan.md` (F12 status)

**Interfaces:**
- Consumes: Tasks 1-4
- Produces: no stale comments, docs say what shipped

- [ ] **Step 1: Fix the `setStagedRecall` comment** to describe the current state (debug flag, per-strip path active when set and graph matches).
- [ ] **Step 2: Update both docs**: F12 done, what was measured, what the bound is now (one replacement chain).
- [ ] **Step 3: Run `ctest -R pluginrack_app_tests`, rebuild via `tools/build-and-copy.ps1`**
- [ ] **Step 4: Commit** `docs(recall): close out F12 shadow swap`
