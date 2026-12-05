# Multiband dynamic EQ (Pro-MB style) — implementation plan

## Goal
Replace the crossover-region multiband with a per-band **dynamic EQ**: each band is a
frequency/Q band shaped like an EQ bell, and its gain is reduced only when the signal in
that band passes its threshold (de-esser model, generalised to N bands). The graph becomes
the editor (nodes for frequency/threshold/range) and shows a de-esser-style reduction curve.
Global controls (Input, Output, Dry/Wet, Lookahead) move to a header strip so nothing clips.

## DSP (core)
Parallel band-pass bands, same structure as `DeEsserProcessor`, summed as corrections:
`out = in + sum_b band_b(in) * (gain_b - 1)`. Neutral (all `gain_b == 1`) is bit-flat.
- `band_b` = `dsp::bandPass(freqHz, rate, q, 20, 20000)`.
- detector = band level (attack/release-smoothed peak), per band.
- `gain_b` = Range law (`multibandStaticGainDb` mirrored in the gain domain): `rangeDb < 0`
  compresses above threshold (floor `dbToGain(rangeDb)`), `> 0` expands below threshold.
- lookahead: one shared input delay; detectors read the undelayed input (delayed audio),
  so the gain leads the audio. 0 ms skips the delay and the second filter set.
- solo isolates the band's band-pass output; per-band makeup rides the gain.

## Model
- `MultibandBand` gains `freqHz`, `q`; keeps `rangeDb/thresholdDb/attackMs/releaseMs/makeupDb/kneeDb`.
- `MultibandEffect` drops `crossovers`/`crossoverSlopes`; keeps global trims + lookahead.
- Old scenes: if legacy `crossovers` are present, derive each band's `freqHz` from them,
  `q = 1`.

## Files
1. `core/include/pluginrack/MultibandEffect.h` — model + new free functions + processor members.
2. `core/src/MultibandEffect.cpp` — bandpass DSP rewrite.
3. `core/src/SceneCodec.cpp` — band `freqHz/q`, effect without crossovers (legacy mapping).
4. `core/src/SceneValidator.cpp` — validate `freqHz/q`, drop crossover checks.
5. `core/src/TraceData.cpp` — band magnitude per band; combined target + reduction traces.
6. `app/src/MultibandCurveComponent.{h,cpp}` — per-band bells + nodes (freq/threshold) +
   dashed range line + reduction; drag X=freq, Y=threshold, range line.
7. `app/src/MultibandWindow.{h,cpp}` — header strip (Input/Output/DryWet/Lookahead) + per-band
   knobs (Freq, Q, Threshold, Range, Attack, Release, Knee, Makeup) + slope→removed.
8. `tests/test_multiband.cpp`, `test_trace_data.cpp`, `test_scene_validator.cpp` — rewrite for the new model.
9. Build via `tools/build-and-copy.ps1`, run `pluginrack_tests.exe`.

## Non-goals
No dynamic node gain automation; no mid/side; keep the existing analyzer/RTA plumbing.
