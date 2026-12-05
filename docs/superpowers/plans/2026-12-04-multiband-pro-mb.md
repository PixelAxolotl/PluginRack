# Plan: Rebuild the multiband compressor as a Pro-MB-style multiband

Date: 2026-12-04

## Goal

Turn the existing PluginRack multiband compressor into a Pro-MB-style multiband:
true crossover split (no peaking filters), per-band Range dynamics, per-crossover
slope, a global lookahead, and global input/output/dry-wet. Extend the existing
`MultibandEffect` / `MultibandProcessor` / `MultibandWindow` rather than adding a
new effect.

## Locked spec (user-confirmed)

| Aspect | Decision |
|---|---|
| Architecture | Crossover model — bands split by crossovers, each band = flat gain + dynamics, **no peaking filters** |
| Crossover slope | Adjustable 6 / 24 / 48 dB/oct |
| Band count | Add/remove, 2–6 bands |
| Dynamics law | Per-band `Range` (dB): negative = compress, positive = expand; replaces ratio + mode |
| Lookahead | Global 0–5 ms (adds latency) |
| Global controls | Input gain, output gain, dry/wet |
| Flat-sum | Sum flat when neutral, at every slope |
| Integration | Extend `MultibandEffect` / `MultibandProcessor` / `MultibandWindow` |

Per-band params that stay: `threshold`, `attack`, `release`, `knee`,
`makeup` (output gain), `solo`, `bypass`. `inputGainDb` folds into the global
input gain.

## Decisions I am making (flagged for review — not user-contested)

1. **Slope lives per crossover, not per band.** A crossover is the boundary
   between two bands and is the physically correct object (and what Pro-MB
   exposes). Stored as `std::vector<float> crossoverSlopes` parallel to
   `crossovers` (size `bands-1`). The "per band" wording is interpreted as
   "per band boundary". If the user really wanted the slope as a band property,
   this is a one-line storage change (`float slopeDbPerOct` on the band,
   mirroring `EqBand`) — but per-crossover is the recommended shape.
2. **Default = 4 bands, crossovers {250, 2000, 6000}, all slopes 24 dB/oct.**
   Unchanged from today's LR4 sound when the feature ships (default
   `rangeDb = 0`, `lookaheadMs = 0`, `mixPercent = 100`).
3. **Solo keeps today's pre-dynamics full-band behavior** (mute the other bands,
   not Pro-MB's audition pre/post). Audition pre/post is out of scope.
4. **The new "expand" (positive Range) is *upward* expansion** — it *boosts*
   signal below threshold, per Pro-MB. Today's `MultibandMode::Expand` was
   *downward* expansion (attenuated quiet signal, gate-like). This is a
   semantic change; see migration below.

## Open decision for the user (surface on review)

**Migration of existing saved scenes.** Old `MultibandBand` carries
`mode` (`Compress`/`Expand`) + `ratio`; the new law carries `rangeDb`. There is
no lossless `ratio → range` map. Recommended default:

- Old `Compress` with `ratio r` → `rangeDb = -min(6 + 3*log2(r), 12)` is
  over-engineered. Simpler recommended mapping: **`rangeDb = -6`** (compression)
  and **`+6`** (expand), so old scenes load with a conservative, predictable
  behavior and the user re-tunes. Alternative: load old scenes as `rangeDb = 0`
  (neutral — silent, no gain change until retuned). **Recommendation: `-6/+6`**
  so old scenes keep audible dynamics instead of going neutral.

I will implement the `-6/+6` mapping unless the user says otherwise on review.
The `from_json` migration reads `mode`/`ratio` when present and derives
`rangeDb`; old files still load without error (schema stays tolerant — see
below).

---

## Design

### 1. Range dynamics law (replaces ratio + mode)

`R = rangeDb`, `T = thresholdDb`, `K = max(kneeDb, 0)`, `L = levelDb`,
`d = L - T` (dB over threshold). Gain change `g(L)` in dB:

- **Compression `R < 0`** (attenuate above threshold):
  - `d <= 0` → `g = 0`
  - `K > 0 && d < K` → `g = R * d / K`  (linear ramp to full range)
  - else → `g = R`  (full range)
- **Expansion `R > 0`** (boost below threshold):
  - `d >= 0` → `g = 0`
  - `K > 0 && -d < K` → `g = R * (-d) / K`
  - else → `g = R`
