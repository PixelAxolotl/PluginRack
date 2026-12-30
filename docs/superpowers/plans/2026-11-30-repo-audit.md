# PluginRack audit — missing / half-complete features and performance work

**Date:** 2026-11-30
**Author:** audit pass (for the next agent to work from)
**Scope:** repository state at commit `6e9de3b` (docs updated 2026-11-30).
**Verification status:** the core library and the Catch2 suite were built and run on a Linux x64 box (GCC 12, Ninja) — **all tests pass: 1150322 assertions in 554 test cases** (`./build/core/tests/pluginrack_tests`). The JUCE app could NOT be built or executed in this environment (requires Windows + MSVC + JUCE 9.0.4 + VST3 SDK 3.8.1); anything about the app's runtime behaviour below is from code review, not from a live run. Every "done" claim in this repo's docs was checked against the code, not taken from the plan files.

---

## 0. How to verify

```powershell
# After every change, from repo root (Windows + vcvars64 / Developer PowerShell)
powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1
```

Or by hand:

```bash
cmake -B build/dev -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DJUCE_DIR="<juce>" -DVST3_SDK_DIR="<vst3sdk>"
cmake --build build/dev --target pluginrack_app
ctest --test-dir build/dev --output-on-failure
```

Core-only build (no app, no SDKs needed):

```bash
cmake -B build/core -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLUGINRACK_BUILD_APP=OFF
cmake --build build/core --parallel
./build/core/tests/pluginrack_tests
./build/core/tools/pluginrack-render --help
```

Expected at time of writing: 554 test cases / 1150322 assertions. If your count differs, the existing docs are stale — see §6.

---

## 1. Missing / half-complete features

### 1.1 Virtual input/output device kinds — skeleton, never implemented

