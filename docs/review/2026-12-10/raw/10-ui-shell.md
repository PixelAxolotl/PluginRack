# UI shell, rack and mixer

Scope: `app/src/MainComponent.*`, `Main.cpp`, `RackView.*`, `MixerComponent.*`, `ChannelStrip.*`, `InsertHost.h`, `InsertMiniView.*`, `MiniButton.h`, `MeterTicker.*`, `LevelMeter.*`, `IoView.*`, `SideChainBar.*`, `StripDialog.*`, `PatchesView.cpp`; `SavesView.cpp`/`SettingsView.cpp` skimmed for cross-calls. Base HEAD `09c804f`; anchors re-read after `a6ea128`/`e46178d`/`09c804f`.

## Bugs

[U1] High | app/src/DynamicsWindow.h:46-48 + app/src/ChannelStrip.cpp:445-453 | `closeButtonPressed()` calls `onClose()`, and the owner's `onClose` deletes the window it is executing inside | `delete window;` at ChannelStrip.cpp:451 and MixerComponent.cpp:464-471; same shape in DeEsserWindow:27, MultibandWindow:29, LimiterWindow:20, FeedbackSuppressorWindow:70, SpectralDenoiserWindow.cpp:575-583 | object destroyed inside the title-bar button's dispatch; UB, crash-prone on close. `EQWindow.cpp:596-605` documents exactly this hazard and defers via `callAsync`+`SafePointer` | copy the EQWindow pattern into the five windows | S | high

[U2] Medium | app/src/MixerComponent.cpp:612-619 | chain rows keep a 14 px floor no matter how little height is left, so they can consume the fader/meter/mute | `slotH = jlimit(14,20,(chainSpace-2*rowCount)/rowCount)`; `chainSpace` clamps at 0 but `slotH` does not, then `removeFromTop(slotH)` runs per row before `removeFromBottom` reserves mute and the meter column | 4+ rows in a short window leave gain, meter and mute at zero/negative height until the window is enlarged | reserve the fader minimum first and shrink rows to what actually fits | S | high

[U3] Medium | app/src/MiniButton.h:64-73 | `clickAction` fires on `mouseDown`; `mouseUp` only clears `pressed` | used for `removeButton` → `erasePlugin` (InsertHost.h:154-193, ChannelStrip.cpp:968-975) | a press dragged off the glyph still deletes the plugin and its state, with no confirmation and no way back | fire on `mouseUp` inside the bounds, like a normal button | S | high

[U4] Medium | app/src/PatchesView.cpp:441,526-527 | `expandedInput` and `dragIndex` are positional into vectors that `rebuild()` clears and refills in engine order (650-688) | selection is id-keyed (442), the open card and drag index are not; `refreshViews()` rebuilds on every structural change (MainComponent.cpp:484) | after a delete the open tap card re-opens on the neighbouring strip, so its sockets create sends from the wrong channel; a rebuild mid-drag leaves `dragIndex` past the end | key the card by channel id, bounds-check the drop | S | medium

[U5] Medium | app/src/RackView.cpp:414-415 | `refreshHeader()` builds a new `LevelMeter` every call, and `rebuild()` calls it on every `refreshViews` | `LevelMeter` owns heldPeak/hold-timer/ballistics (LevelMeter.h:85-99); only the readout mode is static | peak hold and smoothing blank on any insert add/remove, rename or view switch, plus one allocation and child insert per refresh | reuse the meter; re-target only when selection or layout changes | S | high

[U6] Low | app/src/SideChainBar.cpp:137-150 + MainComponent.cpp:2278-2281 | the bar is left targetless until the next rebuild when a restore fails at `beginSceneRestore` | `releaseDockedEditor()` clears the target before the call (MainComponent.cpp:2265/2309 → RackView.cpp:1373-1375); the early `return error` path skips `refreshViews`, so `updateSideChainBar` never re-resolves | strip is still live but its Key readout stays "-inf" until any other UI action rebuilds | call `updateSideChainBar()` on the error path | S | high

[U7] Low | app/src/ChannelStrip.cpp:419-427, 1108-1110 | a Gate row opens the shared dynamics panel but the panel is always built from the Compressor and titled "Compressor" | `activateBuiltIn` sends both Gate and Compressor to `openDynamicsWindow(Compressor)`; the constructor picks `*it` by `type` (425-427) and titles from it (433-435), so a channel whose Compressor was removed gets no panel at all (`it == end()` → return) | mislabelled panel; a gate-only channel cannot open its gate | fall back to the Gate effect when the Compressor is gone, and title from the requested type | S | high

