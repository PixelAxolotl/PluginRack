#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <string>
#include <thread>
#include <cerrno>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "NamedEvent.h"
#include "PluginIpcLayout.h"

namespace {

#ifdef _WIN32
unsigned long currentPid() { return ::GetCurrentProcessId(); }
constexpr unsigned long kNotFound = ERROR_FILE_NOT_FOUND;
#else
unsigned long currentPid() { return static_cast<unsigned long>(::getpid()); }
constexpr unsigned long kNotFound = ENOENT;
#endif

std::wstring uniqueName(const wchar_t* prefix) {
    static std::atomic<unsigned> counter{0};
    return std::wstring(prefix) + L"-" + std::to_wstring(currentPid()) + L"-"
           + std::to_wstring(++counter);
}

} // namespace

TEST_CASE("a named event wakes a waiter and auto-resets") {
    const auto name = uniqueName(L"PluginRackTest-Event");
    pluginHostIpc::NamedEvent event;
    REQUIRE(event.create(name.c_str()));
    CHECK(event.isOpen());

    CHECK_FALSE(event.wait(0));
    REQUIRE(event.signal());
    CHECK(event.wait(1000));
    // Auto-reset: the signal was consumed by the successful wait.
    CHECK_FALSE(event.wait(0));

    event.close();
    CHECK_FALSE(event.isOpen());
}

TEST_CASE("a signal from the owning handle wakes a second handle") {
    const auto name = uniqueName(L"PluginRackTest-EventPair");
    pluginHostIpc::NamedEvent owner;
    REQUIRE(owner.create(name.c_str()));

    pluginHostIpc::NamedEvent waiter;
    REQUIRE(waiter.open(name.c_str()));

    std::atomic<bool> woke{false};
    std::thread waiting([&] { woke.store(waiter.wait(2000)); });
    owner.signal();
    waiting.join();
    CHECK(woke.load());

    // A pending signal can be discarded before it is consumed.
    REQUIRE(owner.signal());
    REQUIRE(owner.reset());
    CHECK_FALSE(waiter.wait(0));

    owner.close();
    waiter.close();
}

TEST_CASE("an opened handle can signal back to the owner") {
    const auto name = uniqueName(L"PluginRackTest-EventBack");
    pluginHostIpc::NamedEvent owner;
    REQUIRE(owner.create(name.c_str()));

    // The host side opens the response event and signals it; SYNCHRONIZE alone
    // would let the wait succeed but make SetEvent fail with access denied.
    pluginHostIpc::NamedEvent opened;
    REQUIRE(opened.open(name.c_str()));
    REQUIRE(opened.signal());
    CHECK(owner.wait(1000));

    owner.close();
    opened.close();
}

TEST_CASE("opening an event that was never created reports file not found") {
    const auto name = uniqueName(L"PluginRackTest-MissingEvent");
    pluginHostIpc::NamedEvent missing;
    CHECK_FALSE(missing.open(name.c_str()));
    CHECK(missing.error() == kNotFound);
}


// PluginIpcLayout.h is JUCE-free and portable by design, and the packKeyBus
// case below is not Windows-only: keep its include outside the guard so the
// Linux core and sanitizer jobs compile (and cover) it too.
#include "PluginIpcLayout.h"

namespace {

} // namespace

TEST_CASE("submit packs the key bus when the key is complete") {
    // No child process: packKeyBus is the exact logic submitBlock runs on a
    // live shared block, exercised here on a stack block instead.
    pluginHostIpc::SharedAudioBlock block;
    constexpr int kFrames = 64;
    float keyL[kFrames];
    float keyR[kFrames];
    for (int i = 0; i < kFrames; ++i) {
        keyL[i] = 0.25f;
        keyR[i] = -0.5f;
    }
    pluginHostIpc::packKeyBus(block, keyL, keyR, kFrames, kFrames, kFrames);
    CHECK(block.keyChannels == 2u);
    for (int i = 0; i < kFrames; ++i) {
        CHECK(block.key[i * 2] == 0.25f);
        CHECK(block.key[i * 2 + 1] == -0.5f);
    }

    // A missing or short key rides no bus: the child renders main-only.
    pluginHostIpc::SharedAudioBlock noKey;
    pluginHostIpc::packKeyBus(noKey, nullptr, nullptr, 0, kFrames, kFrames);
    CHECK(noKey.keyChannels == 0u);
    pluginHostIpc::SharedAudioBlock shortKey;
    pluginHostIpc::packKeyBus(shortKey, keyL, keyR, kFrames - 1, kFrames, kFrames);
    CHECK(shortKey.keyChannels == 0u);
}

#ifndef _WIN32
#include <sys/wait.h>

// The plugin host is a separate process, so prove the primitives work across a
// fork: the child opens the names the parent created and answers a request.
TEST_CASE("a named event and section carry a request across processes") {
    const auto eventName = uniqueName(L"PluginRackTest-XProcEvent");
    const auto replyName = uniqueName(L"PluginRackTest-XProcReply");
    pluginHostIpc::NamedEvent request;
    pluginHostIpc::NamedEvent reply;
    REQUIRE(request.create(eventName.c_str()));
    REQUIRE(reply.create(replyName.c_str()));

    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        pluginHostIpc::NamedEvent childRequest;
        pluginHostIpc::NamedEvent childReply;
        const bool ok = childRequest.open(eventName.c_str()) && childReply.open(replyName.c_str())
                        && childRequest.wait(5000) && childReply.signal();
        ::_exit(ok ? 0 : 1);
    }

    CHECK(request.signal());
    CHECK(reply.wait(5000));
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
}

TEST_CASE("a second signal before the wait coalesces into one") {
    const auto name = uniqueName(L"PluginRackTest-Coalesce");
    pluginHostIpc::NamedEvent event;
    REQUIRE(event.create(name.c_str()));
    event.signal();
    event.signal();
    CHECK(event.wait(0));
    CHECK_FALSE(event.wait(0));
}
#endif
