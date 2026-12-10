# Review Phases 1-3 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Fix the audible and data-losing defects in *Fix first* phase 1, replace the source-text test pins with behavioural tests, and close the CI holes that let failures pass as green.

**Architecture:** The live-engine fixes (`09-R1`, `09-R2`, `09-R3`/`09-R10`) are local edits in `app/src/AudioEngine.cpp`. Each one gets an executed test in `pluginrack_app_tests` that drives the real buffers. The offline fix (`06-T1`) passes an `IPluginFactory*` through `renderSine` into `MixerEngine::setPluginFactory`. The recall fix (`05-S1`) validates the merged scene before applying it. After that, the text pins in `tests/test_underrun_paths.cpp` are deleted and the behaviours they claimed to cover are ported to real tests. CI then refuses empty test selections and runs the app suite under sanitizers.

**Tech Stack:** C++20, JUCE, Catch2, CMake/Ninja, GitHub Actions.

**Spec:** `docs/review/2026-12-10/codebase-review.md` (the IDs below refer to it; raw evidence is in `docs/review/2026-12-10/raw/`)

## Global Constraints

- Decisions from the user (2026-12-10):
  - **09-R1:** mono is upmixed to stereo **before pan**, so bus sends and output routes carry true L/R and the review's original "direct path only / pre-pan" fix for this ID is superseded by the pan-everywhere build.
  - **09-R3:** the mono output fold **matches MixerEngine**, which copies L to R and does not sum or average. The review's `(L+R)*0.5` proposal is rejected.
  - **06-T1:** **inject a plugin factory**. Failing loudly when a chain contains an insert is not the chosen approach.
- After every source or config change, run `powershell -ExecutionPolicy Bypass -File .\tools\build-and-copy.ps1` and confirm that the root `PluginRack.exe` is fresh (AGENTS.md).
- Use Conventional Commits with no AI or `Co-authored-by` trailers. Keep each commit to one ID.
- Do not launch the app or send any system input without asking first (AGENTS.md).
- Baseline is 621 cases / 800,007 assertions / 0 failures (core) and 10 cases / 64 assertions (app). Neither number may go red. The core count drops by the 128 deleted text pins in Task 6 and rises again with the ported cases.
- Out of scope: F12 shadow swap (closed no-go) and review phases 4-7.

## Review Focus

1. **Mono channel, pan hard left or right, routed to a bus and to an output.** Both destinations must carry the signal at the send gain. Pinned in Task 1.
2. **A scene swap with 3 or more outputs.** Every output ramps from the same gain on the same sample, and the fade counter reaches 0 exactly once per block. Pinned in Task 2.
3. **Mono output with "Flip L/R" on.** The flip must not erase the content, so fold first and then swap (`09-R10`). Pinned in Task 3.
4. **Offline render of a scene whose insert cannot be created by the factory.** The render must fail with a non-zero exit and must not quietly drop the insert. Pinned in Task 4.
5. **Recalling a scene that widens a mono strip whose input mapping has one channel.** Recall is refused (or the mapping is remapped), and the next save still succeeds. Pinned in Task 5.

---

### Task 0: App-engine test harness

**Files:**
- Create: `app/tests/support/EngineHarness.h`
- Modify: `app/CMakeLists.txt` (register the new test files on `pluginrack_app_tests`)

**Interfaces:**
- Produces: `struct EngineHarness { explicit EngineHarness(const pluginrack::Scene&, int blockFrames = 256); void renderBlock(const std::vector<std::array<std::vector<float>,2>>& inputs); const juce::AudioBuffer<float>& output(int index) const; const juce::AudioBuffer<float>& bus(int index) const; void startSceneFade(int totalFrames); }`. It drives the real `AudioEngine` render entry point without a device, the same way `test_staged_commit.cpp` constructs the engine.

- [ ] Step 1: Write `harness renders silence for an empty scene`. Assert that every output sample is `0.0f`.
- [ ] Step 2: Build `pluginrack_app_tests` with `-DPLUGINRACK_BUILD_APP_TESTS=ON`, run it, and expect PASS (11 cases).
- [ ] Step 3: Commit `test(app): add a device-free AudioEngine render harness`.

