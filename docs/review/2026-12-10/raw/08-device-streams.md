# Device streams and Windows platform glue

Scope: `DeviceStream.h/.cpp` (392/1797), `AudioEngineDevices.cpp` (2534), `WasapiLoopbackCapture.h/.cpp` (80/769), `WindowsEndpointFormat.h/.cpp` (17/276), `DeviceOpenGate.h`, `DeviceBackend.h`, `DeviceControl.h/.cpp`, `DeviceMenu.h/.cpp`, `DeviceNames.h`, `RealtimeThread.h`, `AudioEngineLatency.cpp` (831 -> 862 after 26ca9c4, stage timings only), plus the five device/stream tests. Core policy headers only at the call sites.

Base: code @ `39f6959` (re-reviewed from `09c804f`; `HEAD` `01cb62d` is docs only). A1/A2 anchors re-read and confirmed on current code; `09c804f` (`perf(audio): in-place buffer reconfigure on Apply`, +85 lines in `DeviceStream.cpp`, +145 in `AudioEngineDevices.cpp`) was reviewed separately and its consequences are folded into A7/A8 and D2/D4 below. `0d107dc` and `39f6959` touched this file after that; see *Fixed after this review*.

## Bugs

`[A1] High | WasapiLoopbackCapture.cpp:446-503,218-251 | Packets are decoded with the format from GetMixFormat, read after Initialize was given a different one (2ch float32 under AUTOCONVERTPCM).` `numChannels = jmin(2, ...)` is what Initialize asks for (422-449), but `h.srcChannels`/`h.srcTag`/`h.srcBits` come from a fresh `GetMixFormat` (478-490), which still reports the endpoint mix. `readFrame` then strides the converted buffer by the mix channel count: a 5.1 endpoint reads `frame*6` floats from a `frames*2` packet. Impact: noise and an out-of-bounds read on any non-2ch-float endpoint (stereo float works by coincidence). Fix: decode with the Initialize format. S, high. (Needs a 5.1/7.1 endpoint to confirm; stereo float hides it.)

`[A2] High | DeviceStream.cpp:1188-1203 + AudioEngine.cpp:1470-1516 (now ~1590-1640) | Any captured sample above 0.9 counts as the impulse.` The scan runs over programme material, and on a short window the fade-out gap, whose first sample is the previous peak at gain 1.0. The only gate is `0 < s <= 5 s`, so a loud note is stored as a valid round trip; a true zero-latency loopback can never report (`hit > start` is required). Impact: wrong latency marked valid and used for alignment. Fix: correlated coded impulse, or a single-sample peak with quiet neighbours and a minimum delay. M, med-high.

`[A3] Medium | AudioEngine.cpp:1534-1545 (now 1692-1703) vs DeviceStream.cpp:1174-1179 | pullDuplexInput copies min(2, inputChannels.size()) legs with no mono upmix, while InputCapture::pull copies mono to both.` A mono duplex source on a stereo channel feeds only the left leg. Impact: hard-left, half level. Fix: mirror the upmix when `numDest == 1`. S.

`[A4] Medium | DeviceStream.cpp:392-410,448-449 + WindowsEndpointFormat.cpp:208-213 | SetDeviceFormat receives the same format for the endpoint and mix slots, but only the endpoint format is journaled.` The pre-app mix format is lost, so the restore writes the old endpoint format into both. Impact: the endpoint's shared mix stays changed for every other app. Fix: journal and restore each slot. M.

`[A5] Medium | DeviceStream.cpp:219-303 (duplicate at WindowsEndpointFormat.cpp:106-157) | The endpoint is resolved by friendly name only.` Two identical interfaces collapse onto the first enumerated id, so the app can rewrite and journal a device it did not open. Impact: an unintended device's format changes, and the restore puts the wrong one back. Fix: require a unique match or refuse. S.

`[A6] Low | WasapiLoopbackCapture.cpp:305-312,380,515,539 | Client, capture client and event are process-wide singletons released unconditionally.` A second loopback device frees the first Reader's raw pointers while it pumps. Impact: use-after-free if the type is opened twice. Fix: per-device handles or a refcount. M.

