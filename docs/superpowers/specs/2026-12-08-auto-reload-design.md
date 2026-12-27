# Auto reload once, isolate on repeat, manual reload button

Date: 2026-12-08
Status: implemented (Settings "Auto-reload checked devices on error"; see DOCS.md)
Scope: small change

## Intent and why

A child DSP crash currently latches the insert red and dry until the user removes and re-adds the plugin. The request is to try again once automatically, stop trying when the crash repeats, and give the card a manual way to retry. This keeps a one-off crash from stopping a session while a deterministically bad plugin or state cannot loop the engine.

## Goals

- First real child death triggers one automatic reload on the message thread with the last known state.
- Second death on the same insert in the same session isolates the slot dry with the crash badge and no further automatic tries.
- A Reload control on a crashed card retries by hand and resets the isolation.
- The stale 259 label stops counting as a crash.

## Non-goals

- No cooldown, no global respawn limit, no backoff. That is path 2 and stays out of this change.
- No shared children, no sandbox changes, no scene schema changes.
- No change to transient miss handling. The one second probe in `PluginHost::processBlock` stays as is.

## Anti-goals

- A bad plugin or state causing a reload loop during a live session.
- A reload running on the audio thread or blocking it.
- Silence without a label. Dry with a badge stays the rule from the fault containment spec.

## Constraints

- `reloadInsert` in `app/src/AudioEngine.cpp:2601` is message thread only. It detaches the child under `stateLock`, fetches state outside the lock, and relaunches with a 20 s load budget. The auto path must call it from the message thread, never from `render`.
- `InsertSlot::failed` in `app/src/AudioEngine.h:94` is the UI and audio truth today. It clears only on successful reload. Any counter lives next to it.
- The renderer rule from `docs/superpowers/specs/2026-11-13-fault-containment-ipc.md:80` stands. Reload is the only transition. No fallback to the in-process instance as a renderer.
- `IInsertHost::reloadPlugin` in `app/src/InsertHost.h:65` exists on `RackView`, `ChannelStrip`, and `MixerComponent` but has no UI caller. The manual button wires that path.

## Approaches considered

1. Counted auto reload. First death does one message thread reload. Second death isolates. Manual Reload retries and resets the count. Picked.
2. Counted reload plus cooldown and global limit so simultaneous deaths cannot respawn at once. Rejected for this change. More code for a storm that has not been observed.

Path 1 was picked because it matches the request exactly and reuses the existing reload path with the least new code.

## What the builder does

Engine state: add per slot message thread fields next to `failed` in `app/src/AudioEngine.h:51`, for example `crashCount` and `autoReloadTried`, plus an `isolated` flag or reuse of the count. Increment on a confirmed death. Reset `failed`, `failExitCode`, and `faultRecorded` only on successful reload, as today. Reset the counter on successful reload and on manual Reload.

Death detection: only a dead child counts. `PluginHost::childHostStatus` in `app/src/PluginHost.cpp:922` reports `failed` for a miss latch or a dead host. The auto path must check `isDead` on the host, not just `status.failed`. An exit code of `0x103` while the child still runs is STILL_ACTIVE and must not latch `failed` or bump the counter. Where the audio thread currently mirrors `status.failed` into `insert->failed` in `app/src/AudioEngine.cpp:999` and `:1213`, add the dead check or filter 259 before latching.

Auto trigger: after `drainChildFaults` in `AudioEngine::handleAsyncUpdate` in `app/src/AudioEngine.cpp:768`, scan inserts with a new confirmed death and `autoReloadTried` false and not isolated. Schedule `reloadInsert` with `MessageManager::callAsync` so the 20 s load cannot run inside the async update. Mark `autoReloadTried` true when scheduled. When the reload returns, success clears the slot per current code and resets the counter. Failure leaves the badge and marks the slot isolated.

Manual control: add a Reload affordance to `InsertSlotComponent` in `app/src/InsertHost.h:110`, visible only when `insert->failed` is true. One small button beside bypass and remove keeps the row layout. Its click calls `host.reloadPlugin(insert->id)`. The existing overrides in `app/src/RackView.cpp:3847`, `app/src/ChannelStrip.cpp:981`, and `app/src/MixerComponent.cpp:837` call `audioEngine.reloadInsert` and refresh. Manual Reload resets the crash count and clears isolation before calling, so a fixed plugin can return.

Logging and records: keep `reportChildFault` and `PluginFaultGuard::record` on every confirmed death. Log one line per auto reload start and result with plugin path and insert id. Throttle to the existing fault path so a repeated crash cannot spam.

Tests: extend the kill diagnostic to assert first death auto reloads, second death isolates with no third spawn, and manual Reload retries. Add a unit check that exit 259 with a live host does not latch `failed`.

## Open items for the builder

- Exact button placement and label in the card header that fits the mixer rows and rack cards.
- Whether `crashCount` resets on scene load or persists for the session only. Proposal: session only.
