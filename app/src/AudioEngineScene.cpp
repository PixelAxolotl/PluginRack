// Scene capture and restore. Everything here used to live in AudioEngine.cpp;
// the bodies moved unchanged so the pins that read the engine source set keep
// seeing the same text.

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

// The probe reserve is shared with the device units; a using-declaration keeps
// the statements that read it spelled the way they always were.
using audioengine_detail::kProbeRenderBlockFrames;

namespace {

// A save must not multiply one plugin's bounded wait by the insert count. The
// budget is shared by every child capture in makeScene; in-process instances
// still run plugin code directly and document that separately.
constexpr int kSceneCaptureBudgetMs = 2000;
constexpr int kPerPluginCaptureMs = 500;

// A full meter table is a setup error, not an audio fault: report it once per
// change from the message thread that rebuilds the scene, never from observe().
void logDroppedMeters(const pluginrack::MeterBank& meters) {
    static std::uint32_t lastLogged = 0;
    const auto dropped = meters.droppedRegistrations();
    if (dropped == lastLogged) return;
    lastLogged = dropped;
    juce::Logger::writeToLog("meters: " + juce::String(dropped)
                             + " registration(s) dropped because the meter table is full");
}

// The live strip and the saved strip keep the same names for everything they
// share, but the live one guards the audio-thread fields with atomics. Copying
// the strip's own half in one place keeps a new field from being forgotten on
// one side (the output side had already lost its OutputKind).
template <typename LiveStrip, typename SavedStrip>
void copyStripFields(const LiveStrip& from, SavedStrip& to) {
    to.id = from.id;
    to.name = from.name.toStdString();
    to.recordName = from.recordName.toStdString();
    to.layout = from.layout;
    to.gainDb = from.gainDb.get();
    to.muted = from.muted.get();
    to.eqEnabled = !from.eqBypassed.get();
    to.eqBands = from.eqBands;
    to.eqDelayMs = from.eqDelayMs;
    to.eqPhaseFlip = from.eqPhaseFlip.get();
    to.colourHue = from.colourHue;
    to.eqRtaOffsetDb = from.eqRtaOffsetDb;
    to.eqRtaWeighting = from.eqRtaWeighting;
    to.multibandRtaOffsetDb = from.multibandRtaOffsetDb;
    to.multibandRtaWeighting = from.multibandRtaWeighting;
    to.deEsserRtaOffsetDb = from.deEsserRtaOffsetDb;
    to.deEsserRtaWeighting = from.deEsserRtaWeighting;
    to.feedbackSuppressorRtaOffsetDb = from.feedbackSuppressorRtaOffsetDb;
    to.feedbackSuppressorRtaWeighting = from.feedbackSuppressorRtaWeighting;
    to.effects = from.effects;
    to.multibandEffects = from.multibandEffects;
    to.deEsserEffects = from.deEsserEffects;
    to.limiterEffects = from.limiterEffects;
    to.feedbackSuppressorEffects = from.feedbackSuppressorEffects;
    to.spectralDenoiserEffects = from.spectralDenoiserEffects;
    to.generatorEffects = from.generatorEffects;
    to.saturationEffects = from.saturationEffects;
    to.reverbEffects = from.reverbEffects;
    to.delayEffects = from.delayEffects;
    to.chain = from.chain;
}

// The host pointers stay live until capture finishes; the slot copy carries
// only what the scene file stores.
template <typename LiveInserts>
std::vector<const PluginHost*> copyInserts(const LiveInserts& inserts,
                                           std::vector<pluginrack::InsertSlot>& saved,
                                           bool includePluginState = true) {
    std::vector<const PluginHost*> hosts;
    hosts.reserve(inserts.size());
    for (const auto& insert : inserts) {
        pluginrack::InsertSlot slot;
        slot.id = insert->id;
        slot.pluginPath = insert->pluginPath.toStdString();
        slot.pluginName = insert->pluginName.toStdString();
        slot.pluginUniqueId = insert->pluginUniqueId;
        slot.bypassed = insert->bypassed.get();
        slot.sideChainSource = insert->sideChainSource;
        slot.sideChainSourceId = insert->sideChainSourceId;
        slot.sideChainTap = insert->sideChainTap;
        slot.sideChainGainDb = insert->sideChainGainDb.get();
        // A failed insert has no live instance to ask for state; write back
        // the blob the scene supplied. The structural token used for change
        // detection skips it: a missing plugin's blob can be large and is
        // already covered by the full capture taken when a save is due.
        if (includePluginState) slot.pluginState = insert->savedPluginState.toStdString();
        saved.push_back(std::move(slot));
        hosts.push_back(&insert->pluginHost);
    }
    return hosts;
}

} // namespace


