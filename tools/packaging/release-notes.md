# PluginRack @VERSION@

Released @DATE@ for Windows 10 and 11 (64-bit).

@PRERELEASE_NOTE@

## Downloads

- `PluginRack-@VERSION@-win64-setup.exe` - installer (recommended). Installs the
  Microsoft Visual C++ runtime when it is missing.
- `PluginRack-@VERSION@-win64-portable.zip` - portable build with the runtime
  beside the executable. Extract it and run `PluginRack.exe`.
- `PluginRack-@VERSION@-win64-symbols.zip` - matching debug symbols for crash
  reports. Not needed to run PluginRack.
- `SHA256SUMS.txt` - SHA-256 checksums for every download.
- `sbom.cyclonedx.json` - dependency bill of materials.

Verify a download on Windows with:

```powershell
Get-FileHash .\PluginRack-@VERSION@-win64-setup.exe -Algorithm SHA256
```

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
- `docs/release-validation.md` in the source lists the hardware and long-duration
  checks and whether each one has been run.

## Requirements

Windows 10 or 11, 64-bit. A microphone is needed only for recording. ASIO is
optional and depends on the interface driver.

## Source and license

PluginRack is free software under the GNU Affero General Public License v3.
Source: @SOURCE_URL@ - third-party notices are in `NOTICE`.
