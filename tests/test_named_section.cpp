#include <catch2/catch_test_macros.hpp>

#include "NamedSection.h"

#include <atomic>
#include <string>
#include <cerrno>
#ifndef _WIN32
#include <unistd.h>
#endif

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

TEST_CASE("named section stays openable while its owner is alive") {
    const auto name = uniqueName(L"PluginRackTest-Section");
    constexpr std::size_t bytes = 4096;

    pluginHostIpc::NamedSection owner;
    REQUIRE(owner.create(name.c_str(), bytes));
    REQUIRE(owner.data() != nullptr);

    pluginHostIpc::NamedSection host;
    REQUIRE(host.open(name.c_str(), bytes));
    REQUIRE(host.data() != nullptr);

    auto* ownerBytes = static_cast<unsigned char*>(owner.data());
    auto* hostBytes = static_cast<unsigned char*>(host.data());
    ownerBytes[0] = 0x2A;
    ownerBytes[bytes - 1] = 0x7F;
    CHECK(hostBytes[0] == 0x2A);
    CHECK(hostBytes[bytes - 1] == 0x7F);

    owner.close();
    host.close();
}

TEST_CASE("opening a name that was never created reports file not found") {
    const auto name = uniqueName(L"PluginRackTest-Missing");
    pluginHostIpc::NamedSection section;
    CHECK_FALSE(section.open(name.c_str(), 4096));
    CHECK(section.error() == kNotFound);
}

TEST_CASE("closing the owning section releases the name") {
    const auto name = uniqueName(L"PluginRackTest-Released");
    pluginHostIpc::NamedSection owner;
    REQUIRE(owner.create(name.c_str(), 4096));
    owner.close();

    pluginHostIpc::NamedSection later;
    CHECK_FALSE(later.open(name.c_str(), 4096));
    CHECK(later.error() == kNotFound);
}


#ifndef _WIN32
TEST_CASE("creating over a stale name starts from a zeroed section") {
    const auto name = uniqueName(L"PluginRackTest-Stale");
    pluginHostIpc::NamedSection stale;
    REQUIRE(stale.create(name.c_str(), 4096));
    static_cast<unsigned char*>(stale.data())[0] = 0xAB;
    static_cast<unsigned char*>(stale.data())[4095] = 0xCD;

    // A second creator stands in for a new run after the old owner was killed
    // without unlinking: it must not inherit the old run's bytes.
    pluginHostIpc::NamedSection fresh;
    REQUIRE(fresh.create(name.c_str(), 4096));
    CHECK(static_cast<unsigned char*>(fresh.data())[0] == 0);
    CHECK(static_cast<unsigned char*>(fresh.data())[4095] == 0);
}
#endif
