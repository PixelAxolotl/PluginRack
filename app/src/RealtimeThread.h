#pragma once

#include <JuceHeader.h>

#if JUCE_WINDOWS
#include <windows.h>
#include <avrt.h>
#include <mmsystem.h>
#include <atomic>
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "winmm.lib")
#endif

namespace realtime {

// Registers the calling thread with MMCSS ("Pro Audio"). Audio device callbacks
// run on driver threads the OS does not prioritise for real-time work, so the
// scheduler can preempt them mid-block; MMCSS gives them the same protection a
// DAW asks for. Registration is per thread, once, and undone at thread exit.
//
// This is deliberately not a scoped per-callback object: AvSetMmThreadCharacteristics
// is a kernel call, and the clock callback can run hundreds of times a second.
inline void registerProAudioThread() {
#if JUCE_WINDOWS
    struct Registration {
        HANDLE handle = nullptr;
        Registration() {
            DWORD taskIndex = 0;
            handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        }
        ~Registration() {
            if (handle != nullptr) AvRevertMmThreadCharacteristics(handle);
        }
        Registration(const Registration&) = delete;
        Registration& operator=(const Registration&) = delete;
    };
    thread_local Registration registration;
    juce::ignoreUnused(registration);
#endif
}

// Opts this process out of Windows 11 EcoQoS (execution-speed throttling and
// background timer-resolution throttling) and raises normal priority to high.
// Windowless child-DSP processes are otherwise classified as background work
// and parked/throttled while the parent's Pro Audio thread waits on them.
inline void disableProcessPowerThrottling() {
#if JUCE_WINDOWS
    static std::atomic<bool> applied{false};
    if (applied.exchange(true, std::memory_order_relaxed)) return;

    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
#ifdef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
    state.ControlMask |= PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
#endif
    state.StateMask = 0;
    ::SetProcessInformation(::GetCurrentProcess(), ProcessPowerThrottling,
                            &state, sizeof(state));

    const DWORD priority = ::GetPriorityClass(::GetCurrentProcess());
    if (priority == NORMAL_PRIORITY_CLASS || priority == BELOW_NORMAL_PRIORITY_CLASS
        || priority == IDLE_PRIORITY_CLASS) {
        ::SetPriorityClass(::GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    }
#endif
}

// Requests 1 ms Windows wait-timer granularity for the life of this process so
// bounded WaitForSingleObject IPC timeouts do not stall for a 15.6 ms tick.
inline void requestHighResolutionTimer() {
#if JUCE_WINDOWS
    struct TimerGuard {
        bool active = false;
        TimerGuard() { active = (::timeBeginPeriod(1) == TIMERR_NOERROR); }
        ~TimerGuard() {
            if (active) ::timeEndPeriod(1);
        }
        TimerGuard(const TimerGuard&) = delete;
        TimerGuard& operator=(const TimerGuard&) = delete;
    };
    static TimerGuard guard;
    juce::ignoreUnused(guard);
#endif
}

} // namespace realtime
