# Multiband Graph Editing (Threshold + Range) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the multiband graph the primary band editor by dragging each band's threshold line (solid) and a new dashed range line directly on the curve, Pro-MB/EQ-style.

**Architecture:** A single-component change to `MultibandCurveComponent`. The graph already draws one solid threshold line per band and draggable crossover handles; this adds (a) graph-coordinate mapping helpers that fix a latent hit-test offset, (b) two new drag modes (threshold, range), and (c) a dashed range line in `paint`. No `MultibandWindow` change — the existing `notifyEffectChanged → onEffectChanged → syncControls` flow already re-syncs the knobs.

**Tech Stack:** C++17, JUCE (`juce::Component` mouse/paint), existing `pluginrack::MultibandEffect` model.

**Spec:** `docs/superpowers/specs/2026-12-05-multiband-graph-editing-design.md`

## Global Constraints

- Threshold drag clamps to `[-60, 0]` dB (matches the threshold knob range in `MultibandWindow.cpp:179`).
- Range drag clamps to `kMultibandMinRangeDb`/`kMultibandMaxRangeDb` = `-36`/`+36` dB (`core/include/pluginrack/MultibandEffect.h:13-14`).
- The range line is drawn only when `band.rangeDb != 0.0f`; at neutral it would overlap the threshold line.
- Crossovers keep their existing left/right drag and the `±20 Hz` (`kMinBandWidthHz`) neighbour clamp.
- The dashed range line sits at `threshold + range`; crossing the threshold flips compression ↔ expansion (no special code — the formula does it).

## Review Focus

The five inputs no automated test exercises, most likely to bite a user first (this repo has no JUCE UI test harness — `tests/` is console DSP/scene tests only — so these are pinned by explicit clamp code plus the manual checklist in Task 1, not unit tests):

1. **Threshold dragged above `0` or below `-60`** — must clamp to `[-60, 0]`, never exceed the knob range.
2. **Range dragged past `±36`** — must clamp to `[-36, +36]`.
3. **Range line dragged across the threshold** — must flip sign cleanly with no NaN or divide (formula `range = clamp(yToDb(y) - thresholdDb, -36, 36)` handles it).
4. **Range line at neutral (`range == 0`) is not drawn** — clicking there must fall through to threshold drag or band-select, never hang or drag an invisible line; the range knob is the path from 0 to non-zero.
5. **Edge bands (first/last) line grab** — their threshold/range lines span the full band width, so the hit-test must use the full left/right span, not a shrunken interior.

---

### Task 1: Draggable threshold + range lines on the graph

**Files:**
- Modify: `app/src/MultibandCurveComponent.h`
- Modify: `app/src/MultibandCurveComponent.cpp`

**Interfaces:**
- Consumes: `pluginrack::MultibandEffect` (`bands[].thresholdDb`, `bands[].rangeDb`, `crossovers`, `crossovers.size()`), `pluginrack::kMultibandMinRangeDb`/`kMultibandMaxRangeDb`, `TraceGraphComponent::graphBounds`, `analyzer::frequencyToFraction`/`fractionToFrequency`, existing `dbToY`, `notifyEffectChanged`, `bandColour`, `theme::*`.
- Produces (all `private` on `MultibandCurveComponent`, used only inside this component):
  - `float hzToX(double hz, juce::Rectangle<float> graph) const`
  - `double xToHz(float x, juce::Rectangle<float> graph) const`
  - `float yToDb(float y, juce::Rectangle<float> graph) const`
  - `float bandLeftX(std::size_t index, juce::Rectangle<float> graph) const`
  - `float bandRightX(std::size_t index, juce::Rectangle<float> graph) const`
  - `int thresholdLineAt(juce::Point<float> position, juce::Rectangle<float> graph) const`
  - `int rangeLineAt(juce::Point<float> position, juce::Rectangle<float> graph) const`
  - `void selectBandForDrag(int index)`
  - `enum class DragMode { None, Crossover, Threshold, Range };`
  - members `DragMode dragMode = DragMode::None;`, `int dragIndex = -1;`, `DragMode hoverMode = DragMode::None;`
  - Removed: `freqToX`, `xToFreq`, `int dragCrossover`, `bool draggingCrossover`, `bool hoveringCrossover`.

- [ ] **Step 1: Add the coordinate helpers and the drag-state enum**

