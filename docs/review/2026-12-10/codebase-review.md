# PluginRack — full codebase review

Baseline: code @ `main` `39f6959` (re-reviewed; first pass was @ `09c804f`); `HEAD` `01cb62d` is the
docs commit that added this review and changed no code. 11 domain reviews, every in-scope file read in
full, then the seven later commits re-read on top of them.
Raw evidence: `docs/review/2026-12-10/raw/01…11-*.md` (prefix in the ID column below = that file).
Test baseline on this tree: **621 cases / 800,007 assertions / 0 failures**, exit 0
(`docs/review/2026-12-10/test-run-39f6959.txt`), plus a separate **10-case app suite** (64 assertions,
all passing) that is not in that binary.

> **Status note, 2026-12-27:** this review is a point-in-time record written against `39f6959`; its
> "Bottom line", "Fix first" table and `test_underrun_paths.cpp` findings are stale. Since then the offline
> renderer accepts a plugin factory (06-T1), CI uses `--no-tests=error --timeout 300` (11-T3), the mono-pan
> and fade defects have executed tests (`app/tests/test_mono_routing.cpp`, `test_mono_output.cpp`,
> `test_scene_fade.cpp`), and `test_underrun_paths.cpp` was deleted. Still open when last checked: E4
> (`MultibandBand::kneeDb` is serialised but never read) and 11-T8 (`hang-load` is not registered as a test).

## Method

Each domain was assigned to one reviewer that read every file in it, end to end, and wrote a report
with file:line anchors and a confidence rating. I then re-verified the top findings in source myself,
re-ran the suite, and re-anchored app-side findings to the three commits that landed during the
review (`a6ea128`, `e46178d`, `09c804f`). Seven further commits then landed; the pass was repeated on
the changed surface only (see *Re-review @ 39f6959*). Where a reviewer's claim did not survive my
check it is listed under **Refuted on re-check** rather than silently dropped.

Limits: no hardware was exercised for this pass; device/loopback claims are code-derived unless the
raw report says otherwise. The app was rebuilt at the end of the pass (see *Verification status*).

## Re-review @ `39f6959`

Seven commits landed after the first pass. All of them were read; four touch code, three are docs.
No finding changed severity except `11-T11`, which these commits fixed — but `0d107dc` also **fixed a
defect the first pass missed**, and the two performance rewrites were checked for equivalence.

| Commit | Touches | Verdict |
|---|---|---|
| `0d107dc` | `DeviceStream.cpp` | **Fixes a missed bug.** Correct; closes a silent-refusal wedge. |
| `60187b3` | `tests/test_underrun_paths.cpp` | Fixes the red pin (`5` → `7`, callers named). Suite green. Caveat under `11-T11`. |
| `1c41732` | `MultibandEffect.cpp/.h` | Detector clamp moved to linear gain. **Verified equivalent**; ~2.6× faster. |
| `39f6959` | `DeviceStream.cpp` | FIFO rows hoisted out of the resampler loop. **Verified byte-identical.** |
| `8b65acc`,`8c66c31`,`b7bb0b7` | `docs/`, `AudioEngine.h` | F12 measurement gate → **no-go**. Docs only; see *Plan status*. |

**The missed defect, now fixed** — worth recording because of what it says about the suite. At
`09c804f`, `applyBufferSize` returned success whenever `actual <= current`. On a shared-mode endpoint
that silently ignores the requested size, `actual == current`, so the call reported `{}`; the caller
then stored the *asked* size at `AudioEngineDevices.cpp:356` while the device ran a different one, and
every later Apply retried the same no-op. A driver handing back something *smaller* than asked was
accepted too. `0d107dc` falls back to the full open on any `actual != newSize`, which is right. This
shipped and broke with **no test failure** — the closest thing to coverage was a call-count pin. That
is the concrete cost of `11-T1`.

**Check on the two perf commits.** `1c41732` replaces `gainToDb`/`dbToGain` with
`thresholdGain/max(env, kDenormalFloor)` clamped to `[rangeGain, 1]`. Both forms reduce to
`10^(-min(over, -range)/20)` when compressing and `10^(min(under, range)/20)` when expanding, and both
saturate at the same bound once the level is under `kDenormalFloor` (the old `gainToDb` silence clamp
is now the divisor floor). No behaviour change found, and the ~102.5 → 38.7 µs figure is consistent
with removing a `log10` and a `pow` per sample per band. `39f6959` is a pure pointer hoist:
`total == b1 + b2`, the `index < b1` split and both `start` offsets are unchanged, and the exact-read
`memcpy` branch is untouched.

**Not re-reviewed:** the merge `97ba1c3` also deleted four unused root icon files. No code impact.

## Plan status