pluginrack::Scene AudioEngine::makeScene(bool includePluginState) const {
    pluginrack::Scene scene;
    // Plugin state capture is plugin code of unbounded length, and render()
    // only waits a few yields for stateLock before it pushes silence. Record
    // the hosts under the lock and ask them for their state after it is
    // released. Safe because makeScene and every structural edit run on the
    // message thread, so no slot can be reaped between the record and the
    // capture: removePlugin frees the removed slot once it has released the
    // lock, but it cannot start until this message-thread call returns.
    std::vector<std::vector<const PluginHost*>> channelHosts;
    std::vector<std::vector<const PluginHost*>> outputHosts;
    std::vector<std::vector<const PluginHost*>> busHosts;
    std::vector<Channel*> channelRefs;
    std::vector<Output*> outputRefs;
    std::vector<Bus*> busRefs;
    std::vector<Route*> routeRefs;
    std::vector<BusSend*> sendRefs;
    std::vector<BusRoute*> busRouteRefs;
    {
        const juce::ScopedLock lock(stateLock);
        // Only pointer snapshots here. Serialising the strips copies strings
        // and vectors, which used to stretch the lock a large rig pays for;
        // render() reads those fields under the same lock but never writes
        // them, and every mutator runs on this message thread, so the strips
        // stay stable while the scene is built below.
        scene.name = "Default";
        scene.sampleRate = currentSampleRate;
        scene.bufferFrames = currentBufferSize;
        for (const auto& channel : channels) channelRefs.push_back(channel.get());
        for (const auto& output : outputs) outputRefs.push_back(output.get());
        for (const auto& bus : buses) busRefs.push_back(bus.get());
        for (const auto& route : routes) routeRefs.push_back(route.get());
        for (const auto& send : busSends) sendRefs.push_back(send.get());
        for (const auto& route : busRoutes) busRouteRefs.push_back(route.get());
    }

    for (auto* channel : channelRefs) {
        pluginrack::Channel savedChannel;
        copyStripFields(*channel, savedChannel);
        savedChannel.sourceKind = channel->sourceKind;
        savedChannel.sourceDeviceId = channel->sourceDeviceId;
        // Recorded-track source: the path and loop flag are scene state, the
        // transport position is not.
        savedChannel.playbackFile = channel->playbackFile;
        savedChannel.playbackLoop = channel->playbackLoop;
        savedChannel.inputChannels = channel->inputChannels;
        savedChannel.trimDb = channel->trimDb.get();
        savedChannel.pan = channel->pan.get();
        savedChannel.soloed = channel->soloed.get();
        channelHosts.push_back(
            copyInserts(channel->inserts, savedChannel.inserts, includePluginState));
        scene.channels.push_back(std::move(savedChannel));
    }
    for (auto* output : outputRefs) {
        pluginrack::Output savedOutput;
        copyStripFields(*output, savedOutput);
        // The live engine models physical endpoints only; a saved output
        // therefore stays OutputKind::Physical.
        savedOutput.deviceId = output->outputDeviceName.toStdString();
        savedOutput.flipped = output->flipped.get();
        savedOutput.monitor = output->monitor.get();
        savedOutput.firstChannel = output->firstChannel;
        outputHosts.push_back(
            copyInserts(output->inserts, savedOutput.inserts, includePluginState));
        scene.outputs.push_back(std::move(savedOutput));
    }
    for (auto* route : routeRefs) {
        pluginrack::Route savedRoute;
        savedRoute.channelId = route->channelId;
        savedRoute.outputId = route->outputId;
        savedRoute.sendGainDb = route->sendGainDbL.get();
        const float rightDb = route->sendGainDbR.get();
        // Only a split pair needs the extra key; a matched send stores once.
        if (rightDb != savedRoute.sendGainDb) {
            savedRoute.sendGainDbR = rightDb;
        }
        savedRoute.tap = route->tap;
        savedRoute.destTap = route->destTap;
        scene.routes.push_back(std::move(savedRoute));
    }
    for (auto* bus : busRefs) {
        pluginrack::Bus savedBus;
        copyStripFields(*bus, savedBus);
        savedBus.trimDb = bus->trimDb.get();
        busHosts.push_back(
            copyInserts(bus->inserts, savedBus.inserts, includePluginState));
        scene.buses.push_back(std::move(savedBus));
    }
    for (auto* send : sendRefs) {
        pluginrack::BusSend savedSend;
        savedSend.channelId = send->channelId;
        savedSend.busId = send->busId;
        savedSend.sendGainDb = send->sendGainDbL.get();
        const float rightDb = send->sendGainDbR.get();
        if (rightDb != savedSend.sendGainDb) savedSend.sendGainDbR = rightDb;
        savedSend.tap = send->tap;
        savedSend.destTap = send->destTap;
        scene.busSends.push_back(std::move(savedSend));
    }
    for (auto* route : busRouteRefs) {
        pluginrack::BusRoute savedRoute;
        savedRoute.busId = route->busId;
        savedRoute.outputId = route->outputId;
        savedRoute.sendGainDb = route->sendGainDbL.get();
        const float rightDb = route->sendGainDbR.get();
        if (rightDb != savedRoute.sendGainDb) savedRoute.sendGainDbR = rightDb;
        savedRoute.tap = route->tap;
        savedRoute.destTap = route->destTap;
        scene.busRoutes.push_back(std::move(savedRoute));
    }
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& send : busBusSends) {
            pluginrack::BusBusSend saved;
            saved.fromBusId = send->fromBusId;
            saved.toBusId = send->toBusId;
            saved.sendGainDb = send->sendGainDbL.get();
            const float rightDb = send->sendGainDbR.get();
            if (rightDb != saved.sendGainDb) saved.sendGainDbR = rightDb;
            saved.tap = send->tap;
            saved.destTap = send->destTap;
            scene.busBusSends.push_back(std::move(saved));
        }
    }

    // The tuning the session runs with travels with the save, so loading it
    // restores the same buffers, stream modes and device watchdog.
    scene.audio = getDeviceSettings();
    if (scene.audio.has_value()) {
        // A stale watch entry (a strip deleted before the engine pruned it)
        // must not make the whole scene fail validation on save.
        std::erase_if(scene.audio->watchedDevices,
                      [&](const pluginrack::WatchedDevice& device) {
                          if (device.isInput)
                              return std::none_of(
                                  scene.channels.begin(), scene.channels.end(),
                                  [&](const pluginrack::Channel& channel) {
                                      return channel.id == device.stripId;
                                  });
                          return std::none_of(
                              scene.outputs.begin(), scene.outputs.end(),
                              [&](const pluginrack::Output& output) {
                                  return output.id == device.stripId;
                              });
                      });
    }
    scene.soloMode = listenSolo_.load() ? pluginrack::SoloMode::Listen
                                        : pluginrack::SoloMode::SoloInPlace;
    scene.listenAfterFader = listenAfterFader_.load();

    if (!includePluginState) return scene;

    // Capture the live parameter/program state so reopening the scene does not
    // reset every insert to its defaults. Runs unlocked: this is the part that
    // enters plugin code. A failed insert has no live instance to ask for
    // state; it keeps the blob already copied by copyInserts.
    bool anyStaleCapture = false;
    const auto captureDeadline =
        juce::Time::getMillisecondCounterHiRes() + kSceneCaptureBudgetMs;
    const auto captureTimeout = [captureDeadline] {
        const auto left = captureDeadline - juce::Time::getMillisecondCounterHiRes();
        return juce::jmin(kPerPluginCaptureMs,
                          juce::jmax(0, static_cast<int>(left)));
    };
    for (std::size_t c = 0; c < channelHosts.size(); ++c) {
        for (std::size_t i = 0; i < channelHosts[c].size(); ++i) {
            const auto* host = channelHosts[c][i];
            // Child-only inserts have no in-process instance; captureState
            // reaches them through the child control channel.
            if (host->hasPlugin() || host->childHostEnabled()) {
                const auto captured = host->captureState(captureTimeout());
                auto& slot = scene.channels[c].inserts[i];
                // A failed capture keeps the prior blob; only an unavailable
                // one clears it, so a wedge never erases a good save.
                slot.pluginState =
                    captured.unavailable ? std::string{} : captured.base64.toStdString();
                slot.pluginStateStale = captured.stale;
                slot.pluginStateUnavailable = captured.unavailable;
                slot.pluginStateCapturedAtMs = captured.capturedAtMs;
                anyStaleCapture = anyStaleCapture || captured.stale || captured.unavailable;
            }
        }
    }
    for (std::size_t o = 0; o < outputHosts.size(); ++o) {
        for (std::size_t i = 0; i < outputHosts[o].size(); ++i) {
            const auto* host = outputHosts[o][i];
            if (host->hasPlugin() || host->childHostEnabled()) {
                const auto captured = host->captureState(captureTimeout());
                auto& slot = scene.outputs[o].inserts[i];
                slot.pluginState =
                    captured.unavailable ? std::string{} : captured.base64.toStdString();
                slot.pluginStateStale = captured.stale;
                slot.pluginStateUnavailable = captured.unavailable;
                slot.pluginStateCapturedAtMs = captured.capturedAtMs;
                anyStaleCapture = anyStaleCapture || captured.stale || captured.unavailable;
            }
        }
    }
    for (std::size_t b = 0; b < busHosts.size(); ++b) {
        for (std::size_t i = 0; i < busHosts[b].size(); ++i) {
            const auto* host = busHosts[b][i];
            if (host->hasPlugin() || host->childHostEnabled()) {
                const auto captured = host->captureState(captureTimeout());
                auto& slot = scene.buses[b].inserts[i];
                slot.pluginState =
                    captured.unavailable ? std::string{} : captured.base64.toStdString();
                slot.pluginStateStale = captured.stale;
                slot.pluginStateUnavailable = captured.unavailable;
                slot.pluginStateCapturedAtMs = captured.capturedAtMs;
                anyStaleCapture = anyStaleCapture || captured.stale || captured.unavailable;
            }
        }
    }
    if (anyStaleCapture) {
        juce::Logger::writeToLog(
            "scene: one or more plugin states were stale or unavailable; "
            "the save keeps the last known blobs");
    }
    return scene;
}

namespace {
// Whether a strip already is what a scene wants. When its plugin settings were
// captured does not matter.
template <typename Strip>
bool sameStrip(Strip now, Strip wanted) {
    for (auto* strip : {&now, &wanted}) {
        for (auto& insert : strip->inserts) {
            insert.pluginStateStale = insert.pluginStateUnavailable = false;
            insert.pluginStateCapturedAtMs = 0;
        }
    }
    return now == wanted;
}
} // namespace

