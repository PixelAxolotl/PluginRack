# Scene model and validation

Scope (~6.2k lines, all read in full): Scene.h 349, SceneLimits.h 33, SceneValidator.h 45, SceneValidator.cpp 994, SceneCodec.h 20, SceneCodec.cpp 1016, SceneDocument.h 95, SceneDocument.cpp 679, SceneDiff.h 20, SceneDiff.cpp 287, SceneAvailability.h 23, SceneAvailability.cpp 32, CaptureCursor.h 200, SampleScrub.h 39, RenderSlicer.h 57; tests 1171/979/426/166/202/206. Call sites in `app/src` checked for each finding.

Base: core is unchanged since `cdd6d8e`; the report is anchored on HEAD `09c804f`, and S1's app-side anchors were re-read there.

## Bugs

`[S1] High | SceneDocument.cpp:23-31, 268-320 + MainComponent.cpp:1682-1686 | a recalled layout is applied with the live input mapping, and nothing reconciles the two | `copyStripMix` copies `layout` but never `inputChannels`, so `applySceneMix(liveRig, mix)` produces a Scene whose layout comes from the mix and whose mapping comes from the live rig; the comment at MainComponent.cpp:1682-1684 promises recall "cannot change … input mapping" but does not mention layout. `AudioEngine.cpp:4196-4202` then installs both as-is, and the render path writes only `min(2, mapping.size())` legs (`AudioEngine.cpp:1694`, `DeviceStream.cpp:1114-1125`) | recall a scene captured while the strip was stereo onto a strip that is now mono: layout becomes stereo, mapping stays `{0}`, right channel is silent — and the next Save/crash-recovery write is refused ("inputChannels [0] must contain exactly two…", SceneValidator.cpp:643-651), so saving stops until the mapping is fixed by hand | remap `inputChannels` when the layout changes (or refuse the layout change) and validate the merged Scene before applying | M | high`

`[S2] Medium | SceneValidator.cpp:955-989, SceneCodec.cpp:838-839, InputBufferPolicy.h:18 | audio.inputBuffer/outputBuffer are never range-checked, unlike bufferFrames (605-609) | both are copied raw and reach device open as the requested buffer size, with no clamp anywhere; wasapiProbeCapChannels right beside them *is* clamped (853-854) | a foreign/hand-edited scene asks a device for a 1,000,000-sample (or negative) block; open fails or latency explodes, reported as a device fault, not a bad scene | validate [32,8192] like bufferFrames, clamp in the codec | S | high`

`[S3] Medium | SceneCodec.cpp:574,615 + SceneValidator.cpp:529-554 | colourHue is the only float the validator never finiteness-checks, and dump() writes non-finite as null | `"colourHue": NaN` parses, passes validate(), saves as `null`, and `j.value("colourHue",0.0f)` then throws | a save that succeeds but can never be opened again (all scenes lost) | add isfinite/range check; reject unknown non-finite at the writer | S | high`

`[S4] Medium | SceneValidator.cpp:163-239 + SceneCodec.cpp:217 | duplicate effect ids are rejected for dynamics (155) and spectral (252) but not for multiband, de-esser, limiter or feedback suppressor; multiband defaults id to 1u | two multiband effects with absent ids collide by construction, and chain rows resolve by firstChainItemIndex (Scene.h:97) | a chain row silently runs the other effect, and tap latency is billed to the wrong row | validate ids for all six families | S | med`

`[S5] Medium | SceneCodec.cpp:894-1014, SceneDocument.cpp:420-530 | caps are enforced only by validate()/validateDocument(), never while parsing | a 64 MB document with a huge `scenes`/`inserts`/`channels` array is fully materialised into Scene objects before the "at most 32 scenes" check rejects it; SavesView re-parses every save on list (SavesView.cpp:409-420) | multi-hundred-MB transient allocation and a stalled UI from one hostile file | check array sizes before get_to, and the scene count before building | M | high`

`[S6] Medium | SceneCodec.cpp:918-979, SceneDocument.cpp:129-150 | a document scene's own schemaVersion is trusted | sceneMixJson keeps the key, fromJson re-runs every version migration on it, and findSceneDeviceKey does not reject it | a scene stamped `schemaVersion: 7` silently loses its side-chains, buses and sends on load, then that loss is saved back | force scenes to kSchemaVersion on read | S | med`

`[S7] Low | Scene.h:151-159, SceneCodec.cpp:685-715 | a legacy untyped item tap is resolved by type at render time but never pinned on save | resolveItemTap is only called from the engines (AudioEngine.cpp:2588-2616, MixerEngine.cpp:320-425); the stored tap keeps hasItemType=false, so reordering the chain afterwards moves the tap to a different processor | a saved send quietly taps the wrong row | resolve taps in captureSceneMix | S | med`