In `MultibandCurveComponent.h`, replace the `freqToX`/`xToFreq` declarations with `hzToX`/`xToHz` (graph-aware), add `yToDb`, `bandLeftX`, `bandRightX`, `thresholdLineAt`, `rangeLineAt`, `selectBandForDrag`, the `DragMode` enum, and the three members `dragMode`/`dragIndex`/`hoverMode`. Update `bandAtX`/`crossoverAt` to take a `juce::Rectangle<float> graph` argument. Remove `dragCrossover`/`draggingCrossover`/`hoveringCrossover`.

In `MultibandCurveComponent.cpp`, add to the anonymous namespace:
```cpp
constexpr float kLineHitRadius = 8.0f;    // vertical grab radius for the lines
constexpr float kThresholdMinDb = -60.0f; // matches the threshold knob range
constexpr float kThresholdMaxDb = 0.0f;
void drawDashedHorizontalLine(juce::Graphics& g, float y, float xStart, float xEnd,
                              float dash = 4.0f, float gap = 4.0f) {
    for (float x = xStart; x < xEnd; x += dash + gap)
        g.drawLine(x, y, std::min(x + dash, xEnd), y);
}
```

Implement:
```cpp
float MultibandCurveComponent::hzToX(double hz, juce::Rectangle<float> graph) const {
    return graph.getX() + analyzer::frequencyToFraction(hz) * graph.getWidth();
}
double MultibandCurveComponent::xToHz(float x, juce::Rectangle<float> graph) const {
    const float t = juce::jlimit(0.0f, 1.0f, (x - graph.getX()) / graph.getWidth());
    return analyzer::fractionToFrequency(t);
}
float MultibandCurveComponent::yToDb(float y, juce::Rectangle<float> graph) const {
    const float t = juce::jlimit(0.0f, 1.0f, (graph.getBottom() - y) / graph.getHeight());
    return kMinDb + t * (kMaxDb - kMinDb);
}
float MultibandCurveComponent::bandLeftX(std::size_t index, juce::Rectangle<float> graph) const {
    return hzToX(index == 0 ? kMinFreqHz : effect.crossovers[index - 1], graph);
}
float MultibandCurveComponent::bandRightX(std::size_t index, juce::Rectangle<float> graph) const {
    return hzToX(index >= effect.crossovers.size() ? kMaxFreqHz : effect.crossovers[index], graph);
}
```

- [ ] **Step 2: Route the existing paint + crossover hit-testing through the graph-aware helpers**

In `paint`, replace the `bandLeft`/`bandRight` lambdas with `bandLeftX(i, graph)`/`bandRightX(i, graph)`, and the crossover X line `graph.getX() + freqToX(...) * graph.getWidth()/getWidth()` with `hzToX(effect.crossovers[i], graph)`.

Update `bandAtX(float x, juce::Rectangle<float> graph)` to use `xToHz(x, graph)` instead of `xToFreq(x)`, and `crossoverAt(position, graph)` to use `hzToX(effect.crossovers[i], graph)` instead of `freqToX(...)`. Update `mouseDrag`'s crossover branch to use `xToHz(e.position.x, graph)`.

This is the correctness fix: the graph is `graphBounds` = the component reduced 66 px left / 120 px width, so the old component-width `freqToX`/`xToFreq` hit-testing was offset from the drawn handles by up to ~66 px. After this step, the crossover handle follows the mouse exactly.

- [ ] **Step 3: Add the line hit-tests**

```cpp
int MultibandCurveComponent::thresholdLineAt(juce::Point<float> p, juce::Rectangle<float> graph) const {
    for (std::size_t i = 0; i < effect.bands.size(); ++i) {
        const float y = dbToY(effect.bands[i].thresholdDb, graph);
        if (p.x >= bandLeftX(i, graph) && p.x <= bandRightX(i, graph)
            && std::abs(p.y - y) <= kLineHitRadius) return static_cast<int>(i);
    }
    return -1;
}
int MultibandCurveComponent::rangeLineAt(juce::Point<float> p, juce::Rectangle<float> graph) const {
    for (std::size_t i = 0; i < effect.bands.size(); ++i) {
        const auto& band = effect.bands[i];
        if (band.rangeDb == 0.0f) continue;                       // no line drawn at neutral
        const float y = dbToY(band.thresholdDb + band.rangeDb, graph);
        if (p.x >= bandLeftX(i, graph) && p.x <= bandRightX(i, graph)
            && std::abs(p.y - y) <= kLineHitRadius) return static_cast<int>(i);
    }
    return -1;
}
void MultibandCurveComponent::selectBandForDrag(int index) {
    if (index == selectedBand) return;
    selectedBand = index;
    if (onBandSelected) onBandSelected();
}
```

