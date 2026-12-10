# Feedback suppressor and meters

Scope: core/src/FeedbackSuppressorEffect.cpp (1359), core/include/pluginrack/FeedbackSuppressorEffect.h (341), core/src/Meters.cpp (314), core/include/pluginrack/Meters.h (106), core/include/pluginrack/LoudnessMeter.h (146), core/include/pluginrack/AudioTelemetry.h (305), tests/test_feedback_suppressor.cpp (1401), tests/test_meters.cpp (301), tests/test_loudness.cpp (83). ~4.3k lines. Cross-checked DspMath.h and the MeterBank call sites in MixerEngine.cpp.

Base: `core/` as of HEAD cdd6d8e (unchanged since the 2026-12-09 pass).

## Bugs

[C1] High | core/src/FeedbackSuppressorEffect.cpp:1015 (also 623, 1158-1177, 1150) | Cut-bank edits delete notches between samples instead of releasing them | `next` is value-initialised (853) and only filled while `count < maxCuts` (934, 1015); lowering Strength, the region merge at 1158 and preemption at 1150 drop the old notch's `envelope`, coefficients and biquad state in one sample; process() applies a notch only when active (1256-1257) | turning Strength down (or to 0, where `feedbackSuppressorCutCount` returns 0) removes up to 24 dB of cut with a step discontinuity, and a merge/preemption jumps frequency at full depth — audible click on a live desk | keep dropped notches in the array with `target=0` and let the existing release glide retire them; only shorten `count` for publication | S | high

[C2] Medium | core/src/FeedbackSuppressorEffect.cpp:673-676 | High-band peak floor references the global maximum, including bins below the 500 Hz split | `referenceMax = fftSize == kLowAnalysisSize ? bandMax : globalMax`, and `peakFloor` includes `referenceMax * 0.05f`; the global max is taken over every bin (656-661), so out-of-band bass sets the gate | a loud bass note raises the high-band floor ~26 dB below itself; a 1-2 kHz ring 30 dB down is never detected, and line 717 additionally requires `tonalityDb >= 6` for anything that is not `globalMaxBin` | use `bandMax` (or a band-limited max) for the high band too, keeping `globalMaxBin` only for the "never discard the strongest" test | S | medium

[C3] Medium | core/include/pluginrack/LoudnessMeter.h:53-55 | "Averaged over 400 ms" is actually a one-pole with a 0.4 s time constant | `blend = 1 - exp(-frames/(0.4*rate))` gives 63 % step response at 400 ms; a BS.1770 momentary window reaches 100 % at 400 ms and is then held | short transients read several LU low and the meter lags ~1.2 s of material; steady-state tests (test_loudness.cpp) cannot see it | a 400 ms ring buffer of block mean-squares (or document the exponential as intentional) | M | high

[C4] Low | core/src/FeedbackSuppressorEffect.cpp:1233-1246 | Gate close dwell is not cleared on close, so the reset dwell starts pre-loaded | on close only `gateOpen_`/stats change; the same `gateClosedSamples_` is then incremented against `gateResetDwell_` (1246) starting at `gateCloseDwell_` (0.12 s) | history is discarded after 1.88 s, not the documented 2 s (FeedbackSuppressorEffect.h:64); a room tone returning at 1.9 s loses the 8192-sample window | reset `gateClosedSamples_ = 0` when closing | S | high

[C5] Low | core/src/FeedbackSuppressorEffect.cpp:1195-1201 | Bypass zeroes the published count but keeps `notches_` active | process() returns before the notch loop, yet `publishedCount_` is stored 0 and `notches_` is untouched; `resetGate()` also `std::fill`s up to 16384 gate samples every bypassed block | un-bypassing re-applies cuts that the UI reported as gone, using filter state frozen since the bypass, and a bypassed strip still pays the fill | clear notches via the release path (or `closeGate()`), and make `resetGate()` one-shot | S | high

[C6] Low | core/src/FeedbackSuppressorEffect.cpp:1181-1190 vs 257 | Notch publication crosses threads with relaxed ordering on both sides | freqs/depths are stored relaxed, then `publishedCount_` relaxed; `copyActiveNotches` loads count relaxed, then the arrays | on a weakly ordered CPU (ARM64 Windows) one paint can pair a new count with the previous pass's frequencies; harmless to audio, misleading on the response graph | make the count store release and the load acquire | S | medium

[C7] Low | core/src/FeedbackSuppressorEffect.cpp:1108 | Candidate merge jumps depth instead of smoothing it | `existing.depthDb = 0.25f*existing.depthDb + 0.75f*detection.depthDb` while the matched-cut path at 946 uses 0.25 | a notch widens by up to ~18 dB in one pass after a merge | use the same 0.25 coefficient | S | high

## Optimisations