- **`R == 0`** → `g = 0` (neutral)

`K = 0` gives a hard knee (instant full range at threshold). This law is simple,
testable, and matches Pro-MB's headline semantics ("Range = maximum gain change
in dB"). It is implemented once in `multibandStaticGainDb` (reference curve for
UI + tests) and once in the gain-domain render loop in `process()` — the two must
stay in lockstep (see the existing mirror comment at
`core/src/MultibandEffect.cpp:18-20`).

Gain-domain render form (per sample), replacing the current `compSlope` /
`expandSlope` block at `core/src/MultibandEffect.cpp:233-263`:

```cpp
const float range = band.rangeDb;
const float rangeGain = dsp::dbToGain(range);          // <1 for compress, >1 for expand
const float thresholdGain = dsp::dbToGain(thresholdDb);
const float knee = std::max(band.kneeDb, 0.0f);
// ... per sample, after env.env is known:
float staticGain = 1.0f;
if (range < 0.0f) {                                     // compress
    const float over = dsp::gainToDb(env.env) - thresholdDb;  // + over threshold
    if (over > 0.0f) {
        const float frac = knee > 0.0f ? std::min(1.0f, over / knee) : 1.0f;
        staticGain = dsp::dbToGain(range * frac);       // range<=0, so <=1
    }
} else if (range > 0.0f) {                              // expand (upward)
    const float over = dsp::gainToDb(env.env) - thresholdDb;
    if (over < 0.0f) {
        const float frac = knee > 0.0f ? std::min(1.0f, -over / knee) : 1.0f;
        staticGain = dsp::dbToGain(range * frac);       // >=1
    }
}
const float targetGain = staticGain * makeup;
```

`staticGain` is already used for the GR meter (`grSum` at line 273), so the meter
falls out unchanged. `reductions_[b]` currently reports the mean of
`-gainToDb(staticGain)` — keep that sign convention (positive = reduction) for
compression and let expansion report a negative value there if desired; the UI
already takes `max(0, -gain)` in `MultibandWindow::timerCallback`, so expansion
will simply read 0 GR. Confirm that is acceptable (it is: Pro-MB meters expansion
as negative gain change separately; out of scope).

### 2. Variable-order crossovers + flat sum

Each crossover has a slope `s ∈ {6, 24, 48}` dB/oct. Sections per side:

| Slope | Order | Sections/side | Section type |
|---|---|---|---|
| 6 | LR1 | 1 | 1st-order |
| 24 | LR4 | 2 | 2nd-order Butterworth |
| 48 | LR8 | 4 | 2nd-order Butterworth |

12 dB/oct is omitted. `LP_N + HP_N` is an allpass only for first order and for
Linkwitz-Riley orders divisible by 4 (LR4, LR8); a 2nd-order crossover (12
dB/oct) cannot sum flat because its LP and HP are 90° out of phase at the split,
so the neutral sum cancels (a null). The existing allpass-compensated tree
generalizes unchanged for the flat-sum orders: replace the hardcoded "2 sections
per split" with "`sections(slope)` sections per split", and add a first-order
coefficient path for 6 dB/oct.

- **`multibandCrossoverCoefficients(freq, rate, slopeDbPerOct)`** becomes the
  only entry point; it returns the LP/HP *section* biquad plus the section count
  (or a small struct). 24/48 reuse the existing 2nd-order Butterworth section
  (`dsp::lowPass`/`dsp::highPass` with `kButterworthQ`), repeated `sections`
  times. 6 dB/oct uses a new first-order section.
- **New first-order helpers in `core/include/pluginrack/DspMath.h`**:
  `dsp::lowPassFirstOrder(freq, rate)` / `dsp::highPassFirstOrder(freq, rate)`
  returning a `Biquad` with `b2 = a2 = 0` (single pole). A first-order
  Butterworth low-pass at `ω` is `b0 = b1 = k, b2 = 0, a1 = k - 1, a2 = 0`
  with `k = tan(ω/2) / (1 + tan(ω/2))` (or the equivalent bilinear single-pole
  form); the high-pass is `b0 = 1-k, b1 = -(1-k), a1 = k-1`.
