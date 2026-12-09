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
    }

    // A bus input is padded to its longest incoming channel path, so the send
    // sum does not inherit the send order. Only channels actually sending here
    // count; a channel routed elsewhere never stretches this bus.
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
        (*bus)->cachedIncomingLatencySamples =
            juce::jmax((*bus)->cachedIncomingLatencySamples,
                       (*channel)->cachedAlignmentLatencySamples);
    }

    // An output's mix point pads every path that lands on it to the longest
    // one: a direct channel route, or a bus route carrying the bus input plus
    // its chain. Outputs with no bus routes keep their direct latency.
    for (const auto& route : routes) {
        const auto channel = std::find_if(channels.begin(), channels.end(),
                                          [&route](const auto& c) {
                                              return c != nullptr && c->id == route->channelId;
                                          });
        const auto output = std::find_if(outputs.begin(), outputs.end(),
                                         [&route](const auto& o) {
                                             return o != nullptr && o->id == route->outputId;
                                         });
        if (channel == channels.end() || output == outputs.end()) continue;
        route->cachedChannelIndex = static_cast<std::size_t>(
            std::distance(channels.begin(), channel));
        route->cachedOutputIndex = static_cast<std::size_t>(
            std::distance(outputs.begin(), output));
        (*output)->cachedMaxPathLatencySamples =
            juce::jmax((*output)->cachedMaxPathLatencySamples,
                       (*channel)->cachedAlignmentLatencySamples);
    }
    for (const auto& route : busRoutes) {
        const auto bus = std::find_if(buses.begin(), buses.end(),
                                      [&route](const auto& b) {
                                          return b != nullptr && b->id == route->busId;
                                      });
        const auto output = std::find_if(outputs.begin(), outputs.end(),
                                         [&route](const auto& o) {
                                             return o != nullptr && o->id == route->outputId;
                                         });
        if (bus == buses.end() || output == outputs.end()) continue;
        route->cachedBusIndex = static_cast<std::size_t>(
            std::distance(buses.begin(), bus));
        route->cachedOutputIndex = static_cast<std::size_t>(
            std::distance(outputs.begin(), output));
        const int path = (*bus)->cachedIncomingLatencySamples
                       + (*bus)->cachedAlignmentLatencySamples;
        (*output)->cachedMaxPathLatencySamples =
            juce::jmax((*output)->cachedMaxPathLatencySamples, path);
    }

    int required = 0;
    for (const auto& output : outputs)
        required = juce::jmax(required, output->cachedMaxPathLatencySamples);
    latencyCompensationRequiredSamples_.store(required, std::memory_order_relaxed);
    latencyCompensationIncomplete_.store(required > pluginrack::kMaxTapDelaySamples,
                                         std::memory_order_relaxed);
}

void AudioEngine::rebuildAllRenderPlansLocked() {
    for (auto& channel : channels) rebuildRenderPlan(*channel, currentSampleRate);
    for (auto& output : outputs) rebuildRenderPlan(*output, currentSampleRate);
    for (auto& bus : buses) rebuildRenderPlan(*bus, currentSampleRate);
}

void AudioEngine::pollPluginLatencyChanges() {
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

AudioEngine::LatencyReport AudioEngine::getLatencyReport() const {
    LatencyReport report;
    const juce::ScopedTryLock lock(stateLock);
    if (!lock.isLocked()) {
        report.valid = false;
        return report;
    }

    const Channel* inputChannel = nullptr;
    for (const auto& channel : channels) {
        if (channel->input != nullptr) {
            inputChannel = channel.get();
            break;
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
            inputBufferSize = inputChannel->duplexInputChannels > 0
                                  ? inputChannel->duplexInputChannels
                                  : 0;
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
    if (inputChannel != nullptr && inputChannel->input != nullptr) {
        for (const auto& insert : inputChannel->inserts) {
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
    report.measuredValid = latencyMeasuredValid_.load(std::memory_order_relaxed);
    report.measuredMs = report.measuredValid ? getMeasuredLatencyMs() : 0.0;
    report.measureFailed = latencyMeasureFailed_.load(std::memory_order_relaxed);
    // What the model cannot explain: the part of the physical round trip that
    // is neither our queues nor the plugin chain. A large positive value is
    // the signature of hidden buffering (rate conversion, a virtual cable, a
    // driver that reports a smaller period than it runs).
    report.unexpectedMs = report.measuredValid ? report.measuredMs - report.totalMs : 0.0;
    return report;
}

AudioEngine::FifoDiagnostics AudioEngine::getFifoDiagnostics() const {
    FifoDiagnostics diagnostics;
    const juce::ScopedTryLock lock(stateLock);
    if (!lock.isLocked()) {
        return diagnostics;
    }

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
