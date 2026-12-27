# PluginRack @VERSION@

Released @DATE@ for Windows 10 and 11 (64-bit), with an experimental Linux x64
build.

@PRERELEASE_NOTE@

## Downloads

- `PluginRack-@VERSION@-win64-setup.exe` - installer (recommended). Installs the
  Microsoft Visual C++ runtime when it is missing.
- `PluginRack-@VERSION@-win64-portable.zip` - portable build with the runtime
  beside the executable. Extract it and run `PluginRack.exe`.
- `PluginRack-@VERSION@-win64-symbols.zip` - matching debug symbols for crash
  reports. Not needed to run PluginRack.
- `PluginRack-@VERSION@-linux-x64.tar.gz` - experimental Linux build. Extract it
  and run `./PluginRack`.
- `SHA256SUMS.txt` - SHA-256 checksums for every download.
- `sbom.cyclonedx.json` - dependency bill of materials.

Verify a download on Windows with:

```powershell
Get-FileHash .\PluginRack-@VERSION@-win64-setup.exe -Algorithm SHA256
```

## New since 2.3.0-beta

- Built-in reverb, delay, saturation and test-tone generator, with presets for
  the built-in effects.
- Multitrack recording with a patch bay, playback of takes, splitting of long
  takes and recovery of interrupted ones. Buses can no longer be recorded.
- Monitor output with PFL/AFL listening, a spectrum analyser and more detailed
  level and loudness meters.
- A second controller window and a racks-only view.
- Dark, light, system and custom themes.
- Capture of a single app's audio (Windows, and Linux through PipeWire).
- Safe mode, a first-run guide, diagnostics export and an update check.
- Many stability, device, save and audio fixes.

## Upgrading

Saves, snapshots and settings in `%APPDATA%\PluginRack` are kept, and so are
recordings in the record folder you chose in Settings. Back up both before a
major upgrade.

## Known limitations

- Changing the buffer size waits for the audio driver. If the driver hangs, the
  window stops responding until it answers.
- A save that cannot be read is copied beside the original as
  `<save>.json.unreadable.bak` in `%APPDATA%\PluginRack\scenes` before anything
  replaces it. The app mentions this only in its log and never deletes the copies.
- This beta has not been through the long-running tests (24 hours of mixing,
  8 hours of recording, 1,000 scene changes) or a full pass on audio hardware.
- `docs/release-validation.md` in the source lists the hardware and long-duration
  checks and whether each one has been run.

## Linux

Experimental, and not yet tried with real audio devices.

- Built on Ubuntu 24.04; older distributions will probably not run it.
- Needs ALSA, FreeType, Fontconfig, `libpipewire-0.3` and an X11 session or
  XWayland. JACK is used when present.
- System-wide loopback capture and per-device latency tuning are Windows-only.
- Saves and settings are in `~/.config/PluginRack`.

## Requirements

Windows 10 or 11, 64-bit. A microphone is needed only for recording. ASIO is
optional and depends on the interface driver.

## Source and license

PluginRack is free software under the GNU Affero General Public License v3.
Source: @SOURCE_URL@ - third-party notices are in `NOTICE`.
