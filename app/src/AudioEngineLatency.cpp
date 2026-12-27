// Latency accounting: the per-strip and per-tap latency rules, the alignment
// pass, the latency profile and the measurement helpers. The bodies moved out
// of AudioEngine.cpp unchanged.

#include "AudioEngineInternal.h"

#include "AppPaths.h"
#include "CrashContext.h"
#include "DeviceBackend.h"
#include "DeviceNames.h"
#include "Theme.h"

#include <pluginrack/AsioDeviceMatch.h>
#include <pluginrack/AudioDeviceProbe.h>
#include <pluginrack/ChainOrder.h>
#include <pluginrack/ClockFailover.h>
#include <pluginrack/DspMath.h>
#include <pluginrack/InputBufferPolicy.h>
#include <pluginrack/InputFollowPolicy.h>
#include <pluginrack/RenderSlicer.h>
#include <pluginrack/SampleScrub.h>
#include <pluginrack/SceneLimits.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>

// The measure timeout is shared with the core unit; a using-declaration keeps
// the statements that read it spelled the way they always were.
using audioengine_detail::kLatencyMeasureTimeoutMs;

void AudioEngine::refreshLatencyAlignmentLocked() {
    for (auto& output : outputs) {
        output->cachedIncomingLatencySamples = 0;
        output->cachedMaxPathLatencySamples = 0;
    }
    for (auto& bus : buses) {
        bus->cachedIncomingLatencySamples = 0;
        bus->cachedMaxPathLatencySamples = 0;
        bus->cachedExitLatencySamples = bus != nullptr
            ? alignmentLatencySamples(*bus, currentSampleRate > 0.0 ? currentSampleRate : 48000.0)
            : 0;
    }
    const double rate = currentSampleRate > 0.0 ? currentSampleRate : 48000.0;

    // A destination tap resolves to the join it lands on: -1 is the legacy
    // pre-chain sum, -2 the post-fader wire, otherwise the completed-step
    // count at which the feed is added — the chain row's own index, so the
    // feed enters before that row and flows through it (the render plan maps
    // rows 1:1 to steps). An Item tap with no chain row falls back to the
    // pre-chain sum, which is also what a legacy scene (no destTap stored)
    // resolves to, so untouched routing bills exactly as before.
    const auto resolveDestStep = [](const Output& strip, const pluginrack::Tap& tap) {
        using Kind = pluginrack::Tap::Kind;
        if (tap.kind == Kind::Output) return -2;
        if (tap.kind != Kind::Item) return -1;
        const int row = pluginrack::firstChainItemIndex(strip.chain, tap);
        return row >= 0 ? row : -1;
    };

    struct FeedRef {
        int step = -1; // resolveDestStep encoding
        int arrival = 0;
        int* feedIndex = nullptr;
        int* downstream = nullptr;
    };

    // Collect the join points a strip's feeds land on, size its feed buffer,
    // and hand each send its feed slot plus the downstream travel the render
    // delay math pads against. Requires stateLock (writes strip/send plans).
    const auto buildDestJoins = [&](Output& strip, std::vector<FeedRef>& feeds) {
        // Joins address render steps by chain-row index (see resolveDestStep),
        // so the plan is only valid while the render plan maps rows 1:1. An
        // empty plan is the not-yet-built state staged restores publish
        // before rebuilding (the rebuild loops below fill every plan before
        // render can rely on the joins); anything built must match exactly.
        jassert(strip.renderSteps.empty()
                || strip.renderSteps.size() == strip.chain.size());
        std::vector<AudioEngine::Output::DestJoin> joins;
        for (const auto& feed : feeds) {
            if (feed.step < 0 && feed.step != -2) continue;
            AudioEngine::Output::DestJoin join;
            join.postFader = (feed.step == -2);
            join.stepAfter = join.postFader ? 0 : feed.step;
            bool seen = false;
            for (const auto& have : joins)
                if (have.postFader == join.postFader && have.stepAfter == join.stepAfter)
                    seen = true;
            if (!seen) joins.push_back(join);
        }
        std::sort(joins.begin(), joins.end(), [](const auto& a, const auto& b) {
            if (a.postFader != b.postFader) return !a.postFader;
            return a.stepAfter < b.stepAfter;
        });
        strip.destJoins = std::move(joins);
        const int frames = juce::jmax(1, strip.buffer.getNumSamples());
        const int wantChannels = static_cast<int>(strip.destJoins.size()) * 2;
        if (wantChannels == 0) {
            strip.destFeedBuffer.setSize(0, 0, false, false, false);
        } else if (strip.destFeedBuffer.getNumChannels() != wantChannels
                   || strip.destFeedBuffer.getNumSamples() != frames) {
            strip.destFeedBuffer.setSize(wantChannels, frames, false, true, true);
        }
        for (auto& feed : feeds) {
            if (feed.step < 0 && feed.step != -2) {
                *feed.feedIndex = -1;
                // Legacy pre-chain landing: the feed traverses the whole
                // strip, EQ delay line included, mirroring the offline
                // resolveJoin Input branch (which bills the full total, not
                // the alignment figure that sheds the intentional EQ offset).
                *feed.downstream = chainLatencySamples(strip, rate);
                continue;
            }
            const bool postFader = (feed.step == -2);
            const int stepAfter = postFader ? 0 : feed.step;
            int index = -1;
            for (int i = 0; i < static_cast<int>(strip.destJoins.size()); ++i) {
                if (strip.destJoins[static_cast<std::size_t>(i)].postFader == postFader
                    && strip.destJoins[static_cast<std::size_t>(i)].stepAfter == stepAfter) {
                    index = i;
                    break;
                }
            }
            *feed.feedIndex = index;
            *feed.downstream = postFader ? 0 : destDownstreamSamples(strip, stepAfter, rate);
        }
    };

    const auto findChannel = [&](std::uint32_t id) -> Channel* {
        for (auto& channel : channels)
            if (channel != nullptr && channel->id == id) return channel.get();
        return nullptr;
    };
    const auto findBus = [&](std::uint32_t id) -> std::pair<Output*, std::size_t> {
        for (std::size_t i = 0; i < buses.size(); ++i)
            if (buses[i] != nullptr && buses[i]->id == id) return {buses[i].get(), i};
        return {nullptr, buses.size()};
    };

    // Bus sends land on the destination bus. Resolve their strip indexes
    // once here instead of every render block (P01); the feed joins and
    // exits resolve per bus in build order below.
    for (const auto& send : busSends) {
        const auto channel = std::find_if(channels.begin(), channels.end(),
                                          [&send](const auto& c) {
                                              return c != nullptr && c->id == send->channelId;
                                          });
        const auto bus = std::find_if(buses.begin(), buses.end(),
                                      [&send](const auto& b) {
                                          return b != nullptr && b->id == send->busId;
                                      });
        if (channel == channels.end() || bus == buses.end()) continue;
        // Resolve once here instead of every render block (P01).
        send->cachedChannelIndex = static_cast<std::size_t>(
            std::distance(channels.begin(), channel));
        send->cachedBusIndex = static_cast<std::size_t>(
            std::distance(buses.begin(), bus));
    }

    // Bus-bus sends land pre-chain on the destination bus. Resolve their
    // indexes here, allocate the source tap, and build the topological build
    // order render walks so a feed lands before its destination runs.
    busProcessOrder.clear();
    busProcessOrder.reserve(buses.size());
    for (std::size_t i = 0; i < buses.size(); ++i) busProcessOrder.push_back(i);
    {
        std::unordered_map<std::uint32_t, std::size_t> busPos;
        for (std::size_t i = 0; i < buses.size(); ++i)
            if (buses[i] != nullptr) busPos[buses[i]->id] = i;
        for (const auto& send : busBusSends) {
            const auto from = busPos.find(send->fromBusId);
            const auto to = busPos.find(send->toBusId);
            if (from == busPos.end() || to == busPos.end()) continue;
            send->cachedFromIndex = from->second;
            send->cachedToIndex = to->second;
            if (buses[from->second] != nullptr)
                ensureTapPoint(*buses[from->second], send->tap);
        }
        // Kahn order over the bus-bus DAG; a cycle (legacy scene) keeps
        // insertion order for the leftover buses.
        std::vector<std::size_t> indegree(buses.size(), 0);
        std::vector<std::vector<std::size_t>> edges(buses.size());
        for (const auto& send : busBusSends) {
            const auto from = busPos.find(send->fromBusId);
            const auto to = busPos.find(send->toBusId);
            if (from == busPos.end() || to == busPos.end()) continue;
            if (from->second == to->second) continue;
            edges[from->second].push_back(to->second);
            indegree[to->second]++;
        }
        std::vector<std::size_t> queue;
        for (std::size_t i = 0; i < buses.size(); ++i)
            if (indegree[i] == 0) queue.push_back(i);
        std::vector<std::size_t> order;
        order.reserve(buses.size());
        for (std::size_t q = 0; q < queue.size(); ++q) {
            const std::size_t cur = queue[q];
            order.push_back(cur);
            for (std::size_t next : edges[cur]) {
                if (indegree[next] > 0 && --indegree[next] == 0)
                    queue.push_back(next);
            }
        }
        if (order.size() == buses.size()) {
            busProcessOrder = std::move(order);
        } else {
            // Cycle fallback: keep Kahn prefix, then leftovers in order.
            std::vector<char> seen(buses.size(), 0);
            for (std::size_t i : order) seen[i] = 1;
            busProcessOrder = std::move(order);
            for (std::size_t i = 0; i < buses.size(); ++i)
                if (!seen[i]) busProcessOrder.push_back(i);
        }
        // A bus exit is the longest path arriving at its mix point: channel
        // alignment for direct sends, the upstream bus exit for bus-bus
        // feeds, each plus the feed's downstream travel to its join. Buses
        // build in topological order so an upstream exit is final before use.
        // A bus with no feeds keeps its own alignment figure, matching the
        // old path math exactly when every destTap is the legacy Input.
        for (std::size_t bi : busProcessOrder) {
            if (bi >= buses.size() || buses[bi] == nullptr) continue;
            Output& bus = *buses[bi];
            std::vector<FeedRef> feeds;
            feeds.reserve(busSends.size() + busBusSends.size());
            for (const auto& send : busSends) {
                if (send->busId != bus.id) continue;
                Channel* channel = findChannel(send->channelId);
                if (channel == nullptr) continue;
                feeds.push_back({resolveDestStep(bus, send->destTap),
                                 channel->cachedAlignmentLatencySamples,
                                 &send->cachedDestFeedIndex, &send->cachedDestDownstream});
            }
            for (const auto& send : busBusSends) {
                if (send->toBusId != bus.id) continue;
                const auto from = busPos.find(send->fromBusId);
                if (from == busPos.end() || buses[from->second] == nullptr) continue;
                feeds.push_back({resolveDestStep(bus, send->destTap),
                                 buses[from->second]->cachedExitLatencySamples,
                                 &send->cachedDestFeedIndex, &send->cachedDestDownstream});
            }
            buildDestJoins(bus, feeds);
            // The exit is the longest path arriving at the mix point. With
            // feeds it is exactly the max over their arrivals plus each
            // feed's downstream travel — starting from the chain figure
            // would bill rows every feed bypasses (a post-fader-only bus
            // would charge its whole chain). Without feeds the old figure
            // stands, matching the legacy all-Input math exactly.
            int exit = feeds.empty() ? bus.cachedExitLatencySamples : 0;
            for (const auto& feed : feeds)
                exit = juce::jmax(exit, feed.arrival + *feed.downstream);
            bus.cachedExitLatencySamples = exit;
        }
        // Allocate tapped bus-out rings for bus routes.
        for (const auto& route : busRoutes) {
            const auto it = busPos.find(route->busId);
            if (it == busPos.end() || buses[it->second] == nullptr) continue;
            ensureTapPoint(*buses[it->second], route->tap);
        }
    }
    // An output's exit pads every path that lands on it to the longest one:
    // a direct channel route, or a bus route carrying the bus exit. Each
    // feed's downstream travel to its own join counts, so a mid-chain join
    // stretches shorter paths less than a pre-chain one. Outputs with no
    // feeds keep a zero exit, as before.
    for (auto& output : outputs) {
        if (output == nullptr) continue;
        std::vector<FeedRef> feeds;
        feeds.reserve(routes.size() + busRoutes.size());
        for (const auto& route : routes) {
            if (route->outputId != output->id) continue;
            Channel* channel = findChannel(route->channelId);
            if (channel == nullptr) continue;
            route->cachedChannelIndex = 0;
            for (std::size_t i = 0; i < channels.size(); ++i) {
                if (channels[i] != nullptr && channels[i]->id == route->channelId) {
                    route->cachedChannelIndex = i;
                    break;
                }
            }
            for (std::size_t i = 0; i < outputs.size(); ++i) {
                if (outputs[i] != nullptr && outputs[i]->id == route->outputId) {
                    route->cachedOutputIndex = i;
                    break;
                }
            }
            feeds.push_back({resolveDestStep(*output, route->destTap),
                             channel->cachedAlignmentLatencySamples,
                             &route->cachedDestFeedIndex, &route->cachedDestDownstream});
        }
        for (const auto& route : busRoutes) {
            if (route->outputId != output->id) continue;
            const auto bus = findBus(route->busId);
            if (bus.first == nullptr) continue;
            route->cachedBusIndex = bus.second;
            for (std::size_t i = 0; i < outputs.size(); ++i) {
                if (outputs[i] != nullptr && outputs[i]->id == route->outputId) {
                    route->cachedOutputIndex = i;
                    break;
                }
            }
            feeds.push_back({resolveDestStep(*output, route->destTap),
                             bus.first->cachedExitLatencySamples,
                             &route->cachedDestFeedIndex, &route->cachedDestDownstream});
        }
        buildDestJoins(*output, feeds);
        int exit = 0;
        for (const auto& feed : feeds)
            exit = juce::jmax(exit, feed.arrival + *feed.downstream);
        output->cachedMaxPathLatencySamples = exit;
    }

    int required = 0;
    for (const auto& output : outputs)
        required = juce::jmax(required, output->cachedMaxPathLatencySamples);
    latencyCompensationRequiredSamples_.store(required, std::memory_order_relaxed);
    // The cap warning measures what the rings are actually asked for, not the
    // longest path: a long chain every feed shares needs no padding, so its
    // length alone must not cry wolf. This mirrors the four render reads
    // pre-clamp; a silent feed reads nothing and asks for nothing.
    int maxWant = 0;
    if (latencyCompensation_.load()) {
        const auto channelTapLat = [&](const Channel& channel,
                                       const pluginrack::Tap& tap) {
            using Kind = pluginrack::Tap::Kind;
            if (tap.kind == Kind::Input) return 0;
            if (tap.kind == Kind::Item) {
                const auto* point = findTapPoint(channel, tap);
                return point != nullptr ? point->cachedLatencySamples : 0;
            }
            return channel.cachedChainLatencySamples;
        };
        const auto busTapLat = [&](const Output& bus, const pluginrack::Tap& tap) {
            using Kind = pluginrack::Tap::Kind;
            if (tap.kind == Kind::Input) return 0;
            if (tap.kind == Kind::Item) {
                const auto* point = findTapPoint(bus, tap);
                return point != nullptr ? point->cachedLatencySamples : 0;
            }
            return bus.cachedChainLatencySamples;
        };
        const auto liveFeed = [&](const auto& feed) {
            return decibelsToGain(feed->sendGainDbL.get()) != 0.0f
                || decibelsToGain(feed->sendGainDbR.get()) != 0.0f;
        };
        for (const auto& send : busSends) {
            if (!liveFeed(send)) continue;
            if (send->cachedChannelIndex >= channels.size()
                || send->cachedBusIndex >= buses.size())
                continue;
            const auto& source = channels[send->cachedChannelIndex];
            const auto& bus = buses[send->cachedBusIndex];
            if (source == nullptr || bus == nullptr) continue;
            maxWant = juce::jmax(maxWant,
                                 juce::jmax(0, source->cachedChainLatencySamples
                                                   - channelTapLat(*source, send->tap))
                                     + juce::jmax(0, bus->cachedExitLatencySamples
                                                         - source->cachedAlignmentLatencySamples
                                                         - send->cachedDestDownstream));
        }
        for (const auto& send : busBusSends) {
            if (!liveFeed(send)) continue;
            if (send->cachedFromIndex >= buses.size() || send->cachedToIndex >= buses.size())
                continue;
            const auto& source = buses[send->cachedFromIndex];
            const auto& bus = buses[send->cachedToIndex];
            if (source == nullptr || bus == nullptr) continue;
            maxWant = juce::jmax(maxWant,
                                 juce::jmax(0, source->cachedChainLatencySamples
                                                   - busTapLat(*source, send->tap))
                                     + juce::jmax(0, bus->cachedExitLatencySamples
                                                         - source->cachedExitLatencySamples
                                                         - send->cachedDestDownstream));
        }
        for (const auto& route : routes) {
            if (!liveFeed(route)) continue;
            if (route->cachedChannelIndex >= channels.size()
                || route->cachedOutputIndex >= outputs.size())
                continue;
            const auto& source = channels[route->cachedChannelIndex];
            const auto& output = outputs[route->cachedOutputIndex];
            if (source == nullptr || output == nullptr) continue;
            maxWant = juce::jmax(maxWant,
                                 juce::jmax(0, source->cachedChainLatencySamples
                                                   - channelTapLat(*source, route->tap))
                                     + juce::jmax(0, output->cachedMaxPathLatencySamples
                                                         - source->cachedAlignmentLatencySamples
                                                         - route->cachedDestDownstream));
        }
        for (const auto& route : busRoutes) {
            if (!liveFeed(route)) continue;
            if (route->cachedBusIndex >= buses.size()
                || route->cachedOutputIndex >= outputs.size())
                continue;
            const auto& source = buses[route->cachedBusIndex];
            const auto& output = outputs[route->cachedOutputIndex];
            if (source == nullptr || output == nullptr) continue;
            maxWant = juce::jmax(maxWant,
                                 juce::jmax(0, source->cachedChainLatencySamples
                                                   - busTapLat(*source, route->tap))
                                     + juce::jmax(0, output->cachedMaxPathLatencySamples
                                                         - source->cachedExitLatencySamples
                                                         - route->cachedDestDownstream));
        }
    }
    latencyCompensationIncomplete_.store(maxWant > pluginrack::kMaxTapDelaySamples,
                                         std::memory_order_relaxed);
}