// Leaves alone what does not change: each value set takes the lock the mixer
// needs, and a big rig has more than a thousand.
juce::String AudioEngine::applySceneValues(const pluginrack::Scene& scene,
                                           const pluginrack::Scene& live) {
    if (isSceneRestoreActive()) return "The scene is still loading.";
    juce::StringArray errors;
    listenSolo_.store(scene.soloMode == pluginrack::SoloMode::Listen);
    listenAfterFader_.store(scene.listenAfterFader);

    for (const auto& channel : channels) {
        const auto wanted = std::find_if(
            scene.channels.begin(), scene.channels.end(),
            [&](const pluginrack::Channel& candidate) { return candidate.id == channel->id; });
        if (wanted == scene.channels.end()) continue;
        const auto was = std::find_if(
            live.channels.begin(), live.channels.end(),
            [&](const pluginrack::Channel& candidate) { return candidate.id == channel->id; });
        if (was != live.channels.end() && sameStrip(*was, *wanted)) continue;

        setChannelGain(channel->id, wanted->gainDb);
        setRecordName(pluginrack::RecordSourceKind::Channel, channel->id,
                      juce::String(wanted->recordName));
        setChannelTrim(channel->id, wanted->trimDb);
        setChannelPan(channel->id, wanted->pan);
        setChannelMuted(channel->id, wanted->muted);
        setChannelSoloed(channel->id, wanted->soloed);
        setChannelLayout(channel->id, wanted->layout);
        setChannelEq(channel->id, wanted->eqBands);
        setChannelEqBypassed(channel->id, !wanted->eqEnabled);
        setChannelEqDelay(channel->id, wanted->eqDelayMs);
        setChannelEqPhaseFlip(channel->id, wanted->eqPhaseFlip);
        setChannelEqRtaOffset(channel->id, wanted->eqRtaOffsetDb);
        setChannelEqRtaWeighting(channel->id, wanted->eqRtaWeighting);
        setChannelMultibandRtaOffset(channel->id, wanted->multibandRtaOffsetDb);
        setChannelMultibandRtaWeighting(channel->id, wanted->multibandRtaWeighting);
        setChannelDeEsserRtaOffset(channel->id, wanted->deEsserRtaOffsetDb);
        setChannelDeEsserRtaWeighting(channel->id, wanted->deEsserRtaWeighting);
        setChannelFeedbackSuppressorRtaOffset(channel->id,
                                              wanted->feedbackSuppressorRtaOffsetDb);
        setChannelFeedbackSuppressorRtaWeighting(channel->id,
                                                 wanted->feedbackSuppressorRtaWeighting);
        setChannelEffects(channel->id, wanted->effects);
        setChannelMultiband(channel->id, wanted->multibandEffects);
        setChannelDeEssers(channel->id, wanted->deEsserEffects);
        setChannelLimiters(channel->id, wanted->limiterEffects);
        setChannelFeedbackSuppressors(channel->id, wanted->feedbackSuppressorEffects);
        setChannelSpectralDenoisers(channel->id, wanted->spectralDenoiserEffects);
        setChannelGenerators(channel->id, wanted->generatorEffects);
        setChannelSaturations(channel->id, wanted->saturationEffects);
        setChannelReverbs(channel->id, wanted->reverbEffects);
        setChannelDelays(channel->id, wanted->delayEffects);

        for (const auto& insert : channel->inserts) {
            const auto targetInsert = std::find_if(
                wanted->inserts.begin(), wanted->inserts.end(),
                [&](const pluginrack::InsertSlot& candidate) {
                    return candidate.id == insert->id;
                });
            if (targetInsert == wanted->inserts.end()) continue;
            setPluginBypassed(channel->id, insert->id, targetInsert->bypassed);
            setPluginSideChain(channel->id, insert->id, targetInsert->sideChainSource,
                               targetInsert->sideChainSourceId, targetInsert->sideChainTap,
                               targetInsert->sideChainGainDb);
            const auto liveInsert = was == live.channels.end()
                ? std::optional<pluginrack::InsertSlot>()
                : [&]() -> std::optional<pluginrack::InsertSlot> {
                      const auto it = std::find_if(
                          was->inserts.begin(), was->inserts.end(),
                          [&](const pluginrack::InsertSlot& candidate) {
                              return candidate.id == insert->id;
                          });
                      if (it == was->inserts.end()) return std::nullopt;
                      return *it;
                  }();
            if (!targetInsert->pluginState.empty() &&
                (!liveInsert.has_value() ||
                 targetInsert->pluginState != liveInsert->pluginState)) {
                juce::String error;
                if (!insert->pluginHost.applyState(
                        juce::String(targetInsert->pluginState), 500, error)) {
                    errors.add("Channel " + juce::String(channel->id) + " plugin " +
                               juce::String(insert->id) + ": " + error);
                } else {
                    insert->savedPluginState = juce::String(targetInsert->pluginState);
                }
            }
        }
    }

    for (const auto& output : outputs) {
        const auto wanted = std::find_if(
            scene.outputs.begin(), scene.outputs.end(),
            [&](const pluginrack::Output& candidate) { return candidate.id == output->id; });
        if (wanted == scene.outputs.end()) continue;
        const auto was = std::find_if(
            live.outputs.begin(), live.outputs.end(),
            [&](const pluginrack::Output& candidate) { return candidate.id == output->id; });
        if (was != live.outputs.end() && sameStrip(*was, *wanted)) continue;

        setOutputGain(output->id, wanted->gainDb);
        setRecordName(pluginrack::RecordSourceKind::Output, output->id,
                      juce::String(wanted->recordName));
        setOutputMuted(output->id, wanted->muted);
        setOutputFlipped(output->id, wanted->flipped);
        setOutputMonitor(output->id, wanted->monitor);
        setOutputEq(output->id, wanted->eqBands);
        setOutputEqBypassed(output->id, !wanted->eqEnabled);
        setOutputEqDelay(output->id, wanted->eqDelayMs);
        setOutputEqPhaseFlip(output->id, wanted->eqPhaseFlip);
        setOutputEqRtaOffset(output->id, wanted->eqRtaOffsetDb);
        setOutputEqRtaWeighting(output->id, wanted->eqRtaWeighting);
        setOutputMultibandRtaOffset(output->id, wanted->multibandRtaOffsetDb);
        setOutputMultibandRtaWeighting(output->id, wanted->multibandRtaWeighting);
        setOutputDeEsserRtaOffset(output->id, wanted->deEsserRtaOffsetDb);
        setOutputDeEsserRtaWeighting(output->id, wanted->deEsserRtaWeighting);
        setOutputFeedbackSuppressorRtaOffset(output->id,
                                             wanted->feedbackSuppressorRtaOffsetDb);
        setOutputFeedbackSuppressorRtaWeighting(output->id,
                                                wanted->feedbackSuppressorRtaWeighting);
        setOutputEffects(output->id, wanted->effects);
        setOutputMultiband(output->id, wanted->multibandEffects);
        setOutputDeEssers(output->id, wanted->deEsserEffects);
        setOutputLimiters(output->id, wanted->limiterEffects);
        setOutputFeedbackSuppressors(output->id, wanted->feedbackSuppressorEffects);
        setOutputSpectralDenoisers(output->id, wanted->spectralDenoiserEffects);
        setOutputGenerators(output->id, wanted->generatorEffects);
        setOutputSaturations(output->id, wanted->saturationEffects);
        setOutputReverbs(output->id, wanted->reverbEffects);
        setOutputDelays(output->id, wanted->delayEffects);

        for (const auto& insert : output->inserts) {
            const auto targetInsert = std::find_if(
                wanted->inserts.begin(), wanted->inserts.end(),
                [&](const pluginrack::InsertSlot& candidate) {
                    return candidate.id == insert->id;
                });
            if (targetInsert == wanted->inserts.end()) continue;
            setOutputPluginBypassed(output->id, insert->id, targetInsert->bypassed);
            setOutputPluginSideChain(output->id, insert->id, targetInsert->sideChainSource,
                                     targetInsert->sideChainSourceId,
                                     targetInsert->sideChainTap,
                                     targetInsert->sideChainGainDb);
            const auto liveInsert = was == live.outputs.end()
                ? std::optional<pluginrack::InsertSlot>()
                : [&]() -> std::optional<pluginrack::InsertSlot> {
                      const auto it = std::find_if(
                          was->inserts.begin(), was->inserts.end(),
                          [&](const pluginrack::InsertSlot& candidate) {
                              return candidate.id == insert->id;
                          });
                      if (it == was->inserts.end()) return std::nullopt;
                      return *it;
                  }();
            if (!targetInsert->pluginState.empty() &&
                (!liveInsert.has_value() ||
                 targetInsert->pluginState != liveInsert->pluginState)) {
                juce::String error;
                if (!insert->pluginHost.applyState(
                        juce::String(targetInsert->pluginState), 500, error)) {
                    errors.add("Output " + juce::String(output->id) + " plugin " +
                               juce::String(insert->id) + ": " + error);
                } else {
                    insert->savedPluginState = juce::String(targetInsert->pluginState);
                }
            }
        }
    }

    // Bus values use the same Output setters because a bus is the same strip
    // shape. A bus added or removed is structural; its trim, fader, EQ and
    // effects are not.
    for (const auto& bus : buses) {
        const auto wanted = std::find_if(
            scene.buses.begin(), scene.buses.end(),
            [&](const pluginrack::Bus& candidate) { return candidate.id == bus->id; });
        if (wanted == scene.buses.end()) continue;
        const auto was = std::find_if(
            live.buses.begin(), live.buses.end(),
            [&](const pluginrack::Bus& candidate) { return candidate.id == bus->id; });
        if (was != live.buses.end() && sameStrip(*was, *wanted)) continue;

        setBusTrim(bus->id, wanted->trimDb);
        setRecordName(pluginrack::RecordSourceKind::Bus, bus->id,
                      juce::String(wanted->recordName));
        setOutputGain(bus->id, wanted->gainDb);
        setOutputMuted(bus->id, wanted->muted);
        setOutputLayout(bus->id, wanted->layout);
        setOutputEq(bus->id, wanted->eqBands);
        setOutputEqBypassed(bus->id, !wanted->eqEnabled);
        setOutputEqDelay(bus->id, wanted->eqDelayMs);
        setOutputEqPhaseFlip(bus->id, wanted->eqPhaseFlip);
        setOutputEqRtaOffset(bus->id, wanted->eqRtaOffsetDb);
        setOutputEqRtaWeighting(bus->id, wanted->eqRtaWeighting);
        setOutputMultibandRtaOffset(bus->id, wanted->multibandRtaOffsetDb);
        setOutputMultibandRtaWeighting(bus->id, wanted->multibandRtaWeighting);
        setOutputDeEsserRtaOffset(bus->id, wanted->deEsserRtaOffsetDb);
        setOutputDeEsserRtaWeighting(bus->id, wanted->deEsserRtaWeighting);
        setOutputFeedbackSuppressorRtaOffset(bus->id,
                                             wanted->feedbackSuppressorRtaOffsetDb);
        setOutputFeedbackSuppressorRtaWeighting(bus->id,
                                                wanted->feedbackSuppressorRtaWeighting);
        setOutputEffects(bus->id, wanted->effects);
        setOutputMultiband(bus->id, wanted->multibandEffects);
        setOutputDeEssers(bus->id, wanted->deEsserEffects);
        setOutputLimiters(bus->id, wanted->limiterEffects);
        setOutputFeedbackSuppressors(bus->id, wanted->feedbackSuppressorEffects);
        setOutputSpectralDenoisers(bus->id, wanted->spectralDenoiserEffects);
        setOutputGenerators(bus->id, wanted->generatorEffects);
        setOutputSaturations(bus->id, wanted->saturationEffects);
        setOutputReverbs(bus->id, wanted->reverbEffects);
        setOutputDelays(bus->id, wanted->delayEffects);

        for (const auto& insert : bus->inserts) {
            const auto targetInsert = std::find_if(
                wanted->inserts.begin(), wanted->inserts.end(),
                [&](const pluginrack::InsertSlot& candidate) {
                    return candidate.id == insert->id;
                });
            if (targetInsert == wanted->inserts.end()) continue;
            setOutputPluginBypassed(bus->id, insert->id, targetInsert->bypassed);
            setOutputPluginSideChain(bus->id, insert->id, targetInsert->sideChainSource,
                                     targetInsert->sideChainSourceId,
                                     targetInsert->sideChainTap,
                                     targetInsert->sideChainGainDb);
            const auto liveInsert = was == live.buses.end()
                ? std::optional<pluginrack::InsertSlot>()
                : [&]() -> std::optional<pluginrack::InsertSlot> {
                      const auto it = std::find_if(
                          was->inserts.begin(), was->inserts.end(),
                          [&](const pluginrack::InsertSlot& candidate) {
                              return candidate.id == insert->id;
                          });
                      if (it == was->inserts.end()) return std::nullopt;
                      return *it;
                  }();
            if (!targetInsert->pluginState.empty() &&
                (!liveInsert.has_value() ||
                 targetInsert->pluginState != liveInsert->pluginState)) {
                juce::String error;
                if (!insert->pluginHost.applyState(
                        juce::String(targetInsert->pluginState), 500, error)) {
                    errors.add("Bus " + juce::String(bus->id) + " plugin " +
                               juce::String(insert->id) + ": " + error);
                } else {
                    insert->savedPluginState = juce::String(targetInsert->pluginState);
                }
            }
        }
    }

    // Send levels are value data: applying them keeps plugin instances and
    // editors alive, while the diff classifies a route added or removed as
    // structural.
    const auto unchanged = [](const auto& now, const auto& wanted) {
        return std::find(now.begin(), now.end(), wanted) != now.end();
    };
    for (const auto& route : scene.routes) {
        if (unchanged(live.routes, route)) continue;
        setSendGainL(route.channelId, route.outputId, route.sendGainDb);
        setSendGainR(route.channelId, route.outputId,
                     route.sendGainDbR.value_or(route.sendGainDb));
        setSendDestTap(route.channelId, route.outputId, route.destTap);
    }
    for (const auto& send : scene.busSends) {
        if (unchanged(live.busSends, send)) continue;
        setBusSend(send.channelId, send.busId, send.sendGainDb,
                   send.sendGainDbR.value_or(send.sendGainDb));
        setBusSendTap(send.channelId, send.busId, send.tap);
        setBusSendDestTap(send.channelId, send.busId, send.destTap);
    }
    for (const auto& route : scene.busRoutes) {
        if (unchanged(live.busRoutes, route)) continue;
        setBusRoute(route.busId, route.outputId, route.sendGainDb,
                    route.sendGainDbR.value_or(route.sendGainDb));
        setBusRouteTap(route.busId, route.outputId, route.tap);
        setBusRouteDestTap(route.busId, route.outputId, route.destTap);
    }
    for (const auto& send : scene.busBusSends) {
        if (unchanged(live.busBusSends, send)) continue;
        setBusBusSend(send.fromBusId, send.toBusId, send.sendGainDb,
                      send.sendGainDbR.value_or(send.sendGainDb));
        setBusBusSendTap(send.fromBusId, send.toBusId, send.tap);
        setBusBusSendDestTap(send.fromBusId, send.toBusId, send.destTap);
    }

    // State recall can change a plugin's reported latency (look-ahead modes,
    // oversampling). Publish it now so the next block uses the new alignment
    // instead of waiting for a poll tick or a bypass toggle.
    republishPluginLatencies();

    return errors.joinIntoString("\n");
}

