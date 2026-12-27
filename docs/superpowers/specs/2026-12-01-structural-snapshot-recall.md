# Structural snapshot recall — per-strip staged swap

Status: **implemented, opt-in (`--staged-recall`), closed no-go as a default after measurement; see `docs/superpowers/HANDOFF.md` §1.3.**
Date: 2026-12-01
Tracked as §1.3 of [`../plans/2026-11-30-repo-audit.md`](../plans/2026-11-30-repo-audit.md).
Supersedes the "Structural recall staging" open item in
[`../../snapshot-open-items.md`](../../snapshot-open-items.md) once shipped.

## Intent

Recalling a scene today rebuilds every strip whose chain changed and swaps them
all in one commit. That is simple and it has correct cancel semantics, but it
pays for every changed strip at once, and it holds the audio lock across the
whole swap. Structural recall should instead prepare **one strip at a time** and
swap it at the next block boundary, so preparation memory and CPU stay bounded
to a single strip's chain.

## What ships today

- `SceneDiff` classifies strips as unchanged, value-only or structural.
- Unchanged strips are reused; value-only changes apply numbers and
  `setStateInformation` to the live instances without a rebuild.
- Structural changes (`AudioEngine::commitSceneRestore`) build every changed
  strip, prepare them, then swap ownership in one lock window and rebuild the
  render plan.
- Cancel exists only before that commit.

## Goals

1. Unchanged strips never leave the live chain.
2. Value-only changed strips never rebuild a plugin.
3. At most **one** replacement chain exists in memory at any moment.
4. Audio never stops; each strip's swap is a short ownership change at a block
   boundary, not a preparation pass.
5. A recall that cannot proceed reports what it skipped and leaves a complete,
   consistent rig — never a half-applied one that the next recall cannot fix.

## Non-goals

- Out-of-process hosting changes, crash containment, or the child-DSP path.
- Changing what a scene file stores.
- Making recall faster in wall-clock terms. Per-strip staging trades total time
  (sum of the changed strips) for bounded memory and smaller seams.

## Constraints (from the repository's own rules)

- The audio thread must never allocate, block, or take `stateLock` for long.
- `makeScene()` must not hold `stateLock` across plugin code.
- Device streams are replaced only after a successful open.
- Structural changes belong on the message thread; only the swap itself may
  touch published state.
- Editors owned by a replaced insert must be closed before its instance dies.

## Approaches considered

**A. Keep the all-or-nothing commit (status quo).** Cheapest, fewest seams, and
cancel stays simple. Rejected as the end state because peak memory and lock
hold-time scale with the number of changed strips, which is exactly what §1.3
asks to bound.

**B. Prepare one strip, swap it, release it, take the next.** Bounded memory,
short lock windows, several audible seams. Total recall time is the sum of the
changed strips' preparation. This is the design the snapshot plan already
specifies and the one recommended here.

**C. Prepare the whole changed set behind a memory budget, then swap once.**
Fewer seams, but either the budget is exceeded (and the recall cannot proceed) or
memory scales with the change. It also holds the lock for one longer window.
Rejected: it solves the seam problem by reintroducing the problem §1.3 names.

## Design

### Order

Channels, then buses, then outputs. Outputs last because a bus that leaves the
scene must not be torn down while an output still reads it in the published
plan.

### Per strip

1. Compare against the live strip (existing `SceneDiff` result).
2. **Unchanged** — skip entirely.
3. **Value-only** — apply numbers and plugin state to the live instances on the
   message thread. No instantiation, no swap, no seam.
4. **Structural** — build the replacement chain one insert per message-loop
   turn (the existing staged loader, reused per strip instead of per rig).
   When the strip is complete and the device format has not changed since the
   job started:
   - close the docked editors owned by the inserts leaving that strip;
   - take `stateLock`, swap ownership for that strip only, retarget its meters,
     release the lock;
   - rebuild that strip's render plan and re-read its latency;
   - run the 3 ms output ramp;
   - release the old insert instances (outside the lock).
   If the device format changed while the strip was being prepared, its buffers
   are sized for the old block: restage that strip rather than publishing it.
5. Reuse the existing `SceneRestoreJob` plumbing; the change is that a job
   carries **one strip** rather than the whole rig, and the caller drives the
   next strip when the previous swap completes.

### Pre-flight

All plugin resolution (file present, class id present, state within the cap) and
routing validation happen before the first swap. Anything missing is offered
once as Abort or Skip. After the first swap there is no abort: the recall runs
to the end and reports skipped slots, because a mid-recall abort leaves the rig
in a state no scene describes.

### Routing and buses

New buses are built during the per-strip pass but are not fed. Routing, bus
sends and the bus set publish as one control-plane snapshot at the end, then the
buses that left the scene are released. This matches the current
`publishRenderOutputsLocked` step; the change is only that it happens after
per-strip swaps rather than after one rig-wide swap.

### What the user sees

A progress row naming the strip being prepared (`Preparing Mains 3 of 7`), the
existing total time and skipped-slot report at the end, and no dialog after the
first swap.

## Measurements required before this ships

The plan (and §1.3 of the audit) makes shipping conditional on measurement. On
the development machine, 48 kHz at 64/128/256 frames, with a 10-plugin chain on
each of 8 changed strips:

| Measure | Why it decides |
| --- | --- |
| Peak working set during recall | Proves the one-chain bound holds; a stall here means the design is wrong, not the numbers. |
| Per-strip preparation time | Sets what the progress row is worth; a strip that takes seconds needs a visible state. |
| Render misses during the swap | Must be zero. A miss per strip is a dropout per strip. |
| Seam audibility at 3 ms | Decides whether the ramp stays. |
| Total recall time | The cost the user pays for bounded memory. |

If a value-only strip turns out to glitch inside some plugin's
`setStateInformation`, that strip moves to structural (risk 7 in the snapshot
plan) and the measurement must be re-run.

## Tests

Core (`tests/`):

- Classification stays as it is; add a case pinning that a value-only change
  never reaches instantiation, and a structural one always does.
- Strip order is channels, buses, outputs, independent of scene order.
- The job exposes exactly one prepared strip at a time.

Static pins (`tests/test_underrun_paths.cpp`), because the swap path cannot run
headless:

- The swap takes `stateLock` for ownership and meter retargeting only, and the
  old instances are released after the lock is released.
- `makeScene` still serialises plugin state outside the lock.
- The commit guard still refuses to publish a strip prepared for an older
  device format.

## Risks

1. Several seams instead of one, in strip order. Mitigated by the 3 ms ramp and
   by ordering the loudest changes last for the user, not by hiding them.
2. Total time grows with the number of changed strips.
3. A plugin that fails to instantiate mid-recall is omitted and reported, not
   rolled back.
4. Closing editors the user had open is visible and unrequested.
5. Latency changes per strip shift monitoring timing progressively.

## Out of scope for this spec

- Bounding in-process plugin state capture (F08) — needs an isolation design.
- The 30-run soak and `--child-dsp` promotion (§1.2).
