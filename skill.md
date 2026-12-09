# Skill: Diagnosing and fixing child-process DSP instability in a real-time audio host

## What kind of fix this is

The change on `fix/child-dsp-stability` is a **real-time audio tail-latency and
continuity fix for an out-of-process (child) DSP path**. It is not a DSP
algorithm bug. It spans three fix classes at once:

1. **Real-time scheduling / priority fix.** The audio callback in the host
   process and the render loop in the child process must run at the same
   priority and be exempt from OS power management, or the host blocks on a
   child that the OS has throttled.
2. **IPC round-trip latency fix.** Cross-process hand-offs add a scheduler
   wake-up per direction. Blocking on them per insert per block inflates the
   render-time p99 even when the plugin itself is fast.
3. **Audio-continuity (declick) correctness fix.** Any fallback that repeats a
   whole previous block or hard-switches between wet and dry creates a
   block-rate discontinuity that sounds like bit-crushing.

It is therefore best described as: **"p99 regression + audible distortion in
the child-DSP path"**, fixed by reducing per-block cross-process blocking,
aligning thread priority/power state, and replacing block-level fallbacks with
sample-level crossfades.

## Symptoms this skill covers

- Audio sounds unstable, "bit-crushed", or not bit-perfect only when child DSP
  is enabled; in-process rendering is clean.
- Render p99 jumps (e.g. `<10%` in-process to `25-90%` of a block) with child
  DSP on.
- Occasional pops/clicks that scale with insert count or buffer-size changes.
- Distortion that appears after a dropout and does not recover to bit-perfect.

## Prompt to find and resolve this class of issue

> In this repository, the child-process DSP path (`--child-dsp` / default) makes
> audio unstable, distorts like bit-crushing, and raises the render-time p99
> well above the in-process path, while default in-process rendering is clean.
>
> Investigate and fix it end to end. Do not change DSP algorithms; the fault is
> in transport, scheduling, and fallback continuity.
>
> 1. Trace one audio block from the device callback through
>    `AudioEngine::render`, `PluginHost::processBlock`, `PluginProcessHost`
>    (`submitBlock`/`fetchBlock`), and `RestrictedHost::runHost`. Count every
>    blocking wait and every kernel round trip per insert per block.
> 2. Check real-time scheduling and OS power state for both processes: MMCSS
>    registration, thread/process priority, EcoQoS / power throttling opt-out,
>    timer resolution for bounded waits, and FTZ/DAZ denormal handling.
> 3. Inspect every fallback on a missed or late block. A repeated whole block or
>    a hard wet/dry switch is the distortion; replace it with a bounded
>    sample-level crossfade and keep healthy blocks bit-identical.
> 4. Check that per-block wait budgets, sequence/event handshakes, and stale
>    wake-up resets cannot cause an early timeout or a skipped block.
> 5. Check downstream consumers for non-bit-perfect resampling once a dropout
>    raises a fill target, and that the clock output never resamples.
> 6. Preserve per-strip chain order, taps, latency compensation, and fault
>    containment; add regression tests for each fix and run the full suite.
>
> Report the classification of each root cause, the fix, and the evidence.

## Verification checklist

- Render p99 for the child path is close to the in-process path at the same
  buffer size and insert count.
- No block-rate buzz or bit-crushing; a single missed block is a short fade, not
  a repeated block.
- Bit-perfect playback returns after a dropout, and the clock output never
  engages drift resampling.
- Child latency is preserved across prepare/device changes (PDC correct).
- Full test suite green; Windows build and live check on the target rig.
