#pragma once

#include <JuceHeader.h>

#include <functional>
#include <utility>

// Reads the disk on a thread of its own, one read at a time, so that a slow disk
// or a network folder does not hold up the window. The owner works with what the
// last finished read found. A job that loops has to stop on
// juce::Thread::currentThreadShouldExit(), or closing waits for it.
template <typename Result>
class DiskScan final : private juce::Thread {
public:
    DiskScan() : juce::Thread("Disk scan") {}
    ~DiskScan() override { stopThread(5000); }

    // Starts `job` unless a read is still running, and then waits up to `waitMs`
    // so that a quick disk answers at once.
    bool start(std::function<Result()> job, int waitMs = 30) {
        if (isThreadRunning()) return false;
        read = std::move(job);
        startThread();
        waitForThreadToExit(waitMs);
        return true;
    }

    Result last() const {
        const juce::ScopedLock lock(resultLock);
        return result;
    }

private:
    void run() override {
        try {
            auto found = read();
            const juce::ScopedLock lock(resultLock);
            result = std::move(found);
        } catch (...) {
            // A bad entry keeps the last list.
        }
    }

    std::function<Result()> read;
    juce::CriticalSection resultLock;
    Result result{};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(DiskScan)
};
