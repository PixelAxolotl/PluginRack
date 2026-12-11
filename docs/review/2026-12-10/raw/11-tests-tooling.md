# Tests, CI and tooling

Scope: `tests/**`, `app/tests/**`, `tools/**`, every `CMakeLists.txt`, `.github/**`. Base: code @ `39f6959` (`HEAD` `01cb62d` is docs only). Measured on current main: `build\dev\tests\pluginrack_tests.exe` → 621 cases, 800,007 assertions, **0 failures**, exit 0, 2.8 s (`docs/review/2026-12-10/test-run-39f6959.txt`). Suite is green again — `60187b3` fixed the red pin (see T11). The app suite (`pluginrack_app_tests`, 10 cases) is not part of that binary; it builds only with `-DPLUGINRACK_BUILD_APP_TESTS=ON` (CI does set it), and was run separately in this pass: all pass.

## Bugs

[T1] Critical | tests/test_underrun_paths.cpp:1-3170 | 128 of 129 `TEST_CASE`s never execute product code: they assert on source text through `readSource()` (183 calls in 102 cases), `contains()`, `countOccurrences()` or `functionBody()`. The only exception is L736, a 500-run two-thread `beginInstall`/`cancel` CAS test. | A `contains(body, "if (peak <= 1e-6f)")` pin passes whether the branch is reachable, dead or inverted. | A whole class of regressions ships green. | Delete; port the ~12 behaviours that matter behind real types. | L | high

[T2] Critical | core/src/OfflineRenderer.cpp:26-29 | `renderSine` builds a `MixerEngine` and never calls `setPluginFactory`; `MixerEngine.cpp:176/185/194` skip every `InsertChain` when it is null, so offline render **drops all insert rows**. | No fixture has an `Insert` row (`unity-440.json` no `chain`, `soak-chain.json` only `Eq`); the soak gate passes `--require-signal`, satisfied by the built-in tone. | The only path where PDC/tail is observable cannot load a plugin, and `--require-signal` proves nothing. | Inject a factory/stub; add one insert fixture. | S | high

[T3] High | .github/workflows/ci.yml:147-155 | Four `ctest -R <regex>` calls; `ctest` exits 0 on zero matches, so a renamed target or `PLUGINRACK_BUILD_APP_TESTS=OFF` (app/CMakeLists.txt:186) makes the app job a no-op. | The `-R` targets live in app/CMakeLists.txt:289-388, behind that option. | App/UI/IPC/fault regressions pass silently. | `--no-tests=error`. | S | high

[T4] Medium | tools/build-and-copy.ps1:4-6,94-99 | Hardcodes VS18 `cmake.exe`/`vcvars64.bat` and the `Release` artefact, and the two JUCE patch calls ignore `$LASTEXITCODE`. | The build exit code and the artefact are checked and the copy retries then throws, so a *stale* root exe is not left behind; what is unchecked is the two patch invocations at 94-99. | A JUCE reset silently loses the WASAPI probe cap the block exists to apply; the hardcoded VS18 path fails loudly. | `vswhere`; parameterise the configuration; check each patch's exit code. | S | high

[T5] High | tools/render_cli/main.cpp:78-262 | Eight non-zero exit paths (argc, unknown arg, bad `--tone`/`--seconds`, oversize file, unparsable scene, validator errors, `--require-signal`, write failure) and the success path are untested. | tools/CMakeLists.txt adds only soak tests and one `WILL_FAIL` silence case. | A code-contract CLI has no test of its contract. | Table-driven `add_test`s on code + stderr. | M | high

[T6] High | tests/test_offline_render.cpp:165,190 | Both assertions skip the first 250 ms (`12000 * 2`) to dodge limiter/EQ startup; no tail test exists and `renderSine` has no flush. | A tail or latency-compensating insert is unobservable. | Transient, tail and PDC behaviour go untested. | Latency-1 insert alignment case; tail-flush case. | M | high

[T7] Medium | tests/test_scene_validator.cpp:618-636 | The `for` wraps only the insert `push_back`; eight chain rows sit outside it, hardcoded `Insert,1..8`. | The "many insert slots" SECTION validates identical content at every count. | Rules that fire above N insert rows are never reached. | Move chain rows inside; vary `slot`. | S | high

[T8] Medium | tests/fault_plugin/FaultPlugin.cpp:78 | `hang-load` (blocks in `prepareToPlay`) has no `add_test`; `editor_hang`'s never-notified branch (L152-158) is unwired too. | All 11 sibling modes are registered. | A plugin hung during load freezes the scan thread with the suite green. | Register it with a `TIMEOUT`. | S | high

