# Text-pin port inventory (Task 6, Step 1)

tests/test_underrun_paths.cpp holds 129 TEST_CASEs: 128 assert on source
text (readSource / functionBody / contains) and 1 is behavioural (line 736,
the two-thread DeviceOpenGate CAS test). Task 1-3 behaviours (mono pan and
routes, scene fade, mono fold/flip, restored routing) live in
app/tests/test_mono_routing.cpp, test_scene_fade.cpp, test_mono_output.cpp
and test_engine_harness.cpp; a grep for mono|fade|fold|pan|cachedChannelIndex
over the pins file finds only unrelated hits (device fade text, fader
colour, mono-input split, per-strip recall plan). Ported (Tasks 1-3) = 0.

Verdict key: MOVE = kept verbatim in a new home. PORT = replaced by a
buffer/state test listed under Target. DROP = deleted, with the one-line
reason. PART = pin covers two halves with different verdicts.

| Case | Name (short) | Pinned source | Verdict | Target / reason |
| --- | --- | --- | --- | --- |
| L109 | FIFO depth 8 + primed | DeviceStream.cpp OutputPlayback::open | PORT | app/tests/test_stream_sizing.cpp |
| L134 | never publishes a partial FIFO block | DeviceStream.cpp OutputPlayback::open/push | PART | PORT null-publish half (closed counting); DROP partial half (needs device callback) |
| L141 | fades short reads | DeviceStream.cpp OutputPlayback::open/callback | DROP | needs device callback to create a short read |
| L157 | input ring depth clamp | DeviceStream.cpp InputCapture::open | PORT | app/tests/test_stream_sizing.cpp (ring seam) |
| L171 | read delay ignores probe reserve | DeviceStream.cpp InputCapture::open | DROP | covered by test_delay_target/test_input_delay_plan; wiring needs a probe open |
| L189 | read delay owned by one controller | DeviceStream.cpp InputCapture::pull/open | DROP | covered by test_input_delay_plan/test_delay_target |
| L215 | low-latency backoff after starvation | DeviceStream.cpp InputCapture::pull | DROP | needs a real open (starvation state) |
| L226 | FIFO follows clock, corrects drift | DeviceStream.h/cpp OutputPlayback | PART | PORT render-headroom half (sizing seam); DROP drift-correction half (needs two clocks) |
| L243 | lock-free publish, counts underruns | DeviceStream.cpp InputCapture::pull/open | DROP | needs a device callback; adjacent counting covered by the stream-sizing null test |
| L263 | render never allocates | AudioEngine render() | DROP | no observable seam device-free (allocation, not behaviour) |
| L282 | render-miss silence lock-free | AudioEngine render() | DROP | no seam: forcing a miss needs stateLock, which is private |
| L302 | render waits briefly for state lock | AudioEngine render(), BriefTryLock | DROP | no observable seam device-free (lock timing) |
| L313 | prepare/release outside state lock | AudioEngine prepare/release | DROP | structural; no observable seam device-free |
| L331 | prepareToPlay re-prepares families | AudioEngine prepareToPlay | DROP | processor tables are internal; no observable seam device-free |
| L367 | taps and latency rules | AudioEngine render/plan/latency helpers | DROP | covered by test_mixer_engine tap/latency suites; render side covered by the new strip-order test |
| L452 | item tap pushes and bills one row | Scene.h + MixerEngine.cpp | PART | PORT ring half (tests/test_tap_delay.cpp); DROP billing half (covered by test_mixer_engine) |
| L503 | patch latency labels | PatchesView.cpp + stripLatencySamples | DROP | UI text |
| L529 | chain row always resolves to effect | AudioEngine ensure*ChainItem | PORT | app/tests/test_scene_chain.cpp (restoreScene + makeScene healing) |
| L549 | panel owns editor bay | RackView.cpp refreshEditor | DROP | UI |
| L592 | latency tuning reaches opens | DeviceStream.cpp openWithPreferredType | DROP | covered by test_device_type_policy; wiring needs devices |
| L617 | startup probes + opens once | openStripsDevicesNow/openAllDevicesPass | DROP | needs devices |
| L644 | failing devices silenced + named | openAllDevicesPass/getDeviceOpenStatus | DROP | UI progress text; needs devices |
| L668 | stuck open times out | AudioEngine.h DeviceOpenDeadline + pass | DROP | needs devices; the gate CAS half is kept via L736 |
| L736 | cancel vs beginInstall gate race | DeviceOpenGate.h (threads,Atomics) | MOVE | tests/test_device_open_gate.cpp (behavioural, kept verbatim) |
| L787 | prune never closes under lock | AudioEngine pruneUnusedCaptures | DROP | needs devices on the map to exercise the path |
| L814 | one device type, no retry | setOutputDeviceImpl + openWithPreferredType | DROP | needs devices |
| L827 | settings apply fails safe | reloadDevicesAsync + views | DROP | needs devices and the message loop |
| L853 | clock reopen feeds other outputs | setOutputDeviceImpl | DROP | needs devices |
| L870 | buffer requests match device buffer | openWithPreferredType | DROP | needs a driver that negotiates |
| L883 | reused ASIO client released first | openAllDevicesPass | DROP | needs an ASIO client |
| L945 | in/out buffer sizes independent | AudioEngine.h setters | PORT | app/tests/test_buffer_restart.cpp (device-free store + getDeviceSettings) |
| L955 | restore starts inserts on child | AudioEngineScene loadNextPendingInsert | DROP | needs child processes |
| L971 | restore loads plugins first | prepareSceneRestore/loadNextPendingInsertBlocking | DROP | needs child processes |
| L989 | sync restore drains staged queue | beginSceneRestore | DROP | needs staged restore + message loop |
| L997 | staged restore keeps loop free | timerCallback/destructor | DROP | needs the message loop |
| L1012 | save captures live plugin state | PluginHost capture path | DROP | needs plugin hosts |
| L1031 | control calls bound lock wait | PluginProcessHost control path | DROP | needs plugin hosts |
| L1041 | save captures with bounded path | AudioEngineScene save path | DROP | needs plugin hosts |
| L1052 | manual save marks bounded captures | applySceneValues save path | DROP | needs plugin hosts |
| L1066 | views read locked snapshot | ChannelStrip/MixerComponent refresh | DROP | UI |
| L1092 | open input reused or released | setChannelInputDeviceImpl/getClockDescription | DROP | needs devices |
| L1113 | VST scan in child, create on thread | addPluginAsync/addOutputPluginAsync | DROP | needs child scan process |
| L1165 | crashes log backtrace | Main.cpp + CMakeLists | DROP | build file; no unit-testable behaviour |
| L1176 | save captures outside audio lock | makeScene | DROP | no observable seam (lock discipline, not state) |
| L1192 | removing last channel refused | removeChannel | PORT | app/tests/test_scene_guards.cpp (device-free refusal) |
| L1210 | exit autosave never swallows failure | MainComponent saveSceneOnExit | DROP | needs save paths and process exit |
| L1226 | headless probe waits, no modal | MainComponent recall probe | DROP | UI/modal behaviour |
| L1245 | saves validated after loading | SceneBridge loadValidated* | PORT | app/tests/test_scene_bridge.cpp (temp-file round trip) |
| L1258 | scene/plugin inputs bounded | loadValidatedDocument + PluginHost | PART | PORT oversize-file half; DROP plugin-state half (needs plugin host) |
| L1270 | save names reject reserved/l long | SceneBridge save-name helpers | PORT | app/tests/test_scene_bridge.cpp via public checkSaveName |
| L1277 | deps pinned to hashes | tools/vcpkg files | DROP | build file; no behaviour |
| L1304 | discovery and scanning bounded | PluginLibrary/PluginHost::scanFile | DROP | needs scan processes |
| L1324 | picked class reaches loader | chooseDescription/addPluginAsync | DROP | needs real plugins |
| L1343 | new inserts start on child | PluginHost loadFromFile/startChildInsert | DROP | needs child processes |
| L1423 | menu refreshes on scan finish | PluginMenu ScanRefresh | DROP | UI |
| L1433 | reset restores dynamics + chain | MainComponent reset | DROP | UI |
| L1442 | clock callback records telemetry | render/recordRenderTelemetry | PORT | app/tests/test_render_stages.cpp (device-free render) |
| L1470 | low-latency search via settings path | tickLatencyProfile/startLatencyProfile | DROP | covered by test_latency_profile; wiring needs devices |
| L1491 | non-clock output monitor depth | setOutputDeviceImpl + Scene.h | DROP | needs devices |
| L1503 | callbacks use MMCSS, no denormals | audioDeviceIOCallbackWithContext | DROP | needs real device threads |
| L1517 | clock FIFO trimmed after hand-off | setTargetFillBlocks + callback | PART | PORT message-thread half; DROP callback-trim half (needs a live clock) |
| L1552 | ASIO failure explains single client | openWithPreferredType | DROP | needs an ASIO driver |
| L1564 | duplex clock carries captures | InputCapture/OutputPlayback opens | DROP | needs duplex devices |
| L1615 | refused duplex falls back to split | setChannelInputDeviceImpl/setOutputDeviceImpl/pullDuplexInput | DROP | needs duplex devices |
| L1626 | backend visible on strips + budget | DeviceBackend.h/DeviceControl | DROP | covered by test_device_type_policy (labels); wiring is UI |
| L1655 | clock output blue dot | DeviceControl/MixerComponent | DROP | UI |
| L1673 | Force ASIO picks interface | forceAsio/retargetInputs | DROP | needs an ASIO device |
| L1725 | Auto input follows clock | setChannelInputDeviceImpl + InputBufferPolicy | DROP | covered by test_input_buffer_policy |
| L1741 | Auto output settles on minimum | openWithPreferredType + OutputBufferPolicy | DROP | covered by test_output_buffer_policy |
| L1758 | teardown/reopen on message thread | InputCapture/OutputPlayback close + open | PART | PORT worker-close half (device-thread rule without devices); DROP live-affinity half (needs a running device) |
| L1792 | budget names split devices | getLatencyReport/LatencyBudgetView | DROP | needs devices; view text is UI |
| L1814 | input menus sized by device | forceAsio enumeration | DROP | UI |
| L1824 | latency report splits stages | getLatencyReport/LatencyBudgetView | DROP | needs devices for a valid report; profile machine covered by test_latency_profile |
| L1856 | duplex open names endpoint | openWithPreferredType | DROP | needs duplex devices |
| L1866 | negotiated buffer accepted | openWithPreferredType | DROP | needs a negotiating driver |
| L1880 | clock loss promotes or falls back | handleClockLoss/refreshDeviceAvailability/checkClockHealth | DROP | covered by test_clock_failover; wiring needs devices |
| L1950 | health drives auto-reload | setOutputDeviceImpl/maybeReclaimClock/reloadDevicesAsync | DROP | covered by test_stream_health; wiring needs devices |
| L1966 | capabilities cached after open | recordDeviceCapabilities | DROP | covered by test_device_cache (codec half); wiring needs an open |
| L1977 | every open logs endpoint + time | openAllDevicesPass body | DROP | needs devices |
| L1989 | retry ladder is one short retry | openAllDevicesPass | DROP | literal constant; needs devices |
| L1995 | WASAPI parallel, ASIO serialized | openAllDevicesPass | DROP | needs devices |
| L2027 | cached mode bypassed on apply | applyDeviceSettings/reloadDevicesAsync | DROP | needs devices |
| L2039 | ASIO enumeration serialized | asioDevices | DROP | needs an ASIO driver |
| L2053 | cached shared skips exclusive probe | setOutputDeviceImpl | DROP | needs devices |
| L2073 | scene v6 switches opt-in | SceneCodec/Scene.h/makeScene | DROP | covered by test_scene_codec v6 cases |
| L2102 | probe cap reaches juce backend | probe env/AudioSettings/makeScene | DROP | covered by test_audio_device_probe + test_scene_codec |
| L2131 | settings exposes probe cap | SettingsView.h/cpp | DROP | UI |
| L2147 | juce probe patch shipped + applied | tools/juce-patches/*, CMakeLists | DROP | build files; no behaviour |
| L2164 | swaps release editors first | RackView/MainComponent release | DROP | UI |
| L2182 | reload detaches child before reap | reloadInsert | DROP | needs child processes |
| L2208 | child slot editor param edits | PluginHost param forwarding | DROP | needs child processes |
| L2265 | short miss run != crashed child | noteChildMiss/fetchBlock | DROP | needs child processes |
| L2297 | crash offers newest autosave once | Main shutdown/SceneBridge | DROP | process lifecycle; needs save dirs |
| L2330 | fader follows colour change | ChannelStrip/MixerComponent refresh | DROP | UI |
| L2369 | restore carries matching streams | carryOverSceneDevicesLocked/open | DROP | needs devices |
| L2409 | mapping edit reopens once per split | setChannelLayout/reopenInputsAsync | DROP | needs captures on devices |
| L2439 | slope picker writes 48 | EQWindow picker + engine snap | PART | PORT engine snap half (setChannelEq clamps 36 to 48); DROP picker half (UI) |
| L2456 | refused rename keeps strip title | ChannelStrip/MixerComponent rename | DROP | UI dialog owns the refusal |
| L2466 | engine refuses past scene caps | SceneLimits/SceneValidator/addChannel | PART | PORT engine silent-return half; DROP validator half (covered by test_scene_validator) |
| L2481 | autosave reads backup first | SceneBridge candidates | DROP | needs save paths on disk |
| L2491 | value recall passes EQ polarity | applySceneValues | PORT | app/tests/test_scene_guards.cpp (device-free value recall) |
| L2501 | refused rename keeps dialog open | StripDialog | DROP | UI |
| L2516 | per-strip recall swaps one by one | commitSceneRestore/stagedRecallGraphMatches | DROP | needs devices (per-strip reopen) |
| L2557 | one shared meter clock | LevelMeter/MeterTicker | DROP | UI timer wiring |
| L2586 | side-chain stays on child | setPluginSideChain/reloadInsert | DROP | needs the child renderer to observe |
| L2612 | child key bus always stereo | PluginHost instantiate | DROP | needs child processes |
| L2624 | ui host prepares before creating | PluginUiHost::run | DROP | needs the UI host process |
| L2638 | rack uses remote editor path | RackView/PluginHost remote editor | DROP | needs child processes |
| L2648 | remote editor fitted, not stretched | remoteEditorClientRect/refreshEditor | DROP | UI geometry |
| L2666 | wedged UI host retires client | refreshEditor/resized | DROP | needs the UI host process |
| L2687 | app relays isolated param edits | PluginUiHost::run/Client | DROP | needs the UI host process |
| L2716 | isolated editor parameter edits | timer/watcher/retry/startUiHost | DROP | needs child processes |
| L2824 | removing insert stops UI host | removePlugin/removeOutputPlugin | DROP | needs child processes |
| L2893 | hiding rack hides remote editor | RackView visibilityChanged | DROP | UI |
| L2903 | default editor path is remote | showEditor/createEditorForDock | DROP | needs child processes |
| L2911 | child never builds in-process editor | showEditor | DROP | needs child processes |
| L2941 | child render tap before submitBlock | processBlock publishAudio | DROP | needs the child renderer |
| L2950 | ui host client survives stopUiHost | stopUiHost | DROP | needs the UI host process |
| L2957 | ui host render worker locks state | PluginUiHost UiAudioWorker | DROP | needs the UI host process |
| L2971 | ui host re-prepares on format growth | PluginUiHost prepare | DROP | needs the UI host process |
| L2977 | ui host client gates writers | PluginUiHostClient | DROP | needs the UI host process |
| L2988 | spent child budget still renders | processBlock kChildBudgetFloorMs | DROP | needs the child renderer |
| L3026 | child DSP uses Pro Audio MMCSS | RestrictedHost::runHost | DROP | needs the child process on Windows |
| L3039 | child prepare preserves latency | prepareToPlay/publishPreparedChildHost | DROP | needs the child host |
| L3051 | render skips side-chain keys when idle | AudioEngine render() hasSideChain | DROP | needs the child renderer to observe key counts |
| L3058 | parallel child inserts per stage | render() submitChildBlock | DROP | needs child inserts |
| L3071 | no DEBUG-pop probe remains | sweep over PluginHost/AudioEngine/SettingsView | DROP | no behaviour (absence sweep; CI grep covers it) |
| L3101 | slim stage diagnostics wired | RenderStageSample/consume/getFifoDiagnostics | PART | PORT engine half (publish + consume device-free); DROP Settings-view half (UI) |
| L3150 | stage line latest + aligned | SettingsView stage line | DROP | UI |

Counts: ported (Tasks 1-3) 0; moved 1 (L736); ported here 19 pins
(L109, L134, L157, L226, L452, L529, L945, L1192, L1245, L1258, L1270,
L1442, L1517, L1758, L2439, L2466, L2491, L3101, plus the 0d107dc
applyBufferSize regression which has no pin and closes a coverage gap);
dropped 110.

Fix round (review 2026-12-10): three more source-text pins lived outside
the deleted file and are handled here, so `rg readSource tests/` is now
empty (no helper, no include, no case remains):
- PORT tests/test_crash_context.cpp:77-94 ("audio path publishes a label
  around every plugin render") -> app/tests/test_crash_labels.cpp: both
  halves observed behaviourally. makeCrashLabel text + registry stability
  at creation (incl. the empty-strip "output" fallback); a stale label is
  cleared by one device-free harness render with a probe insert (set/clear
  pair runs per render site). The output render site shares the identical
  set/clear shape but has no output-probe seam, so it is not independently
  pinned.
- PORT tests/test_named_event.cpp:172-181 ("child submit copies the key
  bus") -> tests/test_named_event.cpp "submit packs the key bus when the
  key is complete": the copy logic moved verbatim into
  pluginHostIpc::packKeyBus (PluginIpcLayout.h, header-only so core tests
  reach it) and submitBlock delegates to it. The test drives packKeyBus on
  a stack SharedAudioBlock (complete / missing / short key).
- DROP tests/test_named_event.cpp:129-170 (event wiring across child and
  app): needs child processes.
- DROP tests/test_insert_scrubber.cpp:171-186 (ScopedNoDenormals in the
  device callback): needs a device callback.
- PORT the restart call sites (Finding 2): both applyBufferSize bodies
  gained a TestDriverStub seam (DeviceStream.h; message-thread only, unset
  in production). A stub reporting stale actual == current takes the
  "The device kept its current buffer size." refusal path; a stub reporting
  the new size succeeds. This pins the 0d107dc call sites, not just the
  helper truth table.
- NOTE tests/test_stream_sizing.cpp: outputFifoLayout is likewise
  helper-not-callsite: open() needs devices, so the open call sites stay
  unpinned by necessity (reviewer-rated Minor).

Port plan (each asserts on buffers or state, never source text):
- tests/test_device_open_gate.cpp: L736 moved verbatim; registered in tests/CMakeLists.txt.
- tests/test_tap_delay.cpp (core, no JUCE): DelayRing helper + 2 cases (L452 ring half).
- app/tests/test_buffer_restart.cpp: DeviceStream.h seam
  bufferRestartNeedsFullOpen(requested, actual) used by both applyBufferSize
  bodies + member invalid/no-device rails + setInput/OutputBufferSize
  independence (L945) + the 0d107dc regression (actual == current but !=
  requested takes the full-open path, proved through the helper truth
  table and the member early-return).
- app/tests/test_stream_sizing.cpp: DeviceStream.h seams
  outputFifoTargetFrames/Capacity/PrimeFrames + inputRingCapacity used by
  both opens; 4 cases (L109, L134 null half, L157, L226 headroom half,
  L1517 message half).
- app/tests/test_device_threading.cpp: close()s marshal to the caller
  thread (L1758 worker-close half); the reset-line revert proves the
  post-close zeroed state.
- app/tests/test_render_stages.cpp: pre-insert capture keys are
  strip-order independent (both channel orders, trim x2 one leg), stage
  sample publishes + consumes, telemetry counts (L1442, L3101 engine half).
- app/tests/test_scene_guards.cpp: EQ bypassed-polarity value recall,
  slope snap 36 -> 48, strip caps, remove-last-channel refusal (L2491,
  L2439 engine half, L2466 engine half, L1192).
- app/tests/test_scene_bridge.cpp: SceneBridge::load valid-document round
  trip, 40-output rejection, garbage + 64MB+1 oversize rejection,
  checkSaveName reserved/64-char rules (L1245, L1258 file half, L1270).
- app/tests/test_scene_chain.cpp: dangling chain row heals to a default
  effect through restoreScene + makeScene (L529).
- app/tests/test_crash_labels.cpp (fix round): makeCrashLabel text +
  registry stability; a stale label is cleared by one harness render with a
  probe insert (crash_context.cpp:77-94 pin port).
- tests/test_named_event.cpp "submit packs the key bus" (fix round): drives
  pluginHostIpc::packKeyBus on a stack block; submitBlock delegates to it
  (key-bus pin port; event-wiring case dropped: needs child processes;
  denormals case in test_insert_scrubber.cpp dropped: needs device
  callback).
- app/tests/test_buffer_restart.cpp call-site cases (fix round): both
  applyBufferSize bodies through the TestDriverStub seam, stale actual
  takes the refusal path, fresh actual succeeds (0d107dc at the call
  sites, not just the helper).

Step 3 revert log (every ported test FAILED with its guarded line reverted
and PASSED restored):
- [x] gate move: identical file, no revert needed (behavioural, moved verbatim).
- [x] tap_delay replay: `writePos_ = pos` -> `= 0` in TapDelay::push
  FAILED (replayed 2.0f for 1.0f); restored PASS.
- [x] buffer_restart refusal table: `return actual != newSize` -> `return
  false` in bufferRestartNeedsFullOpen FAILED (all mismatch rows false);
  restored PASS.
- [x] buffer_restart guards: both `if (newSize <= 0)` lines removed
  FAILED (got "No ... device is open."); restored PASS.
- [x] buffer_restart independence: `settings.outputBuffer =
  requestedOutputBufferSize_` -> `requestedInputBufferSize_` FAILED (128
  == 512); restored PASS.
- [x] stream_sizing prime: `: targetFillBlocks` -> `: 0` FAILED
  (primeFrames 0 == target 3840); restored PASS.
- [x] stream_sizing retarget: removed setTargetFillBlocks store FAILED
  (0 == 512); restored PASS.
- [x] device_threading: removed `getInstanceWithoutCreating() == nullptr`
  FAILED (watchdog: firstDone false); restored PASS.
- [x] render_stages order: removed right-leg preInsertTap copyFrom FAILED
  (0.25f <= 1e-4f); restored PASS.
- [x] render_stages stage: removed publish-side `stageSampleMs_` store
  FAILED (0 != 0); restored PASS. (The peak-reset line is
  concurrency-only: single-threaded the value-zeroing already empties the
  sample, so the test observes the publish + the empty-gate contract.)
- [x] render_stages telemetry: removed `renderTelemetry_.push` FAILED
  (0 >= 2); restored PASS.
- [x] scene_bridge valid: removed `normalizeDocumentScenes` FAILED
  (gain 0.0 == 6.0); restored PASS.
- [x] scene_bridge rejected: removed `validateDocument` refusal FAILED
  (wide doc loaded); restored PASS.
- [x] scene_bridge names: removed `isWindowsReservedName` check FAILED
  (com1 accepted); restored PASS.
- [x] scene_chain: disabled `healDanglingChainRows` call FAILED
  (!healed); restored PASS.
- [x] buffer_restart call sites: `bufferRestartNeedsFullOpen(newSize,
  actual)` -> never-true in both applyBufferSize bodies FAILED (got {} not
  the refusal); restored PASS. The TestDriverStub seam ({480, 480})
  exercises the real call path without hardware.
- [x] crash label text: `" insert "` -> `" slot "` in makeCrashLabel
  FAILED ("Vox slot 9 ..." != "Vox insert 9 ..."); restored PASS.
- [x] crash clear: removed both `clearCurrentRender()` calls in render
  FAILED (stale label survived); restored PASS. The harness probe hits the
  channel site; the output site shares the shape but has no probe seam.
- [x] key bus: `keyL[i]` -> `0.0f` in packKeyBus FAILED (0.0f == 0.25f x64);
  restored PASS. Call-site deletion in submitBlock is not independently
  executable without a child process; the test pins the exact logic
  submitBlock delegates to.
