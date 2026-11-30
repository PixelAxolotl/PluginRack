# Snapshot scenes: design plan

- Author: PixelAxolotl
- Date: 2026-11-28
- Status: implemented 2026-11-28. Recall currently uses the existing staged
  full-rig restore of the merged scene; the per-strip diff and one-shadow
  succession described under "Recall" remain the target design, not what
  shipped. See "Implementation notes" at the end.

## Goal

A save becomes one document. The document holds the audio device setup, the strip
identity and a list of named scenes. A scene holds the whole mix: plugin set and
order, plugin state, built-in effects, chain order, EQ, levels, pans, trims,
mutes, sends and routing. Recalling a scene changes only the mix. It never
reopens a device, changes the sample rate or buffer, or remaps input channels,
and the audio stream never stops.

This makes a scene a macro for the mix, not a second kind of save.

## Settled constraints

1. Recall must be continuous: no stream stop, no device reopen, no buffer
   underrun, no silence.
2. Scenes stay inside their parent save file. They are not portable to another
   save.
3. A scene covers the whole rig, not one strip.
4. A scene may change which plugins are loaded and in what order.
5. A scene may change routing and the set of buses.
6. A save opens its default scene.
7. Save writes the whole document and also writes the live mix into the active
   scene.
8. Snapshot captures the live mix under a name; the same name overwrites.
9. Missing or failed plugins prompt with abort or skip. Skip omits that slot.
10. There is no undo for a recall.

## What "gapless" can and cannot mean

Guaranteeable today: no stream stop, no device reopen, no underrun, no silence,
and no full-rig rebuild on the audio thread.

Not guaranteeable: a seam with no click for arbitrary VST3 plugins. Two chains
with different internal state (filter memory, envelopes, delay lines) produce a
step in the signal. A hard cut at an arbitrary sample turns that step into a
click. The only ways out are an ultra-short gain ramp at the swap, or accepting
the click.

This plan uses a 3 ms ramp on the affected strip's output around the switch.
That is a fade, but not a gap: the stream runs, only the strip's gain moves for
3 ms. If even that is unacceptable, the requirement has to change, because
"sample-accurate, click-free, arbitrary plugin graph change" is not achievable
without running and aligning two graphs and fading between them.

Per-strip latency is compensated by the engine. Switching strips at different
moments means inter-strip phase can shift between swaps. Continuity is defined
at the output stream, not at each individual strip.

## Data model

Current `pluginrack::Scene` (`core/include/pluginrack/Scene.h:319-335`) is the
whole document. Add a document type around it:

```cpp
struct SceneDocument {
    Scene base;                    // devices, input mapping, rate/buffer,
                                   // audio settings, strip identity
    std::vector<Scene> scenes;     // named mixes, in order
    int activeScene = 0;
};
```

`Scene` is reused for each scene so one strip type serves the engine and the
codec. Inside a scene, the device fields (`Channel::sourceDeviceId`,
`Channel::inputChannels`, `Output::deviceId`, `Output::firstChannel`,
`Scene::sampleRate`, `Scene::bufferFrames`, `Scene::audio`) are not serialized
and are ignored on recall. The validator rejects a scene that carries them.
This avoids a second strip type and the conversion code that would come with it.

Each scene also stores `name`, `isDefault` and its own `buses`, `routes`,
`busSends` and `busRoutes`, because routing and the bus set are scene data.

On camera: the document root keeps the base strip list, and every scene is
keyed by strip id. A scene may add a bus, but it may not invent a channel or
output id that the base does not have.

## Capture

`Save`:
- capture the live mix into the active scene;
- capture device data and strip identity into the base;
- write the whole document with the existing atomic write in
  `SceneBridge::save` (`app/src/SceneBridge.cpp`).

`Snapshot`:
- open a name prompt, pre-filled with the active scene name;
- case-insensitive name match overwrites that scene, otherwise append;
- make the written scene active;
- mark the document dirty only while the live mix differs from the active scene.

Scenes are numbered in file order. The default scene is a flag, not a position,
so scene 1 can be replaced without losing the startup default.

## Recall

