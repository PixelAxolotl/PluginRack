#include "pluginrack/MixerEngine.h"

#include <algorithm>
#include <utility>
#include <cmath>
#include <cstdint>
#include <optional>
#include <unordered_map>

#include "pluginrack/SampleScrub.h"
#include "pluginrack/SceneValidator.h"

namespace pluginrack {

namespace {

constexpr float kMinAudibleGainDb = -60.0f;
constexpr float kPi = 3.14159265358979323846f;

float dbToLinear(float db) {
    if (db <= kMinAudibleGainDb) {
        return 0.0f;
    }
    return std::pow(10.0f, db / 20.0f);
}

int clampFrames(int frames, int maxFrames) noexcept {
    if (frames < 0) {
        return 0;
    }
    if (frames > maxFrames) {
        return maxFrames;
    }
    return frames;
}

// NaN hygiene at the EQ tap: non-finite samples would pass straight through
// a biquad (the filter guards only its own state), so flush them to silence
// before the strip's EQ runs. Strips with EQ bypassed keep the historical
// pass-through behaviour untouched.
void flushNonFinite(float* left, float* right, int frames) noexcept {
    for (int i = 0; i < frames; ++i) {
        if (!std::isfinite(left[i])) {
            left[i] = 0.0f;
        }
        if (!std::isfinite(right[i])) {
            right[i] = 0.0f;
        }
    }
}

// Chain items name their effect by id; the processor vectors are built in
// scene order, so the id is also the position to run.
template <typename Effect>
std::optional<std::size_t> findByEffectId(const std::vector<Effect>& effects, std::uint32_t id) {
    for (std::size_t i = 0; i < effects.size(); ++i) {
        if (effects[i].id == id) {
            return i;
        }
    }
    return std::nullopt;
}

} // namespace

MixerEngine::MixerEngine() : dsp_(std::make_unique<DspState>()) {}

void MixerEngine::setPluginFactory(IPluginFactory* factory) noexcept {
    pluginFactory_ = factory;
}

bool MixerEngine::prepare(const Scene& scene, int maxBlockFrames, std::string* error) {
    const std::vector<SceneError> errors = validate(scene);
    if (!errors.empty()) {
        if (error != nullptr) {
            *error = errors.front().message;
        }
        return false;
    }
    if (scene.outputs.empty()) {
        if (error != nullptr) {
            *error = "scene has no outputs";
        }
        return false;
    }

    std::unordered_map<std::uint32_t, std::size_t> channelIndex;
    channelIndex.reserve(scene.channels.size() * 2 + 1);
    std::unordered_map<std::uint32_t, std::size_t> outputIndex;
    outputIndex.reserve(scene.outputs.size() * 2 + 1);
    std::unordered_map<std::uint32_t, std::size_t> busIndex;
    busIndex.reserve(scene.buses.size() * 2 + 1);

    channels_.clear();
    channels_.reserve(scene.channels.size());
    bool anySolo = false;
    for (std::size_t i = 0; i < scene.channels.size(); ++i) {
        const Channel& channel = scene.channels[i];
        channelIndex.emplace(channel.id, i);
        const float theta = (channel.pan + 1.0f) * kPi / 4.0f;
        ChannelCache cache;
        cache.gain = dbToLinear(channel.gainDb);
        cache.trim = dbToLinear(channel.trimDb);
        cache.panLeft = std::cos(theta);
        cache.panRight = std::sin(theta);
        cache.muted = channel.muted;
        cache.soloed = channel.soloed;
        channels_.push_back(cache);
        anySolo = anySolo || channel.soloed;
    }
    for (std::size_t i = 0; i < scene.outputs.size(); ++i) {
        outputIndex.emplace(scene.outputs[i].id, i);
    }
    outputGains_.clear();
    outputGains_.reserve(scene.outputs.size());
    outputMuted_.clear();
    outputMuted_.reserve(scene.outputs.size());
    outputMono_.clear();
    outputFlipped_.clear();
    for (const Output& output : scene.outputs) {
        outputGains_.push_back(dbToLinear(output.gainDb));
        outputMuted_.push_back(output.muted ? 1 : 0);
        outputMono_.push_back(output.layout == pluginrack::ChannelLayout::Mono ? 1 : 0);
        outputFlipped_.push_back(output.flipped ? 1 : 0);
    }

    routes_.clear();
    routes_.reserve(scene.routes.size());
    for (const Route& route : scene.routes) {
        RouteCache cache;
        cache.channelIndex = channelIndex[route.channelId];
        cache.outputIndex = outputIndex[route.outputId];
        cache.sendGainL = dbToLinear(route.sendGainDb);
        cache.sendGainR = dbToLinear(route.sendGainDbR.value_or(route.sendGainDb));
        routes_.push_back(cache);
    }

    buses_.clear();
    buses_.reserve(scene.buses.size());
    for (std::size_t i = 0; i < scene.buses.size(); ++i) {
        const Bus& bus = scene.buses[i];
        busIndex.emplace(bus.id, i);
        BusCache cache;
        cache.gain = dbToLinear(bus.gainDb);
        cache.trim = dbToLinear(bus.trimDb);
        cache.muted = bus.muted;
        buses_.push_back(cache);
    }
    busSends_.clear();
    busSends_.reserve(scene.busSends.size());
    for (const BusSend& send : scene.busSends) {
        BusSendCache cache;
        cache.channelIndex = channelIndex[send.channelId];
        cache.busIndex = busIndex[send.busId];
        cache.sendGainL = dbToLinear(send.sendGainDb);
        cache.sendGainR = dbToLinear(send.sendGainDbR.value_or(send.sendGainDb));
        busSends_.push_back(cache);
    }
    busRoutes_.clear();
    busRoutes_.reserve(scene.busRoutes.size());
    for (const BusRoute& route : scene.busRoutes) {
        BusRouteCache cache;
        cache.busIndex = busIndex[route.busId];
        cache.outputIndex = outputIndex[route.outputId];
        cache.sendGainL = dbToLinear(route.sendGainDb);
        cache.sendGainR = dbToLinear(route.sendGainDbR.value_or(route.sendGainDb));
        busRoutes_.push_back(cache);
    }
    busBusSends_.clear();
    busBusSends_.reserve(scene.busBusSends.size());
    for (const BusBusSend& send : scene.busBusSends) {
        BusBusSendCache cache;
        cache.fromBusIndex = busIndex[send.fromBusId];
        cache.toBusIndex = busIndex[send.toBusId];
        cache.sendGainL = dbToLinear(send.sendGainDb);
        cache.sendGainR = dbToLinear(send.sendGainDbR.value_or(send.sendGainDb));
        busBusSends_.push_back(cache);
    }

    const int maxFrames = maxBlockFrames < 0 ? 0 : maxBlockFrames;
    maxBlockFrames_ = maxFrames;
    outputCount_ = scene.outputs.size();
    anySolo_ = anySolo;
    monitorIndex_ = -1;
    for (std::size_t i = 0; i < scene.outputs.size(); ++i) {
        if (scene.outputs[i].monitor) {
            monitorIndex_ = static_cast<int>(i);
            break;
        }
    }
    listenActive_ = scene.soloMode == SoloMode::Listen && monitorIndex_ >= 0;
    listenAfterFader_ = scene.listenAfterFader;
    sampleRate_ = scene.sampleRate;

    const std::size_t stereoFrames = static_cast<std::size_t>(maxFrames) * 2;
    scratch_.assign(channels_.size() * stereoFrames, 0.0f);
    accumulators_.assign(outputCount_ * stereoFrames, 0.0f);
    monitorScratch_.assign(listenActive_ ? stereoFrames : 0, 0.0f);
    busBuffers_.assign(buses_.size() * stereoFrames, 0.0f);

    insertChains_.clear();
    // Slot order must follow chain row order. Joins run slot prefixes and
    // bill slot ranges by entry index, so a row move that leaves the inserts
    // vector behind would run (and bill) the wrong VSTs around the join.
    // The live engine walks rows and finds each insert by id, so it never
    // sees this; sorting here keeps the offline mirror on the same order.
    // Rows own the order, the vector only owns the instances: a slot no row
    // names is skipped, matching the live plan (which builds steps per row),
    // instead of running unbilled at the strip end.
    const auto insertsInRowOrder = [](const auto& strip) {
        std::vector<pluginrack::InsertSlot> ordered;
        ordered.reserve(strip.inserts.size());
        for (const auto& item : strip.chain) {
            if (item.type != pluginrack::ChainItemType::Insert) continue;
            for (const auto& slot : strip.inserts) {
                if (slot.id == item.id) {
                    ordered.push_back(slot);
                    break;
                }
            }
        }
        return ordered;
    };
    if (pluginFactory_ != nullptr) {
        insertChains_.reserve(scene.channels.size());
        for (const Channel& channel : scene.channels) {
            insertChains_.push_back(std::make_unique<InsertChain>(
                insertsInRowOrder(channel), *pluginFactory_, scene.sampleRate, maxFrames,
                scrubEnabled_));
        }
    }
    outputInsertChains_.clear();
    if (pluginFactory_ != nullptr) {
        outputInsertChains_.reserve(scene.outputs.size());
        for (const Output& output : scene.outputs) {
            outputInsertChains_.push_back(std::make_unique<InsertChain>(
                insertsInRowOrder(output), *pluginFactory_, scene.sampleRate, maxFrames,
                scrubEnabled_));
        }
    }
    busInsertChains_.clear();
    if (pluginFactory_ != nullptr) {
        busInsertChains_.reserve(scene.buses.size());
        for (const Bus& bus : scene.buses) {
            busInsertChains_.push_back(std::make_unique<InsertChain>(
                insertsInRowOrder(bus), *pluginFactory_, scene.sampleRate, maxFrames,
                scrubEnabled_));
        }
    }
    // Slot position per chain row for the render row walk: a live-insert
    // row names its position in the row-ordered slot list, every other row
    // runs as a strip step. Stale inserts (no slot) and built-ins take -1.
    // The id travels along so a row with no chain object (no factory)
    // still pushes its Item tap as a wire instead of going silent.
    const auto rowSlotsFor = [](const auto& strip) {
        std::vector<RowSlot> slots(strip.chain.size(), RowSlot{});
        int s = 0;
        for (std::size_t r = 0; r < strip.chain.size(); ++r) {
            if (strip.chain[r].type != pluginrack::ChainItemType::Insert) continue;
            slots[r].id = strip.chain[r].id;
            for (const auto& slot : strip.inserts) {
                if (slot.id == strip.chain[r].id) {
                    slots[r].slot = s++;
                    break;
                }
            }
        }
        return slots;
    };
    channelRowSlots_.clear();
    channelRowSlots_.reserve(scene.channels.size());
    for (const Channel& channel : scene.channels)
        channelRowSlots_.push_back(rowSlotsFor(channel));
    outputRowSlots_.clear();
    outputRowSlots_.reserve(scene.outputs.size());
    for (const Output& output : scene.outputs)
        outputRowSlots_.push_back(rowSlotsFor(output));
    busRowSlots_.clear();
    busRowSlots_.reserve(scene.buses.size());
    for (const Bus& bus : scene.buses) busRowSlots_.push_back(rowSlotsFor(bus));

    dsp_ = std::make_unique<DspState>();
    dsp_->channels.reserve(scene.channels.size());
    for (const Channel& channel : scene.channels) {
        dsp_->channels.push_back(buildStrip(channel, scene.sampleRate, maxFrames));
    }
    dsp_->outputs.reserve(scene.outputs.size());
    for (const Output& output : scene.outputs) {
        dsp_->outputs.push_back(buildStrip(output, scene.sampleRate, maxFrames));
    }
    dsp_->buses.reserve(scene.buses.size());
    for (const Bus& bus : scene.buses) {
        dsp_->buses.push_back(buildStrip(bus, scene.sampleRate, maxFrames));
    }

    stoppedChannels_.assign(channels_.size(), 0);
    disabledOutputs_.assign(outputCount_, 0);

    channelIds_.clear();
    channelIds_.reserve(scene.channels.size());
    for (const Channel& channel : scene.channels) {
        channelIds_.push_back(channel.id);
    }
    outputIds_.clear();
    outputIds_.reserve(scene.outputs.size());
    for (const Output& output : scene.outputs) {
        outputIds_.push_back(output.id);
    }
    busIds_.clear();
    busIds_.reserve(scene.buses.size());
    for (const Bus& bus : scene.buses) {
        busIds_.push_back(bus.id);
    }
    meters_.setTargets(channelIds_.data(), channelIds_.size(),
                       outputIds_.data(), outputIds_.size(),
                       busIds_.data(), busIds_.size());

    // Taps: capture the signal at the point each route/send asked for and
    // delay every path to the output by the widest chain latency, so a dry
    // route and a bus route that started from the same point line up again.
    const int ringCapacity = kMaxTapDelaySamples + maxFrames + 2;
    tapScratch_.assign(static_cast<std::size_t>(maxFrames) * 2, 0.0f);
    auto clampDelay = [](int delay) {
        return delay < 0 ? 0 : (delay > kMaxTapDelaySamples ? kMaxTapDelaySamples : delay);
    };
    // An Item tap is keyed by (type, id): built-in families mint ids
    // independently, so a Dynamics row and a Feedback Suppressor row can both
    // be id 1 and only the type tells their taps apart.
    const auto itemTapKey = [](ChainItemType type, std::uint32_t id) {
        return (static_cast<std::uint64_t>(type) << 32) | id;
    };
    auto computeStripLatency = [&itemTapKey](const Strip& strip, const InsertChain* chain,
                                             double sampleRate,
                                             std::unordered_map<std::uint64_t, int>& itemLatency) {
        // The EQ delay ring runs at an Eq chain row, at that row's position;
        // a strip without the row runs it as the last appended step (see
        // buildStrip) and bills it there. Both paths bill the same expression,
        // matching the live engine's chainLatencySamples.
        int total = 0;
        bool usedEq = false;
        for (std::size_t row = 0; row < strip.chain.size(); ++row) {
            const ChainItem& item = strip.chain[row];
            int added = 0;
            if (item.type == ChainItemType::Insert) {
                added = chain != nullptr ? chain->latencySamples(item.id) : 0;
            } else if (item.type == ChainItemType::Limiter) {
                if (const auto index = findByEffectId(strip.limiterEffects, item.id)) {
                    added = limiterLatencySamples(strip.limiterEffects[*index], sampleRate);
                }
            } else if (item.type == ChainItemType::Multiband) {
                // Live bills multiband lookahead the same way; without this a
                // lookahead row is silent in the alignment and every path
                // through it arrives early.
                if (const auto index = findByEffectId(strip.multibandEffects, item.id)) {
                    const auto& fx = strip.multibandEffects[*index];
                    added = fx.bypassed
                                  ? 0
                                  : multibandLatencySamples(fx, sampleRate);
                }
            } else if (item.type == ChainItemType::SpectralDenoiser) {
                if (const auto index = findByEffectId(strip.spectralDenoiserEffects, item.id)) {
                    added = spectralDenoiserLatencySamples(
                        strip.spectralDenoiserEffects[*index]);
                }
            } else if (item.type == ChainItemType::Delay) {
                if (const auto index = findByEffectId(strip.delayEffects, item.id)) {
                    added = delayLatencySamples(strip.delayEffects[*index], sampleRate);
                }
            } else if (item.type == ChainItemType::Reverb) {
                if (const auto index = findByEffectId(strip.reverbEffects, item.id)) {
                    added = reverbLatencySamples(strip.reverbEffects[*index], sampleRate);
                }
            } else if (item.type == ChainItemType::Saturation) {
                if (const auto index = findByEffectId(strip.saturationEffects, item.id)) {
                    added = saturationLatencySamples(strip.saturationEffects[*index], sampleRate);
                }
            } else if (item.type == ChainItemType::Eq) {
                // Offline keeps only the bypass flag, so it stands in for the
                // live engine's separate eqBypassed argument.
                usedEq = true;
                added = eqLatencySamples(strip.eqEnabled, false, strip.eqDelayMs, sampleRate);
            }
            total += added;
            // Every row can be named by its own (id, type), so each one
            // publishes the running total at its position.
            itemLatency[itemTapKey(item.type, item.id)] = total;
        }
        // An effect with no chain row runs nothing, so it bills nothing. That
        // matches live render, where rows are the only thing that engages a
        // built-in.
        // The EQ's fallback step is appended last by buildStrip(), so it bills
        // last here. The sum is order-independent; the position documents the
        // run order for the next reader.
        if (!usedEq) {
            total += eqLatencySamples(strip.eqEnabled, false, strip.eqDelayMs, sampleRate);
        }
        return total;
    };
    auto addTap = [](std::vector<TapState>& taps, const Tap& tap) {
        for (const TapState& existing : taps) {
            if (existing.tap == tap) {
                return;
            }
        }
        TapState state;
        state.tap = tap;
        taps.push_back(std::move(state));
    };
    auto findTap = [](const std::vector<TapState>& taps, const Tap& tap) -> std::size_t {
        for (std::size_t i = 0; i < taps.size(); ++i) {
            if (taps[i].tap == tap) {
                return i;
            }
        }
        // Every looked-up tap is registered by the addTap passes above, so a
        // miss cannot happen; the sentinel keeps a future caller from silently
        // reading tap 0 (or off the end of an empty vector) if that changes.
        return static_cast<std::size_t>(-1);
    };

    channelTaps_.assign(scene.channels.size(), {});
    for (const Route& route : scene.routes) {
        const std::size_t c = static_cast<std::size_t>(channelIndex[route.channelId]);
        addTap(channelTaps_[c], pluginrack::resolveItemTap(scene.channels[c].chain, route.tap));
    }
    for (const BusSend& send : scene.busSends) {
        const std::size_t c = static_cast<std::size_t>(channelIndex[send.channelId]);
        addTap(channelTaps_[c], pluginrack::resolveItemTap(scene.channels[c].chain, send.tap));
    }
    std::vector<int> channelLatencies(scene.channels.size(), 0);
    for (std::size_t c = 0; c < scene.channels.size(); ++c) {
        std::unordered_map<std::uint64_t, int> itemLatency;
        channelLatencies[c] = computeStripLatency(
            scene.channels[c],
            c < insertChains_.size() ? insertChains_[c].get() : nullptr,
            scene.sampleRate,
            itemLatency);
        for (TapState& state : channelTaps_[c]) {
            if (state.tap.kind == Tap::Kind::Input) {
                state.latencySamples = 0;
            } else if (state.tap.kind == Tap::Kind::Output) {
                state.latencySamples = channelLatencies[c];
            } else {
                // TapState.tap is resolved: a legacy id-only tap was pinned to
                // the first row carrying the id when it was added above.
                const int row =
                    pluginrack::firstChainItemIndex(scene.channels[c].chain, state.tap);
                int latency = channelLatencies[c];
                if (row >= 0) {
                    const ChainItem& item = scene.channels[c].chain[static_cast<std::size_t>(row)];
                    const auto it = itemLatency.find(itemTapKey(item.type, item.id));
                    if (it != itemLatency.end()) latency = it->second;
                }
                state.latencySamples = latency;
            }
            state.ring.prepare(ringCapacity);
        }
    }

    busLatencies_.assign(scene.buses.size(), 0);
    std::vector<std::unordered_map<std::uint64_t, int>> busItemLatency(scene.buses.size());
    for (std::size_t b = 0; b < scene.buses.size(); ++b) {
        busLatencies_[b] = computeStripLatency(
            scene.buses[b],
            b < busInsertChains_.size() ? busInsertChains_[b].get() : nullptr,
            scene.sampleRate,
            busItemLatency[b]);
    }
    // Outputs need the same figures: a destination join partway down an
    // output chain travels only the rows below it.
    std::vector<int> outLatencies(scene.outputs.size(), 0);
    std::vector<std::unordered_map<std::uint64_t, int>> outItemLatency(scene.outputs.size());
    for (std::size_t o = 0; o < scene.outputs.size(); ++o) {
        outLatencies[o] = computeStripLatency(
            scene.outputs[o],
            o < outputInsertChains_.size() ? outputInsertChains_[o].get() : nullptr,
            scene.sampleRate,
            outItemLatency[o]);
    }
    busTaps_.assign(scene.buses.size(), {});
    for (const BusRoute& route : scene.busRoutes) {
        const std::size_t b = static_cast<std::size_t>(busIndex[route.busId]);
        addTap(busTaps_[b], pluginrack::resolveItemTap(scene.buses[b].chain, route.tap));
    }
    for (const BusBusSend& send : scene.busBusSends) {
        const std::size_t f = static_cast<std::size_t>(busIndex[send.fromBusId]);
        addTap(busTaps_[f], pluginrack::resolveItemTap(scene.buses[f].chain, send.tap));
    }
    for (std::size_t b = 0; b < scene.buses.size(); ++b) {
        for (TapState& state : busTaps_[b]) {
            if (state.tap.kind == Tap::Kind::Input) {
                state.latencySamples = 0;
            } else if (state.tap.kind == Tap::Kind::Output) {
                state.latencySamples = busLatencies_[b];
            } else {
                const int row =
                    pluginrack::firstChainItemIndex(scene.buses[b].chain, state.tap);
                int latency = busLatencies_[b];
                if (row >= 0) {
                    const ChainItem& item = scene.buses[b].chain[static_cast<std::size_t>(row)];
                    const auto it = busItemLatency[b].find(itemTapKey(item.type, item.id));
                    if (it != busItemLatency[b].end()) latency = it->second;
                }
                state.latencySamples = latency;
            }
            state.ring.prepare(ringCapacity);
        }
    }

    // Destination joins: a pad names the row the feed ENTERS, so it flows
    // through that row and everything below it. Render runs rows in chain
    // order, so a join waits only for the rows above it, and its downstream
    // travel bills the entry row and everything below. Slot order follows
    // row order. Output joins travel nothing.
    struct ResolvedJoin {
        DestFeedPoint point;
        int downstream = 0;
        bool direct = true; // Input landing: the historical pre-chain sum
    };
    const auto resolveJoin =
        [&](const Strip& strip, const InsertChain* chain,
            int total, const std::unordered_map<std::uint64_t, int>& rowLat,
            const Tap& destTap) -> ResolvedJoin {
        const Tap t = pluginrack::resolveItemTap(strip.chain, destTap);
        // Downstream travel counts every real sample below the join,
        // including the EQ delay line: a feed joining at or above the EQ
        // row traverses it (the line is in the strip's audio path), so
        // shedding it underpads the exit and splits the copy off its
        // direct by the EQ delay. No shed anywhere on this path.
        if (t.kind == Tap::Kind::Input) {
            return {{-1, false}, total, true};
        }
        if (t.kind == Tap::Kind::Output) {
            return {{-1, true}, 0, false};
        }
        const int row = pluginrack::firstChainItemIndex(strip.chain, t);
        if (row < 0) {
            return {{-1, false}, total, true}; // vanished row
        }
        const ChainItem& item = strip.chain[static_cast<std::size_t>(row)];
        // The render walk runs rows in chain order, so a join only needs its
        // entry row: everything above it has run, whatever mix of built-ins
        // and VST slots those rows hold. A stale Insert row (slot gone)
        // still owns a step, like buildStrip. The slot position comes from
        // the row order itself, not the InsertChain object, so a row without
        // a chain (no factory) still lands — and bills — at its own row
        // instead of falling back to the pre-chain sum.
        const auto slotEntry = [&](std::uint32_t id) {
            int s = 0;
            for (const auto& item : strip.chain) {
                if (item.type != pluginrack::ChainItemType::Insert) continue;
                bool named = false;
                for (const auto& slot : strip.inserts) {
                    if (slot.id == item.id) {
                        named = true;
                        break;
                    }
                }
                if (item.id == id) return named ? s : -1;
                if (named) ++s;
            }
            return -1;
        };
        if (item.type == ChainItemType::Insert) {
            const int entry = slotEntry(item.id);
            if (entry < 0) {
                return {{-1, false}, total, true};
            }
            // The entry slot plus everything below it: slots at and below
            // the entry in slot order, built-in rows below via the
            // cumulative figures. The EQ delay line below the entry is real
            // travel, matching the built-in path and live.
            const auto key = itemTapKey(item.type, item.id);
            const auto rit = rowLat.find(key);
            const int rowLatEntry = rit != rowLat.end() ? rit->second : total;
            const int entryLat = chain != nullptr ? chain->latencySamples(item.id) : 0;
            const int after = std::max(0, total - rowLatEntry + entryLat);
            return {{row, false}, after, false};
        }
        const auto it = rowLat.find(itemTapKey(item.type, item.id));
        if (it == rowLat.end()) {
            return {{-1, false}, total, true};
        }
        // rowLatency bills through the entry row; the feed enters before it,
        // so its own row latency travels too, including an EQ line at or
        // below the entry.
        const int rowLatency = it->second;
        int ownRow = rowLatency;
        if (row > 0) {
            const ChainItem& prev = strip.chain[static_cast<std::size_t>(row) - 1];
            const auto pit = rowLat.find(itemTapKey(prev.type, prev.id));
            if (pit != rowLat.end()) ownRow = rowLatency - pit->second;
        }
        const int down = total - (rowLatency - ownRow);
        return {{row, false}, std::max(0, down), false};
    };

    // Resolve every destination join before the alignment pass: the figures
    // below need each feed's downstream travel.
    std::vector<ResolvedJoin> routeJoin(scene.routes.size());
    std::vector<ResolvedJoin> busSendJoin(scene.busSends.size());
    std::vector<ResolvedJoin> busRouteJoin(scene.busRoutes.size());
    std::vector<ResolvedJoin> busBusJoin(scene.busBusSends.size());
    for (std::size_t i = 0; i < scene.routes.size(); ++i) {
        const std::size_t o = static_cast<std::size_t>(outputIndex[scene.routes[i].outputId]);
        routes_[i].destTap =
            pluginrack::resolveItemTap(scene.outputs[o].chain, scene.routes[i].destTap);
        routeJoin[i] = resolveJoin(
            scene.outputs[o],
            o < outputInsertChains_.size() ? outputInsertChains_[o].get() : nullptr,
            outLatencies[o], outItemLatency[o],
            routes_[i].destTap);
    }
    for (std::size_t i = 0; i < scene.busSends.size(); ++i) {
        const std::size_t b = static_cast<std::size_t>(busIndex[scene.busSends[i].busId]);
        busSends_[i].destTap =
            pluginrack::resolveItemTap(scene.buses[b].chain, scene.busSends[i].destTap);
        busSendJoin[i] = resolveJoin(
            scene.buses[b],
            b < busInsertChains_.size() ? busInsertChains_[b].get() : nullptr,
            busLatencies_[b], busItemLatency[b],
            busSends_[i].destTap);
    }
    for (std::size_t i = 0; i < scene.busRoutes.size(); ++i) {
        const std::size_t o = static_cast<std::size_t>(outputIndex[scene.busRoutes[i].outputId]);
        busRoutes_[i].destTap =
            pluginrack::resolveItemTap(scene.outputs[o].chain, scene.busRoutes[i].destTap);
        busRouteJoin[i] = resolveJoin(
            scene.outputs[o],
            o < outputInsertChains_.size() ? outputInsertChains_[o].get() : nullptr,
            outLatencies[o], outItemLatency[o],
            busRoutes_[i].destTap);
    }
    for (std::size_t i = 0; i < scene.busBusSends.size(); ++i) {
        const std::size_t b = static_cast<std::size_t>(busIndex[scene.busBusSends[i].toBusId]);
        busBusSends_[i].destTap =
            pluginrack::resolveItemTap(scene.buses[b].chain, scene.busBusSends[i].destTap);
        busBusJoin[i] = resolveJoin(
            scene.buses[b],
            b < busInsertChains_.size() ? busInsertChains_[b].get() : nullptr,
            busLatencies_[b], busItemLatency[b],
            busBusSends_[i].destTap);
    }

    // Group non-Input joins into per-strip feed buffers, then order each
    // strip's joins by chain position for the segmented render.
    busFeedPoints_.assign(scene.buses.size(), {});
    outputFeedPoints_.assign(scene.outputs.size(), {});
    const auto feedIndex = [](std::vector<DestFeedPoint>& points, const DestFeedPoint& p) {
        for (std::size_t i = 0; i < points.size(); ++i) {
            if (points[i] == p) return i;
        }
        points.push_back(p);
        return points.size() - 1;
    };
    for (std::size_t i = 0; i < scene.routes.size(); ++i) {
        if (routeJoin[i].direct) continue;
        const std::size_t o = static_cast<std::size_t>(outputIndex[scene.routes[i].outputId]);
        routes_[i].destFeed = feedIndex(outputFeedPoints_[o], routeJoin[i].point);
        routes_[i].destJoinsFeed = true;
    }
    for (std::size_t i = 0; i < scene.busSends.size(); ++i) {
        if (busSendJoin[i].direct) continue;
        const std::size_t b = static_cast<std::size_t>(busIndex[scene.busSends[i].busId]);
        busSends_[i].destFeed = feedIndex(busFeedPoints_[b], busSendJoin[i].point);
        busSends_[i].destJoinsFeed = true;
    }
    for (std::size_t i = 0; i < scene.busRoutes.size(); ++i) {
        if (busRouteJoin[i].direct) continue;
        const std::size_t o = static_cast<std::size_t>(outputIndex[scene.busRoutes[i].outputId]);
        busRoutes_[i].destFeed = feedIndex(outputFeedPoints_[o], busRouteJoin[i].point);
        busRoutes_[i].destJoinsFeed = true;
    }
    for (std::size_t i = 0; i < scene.busBusSends.size(); ++i) {
        if (busBusJoin[i].direct) continue;
        const std::size_t b = static_cast<std::size_t>(busIndex[scene.busBusSends[i].toBusId]);
        busBusSends_[i].destFeed = feedIndex(busFeedPoints_[b], busBusJoin[i].point);
        busBusSends_[i].destJoinsFeed = true;
    }
    const auto orderFeeds = [](std::vector<DestFeedPoint>& points) {
        std::vector<std::size_t> order(points.size());
        for (std::size_t i = 0; i < points.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            if (points[a].postFader != points[b].postFader)
                return !points[a].postFader && points[b].postFader;
            return points[a].joinRow < points[b].joinRow;
        });
        return order;
    };
    busFeedOrder_.assign(scene.buses.size(), {});
    outputFeedOrder_.assign(scene.outputs.size(), {});
    for (std::size_t b = 0; b < scene.buses.size(); ++b)
        busFeedOrder_[b] = orderFeeds(busFeedPoints_[b]);
    for (std::size_t o = 0; o < scene.outputs.size(); ++o)
        outputFeedOrder_[o] = orderFeeds(outputFeedPoints_[o]);
    busFeedBase_.assign(scene.buses.size(), 0);
    outputFeedBase_.assign(scene.outputs.size(), 0);
    {
        std::size_t base = 0;
        for (std::size_t b = 0; b < scene.buses.size(); ++b) {
            busFeedBase_[b] = base;
            base += busFeedPoints_[b].size();
        }
        busFeedBuffers_.assign(base * static_cast<std::size_t>(maxFrames) * 2, 0.0f);
        base = 0;
        for (std::size_t o = 0; o < scene.outputs.size(); ++o) {
            outputFeedBase_[o] = base;
            base += outputFeedPoints_[o].size();
        }
        outputFeedBuffers_.assign(base * static_cast<std::size_t>(maxFrames) * 2, 0.0f);
    }
    // Source arrival figures: a channel feed leaves with the channel's
    // alignment; a bus feed leaves with the bus exit figure T below.
    std::vector<int> channelAlignment(scene.channels.size(), 0);
    for (std::size_t c = 0; c < scene.channels.size(); ++c) {
        const auto& strip = scene.channels[c];
        channelAlignment[c] = channelLatencies[c]
            - eqLatencySamples(strip.eqEnabled, false, strip.eqDelayMs, scene.sampleRate);
    }

