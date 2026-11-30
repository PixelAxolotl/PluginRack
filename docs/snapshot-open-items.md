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

## Documentation

`docs/snapshot-plan.md` records these limits under "Implementation notes" and
"Deviations from this plan".
