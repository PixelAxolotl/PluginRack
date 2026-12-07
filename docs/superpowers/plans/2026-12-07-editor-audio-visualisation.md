# Editor Audio Visualisation Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Feed each shown isolated plugin editor a copy of its insert audio so the plugin's own meters, scopes and reduction displays move again.

**Architecture:** The app's child render path publishes the pre-insert stereo block into a lock-free SPSC ring in the existing UI shared section. A worker thread in the UI host renders that block through the editor-only plugin instance, with a render lock shared with state commands.

**Tech Stack:** C++20, JUCE 9.0.4, VST3 SDK 3.8.1, Catch2, Windows x64/MSVC.

**Spec:** `docs/superpowers/specs/2026-12-07-editor-audio-visualisation-design.md`

## Global Constraints

- The audio callback must stay allocation-free, lock-free and non-blocking; a full ring drops the block.
- `pluginHostIpc::kMaxBlockFrames` is 8192 and `kUiAudioFrames` is 32768.
- The feed exists only while the editor is shown; hide, close, removal and DSP-child failure stop it.
- Send only the first two channels; duplicate mono; do not send MIDI or the external side-chain key.
- Keep the existing 5 s UI-host start deadline and the existing parameter relay.
- A UI-host fault must not stop or delay app audio.
- Builds use `/W4 /WX`; no new warnings.

## Review Focus

- **A closing UI host while the audio thread publishes.** A writer must never touch an unmapped section, and the feed must stop without waiting for the audio callback. Task 1 pins full-ring refusal; Task 2 pins the writer count and close drain.
- **Mono, silent and wider-than-stereo inserts.** Mono must appear on both channels, silence must publish zeros, and a >2-channel source must use its first two channels. Task 2 pins the interleave; Task 3's diagnostic uses a stereo block.
- **Sample-rate or block-size changes and zero formats.** A stale or zero format must not reach `prepareToPlay` every block, and a larger block must re-prepare. Task 3 pins the prepare condition.
- **Hiding the editor.** Native visuals should stop consuming CPU when the bay is hidden, not keep rendering silently. Task 3's diagnostic checks the processed count stops after `hide`.
- **State commands during rendering.** `setStateInformation` and `getStateInformation` must not run while `processBlock` is on the worker. Task 3 pins the shared render lock; the existing fault battery proves crash isolation.

---

### Task 1: Shared audio ring

**Files:**
- Modify: `app/src/PluginIpcLayout.h` (after `kMaxBlockFrames`, and inside `UiSection`)
- Test: `tests/test_plugin_ipc_layout.cpp`

**Interfaces:**
- Consumes: nothing from earlier tasks.
- Produces:
  - `inline constexpr int kUiAudioFrames = kMaxBlockFrames * 4;`
  - `struct UiAudioRing { std::atomic<std::uint32_t> writeFrame{0}; std::atomic<std::uint32_t> readFrame{0}; std::atomic<std::uint64_t> sampleRateBits{0}; std::atomic<int> blockSize{0}; float samples[kUiAudioFrames * 2] = {}; };`
  - `bool uiAudioWrite(UiAudioRing& ring, const float* interleaved, int frames, double sampleRate, int blockSize) noexcept;`
  - `int uiAudioRead(UiAudioRing& ring, float* interleaved, int maxFrames, double& sampleRate, int& blockSize) noexcept;`
  - `int uiAudioAvailable(const UiAudioRing& ring) noexcept;`
  - `UiSection::audio` and `UiSection::audioBlocksProcessed`.

- [ ] **Step 1: Write the failing ring tests**

Add to `tests/test_plugin_ipc_layout.cpp`:

