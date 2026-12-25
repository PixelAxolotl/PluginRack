#pragma once

#include "pluginrack/DeviceNames.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace pluginrack {

// Session-only warning inputs built from the live engine's cached meters and
// device/routing state. Nothing here writes to the engine or changes a mix.
struct WarningStrip {
    std::uint32_t id = 0;
    std::string name;
    bool clipping = false;
};

struct WarningChannel {
    WarningStrip strip;
    bool systemLoopback = false;
    bool muted = false;
    bool soloed = false;
};

struct WarningBus {
    WarningStrip strip;
    bool muted = false;
};

struct WarningOutput {
    WarningStrip strip;
    bool systemDefault = false;
    bool muted = false;
    bool monitor = false;
};

struct WarningLink {
    std::uint32_t fromId = 0;
    std::uint32_t toId = 0;
    // True for Tap::Kind::Output: channel/bus mute and solo silence it.
    bool postFader = true;
};

struct WarningSnapshot {
    std::vector<WarningChannel> channels;
    std::vector<WarningBus> buses;
    std::vector<WarningOutput> outputs;
    // Active connections only; callers apply AudioEngine::kSendOffDb.
    std::vector<WarningLink> channelToOutput;
    std::vector<WarningLink> channelToBus;
    std::vector<WarningLink> busToOutput;
    std::vector<WarningLink> busToBus;
    bool listenSolo = false;
    bool listenAfterFader = false;
};

struct SafetyWarnings {
    std::vector<std::string> clipping;
    std::vector<std::string> feedback;

    bool empty() const noexcept { return clipping.empty() && feedback.empty(); }

    std::string text() const {
        std::string out;
        if (!clipping.empty()) {
            out = "Clipping: ";
            for (std::size_t i = 0; i < clipping.size(); ++i) {
                if (i > 0) out += ", ";
                out += clipping[i];
            }
        }
        for (const auto& path : feedback) {
            if (!out.empty()) out += "\n";
            out += "Possible feedback loop: " + path;
        }
        return out;
    }
};

inline std::string warningName(const std::string& name) {
    return name.empty() ? std::string("(unnamed)") : name;
}

// An output is the same endpoint as the Windows default when it is set to the
// System Default alias or to the resolved default endpoint name cached from
// device enumeration / a default-device open.
inline bool warningDeviceIsSystemDefault(const std::string& deviceName,
                                         const std::string& resolvedDefaultOutputName) {
    if (isSystemDefaultDevice(deviceName)) return true;
    return !resolvedDefaultOutputName.empty()
        && !isSilentDevice(deviceName)
        && deviceName == resolvedDefaultOutputName;
}

inline void addUniqueWarning(std::vector<std::string>& names, const std::string& name) {
    const auto display = warningName(name);
    if (std::find(names.begin(), names.end(), display) == names.end())
        names.push_back(display);
}

inline SafetyWarnings evaluateWarnings(const WarningSnapshot& snapshot) {
    SafetyWarnings result;
    for (const auto& channel : snapshot.channels)
        if (channel.strip.clipping) addUniqueWarning(result.clipping, channel.strip.name);
    for (const auto& bus : snapshot.buses)
        if (bus.strip.clipping) addUniqueWarning(result.clipping, bus.strip.name);
    for (const auto& output : snapshot.outputs)
        if (output.strip.clipping) addUniqueWarning(result.clipping, output.strip.name);

    const auto findOutput = [&snapshot](std::uint32_t id) -> const WarningOutput* {
        for (const auto& output : snapshot.outputs)
            if (output.strip.id == id) return &output;
        return nullptr;
    };
    const auto findBus = [&snapshot](std::uint32_t id) -> const WarningBus* {
        for (const auto& bus : snapshot.buses)
            if (bus.strip.id == id) return &bus;
        return nullptr;
    };

    bool anySolo = false;
    for (const auto& channel : snapshot.channels) anySolo = anySolo || channel.soloed;
    bool hasMonitor = false;
    for (const auto& output : snapshot.outputs) hasMonitor = hasMonitor || output.monitor;
    // Matches AudioEngine::render(): Listen solo needs a monitor output.
    const bool listen = snapshot.listenSolo && hasMonitor;
    // The channel fader gain (and so Tap::Kind::Output) is silenced by mute or
    // solo-in-place; Input/Item taps are captured before the fader.
    const auto channelPostFaderSilent = [&](const WarningChannel& channel) {
        return channel.muted || (anySolo && !listen && !channel.soloed);
    };

    for (const auto& channel : snapshot.channels) {
        if (!channel.systemLoopback) continue;
        std::unordered_set<std::uint32_t> warnedOutputs;
        std::unordered_set<std::uint32_t> visitedBuses;
        struct Step {
            std::uint32_t busId = 0;
            std::vector<std::string> via;
        };
        std::vector<Step> queue;

        const auto emit = [&](const WarningOutput& output, const std::vector<std::string>& via) {
            if (output.muted || !output.systemDefault) return;
            if (!warnedOutputs.insert(output.strip.id).second) return;
            std::string path = "'" + warningName(channel.strip.name) + "' (system loopback)";
            for (const auto& busName : via) path += " -> '" + warningName(busName) + "'";
            path += " -> '" + warningName(output.strip.name) + "' (system default output)";
            result.feedback.push_back(std::move(path));
        };

        // Listen solo replaces the monitor output buffer with the soloed sum
        // while anything is soloed (PFL keeps a muted soloed channel, AFL does
        // not), independent of routes.
        if (listen && anySolo && channel.soloed) {
            for (const auto& output : snapshot.outputs) {
                if (!output.monitor || output.muted || !output.systemDefault) continue;
                if (snapshot.listenAfterFader && channel.muted) continue;
                emit(output, {});
            }
        }

        for (const auto& link : snapshot.channelToOutput) {
            if (link.fromId != channel.strip.id) continue;
            if (link.postFader && channelPostFaderSilent(channel)) continue;
            if (const auto* output = findOutput(link.toId)) emit(*output, {});
        }
        for (const auto& link : snapshot.channelToBus) {
            if (link.fromId != channel.strip.id) continue;
            if (link.postFader && channelPostFaderSilent(channel)) continue;
            const auto* bus = findBus(link.toId);
            if (bus == nullptr || !visitedBuses.insert(bus->strip.id).second) continue;
            queue.push_back({bus->strip.id, {bus->strip.name}});
        }
        for (std::size_t head = 0; head < queue.size(); ++head) {
            const Step step = queue[head];
            const auto* bus = findBus(step.busId);
            if (bus == nullptr) continue;
            for (const auto& link : snapshot.busToOutput) {
                if (link.fromId != step.busId) continue;
                if (link.postFader && bus->muted) continue;
                if (const auto* output = findOutput(link.toId)) emit(*output, step.via);
            }
            for (const auto& link : snapshot.busToBus) {
                if (link.fromId != step.busId) continue;
                if (link.postFader && bus->muted) continue;
                const auto* next = findBus(link.toId);
                if (next == nullptr || !visitedBuses.insert(next->strip.id).second) continue;
                auto via = step.via;
                via.push_back(next->strip.name);
                queue.push_back({next->strip.id, std::move(via)});
            }
        }
    }
    return result;
}

} // namespace pluginrack