Recall runs as a job on the message thread, reusing the staged restore shape
that already exists for full scene loads (`AudioEngine::beginSceneRestore`,
`AudioEngine::loadNextPendingInsert`,
`core` `SceneRestoreJob`, `app/src/AudioEngine.h:971-1038`), but with per-strip
commit instead of one full-rig swap.

1. Click a scene. Build a diff against the live rig, matched by strip id.
2. Classify each strip:
   - unchanged: no work;
   - value-only: same insert identity and order, same chain row set; numbers,
     bypass, EQ, built-in effects or plugin state differ;
   - structural: insert set, insert order, plugin identity, or bus set differ.
3. Pre-flight before any swap. Resolve every plugin the changed strips need
   (file present, class id present, state blob within the cap) and validate
   every routing target. Prompt once with Abort or Skip for anything missing.
   Abort ends the recall with the live rig untouched. After this point the
   recall cannot be undone, so no abort is offered.
4. Process the changed strips one at a time, in a fixed order: channels, buses,
   outputs. For each strip:
   - value-only: apply numbers and `setStateInformation` to the live instance;
   - structural: instantiate that strip's replacement inserts (one per
     message-loop turn), swap the strip at the next block boundary, then
     release the old insert instances before starting the next strip;
   - close docked editors owned by replaced inserts, rebuild the render plan,
     re-read latency, run the 3 ms output ramp.
   Only one strip's replacement chain exists at a time, so preparation memory
   and CPU stay bounded to a single strip instead of the whole rig. The cost is
   time: total recall time is the sum of the changed strips' preparation times.
5. Finish routing. New buses were built in step 4 but are not fed yet. Publish
   the new routes, bus sends and bus set as one control-plane snapshot, then
   release the buses that left the scene.
6. Report total time and the list of skipped slots.

Unchanged strips never leave the live chain. This is the "swap only changed
strips" rule from the settled constraints.

During steps 4 and 5 the rig holds a mix of old and new strips. Audio never
stops, and the last strip lands the target scene. Doing it strip by strip is
what keeps the shadow overhead at one chain rather than a copy of the whole rig.

## Failure handling

- Pre-flight fails: show the error, live rig untouched.
- User aborts during pre-flight: live rig untouched.
- User skips a missing plugin: omit that slot from the strip's prepared chain.
- A plugin fails to instantiate after the first swap: omit that slot, report it
  at the end. Mid-recall abort is not offered because it would leave the rig
  half recalled with no undo.
- Plugin dies after the switch: existing fault containment marks the insert
  `failed`, audio runs dry, Reload is available. No new path.
- Plugin state blob too large or corrupt: same prompt, skip omits the slot.

## UI

- Toolbar gets two actions: Save (document) and Snapshot (capture). The Snapshot
  control is enabled only while a named save is loaded.
- A scene selector sits next to Snapshot: dropdown of the save's scenes, current
  scene name, dirty dot when the live mix differs.
- Saves page lists each save's scenes under the save row: Load, Set default,
  Rename, Delete. This keeps scenes with the save they belong to.
- Snapshot overwrite of an existing name asks for confirmation, because there is
  no undo.
- Recall shows progress in the toolbar using the existing staged-restore
  pattern, with Cancel while preparing.

## Persistence and compatibility

- Schema 17. The reader accepts 15 and 16 and builds a document with one
  default scene equal to the old file. The writer always writes 17.
- Keep the existing atomic write and failure note behaviour in `SceneBridge`.
- Limits: 32 scenes per save, 64 characters per scene name, existing plugin
  state size cap applies per insert.
- The exit autosave writes the document with the active scene updated, so a
  crash reopens on the last mix.

## Tests

- `tests/test_scene_codec.cpp`: v15 migration, nested roundtrip, scene without
  device keys, unknown keys, limits.
- `tests/test_scene_validator.cpp`: scene ids must exist in the base; device
  keys in a scene are rejected; added buses keep unique ids.
- Engine tests: diff classification, skip-omits-slot, bus add and remove during
  recall, latency re-read after a structural swap, and at most one strip's
  replacement chain alive at a time.
