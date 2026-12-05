# Multiband graph editing (Pro-MB style)

## Intent

Make the multiband's graph the primary way to edit a band, with the knobs as
secondary fine-tune. The user expected Pro-MB-style editing — grab the band
directly on the curve — instead of the current knob-driven layout.

## Goals

- Drag each band's solid threshold line up/down to set its threshold.
- Drag each band's dashed range line up/down to set its range (−36…+36 dB);
  below the threshold = compression, above = expansion, crossing flips sign.
- Grabbing a band's line selects that band (knobs re-sync to it).
- Crossovers keep dragging left/right.

## Non-goals

- No DSP, serialization, or schema changes (already done in the Pro-MB rebuild).
- No change to the bottom knob layout.

## Constraints

- Range clamps to `kMultibandMinRangeDb`/`kMultibandMaxRangeDb` (−36…+36).
- The range line sits at *threshold + range*; in extreme settings it can land
  outside the graph's −48…+12 dB view, where it clamps at the edge.

## Approach

Extend `app/src/MultibandCurveComponent` (UI only):

- Add a `yToDb` inverse of `dbToY`, and hit-testing for each band's threshold
  and range line (vertical hit radius, within the band's X span).
- `mouseDown`/`mouseDrag`/`mouseUp` gain two new drag modes (threshold, range)
  alongside the existing crossover drag; grabbing a line selects its band.
- `paint` draws a dashed range line per band, offset from the threshold by the
  range amount.

The existing `notifyEffectChanged` → `onEffectChanged` → window `syncControls`
flow already keeps the knobs and engine in sync; no window change is needed.

## Decisions (mine)

- Any band's line is grabbable (drag = select), matching Pro-MB.
- Range line uses a dashed style, dimmer than the threshold line.
- Vertical-drag cursor on both lines; left/right cursor stays for crossovers.
