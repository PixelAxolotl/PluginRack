#include "AudioEngine.h"

#include "AudioEngineInternal.h"

#include "AppPaths.h"
#include "CrashContext.h"
#include "DeviceBackend.h"
#include "DeviceNames.h"
#include "SafeMode.h"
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
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#if JUCE_WINDOWS
 #include <objbase.h>
 // COM's headers drag in windows.h, whose min/max macros break
 // std::numeric_limits<int>::max() and juce::jmax below.
 #ifdef max
  #undef max
 #endif
 #ifdef min
  #undef min
 #endif
#endif

using audioengine_detail::kLatencyMeasureTimeoutMs;

namespace {

// A detected impulse further away than this cannot be the loopback.
constexpr double kLatencyMeasureMaxSeconds = 5.0;
// New-insert child startup budgets live on AudioEngine now, shared with the
// staged scene restore in the scene unit.
// Single rename rule for setChannelName/setOutputName: trim first, then
// refuse empty, case-insensitive duplicates within the strip family, and
// names longer than 48 characters. The setters stay void (their
// ChannelStrip/RackView callers cannot be re-signed in this change), so a
// refused rename leaves the old name in place.
constexpr int kMaxStripNameChars = 48;

// Length of the ramp that ends a block cut short by the render deadline.
constexpr int kCutFadeSamples = 32;

// A retired output stays allocated at least this long (see reclaimRetiredOutputs).
constexpr std::uint32_t kRetiredOutputMinAgeMs = 5000;

// render() must not block indefinitely, but a block it gives up is a gap that
// everybody hears, and a permanently lower FIFO fill. What the message thread
// guards (a setter, new EQ coefficients, a strip swapped in) is over within a
// fraction of a block, so it waits up to `patience` for that. A long
// message-thread stall still falls through to the silence path.
struct BriefTryLock {
    BriefTryLock(juce::CriticalSection& section, std::chrono::nanoseconds patience)
        : lock(section), held(section.tryEnter()) {
        if (held) return;
        const auto giveUp = std::chrono::steady_clock::now() + patience;
        do {
            juce::Thread::yield();
            held = lock.tryEnter();
        } while (!held && std::chrono::steady_clock::now() < giveUp);
    }
    ~BriefTryLock() {
        if (held) lock.exit();
    }
    bool isLocked() const noexcept { return held; }

    juce::CriticalSection& lock;
    bool held = false;
};

}

