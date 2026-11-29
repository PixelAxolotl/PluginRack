#include "pluginrack/SceneDiff.h"

#include <algorithm>
#include <unordered_map>

namespace pluginrack {

namespace {

template <typename Strip>
void clearIdentity(Strip& strip) {
    strip.name.clear();
    strip.colourHue = 0.0f;
}

void clearChannelIdentity(Channel& channel) {
    clearIdentity(channel);
    channel.sourceKind = SourceKind::Hardware;
    channel.sourceDeviceId.clear();
    channel.inputChannels.clear();
}

void clearOutputIdentity(Output& output) {
    clearIdentity(output);
    output.kind = OutputKind::Physical;
    output.deviceId.clear();
    output.firstChannel = 0;
}

// Insert order and plugin identity are structural; the state blob, bypass and
// side-chain routing are values that can be pushed into a live instance.
bool sameInsertIdentity(const std::vector<InsertSlot>& left,
                        const std::vector<InsertSlot>& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].id != right[i].id) return false;
        if (left[i].pluginPath != right[i].pluginPath) return false;
        if (left[i].pluginUniqueId != right[i].pluginUniqueId) return false;
    }
    return true;
}

bool insertStatesDiffer(const std::vector<InsertSlot>& left,
                        const std::vector<InsertSlot>& right) {
    if (left.size() != right.size()) return true;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].pluginState != right[i].pluginState) return true;
    }
    return false;
}
bool sameValueFields(Channel live, const Channel& target) {
    const bool statesDiffer = insertStatesDiffer(live.inserts, target.inserts);
    clearChannelIdentity(live);
    Channel wanted = target;
    clearChannelIdentity(wanted);
    // The structural check already compared the insert graph. Clearing only the
    // insert state here keeps a knob change inside a plugin a value change.
    for (auto& insert : live.inserts) insert.pluginState.clear();
    for (auto& insert : wanted.inserts) insert.pluginState.clear();
    return !statesDiffer && live == wanted;
}

bool sameValueFields(Output live, const Output& target) {
    const bool statesDiffer = insertStatesDiffer(live.inserts, target.inserts);
    clearOutputIdentity(live);
    Output wanted = target;
    clearOutputIdentity(wanted);
    for (auto& insert : live.inserts) insert.pluginState.clear();
    for (auto& insert : wanted.inserts) insert.pluginState.clear();
    return !statesDiffer && live == wanted;
}

bool sameValueFields(Bus live, const Bus& target) {
    const bool statesDiffer = insertStatesDiffer(live.inserts, target.inserts);
    clearIdentity(live);
    Bus wanted = target;
    clearIdentity(wanted);
    for (auto& insert : live.inserts) insert.pluginState.clear();
    for (auto& insert : wanted.inserts) insert.pluginState.clear();
    return !statesDiffer && live == wanted;
}

bool sameRoutes(const std::vector<Route>& left, const std::vector<Route>& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].channelId != right[i].channelId ||
            left[i].outputId != right[i].outputId ||
            left[i].sendGainDb != right[i].sendGainDb ||
            left[i].sendGainDbR != right[i].sendGainDbR ||
            left[i].tap != right[i].tap)
            return false;
    }
    return true;
}

bool sameBusSends(const std::vector<BusSend>& left, const std::vector<BusSend>& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].channelId != right[i].channelId ||
            left[i].busId != right[i].busId ||
            left[i].sendGainDb != right[i].sendGainDb ||
            left[i].sendGainDbR != right[i].sendGainDbR ||
            left[i].tap != right[i].tap)
            return false;
    }
    return true;
}

bool sameBusRoutes(const std::vector<BusRoute>& left, const std::vector<BusRoute>& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].busId != right[i].busId ||
            left[i].outputId != right[i].outputId ||
            left[i].sendGainDb != right[i].sendGainDb ||
            left[i].sendGainDbR != right[i].sendGainDbR)
            return false;
    }
    return true;
}

} // namespace

SceneDiff diffSceneMix(const Scene& live, const Scene& target) {
    SceneDiff diff;

    std::unordered_map<std::uint32_t, const Channel*> liveChannels;
    for (const Channel& channel : live.channels) liveChannels.emplace(channel.id, &channel);
    std::unordered_map<std::uint32_t, const Channel*> targetChannels;
    for (const Channel& channel : target.channels) targetChannels.emplace(channel.id, &channel);
    if (liveChannels.size() != targetChannels.size()) {
        diff.structural = true;
    } else {
        for (const auto& [id, wanted] : targetChannels) {
            const auto found = liveChannels.find(id);
            if (found == liveChannels.end()) {
                diff.structural = true;
                break;
            }
            const Channel& now = *found->second;
            if (!sameInsertIdentity(now.inserts, wanted->inserts) ||
                now.chain != wanted->chain) {
                diff.structural = true;
                break;
            }
            diff.valuesChanged = diff.valuesChanged || !sameValueFields(now, *wanted);
        }
    }

    std::unordered_map<std::uint32_t, const Output*> liveOutputs;
    for (const Output& output : live.outputs) liveOutputs.emplace(output.id, &output);
    std::unordered_map<std::uint32_t, const Output*> targetOutputs;
    for (const Output& output : target.outputs) targetOutputs.emplace(output.id, &output);
    if (liveOutputs.size() != targetOutputs.size()) {
        diff.structural = true;
    } else {
        for (const auto& [id, wanted] : targetOutputs) {
            const auto found = liveOutputs.find(id);
            if (found == liveOutputs.end()) {
                diff.structural = true;
                break;
            }
            const Output& now = *found->second;
            if (!sameInsertIdentity(now.inserts, wanted->inserts) ||
                now.chain != wanted->chain) {
                diff.structural = true;
                break;
            }
            diff.valuesChanged = diff.valuesChanged || !sameValueFields(now, *wanted);
        }
    }

    // The bus graph is rebuilt as a unit; a changed bus is structural.
    if (live.buses.size() != target.buses.size()) {
        diff.structural = true;
    } else {
        for (std::size_t i = 0; i < live.buses.size(); ++i) {
            if (live.buses[i].id != target.buses[i].id ||
                !sameValueFields(live.buses[i], target.buses[i])) {
                diff.structural = true;
                break;
            }
        }
    }

    if (!sameRoutes(live.routes, target.routes) ||
        !sameBusSends(live.busSends, target.busSends) ||
        !sameBusRoutes(live.busRoutes, target.busRoutes)) {
        diff.structural = true;
    }
    return diff;
}

} // namespace pluginrack