- **`MultibandProcessor` state** (`core/include/pluginrack/MultibandEffect.h`
  and `rebuild()`): replace the fixed `splits*2` coefficient/state vectors with
  per-split section counts. Store per split: `sections[]`, `lpCoeffs`/`hpCoeffs`
  indexed `[split][section]`, and matching `lpStates`/`hpStates`. The allpass
  `AllpassState` grows from a fixed 2+2 to `sections` LP + `sections` HP biquad
  states per split (a `std::vector<BiquadState>` per side), sized by the
  crossover's order.
- **`applyCascadePair`** generalizes to `applyCascadeN` (apply the section
  biquad `sections` times) — it already is just a loop of `dsp::applyBiquad`;
  promote the loop over `sections`.
- **`multibandBandMagnitude`** (`core/src/MultibandEffect.cpp:46-63`): currently
  squares each split magnitude (`high*high`, `low*low`). Generalize to
  `pow(magnitude, sections)` per split (the allpass compensation is
  magnitude-flat so it stays out of this function, as today).

The flat-sum tests below (see Tests) cover all three slopes.

### 3. Lookahead (global, 0–5 ms)

A lookahead compressor delays the audio while the detector reads ahead. In the
current single-pass loop the gain is computed from band `b`'s *current* samples
and applied immediately. To add lookahead:

- Add a per-band stereo delay ring of `lookaheadSamples = round(lookaheadMs *
  rate / 1000)` samples in `MultibandProcessor` (6 bands × 2 ch × ≤240 samples —
  trivial).
- In `process()`, for each band: compute `env.gain` from the *current* `buf`
  (undelayed), then push `buf` through the band's ring and multiply the *delayed*
  output by `env.gain`. The gain therefore leads the audio by `lookaheadSamples`.
