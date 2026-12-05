# Device-open timeout rework

Status: resolved 2026-12-06. The multiband redesign is committed (`f45f5a3`) and
pushed. The device-open-timeout / input-capture-retirement work is committed
separately as `fix(devices): bound device opens and retire captures off the
audio lock` (`app/src/AudioEngineDevices.cpp`, `app/src/AudioEngine.h`,
`app/src/AudioEngine.cpp`, `app/src/DeviceOpenGate.h`, `app/src/SettingsView.*`,
`tests/test_underrun_paths.cpp`, and the hang-investigation docs). The headless
recall-probe change in `app/src/MainComponent.*` / `app/src/Main.cpp` is a
separate commit.

Resolution: the abortable-open option. The driver call and the replaced
stream's close now run on a helper bounded by the probe's remaining deadline
(`runBoundedOpen` in `app/src/AudioEngineDevices.cpp`); the probe waits on it up
to the deadline and leaves a stuck helper behind. The irrevocable
`beginInstall()` gate sits inside `stateLock` immediately before the first
destructive teardown; `cancel()` settles the same state, so a cancelled probe
returns at the gate without touching routing and a probe that won the gate is
joined and finishes its commit. No probe thread is detached. The probe also
never owns the last reference to a retired stream: references it would
otherwise destroy are handed to a helper that waits for the bounded open to
stop, so a stream destructor (which runs `close()`) never executes on the
joined probe thread.

## Why this is a separate task

A review of the bundled device work is NO-GO because of a design-level conflict,
not a local bug. The worker must close the old stream before opening the new one
(a single-client driver refuses a second open), so:

- closing the old stream is destructive and happens before the open, and
- the open itself can block in the driver.

With a blocking, non-abortable open you cannot both:

1. never mutate routing after the supervisor reports a timeout, and
2. never hang the supervisor.

The current implementation bounds the supervisor wait, which satisfies (2) but
lets a worker that won `beginInstall()` commit after it has been detached. Every
round of review moves the race rather than removing it. The fix needs a
cancellable/abortable open or a formal commit-gate state machine.

## Remaining findings from the last review

1. **Cancellation is not atomic with the routing mutation.** The setters check
   `deadline->cancelled()` under `stateLock`
   (`app/src/AudioEngineDevices.cpp`, the input previous-capture teardown, the
   output `prevOutput` detach, and the duplex capture detach), but the
   supervisor changes the deadline state with an independent CAS
   (`app/src/AudioEngine.h`, `DeviceOpenDeadline::cancel`). Cancellation can win
   between the check and the mutation. Fix: gate the mutation on
   `beginInstall()` (CAS Running→Installing, mutually exclusive with
   `cancel()`), not on a `cancelled()` read.

2. **The bounded grace can detach a worker that still owns installation.** If a
   worker wins `beginInstall()` and then blocks before the commit, the
   supervisor's bounded wait times out and detaches it
   (`settleProbes` in `app/src/AudioEngineDevices.cpp`). The worker can then
   commit routing afterwards; the `abandoned` flag does not stop the commit.

## Required design

Pick one:

- **Abortable open (preferred).** Make the expensive driver call abortable or
  bounded inside a worker so the supervisor can always cancel before a commit
  gate, and keep `beginInstall()` immediately before the routing mutation. Then
  a cancel either wins (no mutation) or loses (the worker is past every blocking
  call and commits immediately).

- **Formal commit state machine.** States `Running / Installing / Committing /
  Done / Failed / Abandoned` with two CAS gates: `beginInstall()` (Running →
  Installing) after the last blocking call, and `beginCommit()` (Installing →
  Committing) immediately before the mutation, where `abandon()` is
  Installing → Abandoned and is mutually exclusive with `beginCommit()`. Whoever
  wins the CAS decides: the supervisor detaches only when it won `abandon`, and
  the worker mutates only when it won `beginCommit`.

Either way, the destructive teardown before the open must not be reachable after
the supervisor has abandoned the probe.

## Already done and worth keeping

- Deadlines state machine with `Failed`; refused output installs call
  `fail()` and the supervisor joins and reports the error.
- `duplexRetiredCaptures.clear()` before the duplex open, so the old capture is
  closed before a single-client driver sees the new open.
- `pruneUnusedCaptures(retired)` moves captures out so `close()` runs after
  `stateLock` is released (avoids the message-thread deadlock).

## Acceptance criteria

- A worker that loses the cancellation race never mutates routing after the
  supervisor reports a timeout, even if it was delayed on `stateLock` or inside
  `open()`.
- The supervisor always terminates, with no detach of a worker that can still
  commit.
- `tools/build-and-copy.ps1` clean; full `pluginrack_tests.exe` green; a review
  of the diff returns GO.
- Commit as `fix(devices): bound device opens and retire captures off the audio
  lock` (or similar), separately from the multiband work.