### Task 1: 09-R1 — mono strips are upmixed before pan (pan applies everywhere)

Built as the review's original fix, after the "direct path only" reading was found to have no direct path to apply to. See Global Constraints.

**Files:** Modify `app/src/AudioEngine.cpp` (the build-up stage before pan, plus the post-fader side-chain key resolver). Test: `app/tests/test_mono_routing.cpp`.

- [ ] Step 1: Write the mono routing cases with a DC input of 1.0, one bus send and one output route at 0 dB (tolerance 1e-4): `pan=+1` gives L≈0 and R≈1.0 at both; `pan=-1` is the mirror; `pan=0` gives L≈R≈0.7071. Add a stereo case that proves stereo is unchanged.
- [ ] Step 2: Run them. The `pan=+1` right legs must FAIL (≈0) before the fix.
- [ ] Step 3: For `ChannelLayout::Mono` sources, copy ch0 to ch1 before the pan gain is applied, so sends and routes carry true L/R and read ch1 for the right leg (`rightTap` = 1). Pre-pan taps (pre-fader, pre-insert, item taps before the chain) keep their existing ch0-copy semantics. Post-fader mono side-chain keys must be marked stereo (they read the panned signal); pre-insert keys keep the duplication.
- [ ] Step 4: Run them and expect PASS. Run the full core and app suites and expect them green.
- [ ] Step 5: Run build-and-copy, then commit `fix(engine): upmix mono strips before pan`.

### Task 2: 09-R2 — scene fade applies to every output

**Files:** Modify `app/src/AudioEngine.cpp:1511-1528`. Test: `app/tests/test_scene_fade.cpp`.

- [ ] Step 1: Write `scene fade ramps all outputs identically`. Use 3 outputs, DC 1.0, `startSceneFade(512)`, and blocks of 256. Assert that all three outputs have the same sample `i` value `i/512` in block 1 and `(256+i)/512` in block 2, and that block 3 is 1.0.
- [ ] Step 2: Run it. It should FAIL, because outputs 2 and 3 are 1.0 in block 1.
- [ ] Step 3: Load `fadeTotal`/`fadeRemaining` once before the output loop, apply the same ramp inside the loop, and store `fadeRemaining - n` once after the loop.
- [ ] Step 4: Run it and expect PASS. Then run both suites.
- [ ] Step 5: Run build-and-copy, then commit `fix(engine): ramp the scene fade on every output`.

### Task 3: 09-R3 / 09-R10 — mono fold matches MixerEngine and runs before the flip

**Files:** Modify `app/src/AudioEngine.cpp:1491-1505`. Test: `app/tests/test_mono_output.cpp`.

- [ ] Step 1: Write `mono output copies L to R` (L=1, R=0.25 → both 1.0) to pin the MixerEngine convention. Write `mono output with flip keeps content` (L=1, R=0.25, flipped → both equal, following the order fold first, then swap).
- [ ] Step 2: Run it. The flip case should FAIL.
- [ ] Step 3: Swap the two blocks so the mono fold runs first and the flip runs second. Keep the copy semantics.
- [ ] Step 4: Run it and expect PASS. Then run both suites.
- [ ] Step 5: Run build-and-copy, then commit `fix(engine): fold mono outputs before the L/R flip`.

### Task 4: 06-T1 / 11-T2 — offline render hosts inserts

**Files:** Modify `core/include/pluginrack/OfflineRenderer.h`, `core/src/OfflineRenderer.cpp:22-30`, and `tools/render_cli/main.cpp`. Test: `tests/test_offline_render.cpp`.

**Interfaces:**
- Produces: `std::vector<std::vector<float>> renderSine(const Scene&, const SceneAvailability&, float toneHz, float amplitude, int numFrames, IPluginFactory* factory);`. Without a factory, a scene with any `ChainItemType::Insert` row throws `std::runtime_error("renderSine: scene has inserts but no plugin factory")`.