void AudioEngine::rebuildAllRenderPlansLocked() {
    for (auto& channel : channels) rebuildRenderPlan(*channel, currentSampleRate);
    for (auto& output : outputs) rebuildRenderPlan(*output, currentSampleRate);
    for (auto& bus : buses) rebuildRenderPlan(*bus, currentSampleRate);
}

void AudioEngine::pollPluginLatencyChanges() {
    reclaimRetiredOutputs();
    std::vector<InsertSlot*> changed;
    {
        const juce::ScopedLock lock(stateLock);
        const auto collect = [&changed](auto& strips) {
            for (auto& strip : strips) {
                for (auto& insert : strip->inserts) {
                    const auto revision = insert->pluginHost.getLatencyRevision();
                    if (revision != insert->seenLatencyRevision)
                        changed.push_back(insert.get());
                }
            }
        };
        collect(channels);
        collect(outputs);
        collect(buses);
    }
    if (changed.empty()) return;

    // Probe outside the lock: a child-backed slot can wait on its process. On
    // a failed probe the revision stays unseen, so the next tick retries
    // instead of keeping a stale latency for the session.
    bool refreshed = false;
    for (auto* insert : changed) {
        const auto revision = insert->pluginHost.getLatencyRevision();
        if (!insert->pluginHost.refreshLatencyCache()) continue;
        insert->latencySamples.store(insert->pluginHost.getLatencySamples());
        insert->seenLatencyRevision = revision;
        refreshed = true;
    }
    if (!refreshed) return;

    const juce::ScopedLock lock(stateLock);
    rebuildAllRenderPlansLocked();
}

