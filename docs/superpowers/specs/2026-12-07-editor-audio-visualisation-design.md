# Editor audio visualisation design

Status: approved 2026-12-07
Date: 2026-12-07
Repo: `C:\Users\thorz\OneDrive\Desktop\PluginRack`

## Intent

The isolated plugin editor currently has no audio, so a plugin's own meters, scopes,
reduction displays and animated visualisations stay frozen. Feed the editor process a
copy of the insert input so those native visuals move again, without giving up the
crash isolation that moved the editor out of the audio process.

## Goals

- The plugin's own editor visuals respond to the audio routed through that insert.
- Audio keeps running if the editor process crashes, hangs or is closed.
- The audio thread stays allocation-free, lock-free and non-blocking.
- Only an open editor pays the extra processing cost.
- The existing parameter relay and editor embedding keep working unchanged.

## Non-goals

- Bit-exact monitoring of the DSP child's post-plugin output.
- Audio playback from the editor process.
- Feeding the external side-chain key to the editor instance.
- A generic host-drawn meter replacing a plugin's own visualisation.
- Multiple editors sharing one audio feed.

## Constraints

- The audio callback is hard real-time: no heap allocation, no locks, no logging.
- `PluginUiHost` is a separate process with a JUCE message loop and no audio device.
- `UiSection` is a named shared-memory block created by the app before the UI host starts.
- `PluginHost` is message-thread owned, but `processBlock` runs on the audio thread.
- The UI host owns a second instance of the same plugin, separate from the DSP child.
- Block sizes are bounded by `pluginHostIpc::kMaxBlockFrames` (8192).
- The existing editor start/show/hide/close lifecycle and the 5 s start deadline stay.

## Approaches considered

1. **Feed the editor a copy of the insert input (chosen).** Tap the pre-insert stereo
   buffer in `PluginHost::processBlock`, publish it over shared memory, and run the
   editor-only instance's `processBlock` on a worker thread in the UI host. Native
   plugin visuals work and crash isolation is preserved. Cost: one extra plugin render
   per open editor.
2. **Draw host-side meters in the editor bay.** Cheap, but it is not the plugin's own
   visualisation and does not cover plugin-specific displays.
3. **Move the editor into the DSP child.** Native visuals and no duplicate processing,
   but an editor fault would take audio down with it. Rejected because isolation is the
   reason the UI host exists.

## Design

### Shared transport

Add a single-producer/single-consumer stereo ring to `pluginHostIpc::UiSection`:

```cpp
inline constexpr int kUiAudioFrames = pluginHostIpc::kMaxBlockFrames * 4; // 32768

struct UiAudioRing {
    std::atomic<std::uint32_t> writeFrame{0};
    std::atomic<std::uint32_t> readFrame{0};
    std::atomic<std::uint64_t> sampleRateBits{0}; // bit_cast<double>
    std::atomic<int> blockSize{0};
    float samples[kUiAudioFrames * 2] = {};
};
```

`UiSection` gains `UiAudioRing audio;` and `std::atomic<std::uint64_t>
audioBlocksProcessed{0}`. The ring stores interleaved stereo. The writer only publishes
whole blocks; if the free space is smaller than the block, it drops the block and the
visualisation skips a frame instead of blocking audio. The reader copies available
frames, never more than `kMaxBlockFrames`, and advances `readFrame` with release
ordering. Indices are free-running frame counters masked to the ring size, so wrap is a
pair of `memcpy`s, not a modulo per sample.

The ring is JUCE-free and lives in `app/src/PluginIpcLayout.h` next to
`SharedAudioBlock`, so the layout tests can cover it without linking JUCE.

### App-side tap

`PluginHost` already owns the child-process render path. Add:

```cpp
std::atomic<PluginUiHostClient*> uiAudioClient_{nullptr};
```

`PluginUiHostClient` is created once per `PluginHost` and kept alive for the slot's
lifetime. `stopUiHost()` stops the process but no longer destroys the client object, so
the audio thread can hold a stable pointer. `startUiHost()` reuses it.

In the child render branch of `PluginHost::processBlock`, after `childScratch_` is filled
with the pre-insert input and before `submitBlock`:

```cpp
if (auto* client = uiAudioClient_.load(std::memory_order_acquire))
    client->publishAudio(childScratch_, frames,
                         playSampleRate_.load(std::memory_order_relaxed),
                         playBufferSize_.load(std::memory_order_relaxed));
```

`publishAudio` is `noexcept`, message/audio-thread safe, and writes only when
`audioOpen_` is true. The in-process render path does not need the tap: its plugin
already processes the real audio.

`PluginUiHostClient` gains:

- `std::atomic<bool> audioOpen_{false}`.
- `std::atomic<int> audioWriters_{0}`.
- `void publishAudio(const juce::AudioBuffer<float>& buffer, int frames, double rate,
  int blockSize) noexcept`.

`publishAudio` increments `audioWriters_`, rechecks `audioOpen_`, interleaves the first
two channels into the ring, then decrements. `show()` sets `audioOpen_` after the host
accepts the show; `hide()` and `close()` clear it before sending the command. `close()`
waits for `audioWriters_` to reach zero (bounded by a few milliseconds) before tearing
down the shared section, so the audio thread cannot write into an unmapped block.

`PluginHost::startUiHost` stores the client pointer in `uiAudioClient_` when the client
object is created. `PluginHost` destruction runs only after rendering has stopped.

### UI-host renderer

`PluginUiHost` gains a small `UiAudioWorker : juce::Thread`:

- Reads the ring with acquire ordering into a preallocated `juce::AudioBuffer<float>`
  sized 2 × `kMaxBlockFrames`.
