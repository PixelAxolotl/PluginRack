// Arbitration between a supervisor cancelling one device open and the probe
// winning the right to install it. Kept free of JUCE so the race can be
// exercised in the core test binary.
//
// The probe wins beginInstall() immediately before its first destructive step.
// Once it has, the supervisor cannot cancel and must join it. cancel() and
// beginInstall() are one CAS on the same state, so exactly one of them wins:
// a cancelled probe never reaches a routing mutation, and a probe past the gate
// is never abandoned.
#pragma once

#include <atomic>
#include <cstdint>

namespace pluginrack {

class DeviceOpenGate {
public:
    enum class State : std::uint8_t { Running, Cancelled, Installing, Done, Failed };

    bool cancel() noexcept {
        auto expected = State::Running;
        if (!state_.compare_exchange_strong(expected, State::Cancelled))
            return false;
        timedOut_.store(true, std::memory_order_release);
        return true;
    }

    bool beginInstall() noexcept {
        auto expected = State::Running;
        return state_.compare_exchange_strong(expected, State::Installing);
    }

    void finish() noexcept {
        // Only a live install can complete; never overwrite a cancellation or
        // a refusal.
        auto expected = state_.load(std::memory_order_acquire);
        while (expected == State::Running || expected == State::Installing) {
            if (state_.compare_exchange_weak(expected, State::Done))
                return;
        }
    }

    // A refusal is terminal too, but never overwrites a cancellation.
    void fail() noexcept {
        auto expected = state_.load(std::memory_order_acquire);
        while (expected == State::Running || expected == State::Installing) {
            if (state_.compare_exchange_weak(expected, State::Failed))
                return;
        }
    }

    // The probe's own bounded driver call gave up: report a timeout even
    // though the supervisor still joined it normally.
    void markTimedOut() noexcept { timedOut_.store(true, std::memory_order_release); }
    bool timedOut() const noexcept { return timedOut_.load(std::memory_order_acquire); }
    State state() const noexcept { return state_.load(std::memory_order_acquire); }

private:
    std::atomic<State> state_{State::Running};
    std::atomic<bool> timedOut_{false};
};

} // namespace pluginrack