void AudioEngine::republishPluginLatencies() {
    // A recalled state can change a plugin's reported latency without a bypass
    // or reload, so refresh every cache before the next render block.
    std::vector<InsertSlot*> inserts;
    {
        const juce::ScopedLock lock(stateLock);
        const auto collect = [&inserts](auto& strips) {
            for (auto& strip : strips)
                for (auto& insert : strip->inserts) inserts.push_back(insert.get());
        };
        collect(channels);
        collect(outputs);
        collect(buses);
    }

    bool changed = false;
    for (auto* insert : inserts) {
        const auto revision = insert->pluginHost.getLatencyRevision();
        if (!insert->pluginHost.refreshLatencyCache()) continue;
        insert->seenLatencyRevision = revision;
        const int latency = insert->pluginHost.getLatencySamples();
        if (latency != insert->latencySamples.load()) {
            insert->latencySamples.store(latency);
            changed = true;
        }
    }
    if (!changed) return;

    const juce::ScopedLock lock(stateLock);
    rebuildAllRenderPlansLocked();
}

void AudioEngine::startLatencyProfile() {
    const auto diagnostics = getFifoDiagnostics();
    latencyProfileLastEvents_ = diagnostics.inputUnderruns + diagnostics.inputOverruns
                              + diagnostics.outputUnderruns + diagnostics.outputLowWatermarks
                              + diagnostics.renderMisses;
    const int startBuffer = currentBufferSize > 0 ? currentBufferSize : 480;
    latencyProfile_.start(startBuffer, pluginrack::LatencyProfile::Config{});
    latencyProfileLastMs_ = juce::Time::getMillisecondCounter();
    latencyProfileAwaitingOpen_ = false;
    (void) takeDeviceOpenErrors();
    tickLatencyProfile();
}