```cpp
TEST_CASE("ui audio ring round-trips blocks and format") {
    UiAudioRing ring;
    const float input[8] = {0.1f, -0.1f, 0.2f, -0.2f, 0.3f, -0.3f, 0.4f, -0.4f};
    REQUIRE(uiAudioWrite(ring, input, 4, 48000.0, 512));
    CHECK(uiAudioAvailable(ring) == 4);

    float output[8] = {};
    double rate = 0.0;
    int block = 0;
    CHECK(uiAudioRead(ring, output, 8, rate, block) == 4);
    CHECK(rate == 48000.0);
    CHECK(block == 512);
    for (int i = 0; i < 8; ++i) CHECK(output[i] == input[i]);
    CHECK(uiAudioAvailable(ring) == 0);
}

TEST_CASE("ui audio ring wraps a block across the end") {
    UiAudioRing ring;
    double rate = 0.0;
    int block = 0;
    std::vector<float> silence(kUiAudioFrames * 2, 0.0f);
    REQUIRE(uiAudioWrite(ring, silence.data(), kUiAudioFrames - 2, 44100.0, 256));
    REQUIRE(uiAudioRead(ring, silence.data(), kUiAudioFrames - 2, rate, block)
            == kUiAudioFrames - 2);

    const float tail[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    REQUIRE(uiAudioWrite(ring, tail, 4, 44100.0, 256));
    float output[8] = {};
    REQUIRE(uiAudioRead(ring, output, 8, rate, block) == 4);
    for (int i = 0; i < 8; ++i) CHECK(output[i] == tail[i]);
}

TEST_CASE("ui audio ring refuses a full block without partial writes") {
    UiAudioRing ring;
    std::vector<float> block(kUiAudioFrames * 2, 1.0f);
    REQUIRE(uiAudioWrite(ring, block.data(), kUiAudioFrames, 48000.0, 512));
    const auto before = ring.writeFrame.load();
    const float extra[2] = {9.0f, 9.0f};
    CHECK_FALSE(uiAudioWrite(ring, extra, 1, 48000.0, 512));
    CHECK(ring.writeFrame.load() == before);
}
```

- [ ] **Step 2: Run the tests to verify they fail**

Run:

```powershell
build\ci\tests\pluginrack_tests.exe "ui audio ring*"
```

Expected: FAIL to compile because `UiAudioRing` and the functions do not exist.

- [ ] **Step 3: Add the ring and functions**

In `app/src/PluginIpcLayout.h`, add `kUiAudioFrames` and `UiAudioRing` after `kMaxBlockFrames`. Add `UiAudioRing audio;` and `std::atomic<std::uint64_t> audioBlocksProcessed{0};` to `UiSection` before `payload`.

Implement the three functions in the same header. `kUiAudioFrames` is a power of two; mask indices with `kUiAudioFrames - 1`. The writer must:

- return false for `frames <= 0`, a null pointer, or fewer than `frames` free;
- store `sampleRateBits` with `std::bit_cast<std::uint64_t>(sampleRate)` and `blockSize` before publishing `writeFrame`;
- write with two `memcpy` calls for the wrap, then store `writeFrame` with release ordering.

The reader must:

- load `writeFrame` with acquire and `readFrame` relaxed;
- copy at most `maxFrames` and never more than available;
- write `sampleRate`/`blockSize` from the atomics;
- publish `readFrame` with release ordering.

- [ ] **Step 4: Run the tests to verify they pass**

Run:

```powershell
build\ci\tests\pluginrack_tests.exe "ui audio ring*"
```

Expected: 3 test cases pass.

- [ ] **Step 5: Commit**

```powershell
git add app/src/PluginIpcLayout.h tests/test_plugin_ipc_layout.cpp
git commit -m "feat(ipc): add the editor audio ring"
```

---

### Task 2: App publish path and stable client

**Files:**
- Modify: `app/src/PluginUiHostClient.h`, `app/src/PluginUiHostClient.cpp`
- Modify: `app/src/PluginHost.h`, `app/src/PluginHost.cpp`
- Test: `tests/test_underrun_paths.cpp`

**Interfaces:**
- Consumes: `UiAudioRing`, `uiAudioWrite`, `kUiAudioFrames`, `kMaxBlockFrames` from Task 1.
- Produces:
  - `void PluginUiHostClient::publishAudio(const juce::AudioBuffer<float>& buffer, int frames, double sampleRate, int blockSize) noexcept;`
  - `std::uint64_t PluginUiHostClient::audioBlocksProcessed() const noexcept;`
  - `PluginHost::uiAudioClient_` as `std::atomic<PluginUiHostClient*>`.
  - `PluginHost` keeps one `PluginUiHostClient` for the slot lifetime; `stopUiHost()` closes it but does not destroy it.