`[S8] Low | SceneAvailability.cpp:10-27 | an empty device id is "unavailable", and availability has no plugin notion | hasInput("") is false, so a strip with no device yet yields `input '' unavailable`; missing plugins are handled only in the pre-flight in MainComponent.cpp:1735 | confusing warning; a missing plugin's latency silently leaves the compensation sum | skip empty ids; report strip-level plugin misses here too | S | med`

`[S9] Low | CaptureCursor.h:175-176, DeviceStream.cpp:1005,1081 | targetDelay_ is a plain int written from two different audio callbacks | the input callback calls setTargetDelay after a starvation; the output callback calls applyRenderBlockFrames→setTargetDelay (AudioEngine.cpp:545-547) | benign today, but a data race on shared audio state | make it atomic<int>, or only write from the owning callback | S | med`

`[S10] Low | SceneCodec.cpp:1009-1011 | decode errors carry no path | the catch reports nlohmann's `[json.exception.type_error.302] type must be string, but is number`, with no scene/strip/key | a user with one bad field gets no way to find it; the whole save is refused | parse per strip/insert with a wrapped error that names the id | M | high`

## Optimisations

`[O1] SceneDocument.cpp:268-372,596-676 | applySceneMix copies the session Arc twice (pruneSceneMix by value, then result=session) and validateDocument runs it once per scene | a 32-scene save copies the full session (plugin blobs included) ~64× per validation, on the message thread, every autosave poll | make pruneSceneMix in-place on a moved copy, and diff/validate against base by reference | M`

`[O2] SceneDiff.cpp:99-192,273-283 | route comparisons are O(n²) (findRoute linear, called from four passes) | up to 1024 routes → ~1M comparisons per recall, plus repeated passes over the same sets | build one map keyed by (channelId<<32)|outputId | S`

`[O3] SceneDocument.cpp:129-149 | every scene is serialised to a string and re-parsed to strip device keys, and stores strip name/colourHue that applySceneMix never reads | two JSON round trips per scene at save, plus dead bytes in every document | build the mix JSON from the struct; drop name/colourHue | M`

`[O4] SceneDocument.cpp:366-372 | sameMix deep-copies both scenes (Scene a=left; Scene b=right) just to zero identity fields | sameMix runs on the edit poll; a 64 MB session is copied twice per call | compare field-by-field, or cache one normalised copy | S`

## Checked and sound

- Version gates are closed on both sides: codec rejects any schema outside 1..19 and the validator repeats it; tests cover every generation 1..19. Unknown keys are ignored on read and dropped on write.
- Float round-trip is exact (nlohmann shortest repr); optional sendGainDbR/latencyCompensation stay absent unless set. No truncation found.
- v8 auxBus→bus migration keeps name/gain/sends, creates no busRoutes, pins PostFader; pre-v8 clears side-chain keys even when hand-written.
- Cyclic bus routing is structurally impossible (buses only route to outputs); duplicate (channel,output)/(channel,bus)/(bus,output) pairs, zero ids, self side-chains and dangling tap rows are all rejected. Typed vs legacy tap resolution matches firstChainItemIndex exactly.
- pruneSceneMix drops deleted strips, routes, sends and side-chain refs; applySceneMix keeps live routing for strips the scene never saw. Deleting a channel does not make stored scenes unsaveable.
- Size caps are enforced at the app boundary on both text and file (SceneBridge.cpp:50,67).
- diffSceneMix covers every field copyStripMix moves, plus insert bypass/side-chain/identity, chain order and tap/gain changes; order-only changes are not reported.
- CaptureReadCursor's `needed=(frames-1)*ratio+2` bound and overrun/underrun resync keep indexes inside the ring; scrubNonFinite and planSlices handle zero, negative and aliased input.

## Open questions

- Was >64 inserts ever writable? SceneValidator.cpp:36-38 still calls inserts "unbounded" while 41/347 cap them at 64 (engine agrees, AudioEngine.h:42). If an older build allowed more, those files now fail to load at all.
- test_scene_validator.cpp:615-639 has a broken loop (the `for` only wraps the inserts push), so "many insert slots are allowed" does not exercise what it claims; same for the "unbounded" story.
- No test covers audio.inputBuffer/outputBuffer, colourHue, duplicate multiband/deEsser ids, a scene-level schemaVersion, or a layout recall over a mismatched mapping (S1).
