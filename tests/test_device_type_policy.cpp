#include <catch2/catch_test_macros.hpp>

#include "pluginrack/DeviceTypePolicy.h"

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <vector>

namespace {

using pluginrack::DeviceBackend;
using pluginrack::DeviceTypeNames;
using pluginrack::StreamRole;
using Order = std::vector<std::string_view>;

bool contains(const Order& order, std::string_view type) {
    return std::find(order.begin(), order.end(), type) != order.end();
}

bool hasDuplicates(const Order& order) {
    for (std::size_t i = 0; i < order.size(); ++i) {
        for (std::size_t j = i + 1; j < order.size(); ++j) {
            if (order[i] == order[j]) {
                return true;
            }
        }
    }
    return false;
}

std::size_t positionOf(const Order& order, std::string_view type) {
    return static_cast<std::size_t>(
        std::find(order.begin(), order.end(), type) - order.begin());
}

} // namespace

TEST_CASE("Clock probes exclusive mode first only when it is preferred") {
    const auto preferred = pluginrack::deviceTypeOrder(StreamRole::Clock, true, true);
    CHECK(preferred.front() == DeviceTypeNames::exclusive);

    const auto notPreferred = pluginrack::deviceTypeOrder(StreamRole::Clock, false, true);
    CHECK(notPreferred.front() != DeviceTypeNames::exclusive);
    // Exclusive is the clock's last resort when shared types are tried first.
    CHECK(notPreferred.back() == DeviceTypeNames::exclusive);
}

TEST_CASE("Clock reaches ASIO before the shared types when the build has it") {
    const auto order = pluginrack::deviceTypeOrder(StreamRole::Clock, false, true);
    CHECK(positionOf(order, DeviceTypeNames::asio) <
          positionOf(order, DeviceTypeNames::sharedLowLatency));
    CHECK(positionOf(order, DeviceTypeNames::sharedLowLatency) <
          positionOf(order, DeviceTypeNames::shared));
}

TEST_CASE("Captures and extra outputs stay on shareable types") {
    for (const auto role : {StreamRole::Output, StreamRole::Input}) {
        for (const bool preferExclusive : {false, true}) {
            const auto order = pluginrack::deviceTypeOrder(role, preferExclusive, true);
            CHECK_FALSE(contains(order, DeviceTypeNames::exclusive));
            // Shared WASAPI is the one every endpoint can open, so it comes first.
            CHECK(order.front() == DeviceTypeNames::shared);
            CHECK(positionOf(order, DeviceTypeNames::sharedLowLatency) <
                  positionOf(order, DeviceTypeNames::asio));
        }
    }
}

TEST_CASE("ASIO is absent when the build does not provide it") {
    for (const auto role : {StreamRole::Clock, StreamRole::Output, StreamRole::Input}) {
        for (const bool preferExclusive : {false, true}) {
            CHECK_FALSE(contains(pluginrack::deviceTypeOrder(role, preferExclusive, false),
                                 DeviceTypeNames::asio));
        }
    }
}

TEST_CASE("Every produced order is non-empty and free of duplicates") {
    for (const auto role : {StreamRole::Clock, StreamRole::Output, StreamRole::Input}) {
        for (const bool preferExclusive : {false, true}) {
            for (const bool asioAvailable : {false, true}) {
                const auto order = pluginrack::deviceTypeOrder(role, preferExclusive, asioAvailable);
                CHECK_FALSE(order.empty());
                CHECK_FALSE(hasDuplicates(order));
            }
        }
    }
}