- [ ] **Step 1: Write the failing source pins**

Add to `tests/test_underrun_paths.cpp`:

```cpp
TEST_CASE("the child render tap publishes before submitBlock") {
    const auto source = readSource("app/src/PluginHost.cpp");
    const auto body = functionBody(source,
        "void PluginHost::processBlock(juce::AudioBuffer<float>& buffer, bool bypassed,");
    const auto tap = body.find("publishAudio(childScratch_");
    REQUIRE(tap != std::string::npos);
    CHECK(tap < body.find("submitBlock("));
}

TEST_CASE("the ui host client survives stopUiHost") {
    const auto source = readSource("app/src/PluginHost.cpp");
    const auto stop = functionBody(source, "void PluginHost::stopUiHost()");
    CHECK_FALSE(contains(stop, "std::move(uiClient_)"));
    CHECK(contains(stop, "uiClient_->close()"));
}

TEST_CASE("the ui host client gates and drains audio writers") {
    const auto source = readSource("app/src/PluginUiHostClient.cpp");
    CHECK(contains(source, "audioOpen_.load"));
    CHECK(contains(source, "audioWriters_.fetch_add"));
    CHECK(contains(source, "audioWriters_.fetch_sub"));
    CHECK(contains(source, "uiAudioWrite"));
}
```

- [ ] **Step 2: Run the tests to verify they fail**

Run:

```powershell
build\ci\tests\pluginrack_tests.exe "the child render tap*" "the ui host client*"
```

Expected: FAIL on the missing call and `std::move(uiClient_)`.

- [ ] **Step 3: Add the client API and the tap**

In `PluginUiHostClient.h`, add the two public methods and private members:

```cpp
std::atomic<bool> audioOpen_{false};
std::atomic<int> audioWriters_{0};
std::array<float, pluginHostIpc::kMaxBlockFrames * 2> audioScratch_{};
```

Implement `publishAudio` in `PluginUiHostClient.cpp`:

- return immediately unless `audioOpen_` is true;
- increment `audioWriters_` with acquire/release, recheck `audioOpen_`, and decrement on the closed path;
- clamp `frames` to `kMaxBlockFrames`;
- interleave channel 0 and channel 1 (duplicate channel 0 when mono) into `audioScratch_`;
- call `uiAudioWrite` on `uiSection`'s `UiSection::audio` with the session rate and block size;
- decrement `audioWriters_` and return; never allocate.

`audioBlocksProcessed()` returns the section counter, or 0 when the section is not mapped.

In `PluginUiHostClient::show()`, set `audioOpen_` only after `uiCall(UiOp::show)` succeeds. In `hide()` and at the start of `close()`, store false before the command. In `close()`, wait for `audioWriters_` to reach zero (1 ms sleeps, at most 50 ms) before teardown.

In `PluginHost.h`, add `std::atomic<PluginUiHostClient*> uiAudioClient_{nullptr};`. In `startUiHost`, create `uiClient_` only when null, call `start` on it, keep it after success, and store its address in `uiAudioClient_`. In `stopUiHost`, call `uiClient_->close()` without moving or destroying the unique pointer. In `timerCallback`, if `uiClient_ != nullptr && !uiClient_->isAlive()`, call `stopUiHost()`.

In `PluginHost::processBlock`, after the `childScratch_` copy loop and before the `hasKey`/`submitBlock` block, add:

```cpp
if (auto* client = uiAudioClient_.load(std::memory_order_acquire))
    client->publishAudio(childScratch_, frames,
                         playSampleRate_.load(std::memory_order_relaxed),
                         playBufferSize_.load(std::memory_order_relaxed));
```

The in-process path must not publish.

- [ ] **Step 4: Run the tests to verify they pass**

Run:

```powershell
build\ci\tests\pluginrack_tests.exe "the child render tap*" "the ui host client*"
```

Expected: 3 test cases pass. Then build the app:

```powershell
cmake --build build/dev --target pluginrack_app --config Release
```

Expected: the app builds with `/W4 /WX` and no new warnings.

- [ ] **Step 5: Commit**

```powershell
git add app/src/PluginUiHostClient.h app/src/PluginUiHostClient.cpp app/src/PluginHost.h app/src/PluginHost.cpp tests/test_underrun_paths.cpp
git commit -m "feat(ui): publish insert audio to the isolated editor"
```

---

### Task 3: UI-host render worker and diagnostic

**Files:**
- Modify: `app/src/PluginUiHost.cpp`
- Modify: `app/src/Main.cpp`
- Modify: `app/CMakeLists.txt`
- Test: `tests/test_underrun_paths.cpp`

**Interfaces:**
- Consumes: `uiAudioRead`, `audioBlocksProcessed`, `PluginUiHostClient::publishAudio` and `audioBlocksProcessed()` from Tasks 1–2.
- Produces:
  - an internal `UiAudioWorker : juce::Thread` in `PluginUiHost.cpp`;
  - `UiHostState::renderLock`;
  - diagnostic switch `--test-ui-host-audio <bundle>`;
  - CTest `pluginrack_ui_host_audio`.

- [ ] **Step 1: Write the failing source pins**

Add to `tests/test_underrun_paths.cpp`:

```cpp
TEST_CASE("the ui host render worker locks state commands") {
    const auto source = readSource("app/src/PluginUiHost.cpp");
    CHECK(contains(source, "class UiAudioWorker"));
    CHECK(contains(source, "state.renderLock"));
    CHECK(contains(source, "uiAudioRead"));
    CHECK(contains(source, "audioBlocksProcessed"));
    const auto body = functionBody(source, "void serviceUiCommand(UiHostState& state)");
    CHECK(contains(body, "case pluginHostIpc::UiOp::setState"));
    CHECK(contains(body, "ScopedLock lock(state.renderLock)"));
}

TEST_CASE("the ui host re-prepares only when the format grows") {
    const auto source = readSource("app/src/PluginUiHost.cpp");
    CHECK(contains(source, "rate != preparedRate"));
    CHECK(contains(source, "blockSize > preparedBlockSize"));
}
```

- [ ] **Step 2: Run the tests to verify they fail**

Run:

```powershell
cmake --build build/ci --target pluginrack_tests --config Release
build\ci\tests\pluginrack_tests.exe "the ui host render worker*" "the ui host re-prepares*"
```

Expected: FAIL on the missing worker and lock.

- [ ] **Step 3: Implement the worker and the lock**

In `PluginUiHost.cpp`, add `<array>` and `<cstring>` if needed. Add `juce::CriticalSection renderLock;` to `UiHostState` and a `UiAudioWorker` class in the anonymous namespace:

- constructor takes `UiHostState&`;
- owns a `juce::AudioBuffer<float> block{2, pluginHostIpc::kMaxBlockFrames}` and a `juce::MidiBuffer midi`;
- `run()` loops until `threadShouldExit()`:
  - call `uiAudioRead(state_.ui->audio, interleaved.data(), kMaxBlockFrames, rate, blockSize)`;
  - on 0 frames, `wait(2)` and continue;
  - ignore a non-positive rate or block size;
  - lock `state_.renderLock`;
  - call `prepareToPlay(rate, blockSize)` only when `rate != preparedRate` or `blockSize > preparedBlockSize`, then update the cached pair;
  - deinterleave into `block`, make a view for the actual frame count, call `processBlock(view, midi)`, and increment `state_.ui->audioBlocksProcessed` with release ordering.

In `serviceUiCommand`, lock `state.renderLock` around the `setState` and `getState` plugin calls. Start the worker after the parameter listener is attached and before `UiCommandTimer` starts; stop and join it after the dispatch loop and before removing parameter listeners or resetting the editor.

- [ ] **Step 4: Add the audio diagnostic**