juce::String AudioEngine::restoreScene(const pluginrack::Scene& scene, bool openDevicesNow) {
    // Diagnostics and tests keep the blocking contract: the same staged
    // machinery, drained without returning to the message loop.
    if (restoreActive_.load(std::memory_order_acquire)) {
        return "A scene is already loading. Please try again in a moment.";
    }
    auto error = prepareSceneRestore(scene, openDevicesNow);
    if (error.isNotEmpty()) return error;
    while (loadNextPendingInsertBlocking()) {
    }
    return commitSceneRestore();
}

juce::String AudioEngine::beginSceneRestore(const pluginrack::Scene& scene, bool openDevicesNow,
                                            std::function<void(juce::String)> onFinished,
                                            bool keepClockRunning,
                                            const pluginrack::Scene* liveScene,
                                            std::function<void()> beforeCommit) {
    if (restoreActive_.load(std::memory_order_acquire)) {
        return "A scene is already loading. Please try again in a moment.";
    }
    auto error = prepareSceneRestore(scene, openDevicesNow, keepClockRunning, liveScene);
    if (error.isNotEmpty()) return error;
    restoreJob_->keepClockRunning = keepClockRunning;
    restoreJob_->onFinished = std::move(onFinished);
    restoreJob_->beforeCommit = std::move(beforeCommit);
    restoreActive_.store(true, std::memory_order_release);
    // One plugin per turn, with a real frame between turns: a 1 ms timer keeps
    // the message queue saturated and starves paint, which is what made a scene
    // load look frozen. The load takes the same time; the window paints.
    startTimer(16);
    return {};
}

bool AudioEngine::loadNextPendingInsert() {
    if (restoreJob_ == nullptr) return false;
    auto& job = *restoreJob_;
    // Without the child flag the staged tick stays synchronous: only the
    // child path leaves the message thread.
    if (job.loading.empty() && !getChildProcessDsp()) return loadNextPendingInsertBlocking();
    if (job.loading.empty() && job.pending.empty()) return false;

    // Publish at most one finished handshake per turn, so the window keeps
    // painting between plugins. Loads may finish in any order.
    const auto finished = std::find_if(job.loading.begin(), job.loading.end(),
                                       [](const std::shared_ptr<AsyncInsertLoad>& load) {
                                           return load->done.load(std::memory_order_acquire);
                                       });
    if (finished != job.loading.end()) {
        const auto result = std::move(*finished);
        job.loading.erase(finished);
        publishLoadedInsert(job, *result);
    }
    while (getChildProcessDsp() && !job.pending.empty()
           && job.loading.size() < kMaxParallelInsertLoads)
        startPendingInsertLoad(job);

    restoreDone_.store(restoreTotal_.load(std::memory_order_relaxed)
                           - static_cast<int>(job.pending.size() + job.loading.size()),
                       std::memory_order_relaxed);
    return true;
}

void AudioEngine::publishLoadedInsert(SceneRestoreJob& job, AsyncInsertLoad& result) {
    auto& insert = *result.load.insert;
    if (result.error.isNotEmpty() || result.child == nullptr) {
        job.errors += result.load.ownerName + ": " + result.error + "\n";
        return;
    }
    insert.pluginHost.setPluginIdentity(juce::File(insert.pluginPath),
                                        result.load.pluginUniqueId);
    insert.pluginHost.prepareToPlay(job.sampleRate, job.bufferSize);
    juce::String adoptError;
    if (!insert.pluginHost.adoptPreparedChildHost(std::move(result.child), job.sampleRate,
                                                  job.bufferSize, result.latencySamples,
                                                  adoptError)) {
        job.errors += result.load.ownerName + ": " + adoptError + "\n";
        return;
    }
    insert.savedPluginState.clear();
    insert.latencySamples.store(insert.pluginHost.getLatencySamples());
}

void AudioEngine::startPendingInsertLoad(SceneRestoreJob& job) {
    PendingInsertLoad load = std::move(job.pending.front());
    job.pending.erase(job.pending.begin());
    const auto total = restoreTotal_.load(std::memory_order_relaxed);
    const auto started = total - static_cast<int>(job.pending.size());
    // The run log still names each plugin, so a slow one stays visible.
    juce::Logger::writeToLog("scene: instantiating "
                             + juce::File(load.insert->pluginPath).getFileName() + " ("
                             + juce::String(started) + " of " + juce::String(total) + ")");
    auto result = std::make_shared<AsyncInsertLoad>();
    result->load = std::move(load);
    job.loading.push_back(result);
    auto alive = prepareAliveToken_;
    const juce::File file(result->load.insert->pluginPath);
    const int uniqueId = result->load.pluginUniqueId;
    const double rate = job.sampleRate;
    const int block = job.bufferSize;
    const juce::String state = result->load.pluginState;
    // The blocking handshake runs on a worker; the message thread only
    // publishes. The worker owns a shared copy of the result plus copies of
    // every value it needs, since the engine may be gone before it returns.
    juce::Thread::launch([result, alive, file, uniqueId, rate, block, state]() mutable {
        std::unique_ptr<PluginProcessHost> child;
        int latency = 0;
        juce::String error;
        if (!AudioEngine::startChildInsert(file, uniqueId, rate, block,
                                           kChildInsertReadyTimeoutMs,
                                           kRestoreInsertPrepareTimeoutMs, state, child, latency,
                                           error)) {
            child.reset();
        }
        if (result->cancelled.load(std::memory_order_acquire)
            || !alive->load(std::memory_order_acquire)) {
            if (child != nullptr) child->killAndReap();
            result->done.store(true, std::memory_order_release);
            return;
        }
        result->child = std::move(child);
        result->latencySamples = latency;
        result->error = error;
        result->done.store(true, std::memory_order_release);
    });
}

