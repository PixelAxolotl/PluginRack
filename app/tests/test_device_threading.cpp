// Task 6 port of the device-teardown threading pin (L1758, worker-close
// half). Streams close through runOnMessageThreadAndWait, which runs the
// work in place when there is no message loop to hand it to (unit tests,
// headless tools, shutdown): a device worker closing its stream from any
// thread must finish instead of hanging on a queue nobody pumps.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "DeviceStream.h"

#include <chrono>
#include <future>
#include <thread>

namespace {

template <typename Fn>
bool closesPromptly(Fn&& fn) {
    auto done = std::async(std::launch::async, std::forward<Fn>(fn));
    return done.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
}

} // namespace

TEST_CASE("a stream's device manager scans no backend until the opener picks one") {
    // JUCE's own manager registers and scans all of them, ASIO included, which
    // made every single open wait about a second.
    StreamDeviceManager manager;
    CHECK(manager.getAvailableDeviceTypes().isEmpty());
}

TEST_CASE("device teardown runs on the caller thread without a message loop") {
    // No message manager exists in this binary, so the marshal runs in place
    // on whichever thread calls it. The watchdog turns a regression (a wait
    // on a queue nobody pumps) into a failure instead of a hung suite.
    std::atomic<bool> firstDone{false};
    std::thread::id ranOn;
    std::thread worker([&] {
        DeviceThreading::runOnMessageThreadAndWait(
            [&] { ranOn = std::this_thread::get_id(); });
        firstDone.store(true);
    });
    const auto workerId = worker.get_id();
    worker.detach();
    for (int i = 0; i < 100 && !firstDone.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(firstDone.load());
    CHECK(ranOn == workerId);

    // While the message thread is joining a device worker, queued closes run
    // in place too instead of deadlocking on a thread that is not pumping.
    DeviceThreading::setMessageThreadJoining(true);
    std::atomic<bool> joiningDone{false};
    std::thread::id joiningRanOn;
    std::thread joiningWorker([&] {
        DeviceThreading::runOnMessageThreadAndWait(
            [&] { joiningRanOn = std::this_thread::get_id(); });
        joiningDone.store(true);
    });
    const auto joiningWorkerId = joiningWorker.get_id();
    joiningWorker.detach();
    for (int i = 0; i < 100 && !joiningDone.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    DeviceThreading::setMessageThreadJoining(false);
    CHECK(joiningDone.load());
    CHECK(joiningRanOn == joiningWorkerId);

    // Both stream closes complete from a worker thread with no devices open.
    CHECK(closesPromptly([] {
        InputCapture capture;
        capture.close();
        CHECK(capture.getDeviceBufferSize() == 0);
    }));
    CHECK(closesPromptly([] {
        OutputPlayback playback;
        playback.close();
        CHECK(playback.getFillFrames() == 0);
    }));
}

TEST_CASE("stream managers can come and go at the same time on several threads") {
    // JUCE keeps one unguarded list of all device managers, meant for the message
    // thread. Streams are opened and closed on workers, often several at once.
    std::atomic<bool> go{false};
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i)
        workers.emplace_back([&] {
            while (!go) std::this_thread::yield();
            for (int n = 0; n < 2000; ++n) StreamDeviceManager manager;
        });
    go = true;
    for (auto& worker : workers) worker.join();
    SUCCEED();
}