[U8] Low | app/src/RackView.cpp:382-443 | no `else` for `ch == nullptr && out == nullptr`, so labels, gain, mute, pan and the previous meter keep their values | reachable through `ensureSelection()` with no channels and no outputs (317-351) | header shows a deleted strip's name over a dead fader | clear labels and disable controls in the empty branch | S | medium

[U9] Low | app/src/StripDialog.cpp:113-120 | `applyHexField` silently returns for anything but 6 digits, including valid 3-digit shorthand | editor shows no error; `pickedHue` keeps the old value | typed colour silently ignored | expand shorthand, mark invalid input | S | high

[U10] Low | app/src/IoView.cpp:55,176-210 | `selectedOutputId` is never validated or cleared | the picker just disables when the id resolves to nothing, while `onChange` (70-74) still writes with it | picker stays bound to a dead output; id reuse would silently rewrite a new output's start channel | clear it in `rebuild()` when the output is gone | S | medium

## Optimisations

[O1] app/src/RackView.cpp:4088-4145 | `insertBuiltIn` repeats the same `std::none_of` probe five times per owner, twice; iterate a `{type, factory}` table once | ~50 lines and one add path per type | low | S

[O2] app/src/RackView.cpp:3967-4076 | `setBuiltInBypass` spells out ten owner×type branches; dispatch on `(isOutput, type)` | ~110 → ~35 lines | low-medium (setter signatures differ) | S/M

[O3] app/src/RackView.cpp:2725-3140 | the five `focus*` openers re-implement ensure-effect, window, tap and close wiring; one helper with per-effect hooks | ~200 lines, and removes the divergence behind U1/U7 | medium | M

[O4] app/src/MixerComponent.cpp:1197-1222 | cache the strip's slot list per rebuild instead of re-deriving it in `resized()` | `resized()` runs on every drag tick | low | S

## Refuted on re-check

- The earlier Critical "SideChainBar raw `InsertSlot*` is dereferenced across a scene recall" is **not a bug**. Both recall paths call `router.releaseDockedEditor()` (MainComponent.cpp:2265, 2309), which runs `RackView::releaseEditorsNow()` and calls `sideChainBar.clearTarget()` *before* `beginSceneRestore`/`restoreScene` (RackView.cpp:1373-1375). Plugin removal goes through `pluginRemovingHook` (MainComponent.cpp:422) → the same clear. Built-ins never occupy an `InsertSlot`, and chain reorder moves `unique_ptr`s, so the pointer stays valid. What remains is the cosmetic error-path gap U6.
- "Gate raises the open Compressor panel" (High) is a dispatch slip in `activateBuiltIn`: a mislabel plus a gate-only-channel dead end, not a wrong-panel edit path. Downgraded to U7.

## Checked and sound

- Recall lifetime ordering: `releaseDockedEditor()` then `closeAllEqWindows()` then the engine call, with `refreshViews()` re-docking on completion; the docked editor is released while its processor is alive (the documented hazard is respected).
- `updateSideChainBar()` resolves `focusedInsertId` through `findInsert()` and clears the target when the id no longer resolves, so a rebuild after a swap cannot re-seat a stale pointer.
- `MeterTicker` holds `LevelMeter*` but `RackView` replaces the meter under the same ownership that unregisters it; the strip meter and header meter are separate instances.
- Strip views take device state only through `getChannelDeviceState`/`getOutputDeviceState` (ChannelStrip.cpp:843,891, IoView.cpp:179, MixerComponent.cpp:25/48/62/706, RackView.cpp:396/422/467).
- `PatchesView` writes routes by id, not by card index; `SavesView` and `SettingsView` were read for cross-calls only and show no ownership hazards.

## Open questions

- U1: does the real app close an effect window by title-bar button in normal use, or only via `eraseBuiltIn`? That decides whether the crash is reachable at all.
- U4: is a rebuild guaranteed between a delete and the next drag (a mouse-up boundary), or can a queued timer land mid-drag?
- U5: is the header meter's peak hold meant to survive a scene recall, or only a view switch?
