# PluginRack Documentation

Complete user reference, troubleshooting guide, and developer documentation for **PluginRack** (Windows x64).

---

## Table of Contents

- [Part 1 — User Reference](#part-1--user-reference)
  - [1.1 Launching, Single Instance & System Tray](#11-launching-single-instance--system-tray)
  - [1.2 Workspace Views](#12-workspace-views)
  - [1.3 Channels, Buses, Outputs & Routing](#13-channels-buses-outputs--routing)
  - [1.4 VST3 Plugins, Isolation & The Plugin Library](#14-vst3-plugins-isolation--the-plugin-library)
  - [1.5 Built-In Effects](#15-built-in-effects)
  - [1.6 Side-Chaining & Aux Buses](#16-side-chaining--aux-buses)
  - [1.7 Audio Devices, Loopback, Virtual Cables & Clocking](#17-audio-devices-loopback-virtual-cables--clocking)
  - [1.8 Settings, Latency Tuning, ASIO & Round-Trip Measurement](#18-settings-latency-tuning-asio--round-trip-measurement)
  - [1.9 Saves, Mix Snapshots & Crash Recovery](#19-saves-mix-snapshots--crash-recovery)
  - [1.10 Command-Line Utilities & Data Locations](#110-command-line-utilities--data-locations)
- [Part 2 — Troubleshooting & Diagnostics](#part-2--troubleshooting--diagnostics)
- [Part 3 — Developer & Build Guide](#part-3--developer--build-guide)
  - [3.1 Requirements & Supported Versions](#31-requirements--supported-versions)
  - [3.2 Building PluginRack](#32-building-pluginrack)
  - [3.3 Headless Rendering (`pluginrack-render`)](#33-headless-rendering-pluginrack-render)
  - [3.4 Running Tests](#34-running-tests)
  - [3.5 Project Layout](#35-project-layout)
  - [3.6 WASAPI Probe Cap & JUCE Patches](#36-wasapi-probe-cap--juce-patches)
  - [3.7 Engineering Invariants & Notes](#37-engineering-invariants--notes)
  - [3.8 Internal Design & Status Documents](#38-internal-design--status-documents)
- [Part 4 — License](#part-4--license)

---

# Part 1 — User Reference

## 1.1 Launching, Single Instance & System Tray

Launch `PluginRack.exe`. Audio devices probe and open on a background thread so the window becomes responsive immediately; the top toolbar displays `Starting audio...` with progress while drivers initialize.

- **Single-instance behavior:** Only one interactive GUI session runs at a time. Launching `PluginRack.exe` again brings the running window to the front (restoring it from the tray or minimized state).
- **Helper child processes:** Short-lived and background helper modes (`--screenshot`, `--list-devices`, `--list-plugins`, `--scan-plugin`, `--plugin-host`, `--plugin-ui-host`, `--recall-probe`, and gated `--test-*` diagnostics) run as separate processes launched by the app or CLI.
- **Close to tray:** By default, clicking the window close button hides PluginRack to the Windows notification area (system tray) while audio continues running; nothing is saved on hide. To save the exit autosave and quit completely, right-click the tray icon and choose **Quit**, or disable **Minimize to system tray when closed** in **Settings**.

---

## 1.2 Workspace Views

The top toolbar switches between seven views and hosts **Snapshot**, the **Scenes** selector, **Save**, **Menu**, live clock status, latency readout, and the audio error indicator (`!`):

- **Racks** — Detailed per-strip workspace with four columns:
  1. Strip controls (name, device selector, input mapping, trim, pan, gain fader, meter, mute/solo).
  2. Insert chain (EQ, built-in effects, and up to 64 VST3 inserts per strip). Every filled card shows a live read-only thumbnail: EQ shows its curve and spectrum, Dynamics shows both transfer curves and gain-reduction bar, Multiband Comp and De-esser show spectrum traces, Limiter shows its ceiling line and GR bar, Reverb shows early-reflection bars and its fading tail, Delay shows its echo timeline, Saturation shows its transfer curve (with a live input dot), and VST3 cards show a scaled capture of their editor. Drag any card's six-dot grip to reorder the chain (a cyan bar marks the drop target).
  3. Docked editor bay (plus the **Side chain** bar above it when a VST3 insert is focused). Clicking a card opens it in this bay—the only place an insert can be edited. For VST3 plugins that support host content scaling, the bay scales the UI proportionally to fit without cropping; plugins without scaling support stay at their native size, center in the bay, and are clipped to it rather than spilling over the neighbouring columns. A plugin that resizes its own UI after docking is re-fitted from its new size, so it always stays inside the bay.
  4. Output routing toggles for every output and bus (each chip toggles the selected channel's send) plus the **TOUCH SLIDE** bar, which automatically tracks the last-touched rotary dial for smooth vertical dragging, mouse-wheel nudging, or double-click reset.
- **Mixer** — All Input channels, Aux Buses, and Output strips side by side with add/remove buttons (`+ Ch`, `+ Out`, `+ Bus`), faders, meters, and mute/solo. Drag a strip's six-dot grip to reorder strips in its row. Double-click a strip to jump to its **Racks** page. Channel sends are not shown on the strips: toggle them in the **Racks** Output / Bus column or wire them in **Patches**.
- **Patches** — Visual signal-flow canvas with Inputs on the left, Aux Buses in the middle, and Outputs on the right:
  - Dashed curved cables represent active sends (gain above `-60 dB`).
  - Click a node to isolate and highlight only its connections; click an input node to expand its card and reveal individual **tap points** (`Input`, each effect/VST3 row in its chain, and `Output`).
  - Drag from any socket onto a bus or output to create a connection at that tap point.
  - Drag bus pills vertically to arrange the canvas; right-click any cable to delete that send.
- **I/O** — Same strips as the Mixer, split across **Inputs**, **Outputs**, and **Buses** tabs so large rigs can be patched cleanly one side at a time. On the **Outputs** tab, **From** chooses which physical device channel starts a stereo output pair (e.g., `3/4` or `4/5` instead of `1/2`).
- **Saves** — Manage named saves, load the autosave/last-session row, rename (**F2**), delete (**Delete**/**Backspace**), load (**Return**), set the startup default (**DEF**), and inspect or manage mix snapshots inside the active save.
- **Record** — Arm tracks, start/stop a take, watch live per-track levels, elapsed time, bytes and dropped frames, and browse past takes (see *Record tab and recordings list* below).
- **Settings** — Audio status summary, staged buffer sizes, **Round-Trip Latency** budget & measurement, **Latency Tuning**, stream hardening toggles, **Force ASIO**, **Find low-latency setting**, meter modes, **Clear Fault Quarantine**, and device reload/watchdog controls.

---

## 1.3 Channels, Buses, Outputs & Routing

- **Capacity limits:** Up to **64 input channels**, **32 outputs**, **16 aux buses**, **1,024 channel-to-output routes**, **1,024 bus sends**, and **512 bus-to-output routes**.
- **Channel strips:** Input trim (`-12` to `+12 dB`), gain fader (`-60` to `+12 dB`), pan, mute, solo, peak + RMS/LUFS metering, and **MONO** / **ST** layout (mono inputs are upmixed to stereo for processing).
- **Solo safety and strip removal:** While any channel is soloed the toolbar shows **Clear solo**, which releases every solo at once. Removing a channel, bus or output strip asks first, because it takes its effects and routing with it.
- **Finding a plugin:** The add-plugin menu has **Search plugins...**: type part of a plugin, vendor or format name in any order, move with the arrow keys and press Enter to add.
- **Solo modes and Monitor output:** by default solo is solo-in-place (every non-soloed channel is silenced on all outputs). In the main menu, **Solo mode** switches to **Listen (PFL)** or **Listen (AFL)** and **Monitor output** picks one output as the monitor. In Listen mode nothing else is muted: while anything is soloed the monitor output carries the sum of soloed channels (pre-fader for PFL, post-fader for AFL; the output's own fader and mute still apply), and with nothing soloed it plays its normal mix. Listen solo buttons turn violet. Without a monitor output, Listen falls back to solo-in-place. Scenes store this as optional `soloMode` (`"listen"`), `listenAfterFader`, and per-output `monitor`; old scenes load as solo-in-place. At most one output may be the monitor.
- **Physical input mapping & splitting:** Click a channel strip's input chip to change its physical input channel(s) or switch between `MONO` and `ST`. Use the split button on a strip to split multi-channel physical inputs into individual mono channel strips.
- **Renaming & color-coding:** Right-click a strip header to rename it and choose its accent hue.
- **Many-to-many routing:** Every channel can feed any output or aux bus with an independent per-send level, toggled from the **Racks** send chips or wired visually in **Patches**. Because an empty scene is invalid, the last remaining channel strip cannot be removed.

---

## 1.4 VST3 Plugins, Isolation & The Plugin Library

### Plugin Trust & Process Isolation
- **Child-process DSP (default):** Each VST3 insert renders audio in a restricted child process (`--plugin-host`), with side-chain keys carried over IPC in the same audio block. If a plugin's audio callback crashes or stalls, that slot falls back to dry audio and reports the error while the rest of your session keeps playing. When a child fails to start, no in-process fallback is attempted; the slot stays dry and reports the error.
- **Isolated per-slot UI host:** Selecting a channel pre-warms the UI hosts for every VST3 plugin in its chain (one host process at a time, at most 8 warm hosts per channel). Clicking a card docks its editor in the **Racks** editor bay. The editor window is created hidden, and the bay keeps `Loading plugin editor...` until the host answers `show`; only then is the editor embedded and revealed, so no stray placeholder window appears first. If an editor crashes or hangs at startup (5 s timeout) or stops answering a command (2 s), the UI host is terminated and the bay displays the error without interrupting audio.
- **Isolated editor audio visualization:** The UI host receives a copy of the insert's input signal and runs a local editor instance so built-in scopes, meters, and gain-reduction displays animate in response to live audio. With *Keep hidden plugin editors running* off (default), only the docked editor's feed is published, so hidden editors hold their last frame. With it on, pre-warmed editors keep receiving audio and their meters and clocks keep running while hidden; that costs each plugin's processing memory (roughly 90 MB per plugin in a 5-plugin test scene) and about 2% of one core for three hidden plugins. Note that editor visuals are indicative rather than sample-accurate monitoring (mono input is duplicated to both channels; MIDI and side-chain keys are not sent to the visual-only UI instance; visual frames drop under load rather than delaying audio).
- **In-process fallback (`--in-process-dsp`):** Launch with `--in-process-dsp` to run VST3 DSP and editors directly inside the main process for comparison/debugging. In this mode a plugin fault can terminate the entire app.
- **Live latency realignment:** If a VST3 plugin changes its reported latency mid-session (e.g., enabling look-ahead, oversampling, or linear-phase mode), PluginRack detects the change on its ~250 ms poll and realigns the path automatically without reloading the plugin.

### The Plugin Library & Slot Menu
Click an empty insert slot in **Racks** or **Mixer** to open the **ADD PLUGIN** menu:
- **Built-In effects** submenu at the top.
- Installed VST3 plugins grouped as **VST3 ▸ vendor ▸ plugin**, cached in:
  ```text
  %APPDATA%\PluginRack\plugins\plugin-library.xml
  ```
- **Add plugin folder...** — add a custom directory to scan.
- **Rescan plugin folders** — re-walk folders (only bundles with changed timestamps are re-scanned, each in a short-lived `--scan-plugin` child process).
- **Browse...** — pick a `.vst3` bundle manually by path.

Multi-class `.vst3` bundles record the exact `pluginUniqueId` chosen so saving and reloading restores the specific plugin class rather than only the bundle's first class.

Left-click a filled card to focus its editor in **Racks**; right-click for bypass/remove/reload options. Rack cards display the latency (in samples/ms) reported by each plugin.

---

## 1.5 Built-In Effects

All built-in effects can be added and reordered alongside VST3 plugins on channels, buses, and outputs (via **Built-In effects** in the add menu, or strip buttons):

| Effect | Highlights |
| --- | --- |
| **EQ** | 6-band parametric EQ with 12, 24, or 48 dB/oct high/low-pass slopes, live spectrum analyzer, and post-EQ delay. |
| **Comp/Gate (Dynamics)** | Compressor and Noise Gate combined in one editor panel with independent **Enable** switches (and individual `C` / `G` toggles on the Dynamics rack card). Gate starts bypassed by default and includes **Threshold**, **Range**, **Attack**, **Release**, **Hold**, **Hyst** (hysteresis), and **SC Hz** (detector high-pass). Compressor includes **Input**, **Output** makeup, **Threshold**, **Ratio**, **Knee**, **Attack**, **Release**, **RMS** detector toggle, and **Mix**. |
| **Multiband Comp** | Multi-band dynamic processor with interactive frequency/spectrum graph, per-band **Freq**, **Q**, **Threshold**, **Range**, **Attack**, **Release**, **Hold**, **Solo**/**Mute**, **+ Band** / **- Band**, **Auto Makeup**, **Lookahead**, **Input**/**Output**, and **Dry/Wet**. |
| **De-esser** | Targeted sibilance processor with **Split** / **Wide** mode toggle, **Freq**, **Q**, **Threshold**, **Range**, **Attack**, **Release**, presets, and live spectrum/gain-reduction trace. |
| **Limiter** | True/inter-sample peak limiter with **Input Gain**, **Ceiling**, **Lookahead**, **Release**, presets, and live input/reduction/output history graph. |
| **Feedback Suppressor** | Automatic narrow-notch feedback hunter with **Cuts** (strength), **Attenuation**, **GR Mult**, **Input Sens**, **Detector HPF**/**LPF**, **Attack**, **Hold**, **Release**, **Confirm**, live IN/OUT meters, and RTA trace with **Z/A/C** weighting. |
| **Spectral Denoiser** | FFT-based noise reduction supporting **512**, **1024**, **2048**, or **4096**-sample FFT sizes. |
| **Delay** | Stereo delay with **Time** (1-2000 ms), **Feedback** (capped at 95%), feedback **Low Cut** / **High Cut** filters, **Ping-Pong** mode, and **Mix**. Adds no latency. |
| **Reverb** | Small algorithmic stereo reverb (Freeverb-style) with **Size**, **Damping**, **Pre-delay** (0-200 ms), **Width**, and **Mix**. Adds no latency. |
| **Saturation** | Drive stage with **Soft Clip**, **Tube** and **Tape** curves, **Drive**, **Tone** tilt, **Mix**, **Output**, and **Oversampling** (Off / 2x / 4x) to limit aliasing. Oversampling adds 32 samples of latency at 2x and 48 at 4x (reported to latency compensation; the dry side of the mix is delayed to match). |

**Presets.** Every built-in editor has a preset button in its header (the Dynamics panel has a second one for its gate row). The menu lists the **factory presets** (always starting with **Default**, the effect's own default settings) and your own **My presets**; **Save current as preset...** stores the current settings under a name and **Delete preset** removes one. The button shows the preset the settings equal exactly, and **Custom** once any control differs. Choosing a preset moves the controls exactly as turning them by hand would (so Undo and scene diffs behave the same); it never changes the effect's enable/bypass state, and the Spectral Denoiser's learned profile, mode and FFT size, the De-esser's Split/Wide mode, and the Generator's Mute are left alone. Presets are not stored in scenes, only the parameters they set. User presets are one JSON file per effect type and name under `%APPDATA%\PluginRack\presets\<effect>\` (`eq`, `compressor`, `gate`, `multiband`, `deesser`, `limiter`, `feedback`, `denoiser`, `generator`, `delay`, `reverb`, `saturation`); files that are not valid for that effect (out-of-range values, wrong kind) are ignored, unknown keys are tolerated. Code: `core/include/pluginrack/EffectPresets.h`, `UserPresets.h`, `app/src/PresetSelector.*`; tests in `tests/test_effect_presets.cpp`.

---

## 1.6 Side-Chaining & Aux Buses

When a VST3 insert's editor is focused in **Racks**, the **Side chain** bar appears above the editor bay:
- **Source type:** `None`, `Channel`, `Output`, or `Bus`.
- **Source strip:** Picks the specific channel, output, or aux bus feeding the key input.
- **Tap point:** **Pre-insert** (captured at the start of the audio block before the source strip's chain) or **Post-fader** (reads the source's processed output from the previous block, adding one block of key delay so timing never depends on strip order).
- **Trim & Key readout:** Adjusts key gain from `-60` to `+12 dB`, with a live **Key** peak level readout so quiet or mis-tapped keys are easy to spot.
- **+ Bus & Sources:** Creates a dedicated aux bus directly from the side-chain bar; **Sources** chooses which channels feed that aux bus. Aux buses also appear in **Mixer**, **I/O**, and **Patches**, and are saved with the scene.

---

## 1.7 Audio Devices, Loopback, Virtual Cables & Clocking

- **Device menus:** Every strip lists **System Default**, **None - silent**, available **WASAPI** and **ASIO** devices, and strip backend tags (`ASIO`, `WASAPI`, `WASAPI LL`, `WASAPI excl`).
- **Clock ownership:** The first live output strip (left to right) with a real device owns the engine clock; its sample rate and render block drive the entire engine, and its strip displays a blue status dot (red on error). Reordering output strips only moves the clock after clicking **Reload All Audio Devices**. Individual non-clock devices can use different driver buffer sizes, bridged by bounded FIFOs.
- **Shared inputs:** Multiple channel strips can capture from the same input endpoint.
- **System loopback (WASAPI):** Captures whatever Windows' default playback endpoint is playing (shared mode, matching engine rate) without a physical cable. Capture-only (never owns the clock), limited to one active loopback device at a time, and only hears audio sent to the Windows default playback device (playback routed directly to another endpoint such as a virtual cable will read silence on loopback).
- **Virtual audio cables:** PluginRack does not install its own kernel audio driver (`VirtualInput`/`VirtualOutput` scene kinds remain reserved and rejected by the validator until a signed driver ships). To feed Discord, OBS, or another app, pick a third-party virtual cable (such as **VB-CABLE**) as an output strip and capture from its paired input in the other application.
- **Clock failover & auto-reclaim:** If the clock output is unplugged, disabled, or stops delivering callbacks, the engine promotes the next live output at the same sample rate—or switches to an internal clock at the last live rate so remaining outputs keep playing. When the original clock endpoint returns (provided it was selected explicitly by device name rather than **System Default**), PluginRack automatically reopens it at the session's sample rate and reclaims the clock role once live.
- **Windows endpoint format restore:** Opening a shared-mode WASAPI endpoint at the engine's sample rate may temporarily update that endpoint's Windows default format. PluginRack journals the original format and restores it on clean exit (or at next launch if the previous run crashed).

---

## 1.8 Settings, Latency Tuning, ASIO & Round-Trip Measurement

Buffer sizes and tuning switches in **Settings** are **staged**—nothing restarts until you click **Apply** (or **Revert** to discard). Settings travel with saved scenes (scenes saved before schema v5 keep tuning switches off unless opted in).

### Buffer Size & Latency Budget
- **Input / Output buffer:** `Auto (driver default)` or an explicit sample count. Under `Auto`, PluginRack requests the smallest buffer advertised by each output endpoint (remembered per device) and matches the clock's block on inputs. Shared-mode WASAPI typically runs ~10–20 ms per direction (`480` or `960` frames at 48 kHz); lower buffers require **Exclusive WASAPI** or **ASIO**.
- **Find low-latency setting:** Steps the buffer down one size at a time (~45 s listening window per step) and reverts to your starting size on the first detected glitch or refused size.
- **Latency budget:** Breaks down predicted latency stage by stage (*input device*, *capture read delay*, *plugin chain*, *clock FIFO*, *output device*, *output buffer*), compares predicted vs measured round-trip, shows any **unexplained** external buffering, and displays **Render p99** (how much of a render block the CPU actually spends).

### Latency Tuning & Hardening Toggles *(BETA / Opt-In)*
- **Low-latency input (1-block read delay):** Starts capture at 1 block of read delay (~10 ms) instead of 2, adapting upward on starvation and gradually reclaiming margin during calm runs. (On by default since schema v5 for new sessions.)
- **Low-latency outputs (2-block FIFO):** Non-clock monitor outputs hold 2 device buffers instead of 4 (~20 ms saved) with bounded drift correction. (On by default since schema v5 for new sessions.)
- **Prefer exclusive mode:** Attempts exclusive WASAPI for the standalone clock output (other streams stay in shared mode). Windows only; hidden on Linux, where the control would have no effect.
- **Minimal clock FIFO:** Currently has no effect (stored in scenes, no longer read when opening streams); hidden on Linux.
- **Same-device input (one-block start):** When input and clock output share the same endpoint, opens both directions in a single driver callback with no capture ring or clock FIFO and forces the one-block read delay on JACK, ALSA and ASIO (falls back to a separate capture if refused).
- **Cap WASAPI channel probe:** Caps JUCE's channel-count probing (`2–64`, default `8`) to dramatically cut slow USB driver startup times without limiting endpoints whose Windows default is already wider.
- **Deadline-aware sliced rendering:** Splits clock callbacks into quarter-block slices with a deadline so a stalling plugin drops at most one slice instead of the whole block.
- **Scrub non-finite samples at inserts:** Replaces `NaN`/`Inf` samples with silence after inserts and at the mix bus.
- **Reload streams that stay yellow/red:** Automatically reopens streams that remain unhealthy in telemetry (configurable **Health sensitivity**: *Relaxed*, *Default*, *Aggressive*).

### ASIO & Force ASIO
- Every ASIO driver appears in device menus alongside Windows Audio endpoints.
- **Force ASIO** matches the current clock output's Windows endpoint name to its ASIO driver (e.g., `Speakers (Focusrite USB Audio)` → `Focusrite USB ASIO`), switches the clock to ASIO, arms duplex input, and automatically feeds matching input strips from the ASIO callback. If refused, previous inputs are restored unchanged.

### Round-Trip Measurement, Meters & Device Reloading
- **Measure Round-Trip:** Injects a single-sample impulse on the clock output and measures elapsed samples returning through the input selected in **Listen on** (*Any open input* accepts the first return). Requires a physical cable from that output to that input; cleared whenever devices or buffers change.
- **Latency compensation:** Aligns mid-chain tap paths at outputs by delaying shorter paths to match the longest path (capped at `kMaxTapDelaySamples`; Settings tooltip warns if a path exceeds the cap).
- **Meters & App preferences:** Switch second meter readout between **RMS** and momentary **LUFS** (K-weighted, 400 ms), set **Peak hold** duration, choose **Rack thumbnails** refresh rate (`5–30 fps`), toggle **Minimize to system tray when closed**, toggle **Keep hidden plugin editors running** (off by default: hidden pre-warmed editors keep processing audio so their meters and clocks stay live, at the cost of each plugin's processing memory), or click **Clear Fault Quarantine**.
- **Metering extras (session-only, never saved in scenes):** Every strip meter has a **true-peak** readout (4x oversampled, BS.1770 Annex 2; sample peak at 96 kHz and above): click the peak readout to flip *Peak* / *TP*. A **latched red clip marker** caps the bars when a block reaches 0 dBFS true peak or a sample exceeds 1.0; it clears about four seconds after it lights, or at once when you click the meter (or right-click, *Clear clip indicator*). Stereo strips show a **phase-correlation gauge** (+1 mono, 0 uncorrelated, -1 out of phase, ~300 ms window). Output and bus meters add **INT** (integrated loudness, -70 LUFS absolute gate, -10 LU relative) and **LRA** (EBU Tech 3342: short-term 3 s, -20 LU gate, 10th-95th percentile): with the LUFS readout selected, click the loudness row to step *LUFS / INT / LRA*, right-click for *Reset integrated loudness and LRA*. Output and bus strips also have a **Spec** button that opens a floating spectrum analyzer fed by a lock-free tap that only runs while the window is open. Loudness follows BS.1770: the K-weighted power of both sides is summed, so an in-phase stereo 1 kHz sine at -23 dBFS reads -23 LUFS (EBU Tech 3341, signal 1). Code: `TruePeak.h`, `ClipLatch.h`, `PhaseCorrelation.h`, `StripMetering.h`, `LoudnessStats.h`, `SpectrumTap.h`; tests in `tests/test_metering_extras.cpp`.
- **Reload All Audio Devices & Watchdog:** Manually reopen all streams (up to 3 retries; old stream stays alive if open fails). Check devices in the **AUDIO DEVICES** list and enable **Auto-reload checked devices on error** to automatically attempt recovery (3 rounds, 5 s apart) on device errors.

---

## 1.9 Saves, Mix Snapshots & Crash Recovery

- **Storage location:** Named saves and autosaves are JSON documents stored under:
  ```text
  %APPDATA%\PluginRack\scenes
  ```
- **Named saves & Snapshots:** Each named save stores the rig's devices/inputs once plus up to **32 mix scenes (snapshots)** (`Default` plus user snapshots).
  - **Snapshot** captures the current mix (levels, pan, mute/solo, layouts, routing, buses, EQ, built-in FX, and VST3 plugin states) without touching devices, sample rate, or buffer size.
  - Selecting a snapshot in the toolbar dropdown or **Saves** recalls only the mix. Value-only recalls skip rebuilding plugins so audio tails stay intact; structural recalls reuse matching strips and crossfade outputs over 3 ms in a staged pass (with a **Cancel** button in the toolbar).
  - `Default` can be replaced but not renamed, moved, or deleted; other snapshots support Rename, Dup, Up, Down, and **DEF** (startup scene).
- **Validation & schema compatibility:** Current builds write **schema 20** (documents **schema 18**) and migrate scene versions **1–20** on load while rejecting files from newer builds or invalid edits before they reach the mixer. Each insert records `stale`, `unavailable`, and `captured-at` metadata for safe state capture.
- **Autosave & crash recovery:** Edits debounce to an autosave (`last.json`) and are written on clean quit (`scenes/clean-exit.txt` is stamped last). If PluginRack previously terminated abnormally, the next launch prompts once to restore the interrupted session.

---

## 1.10 Command-Line Utilities & Data Locations

### User Data Folders
| Path | Contents |
| --- | --- |
| `%APPDATA%\PluginRack\scenes` | Named save files, `last.json` autosave, `clean-exit.txt` |
| `%APPDATA%\PluginRack\plugins\plugin-library.xml` | Cached VST3 scan catalog and extra plugin folders |
| `%APPDATA%\PluginRack\plugins\blocked-plugin-loads.txt` | Plugins quarantined after crashing during scan/load |
| `%APPDATA%\PluginRack\logs` | `PluginRack.log` timestamped session log and `crash-<time>.txt` reports |

### Command-Line Flags
- `--list-devices` — Print enumerated input and output devices and exit.
- `--list-plugins` — Scan/read the plugin catalog grouped by vendor and exit.
- `--clear-blocked-plugins` — Clear all entries from `blocked-plugin-loads.txt` and exit.
- `--in-process-dsp` — Run VST3 DSP and editors in-process instead of isolated child processes.
- `--staged-recall` — Opt into per-strip staged structural snapshot recall.
- `--screenshot <out.png> [width height] [rack|mixer|patches|io|saves|settings] [multiband|deesser|limiter|spectral|feedback]` — Capture a headless UI screenshot and exit.
- `--recall-probe "<saveName>" <sceneIndex>` — Headlessly measure a scene recall and exit.
- **Diagnostic/fault-injection switches** (`--test-plugin "<path>"`, `--test-add`, `--test-load-save`, `--test-crash-report`, `--test-child-*`, `--test-ui-host-*`) — Require `PLUGINRACK_ENABLE_DIAGNOSTICS=1` in the environment; otherwise the app prints an error and exits with code `2`.

---

# Part 2 — Troubleshooting & Diagnostics

| Symptom | Cause & Resolution |
| --- | --- |
| **Toolbar says `Starting audio...` for a long time** | Opening a WASAPI device probes channel counts (up to 64 down to 2) and sample rates; slow USB drivers can take ~12–16 s. Independent streams open concurrently, and every probe times out at **20 s** (`Timed out`) so the rest of the rig opens. Enable **Cap WASAPI channel probe** (default `8 ch`) in **Settings** and click **Apply** to speed up slow USB probes. |
| **A device is silent or disappeared** | Check **Settings** → **AUDIO DEVICES**, check the affected device(s), and click **Reload All Audio Devices**. Enable **Auto-reload checked devices on error** to recover automatically (3 rounds, 5 s apart). |
| **New buffer size is rejected** | The device keeps its previous working stream and an alert displays the driver's error. Shared WASAPI (Windows) does not support very small buffers; use **Force ASIO** or **Prefer exclusive mode**. |
| **Exclusive mode fails or glitches** | Turn **Prefer exclusive mode** off and click **Apply** (Windows; hidden on Linux). Shared WASAPI is the stable default. |
| **Round-trip measurement says "No return"** | Connect a physical cable from the clock output to the input selected in **Listen on**. |
| **Multiple `PluginRack.exe` processes appear** | Normal: VST3 scans run in short-lived `--scan-plugin` processes, each active VST3 insert runs in a `--plugin-host` DSP child process, and each open VST3 editor runs in a `--plugin-ui-host` child process. |
| **Opening an editor pauses the UI briefly** | Opening a VST3 UI host has a **5 s** startup timeout on the message thread. If a plugin wedges while opening its editor, the UI host is killed and the editor bay reports the error while audio keeps playing. |
| **A plugin is refused after a crash** | Plugins that fault during scanning or loading are quarantined in `%APPDATA%\PluginRack\plugins\blocked-plugin-loads.txt`. Click **Clear Fault Quarantine** in **Settings**, delete the line in that file, or run `PluginRack.exe --clear-blocked-plugins`. |
| **Suspect a specific `.vst3` plugin crashes** | Run with `PLUGINRACK_ENABLE_DIAGNOSTICS=1`: `PluginRack.exe --test-plugin "<path to .vst3>"` to test loading that single plugin and log the result. |
| **App crashed (`crash-<time>.txt`)** | Check `%APPDATA%\PluginRack\logs\PluginRack.log` and `crash-<time>.txt` (which includes fault address, rendering insert label, loading plugin path, and stack backtrace). With `PluginRack.pdb` beside `PluginRack.exe`, run `llvm-symbolizer --obj=PluginRack.exe 0x<address>` to resolve source file and line numbers. |
| **Quitting exits without running plugin DLL destructors** | Intentional: after saving `last.json` and writing `clean-exit.txt`, `shutdown()` terminates immediately so third-party VST3 DLL teardown bugs cannot hang or crash on exit. |

---

# Part 3 — Developer & Build Guide

## 3.1 Requirements & Supported Versions

| Requirement | Notes |
| --- | --- |
| **Windows 10/11 x64** | The supported desktop target. |
| **Linux x64 (experimental)** | The app builds with GCC or Clang and runs through JACK (including PipeWire's JACK layer) or ALSA, preferring JACK; plugin DSP and editors run in crash-isolated child processes like on Windows (`--in-process-dsp` turns that off). Build dependencies: `libasound2-dev libfreetype-dev libfontconfig1-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxext-dev libxi-dev libgl-dev` and optionally `libjack-jackd2-dev` for JACK; configure with `-DPLUGINRACK_PATCH_JUCE_WASAPI_PROBE=OFF`. Editors embed through X11, so Wayland desktops use XWayland. System loopback capture, ASIO and exclusive-mode WASAPI are Windows-only. The latency tuning controls that apply on Linux are low-latency input, low-latency outputs and same-device input; **Prefer exclusive mode** and the unused **Minimal clock FIFO** are hidden there, and saved scenes keep their values. |
| **CMake ≥ 3.28** | `CMakePresets.json` uses the `Ninja` generator. |
| **Ninja** | Ensure `ninja` is on `PATH` (or select another CMake generator). |
| **MSVC (C++20)** | Visual Studio 2022+ or Build Tools; run from Developer PowerShell / after `vcvars64.bat`. |
| **JUCE source tree** | Tested against **JUCE 9.0.4** (commit `454fe891acc8204f99f4ef1e3a28c84b1a4da145`). |
| **VST3 SDK** | Used strictly for hosting (no VST3 binaries bundled). Tested against **VST3 SDK 3.8.1** (commit `3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96`). |
| **Fetched dependencies** | Pinned in CMake: `nlohmann/json` (`9cca280a4d0ccf0c08f47a99aa71d1b0e52f8d03`, tag `v3.11.3`) and `Catch2` (`9827c148c397289df17d3967692619a198032a24`, tag `v3.7.1`). |
| **ASIO (optional)** | Enabled automatically when `JUCE_DIR/modules/juce_audio_devices/native/asio/iasiodrv.h` is present. |

---

## 3.2 Building PluginRack

`JUCE_DIR` and `VST3_SDK_DIR` are read from environment variables or passed via CMake `-D` arguments. If either SDK path is missing, CMake warns and builds only `core`, `tools`, and `tests`.

```powershell
# Release build from a Visual Studio Developer PowerShell / after vcvars64.bat
cmake -B build/dev -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DJUCE_DIR="C:/path/to/JUCE" `
  -DVST3_SDK_DIR="C:/path/to/vst3sdk"

cmake --build build/dev --target pluginrack_app
```

Or use the checked-in preset (`Debug` build):

```powershell
cmake --preset dev
cmake --build --preset dev --target pluginrack_app
```

Output binary path:
```text
build/dev/app/pluginrack_app_artefacts/Release/PluginRack.exe   # or Debug/
```

To build and copy `PluginRack.exe` (and `PluginRack.pdb`) directly to the repository root (stopping any running instance if needed):

```powershell
powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1
```

By default this builds only the app. Add `-Tests` to also build the core tests, the app tests and the fault-test plugin, and `-Jobs <n>` to set the number of compile jobs (the default is picked from the free CPU threads and memory).

---

## 3.3 Headless Rendering (`pluginrack-render`)

Built alongside `core` (no JUCE or VST3 SDK required) from `tools/render_cli`, `pluginrack-render` exercises the same core mixer offline to render scenes to WAV files:

```powershell
pluginrack-render <scene.json> <outDir> [--scene <name|index>] [--tone <hz>] [--seconds <n>] [--require-signal] [--ignore-inserts]
```

- `scene.json` - single scene or multi-scene document.
- `outDir` - created if missing; writes one WAV file per output.
- `--scene <name|index>` - selects a scene in a document by name or zero-based index (defaults to the document's default scene).
- `--tone <hz>` - sine input tone frequency in Hz (default `440`).
- `--seconds <n>` - duration to render (default `2`).
- `--require-signal` - exits non-zero without writing WAVs if any output is silent, non-finite, or clips (`peak > 1.0`).
- `--ignore-inserts` - renders with every insert slot bypassed. The tool has no plugin host, so a scene with active inserts fails with an explicit error instead of silently bouncing dry; this switch makes the bypass a deliberate choice. Chain rows and routing taps stay intact, so a send that taps an insert row renders the dry signal.

Headless renders never load plugins. Use the app for a mix that depends on insert processing.

CI runs three 10 s soak tests via `--require-signal`: `pluginrack_render_soak_unity-440`, `pluginrack_render_soak_soak-bus`, and `pluginrack_render_soak_soak-chain`.

---

## 3.4 Running Tests

### Core & Source-Invariant Tests
```powershell
# With existing build/dev:
ctest --test-dir build/dev --output-on-failure
# or directly:
cmake --build build/dev --target pluginrack_tests
build/dev/tests/pluginrack_tests.exe

# Core-only build (no JUCE / VST3 SDK needed):
cmake -B build/core -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLUGINRACK_BUILD_APP=OFF
cmake --build build/core --parallel
build/core/tests/pluginrack_tests.exe
```

### App-Level Isolation & Host Tests
Disabled by default because they configure an additional VST3 target and JUCE test app:

```powershell
cmake -B build/dev -DPLUGINRACK_BUILD_APP_TESTS=ON ...
cmake --build build/dev --target pluginrack_app_tests pluginrack_containment_tests
ctest --test-dir build/dev -R "pluginrack_app_tests|pluginrack_child|pluginrack_ui_host" --output-on-failure
```

Covers:
- `pluginrack_app_tests` (metering and headless staged scene-restore commit)
- `pluginrack_child_fault_crash` & `pluginrack_child_fault_hang` (DSP child fault containment)
- `pluginrack_child_parameters` & `pluginrack_child_sidechain` (child parameter metadata & IPC side-chain routing)
- `pluginrack_ui_host_embed`, `pluginrack_ui_host_param`, `pluginrack_ui_host_audio`, and `pluginrack_ui_host_fault_editor_*` (isolated UI host embedding, parameter round-trip, audio feed, crash/hang survival)

CI also runs the core suite under AddressSanitizer and UBSan with Clang on Linux (`core-sanitizers` job).

---

## 3.5 Project Layout

```text
app/     JUCE GUI application (AudioEngine, DeviceStream, VST3 host/IPC, UI views)
  src/
    AudioEngine.cpp           Constructor, render(), prepareToPlayImpl, output publication, analyzer taps, strip edits
    AudioEngineScene.cpp      makeScene(), applySceneValues(), staged restore & commit
    AudioEngineDevices.cpp    Device open/reload, clock failover/reclaim, health, device settings
    AudioEngineLatency.cpp    Latency profile & report, plugin latency polling, alignment & plan rebuilds
    AudioEngineRecord.cpp     Live multitrack recording: arm switches, take start/stop, armed track list
    AudioEngineInternal.*     Shared helpers in namespace audioengine_detail
    MainComponent.*, RackView.*, MixerComponent.*, PatchesView.*, IoView.*, SavesView.*, SettingsView.*
    PluginHost.*, PluginProcessHost.*, RestrictedHost.*, PluginUiHost.*, PluginUiHostClient.*, PluginLibrary.*, PluginMenu.*
core/    Platform-independent C++20 audio/routing core (no JUCE dependency)
  include/pluginrack/         Scene, SceneDocument, SceneCodec, SceneValidator, SceneLimits, MixerEngine,
                              EqEngine, DynamicsEffect, MultibandEffect, DeEsserEffect, LimiterEffect,
                              FeedbackSuppressorEffect, SpectralDenoiserEffect, DelayEffect, ReverbEffect,
                              SaturationEffect, Meters, LoudnessMeter,
                              OfflineRenderer, WavWriter, StreamingWav, Recorder, ClockFailover, LatencyProfile, etc.
                              LoudnessStats, TruePeak, ClipLatch, PhaseCorrelation, StripMetering, SpectrumTap,
  src/
tests/   Catch2 tests for core DSP/scenes/routing (app-level tests live in app/tests/)
tools/   render_cli (pluginrack-render), build-and-copy.ps1, juce-patches/
docs/    Design specs, implementation plans, codebase reviews, and status handoff
```

---

## 3.6 WASAPI Probe Cap & JUCE Patches

CMake (`PLUGINRACK_PATCH_JUCE_WASAPI_PROBE=ON`, default) idempotently applies two patches to `JUCE_DIR` at configure time:
1. `tools/juce-patches/0001-wasapi-probe-cap.patch` — Adds opt-in `PLUGINRACK_WASAPI_MAX_PROBE_CHANNELS` support to cap `queryMaxNumChannels` when **Cap WASAPI channel probe** is enabled in Settings.
2. `tools/juce-patches/0002-vst3-manifest-custom-sdk.patch` — Resolves JUCE's VST3 manifest helper includes against the external `VST3_SDK_DIR` to avoid header redefinition failures.

To reverse the probe patch manually:
```powershell
git -C "$JUCE_DIR" apply -R tools/juce-patches/0001-wasapi-probe-cap.patch
```

---

## 3.7 Engineering Invariants & Notes

- **Audio thread safety:** Never allocate, lock for unbounded time, or block on `render()`. Meter and analyzer taps use lock-free structures; structural mutations acquire `AudioEngine::stateLock`.
- **UI non-blocking & `openingDevices_`:** Device opens run asynchronously (`openStripsDevicesAsync` / `applyDeviceSettings`) guarded by `openingDevices_`. Structural mutators must respect that guard.
- **Locked device-state snapshots:** Never read `inputDeviceName`, `outputDeviceName`, `inputError`, or `outputError` directly from views; worker threads reassign those `juce::String`s. Always use `getChannelDeviceState()`, `getOutputDeviceState()`, `getDeviceErrors()`, and `getAssignedInputDeviceNames()`.
- **Safe stream replacement:** Device streams are swapped only after a successful open; failed opens preserve the active configuration.
- **Lock-free `makeScene()` state capture:** Copy strip state under `stateLock`, then release the lock before calling `getStateAsBase64()` on plugins so slow plugins never starve `render()`.
- **Compiler warnings & symbols:** MSVC builds compile with `/W4 /WX` and emit `PluginRack.pdb` alongside `PluginRack.exe`.
- **Executed invariant tests:** real-time and lifecycle invariants are checked by tests that run engine code (`tests/test_device_open_gate.cpp`, `app/tests/test_staged_commit.cpp`, `app/tests/test_render_stages.cpp`). The old source-text pin suite (`test_underrun_paths.cpp`) was removed.
- **UI consistency:** Use `theme::ui` (`app/src/Theme.h`), `PageHeader`, and `ConsoleLookAndFeel` for new UI surfaces, size input menus dynamically from `DeviceState::availableInputs`, and keep **Reset to Defaults** complete for all strip/effect/chain/routing state.

---

## 3.8 Internal Design & Status Documents

- [PRODUCT.md](PRODUCT.md) — Product definition, target users, and principles.
- [docs/superpowers/specs/2026-10-28-pluginrack-design.md](docs/superpowers/specs/2026-10-28-pluginrack-design.md) — Approved architecture & design specification.
- [docs/superpowers/HANDOFF.md](docs/superpowers/HANDOFF.md) — Current implementation status and hardware verification notes.
- [docs/superpowers/plans/2026-11-30-repo-audit.md](docs/superpowers/plans/2026-11-30-repo-audit.md) — Repository audit tracker.

---

# Part 4 — License

PluginRack is free software: you can redistribute it and/or modify it under the terms of the **GNU Affero General Public License, version 3 (AGPL-3.0)**, as published by the Free Software Foundation. See [LICENSE](LICENSE) for full text and [NOTICE](NOTICE) for third-party component notices. There is no warranty.

If you distribute a binary, the AGPL requires offering the corresponding source (including any modifications) to its recipients; the public repository at the release tag serves as that source offer.

JUCE is used under its AGPL-3.0 option; this project does not hold a commercial JUCE license. VST is a trademark of Steinberg Media Technologies GmbH.

## Live recording

One WAV per armed strip, written together so files line up sample for sample. The recorder lives in `core/` (`Recorder.h`, `StreamingWav.h`): the audio thread copies blocks into pre-allocated lock-free block rings, a writer thread drains them into `<record folder>/<yyyymmdd_hhmmss>/<name>.wav` (written as `.wav.part`, renamed on stop). The track list is frozen at start; names are sanitized and de-duplicated. A full ring drops whole blocks, counts the frames, and the writer fills the hole with silence so alignment holds; the toolbar shows the drop count. Channels tap pre- or post-fader (session setting, default pre); outputs record post-fader. Buses cannot be recorded. Arming is session state, not saved in scenes. Folder, format (24-bit / 32-bit float) and tap point persist in the user settings file (`recordFolder`, `recordFloat32`, `recordPostFader`). A device reload ends the take (files are finalized); a clean quit finalizes too. Size: 24-bit mono at 48 kHz is about 518 MB per hour per track.

### Record tab and recordings list

The **Record** tab (toolbar, next to Saves) is the working surface for live recording. The top half has the Record button, the record folder, the format (24-bit / 32-bit float) and the pre/post-fader choice, one arm switch per channel and output, and a row per track of the running take with a live level, elapsed time, bytes written and dropped frames; after Stop it keeps showing the last take. These controls read and write the same engine state as the strips and Settings; nothing is duplicated. The lower half lists the takes in the record folder, newest first (date and time, length, track count, size on disk); expand a take to see its per-channel WAVs. **Rename** renames the take folder, **Open folder** reveals it, **Delete** asks first and moves the take to the Recycle Bin (never a permanent delete). **Refresh** rescans, and a finished take triggers a rescan on its own. The scan runs on a background thread, reads only WAV headers (`core/include/pluginrack/RecordingScanner.h`) and tolerates `.wav.part` files and unreadable files. **Play** loads the take's matching WAVs into channels in the current scene and starts them together (`RecordView::onPlayTake(const juce::File& takeFolder)` / `RecordView::onPlayTrack(const juce::File& wav)` are wired in the app); tracks with no matching channel in the scene show an error instead.
## Recorded-track playback

A channel's input can be a recorded WAV instead of a device. In the channel's input menu choose **Recording**, then **Choose file...** or a file from a recorded take (`<record folder>/<yyyymmdd_hhmmss>/<channel>.wav`). The track plays through the strip's trim, EQ, effects, fader and sends like live audio. The strip shows play/pause, stop, a loop toggle and a position bar. Recorded tracks can also be started from the Record tab; linked channels start on the same render block so a multitrack take stays sample-aligned.

- `core/` (`WavReader.h`, `FilePlayer.h`): reads 16/24-bit PCM and 32-bit float, mono or stereo (mono feeds both sides; on a mono strip a stereo file is folded to its mean). A reader thread decodes into a pre-allocated lock-free ring; the audio thread only pops. A file at another rate is resampled to the engine rate (cubic, from absolute frame positions, so it is deterministic and block-size independent; no anti-alias filter when down-sampling). An underrun plays silence, counts, and keeps the track on its play-time position (late data is skipped, never shifted).
- `PlaybackGroup` latches one command per render pass (`beginBlock()`), so every member applies play/pause/stop on the same block.
- Scene: `sourceKind: "Recording"` with optional `playbackFile` and `playbackLoop` on the channel (additive; the schema version is unchanged and older scenes load as before). The transport position is not saved. A missing or unreadable file loads as silence with a warning on the strip and never blocks the load.
- Offline: `renderSine` / `pluginrack-render` read the file synchronously through the same decoder (`OfflineFilePlayback`), so a bounce matches live playback of an uninterrupted file sample for sample.
- Engine API for other code: `AudioEngine::setChannelPlaybackFile(channelId, juce::File)`, `playAllLinked()`, `stopAllLinked()` (also `pauseAllLinked()`, `playChannelPlayback` and friends).