- [ ] Step 1: Write `offline render runs inserts through the factory` using `HalfFactory` from `tests/support/TestPlugins.h`. With one insert, assert that the output peak is ≈ half the no-insert peak. Write `offline render throws without factory when inserts exist`. Write `offline render fails when factory cannot create` using `FailingFactory` and `REQUIRE_THROWS`.
- [ ] Step 2: Run them. They should FAIL to compile or FAIL.
- [ ] Step 3: Call `engine.setPluginFactory(factory)` before `prepare`. Make the CLI construct the out-of-process plugin factory it already uses for scanning and pass it in, and exit non-zero on a throw.
- [ ] Step 4: Run them and expect PASS. Then run both suites.
- [ ] Step 5: Run build-and-copy, then commit `fix(offline): host VST inserts in the offline render`.

### Task 5: 05-S1 — refuse a recall whose layout no longer matches the mapping

**Files:** Modify `core/src/SceneDocument.cpp:23-31` and `:268-320` (the merge path), and `app/src/MainComponent.cpp:1682-1686` (show the error). Test: `tests/test_scene_document.cpp`.

**Interfaces:**
- Produces: the merge returns an error (in the existing error out-param or result type at `:268`) when `SceneValidator` rejects the merged scene. The live session is left untouched.

- [ ] Step 1: Write `recall widening mono strip with one-channel mapping is refused`. Assert that the merge reports an error, the session strip is still `Mono`, and a subsequent save validates.
- [ ] Step 2: Run it. It should FAIL, because the merge succeeds and the save is rejected.
- [ ] Step 3: Run `validate()` on the merged scene before committing it. On error, return without mutating anything, and have `MainComponent` show the message.
- [ ] Step 4: Run it and expect PASS. Then run both suites.
- [ ] Step 5: Run build-and-copy, then commit `fix(scene): refuse a recall that breaks the input mapping`.

### Task 6: 11-T1 / 09-R7 — replace the text pins with behaviour

**Files:** Delete the 128 `readSource` cases in `tests/test_underrun_paths.cpp`, but keep the `DeviceOpenGate` CAS case and move it to `tests/test_device_open_gate.cpp`. Create app tests for the behaviours listed below.

- [ ] Step 1: List every `TEST_CASE` in `tests/test_underrun_paths.cpp` together with the behaviour it claims to pin, in `docs/review/2026-12-10/text-pin-port.md`. Mark each one as one of *ported (Tasks 1-3)*, *port here*, or *drop (no behaviour)*.
- [ ] Step 2: Port the *port here* set (about 12) as executed tests. Each test asserts on buffers or state and never on source text. The minimum set is render order, FIFO depth, loopback/latency probe arithmetic, the `applyBufferSize` `actual != newSize` fallback (the `0d107dc` regression: a driver returning `actual == current` must take the full-open path), and device close/open threading.
- [ ] Step 3: For each ported test, revert the guarded line locally and confirm the test FAILS, then restore it. Record this in `text-pin-port.md`.
- [ ] Step 4: Delete the pins, and grep `tests/` for `readSource` to confirm 0 hits. Run both suites and expect green.
- [ ] Step 5: Commit `test: replace source-text pins with behavioural tests`.

### Task 7: 11-T3 / 11-T4 / 11-T9 — CI and build holes

**Files:** Modify `.github/workflows/ci.yml:147-155`, `.github/actions/core-ci/action.yml:33`, `tools/build-and-copy.ps1:4-6,94-99`, and `app/CMakeLists.txt:186`.

- [ ] Step 1: Add `--no-tests=error --timeout 300` to every `ctest` invocation. Check it by running `ctest --test-dir build/app -R does_not_exist --no-tests=error` locally and expecting a non-zero exit.
- [ ] Step 2: In `tools/build-and-copy.ps1`, after each `& $cmake ... -P` patch call, add `if ($LASTEXITCODE -ne 0) { throw "JUCE patch failed: <patch>" }`. Find VS with `vswhere -latest -products * -property installationPath` instead of hardcoding `18`, and throw if it is not found.
- [ ] Step 3: Build `pluginrack_app_tests` in the `core-sanitizers` job with `-DPLUGINRACK_BUILD_APP_TESTS=ON` and run it there with `--no-tests=error`.
- [ ] Step 4: Run build-and-copy and expect exit 0 and a fresh root `PluginRack.exe`. Push the branch and confirm that CI is green and the app job reports a non-zero test count.
- [ ] Step 5: Commit `ci: fail on empty test selection and run app tests under sanitizers`.
