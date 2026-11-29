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

## Structural recall staging

Changed strips are rebuilt in one staged pass. Exact-match strips are reused, and
value-only changes never rebuild plugins. The plan's one-strip-at-a-time shadow
swap is still not implemented.

## Documentation

`docs/snapshot-plan.md` records these limits under "Implementation notes" and
"Deviations from this plan".
