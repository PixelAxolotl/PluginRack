# Handoff verification and sequencing

Date: 2026-11-30
Revision inspected: `6e9de3b92ddc3dc4784e2645c31ccb960be9abd2`
Status: investigation only. No source changes, no build, no test run.

## Method

Read the cited ranges and the code around them at the revision above. Each
verdict below is backed by a line reference in the current tree. The reviewer's
own numerical reproductions (F02 impulse tests) and the 554-test Linux run were
not re-executed; they are reported as reviewer evidence.

## Verdict table

| ID | Verdict | Evidence |
| --- | --- | --- |
| F01 | Confirmed | `app/src/AudioEngine.cpp:1137-1138` sends read `postFaderTap` when compensation is off; `:1334-1335` direct routes read `sourceChannel.buffer`. The requested tap is ignored in both. |
| F02 | Confirmed | Live: one global `maxBusLatency` at `app/src/AudioEngine.cpp:1077-1089`, charged to every direct route at `:1329-1332`. Core: same shape at `core/src/MixerEngine.cpp:365-371,385-386,400`. |
| F03 | Confirmed | Side-chain sources are persistent buffers written during each strip's own pass (`app/src/AudioEngine.cpp:926-929,1046-1051`), read by `fillSideChain` before the insert runs (`:860-893,981,1199`). Channels render in vector order at `:901`; buses and outputs after at `:1242,1345`. |
| F04 | Confirmed | `PluginHost` listens only to `AudioProcessorParameter::Listener` (`app/src/PluginHost.h:35`); no `AudioProcessorListener`. `applyState` refreshes the host cache (`app/src/PluginHost.cpp:346-369`) but `applySceneValues` never republishes slot latency or rebuilds the plan after it (`app/src/AudioEngine.cpp:4026-4037`). `setPluginBypassed` does refresh and rebuild (`:2251-2267`), which is the "before" in the handoff. |
| F05 | Confirmed | `juce::MessageManager::callAsync` inside `render()` at `app/src/AudioEngine.cpp:1003-1005` and `:1219-1221`, while the render holds `stateLock` from `:789`. The guard test only greps source text: `tests/test_underrun_paths.cpp:218-235`. |
| F06 | Confirmed | Non-atomic `juce::AudioBuffer<float> pre/post` with `memcpy` (`app/src/AudioEngine.cpp:730-774`) shared with the UI (`:756-774`), reader at `app/src/RackView.cpp:1021-1031`. The header comment at `app/src/AudioEngine.h:130-137` states the race is intentional. It is still a C++ data race. |
| F07 | Confirmed | `commitSceneRestore` holds `stateLock` from `app/src/AudioEngine.cpp:4945` and resizes, re-prepares processors, and prepares bus rings at `:4955-4986`; the same lock block builds merged vectors and plans at `:4990-5049` and publishes at `:5059`. `makeScene` copies strings/vectors under the lock at `:3766-3839`. |
| F08 | Confirmed | Per-turn capture calls `getStateAsBase64()` on the message thread (`app/src/AudioEngine.cpp:3943`); in-process capture takes `pluginLock` with no timeout (`app/src/PluginHost.cpp:335-339`); restore can wait 20 s for a child (`app/src/AudioEngine.cpp:4740`); undo uses synchronous `makeScene()` (`app/src/MainComponent.cpp:2166-2167`). |
| F09 | Confirmed | Child branch submits only `childScratch_` and never reads the side-chain arguments (`app/src/PluginHost.cpp:1232-1284`). IPC carries stereo only (`app/src/PluginHostIpc.h:36-47`; child copies 2 channels at `app/src/RestrictedHost.cpp:378-381`). In-process handles four channels at `app/src/PluginHost.cpp:1320-1351`. |
| F10 | Confirmed | Per-insert deadline is half a block clamped to 1..20 ms (`app/src/PluginHost.cpp:1167-1170`). `fetchBlock` spin-waits and then blocks on the event (`app/src/PluginProcessHost.cpp:369-378`); `NamedEvent::wait` is `WaitForSingleObject` (`app/src/NamedEvent.h:73-75`). |
| F11 | Confirmed | `latencyCompensation_ = true` at `app/src/AudioEngine.h:1313`; setter only assigns the member (`app/src/AudioEngine.cpp:2556-2564`). No field in `pluginrack::AudioSettings` (`core/include/pluginrack/Scene.h:279-317`), so `SceneCodec` cannot save it. |
| F12 | Confirmed | The one-strip-at-a-time shadow swap is still recorded as not implemented (`docs/snapshot-open-items.md:33-37`); `commitSceneRestore` preps all changed strips in one lock section. |
| F13 | Confirmed | `core/CMakeLists.txt:8` adds `/W4 /WX` unconditionally; `app/CMakeLists.txt:157-159` guards it with `if(MSVC)`. CI has Windows jobs only (`.github/workflows/ci.yml:8-11,43-45`). |
| F14 | Confirmed | Plan 3 covers virtual endpoints and installer (`docs/superpowers/specs/2026-10-28-pluginrack-design.md:204-221`); the validator rejects virtual kinds (`core/src/SceneValidator.cpp:617-621`) and a test pins that (`tests/test_scene_validator.cpp:64-78`). |
| F15 | Confirmed | The in-process trust warning is explicit (`README.md:14-19`) and the open item is recorded (`docs/snapshot-open-items.md:9-17`). The child design keeps an in-process instance (`docs/superpowers/specs/2026-11-13-fault-containment-ipc.md:28-30`). |
| P01 | Confirmed | `std::find_if` over channels/buses/outputs runs per route and per send every block (`app/src/AudioEngine.cpp:1080-1081,1122-1125,1291-1294,1313-1318`). The core already pre-resolves every index and tap (`core/src/MixerEngine.cpp:86-159,317-401`). |
| P02 | Confirmed | Rings are prepared at `kMaxTapDelaySamples + block + 2` (`app/src/AudioEngine.cpp:621-624,655,2491-2492,5033,5041,4981`). At 256 frames that is 16,642 samples per channel: 133,136 bytes per ring. Channel output and bus rings are pushed every block (`:1049-1050,1276-1277`). |