`docs/superpowers/plans/2026-12-10-shadow-swap.md` (F12, one-strip shadow swap) is **closed as
no-go**, and the plan file now says so. Its Task 1 gate ran on 2026-12-10: wholesale 6.56-6.70 s /
122-124 MB, per-strip 6.62-6.70 s / 123-125 MB, 0 render misses and 0 underruns both ways. +0.8 %
elapsed is inside run-to-run noise and peak working set is identical, because both shapes instantiate
the same plugins. Tasks 2-4 are design records only; Task 5's comment fix landed with the verdict.

Two things in that write-up are worth keeping visible, because they are live risks rather than
measurement notes:

- The `--recall-probe` **wedges** (no output, process must be killed) when the clock switches
  mid-run — System Default → Realtek at ~21-34 s. Every clean run finished inside ~22 s. This is a
  reproducible hang in a diagnostic path, and it sits next to `04-D6`/`08-A8` (clock reopen and ring
  re-plan) as the same class of problem.
- The `recall-8ch-heavy` / `test` saves are **value-only** pairs per `diffSceneMix`, so a same-save
  recall never reaches either commit and cannot gate F12. A derived structural save exists for any
  retry.

## Bottom line

1. **A hard-panned mono channel goes silent on every bus and output.** Mono strips keep signal in
   channel 0, but sends and routes read channel 0 for *both* legs after the pan gain has already
   zeroed it (`09-R1`). This is the single most damaging defect found.
2. **The offline renderer silently drops every VST insert.** `renderSine` never supplies a plugin
   factory, so `MixerEngine` builds no chain; the CLI exits 0 and `--require-signal` is satisfied by
   the built-in tone (`06-T1`, `11-T2`). Anything that relies on the bounce being the mix is wrong.
3. **The suite cannot see most of the audio behaviour it claims to protect.** 128 of the 129
   `test_underrun_paths.cpp` cases assert on source text; exactly one (a two-thread `DeviceOpenGate`
   CAS test) executes product code (`11-T1`, `09-R7`). Render order, the scene fade, the mono fold,
   mono sends and FIFO behaviour pass by construction.
4. ~~`main` is **red**~~ — **fixed** in `60187b3`; the suite is green on `39f6959` (621 / 800,007 / 0).
   The pin had been red since `09c804f`, not from local edits.
5. **Recall can brick saving.** A scene whose strip layout no longer matches its input mapping is
   applied anyway; the right channel goes silent and the next save is rejected by the validator
   (`05-S1`).
6. **Saving while an editor is open can kill that editor and store an empty state** (`07-P1`), and
   **adding a scan folder is forgotten every launch** (`07-P4`).
7. The engine's live/offline split diverges in ways null tests will not catch: trim placement, VST
   chain order, and flipped/phase/mono handling exist live but not in the bounce (`03-M1…M3`).

## Fix first

| ID | Where | What happens | Why it matters | Fix | Effort |
|---|---|---|---|---|---|
| 09-R1 | `AudioEngine.cpp:1208,1472` | mono strips send ch0 on both legs, after `pan` scaled ch0 by `cos(theta)` | `pan=+1` ⇒ silence at every bus/output; centre is −3 dB | upmix mono to stereo before pan, then read ch1 | S |
| 06-T1 / 11-T2 | `OfflineRenderer.cpp:26-30` | no plugin factory ⇒ `MixerEngine.cpp:176-201` skips all insert rows | bounce ≠ mix, exit 0, `--require-signal` still passes | inject a factory, or fail when a chain contains an insert | M |
| 11-T1 / 09-R7 | `tests/test_underrun_paths.cpp` | 128/129 cases assert on source text | render/fade/fold/send regressions ship green (this review found several) | delete; port ~12 behaviours against real buffers | L |
| 05-S1 | `SceneDocument.cpp:23-31,268-320`, `MainComponent.cpp:1682-1686` | a scene mix copies `layout` but never `inputChannels` | right channel silent, then `SceneValidator` refuses the next save | remap or refuse the layout change; validate the merged scene | M |
| 03-M1…M3 | `MixerEngine.cpp:101,637-638,460-466` | offline applies trim post-chain, runs all VSTs last, ignores flip/phase-flip/mono | compressors see untrimmed input; chain order changes the file | mirror the live order | M |
| 09-R2 | `AudioEngine.cpp:1511-1528` | fade counter decremented inside the per-output loop | only output 1 ramps; all others jump from silence to full | ramp once, apply to all, decrement once | S |
| 09-R3 | `AudioEngine.cpp:1500-1505` | mono output copies L over R | right-only bus/FX content is discarded | sum `(L+R)*0.5`, fold before the swap | S |
| 08-A1 | `WasapiLoopbackCapture.cpp:446-503` | packets decoded with a fresh `GetMixFormat`, not the format `Initialize` negotiated | 5.1/7.1 endpoint ⇒ noise + out-of-bounds read | decode with the Initialize format | S |
| 04-D1 | `AudioEngineDevices.cpp:848-852` | a cached buffer size is a hard request; no cache erase | one poisoned entry silences that strip on every launch | retry once with 0 and erase the entry | S |
| 01-E1 | `LimiterEffect.cpp:144-152` | gain releases before the peak leaves the look-ahead | measured **+14.5 dB** over ceiling at 1 ms release (4-sample burst) | hold gain for `lookahead` samples | M |
| 11-T3 | `ci.yml:147-155` | `ctest -R` exits 0 when nothing matches | a renamed target makes the whole app job a no-op | `--no-tests=error --timeout 300` | S |
| 10-U1 | `DynamicsWindow.h:46-48` + `ChannelStrip.cpp:445-453` | `closeButtonPressed` → `onClose` → `delete window` | object destroyed inside its own button dispatch (UB) | EQWindow's `callAsync`+`SafePointer` pattern | S |