- [ ] **Step 4: Wire the new drag modes into the mouse handlers**

`mouseDown` (in priority order — crossover first, then threshold line, then range line, then plain band-select):
```cpp
const auto graph = TraceGraphComponent::graphBounds(getLocalBounds());
dragMode = DragMode::None; dragIndex = -1;
const int crossover = crossoverAt(e.position, graph);
if (crossover >= 0) { dragMode = DragMode::Crossover; dragIndex = crossover;
    setMouseCursor(juce::MouseCursor::LeftRightResizeCursor); return; }
const int thr = thresholdLineAt(e.position, graph);
if (thr >= 0) { selectBandForDrag(thr); dragMode = DragMode::Threshold; dragIndex = thr;
    setMouseCursor(juce::MouseCursor::UpDownResizeCursor); return; }
const int rng = rangeLineAt(e.position, graph);
if (rng >= 0) { selectBandForDrag(rng); dragMode = DragMode::Range; dragIndex = rng;
    setMouseCursor(juce::MouseCursor::UpDownResizeCursor); return; }
const int band = bandAtX(e.position.x, graph);
if (band != selectedBand) { selectedBand = band; if (onBandSelected) onBandSelected(); repaint(); }
```

`mouseDrag` (replace the crossover-only body; keep the crossover lower/upper clamp):
```cpp
const auto graph = TraceGraphComponent::graphBounds(getLocalBounds());
if (dragMode == DragMode::Crossover && dragIndex >= 0
    && dragIndex < static_cast<int>(effect.crossovers.size())) {
    // existing lower/upper ±kMinBandWidthHz clamp, but xToHz(e.position.x, graph)
    effect.crossovers[dragIndex] = juce::jlimit(lower, upper, (float)xToHz(e.position.x, graph));
    notifyEffectChanged();
} else if (dragMode == DragMode::Threshold && dragIndex >= 0) {
    effect.bands[dragIndex].thresholdDb =
        juce::jlimit(kThresholdMinDb, kThresholdMaxDb, yToDb(e.position.y, graph));
    notifyEffectChanged();
} else if (dragMode == DragMode::Range && dragIndex >= 0) {
    const float thresholdDb = effect.bands[dragIndex].thresholdDb;
    effect.bands[dragIndex].rangeDb =
        juce::jlimit(kMultibandMinRangeDb, kMultibandMaxRangeDb,
                     yToDb(e.position.y, graph) - thresholdDb);
    notifyEffectChanged();
}
```

`mouseUp`: reset `dragMode = DragMode::None; dragIndex = -1;` and `setMouseCursor(NormalCursor)`.

`mouseMove`: hover cursor — crossover → LeftRight, else threshold/range line → UpDown, else Normal; guard with `hoverMode` so `setMouseCursor` is only called on change.

- [ ] **Step 5: Draw the dashed range line**

In `paint`, inside the band loop, after the threshold line and before the selected-band outline:
```cpp
if (band.rangeDb != 0.0f) {
    const float rangeY = dbToY(band.thresholdDb + band.rangeDb, graph);
    g.setColour(colour.withAlpha(i == static_cast<std::size_t>(selectedBand) ? 0.6f : 0.3f));
    drawDashedHorizontalLine(g, rangeY, left + 4.0f, right - 4.0f);
}
```

- [ ] **Step 6: Build**

Run: `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1`
Expected: compiles clean, `PluginRack.exe` + `.pdb` copied to repo root.

- [ ] **Step 7: Regression + manual verification**

Run: `pluginrack_tests.exe "multiband*"`
Expected: 16/16 pass (no DSP change; confirms no accidental model/curve break).

Manual (in the app): (a) drag a crossover — the handle tracks the mouse and the TARGET curve refreshes (the earlier bug must stay fixed); (b) drag a threshold line — the threshold knob updates and the target/gain-change traces move; (c) drag the dashed range line up/down — the range knob updates, crossing the threshold flips compress↔expand; (d) grab a line of a non-selected band — it selects and the knobs re-sync; (e) a band with range 0 shows no dashed line, and clicking its threshold still selects/edits the threshold; (f) first and last bands' lines are grabbable across their full width.

- [ ] **Step 8: Commit**

```bash
git add app/src/MultibandCurveComponent.h app/src/MultibandCurveComponent.cpp
git commit -m "feat(multiband): drag threshold and range lines on the graph"
```
