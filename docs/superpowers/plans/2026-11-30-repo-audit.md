# PluginRack open work

Started as the 2026-11-30 repository audit. On 2027-01-02 every item was checked
against the code and the finished ones were removed; the full audit is in git
history. Section numbers are kept so older references still resolve.

Performance items live in [`../../performance-backlog.md`](../../performance-backlog.md),
release checks in [`../../release-validation.md`](../../release-validation.md).

## Features

### 1.1 Virtual input/output device kinds (Windows): shelved

The scene codec reads and writes the kinds, the validator rejects them. See
[`2026-12-10-virtual-endpoints-shelved.md`](2026-12-10-virtual-endpoints-shelved.md).

### 1.10 Linux virtual cable via PipeWire — todo

- **Goal:** PluginRack creates its own virtual device on Linux, so Discord, OBS and other apps can record its output without the user setting up a cable. PipeWire can do this without a kernel driver.
- **Scope:** Linux only. Windows virtual endpoints (§1.1) stay shelved.
- **Starting points:** `app/src/PipewireAppCapture.cpp` already talks to libpipewire. `docs/superpowers/specs/2026-12-01-virtual-device-kinds.md` lists the scene schema, validator and clock rules that `VirtualOutput` needs. The validator currently rejects that kind on every platform.

## Reliability

### 1.2 Child DSP: pipelined IPC

Child DSP is the default and contains render faults. The audio callback still
waits on the child (bounded to half a block, shared by all inserts), so the mode
cannot claim hard real-time safety until the IPC is pipelined.

### 1.3 In-process plugin code is not bounded

With `--in-process-dsp`, and while a plugin instance is being created, a wedged
plugin can freeze the UI. Containing that needs out-of-process creation. See
[`../../snapshot-open-items.md`](../../snapshot-open-items.md).

### 1.5 Endpoint-format journal never forgets a gone endpoint

An entry for a permanently unplugged endpoint retries `failed` at every launch.
It needs an expiry.

## Found by the 2026-12-10 code review

The review itself is in git history (`docs/review/2026-12-10/`). Its findings
were checked against the code on 2027-01-02 by reading it, not by running it.
Fixed ones are not listed. IDs are the review's.

### Sound and DSP

| ID | Where | Still true |
| --- | --- | --- |
| C1 | feedback suppressor | Lowering Strength drops the extra notches at once (can click). |
| C2 | feedback suppressor | The high band's peak floor uses the global maximum, so bass can mask 1-2 kHz rings. |
| C3 | `LoudnessMeter.h` | The "400 ms" reading is a one-pole filter, not a 400 ms window. |
| C4, C6, C7 | feedback suppressor | Gate reset comes slightly early; notch publish is all relaxed; merging uses the opposite depth weighting. |
| E4 | `MultibandEffect` | `kneeDb` is saved and validated, never read. |
| E5 | `EqEngine` | Fractional delay is linear interpolation, which dulls the top end. |
| E8, E9 | denoiser, multiband | A NaN in some settings is not rejected. |
| E10 | limiter, multiband | Meter values cross threads without atomics. |
| R4 | live render | After a deadline cut the next block returns at full level. |
| R6 | live render | Side-chain key meter decay is per slice, so its speed varies. |
| R9 | live render | A render miss does not advance the scene fade. |
| E6, M7 | offline mixer | Render can wait on setters; a stopped channel freezes plugin tails. |

### Devices

| ID | Where | Still true |
| --- | --- | --- |
| A2 | latency measurement | Any input sample above 0.9 counts as the test impulse. |
| A4 | format journal | The shared-mix format is restored to the endpoint format, not its own original. |
| A5, D8 | device lookup | Matched by friendly name and case-sensitive in one path. |
| A7 | `applyRenderBlockFrames` | Returns early without reconfiguring the delay target. |
| A8 | `audioDeviceAboutToStart` | A driver-initiated restart does not re-plan the input delay. |
| D3 | `DeviceCache` | An entry with a future timestamp never goes stale. |
| D9 | `DeviceCache` | The cache file is truncated in place; a crash loses it. |
| D10 | ASIO matching | Ties go to enumeration order. |

### Saves and scenes

| ID | Where | Still true |
| --- | --- | --- |
| S2 | validator | `audio.inputBuffer` / `outputBuffer` are not range-checked. |
| S3 | codec | A NaN `colourHue` passes validation and breaks the next load. |
| S4 | validator | Duplicate ids are not checked for multiband, de-esser, limiter, feedback suppressor. |
| S5, S10 | codec | Size caps apply after the whole document is built; decode errors name no strip or key. |
| S8 | availability | An empty device id is reported as "unavailable". |

### Plugins and UI

| ID | Where | Still true |
| --- | --- | --- |
| P4 | `PluginLibrary` | Added scan folders are forgotten at launch (deliberate hardening). |
| P8 | UI host | The parameter listener takes a lock on the editor's thread. |
| U1 | effect windows | A window is deleted from inside its own close button handler. |
| U2 | mixer, rack strips | Chain rows keep a 14 px floor and can squeeze the fader. |
| U5 | rack header | The meter is re-created on every refresh, losing peak hold. |
| U6 | side-chain bar | Left without a target if a scene restore fails to start. |
| U8 | rack header | An empty selection keeps the old labels. |
| U9 | strip dialog | A 3-digit hex colour is silently ignored. |

### Command-line renderer, telemetry, tests

| ID | Where | Still true |
| --- | --- | --- |
| 06-T2 | offline render | No delay trimming and no tail flush. |
| 06-T3, 06-T4 | `WavWriter` | Destination truncated up front; 16-bit only. |
| 06-T7 | telemetry | "Worst over block" uses P99, so the block that missed is left out. |
| 06-T8, 06-T9 | `render_cli` | `--require-signal` passes DC or noise; non-ANSI paths can fail on Windows. |
| 06 | telemetry | The sample record is copied non-atomically (guarded by the stamp). |
| 11-T5, 11-T6 | tests | Most CLI error exits and offline latency or tail are untested. |
| 11-T8 | `app/CMakeLists.txt` | The `hang-load` fault mode has no test; only `crash` and `hang` do. |
| 11-T9, 11-T10 | CI | Sanitizers cover the core only; the core test target has no `/W4 /WX`. |
| 11-T12, 11-T14 | tests | Fixed temp file names; no allocation check on the engine's render callback. |

### Not settled by reading the code

D4 (cache records per role), D7 (latency profile after a refusal), M4 and M5
(offline route delay and tap length), P3 (parameter mirror resize against a
callback), S6 (per-scene schema version), S7 (legacy item tap), T10 (`CON.wav`
and sub-frame renders), U7 (gate-only channel panel).