## Findings by area

Severity is the domain report's; `Critical` = crash/silence/lost audio, `High` = audible corruption,
wrong render or a broken contract, `Medium` = subtle or performance cliff, `Low` = hygiene.

Four rows are one defect seen from two sides, kept under both areas so each raw report stands alone:
`06-T1` = `11-T2` (offline inserts), `09-R7` = `11-T1` (text-pin suite), `08-A3` shares `09-R1`'s
mono root cause, and `03-M3` / `09-R3` both concern mono output but in different engines.

### Core effects — `01`
| ID | Sev | Location | Defect |
|---|---|---|---|
| E1 | High | `LimiterEffect.cpp:144-152` | ceiling exceeded during release (measured +14.5/+7.4/+2.4 dB at 1/5/20 ms) |
| E2 | High | `EqEngine.cpp:107-111,227-229` | re-enabling a delay replays the frozen ring (measured peak 0.5 of old audio) |
| E3 | Med | `DynamicsEffect.cpp:168-169` | gate opens at the release rate and closes at the attack rate |
| E4 | Med | `MultibandEffect.h:43` | `kneeDb` is serialised and validated but never read |
| E5 | Med | `EqEngine.cpp:130-139` | fractional delay is linear interpolation (2 dB @10 k, 6 dB @18 k) |
| E6 | Med | `MixerEngine.cpp:840` | render blocks on `dsp_->mutex` held by allocating setters |
| E7 | Low | `LimiterEffect.cpp:102`; `MultibandEffect.cpp:151` | bypass freezes the look-ahead ring and gain state |
| E8 | Low | `SpectralDenoiserEffect.cpp:298-300` | `clamp(NaN,…)` passes NaN into the dry/wet blend |
| E9 | Low | `MultibandEffect.cpp:177,194,201,334` | trims/thresholds not finite-checked |
| E10 | Low | `LimiterEffect.cpp:157`; `MultibandEffect.cpp:319,329` | meter values cross threads without atomics |

### Feedback suppressor and meters — `02`
| ID | Sev | Location | Defect |
|---|---|---|---|
| C1 | High | `FeedbackSuppressorEffect.cpp:1015` | lowering Strength deletes notches between samples (step to −24 dB, click) |
| C2 | Med | `FeedbackSuppressorEffect.cpp:673-676` | high-band peak floor uses the global max, so bass masks 1–2 kHz rings |
| C3 | Med | `LoudnessMeter.h:53-55` | "400 ms average" is a one-pole with a 0.4 s time constant |
| C4 | Low | `FeedbackSuppressorEffect.cpp:1233-1246` | close dwell not reset, so history is dropped after 1.88 s not 2 s |
| C5 | Low | `FeedbackSuppressorEffect.cpp:1195-1201` | bypass publishes 0 notches but keeps them active; `resetGate()` refills 16 k samples/block |
| C6 | Low | `FeedbackSuppressorEffect.cpp:1181-1190` | notch publish is relaxed on both sides |
| C7 | Low | `FeedbackSuppressorEffect.cpp:1108` | merge jumps depth (0.75 coefficient vs 0.25 elsewhere) |

