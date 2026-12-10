# Static pops under high system load: prove then fix

## Intent

Remove the cause of static popping that appears during high system load. The 20 second load test reproduced pops with rising counters, but the values were not captured, so the dominant path is still unproven. This doc records the agreed approach before any product code changes.

## Goals

- Reproduce with the existing 20 second CPU load while the current session keeps playing.
- Split the event into per path counts using existing telemetry plus one temporary probe: partial render cuts, child insert budget exhaustion, FIFO short reads, render lock misses.
- Fix the path that moves with the pops and show the same load run clean.
- Remove all temporary instrumentation before the final build.

## Non-goals

- No mitigation only change such as a larger forced buffer or freezing inserts as the end state.
- No redesign of the render graph, the FIFO, or the child host protocol.
- No change to saved scenes, device selection, or buffer settings without a separate go ahead.

## Anti-goals

- A fix that quiets one path while another still pops under the same load.
- Permanent debug counters or logs on the audio thread.

## Constraints

- Audio thread stays allocation free and lock free in any probe. Tag temporary logs with one prefix and remove them at the end.
- Shared machine rules hold: announce before launching the app, touching windows, or applying load, and wait for the go ahead. The running instance stays alive.
- After any source change, run tools/build-and-copy.ps1 and report the result. Docs only changes need no build.
- The rig matters: clock is Speakers USB PnP Audio Device with Sub YA USB Audio output and VB-Cable input, per the log. Conclusions carry that rig unless rechecked elsewhere.

## Approaches

Mitigate now meant raising the buffer and lightening the session for the next show. It is fast and reversible, and it leaves the cause unknown.

Prove then fix means capturing the Settings numbers, adding one temporary per path probe, rerunning the same load, and fixing the mover. It is slower and needs a build, and it is the only way to stop guessing when the log already shows several suspects.

Picked: prove then fix. Reason: the earlier log shows a clock loss with internal fallback plus several in code fallback paths, so a blind buffer change can easily miss.

## What is decided

- Evidence to collect each run: Render p99 percent of block and max ms, Glitches over/under, Output low/render, from the Settings status line, before and after the load window.
- Load loop: the 20 second multi worker CPU load already used once. Keep worker count and duration fixed across runs.
- Existing signals: flagPartialRender for tail cuts, outputUnderruns and outputLowWatermarks for FIFO starvation, renderMisses for lock loss, all through getRenderTelemetry and getFifoDiagnostics.
- Missing signal: child insert budget exhaustion inside PluginHost has no user visible counter yet. The temporary probe covers the shared half block path in PluginHost::processBlock and the slice tail path in AudioEngine::render.

## Left to the builder

- Exact probe plumbing and where the counts surface for the load runs.
- Which fix follows the evidence: fade the partial tail, rebalance the child budget, deepen the FIFO prime, or narrow the lock hold.
- The verification run definition and the cleanup check for tagged instrumentation.