void AudioEngine::cancelLatencyProfile() {
    if (!latencyProfile_.status().active) return;
    const int startBuffer = latencyProfile_.status().startBuffer;
    latencyProfile_.cancel();
    latencyProfileAwaitingOpen_ = false;
    if (startBuffer > 0) {
        auto settings = getDeviceSettings();
        settings.inputBuffer = startBuffer;
        settings.outputBuffer = startBuffer;
        applyDeviceSettings(settings);
    }
}

AudioEngine::LatencyProfileState AudioEngine::tickLatencyProfile() {
    if (!latencyProfile_.status().active) return getLatencyProfileState();

    const auto now = juce::Time::getMillisecondCounter();
    const double elapsedMs = latencyProfileLastMs_ == 0
                                 ? 0.0
                                 : static_cast<double>(now - latencyProfileLastMs_);
    latencyProfileLastMs_ = now;

    const auto diagnostics = getFifoDiagnostics();
    const auto events = diagnostics.inputUnderruns + diagnostics.inputOverruns
                      + diagnostics.outputUnderruns + diagnostics.outputLowWatermarks
                      + diagnostics.renderMisses;
    // A device reload can reset counters; never treat that as negative input.
    const auto delta = events >= latencyProfileLastEvents_ ? events - latencyProfileLastEvents_ : 0;
    latencyProfileLastEvents_ = events;

    // The step we applied last tick has finished opening: that is the only
    // point where a refusal is attributable to this step.
    if (latencyProfileAwaitingOpen_ && !isOpeningDevices()) {
        latencyProfileAwaitingOpen_ = false;
        const bool refused = !takeDeviceOpenErrors().isEmpty();
        latencyProfile_.onApplied(latencyProfileRequested_, refused);
    }

    const auto action = latencyProfile_.tick(
        static_cast<int>(juce::jmin<std::uint64_t>(delta, 1000)), elapsedMs);
    if (action == pluginrack::LatencyProfile::Action::Apply) {
        const int target = latencyProfile_.status().currentBuffer;
        auto settings = getDeviceSettings();
        settings.inputBuffer = target;
        settings.outputBuffer = target;
        latencyProfileRequested_ = target;
        (void) takeDeviceOpenErrors();
        applyDeviceSettings(settings);
        latencyProfileAwaitingOpen_ = true;
    } else if (action == pluginrack::LatencyProfile::Action::Revert) {
        auto settings = getDeviceSettings();
        const int target = latencyProfile_.status().startBuffer;
        settings.inputBuffer = target;
        settings.outputBuffer = target;
        applyDeviceSettings(settings);
    }
    return getLatencyProfileState();
}