### Mix engine / insert chain — `03`
| ID | Sev | Location | Defect |
|---|---|---|---|
| M1 | High | `MixerEngine.cpp:101` | trim folded into the post-fader gain instead of the strip input |
| M2 | High | `MixerEngine.cpp:637-638` | every VST runs as one block after all built-ins |
| M3 | High | `MixerEngine.cpp:460-466` | offline ignores `flipped`, `eqPhaseFlip` and mono output layout |
| M4 | Med | `MixerEngine.cpp:409-438` | route delays frozen at prepare, but EQ bypass can enable a 0–1000 ms delay later |
| M5 | Med | `MixerEngine.cpp:921-922` | taps read with the route's frame count, pushed with the channel's |
| M6 | Med | `MixerEngine.cpp:175-183` | a slot with no chain row runs offline, is never billed latency, and never runs live |
| M7 | Med | `MixerEngine.cpp:810-829` | stopped-channel fast path freezes plugin tails across the stop |

### Device and clock policy — `04`
| ID | Sev | Location | Defect |
|---|---|---|---|
| D1 | High | `AudioEngineDevices.cpp:848-852` | cached buffer size sent as a hard request; no erase on failure |
| D2 | High | `DeviceStream.cpp:998` | first underrun freezes the delay plan for the session; also defeats `09c804f`'s re-settle |
| D3 | Med | `DeviceCache.h:49` | a future timestamp never goes stale |
| D4 | Med | `AudioEngineDevices.cpp:1452-1460` | cache keyed by endpoint but records are per-role; an input record wipes the output record |
| D5 | Med | `DeviceTypePolicy.h:41-49` | WASAPI exclusive ranks above ASIO despite the ASIO-first rationale |
| D6 | Med | `ClockFailover.h:94-106` | reclaim can become permanently impossible; a refused attempt still burns a try |
| D7 | Med | `LatencyProfile.h:156-165` | after a refusal the profile keeps descending into sizes just proven unavailable |
| D8 | Med | `DeviceStream.cpp:528` | device resolution case-sensitive where every other path is insensitive |
| D9 | Low | `DeviceCache.cpp:110-123` | cache truncated in place; a crash loses every entry |
| D10 | Low | `AsioDeviceMatch.h:53-69` | ties go to enumeration order; one shared 3-char token wins |

### Scene model and validation — `05`
| ID | Sev | Location | Defect |
|---|---|---|---|
| S1 | High | `SceneDocument.cpp:23-31` | layout recalled with the live mapping; mismatch silences ch1 and blocks the next save |
| S2 | Med | `SceneValidator.cpp:955-989` | `audio.inputBuffer`/`outputBuffer` never range-checked |
| S3 | Med | `SceneCodec.cpp:574,615` | `colourHue` NaN passes validation, saves as `null`, then throws on load |
| S4 | Med | `SceneValidator.cpp:163-239` | duplicate ids unvalidated for multiband, de-esser, limiter, feedback suppressor |
| S5 | Med | `SceneCodec.cpp:894-1014` | caps enforced only after the whole document is materialised |
| S6 | Med | `SceneCodec.cpp:918-979` | a document scene's own `schemaVersion` is trusted and re-migrated |
| S7 | Low | `Scene.h:151-159` | legacy untyped item tap resolved at render time but never pinned on save |
| S8 | Low | `SceneAvailability.cpp:10-27` | empty device id reported "unavailable"; no plugin notion |
| S9 | Low | `CaptureCursor.h:175-176` | `targetDelay_` written by two different audio callbacks |
| S10 | Low | `SceneCodec.cpp:1009-1011` | decode errors name no scene/strip/key |

### Telemetry, WAV and CLI — `06`
| ID | Sev | Location | Defect |
|---|---|---|---|
| T1 | Crit | `OfflineRenderer.cpp:26-30` | all VST inserts dropped offline; exit 0; `--require-signal` passes |
| T2 | High | `OfflineRenderer.cpp:41-83` | no PDC compensation and no tail flush |
| T3 | High | `WavWriter.cpp:62-89` | destination truncated up front, no temp+rename |
| T4 | Med | `WavWriter.cpp:30-36` | 16-bit only; no float option, no clip count |
| T5 | Med | `AudioTelemetry.h:232-249` | the window roll zeroes ongoing underruns ⇒ health flickers green |
| T6 | Med | `main.cpp:157-158` | uncaught `std::stoi` ⇒ terminate instead of exit 1 |
| T7 | Med | `AudioTelemetry.h:119-124` | worst-over-block uses P99, excluding the block that missed |
| T8 | Med | `main.cpp:237-241` | `--require-signal` passes DC/noise and fails intentional +0 dBFS tests |
| T9 | Med | `main.cpp:1-11,82-83` | ANSI-only paths: non-ACP directories fail |
| T10 | Low | `main.cpp:124-137,204-210` | missing file reported as "too large"; `CON.wav` "succeeds"; `<1` frame accepted |

Also: `AudioTelemetry.h:59-69` copies `slot.sample` non-atomically on both sides (race, masked by the
second stamp check).

