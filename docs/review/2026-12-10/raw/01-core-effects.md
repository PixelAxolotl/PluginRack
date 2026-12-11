# Core DSP effects

Scope: the six effect headers+sources (Eq, Dynamics, Limiter, Multiband, DeEsser, SpectralDenoiser: 1157 h + 1751 cpp), DspMath.h 260, six matching tests (2759). ~5.5k lines. Cross-checked MixerEngine.cpp:662-681,840 and InsertChain::latencySamples. E1/E2 re-measured with throw-away harnesses (MSVC /O2, shipped sources).

Base: reviewed against `core/` as of code `39f6959` (`HEAD` `01cb62d` is docs only); no core change landed between `cdd6d8e` and `39f6959` except the multiband detector rewrite `1c41732` (verified equivalent, see O2).

## Bugs

[E1] High | core/src/LimiterEffect.cpp:144-152 | Ceiling not held across look-ahead: gain releases before the peak is emitted | gain drops at n, applies to the sample leaving at n+`la`, and recovery starts at n | measured, 4-sample burst 6.0, ceiling -1 dB, la 1.5 ms: **+14.5 dB over ceiling** at release 1 ms, +7.4 at 5 ms, +2.4 at 20 ms (+0.01 at the 100 ms default); test_limiter.cpp:30 checks GR only | hold the gain (la-sample min of `needed`, or a hold counter) | M | high

[E2] High | core/src/EqEngine.cpp:107-111,227-229,127-128 | Re-enabling a delay replays the frozen ring | `delayActive()` goes false below 0.5 samples and `applyDelay` (only writer) is skipped; `current ≈ target*t/960` then outruns the samples written since | measured: 200 ms → 0 ms → 200 ms again emits **peak 0.5000** of pre-disable programme for ~200 ms | write the ring whenever `delayCapacity_>0`, or zero it on the 0→non-zero edge | S | high

[E3] Medium | core/src/DynamicsEffect.cpp:168-169 | Gate opens at "Release", closes at "Attack" | one smoother `gainRate = targetGain < gain_ ? attack : release`; gate open is target 1 > gain → release | defaults (A 1 ms, R 100 ms) measure 299 ms open, 166 ms close | choose the rate by open/close for the gate | S | high

[E4] Medium | MultibandEffect.h:43; MultibandEffect.cpp:36-48,253-296 | `MultibandBand::kneeDb` is dead: serialised, validated (SceneValidator.cpp:184), never read | curve is a linear clamp, processChunk derives threshold/range only | a knee setting does nothing | implement in both places or drop the field | M | high

[E5] Medium | core/src/EqEngine.cpp:130-139 | Fractional EQ delay is linear interpolation, i.e. a low-pass | at frac 0.5: 2.0 dB down at 10 kHz, 6 dB at 18 kHz; `delaySamples_` is fractional for nearly every ms setting | a time-alignment delay dulls the channel | integer delay, or Thiran all-pass | M | high

[E6] Medium | MixerEngine.cpp:840 vs 662-681; SpectralDenoiserEffect.cpp:163-165 | Render thread blocks on a mutex held by allocating setters | render takes `dsp_->mutex` per strip; `setChannelEq`→`setBands` and denoiser `setEffect`→`prepare()` hold the same lock | an FFT-size change or EQ edit stalls the callback for the whole reallocation → xrun | build state off-lock, swap under try-lock | M | high

[E7] Low | LimiterEffect.cpp:102; MultibandEffect.cpp:151 | Bypass stops advancing the look-ahead ring and freezes `gain_`/`env` | process() returns before the ring write | up to `lookaheadMs` of pre-bypass audio splices in on un-bypass; the denoiser keeps running (292) | keep advancing while bypassed, or clear on the edge | S | high

[E8] Low | SpectralDenoiserEffect.cpp:298-300 | `std::clamp(NaN,0,100)` returns NaN, so a non-finite `mixPercent` poisons the output | the dry/wet blend then multiplies NaN through; the others guard (Multiband:337, Dynamics:93) | strip goes NaN | isfinite fallback to 1.0 | S | high