bool AudioEngine::loadNextPendingInsertBlocking() {
    if (restoreJob_ == nullptr || restoreJob_->pending.empty()) return false;
    auto& job = *restoreJob_;
    PendingInsertLoad load = std::move(job.pending.front());
    job.pending.erase(job.pending.begin());
    const auto total = restoreTotal_.load(std::memory_order_relaxed);
    const auto done = total - static_cast<int>(job.pending.size());
    // The run log still names each plugin, so a slow one stays visible.
    juce::Logger::writeToLog("scene: instantiating "
                             + juce::File(load.insert->pluginPath).getFileName() + " ("
                             + juce::String(done) + " of " + juce::String(total) + ")");
    if (getChildProcessDsp()) {
        // Child path only: no app-side instance is ever built, even when the
        // child refuses the load. A failed insert stays dry and keeps the
        // scene blob for the next save.
        const juce::File file(load.insert->pluginPath);
        std::unique_ptr<PluginProcessHost> child;
        int latency = 0;
        juce::String error;
        if (!startChildInsert(file, load.pluginUniqueId, job.sampleRate, job.bufferSize,
                              kChildInsertReadyTimeoutMs, kChildInsertAdoptTimeoutMs,
                              load.pluginState, child, latency, error)) {
            job.errors += load.ownerName + ": " + error + "\n";
        } else {
            load.insert->pluginHost.setPluginIdentity(file, load.pluginUniqueId);
            load.insert->pluginHost.prepareToPlay(job.sampleRate, job.bufferSize);
            juce::String adoptError;
            if (load.insert->pluginHost.adoptPreparedChildHost(
                    std::move(child), job.sampleRate, job.bufferSize, latency, adoptError)) {
                load.insert->savedPluginState.clear();
                load.insert->latencySamples.store(
                    load.insert->pluginHost.getLatencySamples());
            } else {
                job.errors += load.ownerName + ": " + adoptError + "\n";
            }
        }
    } else {
        // --in-process-dsp keeps the synchronous instance path.
        const auto error = load.insert->pluginHost.loadPlugin(
            juce::File(load.insert->pluginPath), load.pluginState, load.pluginUniqueId);
        if (error.isNotEmpty()) {
            job.errors += load.ownerName + ": " + error + "\n";
        } else {
            // The live instance now owns the state; savedPluginState is only the
            // fallback for an insert that never loaded.
            load.insert->savedPluginState.clear();
        }
        load.insert->latencySamples.store(load.insert->pluginHost.getLatencySamples());
    }
    restoreDone_.store(done, std::memory_order_relaxed);
    return true;
}

std::uint32_t AudioEngine::carryOverSceneDevicesLocked(
    std::vector<std::unique_ptr<Output>>& oldOutputs,
    const std::vector<std::unique_ptr<Channel>>& oldChannels,
    std::vector<OutputPlayback*>& oldPlaybacks) {
    // Requires stateLock; runs on the message thread inside
    // commitSceneRestore, after the strip swap. Nothing here touches a JUCE
    // device object — streams only change owners — so no close can block on
    // an in-flight callback while the lock is held. Anything not carried
    // joins retiredOutputs_/oldPlaybacks exactly like before, and the caller
    // closes those after releasing the lock.
    const double liveRate = currentSampleRate;
    const int liveBuffer = juce::jmax(1, currentBufferSize);
    const int requestedOut = requestedOutputBufferSize_;
    const int requestedIn = requestedInputBufferSize_.load(std::memory_order_relaxed);
    const int capacityReserve = juce::jmax(currentBufferSize, kProbeRenderBlockFrames);
    const std::uint32_t oldClockId = clockOutputId;
    const bool clockDuplex = duplexActive_.load(std::memory_order_acquire);
    const juce::String clockDuplexDevice = duplexDeviceName_;
    std::uint32_t carriedClockId = 0;

    const auto layoutChannels = [](pluginrack::ChannelLayout layout) {
        return layout == pluginrack::ChannelLayout::Mono ? 1 : 2;
    };

    // Pool every still-open playback by device name. A second strip may name
    // the same endpoint, so the pool is a list and each entry is consumed once.
    struct PooledPlayback {
        juce::String deviceName;
        pluginrack::ChannelLayout layout;
        // The pair is part of the open format: a carried stream plays the
        // offset it opened with, so a remapped pair must reopen.
        int firstChannel = 0;
        juce::String deviceType;
        std::uint32_t oldId = 0;
        std::shared_ptr<OutputPlayback> playback;
    };
    std::vector<PooledPlayback> pool;
    for (auto& o : oldOutputs) {
        if (o == nullptr || o->output == nullptr) continue;
        if (o->outputDeviceName.isEmpty() || isSilentDeviceName(o->outputDeviceName)) continue;
        if (o->output->getSampleRate() <= 0.0) continue; // closed/failed: never carry
        pool.push_back({o->outputDeviceName, o->layout, o->firstChannel, o->outputDeviceType,
                        o->id, std::move(o->output)});
    }

    // Hand each fresh output the live playback when it names the same device
    // at the same open format. A carried playback keeps its device, FIFO and
    // render hook, so audio never drops on an unchanged rig.
    for (auto& out : outputs) {
        juce::String wanted;
        if (restoreJob_ != nullptr) {
            const auto f = restoreJob_->desiredOutputDevices.find(out->id);
            if (f != restoreJob_->desiredOutputDevices.end()) wanted = f->second;
        }
        if (wanted.isEmpty() || isSilentDeviceName(wanted)) continue;
        for (auto it = pool.begin(); it != pool.end(); ++it) {
            if (it->deviceName != wanted || it->layout != out->layout ||
                it->firstChannel != out->firstChannel)
                continue; // a remapped pair reopens (correctness over speed)
            const auto* pb = it->playback.get();
            if (pb->getSampleRate() != liveRate) continue; // rate moved: reopen
            if (pb->getNumDeviceOutputChannels() < layoutChannels(out->layout)) continue;
            if (it->oldId == oldClockId) {
                // The clock defined the engine block: only an identical buffer
                // keeps the render ceiling valid without a re-prepare.
                if (pb->getBufferSize() != liveBuffer) continue;
            } else if (!pb->suitsBufferRequest(requestedOut)) {
                continue; // the user asked for another size: reopen
            }
            out->output = std::move(it->playback);
            out->outputDeviceType = it->deviceType;
            out->outputError.clear();
            if (it->oldId == oldClockId) {
                // The clock device survived: keep the role on the strip that
                // inherited its stream, and re-arm the hook the swap parked
                // above. The duplex capture hook stays installed on the
                // carried playback, so only the channel flags need re-pointing.
                carriedClockId = out->id;
                out->output->setRenderActive(true);
                if (clockDuplex && clockDuplexDevice == wanted
                    && out->output->getDuplexInputChannels() > 0) {
                    const int available = out->output->getDuplexInputChannels();
                    const auto& wantInputs = restoreJob_->desiredInputDevices;
                    for (auto& c : channels) {
                        const auto f = wantInputs.find(c->id);
                        if (f == wantInputs.end() || f->second != wanted) continue;
                        c->input.reset();
                        c->duplexInput = true;
                        c->duplexInputChannels = available;
                    }
                }
            }
            pool.erase(it);
            break;
        }
    }
    // Whatever the new scene no longer needs (or names at another format)
    // retires exactly like before: kept alive for the lock-free silence
    // snapshot, closed by the caller once the lock is released.
    for (auto& p : pool) {
        oldPlaybacks.push_back(p.playback.get());
        retireOutputLocked(std::move(p.playback));
    }

    // Capture carry-over: hand the live ring to the fresh channels when the
    // device and the open format match. The channel-to-capture mapping is
    // part of the format: when the new scene maps different physical inputs
    // into the same device, prefer reopening that capture (correctness over
    // speed) instead of feeding the wrong channels.
    for (auto& [name, entry] : inputCaptures_) {
        if (entry.capture == nullptr || entry.capture->getSampleRate() <= 0.0) continue;
        std::vector<std::vector<int>> oldMap, newMap;
        int needed = 2;
        for (const auto& c : oldChannels) {
            if (c != nullptr && c->input == entry.capture) oldMap.push_back(c->inputChannels);
        }
        bool anyNew = false;
        if (restoreJob_ != nullptr) {
            for (const auto& c : channels) {
                if (c->duplexInput.get()) continue; // fed by the clock callback
                const auto f = restoreJob_->desiredInputDevices.find(c->id);
                if (f == restoreJob_->desiredInputDevices.end() || f->second != name) continue;
                anyNew = true;
                newMap.push_back(c->inputChannels);
                for (const int index : c->inputChannels) {
                    needed = juce::jmax(needed, index + 1);
                }
            }
        }
        if (!anyNew) continue; // the retire pass below closes it
        std::sort(oldMap.begin(), oldMap.end());
        std::sort(newMap.begin(), newMap.end());
        if (oldMap != newMap) continue;
        if (entry.capture->getSampleRate() != liveRate) continue;
        if (entry.requestedChannels < needed) continue;
        if (entry.requestedBufferSize != requestedIn) continue;
        if (entry.renderBlockFrames < capacityReserve) continue;
        for (auto& c : channels) {
            if (c->duplexInput.get()) continue;
            const auto f = restoreJob_->desiredInputDevices.find(c->id);
            if (f == restoreJob_->desiredInputDevices.end() || f->second != name) continue;
            c->input = entry.capture;
            c->duplexInput = false;
            c->duplexInputChannels = 0;
        }
    }

    if (carriedClockId != 0) {
        clockOutputId = carriedClockId;
        // Pin the choice for the reclaim tick: only a reload may move it.
        preferredClockOutputId = carriedClockId;
    } else {
        // A per-strip recall retains the clock output object together with its
        // live stream, so the pool never saw it. Keep the clock role (and the
        // duplex capture path) when the same output still runs.
        auto* retained = findOutput(oldClockId);
        const bool clockRetained = oldClockId != 0 && retained != nullptr
            && retained->output != nullptr
            && retained->output->getSampleRate() > 0.0;
        if (clockRetained) {
            carriedClockId = oldClockId;
            clockOutputId = oldClockId;
            preferredClockOutputId = oldClockId;
        } else {
            // The clock device is gone or changed format: drop the duplex capture
            // path with it, or channels would wait on a callback that no longer runs.
            clockOutputId = 0;
            duplexActive_.store(false, std::memory_order_release);
            duplexDeviceName_.clear();
            duplexInputBuffers_ = nullptr;
            duplexInputBufferCount_ = 0;
        }
    }
    return carriedClockId;
}