### Plugin host, IPC — `07`
| ID | Sev | Location | Defect |
|---|---|---|---|
| P1 | High | `PluginHost.cpp:879-896` | 500 ms `getState` timeout calls `abort()` ⇒ kills the editor, stores an empty blob |
| P2 | Med | `PluginUiHostClient.cpp:249-259` | refused / oversized state is indistinguishable from "no state" |
| P3 | Med | `PluginParamMirror.h:30-34` | `resize()` swaps the vector under a concurrent `markDirty()` |
| P4 | Med | `PluginLibrary.cpp:208-236` | extra scan folders never restored (`loadedFolders.clear()` first) |
| P5 | Med | `PluginUiHostClient.cpp:368-390` | `close()` can freeze the message thread ~6 s per editor |
| P6 | Med | `RestrictedHost.cpp:447-451,473` | torn read acked with the previous block under a new `numFrames` |
| P7 | Low | `PluginProcessHost.cpp:176-179` | reading diagnostics kills a live child |
| P8 | Low | `PluginUiHost.cpp:117-125` | `UiParamListener::push` locks on the editor render thread |
| P9 | Low | `PluginHost.cpp:2028-2037` | two writers to `cachedLatencySamples_`/`childLatencySeen_` |

### Device streams and Windows glue — `08`
| ID | Sev | Location | Defect |
|---|---|---|---|
| A1 | High | `WasapiLoopbackCapture.cpp:446-503` | decode format ≠ negotiated format ⇒ OOB read on non-stereo endpoints |
| A2 | High | `DeviceStream.cpp:1188-1203` | any sample > 0.9 counts as the latency impulse |
| A3 | Med | `AudioEngine.cpp:1692-1703` | duplex mono input copied to one leg only (same root as 09-R1) |
| A4 | Med | `DeviceStream.cpp:392-410` | only the endpoint format is journaled; the shared-mix slot stays changed |
| A5 | Med | `DeviceStream.cpp:219-303` | endpoint resolved by friendly name; duplicates collapse onto the first |
| A6 | Low | `WasapiLoopbackCapture.cpp:305-312` | process-wide singletons freed unconditionally (UAF if opened twice) |
| A7 | Low | `DeviceStream.cpp:995-1013` | `applyRenderBlockFrames` returns before reconfiguring `delayTarget_` |
| A8 | Low | `DeviceStream.cpp:1297-1302` | `audioDeviceAboutToStart` does not re-plan the ring; `09c804f` covers only the Apply path |

### Live render engine — `09`
| ID | Sev | Location | Defect |
|---|---|---|---|
| R1 | Crit | `AudioEngine.cpp:1208,1472` | mono sends/routes read ch0 for both legs ⇒ hard-right pan silences the channel |
| R2 | High | `AudioEngine.cpp:1511-1528` | scene fade consumed by the first output; the rest hard-cut |
| R3 | High | `AudioEngine.cpp:1500-1505` | mono output fold copies L over R |
| R4 | Med | `AudioEngine.cpp:1292-1295` | an overrun silences the rest of the block; the next resumes at full level |
| R5 | Med | `AudioEngine.cpp:1483-1488` | output pre-insert key taken before the fold/swaps |
| R6 | Low | `AudioEngine.cpp:882,908-909` | side-chain decay per slice, so fall time changes with slicing |
| R7 | Low | `tests/test_underrun_paths.cpp:367-414` | render order/fade/fold/sends only asserted by grepping source |
| R8 | Low | `AudioEngine.cpp:878,897` | `fillSideChain` early return leaves stale key audio |
| R9 | Low | `AudioEngine.cpp:787-798` | render-miss path never advances the scene fade |
| R10 | Low | `AudioEngine.cpp:1492-1505` | "Flip L/R" runs before the mono fold, so it is a no-op there |

### UI shell, rack, mixer — `10`
| ID | Sev | Location | Defect |
|---|---|---|---|
| U1 | High | `DynamicsWindow.h:46-48` | effect windows delete themselves inside `closeButtonPressed` |
| U2 | Med | `MixerComponent.cpp:612-619` | chain rows keep a 14 px floor and can squeeze the fader/mute to zero |
| U3 | Med | `MiniButton.h:64-73` | remove fires on `mouseDown`; dragging off still deletes |
| U4 | Med | `PatchesView.cpp:441,526-527` | open card and drag index are positional across a rebuild |
| U5 | Med | `RackView.cpp:414-415` | header `LevelMeter` re-created on every refresh ⇒ peak hold lost |
| U6 | Low | `SideChainBar.cpp:137-150` | bar left targetless after a failed `beginSceneRestore` |
| U7 | Low | `ChannelStrip.cpp:419-427,1108-1110` | Gate row opens a panel built from the Compressor; gate-only channel opens nothing |
| U8 | Low | `RackView.cpp:382-443` | empty selection leaves the old strip's labels and meter |
| U9 | Low | `StripDialog.cpp:113-120` | 3-digit hex silently ignored |
| U10 | Low | `IoView.cpp:55,176-210` | `selectedOutputId` never cleared when the output disappears |