- Manual: loopback capture during recall to prove no dropout; listen for a click
  at the seam; measure preparation time with a 10-plugin chain.

## Risks

1. The seam click. A 3 ms ramp is the proposed answer. If the user wants a
   strictly unfaded cut, clicks must be accepted.
2. Recall time is the sum of the changed strips. The first strip changes soon,
   the last one later, so a big scene change is heard as a succession and not a
   single jump. The UI has to show which strip is being prepared.
3. Shadow overhead is bounded to one strip's replacement chain, so CPU and
   memory do not double for the whole rig. A single very heavy plugin still
   bounds the peak.
4. Scene files grow with one plugin state blob per scene.
5. Open plugin editors must close when their instance is replaced, which is a
   visible action the user did not ask for.
6. A scene that changes chain latency shifts monitoring timing after the recall.
7. Applying `setStateInformation` to a live plugin can glitch or change latency
   inside some plugins. If measurement shows this, those strips move from
   value-only to structural.

## Staging

1. Document model, codec, validator, migration, tests.
2. Save and Snapshot capture, scene list, default scene on load.
3. Value-only recall in place, with progress and cancel.
4. Structural recall with the shadow job, per-strip swap, skip and abort.
5. Bus set and routing changes in recall.
6. Continuity measurement and seam tuning.

## Files expected to change

- `core/include/pluginrack/Scene.h`
- `core/include/pluginrack/SceneCodec.h`
- `core/src/SceneCodec.cpp`
- `core/include/pluginrack/SceneValidator.h`
- `core/src/SceneValidator.cpp`
- `app/src/SceneBridge.h`
- `app/src/SceneBridge.cpp`
- `app/src/AudioEngine.h`
- `app/src/AudioEngine.cpp`
- `app/src/MainComponent.h`
- `app/src/MainComponent.cpp`
- `app/src/SavesView.h`
- `app/src/SavesView.cpp`
- `tests/test_scene_codec.cpp`
- `tests/test_scene_validator.cpp`

## Open questions for review

1. Is a 3 ms output ramp acceptable as the definition of gapless (no gap, no
   click)?
2. Should a recall close open plugin editors for changed strips, or refuse the
   recall while one is open?
3. Is 32 scenes a reasonable cap?
4. If no save is selected when Snapshot is pressed, create a save first or
   refuse?

## Implementation notes

Shipped on 2026-11-28, extended 2026-11-29:

- `pluginrack::SceneDocument` (schema 17 as of the review follow-up) stores the
  base session plus up to 32 mix-only scenes, a `defaultScene` and a
  `pluginStates` blob table. Identical plugin blobs are stored once; inserts
  carry `pluginStateRef`. Documents up to 64 MiB load; a write is size-checked
  once before disk. Schema 15 scenes and schema 16 documents still load.
- `SceneBridge` reads a legacy scene file as a document with no scenes and
  writes documents for every save path, including autosave and exit. Autosave
  writes only `last.json` and keeps the previous copy as `last.json.bak`.
- The toolbar has Save, Snapshot and a scene selector. Snapshot normally touches
  only the save's scene list; if the live rig gained a strip since the save was
  written, the strip is added to the stored base first so Snapshot does not
  require a Save that would overwrite the active scene. Unrelated unsaved edits
  are left alone. Replace asks first. Save writes the document and refreshes
  the active scene.
- Recall merges the scene onto the live session (devices, input mapping, sample
  rate, buffer and audio tuning come from the live session) and never reopens
  devices. Value-only changes (gain, trim, pan, mute, solo, layout, EQ, insert
  bypass, side-chain and plugin state) are applied to the live instances, so
  plugin tails, editors and latency readings survive. Mixed or structural
  changes run the staged restore with the clock left running.
- A missing plugin is checked before a recall starts; the user can skip those
  inserts or cancel. A skipped insert stays in the scene as a failed ghost slot
  with its state blob, so the next Save does not erase it. Routing for strips
  the scene never saw is kept, so a channel added after a capture is not
  silenced.
- Strips or routing that refer to a channel or output the live session no
  longer has are pruned before writing and before recall.