[E9] Low | MultibandEffect.cpp:177,194,201,334 | Trims/threshold/makeup not finite-checked while samples are | `dbToGain(...)` multiplies a scrubbed block directly | a non-finite trim NaN-poisons the strip | validate per chunk, fall back to 0 dB | S | high

[E10] Low | LimiterEffect.cpp:157; MultibandEffect.cpp:319,329 | Meter values cross to the UI without atomics | plain `reductionDb_`, `reductions_`, `autoMakeupDb_`; the denoiser uses atomics | torn/stale meter reads (UB, benign on x86) | atomics | S | high

## Optimisations

[O1] MultibandEffect.cpp:184-201 | hoist per-chunk band constants into `rebuild()` | ~24 libm calls/block/strip (~0.3 µs) recomputed every chunk | none | S

[O2] MultibandEffect.cpp:295 | move the meter `gainToDb` off the per-sample path | now the *only* per-sample libm call left in the band loop; `1c41732` removed the detector's `log10`/`pow`, so this is a larger share of a much smaller loop | meter becomes dB(mean); pin test_multiband.cpp:100,289 | S

> Re-reviewed at `39f6959`: `1c41732` replaces the detector's dB round trip with a linear ratio clamp. Checked equivalent — both reduce to `10^(-min(over, -range)/20)` for compression and `10^(min(under, range)/20)` for expansion, and both saturate at the same bound when the level falls under `kDenormalFloor`. No behaviour change found. O1 and O3 stand (constants are still rebuilt per chunk; the detector is still per-sample).

[O3] MultibandEffect.cpp:232-244 | block-filter the detector, then run the envelope loop | 32 flush-branch pairs/sample → one check per block (DspMath.h:99-121), est. 15-25 % of the residual | needs per-band scratch | M

[O4] LimiterEffect.cpp:131-143 | interpolate only when the in-sample peak is near the ceiling | 64 MAC + 8 abs per sample; gating on `level > ceiling*0.5` saves most of a 9-13 µs effect | safe but not proof against ringing | S

[O5] SpectralDenoiserEffect.cpp:464-475,559-564 | skip per-side masks when `linkAmount == 1` (default); unpack each bin once | 2 wasted divides per bin per frame plus a duplicate `unpackBin`; ~10-15 % of the ~73 µs denoiser | S

[O6] SpectralDenoiserEffect.cpp:433-438 | bypass via the delay only, skipping STFT/mask work | a bypassed denoiser still pays ~73 µs/block/strip with all masks 1.0 | latency unchanged; flush OLA on un-bypass | M

## Checked and sound

- RBJ maths: bell A=10^(g/40) with 1±alpha/A; shelf slope folded to (0.05,1] so the radicand `(A+1/A)(1/S-1)+2` cannot go negative; a0 normalised once.
- EQ: solo rule, NaN params and non-finite coefficients skipped (174-185), state cleared on prepare/reset, allocation-free process, ring provably in bounds.
- Multiband P1 is shipped and algebraically identical to the dB law; look-ahead delay equals reported latency, dry/wet both come off the ring (no comb), block splitting keeps allocation and `dryL_` indexing safe.
- Limiter: ring indexing in range (`la ≤ cap-2`), DC-normalised sinc kernel, scrub before the ring, `limiterLatencySamples` exact.
- Denoiser: unpack/pack verified at k=0 and k=N/2 plus the conjugate mirror; Hann+hop/Σw² is COLA at 75 %; dry, wet and reported latency are all `fftSize` and block-size independent; learn handover is release/acquire.
- All process() entry points reject null/zero frames; every effect is stereo-only.

## Open questions

1. Is 0-latency bypass for limiter/multiband intended, or should they run denoiser-style to avoid [E7]?
2. Is gate "Attack" close speed (expander) or open speed (gate convention)?
3. Is `MultibandBand::kneeDb` planned work or a field to delete?
4. Integer-only EQ delay (exact PDC, no droop) or is the fractional line intended?