[T9] Medium | app/CMakeLists.txt:186; .github/actions/core-ci/action.yml | `PLUGINRACK_BUILD_APP_TESTS` defaults OFF and needs `TARGET Catch2::Catch2WithMain`, which holds only because `tests/` configures before `app/`; the sanitizer job sets `PLUGINRACK_BUILD_APP=OFF`. | `DeviceStream`, `AudioEngine*`, the IPC/child code and all app tests sit outside ASAN/UBSAN and outside a default build. | Memory bugs in the most concurrency-heavy code are invisible. | Default ON when Catch2 exists; add an app+sanitizer job. | M | high

[T10] Medium | tests/CMakeLists.txt:4 | Single `add_executable` over 47 files, no warnings; core gets `/W4 /WX` (core/CMakeLists.txt:11), non-MSVC only `-Wall -Wextra` without `-Werror`. | Test code is the largest unit and the only one exempt. | Test-only UB accumulates. | Reuse the core warning interface. | S | high

[T11] **Fixed** (`60187b3`) | tests/test_underrun_paths.cpp:1780 | Pinned `countOccurrences(device, "…runOnMessageThreadAndWait(") == 5`; `09c804f` left 7, so the suite was red on main from that commit until `60187b3` bumped it to 7 and named the callers in a comment. | Was the single failing case of 621; now 0 failures, exit 0, verified on `39f6959`. | Bumping the number was the right immediate call (unblocks CI, hides nothing) — but it is also the failure mode T1 predicts: a call count with no behavioural anchor, corrected by hand after the code moved. | See T1. | S | high

[T12] Low | tests/test_offline_render.cpp:40-60 | Fixed temp names in `temp_directory_path()`. | `ctest -j` can share them. | Rare flake. | `TemporaryFile`. | S | high

[T13] Low | .github/workflows/commit-message-check.yml | Grep rejects any `Co-authored-by:`, including legitimate humans. | Intent is "no AI trailers", enforced as "no trailers". | Real co-authors stripped. | Match AI identities only. | S | high

[T14] Low | tests/support/AllocCounter.h | Used by 4 files; nothing asserts allocation on the callback, restore, failover or file IO. | The only budget test for `MixerEngine::process` is a text pin (L263-329). | A render-path allocation ships undetected. | Add it to app `processBlock` tests. | M | medium

## Measured coverage

| Suite | Cases | Behavioural | Notes |
|---|---|---|---|
| `pluginrack_tests` | 621 | - | 800,007 assertions, 2.8 s, **0 fail** (`39f6959`) |
| `test_underrun_paths.cpp` | 129 | 1 | 128 text pins; 183 `readSource` calls in 102 cases |
| `pluginrack_app_tests` | 10 | 10 | 64 assertions, all pass; `test_staged_commit` (4), `test_parameter_metadata` (4), `test_level_meter` (2); not in the 621 |
| Crash/named-event/scrubber | 14 | mixed | 10 source reads, some behavioural checks |
| Fault plugin modes | 12 | 11 | `hang-load` missing |
| `render_cli` exit paths | 8 | 1 | soak `WILL_FAIL` only |

## Optimisations

[O1] tests/test_underrun_paths.cpp:1-3170 | Delete. 3,170 lines guarding 2 behaviours. | Removes the only failing case and ~40 % of test source. | Nothing a type-level test cannot express. | L

[O2] .github/actions/core-ci/action.yml | Add `--no-tests=error --timeout 300` to the composite `ctest`. | Closes T3. | A genuinely empty filter now fails — intended. | S

[O3] tests/CMakeLists.txt:4 | Split per subsystem. | Build parallelism, per-target warnings. | Boilerplate. | M

[O4] core/src/OfflineRenderer.cpp:22 | Inject `IPluginFactory*` (default null). | Unblocks T2/T6. | One parameter. | S

## Checked and sound

`catch_discover_tests` for the core suite; `TIMEOUT 60/120` on fault and soak tests; `WILL_FAIL` silence test; ASAN options deliberate (`detect_leaks=0` avoids JUCE singleton noise). The `pluginrack_app_tests` target is 10 executed cases / 64 assertions across three files — `test_staged_commit.cpp` (4, added `a6ea128`: staged/wholesale commit and strip-identity reuse), `test_parameter_metadata.cpp` (4: child reply parsing), `test_level_meter.cpp` (2). Run in this pass: all pass. It is the only executed coverage of app code; CI runs it.

## Open questions

- `hang-load` unwired by intent? Should offline render be the PDC oracle?
- App tests off by default locally: build cost, or accident? They are the only executed coverage of the scene commit.
- The red pin is settled (`60187b3` bumped it to 7), so the remaining question is T1: delete
  `test_underrun_paths.cpp` and port the ~12 behaviours, or keep patching call counts. The
  `0d107dc` buffer-negotiation bug is the argument for deleting it.