AudioEngine::LatencyProfileState AudioEngine::getLatencyProfileState() const {
    const auto status = latencyProfile_.status();
    LatencyProfileState state;
    state.active = status.active;
    state.finished = status.finished;
    state.failed = status.failed;
    state.stepIndex = status.stepIndex;
    state.totalSteps = status.totalSteps;
    state.startBuffer = status.startBuffer;
    state.currentBuffer = status.currentBuffer;
    state.remainingMs = status.remainingMs;
    return state;
}

int AudioEngine::tapLatencySamples(const Channel& channel, const pluginrack::Tap& tap,
                                   double sampleRate) {
    using Kind = pluginrack::Tap::Kind;
    if (tap.kind == Kind::Input) {
        return 0;
    }
    // Same per-item rules as chainLatencySamples (see chainItemLatencySamples
    // in AudioEngine.h); only the items up to and including the tapped one
    // have run by the time the tap fires. The tapped item resolves through the
    // shared identity rule (Scene.h firstChainItemIndex), exactly as the render
    // push does: a typed tap names its own (id, type) row, and a legacy
    // id-only tap keeps meaning the first row with that id.
    if (tap.kind == Kind::Item) {
        const int index = pluginrack::firstChainItemIndex(channel.chain, tap);
        if (index >= 0) {
            int total = 0;
            for (int i = 0; i <= index; ++i) {
                total += chainItemLatencySamples(
                    channel, channel.chain[static_cast<std::size_t>(i)], sampleRate);
            }
            return total;
        }
    }
    // Output, or an item that left the chain: the send falls back to the end
    // of the chain.
    return chainLatencySamples(channel, sampleRate);
}

int AudioEngine::stripLatencySamples(const Channel& strip) const {
    const juce::ScopedLock lock(stateLock);
    return chainLatencySamples(strip, currentSampleRate > 0.0 ? currentSampleRate : 48000.0);
}

int AudioEngine::stripLatencySamples(const Output& strip) const {
    const juce::ScopedLock lock(stateLock);
    return chainLatencySamples(strip, currentSampleRate > 0.0 ? currentSampleRate : 48000.0);
}

int AudioEngine::stripTapLatencySamples(const Channel& channel,
                                        const pluginrack::Tap& tap) const {
    const juce::ScopedLock lock(stateLock);
    return tapLatencySamples(
        channel, tap, currentSampleRate > 0.0 ? currentSampleRate : 48000.0);
}

int AudioEngine::stripTapLatencySamples(const Output& strip,
                                        const pluginrack::Tap& tap) const {
    const juce::ScopedLock lock(stateLock);
    return tapLatencySamples(
        strip, tap, currentSampleRate > 0.0 ? currentSampleRate : 48000.0);
}

int AudioEngine::tapLatencySamples(const Output& bus, const pluginrack::Tap& tap,
                                   double sampleRate) {
    using Kind = pluginrack::Tap::Kind;
    if (tap.kind == Kind::Input) {
        return 0;
    }
    if (tap.kind == Kind::Item) {
        const int index = pluginrack::firstChainItemIndex(bus.chain, tap);
        if (index >= 0) {
            int total = 0;
            for (int i = 0; i <= index; ++i) {
                total += chainItemLatencySamples(
                    bus, bus.chain[static_cast<std::size_t>(i)], sampleRate);
            }
            return total;
        }
    }
    return chainLatencySamples(bus, sampleRate);
}

void AudioEngine::setLatencyCompensationEnabled(bool enabled) {
    const juce::ScopedLock lock(stateLock);
    if (latencyCompensation_.load() == enabled) return;
    latencyCompensation_.store(enabled);
    // The switch alone is part of what a save writes (scene.audio), so a
    // session with only this change must still look dirty to autosave.
    bumpStructureRevision();
}

bool AudioEngine::isLatencyCompensationEnabled() const {
    const juce::ScopedLock lock(stateLock);
    return latencyCompensation_;
}

namespace {
// Built-in effects report their algorithmic delay here. Bypass preserves the
// delay, so every denoiser named by the chain counts. An effect with no chain
// row does not run at all, so it must not count.
template <typename Strip>
int spectralDenoiserLatencySamples(const Strip& strip) {
    int samples = 0;
    for (const auto& effect : strip.spectralDenoiserEffects) {
        const pluginrack::ChainItem item{pluginrack::ChainItemType::SpectralDenoiser, effect.id};
        const bool inChain = std::find(strip.chain.begin(), strip.chain.end(), item) != strip.chain.end();
        if (inChain) samples += pluginrack::spectralDenoiserLatencySamples(effect);
    }
    return samples;
}
// Limiter and EQ contributions follow the same rules as
// AudioEngine::chainItemLatencySamples so the budget view and the render
// compensation can never disagree (plan Task 9).
template <typename Strip>
int stripLimiterLatencySamples(const Strip& strip, double sampleRate) {
    int samples = 0;
    for (const auto& item : strip.chain) {
        if (item.type != pluginrack::ChainItemType::Limiter) continue;
        for (const auto& effect : strip.limiterEffects) {
            if (effect.id == item.id) {
                samples += pluginrack::limiterLatencySamples(effect, sampleRate);
                break;
            }
        }
    }
    return samples;
}
// The saturation's oversampling filters bill like the limiter's look-ahead:
// only while the effect is not bypassed, and only for a row in the chain.
template <typename Strip>
int stripSaturationLatencySamples(const Strip& strip, double sampleRate) {
    int samples = 0;
    for (const auto& item : strip.chain) {
        if (item.type != pluginrack::ChainItemType::Saturation) continue;
        for (const auto& effect : strip.saturationEffects) {
            if (effect.id == item.id) {
                samples += pluginrack::saturationLatencySamples(effect, sampleRate);
                break;
            }
        }
    }
    return samples;
}
template <typename Strip>
int stripEqLatencySamples(const Strip& strip, double sampleRate) {
    // The EQ delay line runs from the Eq chain row, or - without one - from
    // render's fallback pass, so it always bills. eqLatencySamples already
    // reports 0 while the strip's EQ is bypassed or has no delay.
    return pluginrack::eqLatencySamples(true, strip.eqBypassed.get(), strip.eqDelayMs,
                                        sampleRate);
}
template <typename Strip>
int stripMultibandLatencySamples(const Strip& strip, double sampleRate) {
    // The multiband lookahead delays the signal only while the effect is not
    // bypassed (its processor skips the delay line then), so it bills through
    // the same per-item rule as the limiter's lookahead.
    int samples = 0;
    for (const auto& item : strip.chain) {
        if (item.type != pluginrack::ChainItemType::Multiband) continue;
        for (const auto& effect : strip.multibandEffects) {
            if (effect.id == item.id) {
                samples += pluginrack::multibandLatencySamples(effect, sampleRate);
                break;
            }
        }
    }
    return samples;
}
} // namespace