### Tests, CI and tooling — `11`
| ID | Sev | Location | Defect |
|---|---|---|---|
| T1 | Crit | `tests/test_underrun_paths.cpp` | 128/129 cases only assert on source text; 1 executes code |
| T2 | Crit | `OfflineRenderer.cpp:26-29` | (same as 06-T1) offline render drops all inserts |
| T3 | High | `ci.yml:147-155` | `ctest -R` zero-match exits 0 ⇒ app job silently green |
| T4 | Med | `build-and-copy.ps1:4-6,94-99` | hardcoded VS18/Release; both JUCE patch calls ignore `$LASTEXITCODE` |
| T5 | High | `render_cli/main.cpp:78-262` | all 8 exit paths and the success path untested |
| T6 | High | `test_offline_render.cpp:165,190` | both cases skip 250 ms; no tail or latency case |
| T7 | Med | `test_scene_validator.cpp:618-636` | the `for` wraps only one `push_back`; the "many inserts" case is vacuous |
| T8 | Med | `FaultPlugin.cpp:78` | `hang-load` is never registered as a test |
| T9 | Med | `app/CMakeLists.txt:186` | app tests default-off and outside the sanitizer job |
| T10 | Med | `tests/CMakeLists.txt:4` | the test target has no `/W4 /WX` |
| T11 | Fixed | `test_underrun_paths.cpp:1780` | the red pin (`5` → `7`) was fixed in `60187b3`; suite green |
| T12 | Low | `test_offline_render.cpp:40-60` | fixed temp names in the system temp dir |
| T13 | Low | `commit-message-check.yml` | rejects any `Co-authored-by`, including humans |
| T14 | Low | `tests/support/AllocCounter.h` | no allocation assertion on any callback path |

## Optimisations