void AudioEngine::prepareRestoreStrips(SceneRestoreJob& job, int frames, double rate,
                                       const std::vector<std::unique_ptr<Route>>& jobRoutes,
                                       const std::vector<std::unique_ptr<BusSend>>& jobBusSends) {
    const int restoreFrames = juce::jmax(1, frames);
    // Mirror prepareToPlayImpl's sizing exactly: render() indexes the tap and
    // side-chain buffers of every strip type by the live block size.
    for (auto& channel : job.channels) {
        if (channel == nullptr) continue;
        channel->buffer.setSize(2, restoreFrames, false, false, false);
        channel->preInsertTap.setSize(2, restoreFrames, false, false, false);
        channel->postFaderTap.setSize(2, restoreFrames, false, false, false);
        channel->sideChainPostTap.setSize(2, restoreFrames, false, false, false);
        channel->sideChainPostTap.clear();
        // A clock reopen changes the rate, and every built-in family caches
        // tables for it.
        audioengine_detail::prepareStripProcessors(*channel, rate);
        for (auto& insert : channel->inserts) {
            insert->sideChainBuffer.setSize(2, restoreFrames, false, false, false);
        }
        channel->outputTapRing.prepare(pluginrack::kMaxTapDelaySamples + restoreFrames + 2);
        for (const auto& route : jobRoutes) {
            if (route->channelId == channel->id) ensureTapPoint(*channel, route->tap);
        }
        for (const auto& send : jobBusSends) {
            if (send->channelId == channel->id) ensureTapPoint(*channel, send->tap);
        }
        for (auto& point : channel->tapPoints) {
            point.ring.prepare(pluginrack::kMaxTapDelaySamples + restoreFrames + 2);
        }
    }
    for (auto& output : job.outputs) {
        if (output == nullptr) continue;
        output->buffer.setSize(2, restoreFrames, false, false, false);
        output->preInsertTap.setSize(2, restoreFrames, false, false, false);
        output->postFaderTap.setSize(2, restoreFrames, false, false, false);
        output->sideChainPostTap.setSize(2, restoreFrames, false, false, false);
        output->sideChainPostTap.clear();
        audioengine_detail::prepareStripProcessors(*output, rate);
        for (auto& insert : output->inserts) {
            insert->sideChainBuffer.setSize(2, restoreFrames, false, false, false);
        }
    }
    for (auto& bus : job.buses) {
        bus->buffer.setSize(2, restoreFrames, false, false, false);
        bus->preInsertTap.setSize(2, restoreFrames, false, false, false);
        bus->postFaderTap.setSize(2, restoreFrames, false, false, false);
        bus->sideChainPostTap.setSize(2, restoreFrames, false, false, false);
        bus->sideChainPostTap.clear();
        bus->compensation.prepare(pluginrack::kMaxTapDelaySamples + restoreFrames + 2);
        bus->outputTapRing.prepare(pluginrack::kMaxTapDelaySamples + restoreFrames + 2);
        audioengine_detail::prepareStripProcessors(*bus, rate);
        for (auto& insert : bus->inserts) {
            insert->sideChainBuffer.setSize(2, restoreFrames, false, false, false);
        }
        for (const auto& route : job.busRoutes) {
            if (route->busId == bus->id) ensureTapPoint(*bus, route->tap);
        }
        for (const auto& send : job.busBusSends) {
            if (send->fromBusId == bus->id) ensureTapPoint(*bus, send->tap);
        }
        for (auto& point : bus->tapPoints) {
            point.ring.prepare(pluginrack::kMaxTapDelaySamples + restoreFrames + 2);
        }
    }
}

void AudioEngine::applyRestoreTuningLocked(const SceneRestoreJob& job) {
    if (!job.audio.has_value()) return;
    applySettingsValues(*job.audio);
    setWatchedDevices(job.audio->watchedDevices);
}

void AudioEngine::applyRestoreSoloModeLocked(const SceneRestoreJob& job) {
    listenSolo_.store(job.listenSolo);
    listenAfterFader_.store(job.listenAfterFader);
}

juce::String AudioEngine::commitSceneRestore() {
    if (restoreJob_ == nullptr) return {};
    // A recall (clock still running) with the same strip graph can swap strips
    // one at a time; every other case uses the wholesale swap below.
    if (restoreJob_->keepClockRunning && getStagedRecall() && stagedRecallGraphMatches())
        return commitSceneRestorePerStrip();
    return commitSceneRestoreWholeRig();
}

bool AudioEngine::stagedRecallGraphMatches() {
    if (restoreJob_ == nullptr) return false;
    const auto& job = *restoreJob_;
    const juce::ScopedLock lock(stateLock);
    if (job.channelIds.size() != channels.size() || job.outputIds.size() != outputs.size()
        || job.busIds.size() != buses.size()) {
        return false;
    }
    for (std::size_t i = 0; i < job.channelIds.size(); ++i) {
        if (channels[i] == nullptr || channels[i]->id != job.channelIds[i]) return false;
    }
    for (std::size_t i = 0; i < job.outputIds.size(); ++i) {
        if (outputs[i] == nullptr || outputs[i]->id != job.outputIds[i]) return false;
    }
    for (std::size_t i = 0; i < job.busIds.size(); ++i) {
        if (buses[i] == nullptr || buses[i]->id != job.busIds[i]) return false;
    }
    return true;
}

