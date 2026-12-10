# Device and clock policy

Scope (~1240 lines, all read in full): DeviceTypePolicy 94, DeviceCache 75/121, AsioDeviceMatch 66, InputFollow 54, InputDelayPlan 56, ClockFailover 95, DeviceRegistry 10, DeviceNames 17, AudioDeviceProbe 8/9, LatencyProfile 177, OutputBufferPolicy 24, InputBufferPolicy 18, AudioTelemetry 267; tests 99/82/35/75/43/17/22/201/104/15/86/56. Call sites in `app/src` confirmed.

Base: HEAD `09c804f`. The core policy headers are unchanged since the first pass; the `app/src` anchors (D1/D2/D4) were re-read after `09c804f` added the in-place buffer reconfigure, and that commit's two new callers are folded into D2/D4.

## Bugs

`[D1] High | AudioEngineDevices.cpp:848-852 + DeviceStream.cpp:617-627 | a cached buffer size is sent as a hard request, so one bad cache entry kills a strip forever | requestedBufferSize>0 is strict: err="does not support a N-sample buffer", return {}. The "falls through to the live probe" comment at 845-847 is false, and DeviceCache has no erase, so the entry never clears | strip silent on every launch | retry once with 0 on that error and erase the entry | S | high`

`[D2] High | DeviceStream.cpp:998 | the input delay plan is frozen by the first underrun, so a provisional render block survives the session | `if (inputUnderruns.load()!=0) return;` skips delayPlan_.applyRenderBlock(); an underrun while the clock is still negotiating — the case InputDelayPlan.h:15-19 exists to fix — pins the delay permanently. `09c804f` widened the blast radius: `resettleForBufferSize` (1052-1056) re-opens the plan and calls this same function, so after any past starvation an in-place buffer Apply changes the plan's floor without ever publishing it to `readDelaySamples`/`delayTarget_` | input read delay short by up to one block → glitches; latency varies between launches again, and Apply can add latency with no way back short of a full reopen | gate on "underrun since last apply" | S | high`

`[D3] Medium | DeviceCache.h:49 | a future timestamp never becomes stale | `if (nowUnixMs <= lastGoodUnixMs) return false;` — a cache written while the system clock was wrong is trusted as long as the skew lasts, defeating the 30-day bound. No test covers now<lastGood | wrong hints → D1 | treat a negative delta beyond a sanity window as stale | S | high`

`[D4] Medium | AudioEngineDevices.cpp:1452-1460, consumer 794-797 | cache is keyed by endpoint but records are per-role, so an input record destroys the output record | recordDeviceCapabilities zeroes the other direction and replaces sampleRates with one rate, under the key a duplex clock uses; the `09c804f` fast path adds a third writer at AudioEngineDevices.cpp:364, so every in-place buffer Apply rewrites this record too; `cachedSharedMode` goes false and the output inherits the capture's buffer → D1 | extra probes, possible strip failure | key by (endpoint, role) or merge | S | med`

`[D5] Medium | DeviceTypePolicy.h:41-49 | "prefer exclusive" ranks WASAPI exclusive above ASIO, contradicting the ASIO-first rationale at 52-55 | an ASIO rig silently degrades to WASAPI exclusive, taking the lockout risk the same file warns about at 30-32 | worse clock stability, other apps locked out | ASIO first, exclusive second | S | high`

`[D6] Medium | ClockFailover.h:94-106 + AudioEngineDevices.cpp:1414 | clock reclaim can become impossible for the session | the 3-attempt cap resets only on onAbsent/onSuccess/new name. ASIO keeps unplugged interfaces enumerated, so the 1407 name check still hits, onAbsent never fires, and the clock is never reclaimed. shouldAttempt also burns an attempt (104) before the reopen runs | stuck on the internal clock until manual reload | reset on absence or idle; count only completed opens | S | med`

`[D7] Medium | LatencyProfile.h:156-165 | a device that refuses a lower size is adopted and the run keeps descending into sizes it just proved unavailable | onApplied(480) only records the buffer and restarts the dwell; tick() then applies the next candidate (32), replacing the device again | 4-6 pointless reopens with dropout gaps after a profile that proved nothing | treat actual>requested as the floor and finish | S | med`

`[D8] Medium | DeviceStream.cpp:528 | device resolution is case-sensitive while every other path is case-insensitive | `deviceNames.contains(preferredDeviceName)` vs `present.indexOf(preferredName, true)` at AudioEngineDevices.cpp:1407 | "No such device" for a device that exists, when a persisted name differs in case | case-insensitive compare | S | med`

`[D9] Low | DeviceCache.cpp:110-123 | the cache is truncated in place, so a crash mid-write destroys every entry | loadFromFile then fails and AudioEngine.cpp:486 starts empty | silent loss of all hints | temp + rename | S | high`

`[D10] Low | AsioDeviceMatch.h:53-69 | ties go to enumeration order and any single 3-char shared token wins | `score > bestScore` keeps the first equal candidate, so two interfaces from one vendor tie on the vendor token | silently retargeted to the wrong interface | require a margin over the runner-up | S | low`

## Optimisations

`[O1] AudioTelemetry.h:111-117 | bucketed histogram instead of copy+sort of up to 512 floats | O(n log n)→O(n) per stream per UI tick; ~20 µs sort per frame per stream | quantised percentiles | M`

`[O2] DeviceCache.cpp:110-123 + DeviceCache.h:56-64 | write only when dirty, outside the caller's lock; return a view instead of std::optional by value | every successful open rewrites the whole JSON under deviceCacheLock_ (AudioEngineDevices.cpp:1470-1474) and each hit copies a vector plus three strings | lock-held lifetime | S`

## Checked and sound

- `deviceTypeOrder` never offers exclusive to Input/Output for any flag combination and never duplicates; unknown types map to Unknown.
- `InputDelayPlan` settles order-independently, is idempotent, and never goes below `blockFrames + 1`; `max(1, …)` guards zero/negative blocks. `inputBufferRequest`/`smallestSupportedBufferSize` clamp 0, negative and empty input.
- `callbackStalled` handles 32-bit wrap and reversed timestamps; `canReclaimClock` refuses a rate change.
- Reported latency equals applied: `latencySamples` is recomputed from `readDelaySamples` every pull (DeviceStream.cpp:1104-1106). Health thresholds are exact at boundaries and bounded at 128 events.

## Open questions

- `resolveCapabilities` (DeviceCache.cpp:125) has no caller outside its test — dead code?
- Is there cache invalidation on a failed open elsewhere? If so D1 drops to Medium.
- D2/D4/D5/D7/D8 sit in caller code shared with the engine reviewer; dedupe if filed.