TEST_CASE("Every probeable type maps to one label and one persisted mode") {
    // The opener, the strips and the settings page each need a name for the
    // backend; a type added to the policy without a mapping would show a raw
    // registered name and persist an empty mode.
    const std::string_view types[] = {
        DeviceTypeNames::shared,
        DeviceTypeNames::sharedLowLatency,
        DeviceTypeNames::exclusive,
        DeviceTypeNames::asio,
    };
    for (const auto type : types) {
        const auto backend = pluginrack::deviceBackendOf(type);
        REQUIRE(backend != DeviceBackend::Unknown);
        CHECK_FALSE(pluginrack::deviceBackendTag(backend).empty());
        CHECK_FALSE(pluginrack::deviceModeId(backend).empty());
    }
    CHECK(pluginrack::deviceBackendOf(DeviceTypeNames::exclusive) == DeviceBackend::Exclusive);
    CHECK(pluginrack::deviceBackendOf(DeviceTypeNames::sharedLowLatency) ==
          DeviceBackend::SharedLowLatency);
    // Anything the policy does not know keeps its own name and does not claim a mode.
    CHECK(pluginrack::deviceBackendOf("DirectSound") == DeviceBackend::Unknown);
    CHECK(pluginrack::deviceBackendTag(DeviceBackend::Unknown).empty());
    CHECK(pluginrack::deviceModeId(DeviceBackend::Unknown).empty());
}

TEST_CASE("deviceTypeOrderWithHint promotes valid hint to index 0 preserving relative order",
          "[device_type_policy]") {
    const auto order = pluginrack::deviceTypeOrderWithHint(
        StreamRole::Clock, false, true, DeviceTypeNames::shared);
    const Order expected = {
        DeviceTypeNames::shared,
        DeviceTypeNames::asio,
        DeviceTypeNames::sharedLowLatency,
        DeviceTypeNames::exclusive,
    };
    CHECK(order == expected);
}

TEST_CASE("deviceTypeOrderWithHint never promotes Exclusive for non-clock roles",
          "[device_type_policy]") {
    for (const auto role : {StreamRole::Input, StreamRole::Output}) {
        const auto hinted = pluginrack::deviceTypeOrderWithHint(
            role, true, true, DeviceTypeNames::exclusive);
        const auto baseline = pluginrack::deviceTypeOrder(role, true, true);
        CHECK(hinted == baseline);
        CHECK_FALSE(contains(hinted, DeviceTypeNames::exclusive));
    }
}

TEST_CASE("deviceTypeOrderWithHint ignores ASIO hint when ASIO is unavailable",
          "[device_type_policy]") {
    const auto hinted = pluginrack::deviceTypeOrderWithHint(
        StreamRole::Clock, false, false, DeviceTypeNames::asio);
    const auto baseline = pluginrack::deviceTypeOrder(StreamRole::Clock, false, false);
    CHECK(hinted == baseline);
    CHECK_FALSE(contains(hinted, DeviceTypeNames::asio));
}

TEST_CASE("deviceTypeOrderWithHint returns exact baseline order for empty or unknown hints",
          "[device_type_policy]") {
    for (const auto role : {StreamRole::Clock, StreamRole::Output, StreamRole::Input}) {
        for (const bool preferExclusive : {false, true}) {
            for (const bool asioAvailable : {false, true}) {
                const auto baseline =
                    pluginrack::deviceTypeOrder(role, preferExclusive, asioAvailable);
                CHECK(pluginrack::deviceTypeOrderWithHint(
                          role, preferExclusive, asioAvailable, "") == baseline);
                CHECK(pluginrack::deviceTypeOrderWithHint(
                          role, preferExclusive, asioAvailable, "DirectSound") == baseline);
            }
        }
    }
}