[O1] core/src/FeedbackSuppressorEffect.cpp:595-608, 656 | only transform/sqrt the bins the band can use | the low-band `magsLow_` pass computes `std::sqrt` for 4095 bins but the low band only reads `1..highBin` (~86 bins at 500 Hz; `referenceMax` is `bandMax`, the valley/region scans are in-band). Skipping ~4000 sqrt plus the equally long scan loop should remove roughly a quarter to a half of the non-FFT part of the 175-190 µs spike (sqrt ≈ 12-16 cycles each at 3 GHz ⇒ ~15 µs) | none if bins above `highBin` stay zeroed, since nothing reads them for this band | S

[O2] core/src/FeedbackSuppressorEffect.cpp:1292-1319 | flush the detector filter state once per chunk, not per stage per sample | 8 sections × 2 channels × 2 states = 32 `flushState` calls per frame, each an isfinite plus a magnitude compare; DspMath.h:99-121 documents that the block form costs less than the branches | few % of a core on a fully loaded desk; the poisoning case is still caught at the chunk end | state can carry a denormal/non-finite for up to 512 samples, which the post-loop scrub has to handle | S

[O3] core/src/FeedbackSuppressorEffect.cpp:583-612 | gate the 8192-point transform on low-band energy already visible in the high-band bins | the low-band FFT is ~53 k butterflies ≈ 1040 flops/sample, the dominant share of the spike; a check of the high-band magnitudes below 500 Hz would skip it for material with no bass | removes ~100-150 µs on bass-free passes | changes quiet-bass sensitivity, so tune against tests/test_feedback_suppressor.cpp probes | M

[O4] core/src/FeedbackSuppressorEffect.cpp:543-565 | use a real-input FFT for the high band | 2048 real samples currently cost 11 × 1024 complex butterflies; an n/2 complex transform halves that plus O(n) post-twiddle | ~10-15 µs of the spike, no behavioural change | extra code path to keep correct; the low band's complex-pair packing already does this trick | M

[O5] core/src/Meters.cpp:267-275 | decay only the active prefix | the invariant documented at 168-173 means `decay` touches 192 slots (3 × 64) per block regardless of strip count; an active-count field makes it O(active) | ~0.3 µs/block saved, i.e. noise next to the FFT work | a count that goes stale breaks metering; derive it in `clear`/`observe` | S

Prior-audit items: the `pow` in `advance` is already cached on (frames, rate) and is correct (`10^(-frames/rate)` = 20 dB/s), so it is closed. Replacing `observe()`'s linear scan is also mostly moot now: the id index resolves in O(1), the fallback stops at the first inactive slot (the prefix invariant), and only colliding ids pay a ≤64-load scan once per block — under 0.1 µs, far below the measurement noise of the 175-190 µs spike. Do not spend effort there.

## Checked and sound

- Radix-2 FFT: bit-reversal generation, twiddle tables (direct double evaluation), stride `n/len`, and the unscaled forward transform are all correct for 2048 and 8192.
- Low-band Hermitian split algebra verified against L = (X[k]+conj(X[N-k]))/2, R = (X[k]-conj(X[N-k]))/(2i); indices 1..n/2 and mirror n-i stay in range.
- Bin bounds: `lowBin`/`highBin` clamps, `i±1`, `neighbours[8]` (radius 4 gives at most 6 entries), valley clamp to [1, half-2] — no OOB.
- No allocation in process(): every vector is sized in `prepare()`, `peaks_` can reach 4094 of its 4096 reserve, `detections_` 16 of 16.
- Notch design is RBJ peaking with a0 normalised; A = 10^(-depth/40) for depth ≤ 24 dB keeps poles inside the unit circle; coefficients refresh per pass, gain glides via `envelope`, all state flushed.
- `profiles`: gate open threshold reduces to per-channel RMS ≥ sensitivity (the `gateFilled_/gateWindow_` scaling is right); close threshold is unscaled but the 120 ms dwell exceeds the 50 ms window, so the mismatch cannot fire early.
- MeterBank: active-prefix registration invariant holds (single registration site, never erased individually), release/acquire publish of `active`, index is advisory and re-validates `active` + `id`.
- AudioTelemetry seqlock: odd stamp, release fence, double re-check, and the monotonically increasing sequence disambiguates slot reuse; `scratch_` cannot exceed capacity.
- LUFS K-weighting reproduces BS.1770-4 shelf/HP at any rate; non-finite block resets state and recovers.

## Open questions

- Was the LUFS one-pole deliberate (cheaper than a 400 ms accumulator) or a stand-in for a boxcar window? The header promises the latter.
- Should a Strength reduction ever be allowed to hard-drop cuts, or is a release always required? That decides whether C1 is a fix or a design change.
- On the smallest supported buffer, is a synchronous 175-190 µs analysis mid-block acceptable, or must the low-band transform move off the render thread?