## Details that change the implementation plan

1. **F01 is smaller than it looks.** Tap history is already maintained
   unconditionally: item rings are pushed at `AudioEngine.cpp:930-933` and the
   output ring at `:1049-1050` whether compensation is on or off. The fix is
   resolution and delay only, not a new capture path.

2. **The core is further along than the live engine.** `MixerEngine` already
   caches channel indexes, per-tap latency, and per-route delay. F02 needs a
   per-destination maximum (or an explicit per-route alignment plan), not a
   rewrite of the route cache.

3. **Child latency reporting is weaker than the in-process path.**
   `RestrictedHost` writes `block->latencySamples` only when the format changes
   (`RestrictedHost.cpp:368-373`). F04 must cover a latency change reported
   without a sample-rate or block-size change, in both host modes.

4. **F03 has one working rule already.** A bus keyed from its own bus reads the
   current block because the bus post-fader tap is seeded before the chain
   (`AudioEngine.cpp:1250-1253`, comment at `:1238-1241`). Every other bus key
   reads the previous block. Channels have no such rule, which is the defect.

5. **F07's lock is wider than the cited lines.** It also covers merged vectors,
   plan rebuilds, meter retargeting, device carry-over, and output publication
   through `AudioEngine.cpp:5059`, so a recall holds the lock across work beyond
   buffer sizing.

6. **F08 has a third synchronous caller.** Besides `makeScene` and autosave,
   the recall undo path calls `audioEngine.makeScene()` synchronously at
   `MainComponent.cpp:2167`.

7. **F11 needs a presence marker.** `Scene::audio` is `std::optional`
   (`Scene.h:332`) and older saves lack fields, so adding a plain `bool` with a
   default would silently turn the switch off on load. Use the existing
   versioned/optional pattern the file documents.