| ID | Where | Change | Basis | Risk | Effort |
|---|---|---|---|---|---|
| 01-O1 | `MultibandEffect.cpp:184-201` | hoist per-chunk band constants into `rebuild()` | ~24 libm calls/block/strip | none | S |
| 01-O2 | `MultibandEffect.cpp:295` | meter dB off the per-sample path | 1024 `log10`/block/strip, ≈5–10 µs of 39–48 µs | test pins | S |
| 01-O3 | `MultibandEffect.cpp:232-244` | block-filter the detector | 32 flush branches/sample | needs scratch | M |
| 01-O4 | `LimiterEffect.cpp:131-143` | interpolate only near the ceiling | 64 MAC + 8 abs/sample | ringing safety | S |
| 01-O5 | `SpectralDenoiserEffect.cpp:464-475` | skip per-side masks when linked; unpack once | ~2 divides/bin + duplicate unpack, ~10–15 % | none | S |
| 01-O6 | `SpectralDenoiserEffect.cpp:433-438` | bypass without the STFT/mask work | ~73 µs/block/strip saved | flush on un-bypass | M |
| 02-O1 | `FeedbackSuppressorEffect.cpp:595-608` | skip sqrt/scan above the band's top bin | ~4000 sqrt + scan, ≈15 µs of a 175–190 µs spike | keep bins zeroed | S |
| 02-O2 | `FeedbackSuppressorEffect.cpp:1292-1319` | flush detector state per chunk | 32 calls/frame | denormal window | S |
| 02-O3 | `FeedbackSuppressorEffect.cpp:583-612` | gate the 8192-point FFT on visible low-band energy | ~100–150 µs on bass-free passes | sensitivity tuning | M |
| 02-O4 | `FeedbackSuppressorEffect.cpp:543-565` | real-input FFT for the high band | ~10–15 µs | extra path | M |
| 03-O1 | `MixerEngine.cpp:1019-1043` | push bus compensation only when read | 2×frames copies/bus | low | S |
| 03-O2 | `MixerEngine.cpp:883-897,1111-1170` | fuse peak loops into gain/pan and the device write | 2–4 % at 32 outputs | low | S |
| 03-O3 | `MixerEngine.cpp:939-947` | skip buses with no sends/routes | 13 dead strips in a 16-bus scene | low | S |
| 03-O4 | `MixerEngine.cpp:837-844,981,1077` | take `dsp_->mutex` once per render | ~70 RMW/block | longer hold | S |
| 03-O5 | `OfflineRenderer.cpp:22-84` | FTZ/DAZ around the render loop | denormal tails | low | S |
| 04-O1 | `AudioTelemetry.h:111-117` | bucketed histogram instead of copy+sort | O(n log n)→O(n), ~20 µs/tick/stream | quantised percentiles | M |
| 04-O2 | `DeviceCache.cpp:110-123` | write only when dirty, outside the caller's lock | whole JSON per open | lifetime | S |
| 06-O1 | `WavWriter.cpp:85-87` | 4–64 KiB staging buffer, one write per block | 11.5 M 2-byte writes per 60 s stereo | low | S |
| 06-O2 | `AudioTelemetry.h:59-61` | plain `++` on the sequence | one locked RMW/callback | low | S |
| 07-O1 | `PluginHost.cpp:1691-1697` | publish the editor tap only while visible | 2×frames copies/block while hidden | low | S |
| 07-O2 | `PluginProcessHost.cpp:436-449` | use `interleaveSamples` | 2×480 moves/block/child | bit-exact | S |
| 07-O3 | `PluginLibrary.cpp:182-198` | cache the VST3 default locations | format rebuilt per menu | low | S |
| 08-O1 | `DeviceStream.cpp:130-478` | one owner for the PolicyConfig/journal duplicate | ~300 lines, removes drift | low | M |
| 08-O2 | `WasapiLoopbackCapture.cpp:204-251` | hoist the per-sample format switch | loopback thread | low | S |
| 08-O3 | `DeviceStream.cpp:708-747` | wait once on the event instead of polling every 50 ms | per close/settle/format | low | S |
| 09-O1 | `AudioEngine.cpp:1491-1505` | row pointers for flip/fold | ≈6.1 M bounds-checked calls/s | low | S |
| 09-O2 | `AudioEngine.cpp:853-854,1217-1218` | drop the second `applyGain` | two passes/strip/block | low | S |
| 09-O3 | `AudioEngine.cpp:1386-1389` | drop the overwritten pre-chain tap copy | one copy/bus/block | low | S |
| 10-O1 | `RackView.cpp:4088-4145` | one `{type, factory}` table for `insertBuiltIn` | ~50 lines | low | S |
| 10-O2 | `RackView.cpp:3967-4076` | dispatch table for `setBuiltInBypass` | ~110 → ~35 lines | low | S |
| 10-O3 | `RackView.cpp:2725-3140` | one opener helper with per-effect hooks | ~200 lines | medium | M |
| 11-O1 | `tests/test_underrun_paths.cpp` | delete | 3,170 lines, 128 of 129 cases source-text only | none | L |
| 11-O2 | `.github/actions/core-ci/action.yml` | `--no-tests=error --timeout 300` | closes 11-T3 | intended | S |
| 11-O3 | `tests/CMakeLists.txt:4` | split per subsystem | build parallelism, per-target warnings | boilerplate | M |
| 11-O4 | `OfflineRenderer.cpp:22` | inject `IPluginFactory*` | unblocks 06-T1/11-T6 | one parameter | S |
| 05-O1 | `SceneDocument.cpp:268-372` | in-place prune; validate by reference | 32-scene save copies the session ~64× | message thread | M |
| 05-O2 | `SceneDiff.cpp:99-192` | one route map instead of linear `findRoute` | ~1 M comparisons at 1024 routes | low | S |

## Refuted on re-check

Claims from earlier passes (or from a reviewer in this pass) that do **not** reproduce:

- **Side-chain bar use-after-free across a scene recall** (initially filed Critical in `10`). Refuted:
  both recall paths call `router.releaseDockedEditor()` (`MainComponent.cpp:2265,2309`) → 
  `RackView::releaseEditorsNow()` → `sideChainBar.clearTarget()` (`RackView.cpp:1373-1375`) *before*
  the engine call; plugin removal goes through `pluginRemovingHook` (`MainComponent.cpp:422`) to the
  same place. Only the cosmetic failure path remains (`10-U6`).
- **The three pre-insert keys sit at three different gain stages.** Refuted: all are post-trim,
  pre-chain, pre-fader (`AudioEngine.cpp:851-859,1215-1222,1483-1488`).
- **`renderEpoch_` is bumped and never read.** Refuted: it feeds `pull(..., epoch)` at
  `AudioEngine.cpp:810/843`.
- **`Output::flipped` is documented as polarity invert.** Refuted: no doc claims polarity; it is an
  L/R swap (`AudioEngine.h:357`, `Scene.h:222`). The real defect is that it is a no-op in mono
  (`09-R10`).
- **The limiter's inter-sample guarantee is delivered.** Only partly: multiband's dB round-trip was
  fixed, but the look-ahead ceiling bug (`01-E1`) breaks the limiter claim by up to +14.5 dB.
- **"Gate raises the open Compressor panel"** as a High: it is a mislabel plus a gate-only dead end
  (`10-U7`), not a wrong-panel edit path.

