# Plan: child-report latency changes and the isolated editor's audio feed

Date: 2026-12-10
Status: item 1 implemented (verification test written, not yet run); item 2
re-scoped after verification - docs wording changed, no code change (§2).
Related: [`../specs/2026-11-13-fault-containment-ipc.md`](../specs/2026-11-13-fault-containment-ipc.md),
[`../specs/2026-12-07-stability-isolation-fixes-design.md`](../specs/2026-12-07-stability-isolation-fixes-design.md),
[`../HANDOFF.md`](../HANDOFF.md).

Both items come from capabilities the app lost when child-process DSP became the
default. Item 1 is a real regression in one path. Item 2 turned out **not** to be
a regression, and the plan says so instead of building the feature it was
originally described as.

---

## 1. Live latency changes from a child slot

### What is broken

`AudioEngine::pollPluginLatencyChanges` runs every 250 ms
(`AudioEngine.cpp:495`) and rebuilds the render plans whenever an insert's
latency revision moves. For an in-process slot the revision is bumped by
`PluginHost::audioProcessorChanged` when the plugin reports a latency change
(`PluginHost.cpp:302-306`).

A child slot has no in-process instance, so nothing ever bumps the revision.
A plugin that turns on oversampling, lookahead or linear-phase mode mid-session
keeps its old latency in `insert->latencySamples` until the slot is bypassed,
reloaded or recalled. Every other insert on the strip is then mis-aligned by the
difference.

The data is already crossing the boundary: the child writes
`block->latencySamples` on prepare and on state restore, and `fetchBlock` never
reads it.

### Design

Keep the control channel out of it. The render path already hands the app a
per-block header, and `latencySamples` is already a member of it, so the fix is
to keep that field current and read it:

1. **Child** (`RestrictedHost.cpp`, render path): stamp
   `plugin->getLatencySamples()` into the block header inside the odd/even
   `blockSequence` window, right after `processBlock`. Doing it inside the window
   is what makes the existing tear guard cover the field; the old writes on
   prepare/setState sit outside it and stay there, because the parent only reads
   the value from a completed block. *Already landed in `18ebf17`; the app side
   was the missing half.*
2. **Transport** (`PluginProcessHost::fetchBlock`): read the field between the
   `before`/`after` sequence markers and publish it through
   `lastFetchLatencySamples()` only when the block survived the tear check.
3. **Slot** (`PluginHost::processBlock`, child branch): compare the reported
   value with `childLatencySeen_`; on a change store the clamped value into
   `cachedLatencySamples_` and bump `latencyRevision_`. One relaxed atomic read
   and one store per block, no allocation, no locks - the audio thread stays
   legal.
4. **Engine**: no change. `pollPluginLatencyChanges` already watches the
   revision, already calls `refreshLatencyCache()` outside `stateLock` (which
   asks the child through the bounded control op), and already rebuilds the
   plans.

Settle time is one poll tick plus the control round trip (~250 ms), the same
order as the in-process path.

Why not poll `getLatency` from a timer: it costs a control round trip per slot
per tick and needs a timeout policy on the message thread, while the block
header is already being written and already covered by the tear guard.

`getLatencySamples()` on the processor is a cached member read, not a virtual
hop into plugin code, so calling it once per block in the child is affordable.
The value is read *after* `processBlock`, so a plugin that updates its latency
during the block (JUCE's `setLatencySamples` notifies the host with a latency
change) is picked up on the same block the wrapper has already refreshed it, or
the next one.

### Failure modes

- Reported value negative or garbage: `cachedLatencySamples_` stores
  `jmax(0, reported)` while `childLatencySeen_` keeps the raw value, so a
  permanently invalid report cannot bump the revision every block.
- Torn block: `fetchBlock` returns false and publishes nothing, so a torn header
  can never reach the cache.
- Child latched/dead: no block is fetched, so no revision moves; the slot is
  already dry and the load path owns repair.

### Verification

- New `latency` mode in `tests/fault_plugin/FaultPlugin.cpp`: passes audio at
  half gain, then calls `setLatencySamples(64)` once at the trigger block.
- New diagnostic `--test-child-latency <vst3>`: loads the child, renders past
  the trigger, and requires (a) the first blocks report zero latency and no
  revision, (b) after the trigger the revision moved and
  `refreshLatencyCache()` returns 64.
- ctest `pluginrack_child_latency`, same labels and timeout shape as the other
  `fault-containment` tests.

---

## 2. Post-insert audio for the isolated editor - NOT a regression

### What the code actually does

The app publishes its insert's **input** into the UI host's ring
(`PluginHost.cpp:1664-1670`), and the UI host renders that through its own
editor-only instance before the editor paints
(`PluginUiHost.cpp:164-194`, `audioHost->processBlock(view)`).

So the editor is not fed "less than the plugin's output" and left to guess: its
instance applies the plugin to the same block the child just rendered, with the
same parameters. An output meter, a spectrum analyser, a loudness readout and a
gain-reduction meter all read the plugin's own processing of the real signal,
which is exactly what the child computed.

### Why the original proposal must not be built

Feeding the **post-insert** (wet) block from the DSP child instead would make
the editor's instance process the effect a second time. A +6 dB insert would
meter as +12 dB, a compressor's reduction meter would read roughly double, and
an analyser would show the curve applied twice. The pre-insert tap is the
correct feed, not a degraded one.

### What is genuinely limited (and cannot be fixed here)

- The editor's instance is a second instance: it does not share the child's
  internal buffers, analyser history or licence/session state, so a readout
  sourced from the processing instance rather than from its own processing can
  drift.
- Dropped ring frames under load drop visual frames, by design
  (`PluginIpcLayout.h:62-63`).

Both are inherent to running plugin code in two processes and are listed as
not-possible in the isolation design, not as bugs.

### What is worth doing anyway (not started)

- *Done.* README wording now says the editor receives the insert's input and
  processes it locally, which is why its meters match.
- A shown editor freezes for up to ~1 s after its DSP child latches, before
  `PluginHost::timerCallback` stops the UI host. Publishing the input on the
  latched path would close that window; it is cosmetic and needs a product
  call, because the alternative is a frozen editor on a faulted slot. Declined
  on 2026-12-10 in favour of the docs-only change.

---

## 3. Order

1. §1 lands alone; it is independent of everything else.
2. §2 needs no code unless the product call above goes the other way; the README
   wording is a docs-only change.
