# Live render engine

Scope: `app/src/AudioEngine.{h,cpp}` (1690/4670), `AudioEngineScene.cpp` (1363), `AudioEngineInternal.*`, `AudioEngineLatency.cpp`; cross-checks `DeviceStream`, `PluginHost`, `core/src/MixerEngine.cpp`, `Scene.h`; tests `test_underrun_paths.cpp`. Base HEAD `cdd6d8e`; tests rebuilt 621 cases / 800,007 assertions; `PluginRack.exe` untouched.

## Bugs

- [R1] Critical | AudioEngine.cpp:1208, 1472 (pan 1109-1110) | mono send/route right legs read the left tap, so pan only attenuates | a mono input writes ch0 only (`DeviceStream.cpp:1114-1125`); pan scales ch0 by cos, ch1 by sin; `rightTap = 0` reads ch0 for both legs | `pan = +1` gives `cos = 0`, so the channel vanishes from every bus and output; `pan = -1` sends both legs full. Defaults are mono (`Scene.h:207`) | upmix mono before pan, then `rightTap = 1` | S | high
- [R2] High | AudioEngine.cpp:1511-1528 (fade set AudioEngineScene.cpp:1072-1074, 1285-1287) | the scene-swap fade is stepped once per output; only the first ramps | `fadeRemaining` is decremented inside the per-output loop and indexes the ramp | with N outputs, output 1 ramps and 2..N jump from silence to full: a click on all but the first | build one ramp, apply to all, decrement once | S | high
- [R3] High | AudioEngine.cpp:1500-1505 | the mono output fold copies L over R, discarding R | `setSample(1, i, getSample(0, i))` after the chain and after the swap at 1492-1498 | right-only content from a stereo bus or FX return vanishes; a copy also loses the correlated-level gain of a fold | sum `(L+R)*0.5`, and fold before the swap | S | high
- [R4] Medium | AudioEngine.cpp:1292-1295, 1285-1288 | an overrun silences the rest of the block, then the next block resumes at full level | `budgetSpent()` clears `[start, frames)` and later `processOutputStage` calls clear whole strips; nothing ramps; the device fade-in is only armed by `pushSilence` (794) | each overrun is a hard step to silence and back, more than the "one slice" claimed at 813 | ramp the cleared tail and the next block in, or hold the last good block | M | med
- [R5] Medium | AudioEngine.cpp:1483-1488 vs 1500-1505 | the output pre-insert key is captured before the mono fold and the flip | the key copies the stereo sum; fold and swap run after the chain | an insert on a mono output keys off the discarded right channel (a stereo-linked compressor ducks on unheard content) | capture the key after fold/swap | S | med
- [R6] Low | AudioEngine.cpp:882, 908-909 | side-chain key release is per slice, not per sample | `* 0.85f` runs once per `fillSideChain` call | at 4 slices the key falls 4× faster than at 1; display only (`:3972`) | decay by `count` samples | S | med
- [R7] Low | tests/test_underrun_paths.cpp:367-414 (helper 21-25) | render order, fade, fold and mono sends are asserted by grepping source | `readSource()` + `contains(cpp, "channel->eqTap.writeTap(false")`; no test calls `render()` | R1-R5 pass CI by construction: text keeps its shape while behaviour breaks | extract those steps into a header-only helper and test real buffers | M | high
- [R8] Low | AudioEngine.cpp:878, 897 | `fillSideChain` returns early without resetting state | 878 returns before the `clear` at 879; 897 returns after it but before the key update | a short source leaves stale key audio and freezes `sideChainKeyPeak` | clear and decay on every exit path | S | med
- [R9] Low | AudioEngine.cpp:787-798 | the render-miss path never advances `sceneSwapFadeRemaining_` | early return before the fade block | a recall landing on a miss pauses the 3 ms fade | advance or clear the fade on the miss path | S | low
- [R10] Low | AudioEngine.cpp:1492-1505 | "Flip L/R" runs after the chain but before the mono fold, so it does nothing on a mono output | swap at 1492-1498, then the L→R copy | dead in mono; tooltip (`MixerComponent.cpp:115`) says L/R, not a polarity bug | fold then swap, or disable in mono mode | S | high

## Optimisations

- [O1] AudioEngine.cpp:1491-1505 | replace the per-sample `getSample`/`setSample` flip and fold with row pointers (`copyFrom` for the fold) | ≈6.1 M bounds-checked calls/s at 32 outputs / 48 kHz | low | S
- [O2] AudioEngine.cpp:853-854, 1217-1218, 1395-1396, 1514-1515 | `applyGain(0, 0, frames, g)` already covers every channel; drop the second call | two full buffer passes per strip per block removed | low | S
- [O3] AudioEngine.cpp:1386-1389 | the pre-chain `postFaderTap` copy is overwritten at 1398-1400 before any read (self-keys read `sideChainPostTap`, 1551) | one stereo copy per bus per block | low | S
- [O4] AudioEngine.cpp:878-879 | skip `sideChainBuffer.clear()` when a source copy follows | one clear pass per insert per slice | low | S
- [O5] AudioEngine.cpp:1517-1518, 1588-1592, 1643-1648 | hoist the atomic loads out of the per-output loop; cache the clock output pointer | two atomic loads per output, one scan per block | low | S

## Re-check of prior findings

1. Mono output copy — CONFIRMED, 1500-1505 (R3).
2. Mono sends use `rightTap = 0` — CONFIRMED and worse, 1208/1472: hard-right mono pan silences the channel (R1).
3. Side-chain peak decay per slice — CONFIRMED, 882/909; display only (R6).
4. Output key after all strips — PARTIAL: 1483-1488 is right; the skew is it precedes the fold (R5).
5. Three keys at three gain stages — REFUTED: all are post-trim, pre-chain, pre-fader (851-859, 1215-1222, 1483-1488, gain 1512).
6. Render miss never advances the scene fade — CONFIRMED, 787-798 (R9).
7. Fade decrement inside the per-output loop — CONFIRMED, 1517-1528 (R2).
8. `renderEpoch_` bumped and never read — REFUTED: `++renderEpoch_` at 810 feeds `pull(..., epoch)` at 843.
9. `fillSideChain` returns before clearing — CONFIRMED at 878; at 897 the clear already ran, so only the key freezes (R8).
10. `Output::flipped` documented as polarity — REFUTED: no doc claims polarity (`AudioEngine.h:357`, `Scene.h:222`); the real defect is the mono no-op (R10).

## Checked and sound

- Slice planning, child budget and wavefront order are consistent: keys are captured before any chain, and post-fader keys read the previous block.
- The no-lock and oversized paths push silence and flag telemetry; `DeviceStream` owns the push declick.
- Non-finite scrubbing is gated per slice; PDC delays are clamped; `render()` allocates nothing and clamps all ranges.

## Open questions

1. Is `pan` meant to position a mono channel on buses and outputs? R1's fix depends on it.
2. Should a mono output fold sum or average? `MixerEngine`'s upmix is a copy (784-790), a different convention.
3. Is an overrun meant to silence the whole block? Comment 813 says both "one slice" and "the rest".