- Every save keeps at least one scene named `Default`. The autosave holds
  exactly one `Default`, and every autosave and exit write replaces it even
  while a named save is loaded.
- A new named save starts with one `Default` from the live mix. Save As from a
  loaded save copies its scenes; the overwrite prompt reports how many are
  being replaced. Snapshot is disabled until the session has a save name.
- The Saves page expands the active save into scene rows with Recall, DEF
  (open on load), Rename, Dup, Up, Down and Delete; `Default` cannot be
  renamed, moved or deleted and every replacement or deletion asks first.
  Inactive saves expand to read-only names. One ACTIVE badge follows the live
  save and scene only.
- A structural recall reuses strips that already match the target exactly, so
  unchanged channels and outputs keep their plugin instances. Changed strips
  are still built in the staged restore. The clock keeps running and each
  output gets a 3 ms linear fade at commit. Cancel stops a staged recall
  without changing the live mix.
- A crash autosave records `sourceSave`; choosing Restore links the recovered
  mix back to that named save and reports it.
- Loading normalizes older files in memory: autosave collapses to its active
  mix, an empty named save gains `Default`, and a legacy named save renames its
  first scene to `Default`. A named save opens its `defaultScene`.
- `pluginrack-render` accepts a saved document and `--scene <name|index>`;
  without it, the document's default scene is rendered.
- Audit follow-up (2026-11-30): a target insert with an empty plugin state is
  rebuilt instead of being reported as a successful value change; Snapshot
  mirrors the live strip topology into the save after confirming removal of
  deleted channels, outputs and buses; live bus routes to outputs a scene never
  saw are kept; loading another save and cross-save recall ask before
  discarding unsaved edits; missing-plugin pre-flight includes bus inserts;
  normalization moves a late `Default` to the first row and remaps indices; and
  the capture/rename limits count Unicode code points through the same helper
  the validator uses.
- Review follow-up: value recall writes the correct EQ bypass polarity, applies
  plugin state only when the captured live state differs, compares routing by
  endpoint and buses by id so send, route and bus-value changes stay value-only,
  validates plugin-state size against the loader cap and scene names by code
  points, prompts before discarding unsaved edits, forces an autosave after two
  minutes of continuous editing, and keeps `last.json.bak` / named-save backups
  readable.
- A missed plugin lock during an in-process render repeats the insert's last wet
  block instead of dropping to dry.
- Windows endpoint formats are journaled before the system rewrite. The journal
  is read at the next launch, restored before any device opens, and kept when an
  endpoint could not be restored.

Deviations from this plan:

- Structural recall reuses exact matches but still rebuilds every changed
  strip in one staged pass; it does not build one changed strip at a time and
  swap it independently. Value-only recall avoids a rebuild entirely. Buffer,
  tap-ring and built-in processor preparation now runs before the audio lock;
  if the device format changed while the staged window was open, the job
  restages instead of publishing strips sized for the old block. The final lock
  only swaps ownership, rebuilds plans, retargets meters and publishes outputs.
  Scene capture snapshots strip pointers under the lock and serialises strings
  and plugin state outside it.
- Manual Save, Save As and Snapshot capture plugin state one insert at a time
  on the message loop behind a small progress window, so one slow plugin cannot
  block the UI for the whole write. Autosave and exit still take the synchronous
  path because they must finish during shutdown; the periodic safety net
  captures state only every tenth pass. A recall reuses its one live snapshot
  for the undo slot and strip-reuse comparison instead of walking the inserts
  three times.
- A recall cannot isolate an in-process plugin from a crash in its audio
  callback; the child host remains the isolation boundary. If a child dies the
  slot renders dry until it is rebuilt. This is unchanged by this work and is
  documented as the containment limit.
- Named saves and `last.json` keep one backup each, but there is no scene-count
  confirmation before overwriting a save from Save As (the dialog reports it) or
  a trash folder for deleted saves.
- The Windows endpoint-format journal is written before the system format
  changes and read on the next launch. A hardware test that crashes the app
  between the change and shutdown is still required to prove the restore path
  on a real endpoint.