## What the tests actually protect

- `pluginrack_tests`: 621 cases, 800,007 assertions, 2.8 s, **0 failing** on `39f6959`.
- `test_underrun_paths.cpp`: 129 cases, **1 behavioural** (a 500-run two-thread `DeviceOpenGate` CAS
  test), 128 source-text cases, 183 `readSource` calls. Unprotected by construction: render order,
  scene-swap fade, mono fold, mono sends, FIFO depth, loopback/latency probe arithmetic, device
  close/open threading — and the in-place buffer negotiation bug `0d107dc` had to fix.
- `pluginrack_app_tests`: **10 executed cases** / 64 assertions, all passing on `39f6959`. Three files:
  `test_staged_commit.cpp` (4 — staged/wholesale commit, incl. strip-identity reuse),
  `test_parameter_metadata.cpp` (4 — child reply parsing), `test_level_meter.cpp` (2). Not in the local
  621; default-off locally, CI builds it. The first pass undercounted this as "4 cases" by reading only
  `test_staged_commit.cpp`.
- Offline render: no insert can load (`06-T1`), neither test covers latency or tail, both skip 250 ms.
- Fault modes: 11 of 12 wired; `hang-load` is not.
- `render_cli`: 8 exit paths, none tested.
- Sanitizers: core only; the app (the concurrency-heavy code) is outside ASAN/UBSAN.

## Verification status

- **No product source or configuration was modified by this review.** The only files written are the
  review itself and the F12 plan's status/gate checkboxes. Nothing in the *Fix first* table is applied.
- Re-review on `39f6959`: `tools/build-and-copy.ps1` exited 0 and did a real compile this time (101
  ninja steps — the first pass's run was "no work to do"), so the perf commits and the merge are
  compiled, and root `PluginRack.exe` + `.pdb` are current.
- The suite was rebuilt and run on `39f6959`: 621 cases / 800,007 assertions / **0 failures** / exit 0
  (`docs/review/2026-12-10/test-run-39f6959.txt`). The earlier `09c804f` run, with its 1 failure,
  remains in `test-run.txt` as the record of the red window.
- `pluginrack_app_tests` was built and **run** in this pass: 10 cases / 64 assertions / all passed /
  exit 0. (That suite is default-off locally, so this needed an explicit `cmake --build --target
  pluginrack_app_tests`.)
- The app was running throughout most of the review and is now closed; no system input was sent.

## Open questions

1. Is `pan` meant to position a mono channel across buses/outputs, or only in the direct path? `09-R1`'s
   fix depends on the intended law.
2. Is the mono output fold meant to sum or average? `MixerEngine`'s upmix is a copy, a different
   convention from the one `09-R3` proposes.
3. Is `MixerEngine` meant to be bit-exact with the live engine? `03-M1…M3` are cases where offline and
   its tests agree while the app differs — which side is authoritative?
4. Should `PluginLibrary` persist user scan folders at all? `loadedFolders.clear()` at
   `PluginLibrary.cpp:214` is deliberate hardening, so `07-P4` is a feature gap, not a regression.
5. JUCE is present on disk, so check its `removeListener` against an in-flight callback — that
   decides the severity of `07-P3`.
6. Is the 14.5 dB limiter overshoot acceptable because the default release is 100 ms (`01-E1`), or is
   the ceiling meant to hold at every release time?

## Suggested order

1. Stop the bleeding: `09-R1`, `09-R2`, `09-R3`, `06-T1`, `05-S1` (all small, all audible/data-losing).
   None of these are touched by the seven new commits.
2. Make the suite honest: replace the text pins with the ~12 real behaviours (`11-T1`). The red pin is
   already fixed (`60187b3`), so this is now the whole job — and `0d107dc` is a fresh example of a real
   bug that shipped green through those pins. Everything else stays invisible until this is done.
3. Close the build/CI holes: `11-T3` (`ctest --no-tests=error`), the unchecked patch step (`11-T4`),
   app tests in CI and under sanitizers (`11-T9`).
4. Offline parity and IO: `03-M1…M3`, `06-T2`, `06-T3`.
5. Device robustness: `04-D1`, `04-D2`, `08-A1`, `08-A2`. The `--recall-probe` wedge on a mid-run clock
   switch belongs here too — same clock-reopen class as `04-D6`.
6. Core DSP: `01-E1`, `01-E2`, `02-C1`, then the medium set.
7. UI polish: `10-U1` (UB first), then the rest.

Closed since the first pass: `11-T11` (red pin), and F12 (one-strip shadow swap) is now formally
no-go — do not schedule Tasks 2-4 of `docs/superpowers/plans/2026-12-10-shadow-swap.md`.