- `lookaheadSamples == 0` (default) → bypass the ring entirely (zero cost and
  bit-identical to today's path).
- `reset()` clears the rings. `reserveScratch`/`rebuild` size them from
  `lookaheadMs` and `sampleRate_`.

`multibandLatencySamples(effect, sampleRate)` returns `round(lookaheadMs * rate /
1000)`, or 0 when the effect is bypassed (the processor returns early at
`process()` line 147, so no delay line runs). This mirrors
`limiterLatencySamples` gating in `AudioEngine.h:1257-1265`.

### 4. Global controls

- `inputGainDb` — applied to the input before the split tree (remove per-band
  `inputGainDb`; the per-band multiply at `process()` lines 245-246 becomes a
  single input multiply).
- `outputGainDb` — applied after the band sum, before dry/wet.
- `mixPercent` — dry/wet in [0,100], mirroring `DynamicsEffect` (`core/src/
  DynamicsEffect.cpp:93-94`): `out = dry*(1-mix) + wet*mix`, `mix =
  clamp(mixPercent,0,100)*0.01`. Dry = the untouched input (the processor must
  keep a copy of the input before splitting; `pathL_` already holds it at line
  164-167, but that buffer is consumed — retain a separate dry copy or read it
  before overwrite).
- Auto-makeup (`autoMakeup`) stays exactly as is (smoothed avg GR applied after
  the sum, before output gain — order: sum → auto-makeup → output gain → mix).

---

## Changes by file

### `core/include/pluginrack/MultibandEffect.h`
- Delete `enum class MultibandMode`.
- `MultibandBand`: drop `mode`, `ratio`, `inputGainDb`; add `float rangeDb = 0.0f`.
- `MultibandEffect`: add `float inputGainDb = 0.0f`, `float outputGainDb = 0.0f`,
  `float mixPercent = 100.0f`, `float lookaheadMs = 0.0f`,
  `std::vector<float> crossoverSlopes`.
- `multibandCrossoverCoefficients` gains a `float slopeDbPerOct` param and
  returns section count + section biquad (or a struct with `sections`).
- Add `int multibandLatencySamples(const MultibandEffect&, double sampleRate) noexcept`.
- `MultibandProcessor` members: per-split section counts/coeffs/states (variable
  size), per-band lookahead rings, a dry copy buffer. Add the new `sections()`
  helper name alongside `applyCascadePair`.

### `core/include/pluginrack/DspMath.h`
- Add `lowPassFirstOrder` / `highPassFirstOrder` (single-pole `Biquad`).

### `core/src/MultibandEffect.cpp`
- `makeDefaultMultibandEffect` (`:8-14`): add `crossoverSlopes = {24,24,24}`,
  `mixPercent = 100`, lookahead/input/output 0.
- `multibandStaticGainDb` (`:21-36`): rewrite to the Range law (and keep it the
  single source of truth mirrored by `process()`).
- `multibandCrossoverCoefficients` (`:38-44`): add slope param + first-order path.
- `multibandBandMagnitude` (`:46-63`): `pow(magnitude, sections)` per split.
- `rebuild()` (`:86-117`): variable sections/split; size lookahead rings.
- `reserveScratch` (`:119-135`): add dry-copy + ring buffers.
- `process()` (`:146-296`): input gain, Range law, per-band lookahead ring,
  output gain, dry/wet; keep NaN scrub, solo, auto-makeup.

### `core/include/pluginrack/Scene.h`
- `kSchemaVersion` `17 → 18` (`:23`).

### `core/include/pluginrack/SceneDocument.h`
- `kSceneDocumentSchemaVersion` `17 → 18` (`:19`).

### `core/src/SceneCodec.cpp`
- `MultibandMode` to/from_json (`:177-189`): delete.
- `MultibandBand` to/from_json (`:191-211`): drop `mode`/`ratio`/`inputGainDb`,
  add `rangeDb`. `from_json` reads legacy `mode`+`ratio` when present and derives
  `rangeDb` (`Compress → -6`, `Expand → +6`) per the open decision above.
- `MultibandEffect` to/from_json (`:213-225`): add `inputGainDb`, `outputGainDb`,
  `mixPercent`, `lookaheadMs`, `crossoverSlopes` (each with a safe default; old
  files load missing keys as defaults).

### `core/src/SceneValidator.cpp`
- `validateMultiband` (`:163-180`): replace `ratio`/`mode` checks with `rangeDb`
  bounds (suggest `[-36, +36]`), validate `crossoverSlopes` is
  `{6,12,24,48}` and its size equals `crossovers.size()`, and validate global
  `inputGainDb`/`outputGainDb` in `[-24,24]`, `mixPercent` in `[0,100]`,
  `lookaheadMs` in `[0,5]`.

### `app/src/AudioEngine.h`
- `chainItemLatencySamples` (`:1239-1271`): add a `ChainItemType::Multiband`
  branch returning `multibandLatencySamples` gated on bypass, mirroring the
  Limiter branch.

### `app/src/AudioEngineLatency.cpp`
- Add `stripMultibandLatencySamples` (mirror `stripLimiterLatencySamples` at
  `:356-369`), and add it to the `pluginSamples` aggregation for both the input
  (`:442-443`) and clock output (`:476-477`) paths in `getLatencyReport`.

### `app/src/MultibandWindow.h` / `MultibandWindow.cpp`
- Sliders: replace `ratio` (`:157`, range 1–20 `:1`) with a **Range** slider
  (range -36..+36 dB); `inputGain` (`:155`) becomes a global control applied to
  `effect.inputGainDb` (no longer per-band).
- Add global knobs: **Output** (`effect.outputGainDb`), **Dry/Wet**
  (`effect.mixPercent`), **Lookahead** (`effect.lookaheadMs`, 0–5 ms).
- Remove `modeButton` (Compress/Expand toggle, `:59`, `:236-245`). Replace with a
  **Slope** combo (6/24/48 dB/oct) that edits the crossover at the selected
  band's upper edge (`crossoverSlopes[selectedBand]`), hidden/disabled for the
  last band.
- `syncControls` (`:327-343`): write `rangeDb` and the slope combo; drop ratio/mode.
- `applyPreset` (`:345-369`) and `syncPresetLabel` (`:371-398`): presets rewrite
  `rangeDb` instead of `ratio` (Gentle → `rangeDb=-6` soft settings, Tight →
  `rangeDb=-18` fast settings; exact values in implementation). Default preset
  unchanged.
- `resized()` (`:470-531`): add the new knobs/combo to the layout (7 knobs →
  10 controls; adjust `knobWidth = controls.getWidth() / 7` divisor or wrap to a
  second row).

### `app/src/MultibandCurveComponent.h` / `.cpp`
- `compressionGainDb` (`:59-75`): rewrite to the Range law (used by
  `MultibandWindow::timerCallback` GR bars).
- `paint` (`:222-285`): threshold line stays; optionally tint band rects by
  `rangeDb` sign (compress = cold, expand = warm) — keep minimal.
- `normaliseEffect` (`:42-57`): also normalise `crossoverSlopes` to
  `bands-1` entries (defaulting new entries to 24).

### `core/src/TraceData.cpp`
- `makeMultibandTargetTrace` (`:36-63`): drop the per-band `inputGainDb` term
  (now global), add global input+output gain, and use the new `rangeDb` via
  `multibandStaticGainDb`. `bandForFrequency` unchanged.
- `fillMultibandGainChangeTrace` (`:65-89`): unchanged (uses band magnitude +
  reductions).

### `app/src/InsertMiniView.cpp`
- No change; it calls `makeMultibandTargetTrace` (`:186`) and picks up the new
  curve automatically.

---

## Tests

### `tests/test_multiband.cpp` (rewrite dynamics tests, keep flat-sum skeleton)
- Update `flatMultibandEffect` (`:62-73`) to zero `rangeDb` instead of
  `ratio = 1`.
- Replace "compresses hot low band" / "expansion drops quiet band" with Range
  equivalents:
  - `rangeDb = -12, threshold -30, knee 0` on a hot steady tone → GR approaches
    12 dB (`gainReductionDb()[0] ≈ 12`, output ≈ input / 4).
  - `rangeDb = +12, threshold -40, knee 0` on a quiet tone → output boosted
    ~12 dB above the undelayed level (upward expansion).
  - `rangeDb = 0` → bit-identical pass (already covered by flat test).
- Add **slope flat-sum tests**: for each slope in {6,24,48}, the
  `flatMultibandEffect(6, …)` sum-of-soloed-bands must match the input within
  ±0.5 dB (reuse the existing `:253-293` harness, parameterized over slope).
- Add **lookahead latency test**: a single-sample impulse (or a step) through a
  processor with `lookaheadMs = 1.0` must emerge `round(rate*0.001)` samples
  later than with `lookaheadMs = 0`; `multibandLatencySamples` returns 0 when
  bypassed and the rounded count otherwise.
- Update "effect settings serialize" (`:120-134`) to assert the new fields
  round-trip (`rangeDb`, `lookaheadMs`, `crossoverSlopes`, `mixPercent`).

### `tests/test_scene_codec.cpp` / `test_scene_validator.cpp`
- Bump `kSchemaVersion` assertions (`test_scene_codec.cpp:8`, `:93`, `:100`,
  `:149` …) 17 → 18 following the schema-bump recipe in
  `docs/superpowers/plans/2026-11-13-wasapi-probe-cap.md` (update current-scene
  constructions and the "unsupported version" literal, keep legacy raw-JSON
  load tests untouched).
- Add validator cases: bad `rangeDb` (>36), bad `crossoverSlopes` (13 dB/oct,
  wrong count), bad `lookaheadMs` (>5).
- Add a codec legacy test: a JSON with old `mode:"Compress","ratio":4` loads
  `rangeDb = -6` without error.

---

## Verify

1. `core` + `app` build clean (no `ratio`/`mode`/`MultibandMode` references left
   — grep to confirm).
2. Full test suite: `tests` (flat-sum across all three slopes is the key risk).
3. Manual: open a channel, insert Multiband, drag crossovers, change slope per
   band, set Range negative/positive, enable lookahead, confirm the latency
   budget view shows the added delay and dry/wet blends.
4. Per `AGENTS.md`, run
   `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1` and
   confirm a fresh `PluginRack.exe` lands in the repo root.

## Risks

- **Flat-sum at 6 dB/oct** depends on the first-order LP/HP being a true
  complementary pair; if the bilinear single-pole coefficients are off, the
  6 dB/oct flat test catches it. Keep the ±0.5 dB harness.
- **Latency plumbing** touches the shared `chainItemLatencySamples` rule table
  and the budget report in two places; a missed spot makes the budget view
  disagree with render compensation (the same invariant the Limiter comment
  calls out at `AudioEngineLatency.cpp:353-355`).
- **Migration is lossy** by design (ratio → range). The `-6/+6` mapping is the
  open decision; if the user prefers `rangeDb = 0` (neutral) or a richer map, it
  is isolated to the `from_json` branch in `SceneCodec.cpp`.
