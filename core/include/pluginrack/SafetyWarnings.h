#pragma once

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
};

struct WarningOutput {
    WarningStrip strip;
    bool systemDefault = false;
    bool muted = false;
};

struct WarningLink {
    std::uint32_t fromId = 0;
    std::uint32_t toId = 0;
};

struct WarningSnapshot {
    std::vector<WarningChannel> channels;
    std::vector<WarningStrip> buses;
    std::vector<WarningOutput> outputs;
    // Active connections only; callers apply AudioEngine::kSendOffDb.
    std::vector<WarningLink> channelToOutput;
    std::vector<WarningLink> channelToBus;
    std::vector<WarningLink> busToOutput;
    std::vector<WarningLink> busToBus;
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
        if (bus.clipping) addUniqueWarning(result.clipping, bus.name);
    for (const auto& output : snapshot.outputs)
        if (output.strip.clipping) addUniqueWarning(result.clipping, output.strip.name);

    const auto findOutput = [&snapshot](std::uint32_t id) -> const WarningOutput* {
        for (const auto& output : snapshot.outputs)
            if (output.strip.id == id) return &output;
        return nullptr;
    };
    const auto findBus = [&snapshot](std::uint32_t id) -> const WarningStrip* {
        for (const auto& bus : snapshot.buses)
            if (bus.id == id) return &bus;
        return nullptr;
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

        for (const auto& link : snapshot.channelToOutput) {
            if (link.fromId != channel.strip.id) continue;
            if (const auto* output = findOutput(link.toId)) emit(*output, {});
        }
        for (const auto& link : snapshot.channelToBus) {
            if (link.fromId != channel.strip.id) continue;
            const auto* bus = findBus(link.toId);
            if (bus == nullptr || !visitedBuses.insert(bus->id).second) continue;
            queue.push_back({bus->id, {bus->name}});
        }
        for (std::size_t head = 0; head < queue.size(); ++head) {
            const Step step = queue[head];
            for (const auto& link : snapshot.busToOutput) {
                if (link.fromId != step.busId) continue;
                if (const auto* output = findOutput(link.toId)) emit(*output, step.via);
            }
            for (const auto& link : snapshot.busToBus) {
                if (link.fromId != step.busId) continue;
                const auto* next = findBus(link.toId);
                if (next == nullptr || !visitedBuses.insert(next->id).second) continue;
                auto via = step.via;
                via.push_back(next->name);
                queue.push_back({next->id, std::move(via)});
            }
        }
    }
    return result;
}

} // namespace pluginrack
