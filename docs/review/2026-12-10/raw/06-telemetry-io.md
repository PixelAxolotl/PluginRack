# Telemetry, WAV writer and render CLI

Scope: `AudioTelemetry.h` (305), `TraceData.h`/`.cpp` (72/170), `WavWriter.h`/`.cpp` (14/92), `OfflineRenderer.h`/`.cpp` (20/87), `tools/render_cli/main.cpp` (263) + `limits.h` (39); `test_telemetry`, `test_trace_data`, `test_offline_render`, `test_stream_health`, `test_render_limits`; 4 fixture JSONs.

Base: `core/` + `tools/` on HEAD cdd6d8e (unchanged).

## Bugs

`[T1] Critical | OfflineRenderer.cpp:26-30 + render_cli/main.cpp:25-29 | VST inserts are silently dropped offline: `renderSine` never sets a factory, and `MixerEngine.cpp:176-201` builds no chain when `pluginFactory_` is null.` `AllDevicesPresent` hides it; `failedPluginSlots()` is never read. Impact: a plugin scene renders dry, exits 0, `--require-signal` passes. Fix: refuse insert chains or fail on failed slots. Effort M, high.`

`[T2] High | OfflineRenderer.cpp:41-83 | No PDC compensation and no tail flush: routes are padded to the widest chain latency (`MixerEngine.cpp:416-419`), so the file starts N late and ends N early.` Limiter lookahead defaults to 1.5 ms (`LimiterEffect.h:13`) = 72 samples @48 kHz; EQ/denoiser add more. `test_offline_render.cpp:190` skips 12000 samples to dodge it. Impact: null tests and A/B are invalid. Fix: render `latency+numFrames`, drop the head. Effort M, high.`

`[T3] High | WavWriter.cpp:62-89 | No temp-file + rename: the destination is truncated up front and written in place.` A crash or failed `close()` leaves a header claiming `dataBytes` that do not exist, and destroys the previous good file. Impact: corrupt output. Fix: write `.tmp`, verify, rename. Effort S, high.`

`[T4] Medium | WavWriter.cpp:30-36 + main.cpp:254-256 | Only 16-bit PCM: the float render is quantised and anything above +1 is clamped with no count reported.` No clip counter either; `main.cpp:237` rejects `peak > 1` instead of counting. Impact: the file cannot be compared bit-exactly with the buffer and writer clipping is invisible. Fix: float32 option + clip count. Effort S, high.`

`[T5] Medium | AudioTelemetry.h:232-249 | The window roll zeroes `underrunCount_`, forgetting ongoing underruns every `windowMs_`.` A stream glitching every 30 s reads Yellow at t=59 s and Green after the roll (236-238). Impact: health flickers green while still starved. Fix: delete the roll. Effort S, med-high.`

`[T6] Medium | main.cpp:157-158 | `std::stoi(sceneChoice)` is uncaught, so `--scene 99999999999` throws `out_of_range` and aborts instead of exiting 1.` The digit-only test (152-156) also rejects `+3`/`-1`. Impact: scripted renders see a terminate and a non-1 status. Fix: `from_chars` + range check. Effort S, high.`

`[T7] Medium | AudioTelemetry.h:119-124 | `renderWorstOverBlockPercent` uses P99, not the max, so the block that actually missed the deadline is excluded.` Impact: the UI reads <100 % while blocks overrun. Fix: use `renderMaxMs`. Effort S, high.`

`[T8] Medium | main.cpp:237-241 | `--require-signal` gets two of three conditions wrong: DC-only or −120 dBFS noise passes (only test is `peak <= 1e-6`), while an intentionally hot render (`peak > 1`) is failed as "clips"; disabled outputs fail too.` Impact: false pass on a broken scene, false failure on a legit +dBFS test. Fix: test AC energy after DC removal. Effort S, high.`

`[T9] Medium | main.cpp:1-11,82-83,253 + WavWriter.cpp:62 | Narrow `char**` paths and `std::string` opens limit rendering to the ANSI codepage on Windows.` Paths outside the ACP (CJK, emoji, some accents) fail as "cannot open"/"cannot write". Fix: `wmain` + `CommandLineToArgvW`, `filesystem::path` throughout. Effort M, med-high.`

`[T10] Low | main.cpp:124-131,45-60,204-210 | CLI hygiene: a missing scene is reported as "is too large (limit 8 MiB)" because `file_size` fails first, so the accurate branch at 133-137 is dead; reserved stems ("CON"/"NUL") make `CON.wav` open the console device, so the write "succeeds" with no file and exit 0; `numFrames` truncates, so `--seconds 1e-9` emits a valid 44-byte WAV and exit 0.` Fix: branch on `ec`, reject reserved stems, refuse <1 frame. Effort S, high.`

Also: `AudioTelemetry.h:59-69,87` copies `slot.sample` non-atomically on both sides — a data race (UB), masked by the second stamp check.

## Optimisations

`[O1] WavWriter.cpp:85-87 | Convert into a 4-64 KiB `uint16_t` staging buffer, one `write()` per block instead of 2 bytes per sample.` Basis: 11.5 M tiny writes per 60 s stereo render; streambuf overhead dominates by 20-40×. Risk low, effort S.

`[O2] AudioTelemetry.h:59-61 | Plain `++` instead of `fetch_add` on `nextSequence_`: one producer, and the published store already publishes the record.` Removes a locked RMW per callback. Risk low. Effort S.

## Checked and sound

- Seqlock: odd/even stamps, release fence before the data write, double stamp check, no ABA (stamps encode the absolute sequence, so reuse after 512 blocks is detected), racing slots skipped not torn (`AudioTelemetry.h:59-109`). Overflow is drop-oldest with `count` reflecting survivors (`test_telemetry.cpp:78-86`).
- WAV header math: `36+data` RIFF size, 16-byte `fmt`, PCM=1, block align = channels×2, byte rate = rate×channels×2, all overflow-checked; >4 GiB, odd channels and non-aligned spans rejected before opening, so no file is created on failure (`test_offline_render.cpp:274-282`). The 2^30-sample CLI budget makes the 4 GiB path unreachable.
- `renderSine` final partial block and absolute-phase determinism; percentiles, zero-rate guard and histogram totals exact.
- `TraceData`: NaN/Inf and out-of-range dB clamped everywhere; `LevelHistory` ring order and empty capacity safe. There is **no** serialised binary trace — `TraceData.h` is UI curve data, so versioning/endianness/padding do not apply.
- `StreamHealthTracker::window()` mutates via `mutable`; `DeviceStream` only calls `health()` on the audio thread and publishes the enum atomically (`DeviceStream.cpp:1057,1776`) — unsafe for a UI caller, safe as used.

## Open questions

1. Is a plugin-host factory reachable from `render_cli`, or is T1 a "scene-only" contract that should error rather than render silence?
2. Was a binary trace format intended? It does not exist; `TraceData` is the wrong file. Should the offline file be float32 rather than 16-bit?
3. Nothing tests `render_cli/main.cpp`: argparse, `--require-signal`, exit codes, unicode/duplicate names, T1's insert path, T2's latency/tail.