juce::String AudioEngine::commitSceneRestoreWholeRig() {
    if (restoreJob_ == nullptr) return {};
    auto& job = *restoreJob_;

    // Park the clock render hook before the swap so no device callback can
    // enter render() while the strips below change hands, and so the old
    // strips' device-close destructors (which wait for in-flight callbacks)
    // never block on a live render. A scene recall keeps every device stream
    // and only swaps strips, so it skips the park: audio never stops.
    if (!job.keepClockRunning) {
        const juce::ScopedLock lock(stateLock);
        for (auto& o : outputs) {
            if (o->id == clockOutputId && o->output != nullptr) {
                o->output->setRenderActive(false);
                break;
            }
        }
    }

    // Swap under the lock, then destroy the old strips after releasing it:
    // OutputPlayback/InputCapture destructors close devices
    // (removeAudioCallback + closeAudioDevice) and must not run under
    // stateLock while render() falls back to the silence path.
    // Prepare the staged strips before taking the lock: resizing buffers and
    // re-preparing FFT/table state is the heavy part of a recall, and these
    // strips are unreachable by render() until the swap below.
    const int preparedFrames = juce::jmax(1, maxBlockFrames_);
    const double preparedRate = currentSampleRate > 0.0 ? currentSampleRate : job.sampleRate;
    prepareRestoreStrips(job, preparedFrames, preparedRate, job.routes, job.busSends);

    std::vector<std::unique_ptr<Channel>> oldChannels;
    std::vector<std::unique_ptr<Output>> oldOutputs;
    std::vector<std::unique_ptr<Bus>> oldBuses;
    std::vector<std::unique_ptr<BusSend>> oldBusSends;
    std::vector<std::unique_ptr<BusRoute>> oldBusRoutes;
    std::vector<std::unique_ptr<BusBusSend>> oldBusBusSends;
    std::vector<std::unique_ptr<Route>> oldRoutes;
    std::map<juce::String, SharedInputCapture> retiredCaptures;
    std::vector<OutputPlayback*> oldPlaybacks;
    {
        const juce::ScopedLock lock(stateLock);
        // The staged window can outlive a clock reopen (for example a settings
        // Apply while the inserts load), so the strips may have been sized for
        // the old block. Neither render nor the opener touches job strips
        // before the swap, but the format changed under the preparation above:
        // restage instead of publishing a graph sized for the old block.
        const int restoreFrames = juce::jmax(1, maxBlockFrames_);
        const double restoreRate = currentSampleRate > 0.0 ? currentSampleRate : job.sampleRate;
        if (restoreFrames != preparedFrames || restoreRate != preparedRate)
            prepareRestoreStrips(job, restoreFrames, restoreRate, job.routes, job.busSends);
        applyRestoreTuningLocked(job);
        applyRestoreSoloModeLocked(job);
        // Fill the null placeholders with the live strips they stand for. This
        // is the per-strip swap: only strips that were actually rebuilt move
        // through oldChannels/oldOutputs and get destroyed after the lock.
        std::vector<std::unique_ptr<Channel>> mergedChannels;
        mergedChannels.reserve(job.channels.size());
        for (std::size_t i = 0; i < job.channels.size(); ++i) {
            if (job.channels[i]) {
                mergedChannels.push_back(std::move(job.channels[i]));
                continue;
            }
            const auto id = i < job.channelIds.size() ? job.channelIds[i] : 0;
            auto live = std::find_if(channels.begin(), channels.end(),
                                     [id](const auto& candidate) {
                                         return candidate != nullptr && candidate->id == id;
                                     });
            if (live != channels.end()) mergedChannels.push_back(std::move(*live));
        }
        std::vector<std::unique_ptr<Output>> mergedOutputs;
        mergedOutputs.reserve(job.outputs.size());
        for (std::size_t i = 0; i < job.outputs.size(); ++i) {
            if (job.outputs[i]) {
                mergedOutputs.push_back(std::move(job.outputs[i]));
                continue;
            }
            const auto id = i < job.outputIds.size() ? job.outputIds[i] : 0;
            auto live = std::find_if(outputs.begin(), outputs.end(),
                                     [id](const auto& candidate) {
                                         return candidate != nullptr && candidate->id == id;
                                     });
            if (live != outputs.end()) mergedOutputs.push_back(std::move(*live));
        }
        oldChannels = std::move(channels);
        oldOutputs = std::move(outputs);
        oldRoutes = std::move(routes);
        oldBuses = std::move(buses);
        oldBusSends = std::move(busSends);
        droppedBusSendTaps_.clear();
        oldBusRoutes = std::move(busRoutes);
        oldBusBusSends = std::move(busBusSends);
        channels = std::move(mergedChannels);
        outputs = std::move(mergedOutputs);
        buses = std::move(job.buses);
        routes = std::move(job.routes);
        busSends = std::move(job.busSends);
        busRoutes = std::move(job.busRoutes);
        busBusSends = std::move(job.busBusSends);
        // Merged live strips can carry routing the points were never built
        // for; allocate those taps before the plan rebuild below lets render
        // walk them.
        ensureRestoredEdgeTapsLocked();
        // Tap rings and tap points were prepared with the job strips above;
        // their latency figures are recomputed by the plan rebuild below.
        // The staged strips were built without a plan: resolve every chain and
        // side-chain source now, before the clock hook resumes and render() can
        // walk them. This also recomputes each tap point's billed latency.
        rebuildAllRenderPlansLocked(restoreRate);
        refreshAllSideChainCachesLocked();
        meters.setTargets(job.channelIds.data(), job.channelIds.size(),
                          job.outputIds.data(), job.outputIds.size(),
                          job.busIds.data(), job.busIds.size());
        logDroppedMeters(meters);
        // Carry over every stream the new scene still names at the same open
        // format; only genuinely retired streams land in oldPlaybacks for the
        // close below. A carried playback keeps its device, FIFO and render
        // hook, so a scene switch on unchanged hardware never drops audio.
        carryOverSceneDevicesLocked(oldOutputs, oldChannels, oldPlaybacks);
        publishRenderOutputsLocked();
        if (job.keepClockRunning) {
            // A recall leaves every stream running, so there is no device fade
            // to hide the strip swap. Start the new mix at silence and bring it
            // up over 3 ms; longer would be audible as a dip, shorter clicks.
            const int fadeFrames = juce::jmax(1, static_cast<int>(restoreRate * 0.003));
            sceneSwapFadeTotal_.store(fadeFrames, std::memory_order_relaxed);
            sceneSwapFadeRemaining_.store(fadeFrames, std::memory_order_release);
        }
        nextInsertId = juce::jmax(nextInsertId, job.maxInsertId);
        nextChannelId = juce::jmax(nextChannelId, job.maxChannelId);
        nextOutputId = juce::jmax(nextOutputId, job.maxOutputId);
        // Collect captures no live channel references so their device close
        // runs after the lock is released (see retiredCaptures.clear()).
        for (auto it = inputCaptures_.begin(); it != inputCaptures_.end();) {
            bool used = false;
            for (const auto& c : channels) {
                if (c->input != nullptr && it->second.capture != nullptr
                    && c->input == it->second.capture) {
                    used = true;
                    break;
                }
            }
            if (!used) {
                retiredCaptures.emplace(it->first, std::move(it->second));
                it = inputCaptures_.erase(it);
            } else {
                ++it;
            }
        }
    }
    oldRoutes.clear();
    oldBuses.clear();
    oldBusSends.clear();
    oldBusRoutes.clear();
    oldOutputs.clear();
    oldChannels.clear();
    retiredCaptures.clear();
    for (auto* playback : oldPlaybacks) {
        playback->close();
    }

    // Re-apply device assignments where possible: the device stored in the
    // scene wins; channels from scenes saved before sourceDeviceId was
    // persisted keep whatever device was live for the same id. The maps were
    // resolved in prepareSceneRestore.

    // Record the assignments only. Opening them inline would run one blocking
    // driver probe per endpoint on the message thread, which is what made
    // loading a scene look like a freeze; the background opener below (or the
    // caller at startup) opens them in parallel and reports any refusal.
    {
        const juce::ScopedLock lock(stateLock);
        // Device names only: the clock role was already settled by the
        // carry-over above (kept when its device survived, 0 otherwise).
        for (const auto& [id, name] : job.desiredInputDevices) {
            if (auto* channel = findChannel(id)) {
                channel->inputDeviceName = name;
                if (channel->sourceKind != pluginrack::SourceKind::Recording) // keeps its live device
                    channel->sourceDeviceId = isSilentDeviceName(name) ? std::string{}
                                                                     : name.toStdString();
                channel->inputError.clear();
            }
        }
        for (const auto& [id, name] : job.desiredOutputDevices) {
            if (auto* output = findOutput(id)) {
                // setOutputDevice treats the silent choice as "no device".
                output->outputDeviceName = isSilentDeviceName(name) ? juce::String{} : name;
                output->outputError.clear();
            }
        }
    }

    if (job.openDevicesNow)
        openStripsDevicesAsync();
    // Recorded-track channels open their files now, after the strips are live:
    // a missing file leaves silence and a message on the strip, never a failed load.
    refreshPlaybackSources();

    const juce::String errors = job.errors;
    restoreJob_.reset();
    bumpStructureRevision();
    return errors;
}

