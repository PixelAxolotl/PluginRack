# Mix engine and insert chain

Scope: MixerEngine.h/.cpp (195/1212), InsertChain.h/.cpp (45/74), ChainOrder.h (159), Types.h (9), AudioBlock.h (11); tests test_mixer_engine (1528), test_insert_chain (371), test_chain_order (158), test_insert_scrubber (186), test_partial_render (63), test_render_limits (29)+.h. Cross-checked against AudioEngine.cpp's render path, OfflineRenderer/render_cli, SceneValidator, EqEngine, TapDelay.h, Scene.h, Meters.h.

Base: `core/` as of HEAD cdd6d8e (unchanged). Core line numbers verified on current HEAD; the `app/src/AudioEngine.cpp` cross-references were taken from the earlier tree and have since shifted ~120 lines (the live engine was refactored, `processOutputStage` added).

## Bugs

- [M1] High | core/src/MixerEngine.cpp:101 | channel trim folded into the post-fader gain, not applied at the strip input | `cache.gain = dbToLinear(channel.gainDb + channel.trimDb)`, applied after EQ/inserts (872-877); live trims pre-chain | bounces (OfflineRenderer.cpp:22) drive compressors/limiters/VSTs untrimmed; low fader plus negative trim silences where live plays | apply trim after the input upmix, before the Input tap; fix test_mixer_engine.cpp:296 | S | high
- [M2] High | core/src/MixerEngine.cpp:637-638 | all VST inserts run as one block after every built-in, chain order ignored | `case Insert: break;` then the whole chain at 851-865 in `inserts` order (175-183); live runs each insert at its row | gate → VST → EQ bounces with the VST last; reordering VSTs changes live sound, not the file | add `processSlot(id)` and run it at the Insert step, entries in chain order | M | high
- [M3] High | core/src/MixerEngine.cpp:460-466, 1094-1170 | offline ignores Output::flipped, eqPhaseFlip and mono output layout | buildStrip never calls `eq.setPhaseFlip`; render never reads `flipped`/`layout`; live does | flipped strips/outputs bounce inverted (cancels against the mic); mono outputs bounce as stereo | set phase flip in buildStrip, swap rows when flipped, copy L→R when mono | S | high
- [M4] Medium | core/src/MixerEngine.cpp:409-438 vs 683-696 | route delays frozen at prepare from `eqEnabled`, yet bypass can enable a 0-1000 ms EQ delay later | `delaySamples` cached once; `strip.eqEnabled = !bypassed` flips the EQ step live (632) with no recompute | a delayed EQ enabled at runtime shifts the dry path while sends keep old compensation: comb filtering on every parallel path | keep the delay always running (gate bands only) or recompute on change | M | high
- [M5] Medium | core/src/MixerEngine.cpp:921-922 | taps read with the route's frame count, pushed with the channel's, so the window is the block tail | read uses `min(channelFrames, outputFrames)` (910) vs `push(..., channelFrames)` (830-833); TapDelay.h:56 uses `writePos_ - frames - delay` | if an output block is shorter than a channel block, delayed taps offset by one block — click or echo on the send | make read() take the pushed length | S | high
- [M6] Medium | core/src/MixerEngine.cpp:175-183, 262-266 | a slot with no chain row runs offline but is never billed latency (and never runs live) | chain built from every `inserts` entry; latency added only for chained rows | that slot delays the strip with zero PDC (taps/sends land late) and the bounce plays a plugin live never runs | build entries only for slots named by a row, still bill them | S | med
- [M7] Medium | core/src/MixerEngine.cpp:810-829 | stopped-channel fast path skips the insert chain, freezing plugin state across the stop | `idleStopped` → zero taps, meter 0, `continue` | a delay/reverb/denoiser resumes with pre-stop audio: replay or gap | run the strip on zeroed scratch, or reset processors on the stopped transition | S | med

## Optimisations

- [O1] core/src/MixerEngine.cpp:1019-1043 | push `busCompensation_[b]` only for buses a route reads with `delaySamples > 0` | 2×blockFrames copies per bus when PDC is off | low | S
- [O2] core/src/MixerEngine.cpp:883-897, 1111-1170 | fuse the channel peak loop into gain/pan and the output peak into the device write | one full pass per strip and per output removed (~2-4 % at 32 outputs) | low | S
- [O3] core/src/MixerEngine.cpp:939-947, 981-1044 | skip buses with no sends and no routes (resolved in prepare) | all dead-bus clear/trim/strip work, 13 wasted strips in a 16-bus/3-live scene | low | S
- [O4] core/src/MixerEngine.cpp:837-844, 981, 1077 | take `dsp_->mutex` once per render instead of 64+ times | ~70 atomic RMW/block and the inversion window | med (longer hold) | S
- [O5] core/src/OfflineRenderer.cpp:22-84 | wrap the render loop in FTZ/DAZ like the realtime callbacks (test_insert_scrubber.cpp:171) | denormal-slow effect tails over a bounce | low | S
- [O6] core/src/MixerEngine.cpp:242, 352, 405-407 | size rings to `delay + maxFrames + 2`, skip rings at delay 0 | 131 kB per tap now, ~17 MB for 64 ch × 2 taps read only at delay 0 | low | S

## Checked and sound

- Pan law and gain order match live: `(pan+1)π/4`, cos/sin, −3 dB centre, exact endpoints; trim → chain → inserts → fader → meter on buses/outputs.
- Pre-fader Input/Item taps bypass mute/solo/fader; Output tap post-fader, silent when muted (tests 136-203).
- PDC arithmetic self-consistent; tests 956-1526 cover plugin, limiter, denoiser, EQ. DelayRing wrap/clamp correct when push and read lengths agree.
- InsertChain latches failures, reserves `failed_` so latching cannot allocate, scrubs even failed renders.
- No allocation in render, no scratch aliasing, zero/negative frames clamped.

## Open questions

1. Is MixerEngine meant to be bit-exact with live render? M1-M3 are cases where offline code and its tests agree but the app differs — which side is authoritative?
2. Is `maxBlockFrames` a hard caller contract (an oversized block the caller's bug) or should render slice like live?
3. May EQ bypass change strip latency at runtime without re-prepare, or is `eqDelayMs` fixed per session?
4. Should offline meters follow device availability?