In `Main.cpp`, add `--test-ui-host-audio` to `headlessSwitches`, the diagnostics allow-list and the argument guard. Add a branch after `--test-ui-host-param` that:

- creates a hidden `STATIC` parent window;
- constructs `PluginUiHostClient`, calls `start(file, 0, {}, {}, nullptr, 20000, error)`;
- publishes ten 512-frame stereo blocks before `show` and checks `audioBlocksProcessed()` stays 0;
- calls `show(parent, 0, 0, 64, 64, error)`;
- publishes ten more blocks with a 48 kHz sine and waits up to 5 s for `audioBlocksProcessed() > 0`;
- calls `hide`, waits 100 ms, snapshots the count, publishes ten more blocks, waits 100 ms, and requires the count unchanged;
- closes the client, destroys the window, and exits 0 only when every check passed.

Add to `app/CMakeLists.txt` beside the existing UI host tests:

```cmake
add_test(NAME pluginrack_ui_host_audio
         COMMAND ${CMAKE_COMMAND} -E env
                 PLUGINRACK_ENABLE_DIAGNOSTICS=1
                 $<TARGET_FILE:pluginrack_app>
                 --test-ui-host-audio "${fault_plugin_bundle}")
set_tests_properties(pluginrack_ui_host_audio
                     PROPERTIES TIMEOUT 60 LABELS "fault-containment")
```

- [ ] **Step 5: Run the source tests**

Run:

```powershell
build\ci\tests\pluginrack_tests.exe "the ui host*"
```

Expected: all worker, prepare and lock pins pass.

- [ ] **Step 6: Build and run the audio diagnostic**

Run:

```powershell
cmake --build build/dev --target pluginrack_app --config Release
ctest --test-dir build/dev -R "pluginrack_ui_host_audio|pluginrack_ui_host_embed|pluginrack_ui_host_param|pluginrack_ui_host_fault" --output-on-failure
```

Expected: `pluginrack_ui_host_audio` passes; embed, parameter and fault tests stay green.

- [ ] **Step 7: Commit**

```powershell
git add app/src/PluginUiHost.cpp app/src/Main.cpp app/CMakeLists.txt tests/test_underrun_paths.cpp
git commit -m "feat(ui): render editor visuals from insert audio"
```

---

### Task 4: Documentation, counts and full verification

**Files:**
- Modify: `README.md`
- Test: full `build/ci` and `build/dev` suites

**Interfaces:**
- Consumes: everything from Tasks 1–3.
- Produces: user-facing documentation and the final green counts.

- [ ] **Step 1: Document the feed**

Add a short README subsection under the isolated editor section:

- the editor receives a copy of the insert's pre-plugin stereo audio while shown;
- hidden/closed editors stop the feed;
- meters and scopes are indicative, not sample-accurate monitoring;
- mono is duplicated, MIDI and side-chain keys are not sent;
- a full ring drops visual frames rather than delaying audio.

Update the test counts and ctest count with the actual output from Step 2.

- [ ] **Step 2: Run the full suites**

Run:

```powershell
cmake --build build/ci --target pluginrack_tests --config Release
ctest --test-dir build/ci --output-on-failure
cmake --build build/dev --target pluginrack_app_tests pluginrack_app --config Release
ctest --test-dir build/dev --output-on-failure
```

Expected: both suites pass with no failures and no new warnings.

- [ ] **Step 3: Real plugin check**

Run the app, open the Waveform Compressor and True Panner editors, play signal through their inserts, and confirm their meters/scopes move. Switch tabs or hide the rack and confirm the visuals stop. Record the result in the task report rather than the plan.

- [ ] **Step 4: Commit**

```powershell
git add README.md
git commit -m "docs: describe the isolated editor audio feed"
```

---

## Completion Gate

- `build/ci` and `build/dev` both pass.
- `pluginrack_ui_host_audio`, embed, parameter and fault tests pass.
- A real Waveform Compressor editor shows moving visuals.
- Hiding the editor stops the feed.
- No app audio change when the UI host is killed.
- The exe is rebuilt and copied to the project root only after the user asks for the binary update.