    // Bus exit figures and the topo render order. T_b is the aligned exit of
    // bus b: the max over its feeds of (arrival + that feed's downstream
    // travel in b). A bus-bus feed's arrival is the source bus exit, so T
    // propagates forward along the topo order; the validator rejects cycles,
    // and a cyclic scene keeps the partial order with the rest appended.
    std::vector<int> busExit(scene.buses.size(), 0);
    for (std::size_t i = 0; i < scene.busSends.size(); ++i) {
        const std::size_t b = static_cast<std::size_t>(busIndex[scene.busSends[i].busId]);
        const std::size_t c = static_cast<std::size_t>(channelIndex[scene.busSends[i].channelId]);
        busExit[b] = std::max(busExit[b], channelAlignment[c] + busSendJoin[i].downstream);
    }
    busProcessOrder_.clear();
    busProcessOrder_.reserve(scene.buses.size());
    {
        std::vector<int> indegree(scene.buses.size(), 0);
        std::vector<std::vector<std::size_t>> edges(scene.buses.size());
        for (const auto& send : busBusSends_) {
            edges[send.fromBusIndex].push_back(send.toBusIndex);
            indegree[send.toBusIndex]++;
        }
        std::vector<std::size_t> queue;
        for (std::size_t b = 0; b < scene.buses.size(); ++b)
            if (indegree[b] == 0) queue.push_back(b);
        for (std::size_t head = 0; head < queue.size(); ++head) {
            const std::size_t b = queue[head];
            busProcessOrder_.push_back(b);
            for (const std::size_t to : edges[b]) {
                if (--indegree[to] == 0) queue.push_back(to);
            }
        }
        for (std::size_t b = 0; b < scene.buses.size(); ++b) {
            if (std::find(busProcessOrder_.begin(), busProcessOrder_.end(), b)
                == busProcessOrder_.end()) {
                busProcessOrder_.push_back(b);
            }
        }
    }
    // Propagate along the render order: a predecessor settles before its
    // successors, so one pass settles every DAG. Cycles keep the max found.
    for (const std::size_t b : busProcessOrder_) {
        for (std::size_t i = 0; i < scene.busBusSends.size(); ++i) {
            const BusBusSendCache& probe = busBusSends_[i];
            if (probe.fromBusIndex != b) continue;
            busExit[probe.toBusIndex] = std::max(
                busExit[probe.toBusIndex], busExit[b] + busBusJoin[i].downstream);
        }
    }
    std::vector<int> outputMax(scene.outputs.size(), 0);
    for (std::size_t i = 0; i < scene.routes.size(); ++i) {
        const RouteCache& probe = routes_[i];
        outputMax[probe.outputIndex] =
            std::max(outputMax[probe.outputIndex],
                     channelAlignment[probe.channelIndex] + routeJoin[i].downstream);
    }
    for (std::size_t i = 0; i < scene.busRoutes.size(); ++i) {
        const BusRouteCache& probe = busRoutes_[i];
        outputMax[probe.outputIndex] =
            std::max(outputMax[probe.outputIndex],
                     busExit[probe.busIndex] + busRouteJoin[i].downstream);
    }