- `core/include/pluginrack/Types.h:5-6` defines `SourceKind::VirtualInput` and `OutputKind::VirtualOutput`.
- The encoder writes them (`core/src/SceneCodec.cpp:12-25, 33-44`).
- The validator **rejects any scene that carries them** (`core/src/SceneValidator.cpp:617-622` and `:662-668`) with "uses a virtual input, which is not implemented".
- The UI has no device type that produces them (the app offers Hardware, `SystemLoopback`, and the app's own device types).

**Action:** either implement them (a `juce::dsp::AudioBus`-style virtual capture/playback endpoint, mirroring `WasapiLoopbackDevice` in `app/src/WasapiLoopbackCapture.cpp`), or remove the enum values, the dead encoder branches and the validator rejection so the codebase does not pretend they exist. Leaving them in place misleads both readers and the schema: an old save could still be rejected with a confusing error for a reason that has nothing behind it.

### 1.2 Child-process DSP (`--child-dsp`) — experimental, opt-in, not a default

> **Update 2026-12-27:** stale. Child DSP has been the default since 2026-12-06 after the 30-run soak (see `docs/superpowers/HANDOFF.md` §1.2); `--in-process-dsp` restores the old mode.

- `app/src/AudioEngine.h:908` documents it as "Fault containment (beta)". `MainComponent.cpp:315-319` enables it via `--child-dsp` → `audioEngine.setChildProcessDsp(true)`.
- Param-edit transport since 2026-11-25 (`app/src/PluginParamMirror.h`) is wired, but the HANDOFF still lists **the Stage 2 30-run soak with zero crashes, the V9 rate/buffer sweep, V10 duplex and V7/V8 state round-trip from §11** as outstanding. Do not flip it to a default, persist a flag, or touch the scene schema before that.
- `tests/test_plugin_ipc_layout.cpp` only pins the IPC byte-layout — it does not prove the child path end-to-end.

**Action:** if the goal is to make it the default, run the §11 soak first and record results in `docs/superpowers/HANDOFF.md`; otherwise keep it opt-in and keep the IPC layout test from implying more coverage than it provides.

### 1.3 Snapshot structural recall — planned, not staged

`docs/snapshot-plan.md` ("implementation notes") and `docs/snapshot-open-items.md` both say: recall currently reuses the existing staged full-rig restore; the per-strip diff and one-shadow succession are the target design, **not what shipped**. `docs/snapshot-open-items.md` also lists:

- **In-process plugin crash containment** is not implemented — a plugin loaded in-process shares the app's process and can take it down; the child host is the only isolation boundary. Possible direction: run every plugin out of process, or a watchdog that rebuilds a dead slot. This is a scope change to the hosting model, not a snapshot fix.
- **Autosave/exit state capture** — Manual Save / Save As / Snapshot capture plugin state one insert at a time on the message loop; autosave and exit remain synchronous (`app/src/MainComponent.cpp:2347-2361`), so a wedged plugin delays exit by its capture timeout. Known limit, not an accident — flag it in the Saves view/docs if it ever surprises the user.

**Action:** schedule the structural recall (value-only changes reuse live plugins without rebuild; exact-match strips are reused; rebuild only changed strips) as its own task. Until it ships, the toolbar/Saves copy must not claim the one-strip-at-a-time behaviour.

### 1.4 WASAPI loopback capture — code complete, hardware unverified

- `app/src/WasapiLoopbackCapture.cpp` (769 lines) implements `WASAPI Loopback` device: shared-mode capture of the default output endpoint, single loopback device at a time, never owns the clock.
- The audit ledger (`docs/superpowers/plans/2026-11-28-audit-remaining.md`, 7.12) records it as *done in working tree... loopback endpoint not hardware-verified*.
- Until a real loopback endpoint is driven at runtime (capture a real stream, confirm no glitches/overruns), the UI should keep the "capture-only / not hardware-verified" caveat in the I/O view.

### 1.5 Endpoint-format journal restore — unit-tested only

`app/src/WindowsEndpointFormat.*` records the default format of a rewritten endpoint and restores it before devices open on next launch / at exit. Both the audit ledger and `docs/snapshot-open-items.md` say the **crash window needs a real endpoint test**: change format → crash the app before shutdown → relaunch → confirm the original format comes back. No test in the suite covers that path (it is process/hardware state).

### 1.6 No license file

> **Update 2026-12-27:** stale. `LICENSE` and `NOTICE` exist and the README declares AGPL-3.0.

README's last section says *"No license file is included in this repository. All rights are reserved by the repository owner unless a license is added."* and PRODUCT.md lists licensing as undecided. If the repo will ever be shared publicly, this is the single most visible omission; otherwise fix the README wording to say the repo is proprietary, not "no license file" (that reads as a mistake, not a policy).

### 1.7 No app-level automated tests; heavy reliance on static source-greps

`tests/test_underrun_paths.cpp` (2131 lines, 93 `TEST_CASE`s) is a set of static invariants: it literally reads `app/src/*.cpp` source, extracts function bodies by brace-depth counting, and greps for literal substrings. It pins: FIFO depths, silence priming, "no heap work in render()", clock-reopen hand-off. This is defensible for invariants that cannot be exercised headless, but:

- a comment or reorder that fails the literal match is indistinguishable from a real regression (the suite screams, then you fix the grep);
- it proves nothing about actual behaviour — the live app render path, device open/close, plugin load, scene restore and the Rack view are **not executed by the test suite at all**.

**Action:** (a) split the static pins into explicitly labelled source-check tests vs. behavioural tests (e.g. a `[source-invariant]` tag), and (b) add at least one JUCE-harness test (e.g. an offscreen `juce::AudioIODevice`/`AudioPluginFormat`-style host or a thin test harness for `AudioEngine` state transitions) for the highest-risk app logic: `AudioEngine::makeScene`/`restoreScene` staged commit, plugin-slot keep-alive across a scene swap, and the commit/device-open guard. Do not delete the existing static pins.

### 1.8 Docs are stale and contradict each other

| Claim (checked against the code) | Where | Truth |
| --- | --- | --- |
| "Routing page / RoutingMatrixComponent" | `docs/superpowers/HANDOFF.md`, `docs/NEXT_SESSION_MIXER.md` | Removed 2026-11-28-audit-remaining (Tier 1). No source file. |
| "Make channels renamable — Not started" (NEXT_SESSION_MIXER) | `docs/NEXT_SESSION_MIXER.md` | Done in Tier 2 7.16 (strip rename dialog). Stale. |
| Test counts "526 test cases" / "491/491" / "523/523" | `improvement.md`, `audit-remaining.md` | **554 test cases / 1150322 assertions** (verified 2026-11-30). |
| "Rack UI Tasks 2–7 remaining" | `docs/superpowers/plans/2026-10-29-pending-tasks.md` (deleted) | Rack/Mixer/I/O/Saves/Settings all exist and are wired (`MainComponent.cpp:356+`). Stale. |
| `improvement.md` status section lists items that are done | `improvement.md` ("Status") | Mostly resolved; keep only the still-open items and point at `docs/superpowers/HANDOFF.md` for the live list. |

**Action:** delete or rewrite `HANDOFF.md`, `NEXT_SESSION_MIXER.md`, `pending-tasks.md` (all predate the 2026-11-28 audit), refresh `improvement.md`, and record the verified 554-case count. Update `PRODUCT.md`'s "Confirmed by the implementation" section to the current six-view/I/O/Saves/Settings picture.

### 1.9 Headless tooling gaps

- `tools/render_cli` (pluginrack-render) is **documented in `tools/render_cli/main.cpp` but not mentioned in the README**. It is also not packaged in the CI build. Either document it (README + `docs/NEXT_SESSION_MIXER.md` build section) or leave it out.
- The repo has no benchmark/smoke tooling for the app: the headless switches (`--screenshot`, `--list-devices`, `--list-plugins`, `--scan-plugin`) are the closest thing, and none of them exercises the mixer under a load. PRODUCT.md explicitly does not claim benchmarks exist — keep them out of the marketing copy and consider adding a `--self-test` that renders N seconds of offline audio against the scene JSON as a regression gate.

---

## 2. Performance improvements

### 2.1 LevelMeter: one 30 Hz timer per strip — the biggest CPU-ish win

- `app/src/LevelMeter.h` / `LevelMeter.cpp:109`: every strip's meter calls `startTimerHz(30)` on construction and `stopTimer()` on teardown.
- A full-size rig is ~64 channels + 32 outputs + 16 buses = **112 meters** → ~3,400 timer firings/sec on the message thread, each repainting a readout with glyphs.
- **Action:** one shared 30 Hz timer in the view that owns the strips (or in `AudioEngine`), driving a single `setMeterVisible(bool)`/read pass. Keep the per-meter glyph-cache and `repaint` gating (that is already done well — `kRepaintEpsilon` noise-suppression). This should cut a large message-thread cost at full rack size without changing what the user sees.
- Related: `app/src/RackView.cpp:918/953` re-arms the mini timer on the same rate as thumbnails (default 15 fps, max 60). Fine as-is; just don't let it re-arm more often than the fps changes.

### 2.2 MeterBank per-block work on the audio thread

- `core/src/Meters.cpp` `MeterBank::advance()` computes `std::pow(10.0, -numFrames / sampleRate)` **on every render call** and then walks 3 tables × 64 slots with atomic loads/stores.
- `MeterBank::observe()` (and `observeRealtime()`) linear-scan the table each call (`findSlot`, ~64 iterations), and each strip calls observe once per block.
- With 112 strips that is ~112 scans + 112 atomic stores per block plus a `pow`. Not catastrophic, but the audio thread shouldn't be paying it: the app is allowed to keep the per-strip peak publish (it is the metering source of truth), but the advance multiplier should be **precomputed per (frames, sampleRate)** or tabled (e.g. 1 kHz-granularity lookup), and the observe path should be an index map (`id → slot`, e.g. a `std::array<std::atomic<std::uint32_t>, 64>` *plus* a direct-index table) instead of a linear scan.
- Note the documented prefix invariant in `findSlot` ("Registered slots always occupy a prefix") — preserve it when changing the layout, or the scan early-exit silently breaks.
- Tests: add a case pinning the exact `advance` multiplier for a known (frames, rate) against a hand-computed value.

### 2.3 Audio-thread per-block cost: `std::chrono::steady_clock::now()` and per-slice planning in render()

`AudioEngine::render` calls `elapsedNanos()` (a `steady_clock::now()` per call, up to 3× per block: at start, at each early return, at budget check) and `pluginrack::planSlices` every block. These are cheap, but:

- `steady_clock::now()` on MSVC is a QPC round trip; copying the timestamp once per render into a local and reusing it for elapsed calculations removes 2–3 round trips.
- `planSlices`/`deadlineBudgetMs` are `noexcept` inline arithmetic on the slice count (4 max); fine, but hoisting `slicingEnabled ? 4 : 1` into a single bool per block avoids the plan entirely when slicing is off.

These are micro-opts only — do not rewrite `render()` for them.

### 2.4 CI: app build re-clones JUCE + VST3 SDK on every run

`.github/workflows/ci.yml` (app job) clones `JUCE` with `--filter=blob:none`, checks out the pinned commit, then `git clone --recurse-submodules` of the VST3 SDK in full, every run. This makes the app build minutes-long.

**Action:** add `actions/cache` keyed on the pinned JUCE/VST3 commits (and the `PLUGINRACK_JUCE_COMMIT`/`PLUGINRACK_VST3_COMMIT` constants), or check them out from a pinned submodule/shallow clone. Keep the pinned-commit check; the warning loop in the root `CMakeLists.txt` reads `juce_core.h` and the VST3 `CMakeLists.txt` — keep those reads intact.

### 2.5 Repo hygiene (build-size and artifact-size)

- Debug-era PNGs are checked in: `scenes/phase4/*.png` (~188 KB) and `screenshots/*.png` (~1.8 MB, 6 files + `window-chrome-verify.png` 405 KB). Remove them (move to a release artifact if they are referenced by docs) — they bloat every clone and `.git`.
- `git log` history carries these since the repo began (check `git log --diff-filter=A -- scenes/phase4/`); consider `git filter-repo` with a note, or leave the history and just drop the files going forward. Do not rewrite history in a shared repo without owner approval — flag it, don't do it.
- `build/` is gitignored. Good. `.gitignore` also ignores `AGENTS.md` and `.opencode/` — that is the right call for agent scratch files; keep it.

### 2.6 Build system: MSVC-only core flags (verified)

`core/CMakeLists.txt` contains `target_compile_options(pluginrack_core PRIVATE /W4 /WX)` **unconditionally**. On any non-MSVC toolchain (macOS/Linux), `/W4` and `/WX` are treated as linker inputs and the build fails with `c++: error: /W4: linker input file not found`. This was confirmed by actually building on GCC 12 (the repo's README claims "the architecture keeps macOS/Linux possible"). **Do not commit the local workaround I used** (wrapping the flag in `if(MSVC)`) — apply that same fix in `core/CMakeLists.txt` as part of this audit's P0 work:

```cmake
if(MSVC)
    target_compile_options(pluginrack_core PRIVATE /W4 /WX)
endif()
```

…or better, introduce a portable warning setup:

```cmake
if(MSVC)
    target_compile_options(pluginrack_core PRIVATE /W4 /WX)
else()
    target_compile_options(pluginrack_core PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
```

The app target already does this correctly (`app/CMakeLists.txt` wraps `/W4 /WX` in `if(MSVC)`).

This also needs a Linux/macOS core+tests CI leg (e.g. `ubuntu-latest` with `-DPLUGINRACK_BUILD_APP=OFF`) so the flag regression can never land silently again.

### 2.7 The `AudioEngine.cpp` god-file

`app/src/AudioEngine.cpp` is **7,733 lines with ~150 public/private member functions** in a single file (`AudioEngine.h` is 1,429 lines, 186 declaration lines). That is not a correctness problem today, but it is why every change is a risk and why the build is slow. Suggested split (no behaviour change):

- `app/src/AudioEngine.cpp` keeps the render path + device open/close (`prepareToPlayImpl`, `render`, `renderOutputs_`).
- `app/src/AudioEngineScene.cpp` — `makeScene`, `restoreScene`/`beginSceneRestore`/`loadNextPendingInsert`/`commitSceneRestore`, `copyInserts`.
- `app/src/AudioEngineDevices.cpp` — device-open/reload/health/clock-failover.
- `app/src/AudioEngineDevices.cpp` — latency/tuning.

Do this **after** any changes to the concrete areas above; do not bundle it with behaviour changes. It will not fix the render path, but it makes the next perf pass much cheaper.

### 2.8 Thumbnails and native-window capture

`app/src/NativeThumbnail.cpp` already handles the heavy part well: PrintWindow runs on `WindowCaptureWorker` (one capture at a time, waits 3× cost after each capture), the UI never blocks on it, and only the newest pending request survives. Do not regress this by making a thumbnail timer synchronous or by capturing on the message thread. If anything is worth adding, it is a **cap on thumbnail storage** (the `vstThumbs[insertId]` map in `RackView` is unbounded — cap it to the focused insert + visible cards).

### 2.9 Structural rebuilds at full size

- `AudioEngine::prepareEquals` / full-strip rebuilds on structural changes walk every strip; a 64-channel + 32-output + 16-bus scene with ~6 inserts each is about 230 VST `prepareToPlay` calls across the open. Keep the current "no strip rebuild for value-only changes" rule sacred — it is what keeps live recall live. The structural-recall work (§1.3) is the real fix.
- `MainComponent::saveSceneOnExit` (`app/src/MainComponent.cpp:2347`) remains synchronous by design; keep it, but note the known limit in the Saves view copy so the user is not surprised.

---

## 3. Do **not** change (repo's own invariants)

- Audio thread must never allocate, block, or take `stateLock` over long work; meters read from lock-free taps; structural changes take `stateLock`.
- Views must never read `inputDeviceName` / `outputDeviceName` / `inputError` / `outputError` — use the locked snapshots (`getChannelDeviceState()`, `getOutputDeviceState()`, `getDeviceErrors()`, `getAssignedInputDeviceNames()`). Reading them tears the `juce::StringHolder` and crashes in `String::operator=`.
- Device streams are replaced only after a successful open.
- MSVC: keep new code `/W4 /WX` clean. No AI-attribution trailers in commits (enforced by `.githooks/pre-commit`).
- Schema changes: bump `kSchemaVersion` and read new fields with defaults; audio tuning block is `std::optional`.
- `makeScene()` must not hold `stateLock` across plugin code (`getStateAsBase64()` runs after the lock is released) — see `AudioEngine`'s existing guard and the `tests/test_underrun_paths.cpp` pins.
- "Reset to Defaults" must remain complete.
- The WASAPI probe cap patch (`tools/juce-patches/0001-wasapi-probe-cap.patch`) is applied idempotently at configure time; do not fork it or hand-edit `juce` sources.
- `--child-dsp` stays opt-in and off by default until the §11 soak evidence is recorded.

---

## 4. Suggested implementation order

1. **P0 — core build portability fix** (`core/CMakeLists.txt`) + a Linux/macOS core+tests CI leg. (Verified broken on GCC 12 today — this blocks every non-MSVC build.)
2. **P0 — docs truth pass**: rewrite/retire `HANDOFF.md`, `NEXT_SESSION_MIXER.md`, `pending-tasks.md`; refresh `improvement.md` test counts; record verified counts in this audit and the README. Keep the "no license file" note honest.
3. **P1 — LevelMeter shared timer** (§2.1) with a test pinning the shared timer's invariant (no per-strip timers remain).
4. **P1 — MeterBank per-block work** (§2.2): precompute the release multiplier, replace linear `observe()` scan with a direct-index map; add a multiplier test.
5. **P1 — CI caching** for the app job (JUCE/VST3 caching keyed on the pinned commits).
6. **P2 — thumbnail storage cap** and removing the checked-in debug PNGs.
7. **P2 — docs/reporting of WASAPI loopback and endpoint-format journal** as "hardware-unverified" in the I/O view copy.
8. **P2 — virtual device skeleton**: decide implement vs. delete (§1.1) and record the decision in a spec under `docs/superpowers/specs/`.
9. **P3 — structural snapshot recall staging** (§1.3) as its own project.
10. **P3 — `AudioEngine.cpp` split** after the items above land (§2.7).

---

## 5. Verification commands for the next agent

```bash
# core build (app off), clean copy
cmake -B build/audit -G Ninja -DCMAKE_BUILD_TYPE=Release -DPLUGINRACK_BUILD_APP=OFF
cmake --build build/audit --parallel
./build/audit/tests/pluginrack_tests                 # expect 554/554

# full app build (Windows)
powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1

# static invariant suite (app-src pins)
./build/audit/tests/pluginrack_tests "[underrun]"
```

---

## 6. Bottom line

PluginRack is a working, carefully-tuned in-process audio host. Its real
weaknesses are not in the DSP — the render path is well engineered and
obviously battle-tested in comments — but in:

- the one genuine build portability bug (core flags);
- the app-level test story (static-grep pins, zero executed app tests) and
  the stale docs that misstate project status;
- the handful of features that exist as skeletons or that are explicitly
  marked unverified (virtual devices, child DSP, loopback, journal restore,
  structural snapshot recall);
- a per-strip `LevelMeter` timer and a per-block `pow`/linear-scan on the
  audio thread that are cheap to fix.

None of the above is a reason to redesign. Fix the flags and the docs first;
the per-strip timers second; only then consider structural work.
