#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <string>
#include <thread>

#ifdef _WIN32

#include "NamedEvent.h"
#include "PluginIpcLayout.h"

namespace {

std::wstring uniqueName(const wchar_t* prefix) {
    static std::atomic<unsigned> counter{0};
    return std::wstring(prefix) + L"-" + std::to_wstring(::GetCurrentProcessId()) + L"-"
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
    CHECK(missing.error() == ERROR_FILE_NOT_FOUND);
}

#endif // _WIN32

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