namespace {
// An insert that has no chain row does not run, so it adds no delay (the
// render rule table, AudioEngine::chainItemLatencySamples, bills the same).
template <typename Strip>
bool insertIsInChain(const Strip& strip, std::uint32_t insertId) {
    return std::any_of(strip.chain.begin(), strip.chain.end(), [insertId](const auto& item) {
        return item.type == pluginrack::ChainItemType::Insert && item.id == insertId;
    });
}
} // namespace

AudioEngine::LatencyReport AudioEngine::getLatencyReport() const {
    LatencyReport report;
    const juce::ScopedTryLock lock(stateLock);
    if (!lock.isLocked()) {
        report.valid = false;
        return report;
    }

    // A channel is an input path when it reads a capture ring or is fed by the
    // clock's duplex callback (which has no ring, so `input` is null).
    const auto hasInputPath = [](const Channel& channel) {
        return channel.input != nullptr || channel.duplexInput.get();
    };
    const bool measuredValidNow = latencyMeasuredValid_.load(std::memory_order_relaxed);
    const Channel* inputChannel = nullptr;
    // Once a measurement exists, the prediction must describe the device the
    // click came back on, or measured and predicted would compare two
    // different capture paths.
    if (measuredValidNow && latencyListenDevice_.isNotEmpty()) {
        for (const auto& channel : channels) {
            if (hasInputPath(*channel) && channel->inputDeviceName == latencyListenDevice_) {
                inputChannel = channel.get();
                break;
            }
        }
    }
    if (inputChannel == nullptr) {
        for (const auto& channel : channels) {
            if (hasInputPath(*channel)) {
                inputChannel = channel.get();
                break;
            }
        }
    }

    int inputDeviceSamples = 0;
    int inputBufferSize = 0;
    int inputReadDelaySamples = 0;
    if (inputChannel != nullptr) {
        if (inputChannel->duplexInput.get()) {
            // Duplex: the capture latency is the same device's input latency,
            // and there is no read delay at all.
            for (const auto& output : outputs) {
                if (output->id == clockOutputId && output->output != nullptr) {
                    inputDeviceSamples = output->output->getDuplexInputLatencySamples();
                    break;
                }
            }
            // The duplex device runs one buffer for both directions. (This
            // used to be the physical channel count, which is not a size.)
            for (const auto& output : outputs) {
                if (output->id == clockOutputId && output->output != nullptr) {
                    inputBufferSize = output->output->getBufferSize();
                    break;
                }
            }
        } else if (inputChannel->input != nullptr) {
            inputDeviceSamples = inputChannel->input->getLatencySamples();
            inputReadDelaySamples = inputChannel->input->getReadDelaySamples();
            inputBufferSize = inputChannel->input->getDeviceBufferSize();
        }
        if (inputBufferSize <= 0) inputBufferSize = currentBufferSize;
    }

    const double sampleRate = currentSampleRate > 0.0 ? currentSampleRate : 48000.0;
    int pluginSamples = 0;
    int maxInsertSamples = 0;
    std::uint32_t maxInsertId = 0;
    juce::String maxInsertName;
    if (inputChannel != nullptr) {
        for (const auto& insert : inputChannel->inserts) {
            if (!insertIsInChain(*inputChannel, insert->id)) continue;
            const int insertSamples = insert->latencySamples.load();
            pluginSamples += insertSamples;
            if (insertSamples > maxInsertSamples) {
                maxInsertSamples = insertSamples;
                maxInsertId = insert->id;
                maxInsertName = insert->pluginName;
            }
        }
        const int denoiserSamples = spectralDenoiserLatencySamples(*inputChannel);
        pluginSamples += denoiserSamples;
        if (denoiserSamples > maxInsertSamples) {
            maxInsertSamples = denoiserSamples;
            maxInsertId = 0xFFFFFFFFu;
            maxInsertName = "Spectral Denoiser";
        }
        pluginSamples += stripLimiterLatencySamples(*inputChannel, sampleRate)
                       + stripSaturationLatencySamples(*inputChannel, sampleRate)
                       + stripEqLatencySamples(*inputChannel, sampleRate)
                       + stripMultibandLatencySamples(*inputChannel, sampleRate);
    }

    int outputDeviceSamples = 0;
    int outputBufferSize = 0;
    int outputFillFrames = 0;
    int clockTargetFillFrames = 0;
    bool valid = false;
    if (clockOutputId != 0) {
        for (const auto& output : outputs) {
            if (output->id == clockOutputId && output->output != nullptr) {
                outputDeviceSamples = output->output->getLatencySamples();
                outputBufferSize = output->output->getBufferSize();
                if (outputBufferSize <= 0) outputBufferSize = currentBufferSize;
                outputFillFrames = output->output->getFillFrames();
                clockTargetFillFrames = output->output->getTargetFillFrames();
                report.clockDeviceType = output->outputDeviceType;
                for (const auto& insert : output->inserts) {
                    if (!insertIsInChain(*output, insert->id)) continue;
                    const int insertSamples = insert->latencySamples.load();
                    pluginSamples += insertSamples;
                    if (insertSamples > maxInsertSamples) {
                        maxInsertSamples = insertSamples;
                        maxInsertId = insert->id;
                        maxInsertName = insert->pluginName;
                    }
                }
                const int denoiserSamples = spectralDenoiserLatencySamples(*output);
                pluginSamples += denoiserSamples;
                if (denoiserSamples > maxInsertSamples) {
                    maxInsertSamples = denoiserSamples;
                    maxInsertId = 0xFFFFFFFFu;
                    maxInsertName = "Spectral Denoiser";
                }
                pluginSamples += stripLimiterLatencySamples(*output, sampleRate)
                       + stripSaturationLatencySamples(*output, sampleRate)
                               + stripEqLatencySamples(*output, sampleRate)
                               + stripMultibandLatencySamples(*output, sampleRate);
                valid = true;
                break;
            }
        }
    }

    // The capture read delay is part of the input device figure (see
    // DeviceStream); the output FIFO's actual fill is reported separately.
    const double fifoMs = outputFillFrames / sampleRate * 1000.0;
    // InputCapture::getLatencySamples() reports device latency + the capture
    // read delay; OutputPlayback::getLatencySamples() reports device latency
    // + one device buffer, with the FIFO fill reported by fifoMs.
    report.inputDeviceMs = inputDeviceSamples / sampleRate * 1000.0;
    report.outputDeviceMs = outputDeviceSamples / sampleRate * 1000.0;
    report.pluginMs = pluginSamples / sampleRate * 1000.0;
    report.maxInsertId = maxInsertId;
    report.maxInsertName = maxInsertName;
    report.maxInsertMs = maxInsertSamples / sampleRate * 1000.0;
    report.fifoMs = fifoMs;
    report.totalMs = report.inputDeviceMs + report.pluginMs + report.outputDeviceMs + report.fifoMs;
    // Split the two device totals so the budget can show what the app chose
    // (the read delay and the device buffer) separately from what the driver
    // reports. InputCapture::getLatencySamples() is device latency + read
    // delay; OutputPlayback::getLatencySamples() is device latency + one
    // device buffer.
    report.inputReadDelayFrames = inputReadDelaySamples;
    report.inputFifoDelayMs = inputReadDelaySamples / sampleRate * 1000.0;
    report.inputDeviceLatencyMs =
        juce::jmax(0, inputDeviceSamples - inputReadDelaySamples) / sampleRate * 1000.0;
    report.outputBufferMs = outputBufferSize / sampleRate * 1000.0;
    report.outputDeviceLatencyMs =
        juce::jmax(0, outputDeviceSamples - outputBufferSize) / sampleRate * 1000.0;
    report.clockFillFrames = outputFillFrames;
    report.clockTargetFillFrames = clockTargetFillFrames;
    if (inputChannel != nullptr && clockOutputId != 0) {
        for (const auto& output : outputs) {
            if (output->id != clockOutputId) continue;
            // Different endpoints mean two independent clocks; the capture
            // buffer cannot be removed without moving one of them.
            report.separateClocks = !inputChannel->duplexInput.get()
                                 && inputChannel->inputDeviceName.isNotEmpty()
                                 && inputChannel->inputDeviceName != output->outputDeviceName;
            break;
        }
    }
    report.requestedOutputBufferSize = requestedOutputBufferSize_;
    report.inputBufferSize = inputBufferSize;
    report.outputBufferSize = outputBufferSize;
    report.sampleRate = sampleRate;
    // Aggregate the FIFO counters directly: getFifoDiagnostics() takes its
    // own try-lock on stateLock, which is already held here, so calling it
    // would always fall through to zeros.
    report.underruns = 0;
    report.overruns = 0;
    for (const auto& entry : inputCaptures_) {
        if (entry.second.capture != nullptr) {
            report.overruns += entry.second.capture->getInputOverruns();
            report.underruns += entry.second.capture->getInputUnderruns();
        }
    }
    for (const auto& output : outputs) {
        if (output->output != nullptr) {
            report.underruns += output->output->getOutputUnderruns();
        }
    }
    report.valid = valid;
    report.measuredValid = measuredValidNow;
    // The click leaves the clock output after every strip has run and is
    // timed on the capture clock from that instant, so the raw figure covers
    // only output FIFO + output device + the cable + input device. A real
    // signal also waits out the capture read delay and the plugin chain, which
    // the click skips; add them (the same terms the prediction uses) so
    // "measured" and "predicted" describe the same input-to-output path.
    report.measuredLoopMs = report.measuredValid ? getMeasuredLatencyMs() : 0.0;
    report.measuredMs = report.measuredValid
        ? report.measuredLoopMs + report.inputFifoDelayMs + report.pluginMs
        : 0.0;
    report.measureFailed = latencyMeasureFailed_.load(std::memory_order_relaxed);
    // What the model cannot explain: the part of the physical round trip that
    // is neither our queues nor the plugin chain. A large positive value is
    // the signature of hidden buffering (rate conversion, a virtual cable, a
    // driver that reports a smaller period than it runs). The shared terms
    // cancel, so this is the click's loop minus the predicted device + FIFO
    // terms.
    report.unexpectedMs = report.measuredValid ? report.measuredMs - report.totalMs : 0.0;
    return report;
}