// The helpers the other engine units also call. Their declarations live in
// AudioEngineInternal.h so the scene, device and latency units share one copy.
namespace audioengine_detail {

// The persisted mode is the type the opener actually selected, not the
// direction: the next launch uses it to skip a mode this endpoint already
// refused while keeping the cache advisory.
juce::String deviceModeName(const juce::String& deviceType) {
    const auto id = pluginrack::deviceModeId(pluginrack::deviceBackendOf(deviceType.toRawUTF8()));
    return id.empty() ? juce::String("shared") : juce::String(id.data(), static_cast<int>(id.size()));
}
// The JUCE patch reads this on the opener thread. Writing it on every apply
// (including 0 when the toggle is off) is what makes turning the cap off take
// effect on the next open instead of surviving until restart.
void setWasapiProbeCapEnvironment(bool enabled, int channels) {
   #if JUCE_WINDOWS
    const auto value = pluginrack::wasapiProbeCapValue(enabled, channels);
    const auto name = juce::String("PLUGINRACK_WASAPI_MAX_PROBE_CHANNELS");
    _putenv_s(name.toRawUTF8(), juce::String(value).toRawUTF8());
    juce::Logger::writeToLog("device: wasapi probe cap " + juce::String(value)
                             + (value == 0 ? " (stock)" : " channels"));
   #else
    juce::ignoreUnused(enabled, channels);
   #endif
}
// Resolve a strip's chain into RenderStep lists.
// This is the only place that searches the chain for a row's effect or insert;
// it runs on the message thread under stateLock whenever one of those vectors
// can change, so render() only switches on a step's type and indexes a vector.
// The rules are the ones render() used inline:
//  - a built-in row resolves its effect by id inside its own family vector, an
//    Insert row resolves its slot by id inside `inserts`;
//  - a row's Item tap is owned by the row carrying its (id, type), even when a
//    row of another family shares the id (Scene.h firstChainItemIndex);
//  - an effect with no chain row does not run at all. The chain is the only
//    thing that engages a built-in, so a removed row cannot leave a hidden
//    processor (and its latency) in the path;
//  - the EQ is the exception: its own bypass flag is its engage switch, and
//    without an Eq row the fallback pass runs it last, the same position the
//    offline mixer appends it.
template <typename StripType>
void buildRenderPlan(StripType& strip) {
    strip.renderSteps.clear();
    strip.fallbackSteps.clear();
    strip.renderSteps.reserve(strip.chain.size());
    strip.hasEqInChain = false;

    const auto findIndex = [](const auto& effects, std::uint32_t id) {
        for (std::size_t i = 0; i < effects.size(); ++i) {
            if (effects[i].id == id) return i;
        }
        return static_cast<std::size_t>(-1);
    };

    for (std::size_t row = 0; row < strip.chain.size(); ++row) {
        const auto& item = strip.chain[row];
        AudioEngine::RenderStep step;
        step.type = item.type;
        step.itemId = item.id;
        pluginrack::Tap rowTap;
        rowTap.kind = pluginrack::Tap::Kind::Item;
        rowTap.itemId = item.id;
        rowTap.hasItemType = true;
        rowTap.itemType = item.type;
        step.tapOwned =
            pluginrack::firstChainItemIndex(strip.chain, rowTap) == static_cast<int>(row);
        switch (item.type) {
        case pluginrack::ChainItemType::Eq:
            strip.hasEqInChain = true;
            break;
        case pluginrack::ChainItemType::Dynamics:
            step.index = findIndex(strip.effects, item.id);
            break;
        case pluginrack::ChainItemType::Multiband:
            step.index = findIndex(strip.multibandEffects, item.id);
            break;
        case pluginrack::ChainItemType::DeEsser:
            step.index = findIndex(strip.deEsserEffects, item.id);
            break;
        case pluginrack::ChainItemType::Limiter:
            step.index = findIndex(strip.limiterEffects, item.id);
            break;
        case pluginrack::ChainItemType::FeedbackSuppressor:
            step.index = findIndex(strip.feedbackSuppressorEffects, item.id);
            break;
        case pluginrack::ChainItemType::SpectralDenoiser:
            step.index = findIndex(strip.spectralDenoiserEffects, item.id);
            break;
        case pluginrack::ChainItemType::Generator:
            step.index = findIndex(strip.generatorEffects, item.id);
            break;
        case pluginrack::ChainItemType::Saturation:
            step.index = findIndex(strip.saturationEffects, item.id);
            break;
        case pluginrack::ChainItemType::Reverb:
            step.index = findIndex(strip.reverbEffects, item.id);
            break;
        case pluginrack::ChainItemType::Delay:
            step.index = findIndex(strip.delayEffects, item.id);
            break;
        case pluginrack::ChainItemType::Insert:
            for (const auto& insert : strip.inserts) {
                if (insert->id == item.id) {
                    step.insert = insert.get();
                    break;
                }
            }
            break;
        }
        strip.renderSteps.push_back(step);
    }

    // The EQ has no effect vector of its own: it is either a row, or - with no
    // row - the single fallback step that closes the strip.
    if (!strip.hasEqInChain) {
        AudioEngine::RenderStep step;
        step.type = pluginrack::ChainItemType::Eq;
        strip.fallbackSteps.push_back(step);
    }
}
// The unchained-EQ pass, driven by the resolved fallbackSteps. Built-in
// effects only run from their chain row, but the EQ's own bypass flag is its
// engage switch, so a strip with no Eq row still runs it here, last, in the
// same position the offline mixer appends it. The tap order matches the row
// path, and the bypass check keeps taps and process() coupled.
template <typename StripType>
void runFallbackSteps(StripType& strip, const std::vector<AudioEngine::RenderStep>& steps,
                      float* left, float* right, int frames) noexcept {
    for (const auto& step : steps) {
        switch (step.type) {
        case pluginrack::ChainItemType::Eq:
            if (!strip.eqBypassed.get()) {
                strip.eqTap.writeTap(false, left, right, frames);
                strip.eq.process(left, right, frames);
                strip.eqTap.writeTap(true, left, right, frames);
            }
            break;
        default:
            // Built-in effects only run from their chain row; a plan never
            // puts one here.
            break;
        }
    }
}
// One built-in family re-prepared for the current clock. A size change
// rebuilds the vector so processors keep index alignment with effects (the
// chain looks processors up by effect index); a matched vector is prepared
// in place, which is what a sample-rate change needs: every processor's
// cached tables (limiter lookahead, multiband crossovers, denoiser FFT) are
// recomputed, and the following setEffect re-syncs the caches prepare()
// reads from the old effect copy. SpectralDenoiserProcessor::prepare keeps
// the learned profile: it lives in the effect struct and prepare()
// resamples it from profileSampleRate.
template <typename Processor, typename Effect>
void prepareProcessorFamily(std::vector<Processor>& processors,
                            const std::vector<Effect>& effects, double sampleRate) {
    if (processors.size() != effects.size()) {
        processors.clear();
        processors.reserve(effects.size());
        for (const auto& effect : effects) {
            Processor processor;
            processor.prepare(sampleRate);
            processor.setEffect(effect);
            processors.push_back(std::move(processor));
        }
        return;
    }
    for (std::size_t i = 0; i < processors.size(); ++i) {
        processors[i].prepare(sampleRate);
        processors[i].setEffect(effects[i]);
    }
}
// Every built-in family a strip owns, prepared together for a new clock.
// Called for each channel, output and bus from prepareToPlayImpl under
// stateLock. EqEngine::prepare only stores the rate and recomputes cached
// coefficients; bands set via setChannelEq and the delay set via
// setChannelEqDelay survive a rate change.
template <typename StripType>
void prepareStripProcessors(StripType& strip, double sampleRate) {
    strip.eq.prepare(sampleRate);
    prepareProcessorFamily(strip.effectProcessors, strip.effects, sampleRate);
    prepareProcessorFamily(strip.multibandProcessors, strip.multibandEffects, sampleRate);
    prepareProcessorFamily(strip.deEsserProcessors, strip.deEsserEffects, sampleRate);
    prepareProcessorFamily(strip.limiterProcessors, strip.limiterEffects, sampleRate);
    prepareProcessorFamily(strip.feedbackSuppressorProcessors, strip.feedbackSuppressorEffects, sampleRate);
    prepareProcessorFamily(strip.spectralDenoiserProcessors, strip.spectralDenoiserEffects, sampleRate);
    prepareProcessorFamily(strip.generatorProcessors, strip.generatorEffects, sampleRate);
    prepareProcessorFamily(strip.saturationProcessors, strip.saturationEffects, sampleRate);
    prepareProcessorFamily(strip.reverbProcessors, strip.reverbEffects, sampleRate);
    prepareProcessorFamily(strip.delayProcessors, strip.delayEffects, sampleRate);
}
// A chain row is the only thing that runs a built-in, but the row and the
// effect it names live in separate lists. A scene that saved the row without
// the effect (or a caller that added the row alone) leaves a card that runs
// nothing, bills no latency and re-saves itself broken. Put the family's
// default under the row's id so a row always resolves to an effect.
template <typename StripType>
bool ensureEffectForChainItem(StripType& strip, const pluginrack::ChainItem& item) {
    switch (item.type) {
    case pluginrack::ChainItemType::Dynamics: {
        const bool present = std::any_of(
            strip.effects.begin(), strip.effects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        // Which half of the Comp/Gate pair the row meant is not in the row;
        // the default compressor is the safer guess for a row that has no
        // effect left to describe it.
        pluginrack::DynamicsEffect effect;
        effect.id = item.id;
        strip.effects.push_back(effect);
        return true;
    }
    case pluginrack::ChainItemType::Multiband: {
        const bool present = std::any_of(
            strip.multibandEffects.begin(), strip.multibandEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.multibandEffects.push_back(pluginrack::makeDefaultMultibandEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::DeEsser: {
        const bool present = std::any_of(
            strip.deEsserEffects.begin(), strip.deEsserEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.deEsserEffects.push_back(pluginrack::makeDefaultDeEsserEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::Limiter: {
        const bool present = std::any_of(
            strip.limiterEffects.begin(), strip.limiterEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.limiterEffects.push_back(pluginrack::makeDefaultLimiterEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::FeedbackSuppressor: {
        const bool present = std::any_of(
            strip.feedbackSuppressorEffects.begin(),
            strip.feedbackSuppressorEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.feedbackSuppressorEffects.push_back(
            pluginrack::makeDefaultFeedbackSuppressorEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::SpectralDenoiser: {
        const bool present = std::any_of(
            strip.spectralDenoiserEffects.begin(),
            strip.spectralDenoiserEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.spectralDenoiserEffects.push_back(
            pluginrack::makeDefaultSpectralDenoiserEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::Generator: {
        const bool present = std::any_of(
            strip.generatorEffects.begin(), strip.generatorEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.generatorEffects.push_back(pluginrack::makeDefaultGeneratorEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::Saturation: {
        const bool present = std::any_of(
            strip.saturationEffects.begin(),
            strip.saturationEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.saturationEffects.push_back(
            pluginrack::makeDefaultSaturationEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::Reverb: {
        const bool present = std::any_of(
            strip.reverbEffects.begin(),
            strip.reverbEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.reverbEffects.push_back(
            pluginrack::makeDefaultReverbEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::Delay: {
        const bool present = std::any_of(
            strip.delayEffects.begin(),
            strip.delayEffects.end(),
            [&item](const auto& effect) { return effect.id == item.id; });
        if (present) return false;
        strip.delayEffects.push_back(
            pluginrack::makeDefaultDelayEffect(item.id));
        return true;
    }
    case pluginrack::ChainItemType::Eq:
    case pluginrack::ChainItemType::Insert:
    default:
        return false;
    }
}
template <typename StripType>
bool healDanglingChainRows(StripType& strip) {
    bool changed = false;
    for (const auto& item : strip.chain)
        changed |= ensureEffectForChainItem(strip, item);
    return changed;
}
// Picks the class a menu row stood for. Falls back to the bundle's first class
// when the id is unknown: a scene written before ids were kept, or a plugin
// updated to a new class id, must still load rather than fail.
juce::PluginDescription chooseDescription(const juce::Array<juce::PluginDescription>& descriptions,
                                          int pluginUniqueId) {
    if (pluginUniqueId != 0) {
        for (const auto& description : descriptions) {
            if (description.uniqueId == pluginUniqueId) return description;
        }
    }
    return descriptions.getReference(0);
}

// Advisory capability cache. It never decides whether a device can open; it
// only remembers what a successful probe cost and negotiated.
juce::File deviceCacheFile() {
    return appPaths::file("devices/device-cache.json");
}

// The engine calls these templates from four units; instantiate every strip
// kind once, here, so each caller links the same specialisation instead of
// needing the definition in its own translation unit. (Bus is an alias of
// Output, so it needs no instantiation of its own; GCC rejects the duplicate.)
template void prepareStripProcessors(AudioEngine::Channel& strip, double sampleRate);
template void prepareStripProcessors(AudioEngine::Output& strip, double sampleRate);

template bool ensureEffectForChainItem(AudioEngine::Channel& strip,
                                       const pluginrack::ChainItem& item);
template bool ensureEffectForChainItem(AudioEngine::Output& strip,
                                       const pluginrack::ChainItem& item);

template bool healDanglingChainRows(AudioEngine::Channel& strip);
template bool healDanglingChainRows(AudioEngine::Output& strip);
// Audio-thread half of auto mic trim: runs after the channel trim, so the
// learner hears what the chain will hear. No allocation, no locks; the
// message thread only touches the atomics.
inline void runAutoTrim(AudioEngine::Channel& channel, int frames, double sampleRate) {
    auto& link = channel.autoTrim;
    using State = AudioEngine::AutoTrimState;
    const int command = link.command.exchange(0);
    if (command == 1) {
        const float trim = channel.trimDb.get();
        link.startTrimDb.store(trim);
        link.progress.store(0.0f);
        link.learner.start(sampleRate, trim);
        link.state.store(static_cast<int>(State::Learning), std::memory_order_release);
    } else if (command == 2) {
        link.learner.cancel();
        link.state.store(static_cast<int>(State::Idle), std::memory_order_release);
    }
    if (link.state.load(std::memory_order_relaxed) != static_cast<int>(State::Learning)) return;
    if (std::abs(channel.trimDb.get() - link.startTrimDb.load()) > 1.0e-4f) {
        link.learner.cancel();
        link.state.store(static_cast<int>(State::Interrupted), std::memory_order_release);
        return;
    }
    // A mono strip carries its signal on the left. Some sources mirror it to
    // the right, which would count the same signal twice.
    const bool mono = channel.layout == pluginrack::ChannelLayout::Mono;
    link.learner.feed(channel.buffer.getReadPointer(0),
                      mono ? nullptr : channel.buffer.getReadPointer(1), frames);
    link.progress.store(link.learner.progress());
    if (!link.learner.complete()) return;
    const auto result = link.learner.result();
    link.measuredLufs.store(result.measuredLufs);
    link.peakDbfs.store(result.peakDbfs);
    link.idealTrimDb.store(result.idealTrimDb);
    link.trimDb.store(result.trimDb);
    link.shortfallDb.store(result.shortfallDb);
    link.flags.store((result.valid ? 1 : 0) | (result.limitedByPeak ? 2 : 0)
                     | (result.outOfRange ? 4 : 0) | (result.peakAboveCeiling ? 8 : 0));
    link.learner.cancel();
    link.state.store(static_cast<int>(State::Done), std::memory_order_release);
}
} // namespace audioengine_detail

std::vector<pluginrack::ChainItem> AudioEngine::defaultChain() {
    // Channels load with no effects: the built-ins are added by picking them
    // from the plugin menu, which is also how a removed one comes back.
    return {};
}

template <typename Strip>
void AudioEngine::rebuildStripPlan(Strip& strip, double sampleRate) {
    audioengine_detail::buildRenderPlan(strip);
    const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;
    strip.cachedChainLatencySamples = chainLatencySamples(strip, rate);
    strip.cachedAlignmentLatencySamples = alignmentLatencySamples(strip, rate);
    for (auto& point : strip.tapPoints) {
        point.cachedLatencySamples = tapLatencySamples(strip, point.tap, rate);
    }
}

void AudioEngine::rebuildRenderPlan(Channel& channel, double sampleRate) {
    rebuildStripPlan(channel, sampleRate);
    refreshLatencyAlignmentLocked();
}

void AudioEngine::rebuildRenderPlan(Output& output, double sampleRate) {
    rebuildStripPlan(output, sampleRate);
    refreshLatencyAlignmentLocked();
}

void AudioEngine::rebuildAllRenderPlansLocked(double sampleRate) {
    for (auto& channel : channels) rebuildStripPlan(*channel, sampleRate);
    for (auto& output : outputs) rebuildStripPlan(*output, sampleRate);
    for (auto& bus : buses) rebuildStripPlan(*bus, sampleRate);
    refreshLatencyAlignmentLocked();
}

const juce::AudioBuffer<float>* AudioEngine::resolveSideChainSource(
    const InsertSlot& insert, bool& mono) const {
    mono = false;
    const bool preInsert =
        insert.sideChainTap == pluginrack::SideChainTap::PreInsert;
    if (insert.sideChainSource == pluginrack::SideChainSource::Channel) {
        for (const auto& channel : channels) {
            if (channel != nullptr && channel->id == insert.sideChainSourceId) {
                // A post-fader key reads the panned strip (true stereo after
                // the mono upmix); only pre-insert keys duplicate ch0 for
                // mono sources.
                mono = preInsert
                    && channel->layout == pluginrack::ChannelLayout::Mono;
                return preInsert ? &channel->preInsertTap : &channel->sideChainPostTap;
            }
        }
    } else if (insert.sideChainSource == pluginrack::SideChainSource::Output) {
        for (const auto& output : outputs) {
            if (output != nullptr && output->id == insert.sideChainSourceId) {
                mono = preInsert
                    && output->layout == pluginrack::ChannelLayout::Mono;
                return preInsert ? &output->preInsertTap : &output->sideChainPostTap;
            }
        }
    } else if (insert.sideChainSource == pluginrack::SideChainSource::Bus) {
        for (const auto& bus : buses) {
            if (bus != nullptr && bus->id == insert.sideChainSourceId) {
                mono = preInsert
                    && bus->layout == pluginrack::ChannelLayout::Mono;
                return preInsert ? &bus->preInsertTap : &bus->sideChainPostTap;
            }
        }
    }
    return nullptr;
}

void AudioEngine::refreshAllSideChainCachesLocked() {
    const auto refresh = [this](auto& inserts) {
        for (auto& insert : inserts) {
            bool mono = false;
            insert->sideChainSourceBuffer = resolveSideChainSource(*insert, mono);
            insert->sideChainSourceMono = mono;
        }
    };
    for (auto& channel : channels) refresh(channel->inserts);
    for (auto& output : outputs) refresh(output->inserts);
    for (auto& bus : buses) refresh(bus->inserts);
}

AudioEngine::StereoMeterSample AudioEngine::measureStereoBlock(
    const juce::AudioBuffer<float>& buffer, int frames) noexcept {
    StereoMeterSample sample;
    const int numSamples = juce::jmin(frames, buffer.getNumSamples());
    if (numSamples <= 0 || buffer.getNumChannels() < 2) return sample;

    // Same arithmetic as the AudioBuffer calls this replaces:
    // getMagnitude() is max(max, -min) of the samples (findMinAndMax is exact
    // for finite values), and getRMSLevel() accumulates sample * sample as a
    // float product into a double sum and returns a float. Keeping that shape
    // makes the published meters bit-identical.
    const auto measure = [numSamples](const float* data, float& peak, float& rms) {
        float lo = data[0];
        float hi = data[0];
        double sum = 0.0;
        for (int i = 0; i < numSamples; ++i) {
            const float value = data[i];
            lo = value < lo ? value : lo;
            hi = value > hi ? value : hi;
            sum += value * value;
        }
        peak = juce::jmax(hi, -lo);
        rms = static_cast<float>(std::sqrt(sum / numSamples));
    };

    measure(buffer.getReadPointer(0), sample.peakL, sample.rmsL);
    measure(buffer.getReadPointer(1), sample.peakR, sample.rmsR);
    return sample;
}

AudioEngine::AudioEngine() {
    // Never inherit a cap from the launching shell: only Settings may set one.
    audioengine_detail::setWasapiProbeCapEnvironment(false, 8);
    for (auto& slot : renderOutputs_) {
        slot.store(nullptr, std::memory_order_relaxed);
    }
    const auto cacheFile = audioengine_detail::deviceCacheFile();
    if (cacheFile.existsAsFile()) {
        std::vector<std::string> errors;
        if (!deviceCache_.loadFromFile(cacheFile.getFullPathName().toStdString(), &errors)) {
            for (const auto& error : errors) {
                juce::Logger::writeToLog("device cache: " + juce::String(error));
            }
        }
    }
    for (int i = 0; i < 3; ++i) addOutput();
    addChannel();
    latencyPollTimer.startTimer(250);
}

AudioEngine::~AudioEngine() {
    latencyPollTimer.stopTimer();
    // Clean quit: finalize every take file (header sizes + rename).
    recorder_.stop();
    abortSceneRestore();
    prepareAliveToken_->store(false, std::memory_order_release);
    stopInternalClock();
    stopDeviceOpenThread();
    // A child may have failed in the last block; the updater is about to go
    // away, so write any queued record now instead of losing it.
    cancelPendingUpdate();
    drainChildFaults();
}

void AudioEngine::openDefaultDevicesAsync() {
    {
        const juce::ScopedLock lock(stateLock);
        if (!outputs.empty()) outputs.front()->outputDeviceName = systemDefaultDeviceName();
        if (!channels.empty()) channels.front()->inputDeviceName = systemDefaultDeviceName();
    }
    openStripsDevicesAsync();
}

void AudioEngine::prepareToPlay(int maxBlockFrames) {
    prepareToPlayImpl(maxBlockFrames, true);
}

void AudioEngine::prepareToPlayImpl(int maxBlockFrames, bool openInputs) {
    // Collect the plugins under the lock but prepare them outside it: VST3
    // prepareToPlay can take tens of milliseconds (and allocate), and holding
    // stateLock across it starves the audio callback for the whole device
    // reopen. The audio thread only skips a plugin whose own try-lock is busy
    // instead of dropping every output block.
    std::vector<PluginHost*> hosts;
    const int newBlock = juce::jmax(1, maxBlockFrames);
    double prepareRate = 48000.0;
    {
        const juce::ScopedLock lock(stateLock);
        // Lower the render ceiling before touching the plugins: a shrinking
        // block must not stay renderable at the old size while they are being
        // re-prepared for the new one.
        renderBlockFrames_ = juce::jmin(renderBlockFrames_, newBlock);
        maxBlockFrames_ = newBlock;
        tapScratch.setSize(2, maxBlockFrames_, false, true, true);
        tapScratch.clear();
        monitorScratch.setSize(2, maxBlockFrames_, false, true, true);
        monitorScratch.clear();
        currentBufferSize = newBlock;
        prepareRate = currentSampleRate > 0.0 ? currentSampleRate : 48000.0;
        // The clock has negotiated. Settle every capture's read delay on the
        // real block now, so the value cannot depend on which device finished
        // probing first at load.
        for (auto& entry : inputCaptures_) {
            if (entry.second.capture != nullptr)
                entry.second.capture->applyRenderBlockFrames(maxBlockFrames_);
        }
        for (auto& channel : channels) {
            channel->buffer.setSize(2, maxBlockFrames_, false, true, true);
            channel->buffer.clear();
            channel->preInsertTap.setSize(2, maxBlockFrames_, false, true, true);
            channel->preInsertTap.clear();
            channel->postFaderTap.setSize(2, maxBlockFrames_, false, true, true);
            channel->postFaderTap.clear();
            channel->sideChainPostTap.setSize(2, maxBlockFrames_, false, true, true);
            channel->sideChainPostTap.clear();
            channel->outputTapRing.prepare(pluginrack::kMaxTapDelaySamples + maxBlockFrames_ + 2);
            for (auto& point : channel->tapPoints) {
                point.ring.prepare(pluginrack::kMaxTapDelaySamples + maxBlockFrames_ + 2);
            }
            audioengine_detail::prepareStripProcessors(*channel, prepareRate);
            channel->trimRamp.reset();
            channel->gainRampL.reset();
            channel->gainRampR.reset();
            for (auto& insert : channel->inserts) {
                insert->sideChainBuffer.setSize(2, maxBlockFrames_, false, true, true);
                insert->sideChainBuffer.clear();
                hosts.push_back(&insert->pluginHost);
            }
            meters.observeChannel(channel->id, 0.0f);
        }
        for (auto& output : outputs) {
            if (output->output != nullptr) output->output->setRenderBlockFrames(maxBlockFrames_);
            output->buffer.setSize(2, maxBlockFrames_, false, true, true);
            output->buffer.clear();
            output->preInsertTap.setSize(2, maxBlockFrames_, false, true, true);
            output->preInsertTap.clear();
            output->postFaderTap.setSize(2, maxBlockFrames_, false, true, true);
            output->postFaderTap.clear();
            output->sideChainPostTap.setSize(2, maxBlockFrames_, false, true, true);
            output->sideChainPostTap.clear();
            audioengine_detail::prepareStripProcessors(*output, prepareRate);
            output->faderRamp.reset();
            output->muteRamp.reset();
            for (auto& insert : output->inserts) {
                insert->sideChainBuffer.setSize(2, maxBlockFrames_, false, true, true);
                insert->sideChainBuffer.clear();
                hosts.push_back(&insert->pluginHost);
            }
            meters.observeOutput(output->id, 0.0f);
        }
        for (auto& bus : buses) {
            bus->buffer.setSize(2, maxBlockFrames_, false, true, true);
            bus->buffer.clear();
            bus->preInsertTap.setSize(2, maxBlockFrames_, false, true, true);
            bus->preInsertTap.clear();
            bus->postFaderTap.setSize(2, maxBlockFrames_, false, true, true);
            bus->postFaderTap.clear();
            bus->sideChainPostTap.setSize(2, maxBlockFrames_, false, true, true);
            bus->sideChainPostTap.clear();
            bus->compensation.prepare(pluginrack::kMaxTapDelaySamples + maxBlockFrames_ + 2);
            bus->outputTapRing.prepare(pluginrack::kMaxTapDelaySamples + maxBlockFrames_ + 2);
            for (auto& point : bus->tapPoints) {
                point.ring.prepare(pluginrack::kMaxTapDelaySamples + maxBlockFrames_ + 2);
            }
            audioengine_detail::prepareStripProcessors(*bus, prepareRate);
            bus->faderRamp.reset();
            bus->muteRamp.reset();
            for (auto& insert : bus->inserts) {
                insert->sideChainBuffer.setSize(2, maxBlockFrames_, false, true, true);
                insert->sideChainBuffer.clear();
                hosts.push_back(&insert->pluginHost);
            }
            meters.observeBus(bus->id, 0.0f);
        }
        // New rate: every plan's cached latency (insert reports, EQ delay,
        // limiter look-ahead) and every side-chain source is re-resolved while
        // the strips are already sized for the new block.
        rebuildAllRenderPlansLocked(prepareRate);
        for (auto& route : routes) {
            route->sendRampL.reset();
            route->sendRampR.reset();
        }
        for (auto& send : busSends) {
            send->sendRampL.reset();
            send->sendRampR.reset();
        }
        for (auto& route : busRoutes) {
            route->sendRampL.reset();
            route->sendRampR.reset();
        }
        for (auto& send : busBusSends) {
            send->sendRampL.reset();
            send->sendRampR.reset();
        }
        refreshAllSideChainCachesLocked();
    }
    // Prepare before raising the ceiling: until every host has allocated for
    // the new block the audio thread must keep rendering at the old, smaller
    // size. Handing a plugin more frames than it prepared for corrupts its
    // internal buffers and faults inside its own DSP.
    for (auto* host : hosts) {
        host->prepareToPlay(prepareRate, newBlock);
    }
    {
        const juce::ScopedLock lock(stateLock);
        renderBlockFrames_ = newBlock;
    }
    // The render block size may have changed (device reload); reopen any
    // capture whose ring was sized for a smaller block. Unchanged captures
    // are reused without touching the device.
    if (openInputs) prepareInputsWithoutBlocking();
}

void AudioEngine::pushSilenceToOutputs(int frames) {
    if (frames <= 0) return;
    // Lock-free on purpose: this is the path taken when render() lost the
    // state lock, which means the message thread is holding it. Trying to
    // acquire it here again would always fail and leave the output queues to
    // drain. Retired playbacks stay alive for the whole engine lifetime, and
    // a closed one ignores the push, so the raw pointers are safe.
    for (auto& slot : renderOutputs_) {
        if (auto* playback = slot.load(std::memory_order_acquire)) {
            playback->pushSilence(frames);
        }
    }
}

void AudioEngine::pushSilenceToOutputsLocked(int frames) {
    // The locked variant walks the live outputs so a just-removed output is
    // not fed. pushSilence() handles the declick.
    for (auto& output : outputs) {
        if (output->output) {
            output->output->pushSilence(frames);
        }
    }
}

OutputPlayback* AudioEngine::retireOutputLocked(std::shared_ptr<OutputPlayback> playback) {
    auto* raw = playback.get();
    retiredOutputs_.push_back(
        {std::move(playback), renderEpoch_, juce::Time::getMillisecondCounter()});
    return raw;
}

void AudioEngine::reclaimRetiredOutputs() {
    std::vector<std::shared_ptr<OutputPlayback>> reclaimed;
    {
        const juce::ScopedLock lock(stateLock);
        const auto nowMs = juce::Time::getMillisecondCounter();
        for (std::size_t i = 0; i < retiredOutputs_.size();) {
            auto& entry = retiredOutputs_[i];
            const bool quiet = renderEpoch_ >= entry.epoch + 2
                               && nowMs - entry.retiredAtMs > kRetiredOutputMinAgeMs;
            if (quiet && (entry.playback == nullptr || entry.playback->isFullyClosed())) {
                reclaimed.push_back(std::move(entry.playback));
                retiredOutputs_.erase(retiredOutputs_.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                ++i;
            }
        }
    }
    // Destroyed here, off stateLock: the destructor closes a device manager.
    reclaimed.clear();
}

void AudioEngine::publishRenderOutputsLocked() {
    std::size_t slot = 0;
    for (auto& output : outputs) {
        if (slot >= renderOutputs_.size()) break;
        renderOutputs_[slot].store(output->output.get(), std::memory_order_release);
        ++slot;
    }
    for (; slot < renderOutputs_.size(); ++slot) {
        renderOutputs_[slot].store(nullptr, std::memory_order_release);
    }
}

// AnalyzerTap ring writes stay allocation-free: the buffers are lazily
// allocated on the UI thread in setMode() on first activation and never
// resized thereafter, so the audio thread only memcpy-copies into them and the
// UI thread only memcpy-copies out.
void AudioEngine::AnalyzerTap::writeTap(bool postEq, const float* inL, const float* inR,
                                        int frames) noexcept {
    if (mode.get() == kOff) return;
    // Try-lock: the UI may be copying a snapshot, and a dropped visual frame
    // is cheaper than making the audio callback wait for it.
    const juce::SpinLock::ScopedTryLockType lock(ringLock);
    if (!lock.isLocked()) return;
    // Both rings stay current while the tap is on: the EQ reads Post and the
    // dynamics panel reads Pre, and they may be open at different times.
    juce::AudioBuffer<float>& ring = postEq ? post : pre;
    const int total = ring.getNumSamples();
    if (total < kSamples || frames <= 0) return;
    const int skip = juce::jmax(0, frames - total); // ring keeps the newest window
    const int n = frames - skip;
    juce::Atomic<std::uint32_t>& cursor = postEq ? postWrite : preWrite;
    const int pos = static_cast<int>(cursor.get() % static_cast<std::uint32_t>(total));
    const int first = juce::jmin(n, total - pos);
    const float* srcL = inL + skip;
    const float* srcR = inR + skip;
    float* dstL = ring.getWritePointer(0);
    float* dstR = ring.getWritePointer(1);
    std::memcpy(dstL + pos, srcL, sizeof(float) * static_cast<std::size_t>(first));
    std::memcpy(dstR + pos, srcR, sizeof(float) * static_cast<std::size_t>(first));
    if (n > first) { // wrapped segment
        std::memcpy(dstL, srcL + first, sizeof(float) * static_cast<std::size_t>(n - first));
        std::memcpy(dstR, srcR + first, sizeof(float) * static_cast<std::size_t>(n - first));
    }
    cursor.set(static_cast<std::uint32_t>((pos + n) % total));
}

void AudioEngine::AnalyzerTap::snapshot(bool postEq, float* destL, float* destR,
                                        int maxFrames) const noexcept {
    const juce::SpinLock::ScopedLockType lock(ringLock);
    const juce::AudioBuffer<float>& ring = postEq ? post : pre;
    const std::uint32_t cursor = (postEq ? postWrite : preWrite).get();
    const int total = ring.getNumSamples();
    if (total <= 0) {
        if (maxFrames > 0) {
            if (destL != nullptr) std::fill_n(destL, maxFrames, 0.0f);
            if (destR != nullptr) std::fill_n(destR, maxFrames, 0.0f);
        }
        return;
    }
    const int n = juce::jmin(maxFrames, total);
    if (n <= 0) return;
    // Newest sample sits at cursor - 1; read the newest window oldest-first
    // so the FFT sees a contiguous ramp-up ending at the freshest frame.
    const int pos = static_cast<int>(cursor % static_cast<std::uint32_t>(total));
    const int start = (pos + total - n) % total;
    const int first = juce::jmin(n, total - start);
    std::memcpy(destL, ring.getReadPointer(0) + start, sizeof(float) * static_cast<std::size_t>(first));
    std::memcpy(destR, ring.getReadPointer(1) + start, sizeof(float) * static_cast<std::size_t>(first));
    if (n > first) {
        std::memcpy(destL + first, ring.getReadPointer(0), sizeof(float) * static_cast<std::size_t>(n - first));
        std::memcpy(destR + first, ring.getReadPointer(1), sizeof(float) * static_cast<std::size_t>(n - first));
    }
}

bool AudioEngine::enqueueChildFault(const juce::String& path, int exitCode,
                                    std::uint32_t insertId) noexcept {
    const auto write = childFaultWrite.load(std::memory_order_relaxed);
    auto& slot = childFaultQueue_[write & (kChildFaultQueueCapacity - 1)];
    if (slot.sequence.load(std::memory_order_acquire) != write) {
        // Full: the caller keeps faultRecorded false and retries next block.
        childFaultDropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    ChildFaultRecord record;
    record.insertId = insertId;
    record.exitCode = exitCode;
    const char* utf8 = path.toRawUTF8();
    const int length = juce::jmin(static_cast<int>(std::strlen(utf8)),
                                  static_cast<int>(sizeof(record.pluginPath)) - 1);
    std::memcpy(record.pluginPath, utf8, static_cast<std::size_t>(length));
    record.pluginPath[length] = '\0';
    slot.record = record;
    slot.sequence.store(write + 1, std::memory_order_release);
    childFaultWrite.store(write + 1, std::memory_order_release);
    return true;
}

bool AudioEngine::reportChildFault(InsertSlot& insert, int exitCode) noexcept {
    if (insert.faultRecorded.get()) return true;
    if (!enqueueChildFault(insert.pluginPath, exitCode, insert.id)) return false;
    insert.faultRecorded = true;
    // Safe from the audio thread: AsyncUpdater only flips an atomic and the
    // message thread later runs handleAsyncUpdate() where the disk write is.
    triggerAsyncUpdate();
    return true;
}

void AudioEngine::drainChildFaults() {
    for (;;) {
        const auto read = childFaultRead.load(std::memory_order_relaxed);
        auto& slot = childFaultQueue_[read & (kChildFaultQueueCapacity - 1)];
        if (slot.sequence.load(std::memory_order_acquire) != read + 1) break;
        const ChildFaultRecord record = slot.record;
        slot.sequence.store(read + kChildFaultQueueCapacity, std::memory_order_release);
        childFaultRead.store(read + 1, std::memory_order_release);
        PluginFaultGuard::record(juce::String::fromUTF8(record.pluginPath), record.exitCode,
                                 record.insertId);
    }
}

void AudioEngine::handleAsyncUpdate() {
    drainChildFaults();
}

void AudioEngine::setTestInputFeed(TestInputFeed feed) {
    JUCE_ASSERT_MESSAGE_THREAD;
    const juce::ScopedLock lock(stateLock);
    testInputFeed_ = std::move(feed);
}

std::uint32_t AudioEngine::addTestSideChainProbe(
    std::uint32_t channelId, pluginrack::SideChainSource source,
    std::uint32_t sourceId, pluginrack::SideChainTap tap) {
    JUCE_ASSERT_MESSAGE_THREAD;
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return 0;
    std::uint32_t insertId = 1;
    for (const auto& insert : channel->inserts)
        insertId = juce::jmax(insertId, insert->id + 1);
    auto insert = std::make_unique<InsertSlot>();
    insert->id = insertId;
    insert->bypassed = true;
    insert->sideChainSource = source;
    insert->sideChainSourceId = sourceId;
    insert->sideChainTap = tap;
    insert->sideChainBuffer.setSize(2, juce::jmax(1, maxBlockFrames_), false, true, true);
    insert->sideChainBuffer.clear();
    insert->crashLabel = "test-sidechain-probe";
    insert->pluginHost.prepareToPlay(currentSampleRate, currentBufferSize);
    channel->inserts.push_back(std::move(insert));
    channel->chain.push_back({pluginrack::ChainItemType::Insert, insertId});
    rebuildRenderPlan(*channel, currentSampleRate);
    refreshAllSideChainCachesLocked();
    bumpStructureRevision();
    return insertId;
}

const juce::AudioBuffer<float>* AudioEngine::channelSideChainKey(
    std::uint32_t channelId, std::uint32_t insertId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (channel == nullptr || channel->id != channelId) continue;
        for (const auto& insert : channel->inserts) {
            if (insert != nullptr && insert->id == insertId)
                return &insert->sideChainBuffer;
        }
    }
    return nullptr;
}

void AudioEngine::startSceneFade(int totalFrames) {
    const int frames = juce::jmax(0, totalFrames);
    sceneSwapFadeTotal_.store(frames, std::memory_order_relaxed);
    sceneSwapFadeRemaining_.store(frames, std::memory_order_release);
}

void AudioEngine::render(int frames) {
    if (frames <= 0) return;

    const auto renderStart = std::chrono::steady_clock::now();
    const auto elapsedNanos = [&renderStart] {
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now() - renderStart)
                               .count();
        return static_cast<std::uint32_t>(juce::jlimit<std::int64_t>(0, 4'000'000'000, nanos));
    };

    // A quarter of the block's own time: enough for any setter, and the mixing
    // still fits into the rest.
    const auto patience = static_cast<std::int64_t>(
        0.25e9 * frames / juce::jmax(8000.0, atomicSampleRate_.load(std::memory_order_relaxed)));
    const BriefTryLock lock(stateLock, std::chrono::nanoseconds(patience));
    if (!lock.isLocked()) {
        renderMisses_.fetch_add(1, std::memory_order_relaxed);
        // Give every published output a silent block in place of this one.
        // Previously this path tried to lock again and silently did nothing, so
        // a UI-thread stall drained the queues, tripped the low-watermark
        // counter, and then repeated the last block (an audible stutter). A
        // clean faded dropout is the correct fallback; the next real block fades
        // back in.
        pushSilenceToOutputs(frames);
        recorder_.skipBlock(frames);
        recordRenderTelemetry(frames, elapsedNanos(),
                              pluginrack::AudioTelemetry::flagRenderMiss, 0);
        return;
    }

    // Oversized block: silence it, count once, skip processing. The ceiling is
    // renderBlockFrames_, which only rises once the plugins are prepared for
    // the new device block.
    if (renderBlockFrames_ > 0 && frames > renderBlockFrames_) {
        pushSilenceToOutputsLocked(frames);
        recorder_.skipBlock(frames);
        recordRenderTelemetry(frames, elapsedNanos(),
                              pluginrack::AudioTelemetry::flagOversized, 0);
        return;
    }

    const std::uint64_t epoch = ++renderEpoch_;
    const int paramRampFrames = juce::jlimit(
        1, 4096, static_cast<int>(std::lround(currentSampleRate * 0.01)));
    // Deadline-aware rendering: plan equal slices up front and check a
    // monotonic deadline before each one. A plugin that overruns now costs at
    // most one slice of audio; the rest of the block is silenced and flagged
    // instead of surrendering the whole driver callback.
    const bool slicingEnabled = slicedRender_.load(std::memory_order_relaxed);
    const bool scrubEnabled = nonFiniteScrub_.load(std::memory_order_relaxed);
    // One child-IPC deadline for the whole block: each insert sees what is left,
    // so the sum of child waits is bounded by half a block, not N half-blocks.
    PluginHost::beginChildBlockBudget(currentSampleRate, frames);
    const pluginrack::SliceLayout slices =
        pluginrack::planSlices(frames, slicingEnabled ? 4 : 1);
    const double budgetMs = slicingEnabled
                                ? pluginrack::deadlineBudgetMs(frames, currentSampleRate, 0.8)
                                : 0.0;
    bool partial = false;
    // Frames [0, validFrames) were rendered in time. A slice that misses the
    // deadline cuts the block there; stages after it still run the slices that
    // were already good instead of discarding the whole block.
    int validFrames = frames;
    // Once a stage has overrun, the slices before the cut get the full block
    // period as their budget (the original 0.8 is already spent), so a stage
    // that cannot finish them either still falls back to silence.
    const double salvageBudgetMs = slicingEnabled
                                       ? pluginrack::deadlineBudgetMs(frames, currentSampleRate, 1.0)
                                       : 0.0;
    int scrubbedThisBlock = 0;
    const auto budgetSpent = [&] {
        return pluginrack::deadlineExceededMs(
            static_cast<double>(elapsedNanos()) / 1.0e6, partial ? salvageBudgetMs : budgetMs);
    };
    // True when the slice starting at `start` must be skipped: it lies past
    // the cut an earlier stage made, or the deadline is spent.
    const auto sliceSkipped = [&](int start) {
        return start >= validFrames || budgetSpent();
    };
    const auto scrubRange = [&](juce::AudioBuffer<float>& buffer, int start, int count) {
        if (!scrubEnabled) return;
        scrubbedThisBlock += pluginrack::scrubNonFinite(
            buffer.getWritePointer(0) + start, buffer.getWritePointer(1) + start, count);
    };

    // One latch per render pass: every recorded-track player applies the same
    // group command (start, pause, stop) on this block, never one apart. A take
    // starts for all of its tracks here as well.
    playbackGroup_.beginBlock();
    recorder_.beginBlock(frames);
    // buffers are preallocated in prepareToPlay; clear used range only.
    for (auto& channel : channels) {
        channel->buffer.clear(0, frames);
        if (testInputFeed_) {
            testInputFeed_(*channel, frames);
        } else if (channel->sourceKind == pluginrack::SourceKind::Recording) {
            // A recorded track in place of a device: the ring was filled by the
            // player's reader thread, this only pops (no allocation, locks or IO).
            if (channel->player != nullptr) {
                channel->player->pull(channel->buffer.getWritePointer(0),
                                      channel->buffer.getWritePointer(1), frames);
                // A mono strip plays one side; fold a stereo file to it.
                if (channel->layout == pluginrack::ChannelLayout::Mono) {
                    pluginrack::foldToMono(channel->buffer.getWritePointer(0),
                                           channel->buffer.getWritePointer(1), frames);
                }
            }
        } else if (channel->duplexInput.get()) {
            pullDuplexInput(*channel, frames);
        } else if (channel->input) {
            channel->input->pull(channel->buffer, frames, channel->inputChannels, epoch);
        }
    }
    const auto stageDspStart = std::chrono::steady_clock::now();
    // Side-chain pre-insert keys are captured for every channel before any
    // chain runs, so an insert's key never depends on strip order. The trim
    // moves up with the capture: the key is post-trim, as before.
    for (auto& channel : channels) {
        const float trim = decibelsToGain(channel->trimDb.get());
        channel->trimRamp.setTarget(trim, paramRampFrames);
        channel->trimRamp.process(channel->buffer.getWritePointer(0), frames);
        channel->trimRamp.process(channel->buffer.getWritePointer(1), frames);
        audioengine_detail::runAutoTrim(*channel, frames, currentSampleRate);
        if (channel->preInsertTap.getNumSamples() >= frames) {
            channel->preInsertTap.copyFrom(0, 0, channel->buffer, 0, 0, frames);
            channel->preInsertTap.copyFrom(1, 0, channel->buffer, 1, 0, frames);
        }
    }
    for (auto& output : outputs) {
        output->buffer.clear(0, frames);
        output->destFeedBuffer.clear();
    }

    // Bus sends are summed after the channels so a tap can read this block's
    // signal at any chain point; the sum is also the bus's pre-insert key,
    // which lets a bus insert side-chain off its own bus.
    for (auto& bus : buses) {
        bus->buffer.clear(0, frames);
        bus->destFeedBuffer.clear();
    }

    // Resolve one insert's side-chain source into its preallocated
    // sideChainBuffer slice. Called once per insert per render slice, before
    // that insert runs. Pre-insert keys were captured at block start and
    // post-fader keys read the previous block (see the publish step at the
    // end of render), so the result does not depend on strip order.
    const auto fillSideChain = [&](InsertSlot& insert, int start, int count) {
        if (insert.sideChainBuffer.getNumSamples() < start + count) return;
        insert.sideChainBuffer.clear(start, count);
        if (insert.sideChainSource == pluginrack::SideChainSource::None
            || insert.sideChainSourceId == 0) {
            insert.sideChainKeyPeak.set(insert.sideChainKeyPeak.get() * 0.85f);
            return;
        }
        const juce::AudioBuffer<float>* source = insert.sideChainSourceBuffer;
        bool mono = insert.sideChainSourceMono;
        if (source == nullptr) {
            // The cache is refreshed under stateLock on every routing or strip
            // change, so a miss here means the plan was not rebuilt yet (or the
            // source was just removed). Resolve once and keep the answer: this
            // is the only lookup left in the render path.
            mono = false;
            source = resolveSideChainSource(insert, mono);
            insert.sideChainSourceBuffer = source;
            insert.sideChainSourceMono = mono;
        }
        if (source == nullptr || source->getNumSamples() < start + count) return;
        const float gain = decibelsToGain(insert.sideChainGainDb.get());
        insert.sideChainBuffer.copyFrom(0, start, *source, 0, start, count);
        // A mono pre-insert key feeds both side-chain legs from ch0; a
        // post-fader key from a mono strip is already stereo (mono upmix +
        // pan), so mono is false there and ch1 carries the true right leg.
        insert.sideChainBuffer.copyFrom(1, start, *source, mono ? 0 : 1, start, count);
        if (gain != 1.0f) {
            insert.sideChainBuffer.applyGain(0, start, count, gain);
            insert.sideChainBuffer.applyGain(1, start, count, gain);
        }
        const float peak = insert.sideChainBuffer.getMagnitude(0, start, count);
        const float previous = insert.sideChainKeyPeak.get();
        insert.sideChainKeyPeak.set(peak > previous ? peak : previous * 0.85f);
    };

    meters.advance(frames, currentSampleRate);
    bool anySolo = false;
    for (const auto& channel : channels) {
        anySolo = anySolo || channel->soloed.get();
    }
    // Listen solo needs a monitor output; without one soloing stays in place.
    Output* monitorOutput = nullptr;
    for (auto& output : outputs) {
        if (output->monitor.get()) { monitorOutput = output.get(); break; }
    }
    const bool listen = listenSolo_.load() && monitorOutput != nullptr &&
                        monitorScratch.getNumSamples() >= frames;
    const bool listenAfter = listenAfterFader_.load();
    if (listen) monitorScratch.clear(0, frames);

    const auto recordChildFaultIfFailed = [&](InsertSlot& insert) {
        const auto status = insert.pluginHost.childHostStatus();
        if (status.enabled && status.failed) {
            insert.failed = true;
            insert.failExitCode = status.exitCode;
            // faults.json is disk I/O: reportChildFault only bounds a record
            // for the message thread, which performs the write.
            reportChildFault(insert, status.exitCode);
        }
    };

    // Budget-skip tap advance (S2): a slice the deadline skips still clears
    // its buffer span, but every step tap ring a send or sidechain can read
    // must also advance, or readers replay the previous block's tail and
    // misalign the next block. The span was just cleared, so pushing from it
    // advances every ring with exactly the silence the buffer holds.
    // outputTapRing and (for buses) compensation are published whole-block
    // after the strip runs, cleared spans included, so they need no skip
    // push — pushing them here as well would advance the skipped span twice.
    const auto pushSkippedTapSilence = [&](auto& strip, int start, int count) {
        if (count <= 0) return;
        const float* zl = strip.buffer.getReadPointer(0, start);
        const float* zr = strip.buffer.getReadPointer(1, start);
        for (auto& point : strip.tapPoints) point.ring.push(zl, zr, count);
    };

    const auto pushStepTap = [&](auto* strip, const RenderStep& step,
                                 const juce::AudioBuffer<float>& block, int count) {
        if (!step.tapOwned) return;
        pluginrack::Tap stepTap;
        stepTap.kind = pluginrack::Tap::Kind::Item;
        stepTap.itemId = step.itemId;
        stepTap.hasItemType = true;
        stepTap.itemType = step.type;
        if (auto* point = findTapPoint(*strip, stepTap)) {
            point->ring.push(block.getReadPointer(0), block.getReadPointer(1), count);
        }
    };

    const auto runStripNonChildStep = [&](auto* strip, const RenderStep& step,
                                          juce::AudioBuffer<float>& block, int start, int count) {
        if (step.type == pluginrack::ChainItemType::Eq) {
            strip->eqTap.writeTap(false, block.getReadPointer(0), block.getReadPointer(1), count);
            if (!strip->eqBypassed.get())
                strip->eq.process(block.getWritePointer(0), block.getWritePointer(1), count);
            strip->eqTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::Dynamics) {
            strip->dynamicsTap.writeTap(false, block.getReadPointer(0), block.getReadPointer(1), count);
            if (step.index < strip->effectProcessors.size())
                strip->effectProcessors[step.index].process(
                    block.getWritePointer(0), block.getWritePointer(1), count);
            strip->dynamicsTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::Multiband) {
            strip->multibandTap.writeTap(false, block.getReadPointer(0), block.getReadPointer(1), count);
            if (step.index < strip->multibandProcessors.size())
                strip->multibandProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
            strip->multibandTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::DeEsser) {
            strip->deEsserTap.writeTap(false, block.getReadPointer(0), block.getReadPointer(1), count);
            if (step.index < strip->deEsserProcessors.size())
                strip->deEsserProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
            strip->deEsserTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::Limiter) {
            strip->limiterTap.writeTap(false, block.getReadPointer(0), block.getReadPointer(1), count);
            if (step.index < strip->limiterProcessors.size())
                strip->limiterProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
            strip->limiterTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::FeedbackSuppressor) {
            strip->feedbackTap.writeTap(false, block.getReadPointer(0), block.getReadPointer(1), count);
            if (step.index < strip->feedbackSuppressorProcessors.size())
                strip->feedbackSuppressorProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
            strip->feedbackTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::SpectralDenoiser) {
            if (step.index < strip->spectralDenoiserProcessors.size())
                strip->spectralDenoiserProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::Generator) {
            if (step.index < strip->generatorProcessors.size())
                strip->generatorProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::Saturation) {
            if (step.index < strip->saturationProcessors.size()) {
                if (step.index < strip->saturationMeters.size())
                    pluginrack::processSaturationMetered(strip->saturationProcessors[step.index],
                                                         strip->saturationMeters[step.index],
                                                         block.getWritePointer(0), block.getWritePointer(1), count,
                                                         currentSampleRate);
                else
                    strip->saturationProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
            }
        } else if (step.type == pluginrack::ChainItemType::Reverb) {
            if (step.index < strip->reverbProcessors.size())
                strip->reverbProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::Delay) {
            if (step.index < strip->delayProcessors.size())
                strip->delayProcessors[step.index].process(block.getWritePointer(0), block.getWritePointer(1), count);
        } else if (step.type == pluginrack::ChainItemType::Insert) {
            auto* insert = step.insert;
            if (insert != nullptr) {
                const bool hasSideChain =
                    insert->sideChainSource != pluginrack::SideChainSource::None
                    && insert->sideChainSourceId != 0;
                fillSideChain(*insert, start, count);
                crash_context::setCurrentRender(insert->crashLabel);
                insert->pluginHost.processBlock(
                    block, insert->bypassed.get(),
                    hasSideChain ? insert->sideChainBuffer.getReadPointer(0) + start : nullptr,
                    hasSideChain ? insert->sideChainBuffer.getReadPointer(1) + start : nullptr,
                    hasSideChain ? count : 0);
                crash_context::clearCurrentRender();
                recordChildFaultIfFailed(*insert);
            }
        }
        scrubRange(strip->buffer, start, count);
        pushStepTap(strip, step, block, count);
    };

    // Parallel wavefront across all channels: independent child-DSP inserts
    // submit together so their child processes run concurrently across cores
    // instead of serializing N IPC round trips on the audio thread.
    constexpr std::size_t kMaxWavefrontStrips = pluginrack::kMaxChannels;
    if (!channels.empty()) {
        {
            for (int slice = 0; slice < slices.count; ++slice) {
                const int start = slices.offsetAt(slice);
                const int count = slices.framesAt(slice);
                if (sliceSkipped(start)) {
                    for (auto& channel : channels) {
                        channel->buffer.clear(start, frames - start);
                        pushSkippedTapSilence(*channel, start, frames - start);
                    }
                    validFrames = juce::jmin(validFrames, start);
                    partial = true;
                    break;
                }
                const std::size_t n = std::min(channels.size(), kMaxWavefrontStrips);
                std::array<std::size_t, kMaxWavefrontStrips> stepIdx{};
                std::array<InsertSlot*, kMaxWavefrontStrips> pending{};
                std::array<bool, kMaxWavefrontStrips> done{};
                for (std::size_t s = 0; s < n; ++s) {
                    auto& channel = *channels[s];
                    juce::AudioBuffer<float> block(
                        channel.buffer.getArrayOfWritePointers(), 2, start, count);
                    if (auto* point = findTapPoint(
                            channel, pluginrack::Tap{pluginrack::Tap::Kind::Input, 0})) {
                        point->ring.push(block.getReadPointer(0), block.getReadPointer(1), count);
                    }
                    channel.analyzerTap.writeTap(false, block.getReadPointer(0), block.getReadPointer(1), count);
                }
                for (;;) {
                    bool anyPending = false;
                    bool anyRemaining = false;
                    for (std::size_t s = 0; s < n; ++s) {
                        if (done[s]) continue;
                        auto* channel = channels[s].get();
                        juce::AudioBuffer<float> block(
                            channel->buffer.getArrayOfWritePointers(), 2, start, count);
                        while (stepIdx[s] < channel->renderSteps.size()) {
                            const auto& step = channel->renderSteps[stepIdx[s]];
                            if (step.type == pluginrack::ChainItemType::Insert
                                && step.insert != nullptr
                                && !step.insert->bypassed.get()
                                && step.insert->pluginHost.rendererMode() == 1) {
                                auto* insert = step.insert;
                                const bool hasSideChain =
                                    insert->sideChainSource != pluginrack::SideChainSource::None
                                    && insert->sideChainSourceId != 0;
                                fillSideChain(*insert, start, count);
                                if (insert->pluginHost.submitChildBlock(
                                        block, false,
                                        hasSideChain ? insert->sideChainBuffer.getReadPointer(0) + start : nullptr,
                                        hasSideChain ? insert->sideChainBuffer.getReadPointer(1) + start : nullptr,
                                        hasSideChain ? count : 0)) {
                                    pending[s] = insert;
                                    anyPending = true;
                                    anyRemaining = true;
                                    break;
                                }
                                recordChildFaultIfFailed(*insert);
                                scrubRange(channel->buffer, start, count);
                                pushStepTap(channel, step, block, count);
                                ++stepIdx[s];
                                continue;
                            }
                            runStripNonChildStep(channel, step, block, start, count);
                            ++stepIdx[s];
                        }
                        if (pending[s] == nullptr && stepIdx[s] >= channel->renderSteps.size()) {
                            audioengine_detail::runFallbackSteps(*channel, channel->fallbackSteps,
                                block.getWritePointer(0), block.getWritePointer(1), count);
                            channel->analyzerTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
                            scrubRange(channel->buffer, start, count);
                            done[s] = true;
                        }
                    }
                    if (!anyPending) break;
                    for (std::size_t s = 0; s < n; ++s) {
                        if (pending[s] == nullptr) continue;
                        auto* channel = channels[s].get();
                        auto* insert = pending[s];
                        pending[s] = nullptr;
                        juce::AudioBuffer<float> block(
                            channel->buffer.getArrayOfWritePointers(), 2, start, count);
                        insert->pluginHost.finishChildBlock(block);
                        recordChildFaultIfFailed(*insert);
                        scrubRange(channel->buffer, start, count);
                        pushStepTap(channel, channel->renderSteps[stepIdx[s]], block, count);
                        ++stepIdx[s];
                        if (stepIdx[s] >= channel->renderSteps.size()) {
                            audioengine_detail::runFallbackSteps(*channel, channel->fallbackSteps,
                                block.getWritePointer(0), block.getWritePointer(1), count);
                            channel->analyzerTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
                            scrubRange(channel->buffer, start, count);
                            done[s] = true;
                        } else {
                            anyRemaining = true;
                        }
                    }
                    if (!anyRemaining) break;
                }
            }
        }
    }

    const bool loudnessEnabled = loudnessMeterEnabled_.load(std::memory_order_relaxed);
    for (auto& channel : channels) {
        const bool silent = channel->muted.get() || (anySolo && !listen && !channel->soloed.get());
        const float gain = silent ? 0.0f : decibelsToGain(channel->gainDb.get());
        const float theta = (channel->pan.get() + 1.0f) * juce::MathConstants<float>::pi / 4.0f;
        // PAN EVERYWHERE (09-R1): a mono strip is upmixed to dual-mono before
        // the pan law, so every post-pan tap (bus sends, output routes) carries
        // true L and R. Pre-pan taps were already pushed during the chain run.
        // Pre-fader record tap: after the chain, before fader/mute/solo/pan.
        // The recorder keeps the track list the take started with and ignores
        // every other strip. The arm flag only picks the next take's tracks:
        // checking it here would cut a hole that shifts the rest of the file.
        // A mono strip has no valid right channel yet, so it feeds left twice.
        if (recorder_.isRecording()
            && recorder_.tapPoint() == pluginrack::RecordTapPoint::PreFader) {
            const float* recLeft = channel->buffer.getReadPointer(0);
            recorder_.pushBlock(pluginrack::RecordSourceKind::Channel, channel->id, recLeft,
                                channel->layout == pluginrack::ChannelLayout::Mono
                                    ? recLeft : channel->buffer.getReadPointer(1),
                                frames);
        }
        if (channel->layout == pluginrack::ChannelLayout::Mono) {
            channel->buffer.copyFrom(1, 0, channel->buffer, 0, 0, frames);
        }
        const bool listenFeed = listen && anySolo && channel->soloed.get();
        if (listenFeed && !listenAfter) {
            monitorScratch.addFrom(0, 0, channel->buffer, 0, 0, frames);
            monitorScratch.addFrom(1, 0, channel->buffer, 1, 0, frames);
        }
        const float targetL = silent ? 0.0f : gain * std::cos(theta);
        const float targetR = silent ? 0.0f : gain * std::sin(theta);
        channel->gainRampL.setTarget(targetL, paramRampFrames);
        channel->gainRampR.setTarget(targetR, paramRampFrames);
        channel->gainRampL.process(channel->buffer.getWritePointer(0), frames);
        channel->gainRampR.process(channel->buffer.getWritePointer(1), frames);
        if (listenFeed && listenAfter) {
            monitorScratch.addFrom(0, 0, channel->buffer, 0, 0, frames);
            monitorScratch.addFrom(1, 0, channel->buffer, 1, 0, frames);
        }
        if (recorder_.isRecording()
            && recorder_.tapPoint() == pluginrack::RecordTapPoint::PostFader) {
            recorder_.pushBlock(pluginrack::RecordSourceKind::Channel, channel->id,
                                channel->buffer.getReadPointer(0),
                                channel->buffer.getReadPointer(1), frames);
        }
        if (channel->postFaderTap.getNumSamples() >= frames) {
            channel->postFaderTap.copyFrom(0, 0, channel->buffer, 0, 0, frames);
            channel->postFaderTap.copyFrom(1, 0, channel->buffer, 1, 0, frames);
            channel->outputTapRing.push(channel->postFaderTap.getReadPointer(0),
                                        channel->postFaderTap.getReadPointer(1), frames);
        }

        // One read pass for both peaks and both RMS levels. The numbers are
        // the ones the four AudioBuffer queries produced.
        const auto meter = measureStereoBlock(channel->buffer, frames);
        channel->peak = meters.observeChannelRealtime(channel->id,
                                                      juce::jmax(meter.peakL, meter.peakR));
        channel->peakL = meter.peakL;
        channel->peakR = meter.peakR;
        channel->rmsL = meter.rmsL;
        channel->rmsR = meter.rmsR;

        // Momentary loudness for the LUFS readout: the same block through the
        // BS.1770 K-weighting, averaged over 400 ms.
        if (loudnessEnabled) {
            channel->lufs = channel->loudnessMeter.process(
                channel->buffer.getReadPointer(0), channel->buffer.getReadPointer(1), frames,
                currentSampleRate);
        }
        channel->extraMeters.process(channel->buffer.getReadPointer(0),
                                     channel->buffer.getReadPointer(1), frames,
                                     currentSampleRate);
    }


    // Tap compensation. Each output pads every path that lands on its mix
    // point to the longest one there: a send is padded to its bus's longest
    // incoming channel, a bus route carries that input plus the bus chain, and
    // a direct route is padded to the output's longest path. A channel that
    // routes only to a low-latency monitor therefore never inherits another
    // output's bus delay. Compensation only changes the delay: with it off
    // every path still reads the tap the user selected, just with no
    // alignment delay.
    const bool compensate = latencyCompensation_.load();

    // A tap read is either a pre-pan ring/scratch buffer (Input taps and the
    // ring of a found Item tap point) or the post-pan stereo signal (Output
    // taps, and the post-fader fallback for an Item tap whose row left the
    // chain). Only the first kind keeps the mono ch0 convention; the post-pan
    // buffer carries true L/R after the mono upmix, so its right leg is ch1.
    struct TapRead {
        const juce::AudioBuffer<float>* buffer = nullptr;
        bool postPan = false;
    };

    const auto tapSource = [&](Channel& channel, const pluginrack::Tap& tap,
                               int delay) -> TapRead {
        if (tap.kind == pluginrack::Tap::Kind::Output) {
            if (delay <= 0) return {&channel.postFaderTap, true};
            channel.outputTapRing.read(delay, tapScratch.getWritePointer(0),
                                       tapScratch.getWritePointer(1), frames);
            return {&tapScratch, true};
        }
        if (const auto* point = findTapPoint(channel, tap)) {
            point->ring.read(delay, tapScratch.getWritePointer(0),
                             tapScratch.getWritePointer(1), frames);
            return {&tapScratch, false};
        }
        // Unreachable: refreshLatencyAlignmentLocked allocates a point for
        // every tap a send or route reads. A miss is a refresh bug; the
        // post-fader fallback below only keeps release builds silent.
        jassertfalse;
        return {&channel.postFaderTap, true};
    };

    // How much of the strip's chain latency sits at or before this tap. The
    // plan cached each TapPoint's figure, so neither send nor route re-walks
    // the chain: 0 at the input, the point's cached value for an Item tap, and
    // the strip total for the output tap (an Item that left the chain falls
    // back to the post-fader signal, whose delay is 0).
    const auto tapLatencyFor = [this](const Channel& channel, const pluginrack::Tap& tap) {
        if (tap.kind == pluginrack::Tap::Kind::Input) return 0;
        if (tap.kind == pluginrack::Tap::Kind::Item) {
            const auto* point = findTapPoint(channel, tap);
            return point != nullptr ? point->cachedLatencySamples : 0;
        }
        return channel.cachedChainLatencySamples;
    };

    // Bus-strip versions of the channel tap helpers above. A bus-bus send or
    // bus route reads the source bus at its tap; Output taps read the
    // post-fader buffer, Item taps read their ring, Input reads pre-insert.
    const auto busTapSource = [&](Output& bus, const pluginrack::Tap& tap,
                                  int delay) -> TapRead {
        if (tap.kind == pluginrack::Tap::Kind::Output) {
            if (delay <= 0) return {&bus.postFaderTap, true};
            bus.outputTapRing.read(delay, tapScratch.getWritePointer(0),
                                   tapScratch.getWritePointer(1), frames);
            return {&tapScratch, true};
        }
        if (tap.kind == pluginrack::Tap::Kind::Input) {
            // The sequential bus path pushes the Input TapPoint ring every
            // slice after the bus-bus sums land, so the ring holds the full
            // input sum at any delay including zero. preInsertTap is captured
            // before those sums and would drop upstream buses at zero delay;
            // it stays only as the fallback when no point was allocated, and
            // for sidechains, which read the buffer directly.
            if (const auto* point = findTapPoint(bus, tap)) {
                point->ring.read(delay, tapScratch.getWritePointer(0),
                                 tapScratch.getWritePointer(1), frames);
                return {&tapScratch, false};
            }
            // Same unreachable-miss rule as the channel Input tap above.
            jassertfalse;
            return {&bus.preInsertTap, false};
        }
        if (const auto* point = findTapPoint(bus, tap)) {
            point->ring.read(delay, tapScratch.getWritePointer(0),
                             tapScratch.getWritePointer(1), frames);
            return {&tapScratch, false};
        }
        // Same unreachable-miss rule as the channel Item tap above.
        jassertfalse;
        return {&bus.postFaderTap, true};
    };

    const auto busTapLatencyFor = [this](const Output& bus, const pluginrack::Tap& tap) {
        if (tap.kind == pluginrack::Tap::Kind::Input) return 0;
        if (tap.kind == pluginrack::Tap::Kind::Item) {
            const auto* point = findTapPoint(bus, tap);
            return point != nullptr ? point->cachedLatencySamples : 0;
        }
        return bus.cachedChainLatencySamples;
    };

    for (const auto& send : busSends) {
        // P01: the plan resolved these once; re-check the id so a stale plan
        // can never route a send to a strip that replaced the original.
        if (send->cachedChannelIndex >= channels.size()
            || send->cachedBusIndex >= buses.size()
            || channels[send->cachedChannelIndex] == nullptr
            || buses[send->cachedBusIndex] == nullptr
            || channels[send->cachedChannelIndex]->id != send->channelId
            || buses[send->cachedBusIndex]->id != send->busId) {
            continue;
        }
        auto& sourceChannel = *channels[send->cachedChannelIndex];
        auto& busStrip = *buses[send->cachedBusIndex];
        if (sourceChannel.postFaderTap.getNumSamples() < frames) continue;
        const float sendGainL = decibelsToGain(send->sendGainDbL.get());
        const float sendGainR = decibelsToGain(send->sendGainDbR.get());
        send->sendRampL.setTarget(sendGainL, paramRampFrames);
        send->sendRampR.setTarget(sendGainR, paramRampFrames);
        if (send->sendRampL.isSilent() && send->sendRampR.isSilent()) continue;
        // Pad the send to the bus exit: the tap itself is already aligned to
        // the source end, so the extra delay is the bus exit minus this feed's
        // arrival (the channel alignment) and its downstream travel to its
        // join. A pre-chain join bills the whole bus chain; a deeper join
        // stretches shorter paths less.
        const int sendExtra = compensate
            ? juce::jmax(0, busStrip.cachedExitLatencySamples
                             - sourceChannel.cachedAlignmentLatencySamples
                             - send->cachedDestDownstream)
            : 0;
        const int delay = compensate
            ? juce::jmin(pluginrack::kMaxTapDelaySamples,
                         juce::jmax(0, sourceChannel.cachedChainLatencySamples
                                           - tapLatencyFor(sourceChannel, send->tap))
                             + sendExtra)
            : 0;
        const auto read = tapSource(sourceChannel, send->tap, delay);
        const auto* source = read.buffer;
        if (source->getNumSamples() < frames) continue;
        // A mono post-pan tap reads the upmix (true R on ch1); only
        // pre-pan ring/scratch taps keep reading ch0.
        const int rightTap = (sourceChannel.layout == pluginrack::ChannelLayout::Mono
                              && !read.postPan)
                                 ? 0
                                 : 1;
        // A destination join owns its stereo pair in the bus feed buffer;
        // otherwise the send lands in the legacy pre-chain sum.
        juce::AudioBuffer<float>* sumBuffer = &busStrip.buffer;
        int sumLeft = 0;
        int sumRight = 1;
        if (send->cachedDestFeedIndex >= 0
            && send->cachedDestFeedIndex * 2 + 1 < busStrip.destFeedBuffer.getNumChannels()) {
            sumBuffer = &busStrip.destFeedBuffer;
            sumLeft = send->cachedDestFeedIndex * 2;
            sumRight = sumLeft + 1;
        }
        if (!send->sendRampL.isSilent())
            send->sendRampL.addScaled(sumBuffer->getWritePointer(sumLeft),
                                      source->getReadPointer(0), frames);
        if (!send->sendRampR.isSilent())
            send->sendRampR.addScaled(sumBuffer->getWritePointer(sumRight),
                                      source->getReadPointer(rightTap), frames);
    }
    // The send sum is the bus's pre-insert key: publish a trimmed copy for
    // bus-to-bus keys before any bus chain runs, so keys are order
    // independent. The mix buffer itself is trimmed once later, after the
    // bus-bus feeds join it — trimming here as well would bill direct
    // sends twice.
    for (auto& bus : buses) {
        if (bus->preInsertTap.getNumSamples() >= frames) {
            bus->preInsertTap.copyFrom(0, 0, bus->buffer, 0, 0, frames);
            bus->preInsertTap.copyFrom(1, 0, bus->buffer, 1, 0, frames);
            const float busTrim = decibelsToGain(bus->trimDb.get());
            if (busTrim != 1.0f) {
                bus->preInsertTap.applyGain(0, 0, frames, busTrim);
                bus->preInsertTap.applyGain(1, 0, frames, busTrim);
            }
        }
    }

    // Add every destination feed whose join fires now: a join with stepAfter
    // == completedSteps lands right after that many renderSteps ran on this
    // slice. Joins are sorted mid-chain-first, so the cursor walks them once
    // per slice; post-fader joins run separately, after the fader.
    const auto joinFeedsAtStep = [](Output* strip, int completedSteps,
                                   std::size_t& cursor, int start, int count) {
        if (strip == nullptr) return;
        while (cursor < strip->destJoins.size()) {
            const auto& join = strip->destJoins[cursor];
            if (join.postFader || join.stepAfter != completedSteps) break;
            const int ch = static_cast<int>(cursor) * 2;
            if (ch + 1 < strip->destFeedBuffer.getNumChannels()
                && strip->destFeedBuffer.getNumSamples() >= start + count) {
                strip->buffer.addFrom(0, start, strip->destFeedBuffer, ch, start, count, 1.0f);
                strip->buffer.addFrom(1, start, strip->destFeedBuffer, ch + 1, start, count, 1.0f);
            }
            ++cursor;
        }
    };

    // Add the post-fader destination feeds: whole-block, after the fader
    // (and, on outputs, before layout, flip and the scene-swap fade), before
    // the post-fader tap publishes.
    const auto joinPostFaderFeeds = [&](Output* strip, int frames) {
        if (strip == nullptr) return;
        for (std::size_t i = 0; i < strip->destJoins.size(); ++i) {
            if (!strip->destJoins[i].postFader) continue;
            const int ch = static_cast<int>(i) * 2;
            if (ch + 1 >= strip->destFeedBuffer.getNumChannels()
                || strip->destFeedBuffer.getNumSamples() < frames) continue;
            // Post-chain joins land after the last scrub, so quarantine the
            // feed first: a tap on a raw input can inject non-finite samples.
            if (scrubEnabled) {
                scrubbedThisBlock += pluginrack::scrubNonFinite(
                    strip->destFeedBuffer.getWritePointer(ch),
                    strip->destFeedBuffer.getWritePointer(ch + 1), frames);
            }
            strip->buffer.addFrom(0, 0, strip->destFeedBuffer, ch, 0, frames, 1.0f);
            strip->buffer.addFrom(1, 0, strip->destFeedBuffer, ch + 1, 0, frames, 1.0f);
        }
    };

    const auto processOutputStage = [&](auto& strips) {
        if (strips.empty()) return;
        for (int slice = 0; slice < slices.count; ++slice) {
            const int start = slices.offsetAt(slice);
            const int count = slices.framesAt(slice);
            if (sliceSkipped(start)) {
                for (auto& strip : strips) {
                    strip->buffer.clear(start, frames - start);
                    pushSkippedTapSilence(*strip, start, frames - start);
                }
                validFrames = juce::jmin(validFrames, start);
                partial = true;
                break;
            }
            const std::size_t n = std::min(strips.size(), kMaxWavefrontStrips);
            std::array<std::size_t, kMaxWavefrontStrips> stepIdx{};
            std::array<std::size_t, kMaxWavefrontStrips> joinCursor{};
            std::array<InsertSlot*, kMaxWavefrontStrips> pending{};
            std::array<bool, kMaxWavefrontStrips> done{};
            for (std::size_t s = 0; s < n; ++s) {
                auto& strip = *strips[s];
                juce::AudioBuffer<float> block(
                    strip.buffer.getArrayOfWritePointers(), 2, start, count);
                strip.analyzerTap.writeTap(false, block.getReadPointer(0), block.getReadPointer(1), count);
            }
            // Row-zero joins fire before the first step runs: completedSteps
            // only grows after a step, so without this a first-row landing
            // never fires and its stuck cursor blocks every later join.
            for (std::size_t s = 0; s < n; ++s)
                joinFeedsAtStep(strips[s].get(), 0, joinCursor[s], start, count);
            for (;;) {
                bool anyPending = false;
                bool anyRemaining = false;
                for (std::size_t s = 0; s < n; ++s) {
                    if (done[s]) continue;
                    auto* strip = strips[s].get();
                    juce::AudioBuffer<float> block(
                        strip->buffer.getArrayOfWritePointers(), 2, start, count);
                    while (stepIdx[s] < strip->renderSteps.size()) {
                        const auto& step = strip->renderSteps[stepIdx[s]];
                        if (step.type == pluginrack::ChainItemType::Insert
                            && step.insert != nullptr
                            && !step.insert->bypassed.get()
                            && step.insert->pluginHost.rendererMode() == 1) {
                            auto* insert = step.insert;
                            const bool hasSideChain =
                                insert->sideChainSource != pluginrack::SideChainSource::None
                                && insert->sideChainSourceId != 0;
                            fillSideChain(*insert, start, count);
                            if (insert->pluginHost.submitChildBlock(
                                    block, false,
                                    hasSideChain ? insert->sideChainBuffer.getReadPointer(0) + start : nullptr,
                                    hasSideChain ? insert->sideChainBuffer.getReadPointer(1) + start : nullptr,
                                    hasSideChain ? count : 0)) {
                                pending[s] = insert;
                                anyPending = true;
                                anyRemaining = true;
                                break;
                            }
                            recordChildFaultIfFailed(*insert);
                            scrubRange(strip->buffer, start, count);
                            pushStepTap(strip, step, block, count);
                            ++stepIdx[s];
                            joinFeedsAtStep(strip, static_cast<int>(stepIdx[s]), joinCursor[s], start, count);
                            continue;
                        }
                        runStripNonChildStep(strip, step, block, start, count);
                        ++stepIdx[s];
                        joinFeedsAtStep(strip, static_cast<int>(stepIdx[s]), joinCursor[s], start, count);
                    }
                    if (pending[s] == nullptr && stepIdx[s] >= strip->renderSteps.size()) {
                        audioengine_detail::runFallbackSteps(*strip, strip->fallbackSteps,
                            block.getWritePointer(0), block.getWritePointer(1), count);
                        strip->analyzerTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
                        scrubRange(strip->buffer, start, count);
                        done[s] = true;
                    }
                }
                if (!anyPending) break;
                for (std::size_t s = 0; s < n; ++s) {
                    if (pending[s] == nullptr) continue;
                    auto* strip = strips[s].get();
                    auto* insert = pending[s];
                    pending[s] = nullptr;
                    juce::AudioBuffer<float> block(
                        strip->buffer.getArrayOfWritePointers(), 2, start, count);
                    insert->pluginHost.finishChildBlock(block);
                    recordChildFaultIfFailed(*insert);
                    scrubRange(strip->buffer, start, count);
                    pushStepTap(strip, strip->renderSteps[stepIdx[s]], block, count);
                    ++stepIdx[s];
                    joinFeedsAtStep(strip, static_cast<int>(stepIdx[s]), joinCursor[s], start, count);
                    if (stepIdx[s] >= strip->renderSteps.size()) {
                        audioengine_detail::runFallbackSteps(*strip, strip->fallbackSteps,
                            block.getWritePointer(0), block.getWritePointer(1), count);
                        strip->analyzerTap.writeTap(true, block.getReadPointer(0), block.getReadPointer(1), count);
                        scrubRange(strip->buffer, start, count);
                        done[s] = true;
                    } else {
                        anyRemaining = true;
                    }
                }
                if (!anyRemaining) break;
            }
        }
    };

    // Buses build in topological order so a bus-bus feed lands before its
    // destination runs its chain. Each bus sums its incoming bus-bus feeds
    // (sources are already finished), then trims, runs its chain with tap
    // pushes, and publishes fader/post-fader/compensation for downstream.
    const auto runSingleBusStrip = [&](Output* strip) {
        if (strip == nullptr) return;
        for (int slice = 0; slice < slices.count; ++slice) {
            const int start = slices.offsetAt(slice);
            const int count = slices.framesAt(slice);
            if (sliceSkipped(start)) {
                strip->buffer.clear(start, frames - start);
                pushSkippedTapSilence(*strip, start, frames - start);
                validFrames = juce::jmin(validFrames, start);
                partial = true;
                break;
            }
            juce::AudioBuffer<float> block(
                strip->buffer.getArrayOfWritePointers(), 2, start, count);
            strip->analyzerTap.writeTap(false, block.getReadPointer(0),
                                        block.getReadPointer(1), count);
            if (auto* inPoint = findTapPoint(
                    *strip, pluginrack::Tap{pluginrack::Tap::Kind::Input, 0})) {
                inPoint->ring.push(block.getReadPointer(0), block.getReadPointer(1), count);
            }
            // Row-zero joins fire before the first step runs (see below).
            std::size_t stepIdx = 0;
            std::size_t joinCursor = 0;
            InsertSlot* pending = nullptr;
            bool done = false;
            // Row-zero joins fire before the first step runs: completedSteps
            // only grows after a step, so without this a first-row landing
            // never fires and its stuck cursor blocks every later join.
            joinFeedsAtStep(strip, 0, joinCursor, start, count);
            for (;;) {
                while (!done && stepIdx < strip->renderSteps.size()) {
                    const auto& step = strip->renderSteps[stepIdx];
                    if (step.type == pluginrack::ChainItemType::Insert
                        && step.insert != nullptr
                        && !step.insert->bypassed.get()
                        && step.insert->pluginHost.rendererMode() == 1) {
                        auto* insert = step.insert;
                        const bool hasSideChain =
                            insert->sideChainSource != pluginrack::SideChainSource::None
                            && insert->sideChainSourceId != 0;
                        fillSideChain(*insert, start, count);
                        if (insert->pluginHost.submitChildBlock(
                                block, false,
                                hasSideChain ? insert->sideChainBuffer.getReadPointer(0) + start : nullptr,
                                hasSideChain ? insert->sideChainBuffer.getReadPointer(1) + start : nullptr,
                                hasSideChain ? count : 0)) {
                            pending = insert;
                            break;
                        }
                        recordChildFaultIfFailed(*insert);
                        scrubRange(strip->buffer, start, count);
                        pushStepTap(strip, step, block, count);
                        ++stepIdx;
                        joinFeedsAtStep(strip, static_cast<int>(stepIdx), joinCursor, start, count);
                        continue;
                    }
                    runStripNonChildStep(strip, step, block, start, count);
                    ++stepIdx;
                    joinFeedsAtStep(strip, static_cast<int>(stepIdx), joinCursor, start, count);
                }
                if (pending != nullptr) {
                    auto* insert = pending;
                    pending = nullptr;
                    insert->pluginHost.finishChildBlock(block);
                    recordChildFaultIfFailed(*insert);
                    scrubRange(strip->buffer, start, count);
                    if (stepIdx < strip->renderSteps.size())
                        pushStepTap(strip, strip->renderSteps[stepIdx], block, count);
                    ++stepIdx;
                    joinFeedsAtStep(strip, static_cast<int>(stepIdx), joinCursor, start, count);
                    continue;
                }
                if (stepIdx >= strip->renderSteps.size() && !done) {
                    audioengine_detail::runFallbackSteps(*strip, strip->fallbackSteps,
                        block.getWritePointer(0), block.getWritePointer(1), count);
                    strip->analyzerTap.writeTap(true, block.getReadPointer(0),
                                                block.getReadPointer(1), count);
                    scrubRange(strip->buffer, start, count);
                    done = true;
                }
                break;
            }
        }
    };

    const auto busIndexById = [&](std::uint32_t id) -> std::size_t {
        for (std::size_t i = 0; i < buses.size(); ++i)
            if (buses[i] != nullptr && buses[i]->id == id) return i;
        return buses.size();
    };
    for (std::size_t bi : busProcessOrder) {
        if (bi >= buses.size() || buses[bi] == nullptr) continue;
        auto& bus = *buses[bi];
        // Sum incoming bus-bus feeds from already-finished sources.
        for (const auto& send : busBusSends) {
            if (send->toBusId != bus.id) continue;
            const std::size_t fromIdx = busIndexById(send->fromBusId);
            if (fromIdx >= buses.size() || buses[fromIdx] == nullptr) continue;
            auto& source = *buses[fromIdx];
            const float gainL = decibelsToGain(send->sendGainDbL.get());
            const float gainR = decibelsToGain(send->sendGainDbR.get());
            send->sendRampL.setTarget(gainL, paramRampFrames);
            send->sendRampR.setTarget(gainR, paramRampFrames);
            if (send->sendRampL.isSilent() && send->sendRampR.isSilent()) continue;
            const int sendExtra = compensate
                ? juce::jmax(0, bus.cachedExitLatencySamples
                                     - source.cachedExitLatencySamples
                                     - send->cachedDestDownstream)
                : 0;
            const int delay = compensate
                ? juce::jmin(pluginrack::kMaxTapDelaySamples,
                             juce::jmax(0, source.cachedChainLatencySamples
                                               - busTapLatencyFor(source, send->tap))
                                 + sendExtra)
                : 0;
            const auto read = busTapSource(source, send->tap, delay);
            if (read.buffer->getNumSamples() < frames) continue;
            const int rightTap = (source.layout == pluginrack::ChannelLayout::Mono
                                  && !read.postPan)
                                     ? 0
                                     : 1;
            juce::AudioBuffer<float>* sumBuffer = &bus.buffer;
            int sumLeft = 0;
            int sumRight = 1;
            if (send->cachedDestFeedIndex >= 0
                && send->cachedDestFeedIndex * 2 + 1 < bus.destFeedBuffer.getNumChannels()) {
                sumBuffer = &bus.destFeedBuffer;
                sumLeft = send->cachedDestFeedIndex * 2;
                sumRight = sumLeft + 1;
            }
            if (!send->sendRampL.isSilent())
                send->sendRampL.addScaled(sumBuffer->getWritePointer(sumLeft),
                                          read.buffer->getReadPointer(0), frames);
            if (!send->sendRampR.isSilent())
                send->sendRampR.addScaled(sumBuffer->getWritePointer(sumRight),
                                          read.buffer->getReadPointer(rightTap), frames);
        }
        const float busTrim = decibelsToGain(bus.trimDb.get());
        if (busTrim != 1.0f) {
            bus.buffer.applyGain(0, 0, frames, busTrim);
            bus.buffer.applyGain(1, 0, frames, busTrim);
        }
        // preInsertTap keeps the order-independent sum published up front; a
        // per-bus overwrite here would make sidechain keys depend on bus
        // processing order, so it stays untouched for the whole block.
        runSingleBusStrip(&bus);
        bus.faderRamp.setTarget(decibelsToGain(bus.gainDb.get()), paramRampFrames);
        bus.faderRamp.process(bus.buffer.getWritePointer(0), frames);
        bus.faderRamp.process(bus.buffer.getWritePointer(1), frames);
        // The post-chain joins land after the bus fader, mirroring the
        // offline mixer where an Output-landing feed skips the destination
        // fader: mute, taps and meters still see it.
        joinPostFaderFeeds(&bus, frames);
        // Mute lands after the post-fader joins: a muted bus passes nothing,
        // neither its chain nor feeds landing past its fader.
        bus.muteRamp.setTarget(bus.muted.get() ? 0.0f : 1.0f, paramRampFrames);
        bus.muteRamp.process(bus.buffer.getWritePointer(0), frames);
        bus.muteRamp.process(bus.buffer.getWritePointer(1), frames);
        if (bus.postFaderTap.getNumSamples() >= frames) {
            bus.postFaderTap.copyFrom(0, 0, bus.buffer, 0, 0, frames);
            bus.postFaderTap.copyFrom(1, 0, bus.buffer, 1, 0, frames);
            bus.compensation.push(bus.postFaderTap.getReadPointer(0),
                                   bus.postFaderTap.getReadPointer(1), frames);
            bus.outputTapRing.push(bus.postFaderTap.getReadPointer(0),
                                   bus.postFaderTap.getReadPointer(1), frames);
        }
        if (recorder_.isRecording()) {
            recorder_.pushBlock(pluginrack::RecordSourceKind::Bus, bus.id,
                                bus.buffer.getReadPointer(0), bus.buffer.getReadPointer(1),
                                frames);
        }
        const auto meter = measureStereoBlock(bus.buffer, frames);
        bus.peak = meters.observeBusRealtime(bus.id, juce::jmax(meter.peakL, meter.peakR));
        bus.peakL = meter.peakL;
        bus.peakR = meter.peakR;
        bus.rmsL = meter.rmsL;
        bus.rmsR = meter.rmsR;
        bus.extraMeters.process(bus.buffer.getReadPointer(0), bus.buffer.getReadPointer(1),
                                frames, currentSampleRate);
        bus.programLoudness.process(bus.buffer.getReadPointer(0),
                                    bus.buffer.getReadPointer(1), frames, currentSampleRate);
        bus.spectrumTap.write(bus.buffer.getReadPointer(0), bus.buffer.getReadPointer(1),
                              frames);
    }

    // Bus routes add a finished bus into its output, in parallel with any
    // direct channel route. Outputs run their chain after this.
    for (const auto& route : busRoutes) {
        if (route->cachedBusIndex >= buses.size()
            || route->cachedOutputIndex >= outputs.size()
            || buses[route->cachedBusIndex] == nullptr
            || outputs[route->cachedOutputIndex] == nullptr
            || buses[route->cachedBusIndex]->id != route->busId
            || outputs[route->cachedOutputIndex]->id != route->outputId) {
            continue;
        }
        auto& busStrip = *buses[route->cachedBusIndex];
        auto& outputStrip = *outputs[route->cachedOutputIndex];
        const float sendGainL = decibelsToGain(route->sendGainDbL.get());
        const float sendGainR = decibelsToGain(route->sendGainDbR.get());
        route->sendRampL.setTarget(sendGainL, paramRampFrames);
        route->sendRampR.setTarget(sendGainR, paramRampFrames);
        if (route->sendRampL.isSilent() && route->sendRampR.isSilent()) continue;
        const int busExtra = compensate
            ? juce::jmax(0, outputStrip.cachedMaxPathLatencySamples
                              - busStrip.cachedExitLatencySamples
                              - route->cachedDestDownstream)
            : 0;
        const int busDelay = compensate
            ? juce::jmin(pluginrack::kMaxTapDelaySamples,
                         juce::jmax(0, busStrip.cachedChainLatencySamples
                                           - busTapLatencyFor(busStrip, route->tap))
                             + busExtra)
            : 0;
        const auto read = busTapSource(busStrip, route->tap, busDelay);
        // Same guard as the send loops: a tap buffer shorter than the block
        // (mid-resize) must be skipped, not read past its end.
        if (read.buffer->getNumSamples() < frames) continue;
        const int rightTap = (busStrip.layout == pluginrack::ChannelLayout::Mono
                              && !read.postPan)
                                 ? 0
                                 : 1;
        juce::AudioBuffer<float>* sumBuffer = &outputStrip.buffer;
        int sumLeft = 0;
        int sumRight = 1;
        if (route->cachedDestFeedIndex >= 0
            && route->cachedDestFeedIndex * 2 + 1 < outputStrip.destFeedBuffer.getNumChannels()) {
            sumBuffer = &outputStrip.destFeedBuffer;
            sumLeft = route->cachedDestFeedIndex * 2;
            sumRight = sumLeft + 1;
        }
        if (!route->sendRampL.isSilent())
            route->sendRampL.addScaled(sumBuffer->getWritePointer(sumLeft),
                                       read.buffer->getReadPointer(0), frames);
        if (!route->sendRampR.isSilent())
            route->sendRampR.addScaled(sumBuffer->getWritePointer(sumRight),
                                       read.buffer->getReadPointer(rightTap), frames);
    }

    for (const auto& route : routes) {
        if (route->cachedChannelIndex >= channels.size()
            || route->cachedOutputIndex >= outputs.size()
            || channels[route->cachedChannelIndex] == nullptr
            || outputs[route->cachedOutputIndex] == nullptr
            || channels[route->cachedChannelIndex]->id != route->channelId
            || outputs[route->cachedOutputIndex]->id != route->outputId) {
            continue;
        }

        const float sendGainL = decibelsToGain(route->sendGainDbL.get());
        const float sendGainR = decibelsToGain(route->sendGainDbR.get());
        route->sendRampL.setTarget(sendGainL, paramRampFrames);
        route->sendRampR.setTarget(sendGainR, paramRampFrames);
        if (route->sendRampL.isSilent() && route->sendRampR.isSilent()) {
            continue;
        }
        auto& sourceChannel = *channels[route->cachedChannelIndex];
        auto& outputStrip = *outputs[route->cachedOutputIndex];
        const int routeExtra = compensate
            ? juce::jmax(0, outputStrip.cachedMaxPathLatencySamples
                                 - sourceChannel.cachedAlignmentLatencySamples
                                 - route->cachedDestDownstream)
            : 0;
        const int delay = compensate
            ? juce::jmin(pluginrack::kMaxTapDelaySamples,
                         juce::jmax(0, sourceChannel.cachedChainLatencySamples
                                           - tapLatencyFor(sourceChannel, route->tap))
                             + routeExtra)
            : 0;
        const auto read = tapSource(sourceChannel, route->tap, delay);
        const auto* source = read.buffer;
        if (source->getNumSamples() < frames) continue;
        // As in the bus-send loop: only a pre-pan mono tap reads ch0; the
        // post-pan fallback and Output taps read the upmixed ch1.
        const int rightTap = (sourceChannel.layout == pluginrack::ChannelLayout::Mono
                              && !read.postPan)
                                 ? 0
                                 : 1;
        juce::AudioBuffer<float>* sumBuffer = &outputStrip.buffer;
        int sumLeft = 0;
        int sumRight = 1;
        if (route->cachedDestFeedIndex >= 0
            && route->cachedDestFeedIndex * 2 + 1 < outputStrip.destFeedBuffer.getNumChannels()) {
            sumBuffer = &outputStrip.destFeedBuffer;
            sumLeft = route->cachedDestFeedIndex * 2;
            sumRight = sumLeft + 1;
        }
        if (!route->sendRampL.isSilent()) {
            route->sendRampL.addScaled(sumBuffer->getWritePointer(sumLeft),
                                       source->getReadPointer(0), frames);
        }
        if (!route->sendRampR.isSilent()) {
            route->sendRampR.addScaled(sumBuffer->getWritePointer(sumRight),
                                       source->getReadPointer(rightTap), frames);
        }
    }

    // Listen solo: while anything is soloed the monitor output carries the
    // soloed sum instead of its normal mix.
    if (listen && anySolo && monitorOutput != nullptr) {
        monitorOutput->buffer.copyFrom(0, 0, monitorScratch, 0, 0, frames);
        monitorOutput->buffer.copyFrom(1, 0, monitorScratch, 1, 0, frames);
    }

    // Outputs are summed (bus and direct routes) before any output chain, so
    // their pre-insert keys can be published once, independent of chain order.
    for (auto& output : outputs) {
        if (output->preInsertTap.getNumSamples() >= frames) {
            output->preInsertTap.copyFrom(0, 0, output->buffer, 0, 0, frames);
            output->preInsertTap.copyFrom(1, 0, output->buffer, 1, 0, frames);
        }
    }

    processOutputStage(outputs);

    const auto stageDspEnd = std::chrono::steady_clock::now();
    const auto stageMixStart = stageDspEnd;

    // The scene-swap fade ramps every output from the same gain on the same
    // sample: load the counter once before the loop and store the decremented
    // count once after, so one output cannot consume the whole fade.
    const int fadeTotal = sceneSwapFadeTotal_.load(std::memory_order_relaxed);
    const int fadeRemaining = sceneSwapFadeRemaining_.load(std::memory_order_acquire);
    const int fadeFrames = (fadeRemaining > 0 && fadeTotal > 0)
                               ? juce::jmin(frames, fadeRemaining)
                               : 0;

    for (auto& output : outputs) {
        output->faderRamp.setTarget(decibelsToGain(output->gainDb.get()), paramRampFrames);
        output->faderRamp.process(output->buffer.getWritePointer(0), frames);
        output->faderRamp.process(output->buffer.getWritePointer(1), frames);
        // The post-chain joins land after the fader but before layout, flip
        // and fade, mirroring the offline mixer where an Output-landing feed
        // skips the destination fader yet still meets the stages after it.
        // Mono folding and flip commute with the fader gain, so moving them
        // here changes nothing for the direct mix.
        joinPostFaderFeeds(output.get(), frames);
        if (output->layout == pluginrack::ChannelLayout::Mono) {
            for (int i = 0; i < frames; ++i) {
                const float v = output->buffer.getSample(0, i);
                output->buffer.setSample(1, i, v);
            }
        }
        if (output->flipped.get()) {
            for (int i = 0; i < frames; ++i) {
                const float l = output->buffer.getSample(0, i);
                const float r = output->buffer.getSample(1, i);
                output->buffer.setSample(0, i, r);
                output->buffer.setSample(1, i, l);
            }
        }
        for (int i = 0; i < fadeFrames; ++i) {
            const float gain = static_cast<float>(fadeTotal - fadeRemaining + i)
                               / static_cast<float>(fadeTotal);
            output->buffer.setSample(0, i, output->buffer.getSample(0, i) * gain);
            output->buffer.setSample(1, i, output->buffer.getSample(1, i) * gain);
        }
        // A deadline cut ends the signal at validFrames: ramp the last few
        // samples down so the cut is not a hard step.
        if (validFrames > 0 && validFrames < frames) {
            const int ramp = juce::jmin(kCutFadeSamples, validFrames);
            for (int i = 0; i < ramp; ++i) {
                const float gain = static_cast<float>(ramp - 1 - i) / static_cast<float>(ramp);
                const int index = validFrames - ramp + i;
                output->buffer.setSample(0, index, output->buffer.getSample(0, index) * gain);
                output->buffer.setSample(1, index, output->buffer.getSample(1, index) * gain);
            }
        }
        // Mute lands after the joins and the scene fade: a muted output is
        // silent even for feeds landing past its fader.
        output->muteRamp.setTarget(output->muted.get() ? 0.0f : 1.0f, paramRampFrames);
        output->muteRamp.process(output->buffer.getWritePointer(0), frames);
        output->muteRamp.process(output->buffer.getWritePointer(1), frames);
        if (output->postFaderTap.getNumSamples() >= frames) {
            output->postFaderTap.copyFrom(0, 0, output->buffer, 0, 0, frames);
            output->postFaderTap.copyFrom(1, 0, output->buffer, 1, 0, frames);
        }
        if (recorder_.isRecording()) {
            recorder_.pushBlock(pluginrack::RecordSourceKind::Output, output->id,
                                output->buffer.getReadPointer(0),
                                output->buffer.getReadPointer(1), frames);
        }
        const auto meter = measureStereoBlock(output->buffer, frames);
        output->peak = meters.observeOutputRealtime(output->id,
                                                    juce::jmax(meter.peakL, meter.peakR));
        output->peakL = meter.peakL;
        output->peakR = meter.peakR;
        output->rmsL = meter.rmsL;
        output->rmsR = meter.rmsR;
        output->extraMeters.process(output->buffer.getReadPointer(0),
                                    output->buffer.getReadPointer(1), frames,
                                    currentSampleRate);
        output->programLoudness.process(output->buffer.getReadPointer(0),
                                        output->buffer.getReadPointer(1), frames,
                                        currentSampleRate);
        output->spectrumTap.write(output->buffer.getReadPointer(0),
                                  output->buffer.getReadPointer(1), frames);
    }
    if (fadeFrames > 0) {
        sceneSwapFadeRemaining_.store(fadeRemaining - fadeFrames,
                                      std::memory_order_release);
    }

    // Publish the finished post-fader taps for the next block: every
    // post-fader side-chain key reads one block behind, whatever strip order
    // the UI produced. Pre-insert keys are the current block (channels and
    // buses) or the block in which the output sum was captured.
    const auto publishPostFader = [frames](auto& strip) {
        if (strip->sideChainPostTap.getNumSamples() < frames
            || strip->postFaderTap.getNumSamples() < frames) {
            return;
        }
        strip->sideChainPostTap.copyFrom(0, 0, strip->postFaderTap, 0, 0, frames);
        strip->sideChainPostTap.copyFrom(1, 0, strip->postFaderTap, 1, 0, frames);
    };
    for (auto& channel : channels) publishPostFader(channel);
    for (auto& bus : buses) publishPostFader(bus);
    for (auto& output : outputs) publishPostFader(output);

    // Round-trip latency measurement: inject a one-sample impulse on the
    // clock output after all processing, then detect it on input.
    if (latencyMeasureActive_.load(std::memory_order_relaxed) &&
        !latencyMeasureEmitted_.load(std::memory_order_relaxed)) {
        bool emitted = false;
        for (auto& output : outputs) {
            if (output->id == clockOutputId && output->output != nullptr) {
                output->buffer.setSample(0, 0, 1.0f);
                output->buffer.setSample(1, 0, 1.0f);
                emitted = true;
            }
        }
        if (emitted) {
            latencyMeasureStartMs_.store(juce::Time::getMillisecondCounter(), std::memory_order_relaxed);
            latencyMeasureEmitted_.store(true, std::memory_order_relaxed);
            // Snapshot the capture clock in the same callback that places the
            // impulse: the hit index then measures the real round trip in
            // captured samples instead of a whole-render-block estimate. Only
            // the selected input listens, so an unrelated device cannot answer.
            for (auto& entry : inputCaptures_) {
                if (entry.second.capture == nullptr) continue;
                if (latencyListenDevice_.isNotEmpty() && entry.first != latencyListenDevice_)
                    continue;
                entry.second.capture->beginLatencyMeasurement();
            }
        }
        // No clock output renders nothing, so nothing is emitted; the
        // message-thread watchdog reports that case as a failure.
    }

    for (auto& output : outputs) {
        if (output->output) {
            output->output->push(output->buffer, frames);
        }
    }
    const auto stageMixEnd = std::chrono::steady_clock::now();

    if (latencyMeasureActive_.load(std::memory_order_relaxed)) {
        InputCapture* hit = nullptr;
        for (auto& entry : inputCaptures_) {
            if (entry.second.capture != nullptr &&
                entry.second.capture->isLatencyImpulseDetected()) {
                hit = entry.second.capture.get();
                break;
            }
        }
        const bool timedOut = latencyMeasureEmitted_.load(std::memory_order_relaxed)
            && juce::Time::getMillisecondCounter()
                    - latencyMeasureStartMs_.load(std::memory_order_relaxed)
                > kLatencyMeasureTimeoutMs;
        if (hit != nullptr) {
            const auto samples = hit->getLatencyRoundTripSamples();
            const double rate = hit->getSampleRate() > 0.0 ? hit->getSampleRate()
                                                           : currentSampleRate;
            // A loud input can trip the amplitude test without carrying the
            // impulse. Reject an answer that lands before the impulse left or
            // beyond any plausible cable, so the readout never shows a figure
            // the chain cannot have.
            const auto maxSamples = static_cast<std::uint64_t>(
                juce::jmax(1.0, rate * kLatencyMeasureMaxSeconds));
            const bool plausible = samples > 0 && samples <= maxSamples;
            if (plausible) {
                latencyMeasuredSamples_.store(
                    static_cast<int>(juce::jmin<std::uint64_t>(
                        samples, static_cast<std::uint64_t>(std::numeric_limits<int>::max()))),
                    std::memory_order_relaxed);
                latencyMeasuredRate_.store(rate, std::memory_order_relaxed);
            }
            latencyMeasuredValid_.store(plausible, std::memory_order_relaxed);
            latencyMeasureFailed_.store(!plausible, std::memory_order_relaxed);
            latencyMeasureActive_.store(false, std::memory_order_relaxed);
            for (auto& entry : inputCaptures_) {
                if (entry.second.capture != nullptr)
                    entry.second.capture->endLatencyMeasurement();
            }
        } else if (timedOut) {
            latencyMeasureFailed_.store(true, std::memory_order_relaxed);
            latencyMeasureActive_.store(false, std::memory_order_relaxed);
            for (auto& entry : inputCaptures_) {
                if (entry.second.capture != nullptr)
                    entry.second.capture->endLatencyMeasurement();
            }
        }
    }

    std::int32_t clockFillFrames = 0;
    for (const auto& output : outputs) {
        if (output->id == clockOutputId && output->output != nullptr) {
            clockFillFrames = static_cast<std::int32_t>(output->output->getFillFrames());
        }
    }
    std::uint16_t renderFlags = 0;
    if (partial) {
        renderFlags |= pluginrack::AudioTelemetry::flagPartialRender;
    }
    if (scrubbedThisBlock > 0) {
        renderFlags |= pluginrack::AudioTelemetry::flagNonFiniteScrub;
    }
    // Permanent diagnostics: publish every block's stage split. The cost is
    // relaxed atomic stores plus the clock read elapsedNanos() already makes,
    // so the view tracks the rig live instead of holding one slow render. The
    // peak total is stored last as the publisher's commit mark. The read side
    // checks it before and after the five loads, so it never mixes two
    // samples.
    const std::uint64_t stageTotalNs = elapsedNanos();
    const auto stageNanos = [](auto from, auto to) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
    };
    const std::uint64_t stageInputNs = stageNanos(renderStart, stageDspStart);
    const std::uint64_t stageChildNs = PluginHost::childWaitNanosThisBlock();
    const std::uint64_t stageDspRawNs = stageNanos(stageDspStart, stageDspEnd);
    const std::uint64_t stageDspNs =
        stageDspRawNs > stageChildNs ? stageDspRawNs - stageChildNs : 0;
    const std::uint64_t stageMixNs = stageNanos(stageMixStart, stageMixEnd);
    const std::uint64_t stageMeasuredNs =
        stageInputNs + stageChildNs + stageDspNs + stageMixNs;
    const std::uint64_t stageOtherNs =
        stageTotalNs > stageMeasuredNs ? stageTotalNs - stageMeasuredNs : 0;
    stageInputNs_.store(stageInputNs, std::memory_order_relaxed);
    stageChildNs_.store(stageChildNs, std::memory_order_relaxed);
    stageDspNs_.store(stageDspNs, std::memory_order_relaxed);
    stageMixNs_.store(stageMixNs, std::memory_order_relaxed);
    stageOtherNs_.store(stageOtherNs, std::memory_order_relaxed);
    stageSampleMs_.store(
        static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count()),
        std::memory_order_relaxed);
    stagePeakTotalNs_.store(stageTotalNs, std::memory_order_relaxed);
    recordRenderTelemetry(frames, elapsedNanos(), renderFlags, clockFillFrames);
}

void AudioEngine::pullDuplexInput(Channel& channel, int frames) const {
    if (duplexInputBuffers_ == nullptr || duplexInputBufferCount_ <= 0 || frames <= 0) return;
    const int numDest = juce::jmin(2, static_cast<int>(channel.inputChannels.size()));
    for (int i = 0; i < numDest; ++i) {
        const int source = channel.inputChannels[static_cast<std::size_t>(i)];
        if (source < 0 || source >= duplexInputBufferCount_) continue;
        const float* in = duplexInputBuffers_[source];
        if (in == nullptr) continue;
        std::memcpy(channel.buffer.getWritePointer(i), in,
                    sizeof(float) * static_cast<std::size_t>(frames));
    }
}

void AudioEngine::recordRenderTelemetry(int frames, std::uint32_t renderNanos,
                                        std::uint16_t flags,
                                        std::int32_t outputFill) const {
    pluginrack::AudioTelemetry::Sample sample;
    sample.blockFrames = static_cast<std::uint32_t>(juce::jmax(0, frames));
    sample.renderNanos = renderNanos;
    sample.outputFillFrames = outputFill;
    sample.flags = flags;
    renderTelemetry_.push(sample);
}

pluginrack::AudioTelemetry::Summary AudioEngine::getRenderTelemetry() const {
    const int blockFrames = maxBlockFrames_ > 0 ? maxBlockFrames_ : currentBufferSize;
    return renderTelemetry_.summarise(static_cast<std::uint32_t>(juce::jmax(0, blockFrames)),
                                      currentSampleRate > 0.0 ? currentSampleRate : 48000.0);
}

void AudioEngine::releaseResources() {
    std::vector<PluginHost*> hosts;
    {
        const juce::ScopedLock lock(stateLock);
        for (auto& channel : channels) {
            for (auto& insert : channel->inserts) {
                hosts.push_back(&insert->pluginHost);
            }
        }
        for (auto& output : outputs) {
            for (auto& insert : output->inserts) {
                hosts.push_back(&insert->pluginHost);
            }
        }
    }
    for (auto* host : hosts) {
        host->releaseResources();
    }
}

juce::String AudioEngine::removeChannel(std::uint32_t channelId) {
    // The startup opener holds Channel* across a device probe; refuse the
    // structural change until it is done instead of invalidating it.
    if (isOpeningDevices()) return "Audio devices are still starting up. Try again in a moment.";
    // Only the message thread adds and removes strips, so looking needs no lock.
    if (findChannel(channelId) == nullptr) return "The channel no longer exists.";
    // validate() rejects a scene with no channels, so the exit autosave would
    // silently keep the previous session. Mirror removeOutput's floor.
    if (channels.size() <= 1) return "At least one channel is required.";
    if (onStripRemoving) onStripRemoving(channelId, true);
    std::unique_ptr<Channel> removed;
    std::vector<std::shared_ptr<InputCapture>> retiredCaptures;
    {
        const juce::ScopedLock lock(stateLock);
        const auto it = std::find_if(channels.begin(), channels.end(),
                                     [channelId](const auto& channel) {
                                         return channel->id == channelId;
                                     });
        if (it == channels.end()) return "The channel no longer exists.";
        (*it)->input.reset();
        removed = std::move(*it);
        channels.erase(it);
        routes.erase(std::remove_if(routes.begin(), routes.end(),
                                   [channelId](const auto& route) { return route->channelId == channelId; }),
                      routes.end());
        busSends.erase(std::remove_if(busSends.begin(), busSends.end(),
                                      [channelId](const auto& send) { return send->channelId == channelId; }),
                       busSends.end());
        clearSideChainRefsLocked(pluginrack::SideChainSource::Channel, channelId);
        pruneUnusedCaptures(retiredCaptures);
        refreshLatencyAlignmentLocked();
    }
    // Released the lock first: render() can no longer reach the strip, and
    // stopping its plugins joins sandbox processes and closes editors on this
    // message thread.
    pruneWatchedDevices();
    audioengine_detail::retireStripInserts(*removed);
    bumpStructureRevision();
    return {};
}

void AudioEngine::moveChannel(std::uint32_t channelId, int targetIndex) {
    // The startup opener holds Channel* across a device probe; reordering the
    // vector would invalidate it mid-probe. Same guard as addChannel.
    if (isOpeningDevices()) return;
    const juce::ScopedLock lock(stateLock);
    const auto it = std::find_if(channels.begin(), channels.end(),
                                 [channelId](const auto& channel) {
                                     return channel->id == channelId;
                                 });
    if (it == channels.end()) return;
    const int currentIndex = static_cast<int>(std::distance(channels.begin(), it));
    const int index = juce::jlimit(0, static_cast<int>(channels.size()) - 1, targetIndex);
    if (index == currentIndex) return;
    auto moved = std::move(*it);
    channels.erase(it);
    channels.insert(channels.begin() + index, std::move(moved));
    // Cached route indexes are positional, so a reorder must re-resolve them.
    refreshLatencyAlignmentLocked();
    bumpStructureRevision();
}

void AudioEngine::moveOutput(std::uint32_t outputId, int targetIndex) {
    // moveOutput swaps unique_ptrs inside `outputs` while background opener
    // threads may hold Output* across a device probe. Same guard as addOutput.
    if (isOpeningDevices()) return;
    const juce::ScopedLock lock(stateLock);
    const auto it = std::find_if(outputs.begin(), outputs.end(),
                                 [outputId](const auto& output) {
                                     return output->id == outputId;
                                 });
    if (it == outputs.end()) return;
    const int currentIndex = static_cast<int>(std::distance(outputs.begin(), it));
    const int index = juce::jlimit(0, static_cast<int>(outputs.size()) - 1, targetIndex);
    if (index == currentIndex) return;
    auto moved = std::move(*it);
    outputs.erase(it);
    outputs.insert(outputs.begin() + index, std::move(moved));
    refreshLatencyAlignmentLocked();
    bumpStructureRevision();
}

// A tap shorter than the block is skipped without a word, so a new strip needs
// all of them, not only those it uses itself.
template <class Strip>
static void sizeStripBuffers(Strip& strip, int frames) {
    for (auto* buffer : {&strip.buffer, &strip.preInsertTap, &strip.postFaderTap, &strip.sideChainPostTap}) {
        buffer->setSize(2, frames);
        buffer->clear();
    }
}

std::uint32_t AudioEngine::addChannel() {
    if (isOpeningDevices()) return 0;
    double sampleRate = 48000.0;
    int blockSize = 512;
    {
        const juce::ScopedLock lock(stateLock);
        // The validator caps channels; a strip created past the cap made the whole
        // scene unsaveable, so refuse here where the user can see it is not added.
        if (channels.size() >= pluginrack::kMaxChannels) return 0;
        sampleRate = currentSampleRate;
        blockSize = currentBufferSize;
    }

    auto channel = std::make_unique<Channel>();
    channel->sourceKind = pluginrack::SourceKind::Hardware;
    channel->layout = pluginrack::ChannelLayout::Stereo;
    channel->inputChannels = {0, 1};
    channel->chain = defaultChain();
    sizeStripBuffers(*channel, blockSize);
    channel->outputTapRing.prepare(pluginrack::kMaxTapDelaySamples + blockSize + 2);
    // Preallocate the EQ so internal bands match the member mirror: a strip
    // created mid-session is usable the moment the UI un-bypasses it.
    audioengine_detail::prepareStripProcessors(*channel, sampleRate);
    channel->eq.setBands(channel->eqBands);
    channel->eq.setDelayMs(channel->eqDelayMs);

    std::uint32_t createdId = 0;
    {
        const juce::ScopedLock lock(stateLock);
        if (channels.size() < pluginrack::kMaxChannels) {
            if (currentBufferSize != blockSize) {
                sizeStripBuffers(*channel, currentBufferSize);
                channel->outputTapRing.prepare(pluginrack::kMaxTapDelaySamples + currentBufferSize + 2);
            }
            if (currentSampleRate != sampleRate) {
                audioengine_detail::prepareStripProcessors(*channel, currentSampleRate);
            }
            channel->id = nextChannelId++;
            channel->name = "Channel " + juce::String(channel->id);
            // Identity colour: a random hue from the curated palette so every strip
            // is distinguishable from birth; editable later from the rename dialog.
            {
                juce::Random rng(juce::Time::currentTimeMillis()
                                 ^ static_cast<juce::int64>(channel->id * 2654435761u));
                channel->colourHue = theme::randomStripHue(rng);
            }
            meters.observeChannel(channel->id, 0.0f);
            for (const auto& output : outputs) {
                auto route = std::make_unique<Route>();
                route->channelId = channel->id;
                route->outputId = output->id;
                const float g = output == outputs.front() ? 0.0f : kSendOffDb;
                route->sendGainDbL = g;
                route->sendGainDbR = g;
                routes.push_back(std::move(route));
            }
            createdId = channel->id;
            channels.push_back(std::move(channel));
            // The new strip gets its plan before render can see it: an empty chain
            // still has the default Dynamics effect and the unchained EQ to run.
            rebuildRenderPlan(*channels.back(), currentSampleRate);
            refreshAllSideChainCachesLocked();
            bumpStructureRevision();
        }
    }
    return createdId;
}

std::uint32_t AudioEngine::addOutput() {
    if (isOpeningDevices()) return 0;
    double sampleRate = 48000.0;
    int blockSize = 512;
    {
        const juce::ScopedLock lock(stateLock);
        if (outputs.size() >= pluginrack::kMaxOutputs) return 0;
        sampleRate = currentSampleRate;
        blockSize = currentBufferSize;
    }

    auto output = std::make_unique<Output>();
    sizeStripBuffers(*output, blockSize);
    output->chain = defaultChain();
    audioengine_detail::prepareStripProcessors(*output, sampleRate);
    output->eq.setBands(output->eqBands);
    output->eq.setDelayMs(output->eqDelayMs);

    std::uint32_t createdId = 0;
    {
        const juce::ScopedLock lock(stateLock);
        if (outputs.size() < pluginrack::kMaxOutputs) {
            if (currentBufferSize != blockSize) sizeStripBuffers(*output, currentBufferSize);
            if (currentSampleRate != sampleRate) {
                audioengine_detail::prepareStripProcessors(*output, currentSampleRate);
            }
            output->id = nextOutputId++;
            if (output->id <= 5) output->name = "A" + juce::String(output->id);
            else if (output->id <= 8) output->name = "B" + juce::String(output->id - 5);
            else output->name = "Output " + juce::String(output->id);
            {
                juce::Random rng(juce::Time::currentTimeMillis()
                                 ^ static_cast<juce::int64>(output->id * 40503u));
                output->colourHue = theme::randomStripHue(rng);
            }
            meters.observeOutput(output->id, 0.0f);
            for (const auto& channel : channels) {
                auto route = std::make_unique<Route>();
                route->channelId = channel->id;
                route->outputId = output->id;
                route->sendGainDbL = kSendOffDb;
                route->sendGainDbR = kSendOffDb;
                routes.push_back(std::move(route));
            }
            createdId = output->id;
            outputs.push_back(std::move(output));
            rebuildRenderPlan(*outputs.back(), currentSampleRate);
            refreshAllSideChainCachesLocked();
            bumpStructureRevision();
        }
    }
    return createdId;
}

juce::String AudioEngine::removeOutput(std::uint32_t outputId) {
    if (isOpeningDevices()) {
        return "Audio devices are still starting up. Try again in a moment.";
    }
    AudioEngine::Output* out = nullptr;
    for (auto& o : outputs) {
        if (o->id == outputId) { out = o.get(); break; }
    }
    if (out == nullptr) {
        return "The output no longer exists.";
    }
    if (outputs.size() <= 1) {
        return "At least one output is required.";
    }
    if (onStripRemoving) onStripRemoving(outputId, false);

    const bool wasClock = (clockOutputId == outputId);
    OutputPlayback* retiredPlayback = nullptr;
    std::unique_ptr<Output> removed;
    {
        const juce::ScopedLock sl(stateLock);
        if (wasClock && out->output != nullptr) {
            out->output->setRenderActive(false);
        }
        if (out->output != nullptr) {
            retiredPlayback = retireOutputLocked(std::move(out->output));
        }
        routes.erase(std::remove_if(routes.begin(), routes.end(),
                                   [outputId](const auto& route) { return route->outputId == outputId; }),
                     routes.end());
        busRoutes.erase(std::remove_if(busRoutes.begin(), busRoutes.end(),
                                       [outputId](const auto& route) { return route->outputId == outputId; }),
                        busRoutes.end());
        for (auto it = outputs.begin(); it != outputs.end(); ++it) {
            if ((*it)->id == outputId) {
                removed = std::move(*it);
                outputs.erase(it);
                break;
            }
        }
        clearSideChainRefsLocked(pluginrack::SideChainSource::Output, outputId);
        refreshLatencyAlignmentLocked();
        publishRenderOutputsLocked();
    }
    if (wasClock) giveUpClock();
    pruneWatchedDevices();
    if (removed != nullptr) {
        // Same rule as removeChannel: the strip is unlinked from the render
        // set, so its plugins can be stopped without the lock.
        audioengine_detail::retireStripInserts(*removed);
    }
    if (retiredPlayback != nullptr) {
        retiredPlayback->close();
    }
    bumpStructureRevision();
    return {};
}

bool AudioEngine::startChildInsert(const juce::File& file, int pluginUniqueId, double rate,
                                    int blockSize, int readyTimeoutMs, int prepareTimeoutMs,
                                    const juce::String& stateBase64,
                                    std::unique_ptr<PluginProcessHost>& out, int& latencySamples,
                                    juce::String& error) {
    if (!safeMode::allowsPluginLoad()) {
        error = safeMode::kPluginBlockedMessage;
        return false;
    }
    // Worker thread only, and static: no `this` (the engine may be gone before
    // this returns; the caller checks the alive token). start() spawns the
    // child and waitReady() blocks for the seconds a large VST3 takes to
    // initialise. Restores push their saved scene blob before the format
    // handshake so the plugin never renders with defaults; the message
    // thread only publishes via adoptPreparedChildHost.
    latencySamples = 0;
    auto host = std::make_unique<PluginProcessHost>();
    bool started = false;
    {
        // Loads run in parallel, but children are spawned one at a time: a
        // spawn inherits every inheritable handle open at that moment, and a
        // sibling holding this child's output pipe would keep it from closing.
        static std::mutex spawnLock;
        const std::lock_guard<std::mutex> lock(spawnLock);
        started = host->start(file, pluginUniqueId, rate, blockSize, error);
    }
    if (!started) {
        host->killAndReap();
        return false;
    }
    if (!host->waitReady(readyTimeoutMs, error)) {
        juce::Logger::writeToLog("plugin: child host not ready for " + file.getFileName() + " ("
                                 + error + ")");
        host->killAndReap();
        return false;
    }
    if (stateBase64.isNotEmpty() && !host->setState(stateBase64, prepareTimeoutMs, error)) {
        juce::Logger::writeToLog("plugin: child host refused the saved state for "
                                 + file.getFileName() + " (" + error + ")");
        host->killAndReap();
        return false;
    }
    if (!host->prepare(rate, blockSize, prepareTimeoutMs, error)) {
        juce::Logger::writeToLog("plugin: child host refused the format for " + file.getFileName()
                                 + " (" + error + ")");
        host->killAndReap();
        return false;
    }
    latencySamples = juce::jmax(0, host->latencySamples(100));
    out = std::move(host);
    return true;
}

void AudioEngine::addPluginAsync(std::uint32_t channelId, const juce::File& file,
                                 int pluginUniqueId, std::function<void(juce::String)> done) {
    if (!safeMode::allowsPluginLoad()) {
        done(safeMode::kPluginBlockedMessage);
        return;
    }
    // Snapshot the play format under the lock: the worker prepares the child
    // for exactly this pair, and the install below refuses to publish when
    // the live pair has moved on meanwhile.
    double rate = 0.0;
    int block = 0;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr) {
            done("The channel no longer exists.");
            return;
        }
        if (channel->inserts.size() >= kMaxInserts) {
            done("This strip already holds " + juce::String(kMaxInserts)
                 + " VST inserts.");
            return;
        }
        rate = currentSampleRate;
        block = currentBufferSize;
    }

    // Scanning runs in a child process (PluginHost::scanFile) and the DSP
    // child starts on a worker, so neither blocks the message thread through
    // the seconds a large VST3 takes to load. Only --in-process-dsp still
    // creates the instance, and that stays on the message thread: JUCE
    // creates plugins there, and loading the DLL on one thread and using it
    // on another faults inside some VST3s. The strip is left untouched until
    // the message publishes the result.
    const bool childDsp = getChildProcessDsp();
    auto alive = prepareAliveToken_;
    juce::Logger::writeToLog("plugin: loading " + file.getFileName());
    // No `this`: the engine may be destroyed while the worker runs, so the
    // worker only checks the alive token and calls the static startChildInsert.
    // `self` is captured by value and only forwarded to the message callback,
    // which checks the token before touching it; the worker never dereferences
    // it. Shutdown never joins this thread.
    AudioEngine* self = this;
    juce::Thread::launch([alive, channelId, file, pluginUniqueId, rate, block, childDsp, self,
                          done = std::move(done)]() mutable {
        if (!alive->load(std::memory_order_acquire)) return;
        juce::String scanError;
        const auto descriptions = PluginHost::scanFile(file, scanError);
        if (!alive->load(std::memory_order_acquire)) return;
        const juce::PluginDescription chosen =
            descriptions.isEmpty() ? juce::PluginDescription{}
                                   : audioengine_detail::chooseDescription(descriptions, pluginUniqueId);
        // A new insert carries no saved state, so the worker spawns the
        // child, waits for HOSTREADY, and runs the blocking format handshake
        // (prepare + latency query) via startChildInsert. Adoption on the
        // message thread below only publishes via adoptPreparedChildHost.
        std::unique_ptr<PluginProcessHost> child;
        int childLatency = 0;
        juce::String childError;
        if (childDsp && !descriptions.isEmpty()
            && !AudioEngine::startChildInsert(file, chosen.uniqueId, rate, block,
                                              kChildInsertReadyTimeoutMs,
                                              kChildInsertAdoptTimeoutMs, {}, child, childLatency,
                                              childError)) {
            child.reset();
        }
        if (!alive->load(std::memory_order_acquire)) {
            // The engine is gone: destroy the child here and skip the message
            // callback entirely, so nothing touches a dead engine.
            if (child != nullptr) child->killAndReap();
            return;
        }
        juce::MessageManager::callAsync(
            [self, alive, channelId, file, descriptions, scanError, chosen, childDsp,
             child = std::move(child), childLatency, childError, rate, block,
             done = std::move(done)]() mutable {
                if (!alive->load(std::memory_order_acquire)) {
                    if (child != nullptr) child->killAndReap();
                    return;
                }

                if (descriptions.isEmpty()) {
                    const juce::String error =
                        scanError.isNotEmpty()
                            ? scanError
                            : juce::String("No VST3 plugin was found in the selected file.");
                    juce::Logger::writeToLog("plugin: failed - " + error);
                    done(error);
                    return;
                }
                const int resolvedUniqueId = chosen.uniqueId;

                auto insert = std::make_unique<InsertSlot>();
                // Size the side-chain scratch here too: prepareToPlayImpl only
                // sizes inserts that exist when the engine is prepared, and a
                // freshly added insert renders before the next prepare. An
                // unsized buffer means null read pointers in the render loop.
                // The worker snapshot, not the live pair: the child was
                // prepared for exactly this block.
                insert->sideChainBuffer.setSize(2, juce::jmax(1, block), false, true,
                                                true);
                insert->pluginHost.prepareToPlay(rate, block);
                // The UI host needs the file and class even when no instance
                // was ever built in this process (child-only slot).
                insert->pluginHost.setPluginIdentity(file, resolvedUniqueId);

                juce::String error;
                bool installed = false;
                bool formatChanged = false;
                if (!childDsp) {
                    auto loaded = PluginHost::instantiate(chosen, file, rate, block);
                    if (loaded.error.isNotEmpty()) {
                        juce::Logger::writeToLog("plugin: failed - " + loaded.error);
                        done(loaded.error);
                        return;
                    }
                    insert->pluginHost.adopt(loaded);
                    insert->pluginPath = loaded.path;
                    insert->pluginName = loaded.name;
                    insert->pluginUniqueId = resolvedUniqueId;
                    insert->latencySamples.store(insert->pluginHost.getLatencySamples());
                } else {
                    insert->pluginPath = file.getFullPathName();
                    insert->pluginName = chosen.name;
                    insert->pluginUniqueId = resolvedUniqueId;
                    if (child != nullptr) {
                        juce::String adoptError;
                        if (insert->pluginHost.adoptPreparedChildHost(std::move(child), rate,
                                                                      block, childLatency,
                                                                      adoptError)) {
                            insert->latencySamples.store(insert->pluginHost.getLatencySamples());
                        } else {
                            error = adoptError;
                        }
                    } else {
                        error = childError;
                    }
                    // No in-process fallback: the slot renders dry until the
                    // child is rebuilt. The slot is still installed below so
                    // the strip keeps its shape and Reload can pick it up.
                    juce::Logger::writeToLog(
                        error.isEmpty() ? "plugin: child host ready for " + insert->pluginName
                                        : "plugin: child host unavailable for " + insert->pluginName
                                              + " (" + error + ")");
                }

                {
                    const juce::ScopedLock lock(self->stateLock);
                    if (self->currentSampleRate != rate || self->currentBufferSize != block) {
                        // The clock moved while the child was loading: the
                        // child was prepared for a stale format, so it must
                        // not be installed. The (possibly adopted) child is
                        // reaped below and the insert is dropped.
                        formatChanged = true;
                        error =
                            "The audio format changed while the plugin was loading. Please try again.";
                    } else if (auto* channel = self->findChannel(channelId)) {
                        if (channel->inserts.size() >= kMaxInserts) {
                            error = "This strip already holds " + juce::String(kMaxInserts)
                                    + " VST inserts.";
                        } else {
                            insert->id = self->nextInsertId++;
                            const auto insertId = insert->id;
                            insert->crashLabel = audioengine_detail::makeCrashLabel(channel->name, insertId,
                                                                insert->pluginName,
                                                                insert->pluginPath);
                            channel->inserts.push_back(std::move(insert));
                            channel->chain.push_back({pluginrack::ChainItemType::Insert, insertId});
                            self->rebuildRenderPlan(*channel, rate);
                            self->refreshAllSideChainCachesLocked();
                            // The insert (and its chain row) is now part of the
                            // saved scene.
                            self->bumpStructureRevision();
                            installed = true;
                        }
                    } else {
                        error = "The channel no longer exists.";
                    }
                }
                if (formatChanged) {
                    // The insert was never published, so the audio thread
                    // cannot reach it: reaping here is safe under no lock.
                    if (insert != nullptr) insert->pluginHost.stopChildHost();
                    juce::Logger::writeToLog("plugin: install failed - " + error);
                    done(error);
                    return;
                }
                if (installed && error.isEmpty()) {
                    juce::Logger::writeToLog("plugin: loaded " + chosen.name);
                    done(error);
                } else if (installed) {
                    // Installed but dry: the slot is in place, only its audio
                    // engine failed to start. Say so, so the warning is not
                    // read as "the add failed".
                    juce::Logger::writeToLog("plugin: installed dry - " + error);
                    done("Added " + chosen.name
                         + " but its audio engine could not start (" + error
                         + "). The sound passes through unchanged. Remove the plugin and add it again to retry.");
                } else {
                    juce::Logger::writeToLog("plugin: install failed - " + error);
                    done(error);
                }
            });
    });
}

// Defined below; removePlugin retargets and prunes like the other removal paths.
bool tapNamesRemovedRow(const pluginrack::Tap& tap,
                        const pluginrack::ChainItem& removed,
                        const std::vector<pluginrack::ChainItem>& chain);
void pruneDeadTapPoints(std::vector<AudioEngine::TapPoint>& points,
                        const std::vector<pluginrack::ChainItem>& chain);

void AudioEngine::removePlugin(std::uint32_t channelId, std::uint32_t insertId) {
    std::unique_ptr<InsertSlot> removed;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr) {
            return;
        }
        auto& inserts = channel->inserts;
        for (auto it = inserts.begin(); it != inserts.end(); ++it) {
            if ((*it)->id == insertId) {
                removed = std::move(*it);
                inserts.erase(it);
                channel->chain.erase(std::remove_if(channel->chain.begin(), channel->chain.end(),
                                                    [insertId](const auto& item) {
                                                        return item.type == pluginrack::ChainItemType::Insert &&
                                                               item.id == insertId;
                                                    }),
                                     channel->chain.end());
                break;
            }
        }
        if (removed != nullptr) {
            // The plan held a raw pointer to this slot; it must not outlive the
            // erase, and the chain latency drops by the insert's report.
            // Erasing the row strands taps like a row delete, so the channel
            // path applies the same retarget, prune and refresh as the output
            // path in removeOutputPlugin.
            rebuildRenderPlan(*channel, currentSampleRate);
            const pluginrack::ChainItem erased{pluginrack::ChainItemType::Insert, insertId};
            for (auto& route : routes) {
                if (route->channelId == channelId
                    && tapNamesRemovedRow(route->tap, erased, channel->chain))
                    route->tap.kind = pluginrack::Tap::Kind::Output;
            }
            for (auto& send : busSends) {
                if (send->channelId == channelId
                    && tapNamesRemovedRow(send->tap, erased, channel->chain))
                    send->tap.kind = pluginrack::Tap::Kind::Output;
            }
            pruneDeadTapPoints(channel->tapPoints, channel->chain);
            refreshLatencyAlignmentLocked();
        }
    }
    if (removed == nullptr) {
        return;
    }
    // stateLock is released and render() can no longer reach this insert.
    // Stopping it here reaps the VST3 instance and its child process instead of
    // keeping both alive until shutdown. The UI host stops outside the lock
    // too: its close/kill can block, and the lock must never wait on it.
    audioengine_detail::retireInsert(*removed);
    bumpStructureRevision();
}

// A row deletion must not strand taps: an Item tap that no longer resolves
// to a chain row fails validation on save. Requires stateLock.
bool tapNamesRemovedRow(const pluginrack::Tap& tap,
                        const pluginrack::ChainItem& removed,
                        const std::vector<pluginrack::ChainItem>& chain) {
    using Kind = pluginrack::Tap::Kind;
    if (tap.kind != Kind::Item || tap.itemId != removed.id) return false;
    if (tap.hasItemType) return tap.itemType == removed.type;
    // An untyped tap resolves to the first row with the id, so it strands
    // only when no row with the id is left.
    return std::none_of(chain.begin(), chain.end(),
                        [&](const pluginrack::ChainItem& entry) {
                            return entry.id == removed.id;
                        });
}

// Bulk-chain version: a tap strands when the new chain resolves it nowhere,
// by the same rule the validator checks saves with.
bool tapStrandedInChain(const pluginrack::Tap& tap,
                        const std::vector<pluginrack::ChainItem>& chain) {
    return tap.kind == pluginrack::Tap::Kind::Item
        && pluginrack::firstChainItemIndex(chain, tap) < 0;
}

void pruneDeadTapPoints(std::vector<AudioEngine::TapPoint>& points,
                        const std::vector<pluginrack::ChainItem>& chain) {
    // The validator uses the same rule as firstChainItemIndex, so a point it
    // cannot reach only holds a stale ring and a stale billed figure.
    points.erase(std::remove_if(points.begin(), points.end(),
                                [&](const AudioEngine::TapPoint& point) {
                                    return point.tap.kind
                                               == pluginrack::Tap::Kind::Item
                                           && pluginrack::firstChainItemIndex(
                                                  chain, point.tap)
                                                  < 0;
                                }),
                 points.end());
}

void AudioEngine::retargetOutputRowTapsLocked(
    std::uint32_t outputId,
    const std::function<bool(const pluginrack::Tap&)>& stranded) {
    for (auto& route : routes) {
        if (route->outputId == outputId && stranded(route->destTap))
            route->destTap.kind = pluginrack::Tap::Kind::Input;
    }
    for (auto& route : busRoutes) {
        if (route->outputId == outputId && stranded(route->destTap))
            route->destTap.kind = pluginrack::Tap::Kind::Input;
        // The edited strip can also be the source bus: a source tap naming
        // the dead row would mint an Item ring no step pushes.
        if (route->busId == outputId && stranded(route->tap))
            route->tap.kind = pluginrack::Tap::Kind::Output;
    }
    for (auto& send : busSends) {
        if (send->busId == outputId && stranded(send->destTap))
            send->destTap.kind = pluginrack::Tap::Kind::Input;
    }
    for (auto& send : busBusSends) {
        if (send->toBusId == outputId && stranded(send->destTap))
            send->destTap.kind = pluginrack::Tap::Kind::Input;
        if (send->fromBusId == outputId && stranded(send->tap))
            send->tap.kind = pluginrack::Tap::Kind::Output;
    }
}

void AudioEngine::removeChannelChainItem(std::uint32_t channelId, pluginrack::ChainItem item) {
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return;
    channel->chain.erase(std::remove(channel->chain.begin(), channel->chain.end(), item),
                         channel->chain.end());
    // A tap that named the removed row would fail validation on save. Source
    // taps fall back to the post-fader signal at render, so retargeting them
    // to Output keeps both the sound and the save.
    for (auto& route : routes) {
        if (route->channelId == channelId
            && tapNamesRemovedRow(route->tap, item, channel->chain))
            route->tap.kind = pluginrack::Tap::Kind::Output;
    }
    for (auto& send : busSends) {
        if (send->channelId == channelId
            && tapNamesRemovedRow(send->tap, item, channel->chain))
            send->tap.kind = pluginrack::Tap::Kind::Output;
    }
    pruneDeadTapPoints(channel->tapPoints, channel->chain);
    // The row is gone, so the effect must not run: built-ins are engaged by
    // their chain row alone. Bypass it as well, so re-adding the row starts
    // from the same silent state the old fallback pass relied on.
    if (item.type == pluginrack::ChainItemType::Eq) {
        channel->eqBypassed = true;
    } else if (item.type == pluginrack::ChainItemType::Dynamics) {
        for (auto& effect : channel->effects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->effects.size()
                                && i < channel->effectProcessors.size();
             ++i)
            if (channel->effects[i].id == item.id)
                channel->effectProcessors[i].setEffect(channel->effects[i]);
    } else if (item.type == pluginrack::ChainItemType::Multiband) {
        for (auto& effect : channel->multibandEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->multibandEffects.size()
                                && i < channel->multibandProcessors.size();
             ++i)
            if (channel->multibandEffects[i].id == item.id)
                channel->multibandProcessors[i].setEffect(
                    channel->multibandEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::DeEsser) {
        for (auto& effect : channel->deEsserEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->deEsserEffects.size()
                                && i < channel->deEsserProcessors.size();
             ++i)
            if (channel->deEsserEffects[i].id == item.id)
                channel->deEsserProcessors[i].setEffect(
                    channel->deEsserEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Limiter) {
        for (auto& effect : channel->limiterEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->limiterEffects.size()
                                && i < channel->limiterProcessors.size();
             ++i)
            if (channel->limiterEffects[i].id == item.id)
                channel->limiterProcessors[i].setEffect(
                    channel->limiterEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) {
        for (auto& effect : channel->feedbackSuppressorEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->feedbackSuppressorEffects.size()
                                && i < channel->feedbackSuppressorProcessors.size();
             ++i)
            if (channel->feedbackSuppressorEffects[i].id == item.id)
                channel->feedbackSuppressorProcessors[i].setEffect(
                    channel->feedbackSuppressorEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
        for (auto& effect : channel->spectralDenoiserEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->spectralDenoiserEffects.size()
                                && i < channel->spectralDenoiserProcessors.size();
             ++i)
            if (channel->spectralDenoiserEffects[i].id == item.id)
                channel->spectralDenoiserProcessors[i].setEffect(
                    channel->spectralDenoiserEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Generator) {
        for (auto& effect : channel->generatorEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->generatorEffects.size()
                                && i < channel->generatorProcessors.size();
             ++i)
            if (channel->generatorEffects[i].id == item.id)
                channel->generatorProcessors[i].setEffect(
                    channel->generatorEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Saturation) {
        for (auto& effect : channel->saturationEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->saturationEffects.size()
                                && i < channel->saturationProcessors.size();
             ++i)
            if (channel->saturationEffects[i].id == item.id)
                channel->saturationProcessors[i].setEffect(
                    channel->saturationEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Reverb) {
        for (auto& effect : channel->reverbEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->reverbEffects.size()
                                && i < channel->reverbProcessors.size();
             ++i)
            if (channel->reverbEffects[i].id == item.id)
                channel->reverbProcessors[i].setEffect(
                    channel->reverbEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Delay) {
        for (auto& effect : channel->delayEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < channel->delayEffects.size()
                                && i < channel->delayProcessors.size();
             ++i)
            if (channel->delayEffects[i].id == item.id)
                channel->delayProcessors[i].setEffect(
                    channel->delayEffects[i]);
    }
    // The row left the chain: the plan and the latency it bills both change.
    // The join indexes cached in the sends point at the rebuilt joins.
    rebuildRenderPlan(*channel, currentSampleRate);
    bumpStructureRevision();
}

void AudioEngine::ensureChannelChainItem(std::uint32_t channelId, pluginrack::ChainItem item) {
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return;
    if (std::none_of(channel->chain.begin(), channel->chain.end(),
                     [&item](const pluginrack::ChainItem& entry) { return entry == item; })) {
        channel->chain.push_back(item);
        // A row must never name an effect that is not there; callers usually
        // create it first, this covers the ones that do not.
        if (audioengine_detail::ensureEffectForChainItem(*channel, item))
            audioengine_detail::prepareStripProcessors(*channel, currentSampleRate);
        bumpStructureRevision();
    }
    rebuildRenderPlan(*channel, currentSampleRate);
}

void AudioEngine::ensureOutputChainItem(std::uint32_t outputId, pluginrack::ChainItem item) {
    const juce::ScopedLock lock(stateLock);
    auto* output = findOutput(outputId);
    if (output == nullptr) return;
    if (std::none_of(output->chain.begin(), output->chain.end(),
                     [&item](const pluginrack::ChainItem& entry) { return entry == item; })) {
        output->chain.push_back(item);
        if (audioengine_detail::ensureEffectForChainItem(*output, item))
            audioengine_detail::prepareStripProcessors(*output, currentSampleRate);
        bumpStructureRevision();
    }
    rebuildRenderPlan(*output, currentSampleRate);
}

void AudioEngine::removeOutputChainItem(std::uint32_t outputId, pluginrack::ChainItem item) {
    const juce::ScopedLock lock(stateLock);
    auto* output = findOutput(outputId);
    if (output == nullptr) return;
    output->chain.erase(std::remove(output->chain.begin(), output->chain.end(), item),
                        output->chain.end());
    if (item.type == pluginrack::ChainItemType::Eq) {
        output->eqBypassed = true;
    } else if (item.type == pluginrack::ChainItemType::Dynamics) {
        for (auto& effect : output->effects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->effects.size()
                                && i < output->effectProcessors.size();
             ++i)
            if (output->effects[i].id == item.id)
                output->effectProcessors[i].setEffect(output->effects[i]);
    } else if (item.type == pluginrack::ChainItemType::Multiband) {
        for (auto& effect : output->multibandEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->multibandEffects.size()
                                && i < output->multibandProcessors.size();
             ++i)
            if (output->multibandEffects[i].id == item.id)
                output->multibandProcessors[i].setEffect(
                    output->multibandEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::DeEsser) {
        for (auto& effect : output->deEsserEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->deEsserEffects.size()
                                && i < output->deEsserProcessors.size();
             ++i)
            if (output->deEsserEffects[i].id == item.id)
                output->deEsserProcessors[i].setEffect(
                    output->deEsserEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Limiter) {
        for (auto& effect : output->limiterEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->limiterEffects.size()
                                && i < output->limiterProcessors.size();
             ++i)
            if (output->limiterEffects[i].id == item.id)
                output->limiterProcessors[i].setEffect(
                    output->limiterEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) {
        for (auto& effect : output->feedbackSuppressorEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->feedbackSuppressorEffects.size()
                                && i < output->feedbackSuppressorProcessors.size();
             ++i)
            if (output->feedbackSuppressorEffects[i].id == item.id)
                output->feedbackSuppressorProcessors[i].setEffect(
                    output->feedbackSuppressorEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
        for (auto& effect : output->spectralDenoiserEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->spectralDenoiserEffects.size()
                                && i < output->spectralDenoiserProcessors.size();
             ++i)
            if (output->spectralDenoiserEffects[i].id == item.id)
                output->spectralDenoiserProcessors[i].setEffect(
                    output->spectralDenoiserEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Generator) {
        for (auto& effect : output->generatorEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->generatorEffects.size()
                                && i < output->generatorProcessors.size();
             ++i)
            if (output->generatorEffects[i].id == item.id)
                output->generatorProcessors[i].setEffect(
                    output->generatorEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Saturation) {
        for (auto& effect : output->saturationEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->saturationEffects.size()
                                && i < output->saturationProcessors.size();
             ++i)
            if (output->saturationEffects[i].id == item.id)
                output->saturationProcessors[i].setEffect(
                    output->saturationEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Reverb) {
        for (auto& effect : output->reverbEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->reverbEffects.size()
                                && i < output->reverbProcessors.size();
             ++i)
            if (output->reverbEffects[i].id == item.id)
                output->reverbProcessors[i].setEffect(
                    output->reverbEffects[i]);
    } else if (item.type == pluginrack::ChainItemType::Delay) {
        for (auto& effect : output->delayEffects)
            if (effect.id == item.id) effect.bypassed = true;
        for (std::size_t i = 0; i < output->delayEffects.size()
                                && i < output->delayProcessors.size();
             ++i)
            if (output->delayEffects[i].id == item.id)
                output->delayProcessors[i].setEffect(
                    output->delayEffects[i]);
    }
    // Destination taps that named the row land on the pre-chain sum now —
    // what render already fell back to — and source taps from this strip
    // read post-fader as before. Stale join indexes rebuild with the plans.
    retargetOutputRowTapsLocked(outputId, [&](const pluginrack::Tap& tap) {
        return tapNamesRemovedRow(tap, item, output->chain);
    });
    pruneDeadTapPoints(output->tapPoints, output->chain);
    rebuildRenderPlan(*output, currentSampleRate);
    bumpStructureRevision();
}

void AudioEngine::setChannelChain(std::uint32_t channelId,
                                  const std::vector<pluginrack::ChainItem>& chain) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->chain = chain;
        // Same stranding as a row delete, for every row the replace dropped.
        for (auto& route : routes) {
            if (route->channelId == channelId
                && tapStrandedInChain(route->tap, channel->chain))
                route->tap.kind = pluginrack::Tap::Kind::Output;
        }
        for (auto& send : busSends) {
            if (send->channelId == channelId
                && tapStrandedInChain(send->tap, channel->chain))
                send->tap.kind = pluginrack::Tap::Kind::Output;
        }
        pruneDeadTapPoints(channel->tapPoints, channel->chain);
        rebuildRenderPlan(*channel, currentSampleRate);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputChain(std::uint32_t outputId,
                                 const std::vector<pluginrack::ChainItem>& chain) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->chain = chain;
        // Same stranding as a row delete, for every row the replace dropped.
        retargetOutputRowTapsLocked(outputId, [&](const pluginrack::Tap& tap) {
            return tapStrandedInChain(tap, output->chain);
        });
        pruneDeadTapPoints(output->tapPoints, output->chain);
        rebuildRenderPlan(*output, currentSampleRate);
        bumpStructureRevision();
    }
}

void AudioEngine::moveChannelChainItem(std::uint32_t channelId, pluginrack::ChainItem item,
                                       int targetIndex) {
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return;
    auto& chain = channel->chain;
    pluginrack::moveChainItem(chain, item, targetIndex);
    // A move changes which row owns an Item tap and the order the latency is
    // billed in.
    rebuildRenderPlan(*channel, currentSampleRate);
    bumpStructureRevision();
}

void AudioEngine::setPluginBypassed(std::uint32_t channelId, std::uint32_t insertId, bool bypassed) {
    // The latency query stays outside stateLock: it can talk to the insert's
    // child process, and render() must never wait behind that. No render path
    // reads the report any more - it reads the strip's cached total, which the
    // locked rebuild below refreshes.
    auto* insert = findInsert(channelId, insertId);
    if (insert == nullptr) return;
    insert->bypassed = bypassed;
    insert->pluginHost.refreshLatencyCache();
    insert->latencySamples.store(insert->pluginHost.getLatencySamples());
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        rebuildRenderPlan(*channel, currentSampleRate);
        // The bypass flag is part of the saved insert.
        bumpStructureRevision();
    }
}

// The scene check refuses a key without a strip, or from the insert's own strip,
// and then nothing can be saved any more.
static bool isUsableKey(pluginrack::SideChainSource source, std::uint32_t sourceId,
                        pluginrack::SideChainSource own, std::uint32_t ownId) {
    return sourceId != 0 && !(source == own && sourceId == ownId);
}

void AudioEngine::setPluginSideChain(std::uint32_t channelId, std::uint32_t insertId,
                                     pluginrack::SideChainSource source, std::uint32_t sourceId,
                                     pluginrack::SideChainTap tap, float gainDb) {
    {
        const juce::ScopedLock lock(stateLock);
        if (auto* insert = findInsert(channelId, insertId)) {
            if (!isUsableKey(source, sourceId, pluginrack::SideChainSource::Channel, channelId))
                source = pluginrack::SideChainSource::None;
            insert->sideChainSource = source;
            insert->sideChainSourceId = source == pluginrack::SideChainSource::None ? 0 : sourceId;
            insert->sideChainTap = tap;
            insert->sideChainGainDb = juce::jlimit(-60.0f, 12.0f, gainDb);
            // Re-resolve now: render() reads the cached source without searching.
            bool mono = false;
            insert->sideChainSourceBuffer = resolveSideChainSource(*insert, mono);
            insert->sideChainSourceMono = mono;
            // The child IPC carries the key bus with the main block, so a
            // keyed slot keeps its child renderer.
            // Side-chain routing is persisted with the insert (schema 8).
            bumpStructureRevision();
        }
    }
}

std::uint32_t AudioEngine::addBus(const juce::String& name) {
    double sampleRate = 48000.0;
    int blockSize = 512;
    {
        const juce::ScopedLock lock(stateLock);
        if (buses.size() >= pluginrack::kMaxBuses) return 0;
        sampleRate = currentSampleRate;
        blockSize = currentBufferSize;
    }

    auto bus = std::make_unique<Bus>();
    sizeStripBuffers(*bus, blockSize);
    bus->compensation.prepare(pluginrack::kMaxTapDelaySamples + blockSize + 2);
    bus->outputTapRing.prepare(pluginrack::kMaxTapDelaySamples + blockSize + 2);
    bus->chain = defaultChain();
    audioengine_detail::prepareStripProcessors(*bus, sampleRate);
    bus->eq.setBands(bus->eqBands);
    bus->eq.setDelayMs(bus->eqDelayMs);

    std::uint32_t createdId = 0;
    {
        const juce::ScopedLock lock(stateLock);
        if (buses.size() < pluginrack::kMaxBuses) {
            if (currentBufferSize != blockSize) {
                sizeStripBuffers(*bus, currentBufferSize);
                bus->compensation.prepare(pluginrack::kMaxTapDelaySamples + currentBufferSize + 2);
            }
            if (currentSampleRate != sampleRate) {
                audioengine_detail::prepareStripProcessors(*bus, currentSampleRate);
            }
            bus->id = nextOutputId++;
            bus->name = name.isNotEmpty() ? name : ("Bus " + juce::String(bus->id));
            {
                juce::Random rng(juce::Time::currentTimeMillis()
                                 ^ static_cast<juce::int64>(bus->id * 40503u));
                bus->colourHue = theme::randomStripHue(rng);
            }
            meters.observeBus(bus->id, 0.0f);
            createdId = bus->id;
            buses.push_back(std::move(bus));
            rebuildRenderPlan(*buses.back(), currentSampleRate);
            refreshAllSideChainCachesLocked();
            bumpStructureRevision();
        }
    }
    return createdId;
}

void AudioEngine::clearSideChainRefsLocked(pluginrack::SideChainSource source,
                                           std::uint32_t id) {
    // Inserts naming a removed strip fall back to no side chain instead of
    // pointing at an id that no longer exists. Requires stateLock.
    const auto clear = [source, id](auto& inserts) {
        for (auto& insert : inserts) {
            if (insert->sideChainSource == source && insert->sideChainSourceId == id) {
                insert->sideChainSource = pluginrack::SideChainSource::None;
                insert->sideChainSourceId = 0;
            }
        }
    };
    for (auto& channel : channels) clear(channel->inserts);
    for (auto& output : outputs) clear(output->inserts);
    for (auto& bus : buses) clear(bus->inserts);
    // The strips are gone (or one of them is): no cached side-chain pointer may
    // survive pointing at them.
    refreshAllSideChainCachesLocked();
}

void AudioEngine::removeBus(std::uint32_t busId) {
    if (getBusById(busId) == nullptr) return;
    if (onStripRemoving) onStripRemoving(busId, false);
    std::vector<std::unique_ptr<Bus>> removed;
    {
        const juce::ScopedLock lock(stateLock);
        for (auto it = buses.begin(); it != buses.end();) {
            if ((*it)->id == busId) {
                removed.push_back(std::move(*it));
                it = buses.erase(it);
            } else {
                ++it;
            }
        }
        busSends.erase(std::remove_if(busSends.begin(), busSends.end(),
                                      [busId](const auto& send) { return send->busId == busId; }),
                       busSends.end());
        busRoutes.erase(std::remove_if(busRoutes.begin(), busRoutes.end(),
                                       [busId](const auto& route) { return route->busId == busId; }),
                        busRoutes.end());
        // A deleted bus takes its bus-bus edges with it in both directions;
        // the survivors would fail validation on save.
        busBusSends.erase(std::remove_if(busBusSends.begin(), busBusSends.end(),
                                         [busId](const auto& send) {
                                             return send->fromBusId == busId
                                                 || send->toBusId == busId;
                                         }),
                          busBusSends.end());
        clearSideChainRefsLocked(pluginrack::SideChainSource::Bus, busId);
        refreshLatencyAlignmentLocked();
    }
    for (auto& bus : removed) audioengine_detail::retireStripInserts(*bus);
    if (!removed.empty()) bumpStructureRevision();
}

void AudioEngine::pruneDetachedSends() {
    const juce::ScopedLock lock(stateLock);
    bool changed = false;
    const auto settled = [](const auto& feed) {
        return feed->detached && feed->sendRampL.isSettledAtZero()
            && feed->sendRampR.isSettledAtZero();
    };
    const auto eraseSettled = [&](auto& feeds) {
        const auto before = feeds.size();
        feeds.erase(std::remove_if(feeds.begin(), feeds.end(), settled), feeds.end());
        if (feeds.size() != before) changed = true;
    };
    eraseSettled(routes);
    // A send is switched off and on again from the Rack, which knows nothing of
    // where it was patched.
    for (const auto& send : busSends)
        if (settled(send)) droppedBusSendTaps_[{send->channelId, send->busId}] = {send->tap, send->destTap};
    eraseSettled(busSends);
    eraseSettled(busRoutes);
    eraseSettled(busBusSends);
    if (changed) refreshLatencyAlignmentLocked();
}

void AudioEngine::setBusSend(std::uint32_t channelId, std::uint32_t busId,
                             float gainDbL, float gainDbR) {
    const juce::ScopedLock lock(stateLock);
    const bool off = gainDbL <= kSendOffDb && gainDbR <= kSendOffDb;
    for (auto it = busSends.begin(); it != busSends.end(); ++it) {
        if ((*it)->channelId != channelId || (*it)->busId != busId) continue;
        if (off) {
            (*it)->detached = true;
            (*it)->sendGainDbL = kSendOffDb;
            (*it)->sendGainDbR = kSendOffDb;
            bumpStructureRevision();
            return;
        }
        (*it)->detached = false;
        (*it)->sendGainDbL = gainDbL;
        (*it)->sendGainDbR = gainDbR;
        bumpStructureRevision();
        return;
    }
    if (off || busSends.size() >= pluginrack::kMaxBusSends) return;
    auto* const channel = findChannel(channelId);
    auto* const bus = getBusById(busId);
    if (channel == nullptr || bus == nullptr) return;
    auto send = std::make_unique<BusSend>();
    if (const auto before = droppedBusSendTaps_.find({channelId, busId}); before != droppedBusSendTaps_.end()) {
        // Not to a chain row that has gone meanwhile.
        const auto still = [](const auto& chain, const pluginrack::Tap& tap) {
            return tap.kind != pluginrack::Tap::Kind::Item || pluginrack::firstChainItemIndex(chain, tap) >= 0;
        };
        if (still(channel->chain, before->second.first)) send->tap = before->second.first;
        if (still(bus->chain, before->second.second)) send->destTap = before->second.second;
        ensureTapPoint(*channel, send->tap);
        droppedBusSendTaps_.erase(before);
    }
    send->channelId = channelId;
    send->busId = busId;
    send->sendGainDbL = gainDbL;
    send->sendGainDbR = gainDbR;
    send->sendRampL.primeSilent();
    send->sendRampR.primeSilent();
    busSends.push_back(std::move(send));
    refreshLatencyAlignmentLocked();
    bumpStructureRevision();
}

void AudioEngine::setBusTrim(std::uint32_t busId, float trimDb) {
    const juce::ScopedLock lock(stateLock);
    if (auto* bus = getBusById(busId)) {
        bus->trimDb = juce::jlimit(-12.0f, 12.0f, trimDb);
        bumpStructureRevision();
    }
}

void AudioEngine::setBusRoute(std::uint32_t busId, std::uint32_t outputId,
                              float gainDbL, float gainDbR) {
    const juce::ScopedLock lock(stateLock);
    const bool off = gainDbL <= kSendOffDb && gainDbR <= kSendOffDb;
    for (auto it = busRoutes.begin(); it != busRoutes.end(); ++it) {
        if ((*it)->busId != busId || (*it)->outputId != outputId) continue;
        if (off) {
            (*it)->detached = true;
            (*it)->sendGainDbL = kSendOffDb;
            (*it)->sendGainDbR = kSendOffDb;
            bumpStructureRevision();
            return;
        }
        (*it)->detached = false;
        (*it)->sendGainDbL = gainDbL;
        (*it)->sendGainDbR = gainDbR;
        bumpStructureRevision();
        return;
    }
    if (off || busRoutes.size() >= pluginrack::kMaxBusRoutes) return;
    if (getBusById(busId) == nullptr || getOutputById(outputId) == nullptr) return;
    auto route = std::make_unique<BusRoute>();
    route->busId = busId;
    route->outputId = outputId;
    route->sendGainDbL = gainDbL;
    route->sendGainDbR = gainDbR;
    route->sendRampL.primeSilent();
    route->sendRampR.primeSilent();
    busRoutes.push_back(std::move(route));
    refreshLatencyAlignmentLocked();
    bumpStructureRevision();
}

void AudioEngine::ensureTapPoint(Channel& channel, const pluginrack::Tap& tap) {
    if (tap.kind == pluginrack::Tap::Kind::Output) {
        return;
    }
    const auto resolved = pluginrack::resolveItemTap(channel.chain, tap);
    if (findTapPoint(channel, resolved) != nullptr) {
        return;
    }
    TapPoint point;
    point.tap = resolved;
    point.ring.prepare(pluginrack::kMaxTapDelaySamples
                       + juce::jmax(currentBufferSize, maxBlockFrames_) + 2);
    // Cache the delay this point bills so sends/routes never re-walk the chain.
    point.cachedLatencySamples = tapLatencySamples(
        channel, resolved, currentSampleRate > 0.0 ? currentSampleRate : 48000.0);
    channel.tapPoints.push_back(std::move(point));
}

void AudioEngine::ensureRestoredEdgeTapsLocked() {
    const auto needsPoint = [](const pluginrack::Tap& tap) {
        if (tap.kind == pluginrack::Tap::Kind::Output) return false;
        // Legacy id-only Item taps re-resolve; allocating the survivor's
        // point would retarget a tap whose ensured row is gone (see header).
        return tap.kind != pluginrack::Tap::Kind::Item || tap.hasItemType;
    };
    const auto ensureChannelTap = [&](std::uint32_t id, const pluginrack::Tap& tap) {
        if (!needsPoint(tap)) return;
        for (auto& channel : channels) {
            if (channel != nullptr && channel->id == id) {
                ensureTapPoint(*channel, tap);
                return;
            }
        }
    };
    const auto ensureBusTap = [&](std::uint32_t id, const pluginrack::Tap& tap) {
        if (!needsPoint(tap)) return;
        for (auto& bus : buses) {
            if (bus != nullptr && bus->id == id) {
                ensureTapPoint(*bus, tap);
                return;
            }
        }
    };
    for (const auto& route : routes) ensureChannelTap(route->channelId, route->tap);
    for (const auto& send : busSends) ensureChannelTap(send->channelId, send->tap);
    for (const auto& route : busRoutes) ensureBusTap(route->busId, route->tap);
    for (const auto& send : busBusSends) ensureBusTap(send->fromBusId, send->tap);
}

AudioEngine::TapPoint* AudioEngine::findTapPoint(Channel& channel, const pluginrack::Tap& tap) {
    // A legacy id-only tap resolves to the first row with the id, the same row
    // ensureTapPoint stored; typed taps match their own row.
    const auto resolved = pluginrack::resolveItemTap(channel.chain, tap);
    for (auto& point : channel.tapPoints) {
        if (point.tap == resolved) {
            return &point;
        }
    }
    return nullptr;
}

const AudioEngine::TapPoint* AudioEngine::findTapPoint(const Channel& channel,
                                                       const pluginrack::Tap& tap) const {
    const auto resolved = pluginrack::resolveItemTap(channel.chain, tap);
    for (const auto& point : channel.tapPoints) {
        if (point.tap == resolved) {
            return &point;
        }
    }
    return nullptr;
}

void AudioEngine::setBusSendTap(std::uint32_t channelId, std::uint32_t busId,
                                pluginrack::Tap tap) {
    const juce::ScopedLock lock(stateLock);
    for (auto& send : busSends) {
        if (send->channelId != channelId || send->busId != busId) continue;
        send->tap = tap;
        if (auto* channel = findChannel(channelId)) {
            ensureTapPoint(*channel, tap);
        }
        bumpStructureRevision();
        return;
    }
}

pluginrack::Tap AudioEngine::getBusSendTap(std::uint32_t channelId, std::uint32_t busId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& send : busSends) {
        if (send->channelId == channelId && send->busId == busId) {
            return send->tap;
        }
    }
    return {};
}

void AudioEngine::ensureTapPoint(Output& bus, const pluginrack::Tap& tap) {
    if (tap.kind == pluginrack::Tap::Kind::Output) {
        return;
    }
    const auto resolved = pluginrack::resolveItemTap(bus.chain, tap);
    if (findTapPoint(bus, resolved) != nullptr) {
        return;
    }
    TapPoint point;
    point.tap = resolved;
    point.ring.prepare(pluginrack::kMaxTapDelaySamples
                       + juce::jmax(currentBufferSize, maxBlockFrames_) + 2);
    point.cachedLatencySamples = tapLatencySamples(
        bus, resolved, currentSampleRate > 0.0 ? currentSampleRate : 48000.0);
    bus.tapPoints.push_back(std::move(point));
}

AudioEngine::TapPoint* AudioEngine::findTapPoint(Output& bus, const pluginrack::Tap& tap) {
    const auto resolved = pluginrack::resolveItemTap(bus.chain, tap);
    for (auto& point : bus.tapPoints) {
        if (point.tap == resolved) {
            return &point;
        }
    }
    return nullptr;
}

const AudioEngine::TapPoint* AudioEngine::findTapPoint(const Output& bus,
                                                      const pluginrack::Tap& tap) const {
    const auto resolved = pluginrack::resolveItemTap(bus.chain, tap);
    for (const auto& point : bus.tapPoints) {
        if (point.tap == resolved) {
            return &point;
        }
    }
    return nullptr;
}

void AudioEngine::setBusBusSend(std::uint32_t fromBusId, std::uint32_t toBusId,
                                float gainDbL, float gainDbR) {
    const juce::ScopedLock lock(stateLock);
    const bool off = gainDbL <= kSendOffDb && gainDbR <= kSendOffDb;
    for (auto it = busBusSends.begin(); it != busBusSends.end(); ++it) {
        if ((*it)->fromBusId != fromBusId || (*it)->toBusId != toBusId) continue;
        if (off) {
            (*it)->detached = true;
            (*it)->sendGainDbL = kSendOffDb;
            (*it)->sendGainDbR = kSendOffDb;
            bumpStructureRevision();
            return;
        }
        (*it)->detached = false;
        (*it)->sendGainDbL = gainDbL;
        (*it)->sendGainDbR = gainDbR;
        bumpStructureRevision();
        return;
    }
    if (off || busBusSends.size() >= pluginrack::kMaxBusBusSends) return;
    if (fromBusId == toBusId) return;
    if (getBusById(fromBusId) == nullptr || getBusById(toBusId) == nullptr) return;
    if (busBusWouldCycle(fromBusId, toBusId)) return;
    auto send = std::make_unique<BusBusSend>();
    send->fromBusId = fromBusId;
    send->toBusId = toBusId;
    send->sendGainDbL = gainDbL;
    send->sendGainDbR = gainDbR;
    send->sendRampL.primeSilent();
    send->sendRampR.primeSilent();
    busBusSends.push_back(std::move(send));
    refreshLatencyAlignmentLocked();
    bumpStructureRevision();
}

void AudioEngine::setBusBusSendTap(std::uint32_t fromBusId, std::uint32_t toBusId,
                                   pluginrack::Tap tap) {
    const juce::ScopedLock lock(stateLock);
    for (auto& send : busBusSends) {
        if (send->fromBusId != fromBusId || send->toBusId != toBusId) continue;
        send->tap = tap;
        if (auto* bus = getBusById(fromBusId)) {
            ensureTapPoint(*bus, tap);
        }
        bumpStructureRevision();
        return;
    }
}

pluginrack::Tap AudioEngine::getBusBusSendTap(std::uint32_t fromBusId,
                                              std::uint32_t toBusId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& send : busBusSends) {
        if (send->fromBusId == fromBusId && send->toBusId == toBusId) {
            return send->tap;
        }
    }
    return {};
}

void AudioEngine::setBusBusSendDestTap(std::uint32_t fromBusId, std::uint32_t toBusId,
                                       pluginrack::Tap tap) {
    const juce::ScopedLock lock(stateLock);
    for (auto& send : busBusSends) {
        if (send->fromBusId != fromBusId || send->toBusId != toBusId) continue;
        send->destTap = tap;
        refreshLatencyAlignmentLocked();
        bumpStructureRevision();
        return;
    }
}

pluginrack::Tap AudioEngine::getBusBusSendDestTap(std::uint32_t fromBusId,
                                                  std::uint32_t toBusId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& send : busBusSends) {
        if (send->fromBusId == fromBusId && send->toBusId == toBusId) {
            return send->destTap;
        }
    }
    // No patch: the legacy landing is the pre-chain sum, never post-fader.
    return pluginrack::Tap{pluginrack::Tap::Kind::Input};
}

void AudioEngine::setBusRouteTap(std::uint32_t busId, std::uint32_t outputId,
                                 pluginrack::Tap tap) {
    const juce::ScopedLock lock(stateLock);
    for (auto& route : busRoutes) {
        if (route->busId != busId || route->outputId != outputId) continue;
        route->tap = tap;
        if (auto* bus = getBusById(busId)) {
            ensureTapPoint(*bus, tap);
        }
        bumpStructureRevision();
        return;
    }
}

pluginrack::Tap AudioEngine::getBusRouteTap(std::uint32_t busId, std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& route : busRoutes) {
        if (route->busId == busId && route->outputId == outputId) {
            return route->tap;
        }
    }
    return {};
}

void AudioEngine::setBusRouteDestTap(std::uint32_t busId, std::uint32_t outputId,
                                     pluginrack::Tap tap) {
    const juce::ScopedLock lock(stateLock);
    for (auto& route : busRoutes) {
        if (route->busId != busId || route->outputId != outputId) continue;
        route->destTap = tap;
        refreshLatencyAlignmentLocked();
        bumpStructureRevision();
        return;
    }
}

pluginrack::Tap AudioEngine::getBusRouteDestTap(std::uint32_t busId, std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& route : busRoutes) {
        if (route->busId == busId && route->outputId == outputId) {
            return route->destTap;
        }
    }
    // No patch: the legacy landing is the pre-chain sum, never post-fader.
    return pluginrack::Tap{pluginrack::Tap::Kind::Input};
}

bool AudioEngine::busBusWouldCycle(std::uint32_t fromBusId, std::uint32_t toBusId) const {
    // Would adding from->to close a loop? Walk forward from `to` along the
    // existing sends; reaching `from` means the new edge cycles back.
    std::vector<std::uint32_t> stack{toBusId};
    std::unordered_set<std::uint32_t> seen{toBusId};
    while (!stack.empty()) {
        const std::uint32_t cur = stack.back();
        stack.pop_back();
        if (cur == fromBusId) return true;
        for (const auto& send : busBusSends) {
            if (send->detached || send->fromBusId != cur) continue;
            if (seen.insert(send->toBusId).second) stack.push_back(send->toBusId);
        }
    }
    return false;
}

void AudioEngine::setBusSendDestTap(std::uint32_t channelId, std::uint32_t busId,
                                     pluginrack::Tap tap) {
    const juce::ScopedLock lock(stateLock);
    for (auto& send : busSends) {
        if (send->channelId != channelId || send->busId != busId) continue;
        send->destTap = tap;
        refreshLatencyAlignmentLocked();
        bumpStructureRevision();
        return;
    }
}

pluginrack::Tap AudioEngine::getBusSendDestTap(std::uint32_t channelId, std::uint32_t busId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& send : busSends) {
        if (send->channelId == channelId && send->busId == busId) {
            return send->destTap;
        }
    }
    // No patch: the legacy landing is the pre-chain sum, never post-fader.
    return pluginrack::Tap{pluginrack::Tap::Kind::Input};
}

pluginrack::Tap AudioEngine::getSendTap(std::uint32_t channelId, std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            return route->tap;
        }
    }
    return {};
}

void AudioEngine::setSendDestTap(std::uint32_t channelId, std::uint32_t outputId,
                                 pluginrack::Tap tap) {
    const juce::ScopedLock lock(stateLock);
    for (auto& route : routes) {
        if (route->channelId != channelId || route->outputId != outputId) continue;
        route->destTap = tap;
        refreshLatencyAlignmentLocked();
        bumpStructureRevision();
        return;
    }
}

pluginrack::Tap AudioEngine::getSendDestTap(std::uint32_t channelId, std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            return route->destTap;
        }
    }
    // No patch: the legacy landing is the pre-chain sum, never post-fader.
    return pluginrack::Tap{pluginrack::Tap::Kind::Input};
}

bool AudioEngine::reloadInsert(std::uint32_t channelId, std::uint32_t insertId) {
    if (!safeMode::allowsPluginLoad()) {
        juce::Logger::writeToLog("safe mode: plugin reload skipped");
        return false;
    }
    if (!getChildProcessDsp()) return false;

    // The old child is detached under stateLock and reaped only after the lock
    // is gone. render() holds stateLock across processBlock - which is where
    // submitBlock/fetchBlock run - so entering and leaving this section proves
    // the audio thread is no longer inside that host. Only then is it safe to
    // kill it: killAndReap() closes the Win32 events and unmaps the shared
    // views the block was using. The reload used to call stopChildHost() here,
    // which did both while the insert was still reachable by render().
    InsertSlot* insert = nullptr;
    juce::File pluginFile;
    int pluginUniqueId = 0;
    double sampleRate = 0.0;
    int bufferSize = 0;
    std::shared_ptr<PluginProcessHost> oldHost;
    {
        const juce::ScopedLock lock(stateLock);
        insert = findInsert(channelId, insertId);
        if (insert == nullptr) insert = findOutputInsert(channelId, insertId);
        if (insert == nullptr) return false;
        pluginFile = juce::File(insert->pluginPath);
        pluginUniqueId = insert->pluginUniqueId;
        sampleRate = currentSampleRate;
        bufferSize = currentBufferSize;
        oldHost = insert->pluginHost.detachChildHost();
    }

    // Outside the lock, before reaping: the blob has to come from the detached
    // child when one existed (detachChildHost left no child to ask), and
    // capturing state runs plugin code, which must not stall the audio thread
    // behind stateLock. reloadInsert runs on the message thread, the only
    // thread that removes inserts, so `insert` stays valid. Never read the
    // in-process instance when a child existed: its DSP state is stale.
    constexpr int kChildStateFetchTimeoutMs = 500;
    juce::String stateBase64;
    if (oldHost != nullptr) {
        juce::String childError;
        stateBase64 = oldHost->getState(kChildStateFetchTimeoutMs, childError);
        if (stateBase64.isEmpty()) stateBase64 = oldHost->lastKnownState();
        oldHost->killAndReap();
    } else {
        stateBase64 = insert->pluginHost.getStateAsBase64();
    }

    // The relaunch waits for a child process to load a plugin, so it stays
    // outside the lock too; the new child is published atomically by
    // loadChildHost, which is why no lock is needed around it.
    juce::String error;
    const bool ok = insert->pluginHost.loadChildHost(pluginFile, pluginUniqueId, stateBase64,
                                                     sampleRate, bufferSize, 20000, error);
    if (ok) {
        insert->failed = false;
        insert->failExitCode = 0;
        insert->faultRecorded = false;
        insert->latencySamples.store(insert->pluginHost.getLatencySamples());
        // The strip's plan caches this number: rebuild under stateLock so
        // render() never pairs the new report with the old total.
        const juce::ScopedLock lock(stateLock);
        if (auto* channel = findChannel(channelId)) {
            rebuildRenderPlan(*channel, currentSampleRate);
        } else if (auto* output = findOutput(channelId)) {
            rebuildRenderPlan(*output, currentSampleRate);
        }
    }
    return ok;
}

void AudioEngine::addOutputPluginAsync(std::uint32_t outputId, const juce::File& file,
                                       int pluginUniqueId, std::function<void(juce::String)> done) {
    if (!safeMode::allowsPluginLoad()) {
        done(safeMode::kPluginBlockedMessage);
        return;
    }
    // Snapshot the play format under the lock: the worker prepares the child
    // for exactly this pair, and the install below refuses to publish when
    // the live pair has moved on meanwhile.
    double rate = 0.0;
    int block = 0;
    {
        const juce::ScopedLock lock(stateLock);
        auto* output = findOutput(outputId);
        if (output == nullptr) {
            done("The output no longer exists.");
            return;
        }
        if (output->inserts.size() >= kMaxInserts) {
            done("This strip already holds " + juce::String(kMaxInserts)
                 + " VST inserts.");
            return;
        }
        rate = currentSampleRate;
        block = currentBufferSize;
    }

    // Scanning runs in a child process (PluginHost::scanFile) and the DSP
    // child starts on a worker, so neither blocks the message thread through
    // the seconds a large VST3 takes to load. Only --in-process-dsp still
    // creates the instance, and that stays on the message thread: JUCE
    // creates plugins there, and loading the DLL on one thread and using it
    // on another faults inside some VST3s. The strip is left untouched until
    // the message publishes the result.
    const bool childDsp = getChildProcessDsp();
    auto alive = prepareAliveToken_;
    juce::Logger::writeToLog("plugin: loading " + file.getFileName());
    // No `this`: the engine may be destroyed while the worker runs, so the
    // worker only checks the alive token and calls the static startChildInsert.
    // `self` is captured by value and only forwarded to the message callback,
    // which checks the token before touching it; the worker never dereferences
    // it. Shutdown never joins this thread.
    AudioEngine* self = this;
    juce::Thread::launch([alive, outputId, file, pluginUniqueId, rate, block, childDsp, self,
                          done = std::move(done)]() mutable {
        if (!alive->load(std::memory_order_acquire)) return;
        juce::String scanError;
        const auto descriptions = PluginHost::scanFile(file, scanError);
        if (!alive->load(std::memory_order_acquire)) return;
        const juce::PluginDescription chosen =
            descriptions.isEmpty() ? juce::PluginDescription{}
                                   : audioengine_detail::chooseDescription(descriptions, pluginUniqueId);
        // A new insert carries no saved state, so the worker spawns the
        // child, waits for HOSTREADY, and runs the blocking format handshake
        // (prepare + latency query) via startChildInsert. Adoption on the
        // message thread below only publishes via adoptPreparedChildHost.
        std::unique_ptr<PluginProcessHost> child;
        int childLatency = 0;
        juce::String childError;
        if (childDsp && !descriptions.isEmpty()
            && !AudioEngine::startChildInsert(file, chosen.uniqueId, rate, block,
                                              kChildInsertReadyTimeoutMs,
                                              kChildInsertAdoptTimeoutMs, {}, child, childLatency,
                                              childError)) {
            child.reset();
        }
        if (!alive->load(std::memory_order_acquire)) {
            // The engine is gone: destroy the child here and skip the message
            // callback entirely, so nothing touches a dead engine.
            if (child != nullptr) child->killAndReap();
            return;
        }
        juce::MessageManager::callAsync(
            [self, alive, outputId, file, descriptions, scanError, chosen, childDsp,
             child = std::move(child), childLatency, childError, rate, block,
             done = std::move(done)]() mutable {
                if (!alive->load(std::memory_order_acquire)) {
                    if (child != nullptr) child->killAndReap();
                    return;
                }

                if (descriptions.isEmpty()) {
                    const juce::String error =
                        scanError.isNotEmpty()
                            ? scanError
                            : juce::String("No VST3 plugin was found in the selected file.");
                    juce::Logger::writeToLog("plugin: failed - " + error);
                    done(error);
                    return;
                }
                const int resolvedUniqueId = chosen.uniqueId;

                auto insert = std::make_unique<InsertSlot>();
                // Size the side-chain scratch here too: prepareToPlayImpl only
                // sizes inserts that exist when the engine is prepared, and a
                // freshly added insert renders before the next prepare. An
                // unsized buffer means null read pointers in the render loop.
                // The worker snapshot, not the live pair: the child was
                // prepared for exactly this block.
                insert->sideChainBuffer.setSize(2, juce::jmax(1, block), false, true,
                                                true);
                insert->pluginHost.prepareToPlay(rate, block);
                // The UI host needs the file and class even when no instance
                // was ever built in this process (child-only slot).
                insert->pluginHost.setPluginIdentity(file, resolvedUniqueId);

                juce::String error;
                bool installed = false;
                bool formatChanged = false;
                if (!childDsp) {
                    auto loaded = PluginHost::instantiate(chosen, file, rate, block);
                    if (loaded.error.isNotEmpty()) {
                        juce::Logger::writeToLog("plugin: failed - " + loaded.error);
                        done(loaded.error);
                        return;
                    }
                    insert->pluginHost.adopt(loaded);
                    insert->pluginPath = loaded.path;
                    insert->pluginName = loaded.name;
                    insert->pluginUniqueId = resolvedUniqueId;
                    insert->latencySamples.store(insert->pluginHost.getLatencySamples());
                } else {
                    insert->pluginPath = file.getFullPathName();
                    insert->pluginName = chosen.name;
                    insert->pluginUniqueId = resolvedUniqueId;
                    if (child != nullptr) {
                        juce::String adoptError;
                        if (insert->pluginHost.adoptPreparedChildHost(std::move(child), rate,
                                                                      block, childLatency,
                                                                      adoptError)) {
                            insert->latencySamples.store(insert->pluginHost.getLatencySamples());
                        } else {
                            error = adoptError;
                        }
                    } else {
                        error = childError;
                    }
                    // No in-process fallback: the slot renders dry until the
                    // child is rebuilt. The slot is still installed below so
                    // the strip keeps its shape and Reload can pick it up.
                    juce::Logger::writeToLog(
                        error.isEmpty() ? "plugin: child host ready for " + insert->pluginName
                                        : "plugin: child host unavailable for " + insert->pluginName
                                              + " (" + error + ")");
                }

                {
                    const juce::ScopedLock lock(self->stateLock);
                    if (self->currentSampleRate != rate || self->currentBufferSize != block) {
                        // The clock moved while the child was loading: the
                        // child was prepared for a stale format, so it must
                        // not be installed. The (possibly adopted) child is
                        // reaped below and the insert is dropped.
                        formatChanged = true;
                        error =
                            "The audio format changed while the plugin was loading. Please try again.";
                    } else if (auto* output = self->findOutput(outputId)) {
                        if (output->inserts.size() >= kMaxInserts) {
                            error = "This strip already holds " + juce::String(kMaxInserts)
                                    + " VST inserts.";
                        } else {
                            insert->id = self->nextInsertId++;
                            const auto insertId = insert->id;
                            insert->crashLabel = audioengine_detail::makeCrashLabel(output->name, insertId,
                                                                insert->pluginName,
                                                                insert->pluginPath);
                            output->inserts.push_back(std::move(insert));
                            output->chain.push_back({pluginrack::ChainItemType::Insert, insertId});
                            self->rebuildRenderPlan(*output, rate);
                            self->refreshAllSideChainCachesLocked();
                            // The insert (and its chain row) is now part of the
                            // saved scene.
                            self->bumpStructureRevision();
                            installed = true;
                        }
                    } else {
                        error = "The output no longer exists.";
                    }
                }
                if (formatChanged) {
                    // The insert was never published, so the audio thread
                    // cannot reach it: reaping here is safe under no lock.
                    if (insert != nullptr) insert->pluginHost.stopChildHost();
                    juce::Logger::writeToLog("plugin: install failed - " + error);
                    done(error);
                    return;
                }
                if (installed && error.isEmpty()) {
                    juce::Logger::writeToLog("plugin: loaded " + chosen.name);
                    done(error);
                } else if (installed) {
                    // Installed but dry: the slot is in place, only its audio
                    // engine failed to start. Say so, so the warning is not
                    // read as "the add failed".
                    juce::Logger::writeToLog("plugin: installed dry - " + error);
                    done("Added " + chosen.name
                         + " but its audio engine could not start (" + error
                         + "). The sound passes through unchanged. Remove the plugin and add it again to retry.");
                } else {
                    juce::Logger::writeToLog("plugin: install failed - " + error);
                    done(error);
                }
            });
    });
}

void AudioEngine::removeOutputPlugin(std::uint32_t outputId, std::uint32_t insertId) {
    std::unique_ptr<InsertSlot> removed;
    {
        const juce::ScopedLock lock(stateLock);
        auto* output = findOutput(outputId);
        if (output == nullptr) {
            return;
        }
        auto& inserts = output->inserts;
        for (auto it = inserts.begin(); it != inserts.end(); ++it) {
            if ((*it)->id == insertId) {
                removed = std::move(*it);
                inserts.erase(it);
                output->chain.erase(std::remove_if(output->chain.begin(), output->chain.end(),
                                                   [insertId](const auto& item) {
                                                       return item.type == pluginrack::ChainItemType::Insert &&
                                                              item.id == insertId;
                                                   }),
                                    output->chain.end());
                break;
            }
        }
        if (removed != nullptr) {
            // The plan held a raw pointer to this slot; it must not outlive the
            // erase. Erasing the row strands taps like a row delete, so the
            // same retarget, prune and refresh apply.
            rebuildRenderPlan(*output, currentSampleRate);
            const pluginrack::ChainItem erased{pluginrack::ChainItemType::Insert, insertId};
            retargetOutputRowTapsLocked(outputId, [&](const pluginrack::Tap& tap) {
                return tapNamesRemovedRow(tap, erased, output->chain);
            });
            pruneDeadTapPoints(output->tapPoints, output->chain);
            refreshLatencyAlignmentLocked();
        }
    }
    if (removed == nullptr) {
        return;
    }
    // Reaped outside stateLock exactly like the channel path: unlinking the
    // insert under the lock is what makes it safe to stop here. The UI host
    // stops outside the lock for the same reason (close/kill can block).
    removed->pluginHost.closeFloatingEditor();
    removed->pluginHost.stopUiHost();
    removed->pluginHost.stopChildHost();
    removed->pluginHost.releaseResources();
    bumpStructureRevision();
}

void AudioEngine::moveOutputChainItem(std::uint32_t outputId, pluginrack::ChainItem item,
                                      int targetIndex) {
    const juce::ScopedLock lock(stateLock);
    auto* output = findOutput(outputId);
    if (output == nullptr) return;
    auto& chain = output->chain;
    pluginrack::moveChainItem(chain, item, targetIndex);
    rebuildRenderPlan(*output, currentSampleRate);
    bumpStructureRevision();
}

void AudioEngine::setOutputPluginBypassed(std::uint32_t outputId, std::uint32_t insertId, bool bypassed) {
    // Same split as setPluginBypassed: the child-process latency query runs
    // outside stateLock, only the cached total's refresh holds it.
    auto* insert = findOutputInsert(outputId, insertId);
    if (insert == nullptr) return;
    insert->bypassed = bypassed;
    insert->pluginHost.refreshLatencyCache();
    insert->latencySamples.store(insert->pluginHost.getLatencySamples());
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        rebuildRenderPlan(*output, currentSampleRate);
        // The bypass flag is part of the saved insert.
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputPluginSideChain(std::uint32_t outputId, std::uint32_t insertId,
                                           pluginrack::SideChainSource source, std::uint32_t sourceId,
                                           pluginrack::SideChainTap tap, float gainDb) {
    {
        const juce::ScopedLock lock(stateLock);
        if (auto* insert = findOutputInsert(outputId, insertId)) {
            const auto own = getBusById(outputId) != nullptr ? pluginrack::SideChainSource::Bus
                                                             : pluginrack::SideChainSource::Output;
            if (!isUsableKey(source, sourceId, own, outputId)) source = pluginrack::SideChainSource::None;
            insert->sideChainSource = source;
            insert->sideChainSourceId = source == pluginrack::SideChainSource::None ? 0 : sourceId;
            insert->sideChainTap = tap;
            insert->sideChainGainDb = juce::jlimit(-60.0f, 12.0f, gainDb);
            bool mono = false;
            insert->sideChainSourceBuffer = resolveSideChainSource(*insert, mono);
            insert->sideChainSourceMono = mono;
            // The child IPC carries the key bus with the main block, so a
            // keyed slot keeps its child renderer.
            // Side-chain routing is persisted with the insert (schema 8).
            bumpStructureRevision();
        }
    }
}

void AudioEngine::setChannelGain(std::uint32_t channelId, float gainDb) {
    if (auto* channel = findChannel(channelId)) {
        channel->gainDb = gainDb;
        bumpStructureRevision();
    }
}

void AudioEngine::startChannelAutoTrim(std::uint32_t channelId) {
    if (auto* channel = findChannel(channelId)) channel->autoTrim.command.store(1);
}

void AudioEngine::cancelChannelAutoTrim(std::uint32_t channelId) {
    if (auto* channel = findChannel(channelId)) channel->autoTrim.command.store(2);
}

AudioEngine::AutoTrimStatus AudioEngine::getChannelAutoTrim(std::uint32_t channelId) {
    AutoTrimStatus status;
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return status;
    auto& link = channel->autoTrim;
    status.state = static_cast<AutoTrimState>(link.state.load(std::memory_order_acquire));
    status.progress = link.progress.load();
    status.startTrimDb = link.startTrimDb.load();
    if (status.state == AutoTrimState::Done) {
        const int flags = link.flags.load();
        auto& r = status.result;
        r.valid = (flags & 1) != 0;
        r.limitedByPeak = (flags & 2) != 0;
        r.outOfRange = (flags & 4) != 0;
        r.peakAboveCeiling = (flags & 8) != 0;
        r.measuredLufs = link.measuredLufs.load();
        r.peakDbfs = link.peakDbfs.load();
        r.idealTrimDb = link.idealTrimDb.load();
        r.trimDb = link.trimDb.load();
        r.shortfallDb = link.shortfallDb.load();
    }
    return status;
}

void AudioEngine::clearChannelAutoTrim(std::uint32_t channelId) {
    if (auto* channel = findChannel(channelId)) {
        const int state = channel->autoTrim.state.load();
        if (state == static_cast<int>(AutoTrimState::Done)
            || state == static_cast<int>(AutoTrimState::Interrupted))
            channel->autoTrim.state.store(static_cast<int>(AutoTrimState::Idle));
    }
}

void AudioEngine::setChannelTrim(std::uint32_t channelId, float trimDb) {
    if (auto* channel = findChannel(channelId)) {
        channel->trimDb = trimDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelPan(std::uint32_t channelId, float pan) {
    if (auto* channel = findChannel(channelId)) {
        channel->pan = pan;
        bumpStructureRevision();
    }
}

juce::String AudioEngine::renameChannel(std::uint32_t channelId, const juce::String& name) {
    const juce::ScopedLock lock(stateLock);
    const auto trimmed = name.trim();
    if (trimmed.isEmpty()) return "Enter a name.";
    if (trimmed.length() > kMaxStripNameChars)
        return "At most " + juce::String(kMaxStripNameChars) + " characters.";
    if (audioengine_detail::isStripNameTaken(channels, channelId, trimmed)) return "That name is already used.";
    if (auto* channel = findChannel(channelId)) {
        channel->name = trimmed;
        bumpStructureRevision();
    }
    return {};
}

void AudioEngine::setChannelName(std::uint32_t channelId, const juce::String& name) {
    renameChannel(channelId, name);
}

void AudioEngine::setChannelMuted(std::uint32_t channelId, bool muted) {
    if (auto* channel = findChannel(channelId)) {
        channel->muted = muted;
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelSoloed(std::uint32_t channelId, bool soloed) {
    if (auto* channel = findChannel(channelId)) {
        channel->soloed = soloed;
        bumpStructureRevision();
    }
}

int AudioEngine::getSoloedChannelCount() const {
    int count = 0;
    for (const auto& channel : channels)
        if (channel->soloed.get()) ++count;
    return count;
}

void AudioEngine::clearAllSolos() {
    bool changed = false;
    for (auto& channel : channels) {
        changed = changed || channel->soloed.get();
        channel->soloed = false;
    }
    if (changed) bumpStructureRevision();
}

void AudioEngine::setChannelLayout(std::uint32_t channelId, pluginrack::ChannelLayout layout) {
    juce::String deviceName;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr) {
            return;
        }
        channel->layout = layout;
        deviceName = channel->inputDeviceName;
        // A mono/stereo change alters what every side chain keyed off this
        // strip feeds (the mono flag decides whether channel 0 is duplicated).
        refreshAllSideChainCachesLocked();
    }
    // Re-assign the device so the shared capture is re-opened (or widened)
    // for the new layout; silent channels keep nothing to reopen. The open runs
    // on the device worker, never on this thread.
    if (!isSilentDeviceName(deviceName)) {
        // No bump inside: the whole edit is counted once, below.
        reopenInputsAsync();
    }
    bumpStructureRevision();
}

void AudioEngine::setChannelInputChannels(std::uint32_t channelId, const std::vector<int>& inputChannels) {
    juce::String deviceName;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr) {
            return;
        }
        channel->inputChannels = inputChannels;
        deviceName = channel->inputDeviceName;
    }
    if (!isSilentDeviceName(deviceName)) {
        // No bump inside: the whole edit is counted once, below.
        reopenInputsAsync();
    }
    bumpStructureRevision();
}

void AudioEngine::setChannelMapping(std::uint32_t channelId, pluginrack::ChannelLayout layout, const std::vector<int>& inputChannels) {
    juce::String deviceName;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr) return;
        channel->layout = layout;
        channel->inputChannels = inputChannels;
        deviceName = channel->inputDeviceName;
        refreshAllSideChainCachesLocked();
    }
    if (!isSilentDeviceName(deviceName)) {
        // No bump inside: the whole edit is counted once, below.
        reopenInputsAsync();
    }
    bumpStructureRevision();
}

void AudioEngine::setSendGain(std::uint32_t channelId, std::uint32_t outputId, float gainDb) {
    for (auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            route->detached = false;
            route->sendGainDbL = gainDb;
            route->sendGainDbR = gainDb;
            bumpStructureRevision();
            return;
        }
    }
    // The channel never fed this output: turning the send on makes the route,
    // as setBusSend does for a bus. Off needs none.
    if (gainDb <= kSendOffDb) return;
    const juce::ScopedLock lock(stateLock);
    addRouteLocked(channelId, outputId, gainDb, {});
}

void AudioEngine::addRouteLocked(std::uint32_t channelId, std::uint32_t outputId, float gainDb,
                                 const pluginrack::Tap& tap) {
    auto* channel = findChannel(channelId);
    if (channel == nullptr || getOutputById(outputId) == nullptr) return;
    if (routes.size() >= static_cast<std::size_t>(pluginrack::kMaxRoutes)) return;
    auto route = std::make_unique<Route>();
    route->channelId = channelId;
    route->outputId = outputId;
    route->sendGainDbL = gainDb;
    route->sendGainDbR = gainDb;
    route->tap = tap;
    route->sendRampL.primeSilent();
    route->sendRampR.primeSilent();
    ensureTapPoint(*channel, tap);
    routes.push_back(std::move(route));
    refreshLatencyAlignmentLocked();
    bumpStructureRevision();
}

void AudioEngine::setSendGainL(std::uint32_t channelId, std::uint32_t outputId, float gainDb) {
    for (auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            route->detached = false;
            route->sendGainDbL = gainDb;
            bumpStructureRevision();
            return;
        }
    }
}

void AudioEngine::setSendGainR(std::uint32_t channelId, std::uint32_t outputId, float gainDb) {
    for (auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            route->detached = false;
            route->sendGainDbR = gainDb;
            bumpStructureRevision();
            return;
        }
    }
}

void AudioEngine::connectSend(std::uint32_t channelId, std::uint32_t outputId,
                              const pluginrack::Tap& tap) {
    const juce::ScopedLock lock(stateLock);
    if (findChannel(channelId) == nullptr || getOutputById(outputId) == nullptr) {
        return;
    }
    for (auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            route->detached = false;
            // A live route keeps its mix; one that is off starts at unity.
            if (route->sendGainDbL.get() <= kSendOffDb
                && route->sendGainDbR.get() <= kSendOffDb) {
                route->sendGainDbL = 0.0f;
                route->sendGainDbR = 0.0f;
            }
            route->tap = tap;
            ensureTapPoint(*findChannel(channelId), tap);
            refreshLatencyAlignmentLocked();
            bumpStructureRevision();
            return;
        }
    }
    addRouteLocked(channelId, outputId, 0.0f, tap);
}

void AudioEngine::removeSend(std::uint32_t channelId, std::uint32_t outputId) {
    const juce::ScopedLock lock(stateLock);
    bool changed = false;
    for (auto& route : routes) {
        if (route->channelId != channelId || route->outputId != outputId) continue;
        if (route->detached) continue;
        route->detached = true;
        route->sendGainDbL = kSendOffDb;
        route->sendGainDbR = kSendOffDb;
        changed = true;
    }
    if (changed) bumpStructureRevision();
}

void AudioEngine::setOutputGain(std::uint32_t outputId, float gainDb) {
    if (auto* output = findOutput(outputId)) {
        output->gainDb = gainDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputMuted(std::uint32_t outputId, bool muted) {
    if (auto* output = findOutput(outputId)) {
        output->muted = muted;
        bumpStructureRevision();
    }
}

juce::String AudioEngine::renameOutput(std::uint32_t outputId, const juce::String& name) {
    const juce::ScopedLock lock(stateLock);
    const auto trimmed = name.trim();
    // Outputs and buses share the id space (addBus uses nextOutputId), so
    // they are one duplicate-check family; channels are the other.
    if (trimmed.isEmpty()) return "Enter a name.";
    if (trimmed.length() > kMaxStripNameChars)
        return "At most " + juce::String(kMaxStripNameChars) + " characters.";
    if (audioengine_detail::isStripNameTaken(outputs, outputId, trimmed)
        || audioengine_detail::isStripNameTaken(buses, outputId, trimmed))
        return "That name is already used.";
    if (auto* output = findOutput(outputId)) {
        output->name = trimmed;
        bumpStructureRevision();
    }
    return {};
}

void AudioEngine::setOutputName(std::uint32_t outputId, const juce::String& name) {
    renameOutput(outputId, name);
}

void AudioEngine::setOutputLayout(std::uint32_t outputId, pluginrack::ChannelLayout layout) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->layout = layout;
        // Side chains keyed off this strip read the mono flag from the cache.
        refreshAllSideChainCachesLocked();
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputFlipped(std::uint32_t outputId, bool flipped) {
    if (auto* output = findOutput(outputId)) {
        output->flipped = flipped;
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputMonitor(std::uint32_t outputId, bool monitor) {
    bool found = false;
    for (auto& output : outputs) {
        if (output->id == outputId) {
            output->monitor = monitor;
            found = true;
        } else if (monitor) {
            output->monitor = false;
        }
    }
    if (found) bumpStructureRevision();
}

void AudioEngine::setListenSolo(bool listen) {
    listenSolo_.store(listen);
    bumpStructureRevision();
}

void AudioEngine::setListenAfterFader(bool afterFader) {
    listenAfterFader_.store(afterFader);
    bumpStructureRevision();
}

bool AudioEngine::hasMonitorOutput() const {
    for (const auto& output : outputs) {
        if (output->monitor.get()) return true;
    }
    return false;
}

void AudioEngine::setOutputFirstChannel(std::uint32_t outputId, int firstChannel) {
    // The pair starts on any device channel, like an input mapping: a device
    // that numbers its outputs 1, 2, 3, ... can host a pair on 3/4.
    const int snapped = juce::jmax(0, firstChannel);
    juce::String deviceName;
    juce::String label;
    {
        const juce::ScopedLock lock(stateLock);
        auto* output = findOutput(outputId);
        // findOutput also resolves buses; a bus id shares the id space but
        // owns no device, so only a physical output takes the pair.
        const bool physical =
            output != nullptr &&
            std::any_of(outputs.begin(), outputs.end(),
                        [outputId](const auto& o) { return o->id == outputId; });
        if (!physical || output->firstChannel == snapped) return;
        output->firstChannel = snapped;
        deviceName = output->outputDeviceName;
        label = output->name;
        bumpStructureRevision();
    }
    // The pair only takes effect on a live stream, so reopen this output
    // alone on the background opener. The clock is untouched unless this
    // output is the clock: the job reopens by device name and only promotes
    // on failure. A silent output just stores the pair for its next open.
    if (deviceName.isNotEmpty() && !isSilentDeviceName(deviceName) && !isOpeningDevices()) {
        ReloadableDevice device;
        device.label = label.isNotEmpty() ? label : juce::String("output ") + juce::String((int) outputId);
        device.deviceName = deviceName;
        device.stripId = outputId;
        device.isInput = false;
        reloadDeviceAsync(device);
    }
}

int AudioEngine::getOutputFirstChannel(std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& output : outputs) {
        if (output->id == outputId) return output->firstChannel;
    }
    return 0;
}

int AudioEngine::getOutputDeviceChannelCount(std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& output : outputs) {
        if (output->id == outputId && output->output != nullptr)
            return output->output->getNumDeviceOutputChannels();
    }
    return 0;
}

// The scene validator accepts only 12, 24 or 48 dB/oct. A slope of 36 once
// slipped out of the EQ window, which made every autosave fail validation and
// silently stopped all saving, and so did a node dragged below -15 dB. Keep the
// engine state legal instead of trusting every caller.
static void makeEqBandsLegal(std::vector<pluginrack::EqBand>& bands) {
    using namespace pluginrack;
    const auto within = [](float value, float low, float high, float otherwise) {
        return std::isfinite(value) ? juce::jlimit(low, high, value) : otherwise;
    };
    for (auto& band : bands) {
        band.slopeDbPerOct =
            band.slopeDbPerOct >= 36 ? 48 : (band.slopeDbPerOct >= 18 ? 24 : 12);
        band.freqHz = within(band.freqHz, kMinEqFreqHz, kMaxEqFreqHz, 1000.0f);
        band.gainDb = within(band.gainDb, kMinEqGainDb, kMaxEqGainDb, 0.0f);
        band.q = within(band.q, kMinEqQ, kMaxEqQ, 1.0f);
    }
}

void AudioEngine::setChannelEq(std::uint32_t channelId, const std::vector<pluginrack::EqBand>& bands) {
    // Message thread: stateLock serializes the band copy and the coefficient
    // rebuild against render()'s taps (mirrors core's EqState mutex). Bypass
    // state is kept, like core's setChannelEq.
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->eqBands = bands;
        makeEqBandsLegal(channel->eqBands);
        channel->eq.setBands(channel->eqBands);
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelEqBypassed(std::uint32_t channelId, bool bypassed) {
    // Live: no re-prepare needed. The reset under stateLock cannot race the
    // render tap, so re-enabling starts from clean filter state, like core.
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->eqBypassed = bypassed;
        if (bypassed) {
            channel->eq.reset();
        }
        // The EQ's delay line is part of the strip latency the plan caches.
        rebuildRenderPlan(*channel, currentSampleRate);
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelEqDelay(std::uint32_t channelId, float delayMs) {
    // Message thread: same lock as setChannelEq so the allocation the first
    // non-zero delay performs cannot race render()'s EQ tap.
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->eqDelayMs = delayMs;
        channel->eq.setDelayMs(delayMs);
        rebuildRenderPlan(*channel, currentSampleRate);
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelEqPhaseFlip(std::uint32_t channelId, bool flipped) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->eqPhaseFlip = flipped;
        channel->eq.setPhaseFlip(flipped);
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelColourHue(std::uint32_t channelId, float hueDegrees) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->colourHue = hueDegrees;
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelEqRtaOffset(std::uint32_t channelId, float offsetDb) {
    // Display only, but it is saved with the scene, so it follows the same
    // message-thread lock rule as the bands.
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->eqRtaOffsetDb = offsetDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelEqRtaWeighting(std::uint32_t channelId, int weighting) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->eqRtaWeighting = juce::jlimit(0, 2, weighting);
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelMultibandRtaOffset(std::uint32_t channelId, float offsetDb) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->multibandRtaOffsetDb = offsetDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelMultibandRtaWeighting(std::uint32_t channelId, int weighting) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->multibandRtaWeighting = juce::jlimit(0, 2, weighting);
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelDeEsserRtaOffset(std::uint32_t channelId, float offsetDb) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->deEsserRtaOffsetDb = offsetDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelDeEsserRtaWeighting(std::uint32_t channelId, int weighting) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->deEsserRtaWeighting = juce::jlimit(0, 2, weighting);
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelFeedbackSuppressorRtaOffset(std::uint32_t channelId, float offsetDb) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->feedbackSuppressorRtaOffsetDb = offsetDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setChannelFeedbackSuppressorRtaWeighting(std::uint32_t channelId, int weighting) {
    const juce::ScopedLock lock(stateLock);
    if (auto* channel = findChannel(channelId)) {
        channel->feedbackSuppressorRtaWeighting = juce::jlimit(0, 2, weighting);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputEq(std::uint32_t outputId,
                              const std::vector<pluginrack::EqBand>& bands) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->eqBands = bands;
        makeEqBandsLegal(output->eqBands);
        output->eq.setBands(output->eqBands);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputEqBypassed(std::uint32_t outputId, bool bypassed) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->eqBypassed = bypassed;
        if (bypassed) {
            output->eq.reset();
        }
        rebuildRenderPlan(*output, currentSampleRate);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputEqDelay(std::uint32_t outputId, float delayMs) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->eqDelayMs = delayMs;
        output->eq.setDelayMs(delayMs);
        rebuildRenderPlan(*output, currentSampleRate);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputEqPhaseFlip(std::uint32_t outputId, bool flipped) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->eqPhaseFlip = flipped;
        output->eq.setPhaseFlip(flipped);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputColourHue(std::uint32_t outputId, float hueDegrees) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->colourHue = hueDegrees;
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputEqRtaOffset(std::uint32_t outputId, float offsetDb) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->eqRtaOffsetDb = offsetDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputEqRtaWeighting(std::uint32_t outputId, int weighting) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->eqRtaWeighting = juce::jlimit(0, 2, weighting);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputMultibandRtaOffset(std::uint32_t outputId, float offsetDb) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->multibandRtaOffsetDb = offsetDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputMultibandRtaWeighting(std::uint32_t outputId, int weighting) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->multibandRtaWeighting = juce::jlimit(0, 2, weighting);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputDeEsserRtaOffset(std::uint32_t outputId, float offsetDb) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->deEsserRtaOffsetDb = offsetDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputDeEsserRtaWeighting(std::uint32_t outputId, int weighting) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->deEsserRtaWeighting = juce::jlimit(0, 2, weighting);
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputFeedbackSuppressorRtaOffset(std::uint32_t outputId, float offsetDb) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->feedbackSuppressorRtaOffsetDb = offsetDb;
        bumpStructureRevision();
    }
}

void AudioEngine::setOutputFeedbackSuppressorRtaWeighting(std::uint32_t outputId, int weighting) {
    const juce::ScopedLock lock(stateLock);
    if (auto* output = findOutput(outputId)) {
        output->feedbackSuppressorRtaWeighting = juce::jlimit(0, 2, weighting);
        bumpStructureRevision();
    }
}

namespace {
// A processor takes on any new settings but one: another transform size means
// building the denoiser anew.
template <typename Effect>
bool processorFits(const Effect&, const Effect&) { return true; }
bool processorFits(const pluginrack::SpectralDenoiserEffect& before,
                   const pluginrack::SpectralDenoiserEffect& after) {
    return pluginrack::spectralDenoiserFftSizeOrDefault(before.fftSize)
        == pluginrack::spectralDenoiserFftSizeOrDefault(after.fftSize);
}
} // namespace

// Gives a strip a new list of built-in effects of one kind. As many as before:
// only their settings change. Otherwise the ones that stay keep their processor,
// and with it their echo, their tail or their noise estimate. New ones are built
// before the lock is taken. That takes up to a millisecond, and a mixer that
// finds the lock taken for too long plays a block of silence.
template <typename Strip, typename Effect, typename Processor>
void AudioEngine::setStripEffects(Strip* (AudioEngine::*find)(std::uint32_t), std::uint32_t stripId,
                                  std::vector<Effect> Strip::*stored,
                                  std::vector<Processor> Strip::*running,
                                  const std::vector<Effect>& effects) {
    constexpr auto isNew = static_cast<std::size_t>(-1);
    // Holds the replaced processors in the end, to free them without the lock.
    std::vector<Processor> next;
    std::vector<std::size_t> from(effects.size(), isNew);
    double rate = 0.0;
    {
        const juce::ScopedLock lock(stateLock);
        auto* strip = (this->*find)(stripId);
        if (strip == nullptr) return;
        auto& processors = strip->*running;
        const auto& before = strip->*stored;
        bool anyNew = processors.size() != effects.size() || before.size() != effects.size();
        for (std::size_t i = 0; i < effects.size(); ++i) {
            for (std::size_t j = 0; j < juce::jmin(before.size(), processors.size()); ++j) {
                if (anyNew ? before[j].id == effects[i].id : j == i) from[i] = j;
            }
        }
        for (std::size_t i = 0; i < effects.size(); ++i) {
            if (from[i] == isNew || processorFits(before[from[i]], effects[i])) continue;
            from[i] = isNew;
            anyNew = true;
        }
        if (!anyNew) {
            strip->*stored = effects;
            for (std::size_t i = 0; i < effects.size(); ++i) processors[i].setEffect(effects[i]);
            // Bypass flags and look-ahead settings changed: the plan's step
            // indices and the strip latency billing must follow.
            rebuildRenderPlan(*strip, currentSampleRate);
            bumpStructureRevision();
            return;
        }
        rate = currentSampleRate;
    }
    next.resize(effects.size());
    const auto buildNew = [&] {
        for (std::size_t i = 0; i < effects.size(); ++i) {
            if (from[i] != isNew) continue;
            next[i].prepare(rate);
            next[i].setEffect(effects[i]);
        }
    };
    buildNew();

    const juce::ScopedLock lock(stateLock);
    auto* strip = (this->*find)(stripId);
    if (strip == nullptr) return;
    if (std::exchange(rate, currentSampleRate) != currentSampleRate) buildNew();
    auto& processors = strip->*running;
    for (std::size_t i = 0; i < effects.size(); ++i) {
        if (from[i] == isNew) continue;
        next[i] = std::move(processors[from[i]]);
        next[i].setEffect(effects[i]);
    }
    processors.swap(next);
    strip->*stored = effects;
    rebuildRenderPlan(*strip, currentSampleRate);
    bumpStructureRevision();
}

void AudioEngine::setChannelEffects(
    std::uint32_t channelId, const std::vector<pluginrack::DynamicsEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::effects, &Channel::effectProcessors, effects);
}
void AudioEngine::setOutputEffects(
    std::uint32_t outputId, const std::vector<pluginrack::DynamicsEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::effects, &Output::effectProcessors, effects);
}
void AudioEngine::setChannelMultiband(std::uint32_t channelId, const std::vector<pluginrack::MultibandEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::multibandEffects,
                    &Channel::multibandProcessors, effects);
}
void AudioEngine::setOutputMultiband(std::uint32_t outputId, const std::vector<pluginrack::MultibandEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::multibandEffects,
                    &Output::multibandProcessors, effects);
}
void AudioEngine::setChannelDeEssers(std::uint32_t channelId, const std::vector<pluginrack::DeEsserEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::deEsserEffects,
                    &Channel::deEsserProcessors, effects);
}
void AudioEngine::setOutputDeEssers(std::uint32_t outputId, const std::vector<pluginrack::DeEsserEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::deEsserEffects,
                    &Output::deEsserProcessors, effects);
}
void AudioEngine::setChannelLimiters(std::uint32_t channelId, const std::vector<pluginrack::LimiterEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::limiterEffects,
                    &Channel::limiterProcessors, effects);
}
void AudioEngine::setOutputLimiters(std::uint32_t outputId, const std::vector<pluginrack::LimiterEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::limiterEffects,
                    &Output::limiterProcessors, effects);
}
void AudioEngine::setChannelFeedbackSuppressors(std::uint32_t channelId, const std::vector<pluginrack::FeedbackSuppressorEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::feedbackSuppressorEffects,
                    &Channel::feedbackSuppressorProcessors, effects);
}
void AudioEngine::setOutputFeedbackSuppressors(std::uint32_t outputId, const std::vector<pluginrack::FeedbackSuppressorEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::feedbackSuppressorEffects,
                    &Output::feedbackSuppressorProcessors, effects);
}
void AudioEngine::setChannelSpectralDenoisers(std::uint32_t channelId, const std::vector<pluginrack::SpectralDenoiserEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::spectralDenoiserEffects,
                    &Channel::spectralDenoiserProcessors, effects);
}
void AudioEngine::setOutputSpectralDenoisers(std::uint32_t outputId, const std::vector<pluginrack::SpectralDenoiserEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::spectralDenoiserEffects,
                    &Output::spectralDenoiserProcessors, effects);
}
void AudioEngine::endDenoiserListen(std::uint32_t stripId, bool isOutput) {
    const auto end = [&](auto* strip, auto setEffects) {
        if (strip == nullptr) return;
        auto effects = strip->spectralDenoiserEffects;
        bool listening = false;
        for (auto& effect : effects) listening |= std::exchange(effect.listen, false);
        if (listening) (this->*setEffects)(stripId, effects);
    };
    if (isOutput) end(findOutput(stripId), &AudioEngine::setOutputSpectralDenoisers);
    else end(findChannel(stripId), &AudioEngine::setChannelSpectralDenoisers);
}
void AudioEngine::setChannelGenerators(std::uint32_t channelId, const std::vector<pluginrack::GeneratorEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::generatorEffects,
                    &Channel::generatorProcessors, effects);
}
void AudioEngine::setOutputGenerators(std::uint32_t outputId, const std::vector<pluginrack::GeneratorEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::generatorEffects,
                    &Output::generatorProcessors, effects);
}

void AudioEngine::setChannelSaturations(std::uint32_t channelId, const std::vector<pluginrack::SaturationEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::saturationEffects,
                    &Channel::saturationProcessors, effects);
}
void AudioEngine::setOutputSaturations(std::uint32_t outputId, const std::vector<pluginrack::SaturationEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::saturationEffects,
                    &Output::saturationProcessors, effects);
}

void AudioEngine::setChannelReverbs(std::uint32_t channelId, const std::vector<pluginrack::ReverbEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::reverbEffects,
                    &Channel::reverbProcessors, effects);
}
void AudioEngine::setOutputReverbs(std::uint32_t outputId, const std::vector<pluginrack::ReverbEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::reverbEffects,
                    &Output::reverbProcessors, effects);
}

namespace {
template <typename Effects, typename Processors>
std::size_t denoiserIndex(const Effects& effects, const Processors& processors, std::uint32_t effectId) {
    const std::size_t count = std::min(effects.size(), processors.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (effects[i].id == effectId) return i;
    }
    return count;
}
} // namespace

void AudioEngine::setChannelDelays(std::uint32_t channelId, const std::vector<pluginrack::DelayEffect>& effects) {
    setStripEffects(&AudioEngine::findChannel, channelId, &Channel::delayEffects,
                    &Channel::delayProcessors, effects);
}
void AudioEngine::setOutputDelays(std::uint32_t outputId, const std::vector<pluginrack::DelayEffect>& effects) {
    setStripEffects(&AudioEngine::findOutput, outputId, &Output::delayEffects,
                    &Output::delayProcessors, effects);
}

void AudioEngine::startChannelDenoiserLearn(std::uint32_t channelId, std::uint32_t effectId) {
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return;
    const auto index = denoiserIndex(channel->spectralDenoiserEffects,
                                     channel->spectralDenoiserProcessors, effectId);
    if (index < channel->spectralDenoiserProcessors.size())
        channel->spectralDenoiserProcessors[index].startLearning();
}
void AudioEngine::startOutputDenoiserLearn(std::uint32_t outputId, std::uint32_t effectId) {
    const juce::ScopedLock lock(stateLock);
    auto* output = findOutput(outputId);
    if (output == nullptr) return;
    const auto index = denoiserIndex(output->spectralDenoiserEffects,
                                     output->spectralDenoiserProcessors, effectId);
    if (index < output->spectralDenoiserProcessors.size())
        output->spectralDenoiserProcessors[index].startLearning();
}
float AudioEngine::getChannelDenoiserLearnProgress(std::uint32_t channelId, std::uint32_t effectId) {
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return 0.0f;
    const auto index = denoiserIndex(channel->spectralDenoiserEffects,
                                     channel->spectralDenoiserProcessors, effectId);
    return index < channel->spectralDenoiserProcessors.size()
        ? channel->spectralDenoiserProcessors[index].learnProgress() : 0.0f;
}
float AudioEngine::getOutputDenoiserLearnProgress(std::uint32_t outputId, std::uint32_t effectId) {
    const juce::ScopedLock lock(stateLock);
    auto* output = findOutput(outputId);
    if (output == nullptr) return 0.0f;
    const auto index = denoiserIndex(output->spectralDenoiserEffects,
                                     output->spectralDenoiserProcessors, effectId);
    return index < output->spectralDenoiserProcessors.size()
        ? output->spectralDenoiserProcessors[index].learnProgress() : 0.0f;
}
bool AudioEngine::takeChannelDenoiserLearnedProfile(std::uint32_t channelId, std::uint32_t effectId,
                                                    std::vector<float>& profile, double& sampleRate) {
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return false;
    const auto index = denoiserIndex(channel->spectralDenoiserEffects,
                                     channel->spectralDenoiserProcessors, effectId);
    return index < channel->spectralDenoiserProcessors.size()
        && channel->spectralDenoiserProcessors[index].takeLearnedProfile(profile, sampleRate);
}
bool AudioEngine::takeOutputDenoiserLearnedProfile(std::uint32_t outputId, std::uint32_t effectId,
                                                   std::vector<float>& profile, double& sampleRate) {
    const juce::ScopedLock lock(stateLock);
    auto* output = findOutput(outputId);
    if (output == nullptr) return false;
    const auto index = denoiserIndex(output->spectralDenoiserEffects,
                                     output->spectralDenoiserProcessors, effectId);
    return index < output->spectralDenoiserProcessors.size()
        && output->spectralDenoiserProcessors[index].takeLearnedProfile(profile, sampleRate);
}

std::array<float, pluginrack::kSpectralDenoiserTrimBandCount>
AudioEngine::getChannelDenoiserBandReduction(std::uint32_t channelId, std::uint32_t effectId) {
    std::array<float, pluginrack::kSpectralDenoiserTrimBandCount> bands{};
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return bands;
    const auto index = denoiserIndex(channel->spectralDenoiserEffects,
                                     channel->spectralDenoiserProcessors, effectId);
    if (index >= channel->spectralDenoiserProcessors.size()) return bands;
    for (int band = 0; band < pluginrack::kSpectralDenoiserTrimBandCount; ++band) {
        bands[static_cast<std::size_t>(band)] =
            channel->spectralDenoiserProcessors[index].bandReductionDb(band);
    }
    return bands;
}

std::array<float, pluginrack::kSpectralDenoiserTrimBandCount>
AudioEngine::getOutputDenoiserBandReduction(std::uint32_t outputId, std::uint32_t effectId) {
    std::array<float, pluginrack::kSpectralDenoiserTrimBandCount> bands{};
    const juce::ScopedLock lock(stateLock);
    auto* output = findOutput(outputId);
    if (output == nullptr) return bands;
    const auto index = denoiserIndex(output->spectralDenoiserEffects,
                                     output->spectralDenoiserProcessors, effectId);
    if (index >= output->spectralDenoiserProcessors.size()) return bands;
    for (int band = 0; band < pluginrack::kSpectralDenoiserTrimBandCount; ++band) {
        bands[static_cast<std::size_t>(band)] =
            output->spectralDenoiserProcessors[index].bandReductionDb(band);
    }
    return bands;
}

float AudioEngine::getSendGain(std::uint32_t channelId, std::uint32_t outputId) const {
    for (const auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            return route->sendGainDbL.get();
        }
    }
    return kSendOffDb;
}

float AudioEngine::getSendGainL(std::uint32_t channelId, std::uint32_t outputId) const {
    for (const auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            return route->sendGainDbL.get();
        }
    }
    return kSendOffDb;
}

float AudioEngine::getSendGainR(std::uint32_t channelId, std::uint32_t outputId) const {
    for (const auto& route : routes) {
        if (route->channelId == channelId && route->outputId == outputId) {
            return route->sendGainDbR.get();
        }
    }
    return kSendOffDb;
}

const std::vector<std::unique_ptr<AudioEngine::Channel>>& AudioEngine::getChannels() const {
    return channels;
}

double AudioEngine::getSampleRate() const {
    const juce::ScopedLock lock(stateLock);
    return currentSampleRate;
}

const std::vector<std::unique_ptr<AudioEngine::Output>>& AudioEngine::getOutputs() const {
    return outputs;
}

const std::vector<std::unique_ptr<AudioEngine::Bus>>& AudioEngine::getBuses() const {
    return buses;
}

const std::vector<std::unique_ptr<AudioEngine::BusSend>>& AudioEngine::getBusSends() const {
    return busSends;
}

const std::vector<std::unique_ptr<AudioEngine::BusRoute>>& AudioEngine::getBusRoutes() const {
    return busRoutes;
}

const std::vector<std::unique_ptr<AudioEngine::BusBusSend>>& AudioEngine::getBusBusSends() const {
    return busBusSends;
}

float AudioEngine::getSideChainKeyPeak(std::uint32_t ownerId, std::uint32_t insertId,
                                       bool isOutput) const {
    const juce::ScopedLock lock(stateLock);
    const auto findPeak = [insertId](const std::vector<std::unique_ptr<InsertSlot>>& inserts) -> float {
        for (const auto& insert : inserts) {
            if (insert != nullptr && insert->id == insertId) return insert->sideChainKeyPeak.get();
        }
        return 0.0f;
    };
    if (isOutput) {
        for (const auto& output : outputs) {
            if (output != nullptr && output->id == ownerId) return findPeak(output->inserts);
        }
        for (const auto& bus : buses) {
            if (bus != nullptr && bus->id == ownerId) return findPeak(bus->inserts);
        }
    } else {
        for (const auto& channel : channels) {
            if (channel != nullptr && channel->id == ownerId) return findPeak(channel->inserts);
        }
    }
    return 0.0f;
}

const std::vector<std::unique_ptr<AudioEngine::Route>>& AudioEngine::getRoutes() const {
    return routes;
}

void AudioEngine::captureScenePluginStates(pluginrack::Scene scene,
                                           std::function<void(pluginrack::Scene)> onDone) {
    struct Target {
        int kind = 0; // 0 channel, 1 output, 2 bus
        std::size_t sceneStrip = 0;
        std::size_t sceneInsert = 0;
        std::uint32_t stripId = 0;
        std::uint32_t insertId = 0;
    };
    struct CaptureState {
        pluginrack::Scene scene;
        std::vector<Target> targets;
        std::size_t index = 0;
        std::function<void(pluginrack::Scene)> done;
        std::function<void()> step;
    };

    auto state = std::make_shared<CaptureState>();
    state->scene = std::move(scene);
    state->done = std::move(onDone);
    {
        const juce::ScopedLock lock(stateLock);
        const auto collect = [&](int kind, const auto& strips, std::size_t sceneCount) {
            for (std::size_t s = 0; s < strips.size() && s < sceneCount; ++s) {
                const auto& inserts = strips[s]->inserts;
                for (std::size_t i = 0; i < inserts.size(); ++i) {
                    if (inserts[i] == nullptr || inserts[i]->pluginPath.isEmpty()) continue;
                    state->targets.push_back({kind, s, i, strips[s]->id, inserts[i]->id});
                }
            }
        };
        collect(0, channels, state->scene.channels.size());
        collect(1, outputs, state->scene.outputs.size());
        collect(2, buses, state->scene.buses.size());
    }

    // The state object owns the step function and the step function holds the
    // state while it runs. The cycle is broken after the final insert, so a
    // save does not leak its scene or callbacks.
    state->step = [this, state] {
        if (state->index >= state->targets.size()) {
            auto done = std::move(state->done);
            auto finished = std::move(state->scene);
            state->scene = {};
            state->targets.clear();
            juce::MessageManager::callAsync([state] { state->step = nullptr; });
            if (done) done(std::move(finished));
            return;
        }
        const auto target = state->targets[state->index];
        AudioEngine::InsertSlot* slot = nullptr;
        {
            const juce::ScopedLock lock(stateLock);
            const auto findInsert = [&](auto& strips) {
                const auto strip = std::find_if(
                    strips.begin(), strips.end(), [&](const auto& candidate) {
                        return candidate != nullptr && candidate->id == target.stripId;
                    });
                if (strip == strips.end()) return;
                const auto insert = std::find_if(
                    (*strip)->inserts.begin(), (*strip)->inserts.end(),
                    [&](const auto& candidate) {
                        return candidate != nullptr && candidate->id == target.insertId;
                    });
                if (insert != (*strip)->inserts.end()) slot = insert->get();
            };
            if (target.kind == 0) findInsert(channels);
            else if (target.kind == 1) findInsert(outputs);
            else findInsert(buses);
        }
        if (slot != nullptr) {
            // Manual saves take the same bounded capture as makeScene, so a
            // timed-out child is marked stale instead of its fallback blob
            // being written as a fresh state. A plugin that failed to load has
            // nobody to ask: it keeps the state its scene came with.
            const bool live =
                slot->pluginHost.hasPlugin() || slot->pluginHost.childHostEnabled();
            const auto captured =
                live ? slot->pluginHost.captureState()
                     : PluginHost::StateCapture{slot->savedPluginState, false, false, 0};
            const auto store = [&](auto& strips) {
                if (target.sceneStrip >= strips.size()) return;
                auto& strip = strips[target.sceneStrip];
                if (target.sceneInsert >= strip.inserts.size()) return;
                auto& saved = strip.inserts[target.sceneInsert];
                saved.pluginState =
                    captured.unavailable ? std::string{} : captured.base64.toStdString();
                saved.pluginStateStale = captured.stale;
                saved.pluginStateUnavailable = captured.unavailable;
                saved.pluginStateCapturedAtMs = captured.capturedAtMs;
            };
            if (target.kind == 0) store(state->scene.channels);
            else if (target.kind == 1) store(state->scene.outputs);
            else store(state->scene.buses);
        }
        ++state->index;
        juce::MessageManager::callAsync([state] { state->step(); });
    };
    juce::MessageManager::callAsync([state] { state->step(); });
}

std::uint64_t AudioEngine::getPluginEditRevision() const {
    // stateLock keeps the live insert list stable while the atomics are read.
    const juce::ScopedLock lock(stateLock);
    std::uint64_t revision = 0;
    for (const auto& channel : channels)
        for (const auto& insert : channel->inserts)
            revision += insert->pluginHost.getParameterRevision();
    for (const auto& output : outputs)
        for (const auto& insert : output->inserts)
            revision += insert->pluginHost.getParameterRevision();
    // Buses host inserts too; leaving them out made the autosave trigger blind
    // to edits on bus plugins.
    for (const auto& bus : buses)
        for (const auto& insert : bus->inserts)
            revision += insert->pluginHost.getParameterRevision();
    return revision;
}

juce::String AudioEngine::prepareSceneRestore(const pluginrack::Scene& scene, bool openDevicesNow,
                                              bool reuseUnchangedStrips,
                                              const pluginrack::Scene* liveSceneIn) {
    if (isOpeningDevices()) {
        return "Audio devices are still starting up. Please try again in a moment.";
    }
    restoreJob_ = std::make_unique<SceneRestoreJob>();
    // A recall builds a shadow only for strips whose structure or values
    // differ. Everything else keeps its live plugin instances and tails; the
    // commit moves those strips into the new graph instead of destroying them.
    pluginrack::Scene liveScene;
    if (reuseUnchangedStrips)
        liveScene = liveSceneIn != nullptr ? *liveSceneIn : makeScene(true);
    const auto sameForReuse = [](const auto& saved, const auto& live) { return saved == live; };
    auto& job = *restoreJob_;
    job.openDevicesNow = openDevicesNow;
    // Tuning first: the stream open below must already use the saved buffer
    // sizes and modes. Scenes written before schema 4 carry no tuning block,
    // and loading one leaves the live settings alone.
    if (scene.audio.has_value()) {
        applySettingsValues(*scene.audio);
        setWatchedDevices(scene.audio->watchedDevices);
    }
    double sampleRate;
    int bufferSize;
    std::map<std::uint32_t, juce::String> savedInputDevices;
    std::map<std::uint32_t, juce::String> savedOutputDevices;
    {
        const juce::ScopedLock lock(stateLock);
        // A restore can run before the clock device has reported its format
        // (startup restores the last scene). Preparing a VST3 at 0 Hz / 0
        // frames leaves it with zero-length internal buffers and the first
        // real processBlock faults inside the plugin; fall back to the scene's
        // saved format, then to a sane default.
        sampleRate = currentSampleRate > 0.0
                         ? currentSampleRate
                         : (scene.sampleRate > 0.0 ? scene.sampleRate : 48000.0);
        bufferSize = currentBufferSize > 0 ? currentBufferSize : 512;
        // A live scene load can happen while the engine is already rendering
        // at the device block; never prepare below the render ceiling.
        bufferSize = juce::jmax(bufferSize, maxBlockFrames_);
        for (const auto& c : channels) savedInputDevices[c->id] = c->inputDeviceName;
        for (const auto& o : outputs) savedOutputDevices[o->id] = o->outputDeviceName;
    }

    auto& restoredChannels = job.channels;
    auto& restoredOutputs = job.outputs;
    auto& restoredRoutes = job.routes;
    auto& restoredChannelIds = job.channelIds;
    auto& restoredOutputIds = job.outputIds;
    // Highest ids seen while building: applied to the next-id counters under
    // stateLock together with the vector swap below, so the counters and
    // the strips they number advance as one committed step.
    auto& maxInsertId = job.maxInsertId;
    auto& maxChannelId = job.maxChannelId;
    auto& maxOutputId = job.maxOutputId;
    job.sampleRate = sampleRate;
    job.bufferSize = bufferSize;
    listenSolo_.store(scene.soloMode == pluginrack::SoloMode::Listen);
    listenAfterFader_.store(scene.listenAfterFader);

    for (const auto& savedChannel : scene.channels) {
        if (reuseUnchangedStrips) {
            const auto live = std::find_if(
                liveScene.channels.begin(), liveScene.channels.end(),
                [&](const pluginrack::Channel& candidate) {
                    return candidate.id == savedChannel.id;
                });
            if (live != liveScene.channels.end() && sameForReuse(savedChannel, *live)) {
                // Null marks a strip the commit inherits from the live rig.
                juce::Logger::writeToLog("scene: reusing channel "
                                         + juce::String(savedChannel.name.c_str()));
                restoredChannelIds.push_back(savedChannel.id);
                restoredChannels.push_back(nullptr);
                maxChannelId = juce::jmax(maxChannelId, savedChannel.id + 1);
                continue;
            }
        }
        auto channel = std::make_unique<Channel>();
        channel->id = savedChannel.id;
        channel->name = savedChannel.name;
        channel->recordName = juce::String(savedChannel.recordName);
        channel->gainDb = savedChannel.gainDb;
        channel->trimDb = savedChannel.trimDb;
        channel->pan = savedChannel.pan;
        channel->muted = savedChannel.muted;
        channel->soloed = savedChannel.soloed;
        channel->sourceKind = savedChannel.sourceKind;
        channel->sourceDeviceId = savedChannel.sourceDeviceId;
        // The player itself is opened after the commit (refreshPlaybackSources),
        // never inside the restore: a missing file must not block the load.
        channel->playbackFile = savedChannel.playbackFile;
        channel->playbackLoop = savedChannel.playbackLoop;
        channel->layout = savedChannel.layout;
        channel->inputChannels = savedChannel.inputChannels;
        if (channel->inputChannels.empty()) {
            channel->inputChannels = channel->layout == pluginrack::ChannelLayout::Mono
                                        ? std::vector<int>{0}
                                        : std::vector<int>{0, 1};
        }
        channel->buffer.setSize(2, bufferSize);
        channel->buffer.clear();
        channel->preInsertTap.setSize(2, bufferSize);
        channel->preInsertTap.clear();
        channel->postFaderTap.setSize(2, bufferSize);
        channel->postFaderTap.clear();
        // EQ bands are scene state; rebuild coefficients here on the message
        // thread before the strip goes live (never in render). The delay line
        // is sized here for the same reason.
        channel->eqBands = savedChannel.eqBands;
        channel->eqDelayMs = savedChannel.eqDelayMs;
        // Old scenes carry no hue: assign one now so every strip has colour.
        if (savedChannel.colourHue > 0.0f) {
            channel->colourHue = savedChannel.colourHue;
        } else {
            juce::Random rng(juce::Time::currentTimeMillis()
                             ^ static_cast<juce::int64>(channel->id * 747796405u));
            channel->colourHue = theme::randomStripHue(rng);
        }
        channel->eqPhaseFlip = savedChannel.eqPhaseFlip;
        channel->eqRtaOffsetDb = savedChannel.eqRtaOffsetDb;
        channel->eqRtaWeighting = savedChannel.eqRtaWeighting;
        channel->multibandRtaOffsetDb = savedChannel.multibandRtaOffsetDb;
        channel->multibandRtaWeighting = savedChannel.multibandRtaWeighting;
        channel->deEsserRtaOffsetDb = savedChannel.deEsserRtaOffsetDb;
        channel->deEsserRtaWeighting = savedChannel.deEsserRtaWeighting;
        channel->feedbackSuppressorRtaOffsetDb = savedChannel.feedbackSuppressorRtaOffsetDb;
        channel->feedbackSuppressorRtaWeighting = savedChannel.feedbackSuppressorRtaWeighting;
        channel->eqBypassed = !savedChannel.eqEnabled;
        channel->eq.prepare(sampleRate);
        channel->eq.setBands(channel->eqBands);
        channel->eq.setDelayMs(channel->eqDelayMs);
        channel->eq.setPhaseFlip(channel->eqPhaseFlip.get());
        channel->effects = savedChannel.effects;
        channel->multibandEffects = savedChannel.multibandEffects;
        channel->deEsserEffects = savedChannel.deEsserEffects;
        channel->limiterEffects = savedChannel.limiterEffects;
        channel->feedbackSuppressorEffects = savedChannel.feedbackSuppressorEffects;
        channel->spectralDenoiserEffects = savedChannel.spectralDenoiserEffects;
        channel->generatorEffects = savedChannel.generatorEffects;
        channel->saturationEffects = savedChannel.saturationEffects;
        channel->reverbEffects = savedChannel.reverbEffects;
        channel->delayEffects = savedChannel.delayEffects;
        for (const auto& e : channel->multibandEffects) { pluginrack::MultibandProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->multibandProcessors.push_back(std::move(pr)); }
        for (const auto& e : channel->deEsserEffects) { pluginrack::DeEsserProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->deEsserProcessors.push_back(std::move(pr)); }
        for (const auto& e : channel->limiterEffects) { pluginrack::LimiterProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->limiterProcessors.push_back(std::move(pr)); }
        for (const auto& e : channel->feedbackSuppressorEffects) { pluginrack::FeedbackSuppressorProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->feedbackSuppressorProcessors.push_back(std::move(pr)); }
        for (const auto& e : channel->spectralDenoiserEffects) { pluginrack::SpectralDenoiserProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->spectralDenoiserProcessors.push_back(std::move(pr)); }
        for (const auto& e : channel->generatorEffects) { pluginrack::GeneratorProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->generatorProcessors.push_back(std::move(pr)); }
        for (const auto& e : channel->saturationEffects) { pluginrack::SaturationProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->saturationProcessors.push_back(std::move(pr)); }
        for (const auto& e : channel->reverbEffects) { pluginrack::ReverbProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->reverbProcessors.push_back(std::move(pr)); }
        for (const auto& e : channel->delayEffects) { pluginrack::DelayProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); channel->delayProcessors.push_back(std::move(pr)); }
        // An empty saved chain is a real empty state (no effects loaded).
        // Scenes without per-strip ordering predate this field; their rows are
        // the only thing that can run an effect now, so an unchained effect
        // stays dormant - its settings survive, re-adding the row brings it
        // back - instead of being synthesised into the chain behind the UI.
        channel->chain = savedChannel.chain;
        // A row whose effect is missing would be a card that runs nothing and
        // bills no latency (the lastscene files show a denoiser row with an
        // empty denoiser list); make the row resolve before the processors
        // below are built for these effects.
        if (audioengine_detail::healDanglingChainRows(*channel))
            audioengine_detail::prepareStripProcessors(*channel, currentSampleRate);
        channel->effectProcessors.clear();
        channel->effectProcessors.reserve(channel->effects.size());
        for (const auto& effect : channel->effects) {
            pluginrack::DynamicsProcessor processor;
            processor.prepare(sampleRate);
            processor.setEffect(effect);
            channel->effectProcessors.push_back(std::move(processor));
        }
        for (const auto& savedInsert : savedChannel.inserts) {
            auto insert = std::make_unique<InsertSlot>();
            insert->id = savedInsert.id;
            insert->pluginPath = savedInsert.pluginPath;
            insert->pluginName = savedInsert.pluginName;
            insert->pluginUniqueId = savedInsert.pluginUniqueId;
            insert->bypassed = savedInsert.bypassed;
            insert->sideChainSource = savedInsert.sideChainSource;
            insert->sideChainSourceId = savedInsert.sideChainSourceId;
            insert->sideChainTap = savedInsert.sideChainTap;
            insert->sideChainGainDb = savedInsert.sideChainGainDb;
            insert->sideChainBuffer.setSize(2, bufferSize);
            insert->sideChainBuffer.clear();
            // Keep the blob until a live instance can speak for itself. If the
            // plugin is missing, a later save writes this back instead of an
            // empty state that would erase the user's settings for good.
            insert->savedPluginState = juce::String(savedInsert.pluginState);
            insert->crashLabel = audioengine_detail::makeCrashLabel(channel->name, insert->id, insert->pluginName,
                                                insert->pluginPath);
            insert->pluginHost.prepareToPlay(sampleRate, bufferSize);
            // Instantiation is staged: the timer loads one insert per turn, so
            // a slow plugin stalls one short turn instead of the whole restore.
            // Safe mode keeps the slot and blob without queuing any plugin load.
            if (safeMode::allowsPluginLoad())
                job.pending.push_back({insert.get(), channel->name,
                                       juce::String(savedInsert.pluginState),
                                       savedInsert.pluginUniqueId});
            maxInsertId = juce::jmax(maxInsertId, insert->id + 1);
            channel->inserts.push_back(std::move(insert));
            if (std::none_of(channel->chain.begin(), channel->chain.end(),
                             [id = savedInsert.id](const auto& item) {
                                 return item.type == pluginrack::ChainItemType::Insert &&
                                        item.id == id;
                             })) {
                channel->chain.push_back({pluginrack::ChainItemType::Insert, savedInsert.id});
            }
        }
        maxChannelId = juce::jmax(maxChannelId, channel->id + 1);
        restoredChannelIds.push_back(channel->id);
        restoredChannels.push_back(std::move(channel));
    }
    for (const auto& savedOutput : scene.outputs) {
        if (reuseUnchangedStrips) {
            const auto live = std::find_if(
                liveScene.outputs.begin(), liveScene.outputs.end(),
                [&](const pluginrack::Output& candidate) {
                    return candidate.id == savedOutput.id;
                });
            if (live != liveScene.outputs.end() && sameForReuse(savedOutput, *live)) {
                juce::Logger::writeToLog("scene: reusing output "
                                         + juce::String(savedOutput.name.c_str()));
                restoredOutputIds.push_back(savedOutput.id);
                restoredOutputs.push_back(nullptr);
                maxOutputId = juce::jmax(maxOutputId, savedOutput.id + 1);
                continue;
            }
        }
        auto output = std::make_unique<Output>();
        output->id = savedOutput.id;
        output->name = savedOutput.name;
        output->recordName = juce::String(savedOutput.recordName);
        output->layout = savedOutput.layout;
        output->flipped = savedOutput.flipped;
        output->monitor = savedOutput.monitor;
        output->firstChannel = savedOutput.firstChannel;
        output->gainDb = savedOutput.gainDb;
        output->muted = savedOutput.muted;
        output->buffer.setSize(2, bufferSize);
        output->buffer.clear();
        output->preInsertTap.setSize(2, bufferSize);
        output->preInsertTap.clear();
        output->postFaderTap.setSize(2, bufferSize);
        output->postFaderTap.clear();
        output->eqBands = savedOutput.eqBands;
        output->eqDelayMs = savedOutput.eqDelayMs;
        if (savedOutput.colourHue > 0.0f) {
            output->colourHue = savedOutput.colourHue;
        } else {
            juce::Random rng(juce::Time::currentTimeMillis()
                             ^ static_cast<juce::int64>(output->id * 2891336453u));
            output->colourHue = theme::randomStripHue(rng);
        }
        output->eqPhaseFlip = savedOutput.eqPhaseFlip;
        output->eqRtaOffsetDb = savedOutput.eqRtaOffsetDb;
        output->eqRtaWeighting = savedOutput.eqRtaWeighting;
        output->multibandRtaOffsetDb = savedOutput.multibandRtaOffsetDb;
        output->multibandRtaWeighting = savedOutput.multibandRtaWeighting;
        output->deEsserRtaOffsetDb = savedOutput.deEsserRtaOffsetDb;
        output->deEsserRtaWeighting = savedOutput.deEsserRtaWeighting;
        output->feedbackSuppressorRtaOffsetDb = savedOutput.feedbackSuppressorRtaOffsetDb;
        output->feedbackSuppressorRtaWeighting = savedOutput.feedbackSuppressorRtaWeighting;
        output->eqBypassed = !savedOutput.eqEnabled;
        output->eq.prepare(sampleRate);
        output->eq.setBands(output->eqBands);
        output->eq.setDelayMs(output->eqDelayMs);
        output->eq.setPhaseFlip(output->eqPhaseFlip.get());
        output->effects = savedOutput.effects;
        output->multibandEffects = savedOutput.multibandEffects;
        output->deEsserEffects = savedOutput.deEsserEffects;
        output->limiterEffects = savedOutput.limiterEffects;
        output->feedbackSuppressorEffects = savedOutput.feedbackSuppressorEffects;
        output->spectralDenoiserEffects = savedOutput.spectralDenoiserEffects;
        output->generatorEffects = savedOutput.generatorEffects;
        output->saturationEffects = savedOutput.saturationEffects;
        output->reverbEffects = savedOutput.reverbEffects;
        output->delayEffects = savedOutput.delayEffects;
        for (const auto& e : output->multibandEffects) { pluginrack::MultibandProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->multibandProcessors.push_back(std::move(pr)); }
        for (const auto& e : output->deEsserEffects) { pluginrack::DeEsserProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->deEsserProcessors.push_back(std::move(pr)); }
        for (const auto& e : output->limiterEffects) { pluginrack::LimiterProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->limiterProcessors.push_back(std::move(pr)); }
        for (const auto& e : output->feedbackSuppressorEffects) { pluginrack::FeedbackSuppressorProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->feedbackSuppressorProcessors.push_back(std::move(pr)); }
        for (const auto& e : output->spectralDenoiserEffects) { pluginrack::SpectralDenoiserProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->spectralDenoiserProcessors.push_back(std::move(pr)); }
        for (const auto& e : output->generatorEffects) { pluginrack::GeneratorProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->generatorProcessors.push_back(std::move(pr)); }
        for (const auto& e : output->saturationEffects) { pluginrack::SaturationProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->saturationProcessors.push_back(std::move(pr)); }
        for (const auto& e : output->reverbEffects) { pluginrack::ReverbProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->reverbProcessors.push_back(std::move(pr)); }
        for (const auto& e : output->delayEffects) { pluginrack::DelayProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); output->delayProcessors.push_back(std::move(pr)); }
        output->chain = savedOutput.chain;
        if (audioengine_detail::healDanglingChainRows(*output))
            audioengine_detail::prepareStripProcessors(*output, currentSampleRate);
        output->effectProcessors.clear();
        output->effectProcessors.reserve(output->effects.size());
        for (const auto& effect : output->effects) {
            pluginrack::DynamicsProcessor processor;
            processor.prepare(sampleRate);
            processor.setEffect(effect);
            output->effectProcessors.push_back(std::move(processor));
        }
        for (const auto& savedInsert : savedOutput.inserts) {
            auto insert = std::make_unique<InsertSlot>();
            insert->id = savedInsert.id;
            insert->pluginPath = savedInsert.pluginPath;
            insert->pluginName = savedInsert.pluginName;
            insert->pluginUniqueId = savedInsert.pluginUniqueId;
            insert->bypassed = savedInsert.bypassed;
            insert->sideChainSource = savedInsert.sideChainSource;
            insert->sideChainSourceId = savedInsert.sideChainSourceId;
            insert->sideChainTap = savedInsert.sideChainTap;
            insert->sideChainGainDb = savedInsert.sideChainGainDb;
            insert->sideChainBuffer.setSize(2, bufferSize);
            insert->sideChainBuffer.clear();
            // Same rule as channels: hold the saved blob while the plugin is
            // not loaded, so a save cannot blank it.
            insert->savedPluginState = juce::String(savedInsert.pluginState);
            insert->crashLabel = audioengine_detail::makeCrashLabel(output->name, insert->id, insert->pluginName,
                                                insert->pluginPath);
            insert->pluginHost.prepareToPlay(sampleRate, bufferSize);
            // Instantiation is staged: the timer loads one insert per turn, so
            // a slow plugin stalls one short turn instead of the whole restore.
            if (safeMode::allowsPluginLoad())
                job.pending.push_back({insert.get(), output->name,
                                       juce::String(savedInsert.pluginState),
                                       savedInsert.pluginUniqueId});
            maxInsertId = juce::jmax(maxInsertId, insert->id + 1);
            output->inserts.push_back(std::move(insert));
            if (std::none_of(output->chain.begin(), output->chain.end(),
                             [id = savedInsert.id](const auto& item) {
                                 return item.type == pluginrack::ChainItemType::Insert &&
                                        item.id == id;
                             })) {
                output->chain.push_back({pluginrack::ChainItemType::Insert, savedInsert.id});
            }
        }
        maxOutputId = juce::jmax(maxOutputId, output->id + 1);
        restoredOutputIds.push_back(output->id);
        restoredOutputs.push_back(std::move(output));
    }
    for (const auto& savedRoute : scene.routes) {
        auto route = std::make_unique<Route>();
        route->channelId = savedRoute.channelId;
        route->outputId = savedRoute.outputId;
        route->sendGainDbL = savedRoute.sendGainDb;
        route->sendGainDbR = savedRoute.sendGainDbR.value_or(savedRoute.sendGainDb);
        route->tap = savedRoute.tap;
        route->destTap = savedRoute.destTap;
        restoredRoutes.push_back(std::move(route));
    }
    auto& restoredBusIds = job.busIds;
    for (const auto& savedBus : scene.buses) {
        auto bus = std::make_unique<Bus>();
        bus->id = savedBus.id;
        bus->name = savedBus.name;
        bus->recordName = juce::String(savedBus.recordName);
        bus->layout = savedBus.layout;
        bus->gainDb = savedBus.gainDb;
        bus->trimDb = savedBus.trimDb;
        bus->muted = savedBus.muted;
        bus->buffer.setSize(2, bufferSize);
        bus->buffer.clear();
        bus->preInsertTap.setSize(2, bufferSize);
        bus->preInsertTap.clear();
        bus->postFaderTap.setSize(2, bufferSize);
        bus->postFaderTap.clear();
        bus->eqBands = savedBus.eqBands;
        bus->eqDelayMs = savedBus.eqDelayMs;
        if (savedBus.colourHue > 0.0f) {
            bus->colourHue = savedBus.colourHue;
        } else {
            juce::Random rng(juce::Time::currentTimeMillis()
                             ^ static_cast<juce::int64>(bus->id * 2891336453u));
            bus->colourHue = theme::randomStripHue(rng);
        }
        bus->eqPhaseFlip = savedBus.eqPhaseFlip;
        bus->eqRtaOffsetDb = savedBus.eqRtaOffsetDb;
        bus->eqRtaWeighting = savedBus.eqRtaWeighting;
        bus->multibandRtaOffsetDb = savedBus.multibandRtaOffsetDb;
        bus->multibandRtaWeighting = savedBus.multibandRtaWeighting;
        bus->deEsserRtaOffsetDb = savedBus.deEsserRtaOffsetDb;
        bus->deEsserRtaWeighting = savedBus.deEsserRtaWeighting;
        bus->feedbackSuppressorRtaOffsetDb = savedBus.feedbackSuppressorRtaOffsetDb;
        bus->feedbackSuppressorRtaWeighting = savedBus.feedbackSuppressorRtaWeighting;
        bus->eqBypassed = !savedBus.eqEnabled;
        bus->eq.prepare(sampleRate);
        bus->eq.setBands(bus->eqBands);
        bus->eq.setDelayMs(bus->eqDelayMs);
        bus->eq.setPhaseFlip(bus->eqPhaseFlip.get());
        bus->effects = savedBus.effects;
        bus->multibandEffects = savedBus.multibandEffects;
        bus->deEsserEffects = savedBus.deEsserEffects;
        bus->limiterEffects = savedBus.limiterEffects;
        bus->feedbackSuppressorEffects = savedBus.feedbackSuppressorEffects;
        bus->spectralDenoiserEffects = savedBus.spectralDenoiserEffects;
        bus->generatorEffects = savedBus.generatorEffects;
        bus->saturationEffects = savedBus.saturationEffects;
        bus->reverbEffects = savedBus.reverbEffects;
        bus->delayEffects = savedBus.delayEffects;
        for (const auto& e : bus->multibandEffects) { pluginrack::MultibandProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->multibandProcessors.push_back(std::move(pr)); }
        for (const auto& e : bus->deEsserEffects) { pluginrack::DeEsserProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->deEsserProcessors.push_back(std::move(pr)); }
        for (const auto& e : bus->limiterEffects) { pluginrack::LimiterProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->limiterProcessors.push_back(std::move(pr)); }
        for (const auto& e : bus->feedbackSuppressorEffects) { pluginrack::FeedbackSuppressorProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->feedbackSuppressorProcessors.push_back(std::move(pr)); }
        for (const auto& e : bus->spectralDenoiserEffects) { pluginrack::SpectralDenoiserProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->spectralDenoiserProcessors.push_back(std::move(pr)); }
        for (const auto& e : bus->generatorEffects) { pluginrack::GeneratorProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->generatorProcessors.push_back(std::move(pr)); }
        for (const auto& e : bus->saturationEffects) { pluginrack::SaturationProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->saturationProcessors.push_back(std::move(pr)); }
        for (const auto& e : bus->reverbEffects) { pluginrack::ReverbProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->reverbProcessors.push_back(std::move(pr)); }
        for (const auto& e : bus->delayEffects) { pluginrack::DelayProcessor pr; pr.prepare(currentSampleRate); pr.setEffect(e); bus->delayProcessors.push_back(std::move(pr)); }
        bus->chain = savedBus.chain;
        if (audioengine_detail::healDanglingChainRows(*bus))
            audioengine_detail::prepareStripProcessors(*bus, currentSampleRate);
        bus->effectProcessors.clear();
        bus->effectProcessors.reserve(bus->effects.size());
        for (const auto& effect : bus->effects) {
            pluginrack::DynamicsProcessor processor;
            processor.prepare(sampleRate);
            processor.setEffect(effect);
            bus->effectProcessors.push_back(std::move(processor));
        }
        for (const auto& savedInsert : savedBus.inserts) {
            auto insert = std::make_unique<InsertSlot>();
            insert->id = savedInsert.id;
            insert->pluginPath = savedInsert.pluginPath;
            insert->pluginName = savedInsert.pluginName;
            insert->pluginUniqueId = savedInsert.pluginUniqueId;
            insert->bypassed = savedInsert.bypassed;
            insert->sideChainSource = savedInsert.sideChainSource;
            insert->sideChainSourceId = savedInsert.sideChainSourceId;
            insert->sideChainTap = savedInsert.sideChainTap;
            insert->sideChainGainDb = savedInsert.sideChainGainDb;
            insert->sideChainBuffer.setSize(2, bufferSize);
            insert->sideChainBuffer.clear();
            insert->savedPluginState = juce::String(savedInsert.pluginState);
            insert->crashLabel = audioengine_detail::makeCrashLabel(bus->name, insert->id, insert->pluginName,
                                                insert->pluginPath);
            insert->pluginHost.prepareToPlay(sampleRate, bufferSize);
            if (safeMode::allowsPluginLoad())
                job.pending.push_back({insert.get(), bus->name,
                                       juce::String(savedInsert.pluginState),
                                       savedInsert.pluginUniqueId});
            maxInsertId = juce::jmax(maxInsertId, insert->id + 1);
            bus->inserts.push_back(std::move(insert));
            if (std::none_of(bus->chain.begin(), bus->chain.end(),
                             [id = savedInsert.id](const auto& item) {
                                 return item.type == pluginrack::ChainItemType::Insert &&
                                        item.id == id;
                             })) {
                bus->chain.push_back({pluginrack::ChainItemType::Insert, savedInsert.id});
            }
        }
        maxOutputId = juce::jmax(maxOutputId, bus->id + 1);
        restoredBusIds.push_back(bus->id);
        job.buses.push_back(std::move(bus));
    }
    for (const auto& savedSend : scene.busSends) {
        auto send = std::make_unique<BusSend>();
        send->channelId = savedSend.channelId;
        send->busId = savedSend.busId;
        send->sendGainDbL = savedSend.sendGainDb;
        send->sendGainDbR = savedSend.sendGainDbR.value_or(savedSend.sendGainDb);
        send->tap = savedSend.tap;
        send->destTap = savedSend.destTap;
        job.busSends.push_back(std::move(send));
    }
    for (const auto& savedRoute : scene.busRoutes) {
        auto route = std::make_unique<BusRoute>();
        route->busId = savedRoute.busId;
        route->outputId = savedRoute.outputId;
        route->sendGainDbL = savedRoute.sendGainDb;
        route->sendGainDbR = savedRoute.sendGainDbR.value_or(savedRoute.sendGainDb);
        route->tap = savedRoute.tap;
        route->destTap = savedRoute.destTap;
        job.busRoutes.push_back(std::move(route));
    }
    for (const auto& savedSend : scene.busBusSends) {
        auto send = std::make_unique<BusBusSend>();
        send->fromBusId = savedSend.fromBusId;
        send->toBusId = savedSend.toBusId;
        send->sendGainDbL = savedSend.sendGainDb;
        send->sendGainDbR = savedSend.sendGainDbR.value_or(savedSend.sendGainDb);
        send->tap = savedSend.tap;
        send->destTap = savedSend.destTap;
        job.busBusSends.push_back(std::move(send));
    }

    // Resolve the device assignments now, while the scene is in hand: the
    // commit runs after several message-loop turns, and the caller's scene may
    // be gone by then.
    for (const auto& savedChannel : scene.channels) {
        if (savedChannel.sourceKind == pluginrack::SourceKind::Recording) {
            // A recorded track has no device; keep it off every device pass.
            job.desiredInputDevices[savedChannel.id] = silentDeviceName();
            continue;
        }
        const juce::String sceneDevice(savedChannel.sourceDeviceId);
        if (sceneDevice.isNotEmpty()) {
            job.desiredInputDevices[savedChannel.id] = sceneDevice;
            continue;
        }
        const auto live = savedInputDevices.find(savedChannel.id);
        if (live != savedInputDevices.end() && live->second.isNotEmpty()) {
            job.desiredInputDevices[savedChannel.id] = live->second;
        }
    }
    // The engine owns at most one output stream per device. Older scenes could
    // save the same endpoint on several outputs; keep the first owner and
    // leave the duplicates silent rather than opening the endpoint twice.
    std::set<juce::String> claimedOutputDevices;
    for (const auto& savedOutput : scene.outputs) {
        juce::String resolvedDevice(savedOutput.deviceId);
        if (resolvedDevice.isEmpty()) {
            const auto live = savedOutputDevices.find(savedOutput.id);
            if (live != savedOutputDevices.end() && live->second.isNotEmpty())
                resolvedDevice = live->second;
        }
        if (resolvedDevice.isNotEmpty() && !isSilentDeviceName(resolvedDevice)
            && !claimedOutputDevices.insert(resolvedDevice).second) {
            resolvedDevice = silentDeviceName();
        }
        if (resolvedDevice.isNotEmpty())
            job.desiredOutputDevices[savedOutput.id] = resolvedDevice;
    }
    // Progress is published only once every insert is queued.
    restoreDone_.store(0, std::memory_order_relaxed);
    restoreTotal_.store(static_cast<int>(job.pending.size()), std::memory_order_relaxed);
    return {};
}

AudioEngine::Channel* AudioEngine::findChannel(std::uint32_t channelId) {
    const juce::ScopedLock lock(stateLock);
    for (auto& channel : channels) {
        if (channel->id == channelId) {
            return channel.get();
        }
    }
    return nullptr;
}

AudioEngine::InsertSlot* AudioEngine::findInsert(std::uint32_t channelId, std::uint32_t insertId) {
    auto* channel = findChannel(channelId);
    if (channel == nullptr) {
        return nullptr;
    }
    for (auto& insert : channel->inserts) {
        if (insert->id == insertId) {
            return insert.get();
        }
    }
    return nullptr;
}

AudioEngine::Output* AudioEngine::findOutput(std::uint32_t outputId) {
    const juce::ScopedLock lock(stateLock);
    for (auto& output : outputs) {
        if (output->id == outputId) {
            return output.get();
        }
    }
    // Buses are Output objects too; the strip setters address both by id.
    for (auto& bus : buses) {
        if (bus->id == outputId) {
            return bus.get();
        }
    }
    return nullptr;
}

AudioEngine::InsertSlot* AudioEngine::findOutputInsert(std::uint32_t outputId, std::uint32_t insertId) {
    auto* output = findOutput(outputId);
    if (output == nullptr) {
        return nullptr;
    }
    for (auto& insert : output->inserts) {
        if (insert->id == insertId) {
            return insert.get();
        }
    }
    return nullptr;
}

float AudioEngine::decibelsToGain(float gainDb) {
    return gainDb <= AudioEngine::kSendOffDb ? 0.0f : std::pow(10.0f, gainDb / 20.0f);
}

//==============================================================================
// Background device opener, used on startup. Opening a WASAPI endpoint is a
// blocking driver call, and some drivers spend many seconds answering the
// format/channel probes JUCE runs before the stream opens (a USB endpoint on
// this machine needs ~12 s). Startup builds the strips on the message thread
// and then opens the streams here, in parallel, so the window stays usable.

void AudioEngine::setRackThumbnailFps(int fps) {
    rackThumbnailFps_.store(juce::jlimit(1, 60, fps));
    bumpStructureRevision();
}

int AudioEngine::getChannelFeedbackNotches(std::uint32_t channelId, float* freqs,
                                           int max) const {
    return getChannelFeedbackNotches(channelId, freqs, nullptr, max);
}

int AudioEngine::getChannelFeedbackNotches(std::uint32_t channelId, float* freqs,
                                           float* depthsDb, int max) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (channel->id == channelId && !channel->feedbackSuppressorProcessors.empty())
            return channel->feedbackSuppressorProcessors.front().copyActiveNotches(
                freqs, depthsDb, max);
    }
    return 0;
}

int AudioEngine::getOutputFeedbackNotches(std::uint32_t outputId, float* freqs,
                                          int max) const {
    return getOutputFeedbackNotches(outputId, freqs, nullptr, max);
}

int AudioEngine::getOutputFeedbackNotches(std::uint32_t outputId, float* freqs,
                                          float* depthsDb, int max) const {
    const juce::ScopedLock lock(stateLock);
    const auto notchesIn = [&](const auto& strips) {
        for (const auto& strip : strips) {
            if (strip->id == outputId && !strip->feedbackSuppressorProcessors.empty())
                return strip->feedbackSuppressorProcessors.front().copyActiveNotches(freqs, depthsDb, max);
        }
        return 0;
    };
    // The windows of a bus ask here too; the two share one range of ids.
    const int found = notchesIn(outputs);
    return found > 0 ? found : notchesIn(buses);
}