## Not verified

Live JUCE rendering, real VST3 latency changes, WASAPI/ASIO behavior, actual
callback allocations, and dropout rates were not exercised. No benchmark was
run. F02's impulse numbers and the 554-test result come from the reviewer.

## Decisions needed before code

1. **PDC policy.** Treat plugin-reported processing latency as compensable and
   user EQ delay as musical (not compensated), or compensate both? The handoff
   recommends the former. Recommendation: compensable = reported plugin
   latency + transport/bus delay; EQ delay stays an intentional offset.
2. **Side-chain timing.** Two deterministic choices: (a) capture every
   pre-insert key at block start and give post-fader keys a documented one-block
   delay; or (b) topological order with a one-block fallback on cycles.
   Recommendation: (a), because it is order-independent, bounded, and testable.
3. **F11 classification.** Session audio setting (new optional field in
   `AudioSettings`) or global preference? Recommendation: session setting, per
   the handoff, with an absent field leaving the live switch unchanged.
4. **Child DSP future.** Fix F09/F10 (pipelined IPC) or keep `--child-dsp`
   experimental and disable side-chain there with a warning? This is a product
   call, not a code call.
5. **F12 staging.** Measure first. The current all-or-nothing commit is simpler
   and its cancel semantics are already correct.

## Proposed slices

Effort is an estimate in agent-days for implementation plus tests, not calendar
time. Estimates assume the runtime test seam exists; Slice A is a prerequisite
for every live-engine test.

| Slice | Items | Effort | Depends on | Exit criteria |
| --- | --- | --- | --- | --- |
| A. Runtime test seam | JUCE-linked deterministic engine harness; split app sources into a testable target; keep existing string checks | 2-3 | - | Synthetic engine test renders a scene through `AudioEngine` and asserts samples, no device needed |
| B. Bug and RT hazards | F01, F05, F06 | 3-5 | A | Tap selection independent of the compensation switch; no allocation/MessageManager call in `render`; TSan-clean analyzer transfer |
| C. Latency plan | F02, F04, F11, P01 | 7-10 | A, B (F01) | Per-output impulse alignment; latency-change test; setting persists; no per-block id search; correctness gate before perf claims |
| D. Scene commit | F07, F08, F12 | 9-13 | A | Recall at 64/128/256 frames with no publication-caused miss; bounded UI waits; documented in-process limit |
| E. Experimental child DSP | F09, F10 | 9-14 | C (latency), B (fault channel) | Side-chain parity across host modes; no callback wait; documented added latency |
| F. Portability | F13 | 0.5 | - | Clean GCC core configure/build/test and a Linux CI job |
| G. Scope items | F14, F15 | product decision | E | Written decision; no code until approved |

Total Priority 1 (A-D) is roughly 21-31 agent-days. Slice C is the largest
correctness win and the one that needs the policy decisions above.

## Recommended next plan

Write Slice A as its own plan (one subsystem: build/test seam), then Slice B
(F01, F05, F06) as the first behavior change. F01 is a one-line-resolution fix
with an existing test harness in the core; F05 and F06 are contained
real-time fixes. Together they are the smallest slice that both proves the new
seam and removes live-session risk.

Slice C should not start until the PDC policy in Decision 1 is settled, because
the tests and the plan shape depend on it.

## Benchmark protocol for P01/P02

Use the existing p99/miss counters (`app/src/SettingsView.cpp:554-556,586-591`).
Same Windows machine, 48 kHz, 64/128/256 frames, sparse and dense 32-channel /
8-output rigs, direct and bus routes, analyzers closed and open. Warm up 10 s,
measure 60 s, three repeats. Report p50/p99/max, misses, CPU, peak memory, and
the exact device/driver/buffer/plugin set. Audio correctness and zero callback
allocations are gates, not throughput trade-offs.