    busCompensation_.clear();
    busCompensation_.resize(scene.buses.size());
    // The compensation ring only serves buses nobody tapped: a tapped bus
    // reads its own tap rings (or the finished buffer), so preparing a second
    // ring for it would push memory nobody reads. Unprepared rings no-op on
    // push and read silence, and the render path only reads compensation for
    // tap-less buses, so leaving those rings cold is safe.
    for (std::size_t b = 0; b < busCompensation_.size(); ++b) {
        const bool tapped =
            b < busTaps_.size() && !busTaps_[b].empty();
        if (!tapped) busCompensation_[b].prepare(ringCapacity);
    }

    for (std::size_t i = 0; i < scene.routes.size(); ++i) {
        RouteCache& cache = routes_[i];
        const std::vector<TapState>& taps = channelTaps_[cache.channelIndex];
        cache.tapIndex = findTap(
            taps, pluginrack::resolveItemTap(
                      scene.channels[cache.channelIndex].chain, scene.routes[i].tap));
        const int tapLatency =
            cache.tapIndex < taps.size() ? taps[cache.tapIndex].latencySamples : 0;
        const int extra = outputMax[cache.outputIndex]
                        - (channelAlignment[cache.channelIndex] + routeJoin[i].downstream);
        cache.delaySamples = clampDelay(
            channelLatencies[cache.channelIndex] - tapLatency + std::max(0, extra));
    }
    for (std::size_t i = 0; i < scene.busSends.size(); ++i) {
        BusSendCache& cache = busSends_[i];
        const std::vector<TapState>& taps = channelTaps_[cache.channelIndex];
        cache.tapIndex = findTap(
            taps, pluginrack::resolveItemTap(
                      scene.channels[cache.channelIndex].chain, scene.busSends[i].tap));
        const int tapLatency =
            cache.tapIndex < taps.size() ? taps[cache.tapIndex].latencySamples : 0;
        const int extra = busExit[cache.busIndex]
                        - (channelAlignment[cache.channelIndex] + busSendJoin[i].downstream);
        cache.delaySamples = clampDelay(
            channelLatencies[cache.channelIndex] - tapLatency + std::max(0, extra));
    }
    for (std::size_t i = 0; i < scene.busRoutes.size(); ++i) {
        BusRouteCache& cache = busRoutes_[i];
        const std::vector<TapState>& taps = busTaps_[cache.busIndex];
        cache.tapIndex = findTap(
            taps, pluginrack::resolveItemTap(
                      scene.buses[cache.busIndex].chain, scene.busRoutes[i].tap));
        const int tapLatency = taps.size() <= cache.tapIndex ? busLatencies_[cache.busIndex]
                                            : taps[cache.tapIndex].latencySamples;
        const int extra = outputMax[cache.outputIndex]
                        - (busExit[cache.busIndex] + busRouteJoin[i].downstream);
        cache.delaySamples = clampDelay(
            busLatencies_[cache.busIndex] - tapLatency + std::max(0, extra));
    }
    for (std::size_t i = 0; i < scene.busBusSends.size(); ++i) {
        BusBusSendCache& cache = busBusSends_[i];
        const std::vector<TapState>& taps = busTaps_[cache.fromBusIndex];
        cache.tapIndex = findTap(
            taps, pluginrack::resolveItemTap(
                      scene.buses[cache.fromBusIndex].chain, scene.busBusSends[i].tap));
        const int tapLatency = taps.size() <= cache.tapIndex ? busLatencies_[cache.fromBusIndex]
                                            : taps[cache.tapIndex].latencySamples;
        const int extra = busExit[cache.toBusIndex]
                        - (busExit[cache.fromBusIndex] + busBusJoin[i].downstream);
        cache.delaySamples = clampDelay(
            busLatencies_[cache.fromBusIndex] - tapLatency + std::max(0, extra));
    }
    return true;
}