`[A7] Low | DeviceStream.cpp:995-1013 | applyRenderBlockFrames returns at 1003 before reconfiguring delayTarget_ when the delay is unchanged, so the controller keeps the old block size/min/max after a render-block change.` Impact: mis-scaled delay adaptation; unchanged by `09c804f`, and the new `resettleForBufferSize` inherits it. Fix: always update the config. S.

`[A8] Low | DeviceStream.cpp:1297-1302 | audioDeviceAboutToStart refreshes the device buffer size but not the ring or delay plan.` A restart that negotiates a block larger than the ring makes the writer drop every callback. Impact: silent input after a restart, only a dropped-frame count. The `09c804f` Apply path is the exception — it pairs the restart with `resettleForBufferSize` (1052-1056) — so the gap is now limited to restarts the app does not drive. Fix: re-plan before re-arming in the callback too. M.

## Optimisations

`[O1] DeviceStream.cpp:130-478 | The PolicyConfig wrapper, id lookup, format check and journal duplicate WindowsEndpointFormat.cpp; one owner removes ~300 lines and the drift risk between the rewrite and restore paths.` Risk low, effort M.

`[O2] WasapiLoopbackCapture.cpp:204-251 | readFrame switches on srcTag_ per sample; hoist it out and deinterleave per format.` Loopback-thread CPU only. Risk low, effort S.

`[O3] DeviceStream.cpp:708-747 | runOnMessageThreadAndWait polls every 50 ms and is used for each close, buffer settle and format rewrite; wait once on the event and keep the joining check as fallback.` Risk low, effort S.

## Fixed after this review

- `0d107dc` (2026-12-10) closes a defect this pass did not find. At `09c804f`, `InputCapture::applyBufferSize` and `OutputPlayback::applyBufferSize` reported success whenever `actual <= current`, so a shared-mode endpoint that silently ignored the new size (leaving `actual == current`) returned `{}`; `AudioEngineDevices.cpp:356` then stored the *asked* size as `requestedBufferSize` while the device ran another, and every later Apply retried the same no-op. The same check also accepted a driver that handed back something *smaller* than asked. Both now fall back to the full open on any `actual != newSize`. Recorded here rather than above because it is already fixed — but note it shipped green through the text-pin suite, which is direct evidence for `11-T1`.
- `39f6959` hoists the two FIFO rows out of the drift-resampler inner loop. Verified byte-identical: `total == b1 + b2`, the `index < b1` split and both `start` offsets are unchanged, and the exact-read `memcpy` path is untouched.

## Checked and sound

- Capture ring: release-published total, readers behind the mark, cursor re-prime on reset, overrun resync, underrun fade, epoch fan-out. No torn or repeated block.
- Output FIFO: SPSC, +-0.5 % drift cap, interpolation gated before the producer's slot, short-read fade with a ramped recovery.
- Bounded open: the helper owns the stream and the caller touches nothing after a timeout; clock retry keeps a successful reopen and reports the original error only on failure.
- Loopback pump handles SILENT packets and joins before close; the endpoint rewrite is read back; the journal write is atomic. DeviceOpenGate/Control/Menu/Names/RealtimeThread: clean.
- `09c804f` in-place reconfigure: shrink-only by construction (growth is refused and falls through to the full open, which closes the old capture first), the install gate is won before the destructive restart, the map entry is re-checked on return so a replacement capture is never touched, and the capture is kept alive by shared ownership while channels still read it. `0d107dc` then required `actual == newSize` exactly, so a refused or short negotiation also falls through instead of being recorded as success.

## Open questions

- A1 needs a 5.1/7.1 endpoint to confirm GetMixFormat behaviour; stereo float hides it.
- A5 needs field data on duplicate friendly names.
- Does the `09c804f` fast path need the same device-type/clock checks `open()` performs? It keys only on device name, channel count, rate and buffer size, so a preference change (ASIO → WASAPI exclusive) on the same endpoint could take the in-place branch instead of reopening with the newly chosen backend.
- The tests are source-text pins only (see 11-tests-tooling), so no ring, cursor, loopback or latency arithmetic above is behaviourally covered.
