# Plugin hosting, sandbox and editor IPC

Scope: `PluginHost.h/.cpp` (493/1957 → now ~510/2060 after the 2026-12-10 child-latency commit), `PluginProcessHost.h/.cpp` (194/592), `PluginUiHost.h/.cpp` (32/623), `PluginUiHostClient.h/.cpp` (132/498), `PluginIpcLayout.h` (397), `PluginHostIpc.h` (257), `PluginParamMirror.h` (86), `PluginKnobWatcher.h/.cpp` (77/227), `ParameterMetadata.h/.cpp` (34/100), `RestrictedHost.h/.cpp` (34/494), `InsertHost.h` (626), `PluginPrepare.h` (18), `PluginLibrary.h/.cpp` (85/392), `PluginMenu.cpp` (399), `test_parameter_metadata`, `test_plugin_ipc_layout`. `NamedSection.h`, `NamedEvent.h`, `AudioEngine.cpp` only to confirm contracts.

Base: HEAD cdd6d8e. P1/P2/P4 anchors re-read and confirmed on current code after the `feat(ipc): surface live latency changes from child slots` commit; the rest are unchanged files.

## Bugs

`[P1] High | PluginHost.cpp:879-896 + PluginUiHostClient.cpp:299-313 | Saving kills the editor and stores empty editor state.` `editorStateAsBase64` uses `uiClient_->stateAsBase64(500, error)`; the command waits on `timeoutMs` and on expiry calls `abort()` (PluginUiHostClient.cpp:308-311), which kills the child, unmaps, and returns `{}` — and the caller returns that empty blob deliberately (891-895). 500 ms is the only budget that is not the 2 s control timeout, yet `getState` runs under `renderLock` behind the render worker (PluginUiHost.cpp:295-321) and behind editor modals. Impact: a slow but healthy editor dies mid-save and remote-only edits are lost silently. Fix: timeout is "unavailable", not death; retry once at 2 s. S, high.

`[P2] Medium | PluginUiHost.cpp:301-321 + PluginUiHostClient.cpp:249-259,316-325 | A refused or oversized `getState` is indistinguishable from "no state".` `stateAsBase64` returns `{}` for a dead channel, a refused command and an over-cap payload (the `bytes + 1 > sizeof(ui->payload)` path at 314), and `editorStateAsBase64` passes `{}` through by design. Impact: a sampler with >1 MiB state loses all editor state on save, nothing logged. Fix: surface the reason, or chunk. M, high.

`[P3] Medium | PluginParamMirror.h:30-34 vs 50-55 | `resize()` swaps `pending_` under a concurrent `markDirty()`.` The plugin callback thread does `pending_.size()` then indexes; the header's detach-serialises claim needs a guarantee JUCE does not document. Impact: UB on a reload that lands during a plugin-thread callback. Fix: fixed-capacity array sized once plus an atomic count. M, med.

`[P4] Medium | PluginLibrary.cpp:208-236 | Extra scan folders are never restored.` `loadedFolders` is cleared at 214 then iterated at 236, so `extraFolders` only ever comes from `addExtraFolder` (173-180). Impact: "Add folder…" is forgotten next launch and its plugins disappear, since the trusted-root filter (220-231) also drops their cached entries. Fix: persist in settings. S, high.

`[P5] Medium | PluginUiHostClient.cpp:368-390 | `close()` can freeze the message thread ~6 s per editor.` 2 s command plus 2x2 s process waits plus an unbounded `while (audioWriters_ != 0) sleep(1)`, from `start()` and `stopUiHost`. Fix: deadline the spin. S, high.

`[P6] Medium | RestrictedHost.cpp:447-451,473 | A torn read is acked with no payload, replaying the previous block as new.` Only two sites change `blockSequence`, so the app's `before != after` guard passes and stale samples play under the new `numFrames`; the comment claims the app rejects it. Low reachability (submit is ack-gated): a wrong guard, not a live glitch. Fix: zero `numFrames` on that path. S, high mechanism / low impact.