bool MixerEngine::prepare(const Scene& scene, const SceneAvailability& availability,
                          int maxBlockFrames, std::string* error) {
    if (!prepare(scene, maxBlockFrames, error)) {
        return false;
    }
    for (const std::uint32_t index : availability.stoppedChannels) {
        if (index < stoppedChannels_.size()) {
            stoppedChannels_[index] = 1;
        }
    }
    for (const std::uint32_t index : availability.disabledOutputs) {
        if (index < disabledOutputs_.size()) {
            disabledOutputs_[index] = 1;
        }
    }
    return true;
}

MixerEngine::StripDsp MixerEngine::buildStrip(const Strip& source, double sampleRate, int maxFrames) {
    StripDsp strip;
    strip.eq.prepare(sampleRate);
    strip.eq.setBands(source.eqBands);
    strip.eq.setDelayMs(source.eqDelayMs);
    strip.eq.setPhaseFlip(source.eqPhaseFlip);
    strip.eqEnabled = source.eqEnabled;

    strip.dynamics.reserve(source.effects.size());
    for (const DynamicsEffect& effect : source.effects) {
        DynamicsProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.dynamics.push_back(std::move(processor));
    }
    strip.multiband.reserve(source.multibandEffects.size());
    for (const MultibandEffect& effect : source.multibandEffects) {
        MultibandProcessor processor;
        processor.prepare(sampleRate, maxFrames);
        processor.setEffect(effect);
        strip.multiband.push_back(std::move(processor));
    }
    strip.deEssers.reserve(source.deEsserEffects.size());
    for (const DeEsserEffect& effect : source.deEsserEffects) {
        DeEsserProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.deEssers.push_back(std::move(processor));
    }
    strip.limiters.reserve(source.limiterEffects.size());
    for (const LimiterEffect& effect : source.limiterEffects) {
        LimiterProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.limiters.push_back(std::move(processor));
    }
    strip.feedbackSuppressors.reserve(source.feedbackSuppressorEffects.size());
    for (const FeedbackSuppressorEffect& effect : source.feedbackSuppressorEffects) {
        FeedbackSuppressorProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.feedbackSuppressors.push_back(std::move(processor));
    }
    strip.spectralDenoisers.reserve(source.spectralDenoiserEffects.size());
    for (const SpectralDenoiserEffect& effect : source.spectralDenoiserEffects) {
        SpectralDenoiserProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.spectralDenoisers.push_back(std::move(processor));
    }
    strip.delays.reserve(source.delayEffects.size());
    for (const DelayEffect& effect : source.delayEffects) {
        DelayProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.delays.push_back(std::move(processor));
    }
    strip.reverbs.reserve(source.reverbEffects.size());
    for (const ReverbEffect& effect : source.reverbEffects) {
        ReverbProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.reverbs.push_back(std::move(processor));
    }
    strip.saturations.reserve(source.saturationEffects.size());
    for (const SaturationEffect& effect : source.saturationEffects) {
        SaturationProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.saturations.push_back(std::move(processor));
    }

    strip.generators.reserve(source.generatorEffects.size());
    for (const GeneratorEffect& effect : source.generatorEffects) {
        GeneratorProcessor processor;
        processor.prepare(sampleRate);
        processor.setEffect(effect);
        strip.generators.push_back(std::move(processor));
    }

    // Resolve the running order once. The scene's chain names effects by id;
    // an effect the chain leaves out does not run at all, matching live render,
    // where a row is the only thing that engages a built-in. Inserts render
    // through their own InsertChain and are skipped here. The EQ keeps a row
    // like live render, because that row runs it in place; without a row it
    // runs as the last appended step, the same place the live engine's
    // fallback pass runs it.
    bool usedEq = false;
    for (std::size_t row = 0; row < source.chain.size(); ++row) {
        const ChainItem& item = source.chain[row];
        // An item tap names a row by (id, type); a duplicate row of the same
        // family must not push the ring. Same rule as
        // pluginrack::firstChainItemIndex.
        const bool tapOwned =
            pluginrack::firstChainItemIndex(source.chain, item) == static_cast<int>(row);
        auto addStep = [&strip, &item, tapOwned](std::size_t index) {
            strip.steps.push_back({item.type, index, item.id, tapOwned});
        };
        switch (item.type) {
        case ChainItemType::Dynamics:
            if (const auto index = findByEffectId(source.effects, item.id)) {
                addStep(*index);
            } else {
                // Stale row the validator tolerated: keep the slot so a tap
                // aimed at it still sees the signal at this chain position.
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::Multiband:
            if (const auto index = findByEffectId(source.multibandEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::DeEsser:
            if (const auto index = findByEffectId(source.deEsserEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::Limiter:
            if (const auto index = findByEffectId(source.limiterEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::FeedbackSuppressor:
            if (const auto index = findByEffectId(source.feedbackSuppressorEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::SpectralDenoiser:
            if (const auto index = findByEffectId(source.spectralDenoiserEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::Generator:
            if (const auto index = findByEffectId(source.generatorEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::Delay:
            if (const auto index = findByEffectId(source.delayEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::Reverb:
            if (const auto index = findByEffectId(source.reverbEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::Saturation:
            if (const auto index = findByEffectId(source.saturationEffects, item.id)) {
                addStep(*index);
            } else {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        case ChainItemType::Eq:
            // Like live render, the EQ runs at this row when one exists. The
            // sentinel index marks a row that owns no processor; the step loop
            // probes the strip's single EqEngine instead.
            usedEq = true;
            addStep(static_cast<std::size_t>(-1));
            break;
        case ChainItemType::Insert:
            // Live inserts are tapped by the InsertChain itself; a row whose
            // slot is gone still needs its position in the step order.
            if (!findByEffectId(source.inserts, item.id)) {
                addStep(static_cast<std::size_t>(-1));
            }
            break;
        }
    }
    // The EQ has no processor vector to scan, so its unchained fallback is a
    // single step closing the appended order, matching the live engine's
    // fallback pass. The sentinel index and the cleared tap flag
    // keep it from owning an item tap: with no row there is no id to name it.
    // The step is appended even while the strip is bypassed: the EQ can be
    // enabled after prepare (setChannelEqBypassed), and the live engine picks
    // that up because it re-reads eqBypassed every block. processStrip gates
    // the step on strip.eqEnabled and computeStripLatency bills
    // eqLatencySamples(strip.eqEnabled, ...), which is 0 while disabled, so a
    // dormant step neither processes nor delays anything.
    if (!usedEq) {
        strip.steps.push_back({ChainItemType::Eq, static_cast<std::size_t>(-1), 0, false});
    }
    return strip;
}

void MixerEngine::processStrip(StripDsp& strip, float* left, float* right, int frames,
                               void (*afterStep)(void*, ChainItemType, std::uint32_t),
                               void* ctx) {
    processStripRange(strip, left, right, frames, 0, strip.steps.size(), afterStep, ctx);
}

void MixerEngine::processStripRange(StripDsp& strip, float* left, float* right, int frames,
                                    std::size_t begin, std::size_t end,
                                    void (*afterStep)(void*, ChainItemType, std::uint32_t),
                                    void* ctx) {
    const std::size_t count = strip.steps.size();
    if (begin >= count) {
        return;
    }
    if (end > count) {
        end = count;
    }
    for (std::size_t s = begin; s < end; ++s) {
        const Step& step = strip.steps[s];
        switch (step.type) {
        case ChainItemType::Dynamics:
            if (step.index < strip.dynamics.size()) strip.dynamics[step.index].process(left, right, frames);
            break;
        case ChainItemType::Multiband:
            if (step.index < strip.multiband.size()) strip.multiband[step.index].process(left, right, frames);
            break;
        case ChainItemType::DeEsser:
            if (step.index < strip.deEssers.size()) strip.deEssers[step.index].process(left, right, frames);
            break;
        case ChainItemType::Limiter:
            if (step.index < strip.limiters.size()) strip.limiters[step.index].process(left, right, frames);
            break;
        case ChainItemType::FeedbackSuppressor:
            if (step.index < strip.feedbackSuppressors.size()) strip.feedbackSuppressors[step.index].process(left, right, frames);
            break;
        case ChainItemType::SpectralDenoiser:
            if (step.index < strip.spectralDenoisers.size()) strip.spectralDenoisers[step.index].process(left, right, frames);
            break;
        case ChainItemType::Generator:
            if (step.index < strip.generators.size()) strip.generators[step.index].process(left, right, frames);
            break;
        case ChainItemType::Delay:
            if (step.index < strip.delays.size()) strip.delays[step.index].process(left, right, frames);
            break;
        case ChainItemType::Reverb:
            if (step.index < strip.reverbs.size()) strip.reverbs[step.index].process(left, right, frames);
            break;
        case ChainItemType::Saturation:
            if (step.index < strip.saturations.size()) strip.saturations[step.index].process(left, right, frames);
            break;
        case ChainItemType::Eq:
            // Same order as live render: the EQ runs at the row, and its tap
            // below sees the post-EQ signal. A strip without the row reaches
            // this case through the fallback step buildStrip appends last.
            if (strip.eqEnabled) {
                flushNonFinite(left, right, frames);
                strip.eq.process(left, right, frames);
            }
            break;
        case ChainItemType::Insert:
            break;
        }
        if (afterStep != nullptr && step.tapOwned) {
            afterStep(ctx, step.type, step.id);
        }
    }
}

void MixerEngine::pushItemTap(void* ctx, ChainItemType type, std::uint32_t itemId) {
    auto* push = static_cast<TapPush*>(ctx);
    for (TapState& state : *push->taps) {
        if (state.tap.kind == Tap::Kind::Item && state.tap.itemId == itemId
            && (!state.tap.hasItemType || state.tap.itemType == type)) {
            state.ring.push(push->left, push->right, push->frames);
        }
    }
}

void MixerEngine::pushInsertTap(void* ctx, std::uint32_t itemId) {
    // InsertChain pushes per slot id; the tap must name an Insert row, not a
    // built-in row that happens to share the id.
    pushItemTap(ctx, ChainItemType::Insert, itemId);
}

void MixerEngine::setChannelEq(int ch, const std::vector<EqBand>& bands) {    if (dsp_ == nullptr) {
        return;
    }
    std::scoped_lock lock(dsp_->mutex);
    if (ch < 0 || static_cast<std::size_t>(ch) >= dsp_->channels.size()) {
        return;
    }
    dsp_->channels[static_cast<std::size_t>(ch)].eq.setBands(bands);
}

void MixerEngine::setOutputEq(int out, const std::vector<EqBand>& bands) {
    if (dsp_ == nullptr) {
        return;
    }
    std::scoped_lock lock(dsp_->mutex);
    if (out < 0 || static_cast<std::size_t>(out) >= dsp_->outputs.size()) {
        return;
    }
    dsp_->outputs[static_cast<std::size_t>(out)].eq.setBands(bands);
}

void MixerEngine::setChannelEqBypassed(int ch, bool bypassed) {
    if (dsp_ == nullptr) {
        return;
    }
    std::scoped_lock lock(dsp_->mutex);
    if (ch < 0 || static_cast<std::size_t>(ch) >= dsp_->channels.size()) {
        return;
    }
    StripDsp& strip = dsp_->channels[static_cast<std::size_t>(ch)];
    strip.eqEnabled = !bypassed;
    if (bypassed) {
        strip.eq.reset();
    }
}

void MixerEngine::setOutputEqBypassed(int out, bool bypassed) {
    if (dsp_ == nullptr) {
        return;
    }
    std::scoped_lock lock(dsp_->mutex);
    if (out < 0 || static_cast<std::size_t>(out) >= dsp_->outputs.size()) {
        return;
    }
    StripDsp& strip = dsp_->outputs[static_cast<std::size_t>(out)];
    strip.eqEnabled = !bypassed;
    if (bypassed) {
        strip.eq.reset();
    }
}

void MixerEngine::render(std::span<const AudioBlock> channelInputs,
                         std::span<AudioBlock> outputBlocks) noexcept {
    const std::size_t numChannels = std::min(channelInputs.size(), channels_.size());
    const std::size_t numOutputs = std::min(outputBlocks.size(), outputCount_);
    const int maxFrames = maxBlockFrames_;
    if (maxFrames <= 0 || numChannels == 0 || numOutputs == 0) {
        // The caller hands these blocks over expecting to write. Silencing
        // them here stops whatever was in the buffer from playing on.
        for (AudioBlock& block : outputBlocks) {
            if (block.channels == nullptr || block.numFrames <= 0) {
                continue;
            }
            for (int c = 0; c < block.numChannels; ++c) {
                if (block.channels[c] != nullptr) {
                    std::fill(block.channels[c], block.channels[c] + block.numFrames, 0.0f);
                }
            }
        }
        return;
    }

    for (std::size_t o = 0; o < numOutputs; ++o) {
        const int frames = clampFrames(outputBlocks[o].numFrames, maxFrames);
        float* accLeft = accumulators_.data() + (o * 2) * static_cast<std::size_t>(maxFrames);
        float* accRight = accLeft + maxFrames;
        for (int i = 0; i < frames; ++i) {
            accLeft[i] = 0.0f;
            accRight[i] = 0.0f;
        }
    }
    if (listenActive_) {
        std::fill(monitorScratch_.begin(), monitorScratch_.end(), 0.0f);
    }
    // Destination feed buffers hold mid/post-chain joins; the strip walk
    // adds them at their join points below.
    std::fill(busFeedBuffers_.begin(), busFeedBuffers_.end(), 0.0f);
    std::fill(outputFeedBuffers_.begin(), outputFeedBuffers_.end(), 0.0f);
    const std::size_t feedStride = static_cast<std::size_t>(maxFrames) * 2;

    int blockFrames = 0;
    for (std::size_t c = 0; c < numChannels; ++c) {
        const int frames = clampFrames(channelInputs[c].numFrames, maxFrames);
        if (frames > blockFrames) {
            blockFrames = frames;
        }
    }
    for (std::size_t o = 0; o < numOutputs; ++o) {
        const int frames = clampFrames(outputBlocks[o].numFrames, maxFrames);
        if (frames > blockFrames) {
            blockFrames = frames;
        }
    }
    meters_.advance(blockFrames, sampleRate_);
    if (recorder_ != nullptr) recorder_->beginBlock(blockFrames);

    auto pushTapKind = [&](std::vector<TapState>& taps, Tap::Kind kind,
                           std::uint32_t itemId, float* left, float* right, int frames) {
        for (TapState& state : taps) {
            if (state.tap.kind == kind &&
                (kind != Tap::Kind::Item || state.tap.itemId == itemId)) {
                state.ring.push(left, right, frames);
            }
        }
    };

    for (std::size_t c = 0; c < numChannels; ++c) {
        const AudioBlock& input = channelInputs[c];
        const ChannelCache& cache = channels_[c];
        const int frames = clampFrames(input.numFrames, maxFrames);
        float* scratchLeft = scratch_.data() + (c * 2) * static_cast<std::size_t>(maxFrames);
        float* scratchRight = scratchLeft + maxFrames;
        const bool silenced = cache.muted || (anySolo_ && !listenActive_ && !cache.soloed) ||
                                (c < stoppedChannels_.size() && stoppedChannels_[c] != 0);
        const bool stopped = c < stoppedChannels_.size() && stoppedChannels_[c] != 0;
        const bool isMono = input.numChannels == 1;
        const bool isStereo = input.numChannels == 2;
        const bool hasMono =
            isMono && input.channels != nullptr && input.channels[0] != nullptr;
        const bool hasStereo = isStereo && input.channels != nullptr &&
                               input.channels[0] != nullptr && input.channels[1] != nullptr;
        if (hasMono) {
            // Mono-block upmix is intentional per spec section 3.2.
            const float* mono = input.channels[0];
            for (int i = 0; i < frames; ++i) {
                scratchLeft[i] = mono[i];
                scratchRight[i] = mono[i];
            }
        } else if (hasStereo) {
            const float* inLeft = input.channels[0];
            const float* inRight = input.channels[1];
            for (int i = 0; i < frames; ++i) {
                scratchLeft[i] = inLeft[i];
                scratchRight[i] = inRight[i];
            }
        } else {
            for (int i = 0; i < frames; ++i) {
                scratchLeft[i] = 0.0f;
                scratchRight[i] = 0.0f;
            }
        }
        // Trim sits at the strip input, ahead of the Input tap and every chain
        // row, like the live engine: dynamics and VSTs see the trimmed level.
        if (cache.trim != 1.0f) {
            for (int i = 0; i < frames; ++i) {
                scratchLeft[i] *= cache.trim;
                scratchRight[i] *= cache.trim;
            }
        }
        // A stopped channel that already has silence at its input has nothing
        // to compute. Skip the strip and the VST run, but still advance every
        // tap the channel owns so the pre-fader timelines of routes and sends
        // stay aligned; scratch is all zeros here, so these are the same
        // values the per-step taps would have seen. Muted-but-not-stopped
        // channels keep running: their pre-fader taps must still pass audio.
        bool idleStopped = stopped;
        if (idleStopped) {
            for (int i = 0; i < frames; ++i) {
                if (scratchLeft[i] != 0.0f || scratchRight[i] != 0.0f) {
                    idleStopped = false;
                    break;
                }
            }
        }
        if (idleStopped) {
            if (c < channelTaps_.size()) {
                for (TapState& state : channelTaps_[c]) {
                    state.ring.push(scratchLeft, scratchRight, frames);
                }
            }
            if (recorder_ != nullptr && c < channelIds_.size()) {
                recorder_->pushBlock(RecordSourceKind::Channel, channelIds_[c],
                                     scratchLeft, scratchRight, frames);
            }
            if (c < channelIds_.size()) {
                meters_.observeChannelRealtime(channelIds_[c], 0.0f);
            }
            continue;
        }
        if (c < channelTaps_.size()) {
            pushTapKind(channelTaps_[c], Tap::Kind::Input, 0,
                        scratchLeft, scratchRight, frames);
        }
        // One row walk in chain order: a VST row runs its slot, every other
        // row runs its strip step. The lock only spans the run so bypass and
        // band swaps never race a live filter. Taps captured mid-walk see
        // the same order the row-cumulative billing assumes: built-ins first
        // would capture a row below a VST before that VST has run.
        InsertChain* chVst =
            c < insertChains_.size() ? insertChains_[c].get() : nullptr;
        // Prepare fills one row map per strip, so this is only empty on a
        // path that never prepared; an empty map runs no rows, like a strip
        // with no chain.
        static const std::vector<RowSlot> kNoRows;
        const std::vector<RowSlot>& chRowSlot =
            c < channelRowSlots_.size() ? channelRowSlots_[c] : kNoRows;
        float* scratchPtrs[2] = {scratchLeft, scratchRight};
        AudioBlock scratchBlock{scratchPtrs, 2, frames};
        TapPush push{c < channelTaps_.size() ? &channelTaps_[c] : nullptr,
                     scratchLeft, scratchRight, frames};
        std::unique_lock<std::mutex> chDspLock;
        if (dsp_ != nullptr) chDspLock = std::unique_lock<std::mutex>(dsp_->mutex);
        std::size_t chStep = 0;
        const std::size_t chSteps =
            (dsp_ != nullptr && c < dsp_->channels.size())
                ? dsp_->channels[c].steps.size()
                : 0;
        for (std::size_t r = 0; r < chRowSlot.size(); ++r) {
            const int slot = chRowSlot[r].slot;
            if (slot >= 0 && chVst != nullptr) {
                chVst->processSlotRange(
                    scratchBlock, static_cast<std::size_t>(slot),
                    static_cast<std::size_t>(slot) + 1,
                    c < channelTaps_.size() ? &MixerEngine::pushInsertTap : nullptr, &push);
            } else if (slot >= 0) {
                // No chain object (no factory): the row is a wire — nothing
                // processes, but the Item tap still captures the signal at
                // this chain position instead of going silent.
                if (c < channelTaps_.size())
                    pushInsertTap(&push, chRowSlot[r].id);
            } else if (chStep < chSteps) {
                processStripRange(dsp_->channels[c], scratchLeft, scratchRight, frames,
                                  chStep, chStep + 1,
                                  c < channelTaps_.size() ? &MixerEngine::pushItemTap : nullptr,
                                  &push);
                ++chStep;
            }
            // Quarantine each row before the next sees it, like the
            // strip-boundary scrub below.
            if (scrubEnabled_) {
                scrubbedSamples_ += static_cast<std::uint64_t>(
                    scrubNonFinite(scratchLeft, scratchRight, frames));
            }
        }
        // Steps past every row: the EQ fallback buildStrip appends when no
        // Eq row owns it.
        if (chStep < chSteps) {
            processStripRange(dsp_->channels[c], scratchLeft, scratchRight, frames,
                              chStep, chSteps,
                              c < channelTaps_.size() ? &MixerEngine::pushItemTap : nullptr,
                              &push);
        }
        if (scrubEnabled_) {
            scrubbedSamples_ += static_cast<std::uint64_t>(
                scrubNonFinite(scratchLeft, scratchRight, frames));
        }
        // PFL: soloed channels join the monitor sum before the fader (and
        // regardless of mute, like a console).
        const bool listenFeed = listenActive_ && anySolo_ && cache.soloed &&
                                !(c < stoppedChannels_.size() && stoppedChannels_[c] != 0);
        if (listenFeed && !listenAfterFader_) {
            float* monLeft = monitorScratch_.data();
            float* monRight = monLeft + maxFrames;
            for (int i = 0; i < frames; ++i) {
                monLeft[i] += scratchLeft[i];
                monRight[i] += scratchRight[i];
            }
        }
        if (recorder_ != nullptr && c < channelIds_.size() &&
            recorder_->tapPoint() == RecordTapPoint::PreFader) {
            recorder_->pushBlock(RecordSourceKind::Channel, channelIds_[c],
                                 scratchLeft, scratchRight, frames);
        }
        if (silenced || cache.gain == 0.0f) {
            for (int i = 0; i < frames; ++i) {
                scratchLeft[i] = 0.0f;
                scratchRight[i] = 0.0f;
            }
        } else {
            const float leftScale = cache.gain * cache.panLeft;
            const float rightScale = cache.gain * cache.panRight;
            for (int i = 0; i < frames; ++i) {
                scratchLeft[i] *= leftScale;
                scratchRight[i] *= rightScale;
            }
        }
        if (listenFeed && listenAfterFader_) {
            float* monLeft = monitorScratch_.data();
            float* monRight = monLeft + maxFrames;
            for (int i = 0; i < frames; ++i) {
                monLeft[i] += scratchLeft[i];
                monRight[i] += scratchRight[i];
            }
        }
        if (c < channelTaps_.size()) {
            pushTapKind(channelTaps_[c], Tap::Kind::Output, 0,
                        scratchLeft, scratchRight, frames);
        }
        if (recorder_ != nullptr && c < channelIds_.size() &&
            recorder_->tapPoint() == RecordTapPoint::PostFader) {
            recorder_->pushBlock(RecordSourceKind::Channel, channelIds_[c],
                                 scratchLeft, scratchRight, frames);
        }
        float channelPeak = 0.0f;
        for (int i = 0; i < frames; ++i) {
            const float left = std::fabs(scratchLeft[i]);
            const float right = std::fabs(scratchRight[i]);
            if (left > channelPeak) {
                channelPeak = left;
            }
            if (right > channelPeak) {
                channelPeak = right;
            }
        }
        if (c < channelIds_.size()) {
            meters_.observeChannelRealtime(channelIds_[c], channelPeak);
        }
    }

    for (const RouteCache& route : routes_) {
        if (route.channelIndex >= numChannels || route.outputIndex >= numOutputs) {
            continue;
        }
        if (route.sendGainL == 0.0f && route.sendGainR == 0.0f) {
            continue;
        }
        const int channelFrames =
            clampFrames(channelInputs[route.channelIndex].numFrames, maxFrames);
        const int outputFrames =
            clampFrames(outputBlocks[route.outputIndex].numFrames, maxFrames);
        const int frames = channelFrames < outputFrames ? channelFrames : outputFrames;
        const float* scratchLeft =
            scratch_.data() + (route.channelIndex * 2) * static_cast<std::size_t>(maxFrames);
        const float* scratchRight = scratchLeft + maxFrames;
        const bool tapped = route.channelIndex < channelTaps_.size() &&
                            route.tapIndex < channelTaps_[route.channelIndex].size() &&
                            (route.delaySamples > 0 ||
                             channelTaps_[route.channelIndex][route.tapIndex].tap.kind !=
                                 Tap::Kind::Output);
        if (tapped) {
            float* tapLeft = tapScratch_.data();
            float* tapRight = tapLeft + maxFrames;
            // The ring holds the channel's own frames; a shorter reader
            // starts its window that many samples later so sample zero
            // still reads the block head instead of its tail.
            channelTaps_[route.channelIndex][route.tapIndex].ring.read(
                route.delaySamples + (channelFrames - frames), tapLeft, tapRight, frames);
            scratchLeft = tapLeft;
            scratchRight = tapRight;
        }
        float* accLeft =
            accumulators_.data() + (route.outputIndex * 2) * static_cast<std::size_t>(maxFrames);
        float* accRight = accLeft + maxFrames;
        if (route.destJoinsFeed) {
            float* feed = outputFeedBuffers_.data()
                        + (outputFeedBase_[route.outputIndex] + route.destFeed) * feedStride;
            accLeft = feed;
            accRight = feed + maxFrames;
        }
        for (int i = 0; i < frames; ++i) {
            accLeft[i] += scratchLeft[i] * route.sendGainL;
            accRight[i] += scratchRight[i] * route.sendGainR;
        }
    }

    // Buses: sum their channel sends from the post-fader scratch buffers, run
    // the bus strip, inserts and fader, then add the result to the outputs.
    // Side-chain taps are a live-engine feature; this path is audio only.
    const std::size_t numBuses = buses_.size();
    for (std::size_t b = 0; b < numBuses; ++b) {
        float* busLeft =
            busBuffers_.data() + (b * 2) * static_cast<std::size_t>(maxFrames);
        float* busRight = busLeft + maxFrames;
        for (int i = 0; i < blockFrames; ++i) {
            busLeft[i] = 0.0f;
            busRight[i] = 0.0f;
        }
    }
    for (const BusSendCache& send : busSends_) {
        if (send.channelIndex >= numChannels || send.busIndex >= numBuses) {
            continue;
        }
        if (send.sendGainL == 0.0f && send.sendGainR == 0.0f) {
            continue;
        }
        const int channelFrames =
            clampFrames(channelInputs[send.channelIndex].numFrames, maxFrames);
        const int frames = channelFrames < blockFrames ? channelFrames : blockFrames;
        const float* scratchLeft =
            scratch_.data() + (send.channelIndex * 2) * static_cast<std::size_t>(maxFrames);
        const float* scratchRight = scratchLeft + maxFrames;
        const bool tapped = send.channelIndex < channelTaps_.size() &&
                            send.tapIndex < channelTaps_[send.channelIndex].size() &&
                            (send.delaySamples > 0 ||
                             channelTaps_[send.channelIndex][send.tapIndex].tap.kind !=
                                 Tap::Kind::Output);
        if (tapped) {
            float* tapLeft = tapScratch_.data();
            float* tapRight = tapLeft + maxFrames;
            // Same head-alignment as the route read: the ring holds the
            // channel's own frames, not the bus block's.
            channelTaps_[send.channelIndex][send.tapIndex].ring.read(
                send.delaySamples + (channelFrames - frames), tapLeft, tapRight, frames);
            scratchLeft = tapLeft;
            scratchRight = tapRight;
        }
        float* busLeft =
            busBuffers_.data() + (send.busIndex * 2) * static_cast<std::size_t>(maxFrames);
        float* busRight = busLeft + maxFrames;
        if (send.destJoinsFeed) {
            float* feed = busFeedBuffers_.data()
                        + (busFeedBase_[send.busIndex] + send.destFeed) * feedStride;
            busLeft = feed;
            busRight = feed + maxFrames;
        }
        for (int i = 0; i < frames; ++i) {
            busLeft[i] += scratchLeft[i] * send.sendGainL;
            busRight[i] += scratchRight[i] * send.sendGainR;
        }
    }
    // Buses run in topo order so a bus-bus feed reads a source the same
    // block already built. Each bus sums its channel sends (above) plus its
    // bus feeds, then runs trim, strip, inserts and fader, publishing its
    // taps as it goes. No allocation here: the order lives in prepare.
    const bool useOrder = busProcessOrder_.size() == numBuses;
    for (std::size_t k = 0; k < numBuses; ++k) {
        const std::size_t b = useOrder ? busProcessOrder_[k] : k;
        for (const BusBusSendCache& send : busBusSends_) {
            if (send.toBusIndex != b || send.fromBusIndex >= numBuses) {
                continue;
            }
            if (send.sendGainL == 0.0f && send.sendGainR == 0.0f) {
                continue;
            }
            const bool tapped = send.fromBusIndex < busTaps_.size()
                                && !busTaps_[send.fromBusIndex].empty()
                                && send.tapIndex < busTaps_[send.fromBusIndex].size()
                                && (send.delaySamples > 0
                                    || busTaps_[send.fromBusIndex][send.tapIndex].tap.kind
                                           != Tap::Kind::Output);
            const float* feedLeft =
                busBuffers_.data() + (send.fromBusIndex * 2) * static_cast<std::size_t>(maxFrames);
            const float* feedRight = feedLeft + maxFrames;
            if (tapped) {
                float* tapLeft = tapScratch_.data();
                float* tapRight = tapLeft + maxFrames;
                busTaps_[send.fromBusIndex][send.tapIndex].ring.read(
                    send.delaySamples, tapLeft, tapRight, blockFrames);
                feedLeft = tapLeft;
                feedRight = tapRight;
            }
            float* busLeft =
                busBuffers_.data() + (b * 2) * static_cast<std::size_t>(maxFrames);
            float* busRight = busLeft + maxFrames;
            if (send.destJoinsFeed) {
                float* feed = busFeedBuffers_.data()
                            + (busFeedBase_[send.toBusIndex] + send.destFeed) * feedStride;
                busLeft = feed;
                busRight = feed + maxFrames;
            }
            for (int i = 0; i < blockFrames; ++i) {
                busLeft[i] += feedLeft[i] * send.sendGainL;
                busRight[i] += feedRight[i] * send.sendGainR;
            }
        }
        float* busLeft =
            busBuffers_.data() + (b * 2) * static_cast<std::size_t>(maxFrames);
        float* busRight = busLeft + maxFrames;
        const float trim = b < buses_.size() ? buses_[b].trim : 1.0f;
        if (trim != 1.0f) {
            for (int i = 0; i < blockFrames; ++i) {
                busLeft[i] *= trim;
                busRight[i] *= trim;
            }
        }
        if (b < busTaps_.size()) {
            pushTapKind(busTaps_[b], Tap::Kind::Input, 0, busLeft, busRight, blockFrames);
        }
        // One row walk in chain order: each row runs its slot or its strip
        // step, and destination feeds join before their row runs. Taps
        // captured mid-walk see the same order the row-cumulative billing
        // assumes.
        TapPush busPush{b < busTaps_.size() ? &busTaps_[b] : nullptr,
                        busLeft, busRight, blockFrames};
        float* busChainPtrs[2] = {busLeft, busRight};
        AudioBlock busBlock{busChainPtrs, 2, blockFrames};
        const std::size_t busSteps =
            (dsp_ != nullptr && b < dsp_->buses.size()) ? dsp_->buses[b].steps.size() : 0;
        InsertChain* busVst =
            b < busInsertChains_.size() ? busInsertChains_[b].get() : nullptr;
        static const std::vector<RowSlot> kNoBusRows;
        static const std::vector<std::size_t> kNoBusOrder;
        const std::vector<RowSlot>& busRowSlot =
            b < busRowSlots_.size() ? busRowSlots_[b] : kNoBusRows;
        std::unique_lock<std::mutex> busDspLock;
        if (dsp_ != nullptr) busDspLock = std::unique_lock<std::mutex>(dsp_->mutex);
        const auto joinBusFeed = [&](std::size_t k) {
            float* feed = busFeedBuffers_.data()
                        + (busFeedBase_[b] + k) * feedStride;
            for (int i = 0; i < blockFrames; ++i) {
                busLeft[i] += feed[i];
                busRight[i] += feed[maxFrames + i];
            }
        };
        const std::vector<std::size_t>& busOrder =
            b < busFeedOrder_.size() ? busFeedOrder_[b] : kNoBusOrder;
        std::size_t busFeedCursor = 0;
        std::size_t busStep = 0;
        for (std::size_t r = 0; r < busRowSlot.size(); ++r) {
            while (busFeedCursor < busOrder.size()
                   && !busFeedPoints_[b][busOrder[busFeedCursor]].postFader
                   && busFeedPoints_[b][busOrder[busFeedCursor]].joinRow
                          == static_cast<int>(r)) {
                joinBusFeed(busOrder[busFeedCursor++]);
            }
            const int slot = busRowSlot[r].slot;
            if (slot >= 0 && busVst != nullptr) {
                busVst->processSlotRange(
                    busBlock, static_cast<std::size_t>(slot),
                    static_cast<std::size_t>(slot) + 1,
                    b < busTaps_.size() ? &MixerEngine::pushInsertTap : nullptr,
                    b < busTaps_.size() ? &busPush : nullptr);
            } else if (slot >= 0) {
                // No chain object (no factory): the row is a wire — nothing
                // processes, but the Item tap still captures the signal at
                // this chain position instead of going silent.
                if (b < busTaps_.size()) pushInsertTap(&busPush, busRowSlot[r].id);
            } else if (busStep < busSteps) {
                processStripRange(dsp_->buses[b], busLeft, busRight, blockFrames,
                                  busStep, busStep + 1,
                                  b < busTaps_.size() ? &MixerEngine::pushItemTap : nullptr,
                                  b < busTaps_.size() ? &busPush : nullptr);
                ++busStep;
            }
            if (scrubEnabled_) {
                scrubbedSamples_ += static_cast<std::uint64_t>(
                    scrubNonFinite(busLeft, busRight, blockFrames));
            }
        }
        // Steps past every row: the EQ fallback buildStrip appends when no
        // Eq row owns it.
        if (busStep < busSteps) {
            processStripRange(dsp_->buses[b], busLeft, busRight, blockFrames,
                              busStep, busSteps,
                              b < busTaps_.size() ? &MixerEngine::pushItemTap : nullptr,
                              b < busTaps_.size() ? &busPush : nullptr);
            if (scrubEnabled_) {
                scrubbedSamples_ += static_cast<std::uint64_t>(
                    scrubNonFinite(busLeft, busRight, blockFrames));
            }
        }
        const BusCache& cache = buses_[b];
        const float gain = cache.muted ? 0.0f : cache.gain;
        for (int i = 0; i < blockFrames; ++i) {
            busLeft[i] *= gain;
            busRight[i] *= gain;
        }
        // Post-fader joins land after the fader, so a muted bus stays silent.
        // They also land after the last scrub, so quarantine the feed span
        // first: an Input tap can inject raw input here.
        if (!cache.muted && b < busFeedOrder_.size()) {
            for (const std::size_t fk : busFeedOrder_[b]) {
                if (!busFeedPoints_[b][fk].postFader) continue;
                if (scrubEnabled_) {
                    float* feed = busFeedBuffers_.data()
                                + (busFeedBase_[b] + fk) * feedStride;
                    scrubbedSamples_ += static_cast<std::uint64_t>(
                        scrubNonFinite(feed, feed + maxFrames, blockFrames));
                }
                joinBusFeed(fk);
            }
        }
        float busPeak = 0.0f;
        for (int i = 0; i < blockFrames; ++i) {
            const float left = std::fabs(busLeft[i]);
            const float right = std::fabs(busRight[i]);
            if (left > busPeak) {
                busPeak = left;
            }
            if (right > busPeak) {
                busPeak = right;
            }
        }
        if (b < busIds_.size()) {
            meters_.observeBusRealtime(busIds_[b], busPeak);
            if (recorder_ != nullptr) {
                recorder_->pushBlock(RecordSourceKind::Bus, busIds_[b], busLeft, busRight,
                                     blockFrames);
            }
        }
        // The Output tap observes post-fader including Output-point joins, so
        // a tapped and an untapped Output read see the same signal.
        if (b < busTaps_.size()) {
            pushTapKind(busTaps_[b], Tap::Kind::Output, 0, busLeft, busRight, blockFrames);
        }
        if (b < busCompensation_.size()) {
            busCompensation_[b].push(busLeft, busRight, blockFrames);
        }
    }
    for (const BusRouteCache& route : busRoutes_) {
        if (route.busIndex >= numBuses || route.outputIndex >= numOutputs) {
            continue;
        }
        if (route.sendGainL == 0.0f && route.sendGainR == 0.0f) {
            continue;
        }
        const int outputFrames =
            clampFrames(outputBlocks[route.outputIndex].numFrames, maxFrames);
        const int frames = outputFrames < blockFrames ? outputFrames : blockFrames;
        const bool tapped = route.busIndex < busTaps_.size()
                            && !busTaps_[route.busIndex].empty()
                            && route.tapIndex < busTaps_[route.busIndex].size()
                            && (route.delaySamples > 0
                                || busTaps_[route.busIndex][route.tapIndex].tap.kind
                                       != Tap::Kind::Output);
        const float* busLeft =
            busBuffers_.data() + (route.busIndex * 2) * static_cast<std::size_t>(maxFrames);
        const float* busRight = busLeft + maxFrames;
        if (tapped) {
            float* tapLeft = tapScratch_.data();
            float* tapRight = tapLeft + maxFrames;
            // Bus taps hold full bus blocks; a shorter output starts its
            // window that many samples later so sample zero still reads the
            // block head instead of its tail.
            busTaps_[route.busIndex][route.tapIndex].ring.read(
                route.delaySamples + (blockFrames - frames), tapLeft, tapRight, frames);
            busLeft = tapLeft;
            busRight = tapRight;
        } else if (route.delaySamples > 0 && route.busIndex < busCompensation_.size()) {
            float* tapLeft = tapScratch_.data();
            float* tapRight = tapLeft + maxFrames;
            busCompensation_[route.busIndex].read(
                route.delaySamples + (blockFrames - frames), tapLeft, tapRight, frames);
            busLeft = tapLeft;
            busRight = tapRight;
        }
        float* accLeft = accumulators_.data() +
                         (route.outputIndex * 2) * static_cast<std::size_t>(maxFrames);
        float* accRight = accLeft + maxFrames;
        if (route.destJoinsFeed) {
            float* feed = outputFeedBuffers_.data()
                        + (outputFeedBase_[route.outputIndex] + route.destFeed) * feedStride;
            accLeft = feed;
            accRight = feed + maxFrames;
        }
        for (int i = 0; i < frames; ++i) {
            accLeft[i] += busLeft[i] * route.sendGainL;
            accRight[i] += busRight[i] * route.sendGainR;
        }
    }

    // Listen solo: while anything is soloed the monitor output carries the
    // soloed sum instead of its normal mix; nothing else is muted.
    if (listenActive_ && anySolo_ &&
        static_cast<std::size_t>(monitorIndex_) < numOutputs) {
        const std::size_t mo = static_cast<std::size_t>(monitorIndex_);
        const int frames = clampFrames(outputBlocks[mo].numFrames, maxFrames);
        float* accLeft = accumulators_.data() + (mo * 2) * static_cast<std::size_t>(maxFrames);
        float* accRight = accLeft + maxFrames;
        const float* monLeft = monitorScratch_.data();
        const float* monRight = monLeft + maxFrames;
        for (int i = 0; i < frames; ++i) {
            accLeft[i] = monLeft[i];
            accRight[i] = monRight[i];
        }
    }

    // Output strips run one row walk like buses: destination feeds join
    // before their row in chain order, then fader and post-fader joins.
    // Outputs own no taps, so the walk needs no tap callbacks.
    for (std::size_t o = 0; o < numOutputs; ++o) {
        const int frames = clampFrames(outputBlocks[o].numFrames, maxFrames);
        float* accLeft =
            accumulators_.data() + (o * 2) * static_cast<std::size_t>(maxFrames);
        float* accRight = accLeft + maxFrames;
        const std::size_t outSteps =
            (dsp_ != nullptr && o < dsp_->outputs.size()) ? dsp_->outputs[o].steps.size() : 0;
        InsertChain* outVst =
            o < outputInsertChains_.size() ? outputInsertChains_[o].get() : nullptr;
        static const std::vector<RowSlot> kNoOutRows;
        static const std::vector<std::size_t> kNoOutOrder;
        const std::vector<RowSlot>& outRowSlot =
            o < outputRowSlots_.size() ? outputRowSlots_[o] : kNoOutRows;
        const std::vector<std::size_t>& outOrder =
            o < outputFeedOrder_.size() ? outputFeedOrder_[o] : kNoOutOrder;
        float* outChainPtrs[2] = {accLeft, accRight};
        AudioBlock outChainBlock{outChainPtrs, 2, frames};
        std::unique_lock<std::mutex> outDspLock;
        if (dsp_ != nullptr) outDspLock = std::unique_lock<std::mutex>(dsp_->mutex);
        const auto joinOutFeed = [&](std::size_t k) {
            float* feed = outputFeedBuffers_.data()
                        + (outputFeedBase_[o] + k) * feedStride;
            for (int i = 0; i < frames; ++i) {
                accLeft[i] += feed[i];
                accRight[i] += feed[maxFrames + i];
            }
        };
        std::size_t outFeedCursor = 0;
        std::size_t outStep = 0;
        for (std::size_t r = 0; r < outRowSlot.size(); ++r) {
            while (outFeedCursor < outOrder.size()
                   && !outputFeedPoints_[o][outOrder[outFeedCursor]].postFader
                   && outputFeedPoints_[o][outOrder[outFeedCursor]].joinRow
                          == static_cast<int>(r)) {
                joinOutFeed(outOrder[outFeedCursor++]);
            }
            const int slot = outRowSlot[r].slot;
            if (slot >= 0 && outVst != nullptr) {
                outVst->processSlotRange(outChainBlock,
                                         static_cast<std::size_t>(slot),
                                         static_cast<std::size_t>(slot) + 1,
                                         nullptr, nullptr);
            } else if (slot < 0 && outStep < outSteps) {
                processStripRange(dsp_->outputs[o], accLeft, accRight, frames,
                                  outStep, outStep + 1);
                ++outStep;
            }
            if (scrubEnabled_) {
                scrubbedSamples_ += static_cast<std::uint64_t>(
                    scrubNonFinite(accLeft, accRight, frames));
            }
        }
        // Steps past every row: the EQ fallback buildStrip appends when no
        // Eq row owns it.
        if (outStep < outSteps) {
            processStripRange(dsp_->outputs[o], accLeft, accRight, frames,
                              outStep, outSteps);
            if (scrubEnabled_) {
                scrubbedSamples_ += static_cast<std::uint64_t>(
                    scrubNonFinite(accLeft, accRight, frames));
            }
        }

        // Fader, then post-fader joins. A muted or disabled output stays
        // silent including its joins; an unmuted zero-gain fader still passes
        // post-fader joins, which land after the fader by definition.
        const bool outMuted = o < outputMuted_.size() && outputMuted_[o] != 0;
        const bool outDisabled = o < disabledOutputs_.size() && disabledOutputs_[o] != 0;
        const float outGain =
            outMuted ? 0.0f : (o < outputGains_.size() ? outputGains_[o] : 1.0f);
        if (outDisabled || outMuted) {
            for (int i = 0; i < frames; ++i) {
                accLeft[i] = 0.0f;
                accRight[i] = 0.0f;
            }
        } else {
            for (int i = 0; i < frames; ++i) {
                accLeft[i] *= outGain;
                accRight[i] *= outGain;
            }
            if (o < outputFeedOrder_.size()) {
                for (const std::size_t k : outputFeedOrder_[o]) {
                    if (!outputFeedPoints_[o][k].postFader) continue;
                    // Post-fader joins land after the last scrub, so
                    // quarantine the feed span first: an Input tap can
                    // inject raw input here.
                    if (scrubEnabled_) {
                        float* feed = outputFeedBuffers_.data()
                                    + (outputFeedBase_[o] + k) * feedStride;
                        scrubbedSamples_ += static_cast<std::uint64_t>(
                            scrubNonFinite(feed, feed + maxFrames, frames));
                    }
                    joinOutFeed(k);
                }
            }
        }
        // Layout fold then flip, after the post-fader joins and before the
        // copy-out, in the live engine's order. A muted or disabled output is
        // already silent, so the stages are harmless there.
        if (o < outputMono_.size() && outputMono_[o] != 0) {
            for (int i = 0; i < frames; ++i) accRight[i] = accLeft[i];
        }
        if (o < outputFlipped_.size() && outputFlipped_[o] != 0) {
            for (int i = 0; i < frames; ++i) std::swap(accLeft[i], accRight[i]);
        }
    }

    for (std::size_t o = 0; o < numOutputs; ++o) {
        AudioBlock& output = outputBlocks[o];
        const int frames = clampFrames(output.numFrames, maxFrames);
        const float* accLeft =
            accumulators_.data() + (o * 2) * static_cast<std::size_t>(maxFrames);
        const float* accRight = accLeft + maxFrames;
        // The fader and post-fader joins above already produced the final
        // mix in the accumulators; this loop only meters and copies.
        float outputPeak = 0.0f;
        for (int i = 0; i < frames; ++i) {
            const float left = std::fabs(accLeft[i]);
            const float right = std::fabs(accRight[i]);
            if (left > outputPeak) {
                outputPeak = left;
            }
            if (right > outputPeak) {
                outputPeak = right;
            }
        }
        if (o < outputIds_.size()) {
            meters_.observeOutputRealtime(outputIds_[o], outputPeak);
            if (recorder_ != nullptr) {
                recorder_->pushBlock(RecordSourceKind::Output, outputIds_[o], accLeft,
                                     accRight, frames);
            }
        }
        if (output.channels == nullptr) {
            continue;
        }
        const bool disabled = o < disabledOutputs_.size() && disabledOutputs_[o] != 0;
        if (output.numChannels >= 1 && output.channels[0] != nullptr) {
            if (disabled) {
                for (int i = 0; i < frames; ++i) {
                    output.channels[0][i] = 0.0f;
                }
            } else {
                for (int i = 0; i < frames; ++i) {
                    output.channels[0][i] = accLeft[i];
                }
            }
        }
        if (output.numChannels >= 2 && output.channels[1] != nullptr) {
            if (disabled) {
                for (int i = 0; i < frames; ++i) {
                    output.channels[1][i] = 0.0f;
                }
            } else {
                for (int i = 0; i < frames; ++i) {
                    output.channels[1][i] = accRight[i];
                }
            }
        }
        // A wide device (the WASAPI probe cap defaults to 8 channels) also
        // receives channels this stereo mix never writes. Clear them: leaving
        // the host buffer's old contents there plays unrelated audio.
        for (int c = 2; c < output.numChannels; ++c) {
            if (output.channels[c] != nullptr) {
                for (int i = 0; i < frames; ++i) {
                    output.channels[c][i] = 0.0f;
                }
            }
        }
    }
}

std::vector<std::uint32_t> MixerEngine::failedPluginSlots() const {
    std::vector<std::uint32_t> failed;
    for (const std::unique_ptr<InsertChain>& chain : insertChains_) {
        if (chain != nullptr) {
            const std::vector<std::uint32_t> chainFailures = chain->failedSlots();
            failed.insert(failed.end(), chainFailures.begin(), chainFailures.end());
        }
    }
    for (const std::unique_ptr<InsertChain>& chain : outputInsertChains_) {
        if (chain != nullptr) {
            const std::vector<std::uint32_t> chainFailures = chain->failedSlots();
            failed.insert(failed.end(), chainFailures.begin(), chainFailures.end());
        }
    }
    for (const std::unique_ptr<InsertChain>& chain : busInsertChains_) {
        if (chain != nullptr) {
            const std::vector<std::uint32_t> chainFailures = chain->failedSlots();
            failed.insert(failed.end(), chainFailures.begin(), chainFailures.end());
        }
    }
    return failed;
}

std::uint64_t MixerEngine::scrubbedSamples() const {
    std::uint64_t total = scrubbedSamples_;
    for (const std::unique_ptr<InsertChain>& chain : insertChains_) {
        if (chain != nullptr) total += chain->scrubbedSamples();
    }
    for (const std::unique_ptr<InsertChain>& chain : outputInsertChains_) {
        if (chain != nullptr) total += chain->scrubbedSamples();
    }
    for (const std::unique_ptr<InsertChain>& chain : busInsertChains_) {
        if (chain != nullptr) total += chain->scrubbedSamples();
    }
    return total;
}

const MeterBank& MixerEngine::meters() const noexcept { return meters_; }

} // namespace pluginrack
