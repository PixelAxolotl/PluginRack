#include "pluginrack/SceneDiff.h"

#include <algorithm>
#include <unordered_map>

namespace pluginrack {

namespace {

template <typename Strip>
void clearIdentity(Strip& strip) {
    strip.name.clear();
    strip.recordName.clear();
    strip.colourHue = 0.0f;
}

void clearChannelIdentity(Channel& channel) {
    clearIdentity(channel);
    channel.sourceKind = SourceKind::Hardware;
    channel.sourceDeviceId.clear();
    channel.playbackFile.clear();
    channel.playbackLoop = false;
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

// An empty target blob means "plugin defaults". A live plugin that has any
// saved state cannot be reset through setStateInformation(empty), so such a
// recall must rebuild the insert instead of reporting a value change it cannot
// apply.
bool needsRebuildForDefaultState(const std::vector<InsertSlot>& live,
                                 const std::vector<InsertSlot>& target) {
    if (live.size() != target.size()) return false;
    for (std::size_t i = 0; i < target.size(); ++i) {
        if (target[i].pluginState.empty() && !live[i].pluginState.empty())
            return true;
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
    live.playbackFile.clear();
    live.playbackLoop = false;
    Bus wanted = target;
    clearIdentity(wanted);
    wanted.playbackFile.clear();
    wanted.playbackLoop = false;
    for (auto& insert : live.inserts) insert.pluginState.clear();
    for (auto& insert : wanted.inserts) insert.pluginState.clear();
    return !statesDiffer && live == wanted;
}

// Routing is compared by endpoint, not by vector order. Reordering a send does
// not change a sample; only adding or removing one is structural.
const Route* findRoute(const std::vector<Route>& routes, const Route& wanted) {
    for (const auto& route : routes)
        if (route.channelId == wanted.channelId && route.outputId == wanted.outputId)
            return &route;
    return nullptr;
}

const BusRoute* findBusRoute(const std::vector<BusRoute>& routes, const BusRoute& wanted) {
    for (const auto& route : routes)
        if (route.busId == wanted.busId && route.outputId == wanted.outputId)
            return &route;
    return nullptr;
}

const BusBusSend* findBusBusSend(const std::vector<BusBusSend>& sends, const BusBusSend& wanted) {
    for (const auto& send : sends)
        if (send.fromBusId == wanted.fromBusId && send.toBusId == wanted.toBusId)
            return &send;
    return nullptr;
}

bool sameRouteSet(const std::vector<Route>& left, const std::vector<Route>& right) {
    if (left.size() != right.size()) return false;
    for (const auto& route : left)
        if (findRoute(right, route) == nullptr) return false;
    return true;
}

bool sameBusRouteSet(const std::vector<BusRoute>& left, const std::vector<BusRoute>& right) {
    if (left.size() != right.size()) return false;
    for (const auto& route : left)
        if (findBusRoute(right, route) == nullptr) return false;
    return true;
}

bool sameBusBusSendSet(const std::vector<BusBusSend>& left, const std::vector<BusBusSend>& right) {
    if (left.size() != right.size()) return false;
    for (const auto& send : left)
        if (findBusBusSend(right, send) == nullptr) return false;
    return true;
}

bool sameBusRouteTaps(const std::vector<BusRoute>& left, const std::vector<BusRoute>& right) {
    for (const auto& route : left) {
        const auto* other = findBusRoute(right, route);
        if (other == nullptr || other->tap != route.tap || other->destTap != route.destTap)
            return false;
    }
    return true;
}

bool sameBusBusSendTaps(const std::vector<BusBusSend>& left, const std::vector<BusBusSend>& right) {
    for (const auto& send : left) {
        const auto* other = findBusBusSend(right, send);
        if (other == nullptr || other->tap != send.tap || other->destTap != send.destTap)
            return false;
    }
    return true;
}

bool sameRouteTaps(const std::vector<Route>& left, const std::vector<Route>& right) {
    for (const auto& route : left) {
        const auto* other = findRoute(right, route);
        if (other == nullptr || other->tap != route.tap || other->destTap != route.destTap)
            return false;
    }
    return true;
}

bool sameBusSendTaps(const std::vector<BusSend>& left, const std::vector<BusSend>& right) {
    for (const auto& send : left) {
        const auto found = std::find_if(
            right.begin(), right.end(), [&](const BusSend& other) {
                return other.channelId == send.channelId && other.busId == send.busId;
            });
        if (found == right.end() || found->tap != send.tap || found->destTap != send.destTap)
            return false;
    }
    return true;
}

bool routeGainsDiffer(const std::vector<Route>& left, const std::vector<Route>& right) {
    for (const auto& route : left) {
        const auto* other = findRoute(right, route);
        if (other == nullptr || other->sendGainDb != route.sendGainDb ||
            other->sendGainDbR != route.sendGainDbR)
            return true;
    }
    return false;
}

bool busRouteGainsDiffer(const std::vector<BusRoute>& left,
                         const std::vector<BusRoute>& right) {
    for (const auto& route : left) {
        const auto* other = findBusRoute(right, route);
        if (other == nullptr || other->sendGainDb != route.sendGainDb ||
            other->sendGainDbR != route.sendGainDbR)
            return true;
    }
    return false;
}

bool busBusSendGainsDiffer(const std::vector<BusBusSend>& left,
                           const std::vector<BusBusSend>& right) {
    for (const auto& send : left) {
        const auto* other = findBusBusSend(right, send);
        if (other == nullptr || other->sendGainDb != send.sendGainDb ||
            other->sendGainDbR != send.sendGainDbR)
            return true;
    }
    return false;
}

bool sameBusSendSet(const std::vector<BusSend>& left,
                    const std::vector<BusSend>& right) {
    if (left.size() != right.size()) return false;
    for (const auto& send : left) {
        const auto found = std::find_if(
            right.begin(), right.end(), [&](const BusSend& other) {
                return other.channelId == send.channelId && other.busId == send.busId;
            });
        if (found == right.end()) return false;
    }
    return true;
}

bool busSendGainsDiffer(const std::vector<BusSend>& left,
                        const std::vector<BusSend>& right) {
    for (const auto& send : left) {
        const auto found = std::find_if(
            right.begin(), right.end(), [&](const BusSend& other) {
                return other.channelId == send.channelId && other.busId == send.busId;
            });
        if (found == right.end() || found->sendGainDb != send.sendGainDb ||
            found->sendGainDbR != send.sendGainDbR)
            return true;
    }
    return false;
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
                now.chain != wanted->chain ||
                needsRebuildForDefaultState(now.inserts, wanted->inserts)) {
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
                now.chain != wanted->chain ||
                needsRebuildForDefaultState(now.inserts, wanted->inserts)) {
                diff.structural = true;
                break;
            }
            diff.valuesChanged = diff.valuesChanged || !sameValueFields(now, *wanted);
        }
    }

