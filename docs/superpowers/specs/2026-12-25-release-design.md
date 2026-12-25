# PluginRack Windows release

Users should be able to record a long show, recover from a crash and install a tested build on a clean Windows 10 or 11 x64 machine. Keep existing saves, device settings and original recordings intact. Keep JUCE, C++ and the current Windows audio stack.

## Approaches

The owner chose to cover all twelve release findings and the optional product improvements. A fixes-only release would minimize change, but leave new users without setup and recovery guidance. Deliver the fixes first and integrate the additional features separately so regressions can be isolated.

## First wave

- Distinguish a failed startup restore from a later crash. Set aside only the failing autosave, keep a recoverable copy and avoid retry loops. Undo restores the previous save identity, snapshots and live mix together, including unnamed sessions.
- Split WAVs on a common frame boundary before any track exceeds the RIFF size limit. Keep ordinary takes compatible. Present ordered parts clearly, preserve alignment through dropped frames and report actual write failures. Verify with a small test limit. Prefer splitting over RF64 for compatibility.
- Mark takes created by the app. Legacy or unrelated folders remain browsable; disable destructive operations for unverified or mixed folders. Recheck at confirmation time.
- Derive fallback render timing from elapsed time, bound catch-up and protect stream lifetime during buffer changes. Keep allocation, file operations and blocking waits off the audio thread.
- Build an x64 installer with a Microsoft runtime prerequisite and a portable archive. Include accurate redistribution notices, source link, version, release notes and checksums. Archive matching symbols separately. Provide opt-in signing with protected credentials and guard publication. Leave existing releases untouched.
- Test historical save compatibility from 1.2 through 2.3 using representative fixtures and retain backups before conversion. Automate repeatable stress tests and record hardware and duration checks separately. Cover unplug/reconnect, sleep, rate changes, ASIO, WASAPI, Bluetooth, virtual cables and multiple devices. Target 24 h mixing, 8 h recording, 1,000 recalls, 100 plugin failures, 100 reconnects, editor cycling, disk failures and interrupted saves. Record actual outcomes only.

## Second wave

- Offer a skippable first-run guide, reopenable from Help, with device selection guidance and safe, muted streaming and podcast examples. Never replace an existing rig without confirmation.
- Warn on observed clipping and identifiable feedback routes without silently changing the mix. Provide a startup safe mode that skips third-party plugin execution and prevents degraded saves from overwriting originals.
- Offer local recovery of interrupted WAV parts into new files. Validate headers and complete frames, keep originals and exclude active takes.
- Provide user-triggered diagnostics export without personal paths, plugin state or audio. Check for updates only on request using the official GitHub release service. Offer a link, never automatically install or upload.
- Include a compatibility reference distinguishing verified results from unknowns, an accurate shortcuts reference, keyboard navigation and accessible names for new controls, and a way to bring off-screen windows back on a single display.

## Integration and evidence

Use separate worktrees, scoped commits, regression tests and independent review. Integrate locally, run the build-and-copy script and verify the executable and tests. Preserve unrelated working changes. No public release, push, new driver, cloud service or automatic telemetry. Live app interaction requires separate approval. Signing and hardware results require real credentials and devices. Implementation details, component boundaries, copy and packaging tooling are left to the builders.