AudioEngine::FifoDiagnostics AudioEngine::getFifoDiagnostics() const {
    FifoDiagnostics diagnostics;
    const juce::ScopedTryLock lock(stateLock);
    if (!lock.isLocked()) {
        return diagnostics;
    }
    diagnostics.valid = true;

    for (const auto& entry : inputCaptures_) {
        const auto& capture = entry.second.capture;
        if (capture != nullptr) {
            diagnostics.inputOverruns += capture->getInputOverruns();
            diagnostics.inputUnderruns += capture->getInputUnderruns();
            diagnostics.inputDroppedFrames += capture->getInputDroppedFrames();
        }
    }

    for (const auto& output : outputs) {
        if (output->output != nullptr) {
            diagnostics.outputUnderruns += output->output->getOutputUnderruns();
            diagnostics.outputDroppedFrames += output->output->getOutputDroppedFrames();
            diagnostics.outputLowWatermarks += output->output->getOutputLowWatermarks();
        }
    }
    diagnostics.renderMisses = renderMisses_.load(std::memory_order_relaxed);

    return diagnostics;
}

AudioEngine::RenderStageSample AudioEngine::consumeRenderStageDiagnostics() {
    RenderStageSample sample;
    const juce::ScopedTryLock lock(stateLock);
    if (!lock.isLocked()) return sample;

    // The publisher stores the peak last, so a peak that stays put across the
    // loads means the five values and the timestamp are one sample. If a newer
    // render lands mid-read, drop this attempt instead of mixing two
    // samples; its peak stays set, so the next read picks it up.
    const std::uint64_t peak = stagePeakTotalNs_.load(std::memory_order_relaxed);
    if (peak == 0) return sample;
    sample.inputNs = stageInputNs_.load(std::memory_order_relaxed);
    sample.childNs = stageChildNs_.load(std::memory_order_relaxed);
    sample.dspNs = stageDspNs_.load(std::memory_order_relaxed);
    sample.mixNs = stageMixNs_.load(std::memory_order_relaxed);
    sample.otherNs = stageOtherNs_.load(std::memory_order_relaxed);
    sample.sampleMs = stageSampleMs_.load(std::memory_order_relaxed);
    if (stagePeakTotalNs_.load(std::memory_order_relaxed) != peak)
        return RenderStageSample{};

    // Restart the hold: the next render publishes a fresh sample.
    stageInputNs_.store(0, std::memory_order_relaxed);
    stageChildNs_.store(0, std::memory_order_relaxed);
    stageDspNs_.store(0, std::memory_order_relaxed);
    stageMixNs_.store(0, std::memory_order_relaxed);
    stageOtherNs_.store(0, std::memory_order_relaxed);
    stageSampleMs_.store(0, std::memory_order_relaxed);
    stagePeakTotalNs_.store(0, std::memory_order_relaxed);
    return sample;
}