- Reads `sampleRate`/`blockSize` from the section. When either changes and is valid,
  calls `prepareToPlay(rate, blockSize)` on the editor instance.
- Calls `processBlock` with an empty `juce::MidiBuffer` and ignores the output. The
  editor reads the instance's internal meter/scope state on the message thread.
- Increments `audioBlocksProcessed` after each processed chunk.
- Sleeps 2 ms when no new frames are available; exits promptly on stop.

Start the worker after the editor is ready and before the dispatch loop. Stop and join
it before detaching/destroying the editor. It is not started if the editor never became
ready. The worker is the only caller of `processBlock` in the UI host.

`UiHostState` gains a `juce::CriticalSection renderLock`. The worker holds it around
`prepareToPlay` and `processBlock`; `UiOp::setState` and `UiOp::getState` hold it too,
because a plugin may not tolerate `setStateInformation` or `getStateInformation` while
`processBlock` runs. Parameter edits keep using the existing relay: JUCE's parameter
contract is thread-safe and a short message-thread edit needs no render lock.

### Visibility and cost

Audio is published only while the editor is shown. `show` enables the feed; `hide`,
`close`, editor crash, slot removal and DSP-child failure disable it. The UI host worker
keeps running but idles when the ring has no new frames. This keeps an open editor's
extra CPU bounded to its own render and stops the cost when the bay is hidden.

### Error handling

- A full ring drops the block; audio is never delayed for visualisation.
- A UI-host crash simply stops the reader; the app's audio path is unchanged.
- A DSP-child failure stops the editor feed through the existing UI-host stop path.
- `prepareToPlay` failure is not fatal to audio; the worker skips that chunk.
- The ring is zero-initialised by the named section; no uninitialised audio is read.

## Builder-check decisions

- **Parameter values.** The existing relay is the only parameter path. Rack edits go
  through `PluginHost::pushParameterToHost`; editor edits come back through the UI-host
  listener; `UiParamListener` applies them to the editor instance. No new parameter IPC
  is added. The DSP child and editor instance stay independent, as they already are.
- **Channel counts.** Inserts are stereo in the child path: `childScratch_` is always
  two channels, mono sources are duplicated, and anything above stereo uses the first
  two channels. The ring is interleaved stereo; the external key bus is not sent.
- **MIDI.** PluginRack has no MIDI routing; the in-process and child paths both call
  `processBlock` with an empty `MidiBuffer`. The editor worker does the same. Synth
  visuals are out of scope.
- **Bus setup.** The editor instance uses the same `PluginHost::instantiate` as the DSP
  child: stereo main input/output and the first aux input bus forced to stereo. It is
  prepared at 48 kHz / 512 before the editor is created, then re-prepared by the worker
  when the real format arrives.
- **Bypass and silence.** The tap sits after the `bypassed` early return, so a bypassed
  insert publishes nothing and its visuals hold. A silent input publishes zeros, so
  meters fall normally. Mute and transport stop reach the tap as the buffer the child
  would have received.
- **Owner of the feed.** `PluginUiHostClient` owns `audioOpen_` and the writer drain.
  `show()` opens the feed; `hide()`, `close()`, `PluginHost::stopUiHost()` and the
  UI-host death path close it. `stopUiHost` is the single disable point for slot
  removal, DSP-child failure and editor close. The section is not unmapped until the
  writer count reaches zero, so a dead host leaves a writable mapping, never a dangling
  one.
- **Format changes.** The worker re-prepares only on the first valid format, a sample
  rate change, or a block size larger than the prepared size. Smaller or jittering
  blocks reuse the existing preparation. Invalid or zero formats are ignored.

## Tests

- Core layout test: `UiAudioRing` indices wrap, free-space accounting is exact, and a
  full ring refuses the block without partial writes.
- App source pin: child `processBlock` publishes to `uiAudioClient_` before
  `submitBlock`; in-process path does not.
- New diagnostic `--test-ui-host-audio <bundle>`: start the UI host, show it, publish
  several blocks through `PluginUiHostClient`, wait for `audioBlocksProcessed > 0`,
  then close. CTest `pluginrack_ui_host_audio`, timeout 60.
- Existing `pluginrack_ui_host_embed`, `ui_host_param`, fault crash/hang and app battery
  must stay green.
- Manual check with the real Waveform Compressor and True Panner editors: meters/scopes
  move when signal is present and stop when the editor is hidden.

## Files

- `app/src/PluginIpcLayout.h` — ring and section fields.
- `app/src/PluginUiHostClient.{h,cpp}` — publish, visibility, writer drain.
- `app/src/PluginHost.{h,cpp}` — audio tap and stable client pointer.
- `app/src/PluginUiHost.cpp` — audio worker.
- `app/src/Main.cpp` — diagnostic.
- `app/CMakeLists.txt`, `README.md` — test registration and counts.
- `tests/test_plugin_ipc_layout.cpp`, `tests/test_underrun_paths.cpp` — coverage.

## Risks

- A plugin whose editor assumes it owns the processor may not tolerate `processBlock`
  from a worker while the message thread paints. This is the normal host contract, but
  a badly behaved plugin could still fault; it only faults the editor process.
- Duplicate processing raises CPU while an editor is open. The feed is off when hidden.
- The ring drops blocks under load, so very fast scopes may look less dense than the
  audio. Meters and reduction displays are unaffected.
- Cross-process shared audio adds a little memory per slot (about 256 KB).
- The editor instance's processing is not latency-aligned with the DSP child; visuals
  are indicative, not sample-accurate monitoring.