TEST_CASE("deviceTypeNameForCacheMode maps recorded cache modes and full type names",
          "[device_type_policy]") {
    CHECK(pluginrack::deviceTypeNameForCacheMode("asio") == DeviceTypeNames::asio);
    CHECK(pluginrack::deviceTypeNameForCacheMode("exclusive") == DeviceTypeNames::exclusive);
    CHECK(pluginrack::deviceTypeNameForCacheMode("shared") == DeviceTypeNames::shared);
    CHECK(pluginrack::deviceTypeNameForCacheMode("sharedLowLatency") ==
          DeviceTypeNames::sharedLowLatency);
    CHECK(pluginrack::deviceTypeNameForCacheMode("shared_low_latency") ==
          DeviceTypeNames::sharedLowLatency);
    CHECK(pluginrack::deviceTypeNameForCacheMode("low_latency") ==
          DeviceTypeNames::sharedLowLatency);

    // Every persisted mode id from deviceModeId must round-trip back to its type name.
    CHECK(pluginrack::deviceTypeNameForCacheMode(
              pluginrack::deviceModeId(DeviceBackend::Asio)) == DeviceTypeNames::asio);
    CHECK(pluginrack::deviceTypeNameForCacheMode(
              pluginrack::deviceModeId(DeviceBackend::Exclusive)) == DeviceTypeNames::exclusive);
    CHECK(pluginrack::deviceTypeNameForCacheMode(
              pluginrack::deviceModeId(DeviceBackend::SharedLowLatency)) ==
          DeviceTypeNames::sharedLowLatency);
    CHECK(pluginrack::deviceTypeNameForCacheMode(
              pluginrack::deviceModeId(DeviceBackend::Shared)) == DeviceTypeNames::shared);

    // Full DeviceTypeNames::* strings are also accepted.
    CHECK(pluginrack::deviceTypeNameForCacheMode(DeviceTypeNames::asio) ==
          DeviceTypeNames::asio);
    CHECK(pluginrack::deviceTypeNameForCacheMode(DeviceTypeNames::exclusive) ==
          DeviceTypeNames::exclusive);
    CHECK(pluginrack::deviceTypeNameForCacheMode(DeviceTypeNames::sharedLowLatency) ==
          DeviceTypeNames::sharedLowLatency);
    CHECK(pluginrack::deviceTypeNameForCacheMode(DeviceTypeNames::shared) ==
          DeviceTypeNames::shared);

    // Empty and unknown strings return empty.
    CHECK(pluginrack::deviceTypeNameForCacheMode("").empty());
    CHECK(pluginrack::deviceTypeNameForCacheMode("unknown_mode").empty());
    CHECK(pluginrack::deviceTypeNameForCacheMode("DirectSound").empty());
}

TEST_CASE("inputDependsOnClockPass allows independent WASAPI inputs alongside ASIO outputs",
          "[device_type_policy]") {
    CHECK_FALSE(pluginrack::inputDependsOnClockPass(
        "USB Mic", "Speakers", false, false, true, true));
    CHECK_FALSE(pluginrack::inputDependsOnClockPass(
        "USB Mic", "ASIO4ALL", false, false, true, false));
    CHECK_FALSE(pluginrack::inputDependsOnClockPass(
        "", "", false, false, false, false));
}

TEST_CASE("inputDependsOnClockPass serializes inputs matching the clock endpoint",
          "[device_type_policy]") {
    CHECK(pluginrack::inputDependsOnClockPass(
        "Speakers", "Speakers", false, false, false, false));
    CHECK(pluginrack::inputDependsOnClockPass(
        "M-Track ASIO", "M-Track ASIO", true, false, false, false));
}

TEST_CASE("inputDependsOnClockPass serializes ASIO inputs only when an output may be ASIO",
          "[device_type_policy]") {
    CHECK(pluginrack::inputDependsOnClockPass(
        "ASIO Input", "ASIO Output", true, false, true, false));
    CHECK(pluginrack::inputDependsOnClockPass(
        "ASIO Input", "System Default", true, false, false, true));
    CHECK_FALSE(pluginrack::inputDependsOnClockPass(
        "ASIO Input", "Speakers", true, false, false, false));
}

TEST_CASE("inputDependsOnClockPass serializes System Default input when outputs may be ASIO or match clock",
          "[device_type_policy]") {
    CHECK(pluginrack::inputDependsOnClockPass(
        "System Default", "System Default", false, true, false, false));
    CHECK(pluginrack::inputDependsOnClockPass(
        "System Default", "System Default", false, true, false, true));
    CHECK(pluginrack::inputDependsOnClockPass(
        "System Default", "ASIO Output", false, true, true, false));
    CHECK_FALSE(pluginrack::inputDependsOnClockPass(
        "System Default", "Speakers", false, true, false, false));
}
