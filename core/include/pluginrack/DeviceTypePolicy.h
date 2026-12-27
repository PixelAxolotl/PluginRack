#pragma once

#include <algorithm>
#include <string_view>
#include <vector>

namespace pluginrack {

enum class StreamRole {
    Clock,
    Output,
    Input,
};

struct DeviceTypeNames {
    static constexpr std::string_view shared = "Windows Audio";
    static constexpr std::string_view sharedLowLatency = "Windows Audio (Low Latency Mode)";
    static constexpr std::string_view exclusive = "Windows Audio (Exclusive Mode)";
    static constexpr std::string_view asio = "ASIO";
    // The type names JUCE registers on Linux. JACK is also what PipeWire
    // exposes through pipewire-jack, so it is the preferred route there.
    static constexpr std::string_view jack = "JACK";
    static constexpr std::string_view alsa = "ALSA";
};

// Backend order on Linux and other POSIX systems: JACK (or PipeWire's JACK
// layer) shares devices between clients and routes freely, so it goes first;
// ALSA opens a device directly and fails when a sound server already holds it.
// Every role uses the same order: there is no exclusive mode to choose.
inline std::vector<std::string_view> posixDeviceTypeOrder() {
    return { DeviceTypeNames::jack, DeviceTypeNames::alsa };
}

// Returns the ordered list of type names to probe, best first.
// asioAvailable: the platform/build actually provides ASIO (JUCE_ASIO compiled in).
inline std::vector<std::string_view> deviceTypeOrder(StreamRole role,
                                                    bool preferExclusive,
                                                    bool asioAvailable) {
    std::vector<std::string_view> order;
    order.reserve(4);

    if (role != StreamRole::Clock) {
        // Captures and non-clock outputs must stay shareable, so exclusive mode is
        // never offered for them: it would lock every other application, including
        // the one the clock stream runs in, out of the endpoint.
        order.push_back(DeviceTypeNames::shared);
        order.push_back(DeviceTypeNames::sharedLowLatency);
        if (asioAvailable) {
            order.push_back(DeviceTypeNames::asio);
        }
        return order;
    }

    if (preferExclusive) {
        // The user asked for exclusive mode, so it is probed before anything else.
        order.push_back(DeviceTypeNames::exclusive);
        if (asioAvailable) {
            order.push_back(DeviceTypeNames::asio);
        }
        order.push_back(DeviceTypeNames::sharedLowLatency);
        order.push_back(DeviceTypeNames::shared);
        return order;
    }

    if (asioAvailable) {
        // ASIO drives the hardware directly, which gives the steadiest clock.
        order.push_back(DeviceTypeNames::asio);
    }
    order.push_back(DeviceTypeNames::sharedLowLatency);
    order.push_back(DeviceTypeNames::shared);
    // Exclusive mode is the clock's last resort: it locks other apps out, which is
    // only acceptable when shared types cannot be opened at all.
    order.push_back(DeviceTypeNames::exclusive);
    return order;
}

// Short label for the settings page, the strips and the latency budget; these
// answer "am I on ASIO or WASAPI right now?" without the long registered name.
enum class DeviceBackend {
    Shared,
    SharedLowLatency,
    Exclusive,
    Asio,
    Jack,
    Alsa,
    Unknown,
};

inline DeviceBackend deviceBackendOf(std::string_view typeName) {
    if (typeName == DeviceTypeNames::asio) return DeviceBackend::Asio;
    if (typeName == DeviceTypeNames::jack) return DeviceBackend::Jack;
    if (typeName == DeviceTypeNames::alsa) return DeviceBackend::Alsa;
    if (typeName == DeviceTypeNames::exclusive) return DeviceBackend::Exclusive;
    if (typeName == DeviceTypeNames::sharedLowLatency) return DeviceBackend::SharedLowLatency;
    if (typeName == DeviceTypeNames::shared) return DeviceBackend::Shared;
    return DeviceBackend::Unknown;
}

// Empty for an unknown type, so the caller can show the name it was given.
inline std::string_view deviceBackendTag(DeviceBackend backend) {
    switch (backend) {
        case DeviceBackend::Asio: return "ASIO";
        case DeviceBackend::Jack: return "JACK";
        case DeviceBackend::Alsa: return "ALSA";
        case DeviceBackend::SharedLowLatency: return "WASAPI LL";
        case DeviceBackend::Exclusive: return "WASAPI excl";
        case DeviceBackend::Shared: return "WASAPI";
        case DeviceBackend::Unknown: break;
    }
    return {};
}

// The mode id persisted with a device: the opener compares it against the mode
// it selected, so these strings are a file format.
inline std::string_view deviceModeId(DeviceBackend backend) {
    switch (backend) {
        case DeviceBackend::Asio: return "asio";
        case DeviceBackend::Jack: return "jack";
        case DeviceBackend::Alsa: return "alsa";
        case DeviceBackend::SharedLowLatency: return "sharedLowLatency";
        case DeviceBackend::Exclusive: return "exclusive";
        case DeviceBackend::Shared: return "shared";
        case DeviceBackend::Unknown: break;
    }
    return {};
}

// Maps a persisted DeviceCache mode string (or full DeviceTypeNames::* string)
// back to the corresponding DeviceTypeNames entry, or empty if unknown.
inline std::string_view deviceTypeNameForCacheMode(std::string_view mode) {
    if (mode == "asio" || mode == DeviceTypeNames::asio) {
        return DeviceTypeNames::asio;
    }
    if (mode == "jack" || mode == DeviceTypeNames::jack) {
        return DeviceTypeNames::jack;
    }
    if (mode == "alsa" || mode == DeviceTypeNames::alsa) {
        return DeviceTypeNames::alsa;
    }
    if (mode == "exclusive" || mode == DeviceTypeNames::exclusive) {
        return DeviceTypeNames::exclusive;
    }
    if (mode == "sharedLowLatency" || mode == "shared_low_latency"
        || mode == "low_latency" || mode == DeviceTypeNames::sharedLowLatency) {
        return DeviceTypeNames::sharedLowLatency;
    }
    if (mode == "shared" || mode == DeviceTypeNames::shared) {
        return DeviceTypeNames::shared;
    }
    return {};
}

// Selects the highest-precedence backend from policyOrder that is present in
// reportedBackends, or empty if none match. Preserves policy precedence while
// allowing callers to skip backends that do not carry the endpoint.
inline std::string_view selectPreferredBackend(
    const std::vector<std::string_view>& policyOrder,
    const std::vector<std::string_view>& reportedBackends) {
    for (const auto policyType : policyOrder) {
        if (std::find(reportedBackends.begin(), reportedBackends.end(), policyType)
            != reportedBackends.end()) {
            return policyType;
        }
    }
    return {};
}

// Reorders deviceTypeOrder(...) so a policy-allowed hint is probed first,
// preserving the relative order of all other entries. Hints that are not in
// the policy order (e.g. Exclusive for non-clock roles, or ASIO when
// unavailable) are ignored.
inline std::vector<std::string_view> applyTypeHint(std::vector<std::string_view> order,
                                                   std::string_view hintTypeName) {
    if (!hintTypeName.empty()) {
        const auto it = std::find(order.begin(), order.end(), hintTypeName);
        if (it != order.end() && it != order.begin()) {
            std::rotate(order.begin(), it, it + 1);
        }
    }
    return order;
}

inline std::vector<std::string_view> deviceTypeOrderWithHint(StreamRole role,
                                                             bool preferExclusive,
                                                             bool asioAvailable,
                                                             std::string_view hintTypeName) {
    return applyTypeHint(deviceTypeOrder(role, preferExclusive, asioAvailable), hintTypeName);
}

// Returns true when an input probe must wait for the output/clock pass to
// finish before opening: either it shares the clock endpoint, or it may
// contend with a single-client ASIO output.
inline bool inputDependsOnClockPass(std::string_view inputName,
                                    std::string_view clockName,
                                    bool inputIsAsio,
                                    bool inputIsSystemDefault,
                                    bool anyAsioOutput,
                                    bool defaultMayBeAsio) noexcept {
    if (!clockName.empty() && inputName == clockName) return true;
    if ((inputIsAsio || inputIsSystemDefault) && (anyAsioOutput || defaultMayBeAsio))
        return true;
    return false;
}

} // namespace pluginrack
