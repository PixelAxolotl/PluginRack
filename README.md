# PluginRack

A Windows desktop audio mixer with **real VST3 plugin hosting** on every channel, bus, and output — paired with open-ended, many-to-many routing.

PluginRack gives streamers, podcasters, musicians, and creators a Voicemeeter-style routing matrix where you can run your audio live through the VST3 plugins you already own alongside built-in studio effects, without locking you into a fixed channel count or a fixed effects rack.

![PluginRack Mixer view showing input strips, VST3 racks, routing sends, and output strips](docs/images/mixer.png)

> **Platform:** Windows 10 / 11 (64-bit); a Linux x64 build is experimental (see [DOCS.md](DOCS.md)). Early development — saved setups and features are actively evolving.

> **Plugin Safety Note:** PluginRack runs VST3 scanning, audio processing, and plugin editor windows in separate isolated processes by default. If a plugin misbehaves or crashes, that slot safely drops to dry audio (or closes its editor bay) instead of taking down your entire live session. Even so, only install and load VST3 plugins from publishers you trust.

---

## What You Can Do

- **Mix as many inputs, buses, and outputs as you need** — Add hardware microphones, instruments, desktop audio (**System loopback**), or virtual cables, and route any input to any combination of outputs or aux buses with independent send levels.
- **Load your own VST3 plugins** — Click any empty insert slot to pick from your installed VST3 plugins (grouped by vendor), add custom VST3 folders, or browse directly to a `.vst3` file. Drag cards to reorder your chain at any time.
- **Shape sound with built-in effects** — Every channel, bus, and output can also use built-in **EQ** (6-band with delay), **Comp/Gate** (Compressor & Gate), **Multiband Comp**, **De-esser**, **Limiter**, **Feedback Suppressor**, **Spectral Denoiser**, **Delay**, **Reverb**, and **Saturation**.
- **Side-chain anything** — Duck music under your mic or key a compressor from any channel, output, or dedicated aux bus, tapped pre-insert or post-fader, with a live key-level readout.
- **Visual Patch Bay & Tap Points** — View and wire your signal flow in the **Patches** tab by dragging cables between inputs (including mid-chain tap points), buses, and outputs.
- **Save setups & switch snapshots live** — Store your full rig (devices, plugins, routing, and settings) as a named save, capture up to 32 mix **Snapshots** per save, and switch mixes on the fly without interrupting audio.
- **Low-latency WASAPI & ASIO** — Run standard Windows Audio (WASAPI) or low-latency ASIO interfaces with one-click **Force ASIO**, a guided **Find low-latency setting** helper, and built-in **Measure Round-Trip** latency testing.

---

## Quick Start

1. **Launch `PluginRack.exe`**
   - The window opens right away while your audio devices start up in the background (the top bar shows `Starting audio...` until ready).
   - Only one copy of PluginRack runs at a time; opening it again brings the existing window back to the front.
2. **Pick your audio devices**
   - Go to **Mixer** or **I/O** and click a strip's device label to choose your microphone/interface input or speaker/headphone output.
   - To capture what Windows is playing (game, browser, music), choose **System loopback (WASAPI)** on an input channel.
   - To capture just one app, choose **App audio: <name>.exe (WASAPI)** on an input channel (Windows 11). The app must be playing audio to appear. It works whichever output the app uses, but the app still plays there as well, so mute it in the Windows volume mixer to avoid hearing it twice.
   - On Linux with PipeWire, the same inputs appear as **App audio: <name> (PipeWire)**. The app must be playing; it keeps playing to its own output, so mute it there if you do not want to hear it twice. System loopback is Windows-only for now.
   - To send processed audio to OBS, Discord, or another app, select a third-party virtual audio cable (such as **VB-CABLE**) as an output strip, and choose that cable's matching recording device inside your other app.
3. **Add effects and VST3 plugins**
   - Open **Racks** (or double-click any strip in **Mixer** / **I/O**).
   - Click an empty slot in the insert chain to load a **Built-In effect** or any installed **VST3** plugin.
   - Click a loaded card to show its controls in the editor bay, right-click to bypass or remove it, and drag its six-dot handle to reorder the chain.
4. **Route inputs to outputs**
   - Open **Racks** and use the send chips in the **Output / Bus** column to toggle the selected channel into each output or bus, or switch to **Patches** to drag cables visually.
5. **Save your session**
   - Click **Save** in the top bar (or open **Saves**) to store your setup. Use **Snapshot** in the top bar to save alternate mix presets inside the same rig.

---

## Tour of the Workspace

The top toolbar switches between seven views:

| View | What it's for |
| --- | --- |
| **Racks** | Focus on one channel, bus, or output at a time: input/fader controls, reorderable insert chain with live thumbnails, the docked plugin editor, side-chain bar, and send chips for every output and bus. |
| **Mixer** | Classic console view showing all Input channels, Aux Buses, and Outputs side by side with faders, meters, mute/solo, and add/remove buttons. |
| **Patches** | Visual node-and-cable routing map. Drag from an input (or an expanded mid-chain tap point) to a bus or output to connect; right-click a cable to remove it; click a node to focus its connections. |
| **I/O** | Focused device-patching view split into **Inputs**, **Outputs**, and **Buses** tabs—handy for large setups and picking stereo output channel pairs (**From**). |
| **Saves** | Manage named saves, load previous sessions or autosaves, set your startup default (**DEF**), and manage mix **Snapshots** inside a save. |
| **Record** | Arm channels and outputs, record a multitrack take, monitor live track levels, and browse, rename, open, delete or play back previous takes. |
| **Settings** | Check clock & latency status, adjust buffer sizes, run **Measure Round-Trip** or **Find low-latency setting**, switch meters between **RMS** and **LUFS**, enable **Force ASIO**, keep hidden plugin editors running, and reload audio devices. |

The top bar also gives you one-click access to **Snapshot**, the **Scenes** dropdown (for instant snapshot switching), **Save**, and **Menu** (Save As, Load, Undo Last Load, Open Scenes Folder, Reset to Defaults).

---

## Everyday Tips & Shortcuts

- **Type exact knob values:** Right-click any rotary knob without its own visible box to type a precise value.
- **Reset any control:** Double-click a knob or fader to snap it back to its default.
- **Fine adjustments on touchscreens or laptops:** In **Racks**, the vertical **TOUCH SLIDE** bar tracks whichever knob you touched last so you can adjust it smoothly with a long drag or mouse wheel.
- **Rename & color-code strips:** Right-click a strip's name/device header to rename it and change its accent color.
- **Jump straight to a strip's rack:** Double-click any strip in **Mixer** or **I/O** to open it in **Racks**.
- **Split multi-channel inputs:** Click the split button on a channel strip to split physical inputs into separate mono channels.
- **Closing to the system tray:** By default, closing the window keeps PluginRack running in the Windows notification area (system tray) so your audio keeps playing. Right-click the tray icon and choose **Quit** (or turn off *Minimize to system tray when closed* in **Settings**) to save and exit completely.
- **Plugin editors open on the first try:** Selecting a channel pre-warms the editors of every VST3 plugin in its chain in the background, so clicking a card usually docks it immediately. If a plugin's editor needs longer than the wait, the bay shows its error instead of a stray window. Enable *Keep hidden plugin editors running* in **Settings** if you want meters and clocks of hidden editors to keep animating; it costs the memory each plugin reserves while processing.

---

## Common Troubleshooting

| Issue | What to try |
| --- | --- |
| **Top bar says `Starting audio...` for several seconds** | Some USB audio drivers respond slowly when Windows checks supported formats. Wait a few seconds (each device times out at 20 s max so it won't hang forever). To speed up slow USB devices, turn on **Cap WASAPI channel probe** in **Settings** and click **Apply**. |
| **A device has no sound or shows red** | Check that the strip isn't muted and has a send turned up to an active output. If a device was unplugged or restarted, open **Settings**, check the device in **AUDIO DEVICES**, and click **Reload All Audio Devices** (or enable **Auto-reload checked devices on error**). |
| **Audio crackles or feels delayed** | In **Settings**, try **Find low-latency setting**, choose a smaller buffer size and click **Apply**, or click **Force ASIO** if your audio interface provides an ASIO driver. |
| **A VST3 plugin won't load or is missing** | Click an empty slot → **Rescan plugin folders** (or **Add plugin folder...**). If a plugin previously crashed during scanning, PluginRack blocks it to protect your session—open **Settings** and click **Clear Fault Quarantine** (or see [DOCS.md](DOCS.md) to clear the blocked list). |
| **Closing the window didn't quit the app** | PluginRack minimizes to the Windows system tray by default so live audio isn't cut off by an accidental click. Use **Quit** from the tray icon menu, or uncheck **Minimize to system tray when closed** in **Settings**. |
| **Round-trip latency test says "No return"** | The **Measure Round-Trip** button sends a real click out of your clock output—you need a physical loopback cable connecting that output back into the input chosen in **Listen on**. |

---

## Detailed Documentation & Developer Guide

- **[DOCS.md](DOCS.md)** — Complete reference manual covering every view, built-in effect, side-chaining, ASIO/WASAPI latency tuning, scene/snapshot behavior, command-line tools, troubleshooting, and **building PluginRack from source**.
- **[PRODUCT.md](PRODUCT.md)** — Product goals, positioning, and core principles.

---

## License

PluginRack is free software licensed under the **GNU Affero General Public License, version 3 (AGPL-3.0)**. See [LICENSE](LICENSE) for full terms and [NOTICE](NOTICE) for third-party component notices. There is no warranty.

VST is a trademark of Steinberg Media Technologies GmbH.