// Per-strip recall. The rig keeps every strip it has (the graph guard checked
// that), so the target order is already the live order: each rebuilt channel
// waits in pendingSwaps while the live rig keeps playing the old chain in that
// slot, then swaps in on its own with a short lock window and its own 3 ms
// ramp. Outputs, buses and routing publish once with the same lock as the
// wholesale path, because carrying device streams between output strips is a
// whole-rig operation and recalls normally keep them.
juce::String AudioEngine::commitSceneRestorePerStrip() {
    if (restoreJob_ == nullptr) return {};
    auto& job = *restoreJob_;

    const int preparedFrames = juce::jmax(1, maxBlockFrames_);
    const double preparedRate = currentSampleRate > 0.0 ? currentSampleRate : job.sampleRate;
    prepareRestoreStrips(job, preparedFrames, preparedRate, job.routes, job.busSends);

    std::vector<std::unique_ptr<Channel>> pendingSwaps;
    std::vector<std::unique_ptr<Channel>> oldChannels;
    std::vector<std::unique_ptr<Output>> oldOutputs;
    std::vector<std::unique_ptr<Bus>> oldBuses;
    std::vector<std::unique_ptr<BusSend>> oldBusSends;
    std::vector<std::unique_ptr<BusRoute>> oldBusRoutes;
    std::vector<std::unique_ptr<BusBusSend>> oldBusBusSends;
    std::vector<std::unique_ptr<Route>> oldRoutes;
    std::map<juce::String, SharedInputCapture> retiredCaptures;
    std::vector<OutputPlayback*> oldPlaybacks;
    {
        const juce::ScopedLock lock(stateLock);
        // The staged window can outlive a clock reopen, exactly as in the
        // wholesale path: restage rather than publish strips sized for a block
        // the device no longer uses.
        const int restoreFrames = juce::jmax(1, maxBlockFrames_);
        const double restoreRate = currentSampleRate > 0.0 ? currentSampleRate : job.sampleRate;
        if (restoreFrames != preparedFrames || restoreRate != preparedRate)
            prepareRestoreStrips(job, restoreFrames, restoreRate, job.routes, job.busSends);

        // Rebuilt channels are held back; reused entries are null and the live
        // strip already sits in the slot that owns its id.
        for (auto& rebuilt : job.channels) {
            if (rebuilt) pendingSwaps.push_back(std::move(rebuilt));
        }
        applyRestoreTuningLocked(job);
        // Solo in place silences channels, so it waits for the last channel to
        // bring its new solo button. Listen leaves the main mix alone.
        if (job.listenSolo || pendingSwaps.empty()) applyRestoreSoloModeLocked(job);
        // Reused outputs and buses arrive as null placeholders. Fill them from
        // the live strips before anything rebuilds a plan, exactly as the
        // wholesale commit does: leaving nulls in the vector made
        // buildRenderPlan dereference a null strip (0xC0000005).
        std::vector<std::unique_ptr<Output>> mergedOutputs;
        mergedOutputs.reserve(job.outputs.size());
        for (std::size_t i = 0; i < job.outputs.size(); ++i) {
            if (job.outputs[i]) {
                mergedOutputs.push_back(std::move(job.outputs[i]));
                continue;
            }
            const auto id = i < job.outputIds.size() ? job.outputIds[i] : 0;
            auto live = std::find_if(outputs.begin(), outputs.end(),
                                     [id](const auto& candidate) {
                                         return candidate != nullptr && candidate->id == id;
                                     });
            if (live != outputs.end()) mergedOutputs.push_back(std::move(*live));
        }
        std::vector<std::unique_ptr<Bus>> mergedBuses;
        mergedBuses.reserve(job.buses.size());
        for (std::size_t i = 0; i < job.buses.size(); ++i) {
            if (job.buses[i]) {
                mergedBuses.push_back(std::move(job.buses[i]));
                continue;
            }
            const auto id = i < job.busIds.size() ? job.busIds[i] : 0;
            auto live = std::find_if(buses.begin(), buses.end(),
                                     [id](const auto& candidate) {
                                         return candidate != nullptr && candidate->id == id;
                                     });
            if (live != buses.end()) mergedBuses.push_back(std::move(*live));
        }
        oldOutputs = std::move(outputs);
        oldRoutes = std::move(routes);
        oldBuses = std::move(buses);
        oldBusSends = std::move(busSends);
        droppedBusSendTaps_.clear();
        oldBusRoutes = std::move(busRoutes);
        oldBusBusSends = std::move(busBusSends);
        outputs = std::move(mergedOutputs);
        buses = std::move(mergedBuses);
        routes = std::move(job.routes);
        busSends = std::move(job.busSends);
        busRoutes = std::move(job.busRoutes);
        busBusSends = std::move(job.busBusSends);
        // Reused live strips can carry routing the points were never built
        // for; allocate those taps before the plan rebuild below lets render
        // walk them.
        ensureRestoredEdgeTapsLocked();
        // Every plan caches route and tap indexes into the vectors just
        // replaced, so all of them are re-resolved. Only the strip *element*
        // swap is per strip; plan resolution never is.
        rebuildAllRenderPlansLocked(restoreRate);
        refreshAllSideChainCachesLocked();
        meters.setTargets(job.channelIds.data(), job.channelIds.size(),
                          job.outputIds.data(), job.outputIds.size(),
                          job.busIds.data(), job.busIds.size());
        logDroppedMeters(meters);
        // No channel is retired here, so the capture sweep finds nothing; it is
        // still the one place that retires output playbacks.
        retiredCaptures.clear();
        carryOverSceneDevicesLocked(oldOutputs, oldChannels, oldPlaybacks);
        publishRenderOutputsLocked();
        nextInsertId = juce::jmax(nextInsertId, job.maxInsertId);
        nextChannelId = juce::jmax(nextChannelId, job.maxChannelId);
        nextOutputId = juce::jmax(nextOutputId, job.maxOutputId);
    }
    oldRoutes.clear();
    oldBuses.clear();
    oldBusSends.clear();
    oldBusRoutes.clear();
    oldOutputs.clear();
    oldChannels.clear();
    for (auto* playback : oldPlaybacks) {
        playback->close();
    }

    // One channel at a time. The swap is a single pointer change under the
    // lock, the plan and side-chain caches are rebuilt inside it so render()
    // never walks a stale plan, and the old strip's teardown happens after the
    // lock is released.
    const double swapRate =
        currentSampleRate > 0.0 ? currentSampleRate : juce::jmax(1.0, job.sampleRate);
    for (auto& rebuilt : pendingSwaps) {
        if (rebuilt == nullptr) continue;
        const auto id = rebuilt->id;
        std::unique_ptr<Channel> previous;
        {
            const juce::ScopedLock lock(stateLock);
            if (&rebuilt == &pendingSwaps.back()) applyRestoreSoloModeLocked(job);
            const auto slot = std::find_if(channels.begin(), channels.end(),
                                           [id](const auto& candidate) {
                                               return candidate != nullptr
                                                      && candidate->id == id;
                                           });
            if (slot == channels.end()) {
                // The strip left the rig while this job ran; drop its shadow.
                continue;
            }
            previous = std::move(*slot);
            // The capture map is keyed by device: a rebuilt strip that drops
            // its shared_ptr leaves the capture owned by the map with nothing
            // feeding it. Same device and mapping: hand it over, and re-arm the
            // clock's duplex feed whose flags the carry-over set on the strip
            // being replaced.
            const auto wantedIt = job.desiredInputDevices.find(id);
            const juce::String wanted =
                wantedIt != job.desiredInputDevices.end() ? wantedIt->second : juce::String();
            const bool sameInput = wanted.isNotEmpty() && !isSilentDeviceName(wanted)
                && previous->inputDeviceName == wanted
                && previous->inputChannels == rebuilt->inputChannels;
            if (sameInput) {
                if (previous->duplexInput.get()) {
                    rebuilt->duplexInput = true;
                    rebuilt->duplexInputChannels = previous->duplexInputChannels;
                } else if (rebuilt->input == nullptr) {
                    rebuilt->input = previous->input;
                }
            }
            *slot = std::move(rebuilt);
            rebuildRenderPlan(**slot, swapRate);
            refreshAllSideChainCachesLocked();
            publishRenderOutputsLocked();
            const int fadeFrames = juce::jmax(1, static_cast<int>(swapRate * 0.003));
            sceneSwapFadeTotal_.store(fadeFrames, std::memory_order_relaxed);
            sceneSwapFadeRemaining_.store(fadeFrames, std::memory_order_release);
        }
        previous.reset();
    }

    // Device assignments settle only after every strip is in place, so the
    // recall never reopens a device for a strip that is about to be replaced.
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& [id, name] : job.desiredInputDevices) {
            if (auto* channel = findChannel(id)) {
                channel->inputDeviceName = name;
                if (channel->sourceKind != pluginrack::SourceKind::Recording) // keeps its live device
                    channel->sourceDeviceId = isSilentDeviceName(name) ? std::string{}
                                                                       : name.toStdString();
                channel->inputError.clear();
            }
        }
        for (const auto& [id, name] : job.desiredOutputDevices) {
            if (auto* output = findOutput(id)) {
                output->outputDeviceName = isSilentDeviceName(name) ? juce::String{} : name;
                output->outputError.clear();
            }
        }
    }

    if (job.openDevicesNow)
        openStripsDevicesAsync();
    // Recorded-track channels open their files now, after the strips are live:
    // a missing file leaves silence and a message on the strip, never a failed load.
    refreshPlaybackSources();

    const juce::String errors = job.errors;
    restoreJob_.reset();
    bumpStructureRevision();
    return errors;
}

void AudioEngine::timerCallback() {
    if (!restoreActive_.load(std::memory_order_acquire) || restoreJob_ == nullptr) {
        stopTimer();
        return;
    }
    // At most one plugin is published per turn: the message loop repaints between them.
    if (loadNextPendingInsert()) return;
    // A device job can start while the inserts load. Device workers hold bare
    // Channel*/Output* across blocking driver probes, so swapping the strips
    // under them is a use-after-free. Wait for the job, then commit; opening
    // the new rig would also be dropped while that job is still running.
    if (isOpeningDevices()) {
        startTimer(50);
        return;
    }
    stopTimer();
    // Last message-thread point before the swap: UI callers close editors and
    // effect windows here, while the strips they reference are still alive.
    // Completion stays with the job during the hook: it may cancel the restore,
    // and cancelSceneRestore reports that itself.
    if (restoreJob_->beforeCommit) {
        auto hook = std::move(restoreJob_->beforeCommit);
        restoreJob_->beforeCommit = {};
        hook();
    }
    if (!restoreActive_.load(std::memory_order_acquire) || restoreJob_ == nullptr) return;
    auto finished = std::move(restoreJob_->onFinished);
    const auto errors = commitSceneRestore();
    restoreActive_.store(false, std::memory_order_release);
    if (finished) finished(errors);
}

void AudioEngine::abortSceneRestore() {
    stopTimer();
    if (restoreJob_ != nullptr) {
        // Each worker owns its own shared copy: flag the loads dead and drop
        // the job without joining. A worker reaps its child once the blocking
        // handshake returns.
        for (const auto& load : restoreJob_->loading)
            load->cancelled.store(true, std::memory_order_release);
    }
    restoreJob_.reset();
    restoreActive_.store(false, std::memory_order_release);
    restoreDone_.store(0, std::memory_order_relaxed);
    restoreTotal_.store(0, std::memory_order_relaxed);
}

bool AudioEngine::cancelSceneRestore(const juce::String& reason) {
    if (!restoreActive_.load(std::memory_order_acquire)) return false;
    auto finished = restoreJob_ != nullptr ? std::move(restoreJob_->onFinished) : nullptr;
    abortSceneRestore();
    if (finished) finished(reason);
    return true;
}