`[P7] Low | PluginProcessHost.cpp:176-179,533-542 | Reading diagnostics kills a live child.` `outputAfterExit` kills when running; the `kHostReadyFailed` branch calls it while the child still flushes `HOSTERROR`. Impact: truncated failure reason. Fix: poll ~200 ms for a natural exit. S, med.

`[P8] Low | PluginUiHost.cpp:117-125 | `UiParamListener::push` takes a `CriticalSection` on the editor instance's render thread.` The plugin can notify from `UiAudioWorker`'s `processBlock`. Fix: single-producer rule, no lock. S, med.

`[P9] Low | PluginHost.cpp:2028-2037 (new in 2afad36) | The child-latency relay has two writers to one cache.` `noteChildLatency` runs on the audio thread and stores `cachedLatencySamples_` + bumps `latencyRevision_`; `refreshLatencyCache` (411-428) stores the same member from the message thread without updating `childLatencySeen_`. Both are relaxed atomics so there is no UB, but a change that lands between the two can leave `seen` stale, costing one extra `refreshLatencyCache` control round trip per change; the message-thread probe also reads the child's report a block later than the header value the audio thread saw. Impact: a brief latency wobble on the plan rebuild, no audio corruption. Fix: have `refreshLatencyCache` set `childLatencySeen_` too, or let the audio thread be the only writer. S, med.

## Optimisations

`[O1] PluginHost.cpp:1691-1697 | Publish the editor tap only while visible.` The worker runs only between show and hide, so a hidden dock still copies 2x frames floats per block and then has every write refused (`PluginIpcLayout.h:62-63`). Risk low, S.

`[O2] PluginProcessHost.cpp:436-449 | Use `AudioDataConverters::interleaveSamples` instead of the per-sample loop with two channel reads.` Basis: 2x480 moves per block per child; vectorised, bit-exact for float. Risk low, S.

`[O3] PluginLibrary.cpp:182-198,216 | Cache the `VST3PluginFormat` default locations instead of rebuilding the format per call (menu rebuild).` Basis: each construction re-reads `VST3_PATH` and platform dirs. Risk low, S.

## Checked and sound

- UI audio ring: format written only when empty and before the release store of `writeFrame`; reader acquires `writeFrame` then the format, so no block carries the next format; wrap arithmetic has no off-by-one (`PluginIpcLayout.h:56-121`).
- Param ring: full test `head - tail >= N`, `seq` stored before `head`, drops advance `producerSeq` with no slot, `paramRingLostMessages` underflow-safe, `paramRingDrainUpTo` only visits written slots, `paramSeqGapped(0,first)` correct (174-242).
- Handshake: submit refused while an ack is outstanding; fetch re-checks after the wait; even/odd `blockSequence` on both sides.
- Budget: one thread-local deadline per block, per-slot wait clamped with a 1 ms floor, both waits counted so the DSP split stays honest (`PluginHost.cpp:1543-1581`, 1709-1712).
- Latch: 3-block warm-up, 1 s run, any produced block heals, retry every >=8 blocks (1927-1947).
- Lifecycle: per-instance channel counters so two slots of one VST3 never share a block; `killAndReap` publishes `hostDead`, signals the reply event, then takes `controlLock_` before unmapping (`PluginProcessHost.cpp:79-84,567-592`).
- Ordering: setState -> prepare -> latency -> publish before the first block, mirror cleared and re-armed after (`PluginHost.cpp:524-578`).
- `RestrictedHost`: control and render share one thread, so setState cannot race processBlock; the drain keeps edits past the snapshot (281-321); prepare always re-runs to match the app's instantiate-then-adopt (260-279).
- Tests cover ring wrap/full/gap/cutoff and metadata parse edges.

## Open questions

1. JUCE is present on disk (`JUCE_DIR=C:/Users/thorz/JUCE`), so `removeListener` vs an in-flight callback can be checked directly — it decides P3.
2. Was the 500 ms `getState` budget measured, or copied from the child path (P1)?
3. Does the scene writer tell "editor state unavailable" from "empty" (P2)?
4. Must a latched child keep the one-block frozen repeat on each probe (`PluginHost.cpp:1675` -> 1814-1823)?
5. Is P9's extra probe acceptable, or should `noteChildLatency` stay the only writer of the cache?