    // A bus added or removed changes the graph. Its fader, trim, EQ, effects
    // and plugin state are values and can be pushed into the live bus.
    std::unordered_map<std::uint32_t, const Bus*> liveBuses;
    for (const Bus& bus : live.buses) liveBuses.emplace(bus.id, &bus);
    std::unordered_map<std::uint32_t, const Bus*> targetBuses;
    for (const Bus& bus : target.buses) targetBuses.emplace(bus.id, &bus);
    if (liveBuses.size() != targetBuses.size()) {
        diff.structural = true;
    } else {
        for (const auto& [id, wanted] : targetBuses) {
            const auto found = liveBuses.find(id);
            if (found == liveBuses.end()) {
                diff.structural = true;
                break;
            }
            const Bus& now = *found->second;
            if (!sameInsertIdentity(now.inserts, wanted->inserts) ||
                now.chain != wanted->chain ||
                needsRebuildForDefaultState(now.inserts, wanted->inserts)) {
                diff.structural = true;
                break;
            }
            diff.valuesChanged = diff.valuesChanged || !sameValueFields(now, *wanted);
        }
    }

    if (!sameRouteSet(live.routes, target.routes) ||
        !sameBusRouteSet(live.busRoutes, target.busRoutes) ||
        !sameBusSendSet(live.busSends, target.busSends) ||
        !sameBusBusSendSet(live.busBusSends, target.busBusSends) ||
        !sameRouteTaps(live.routes, target.routes) ||
        !sameBusSendTaps(live.busSends, target.busSends) ||
        !sameBusRouteTaps(live.busRoutes, target.busRoutes) ||
        !sameBusBusSendTaps(live.busBusSends, target.busBusSends)) {
        diff.structural = true;
    } else if (routeGainsDiffer(live.routes, target.routes) ||
               busRouteGainsDiffer(live.busRoutes, target.busRoutes) ||
               busSendGainsDiffer(live.busSends, target.busSends) ||
               busBusSendGainsDiffer(live.busBusSends, target.busBusSends)) {
        diff.valuesChanged = true;
    }
    return diff;
}

} // namespace pluginrack