void AudioEngine::startLatencyMeasurement(const juce::String& listenDevice) {
    const juce::ScopedLock lock(stateLock);
    latencyListenDevice_ = listenDevice;
    latencyMeasureActive_.store(true, std::memory_order_relaxed);
    latencyMeasureEmitted_.store(false, std::memory_order_relaxed);
    latencyMeasuredValid_.store(false, std::memory_order_relaxed);
    latencyMeasuredSamples_.store(0, std::memory_order_relaxed);
    latencyMeasuredRate_.store(currentSampleRate, std::memory_order_relaxed);
    latencyMeasureFailed_.store(false, std::memory_order_relaxed);
    latencyMeasureStartMs_.store(juce::Time::getMillisecondCounter(), std::memory_order_relaxed);
}

void AudioEngine::cancelLatencyMeasurementImpl() {
    latencyMeasureActive_.store(false, std::memory_order_relaxed);
    for (auto& entry : inputCaptures_) {
        if (entry.second.capture) entry.second.capture->endLatencyMeasurement();
    }
}

void AudioEngine::cancelLatencyMeasurement() {
    const juce::ScopedLock lock(stateLock);
    cancelLatencyMeasurementImpl();
}

void AudioEngine::resetLatencyMeasurementLocked() {
    cancelLatencyMeasurementImpl();
    latencyMeasureEmitted_.store(false, std::memory_order_relaxed);
    latencyMeasuredValid_.store(false, std::memory_order_relaxed);
    latencyMeasuredSamples_.store(0, std::memory_order_relaxed);
    latencyMeasureFailed_.store(false, std::memory_order_relaxed);
}

void AudioEngine::resetLatencyMeasurement() {
    const juce::ScopedLock lock(stateLock);
    resetLatencyMeasurementLocked();
}

void AudioEngine::pollLatencyMeasurement() {
    if (!latencyMeasureActive_.load(std::memory_order_relaxed)) return;
    const auto started = latencyMeasureStartMs_.load(std::memory_order_relaxed);
    if (juce::Time::getMillisecondCounter() - started <= kLatencyMeasureTimeoutMs) return;

    const juce::ScopedLock lock(stateLock);
    if (!latencyMeasureActive_.load(std::memory_order_relaxed)) return;
    // Nothing rendered the impulse in time: no clock output, no input
    // capture, or a stopped clock. Report it instead of leaving the button
    // stuck on "Cancel" forever.
    latencyMeasureActive_.store(false, std::memory_order_relaxed);
    latencyMeasureFailed_.store(true, std::memory_order_relaxed);
    for (auto& entry : inputCaptures_) {
        if (entry.second.capture) entry.second.capture->endLatencyMeasurement();
    }
}

double AudioEngine::getMeasuredLatencyMs() const {
    auto rate = latencyMeasuredRate_.load(std::memory_order_relaxed);
    if (rate <= 0.0) rate = currentSampleRate > 0.0 ? currentSampleRate : 48000.0;
    return latencyMeasuredSamples_.load(std::memory_order_relaxed) / rate * 1000.0;
}

AudioEngine::HighestLatencyInsert AudioEngine::getHighestLatencyInsert(std::uint32_t channelId) const {
    HighestLatencyInsert result;
    result.channelId = channelId;
    const juce::ScopedTryLock lock(stateLock);
    if (!lock.isLocked()) return result;
    const Channel* ch = nullptr;
    for (const auto& c : channels) if (c->id == channelId) { ch = c.get(); break; }
    if (ch == nullptr) return result;
    int maxLat = 0;
    for (const auto& ins : ch->inserts) {
        const int insLat = ins->latencySamples.load();
        if (insLat > maxLat) {
            maxLat = insLat;
            result.insertId = ins->id;
            result.name = ins->pluginName;
            result.latencySamples = insLat;
        }
    }
    return result;
}
