// Task 6 port of the buffer-restart pins. The two applyBufferSize bodies in
// app/src/DeviceStream.cpp share one verdict helper: the driver must report
// exactly the requested size, or the caller's full-open path takes over.
// A driver that silently keeps the running size (actual == the old current,
// requested == something else) must NOT be claimed as success.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "AudioEngine.h"
#include "DeviceNames.h"
#include "DeviceStream.h"

#include <atomic>
#include <thread>

TEST_CASE("an in-place buffer restart is refused unless the driver reports the requested size") {
    // Accepted: the driver reports exactly what was asked.
    CHECK_FALSE(bufferRestartNeedsFullOpen(256, 256));
    CHECK_FALSE(bufferRestartNeedsFullOpen(128, 128));
    // The 0d107dc regression: the driver silently kept the running size, and
    // the old shortcut read that as success. Both cases need the full open.
    CHECK(bufferRestartNeedsFullOpen(128, 256));
    CHECK(bufferRestartNeedsFullOpen(256, 128));
    CHECK(bufferRestartNeedsFullOpen(480, 0));
}

TEST_CASE("applyBufferSize guards reject bad sizes and missing devices") {
    InputCapture capture;
    CHECK(capture.applyBufferSize(0) == "Invalid buffer size.");
    CHECK(capture.applyBufferSize(-64) == "Invalid buffer size.");
    CHECK(capture.applyBufferSize(128) == "No input device is open.");

    OutputPlayback playback;
    CHECK(playback.applyBufferSize(0) == "Invalid buffer size.");
    CHECK(playback.applyBufferSize(-64) == "Invalid buffer size.");
    CHECK(playback.applyBufferSize(128) == "No output device is open.");
}

TEST_CASE("input and output buffer sizes are independently configurable") {
    // The production path is the whole DeviceSettings unit; the per-buffer
    // setters were test-only wrappers around it.
    AudioEngine engine;
    auto settings = engine.getDeviceSettings();
    settings.inputBuffer = 128;
    settings.outputBuffer = 512;
    engine.applyDeviceSettings(settings);
    const auto applied = engine.getDeviceSettings();
    CHECK(applied.inputBuffer == 128);
    CHECK(applied.outputBuffer == 512);
}

TEST_CASE("applyBufferSize reports a driver that keeps the old size") {
    // The 0d107dc call-site shape: shrink from 480 to 256, the stub driver
    // silently keeps 480. Both bodies must reach bufferRestartNeedsFullOpen
    // and take the refusal path, not claim success.
    InputCapture capture;
    capture.setTestDriverStub(TestDriverStub{480, 480});
    CHECK(capture.applyBufferSize(256) == "The device kept its current buffer size.");

    OutputPlayback playback;
    playback.setTestDriverStub(TestDriverStub{480, 480});
    CHECK(playback.applyBufferSize(256) == "The device kept its current buffer size.");
}

TEST_CASE("applyBufferSize accepts a driver that reports the new size") {
    InputCapture capture;
    capture.setTestDriverStub(TestDriverStub{480, 256});
    CHECK(capture.applyBufferSize(256).isEmpty());

    OutputPlayback playback;
    playback.setTestDriverStub(TestDriverStub{480, 256});
    CHECK(playback.applyBufferSize(256).isEmpty());
}

TEST_CASE("an in-place output buffer restart keeps the live playback in its slot") {
    const juce::String device = systemDefaultDeviceName();
    auto playback = std::make_shared<OutputPlayback>();
    playback->setTestOpenState(48000.0, 512, 2, 0);

    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    TestDriverStub stub;
    stub.current = 512;
    stub.afterRestart = 256;
    stub.onRestart = [&] {
        entered.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) juce::Thread::sleep(1);
    };
    playback->setTestDriverStub(stub);

    AudioEngine engine;
    REQUIRE(engine.getOutputs().size() >= 1);
    const std::uint32_t outputId = engine.getOutputs().front()->id;
    REQUIRE(engine.installTestOutputPlayback(outputId, playback, device, 256));
    const auto droppedBefore = playback->getOutputDroppedFrames();

    juce::String error;
    std::thread worker([&] { error = engine.setOutputDevice(outputId, device); });
    for (int i = 0; i < 5000 && !entered.load(std::memory_order_acquire); ++i)
        juce::Thread::sleep(1);
    if (!entered.load(std::memory_order_acquire)) {
        release.store(true, std::memory_order_release);
        worker.join();
        FAIL("buffer restart did not enter applyBufferSize");
    }

    // The slot keeps sharing ownership of the live stream while the restart
    // blocks, and render() still pushes through it.
    CHECK(engine.getOutputs().front()->output.get() == playback.get());
    CHECK(playback.use_count() >= 2);
    engine.render(256);
    CHECK(playback->getOutputDroppedFrames() > droppedBefore);

    release.store(true, std::memory_order_release);
    worker.join();
    CHECK(error.isEmpty());
    CHECK(engine.getOutputs().front()->output.get() == playback.get());
    CHECK(playback->getBufferSize() == 256);
}
