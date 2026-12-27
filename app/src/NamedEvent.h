#pragma once

// Named auto-reset event for waking the plugin host's audio loop.
//
// The host used to poll its shared audio block with Thread::sleep(1). That
// sleep is a 1 ms timeout, so it is bounded by the system timer tick. Windows
// 11 ignores a background/occluded process's timer-resolution request, which
// drops that tick to 15.6 ms and makes every host block miss the audio
// callback's budget. A signalled event wakes the waiter immediately and does
// not depend on the timer tick at all.
//
// Like NamedSection, this is deliberately free of JUCE so it can be covered by
// the core test binary.

#include <cstddef>

#ifdef _WIN32
// Never let windows.h define the min/max macros: this header is included by
// app headers that also pull in core headers using std::max. Define before the
// include so the macro is never created in the first place.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace pluginHostIpc {

class NamedEvent {
public:
    NamedEvent() = default;
    ~NamedEvent() { close(); }

    NamedEvent(const NamedEvent&) = delete;
    NamedEvent& operator=(const NamedEvent&) = delete;

    // Creates the event (or opens it when the name already exists) and starts
    // it unsignalled. The caller must keep this object alive for as long as
    // the host needs to open the name.
    bool create(const wchar_t* name) {
        close();
        event = ::CreateEventW(nullptr, FALSE, FALSE, name);
        lastError = ::GetLastError();
        if (event == nullptr) return false;
        ::ResetEvent(event);
        return true;
    }

    // Opens an existing event by name. The host both waits (SYNCHRONIZE) and
    // signals (EVENT_MODIFY_STATE) on these handles.
    bool open(const wchar_t* name) {
        close();
        event = ::OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
        lastError = ::GetLastError();
        return event != nullptr;
    }

    bool isOpen() const { return event != nullptr; }

    // Raw handle, for callers that must wait on several events at once
    // (WaitForMultipleObjects) instead of polling one at a time.
    HANDLE nativeHandle() const { return event; }

    bool signal() const { return event != nullptr && ::SetEvent(event) != FALSE; }
    bool reset() const { return event != nullptr && ::ResetEvent(event) != FALSE; }

    // Waits for a signal for up to timeoutMs. Returns true when the wait was
    // satisfied (auto-reset then clears the signal), false on timeout or when
    // this object does not own a valid handle. A signal wakes the waiter
    // immediately; it is never delayed to the next system timer tick.
    bool wait(unsigned long timeoutMs) const {
        return event != nullptr && ::WaitForSingleObject(event, timeoutMs) == WAIT_OBJECT_0;
    }

    unsigned long error() const { return lastError; }

    void close() {
        if (event != nullptr) {
            ::CloseHandle(event);
            event = nullptr;
        }
    }

private:
    HANDLE event = nullptr;
    unsigned long lastError = 0;
};

} // namespace pluginHostIpc

#else // !_WIN32
// POSIX: a named, auto-reset, cross-process event built on a named semaphore
// capped at one token. signal() posts only when no token is pending (so a
// second signal before a wait coalesces, as SetEvent does), wait() consumes the
// token with a monotonic-clock timeout, and the creating handle unlinks the
// name when it closes, mirroring "the name lives while the creator's handle
// does". futex-backed on Linux, so a signal wakes the waiter immediately.
#include "PosixIpcName.h"

#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <semaphore.h>
#include <string>

namespace pluginHostIpc {

class NamedEvent {
public:
    NamedEvent() = default;
    ~NamedEvent() { close(); }

    NamedEvent(const NamedEvent&) = delete;
    NamedEvent& operator=(const NamedEvent&) = delete;

    bool create(const wchar_t* name) {
        close();
        path_ = posixIpcName(name, "ev");
        ::sem_unlink(path_.c_str()); // drop a stale object from a killed owner
        sem_ = ::sem_open(path_.c_str(), O_CREAT | O_EXCL, 0600, 0u);
        lastError = sem_ == SEM_FAILED ? static_cast<unsigned long>(errno) : 0ul;
        if (sem_ == SEM_FAILED) {
            sem_ = nullptr;
            return false;
        }
        owner_ = true;
        reset(); // starts unsignalled
        return true;
    }

    bool open(const wchar_t* name) {
        close();
        path_ = posixIpcName(name, "ev");
        sem_ = ::sem_open(path_.c_str(), 0);
        lastError = sem_ == SEM_FAILED ? static_cast<unsigned long>(errno) : 0ul;
        if (sem_ == SEM_FAILED) {
            sem_ = nullptr;
            return false;
        }
        return true;
    }

    bool isOpen() const { return sem_ != nullptr; }

    bool signal() const {
        if (sem_ == nullptr) return false;
        int pending = 0;
        if (::sem_getvalue(sem_, &pending) != 0) return false;
        if (pending > 0) return true; // already signalled: coalesce
        return ::sem_post(sem_) == 0;
    }

    bool reset() const {
        if (sem_ == nullptr) return false;
        while (::sem_trywait(sem_) == 0) {
        }
        return true;
    }

    bool wait(unsigned long timeoutMs) const {
        if (sem_ == nullptr) return false;
        if (timeoutMs == 0) return ::sem_trywait(sem_) == 0;
        timespec deadline{};
        ::clock_gettime(CLOCK_MONOTONIC, &deadline);
        // 0xFFFFFFFF is Windows' INFINITE; clamp so the arithmetic cannot overflow.
        const unsigned long long ms = timeoutMs == 0xFFFFFFFFul ? 3153600000000ull : timeoutMs;
        deadline.tv_sec += static_cast<time_t>(ms / 1000ull);
        deadline.tv_nsec += static_cast<long>((ms % 1000ull) * 1000000ull);
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
        for (;;) {
            if (::sem_clockwait(sem_, CLOCK_MONOTONIC, &deadline) == 0) return true;
            if (errno != EINTR) return false;
        }
    }

    unsigned long error() const { return lastError; }

    void close() {
        if (sem_ != nullptr) {
            ::sem_close(sem_);
            sem_ = nullptr;
            if (owner_) ::sem_unlink(path_.c_str());
        }
        owner_ = false;
    }

private:
    sem_t* sem_ = nullptr;
    bool owner_ = false;
    std::string path_;
    unsigned long lastError = 0;
};

} // namespace pluginHostIpc

#endif // _WIN32
