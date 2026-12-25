#include "SafetyStatus.h"

#include "AudioEngine.h"
#include "Theme.h"
#include "WasapiLoopbackCapture.h"

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace {

// Raw copies live in pre-reserved storage so the stateLock critical section
// only copies plain values and refcounted juce::Strings.
struct RawChannel {
    std::uint32_t id = 0;
    juce::String name;
    juce::String inputDeviceName;
    bool clipping = false;
    bool muted = false;
    bool soloed = false;
};

struct RawBus {
    std::uint32_t id = 0;
    juce::String name;
    bool clipping = false;
    bool muted = false;
};

struct RawOutput {
    std::uint32_t id = 0;
    juce::String name;
    juce::String outputDeviceName;
    bool clipping = false;
    bool muted = false;
    bool monitor = false;
};

struct RawSnapshot {
    std::vector<RawChannel> channels;
    std::vector<RawBus> buses;
    std::vector<RawOutput> outputs;
    std::vector<pluginrack::WarningLink> channelToOutput;
    std::vector<pluginrack::WarningLink> channelToBus;
    std::vector<pluginrack::WarningLink> busToOutput;
    std::vector<pluginrack::WarningLink> busToBus;
    bool listenSolo = false;
    bool listenAfterFader = false;

    void reserve(std::size_t channelCount, std::size_t busCount,
                 std::size_t outputCount, std::size_t routeCount,
                 std::size_t sendCount, std::size_t busRouteCount,
                 std::size_t busBusCount) {
        channels.reserve(channelCount);
        buses.reserve(busCount);
        outputs.reserve(outputCount);
        channelToOutput.reserve(routeCount);
        channelToBus.reserve(sendCount);
        busToOutput.reserve(busRouteCount);
        busToBus.reserve(busBusCount);
    }

    void clear() {
        channels.clear();
        buses.clear();
        outputs.clear();
        channelToOutput.clear();
        channelToBus.clear();
        busToOutput.clear();
        busToBus.clear();
    }
};

} // namespace

pluginrack::WarningSnapshot AudioEngine::captureWarningSnapshot(
    const juce::String& resolvedDefaultOutputName) const {
    const juce::String defaultOutput = resolvedDefaultOutputName.isNotEmpty()
        ? resolvedDefaultOutputName
        : DeviceEnumeration::defaultOutputNameCached();
    const auto revision = getStructureRevision();
    // Reading the cached strip list and clip atomics lock-free is cheap and
    // catches latch changes without taking stateLock.
    const auto clipHash = [this] {
        std::uint64_t hash = 1469598103934665603ull;
        const auto mix = [&hash](std::uint64_t value) {
            hash ^= value;
            hash *= 1099511628211ull;
        };
        const auto mixClip = [&mix](bool hasStrip, bool clipped) {
            mix(hasStrip ? 2u : 1u);
            mix(clipped ? 1u : 0u);
        };
        for (const auto& channel : channels)
            mixClip(channel != nullptr,
                    channel != nullptr && channel->extraMeters.clipLatched());
        mix(0x4348414e4e454c53ull);
        for (const auto& bus : buses)
            mixClip(bus != nullptr, bus != nullptr && bus->extraMeters.clipLatched());
        mix(0x4255534553ull);
        for (const auto& output : outputs)
            mixClip(output != nullptr,
                    output != nullptr && output->extraMeters.clipLatched());
        return hash;
    }();

    // Failed opens and automatic reconnects rename a strip's device without
    // bumping the revision, so an unchanged key is only trusted briefly.
    const double nowMs = juce::Time::getMillisecondCounterHiRes();
    if (warningCacheValid_ && nowMs - warningCacheMs_ < kWarningCacheMs
        && warningCacheRevision_ == revision
        && warningCacheClipHash_ == clipHash
        && warningCacheDefaultOutput_ == defaultOutput) {
        return warningCache_;
    }

    RawSnapshot raw;
    raw.reserve(channels.size(), buses.size(), outputs.size(), routes.size(),
                busSends.size(), busRoutes.size(), busBusSends.size());

    const auto active = [](float gainL, float gainR) {
        return gainL > AudioEngine::kSendOffDb || gainR > AudioEngine::kSendOffDb;
    };
    const auto postFader = [](const pluginrack::Tap& tap) {
        return tap.kind == pluginrack::Tap::Kind::Output;
    };

    for (;;) {
        std::size_t channelCount = 0;
        std::size_t busCount = 0;
        std::size_t outputCount = 0;
        std::size_t routeCount = 0;
        std::size_t sendCount = 0;
        std::size_t busRouteCount = 0;
        std::size_t busBusCount = 0;
        bool complete = false;
        {
            const juce::ScopedLock lock(stateLock);
            if (channels.size() <= raw.channels.capacity()
                && buses.size() <= raw.buses.capacity()
                && outputs.size() <= raw.outputs.capacity()
                && routes.size() <= raw.channelToOutput.capacity()
                && busSends.size() <= raw.channelToBus.capacity()
                && busRoutes.size() <= raw.busToOutput.capacity()
                && busBusSends.size() <= raw.busToBus.capacity()) {
                raw.listenSolo = listenSolo_.load();
                raw.listenAfterFader = listenAfterFader_.load();
                for (const auto& channel : channels) {
                    if (channel == nullptr) continue;
                    RawChannel copy;
                    copy.id = channel->id;
                    copy.name = channel->name;
                    copy.inputDeviceName = channel->inputDeviceName;
                    copy.clipping = channel->extraMeters.clipLatched();
                    copy.muted = channel->muted.get();
                    copy.soloed = channel->soloed.get();
                    raw.channels.push_back(std::move(copy));
                }
                for (const auto& bus : buses) {
                    if (bus == nullptr) continue;
                    RawBus copy;
                    copy.id = bus->id;
                    copy.name = bus->name;
                    copy.clipping = bus->extraMeters.clipLatched();
                    copy.muted = bus->muted.get();
                    raw.buses.push_back(std::move(copy));
                }
                for (const auto& output : outputs) {
                    if (output == nullptr) continue;
                    RawOutput copy;
                    copy.id = output->id;
                    copy.name = output->name;
                    copy.outputDeviceName = output->outputDeviceName;
                    copy.clipping = output->extraMeters.clipLatched();
                    copy.muted = output->muted.get();
                    copy.monitor = output->monitor.get();
                    raw.outputs.push_back(std::move(copy));
                }
                for (const auto& route : routes) {
                    if (route == nullptr
                        || !active(route->sendGainDbL.get(), route->sendGainDbR.get()))
                        continue;
                    raw.channelToOutput.push_back(
                        {route->channelId, route->outputId, postFader(route->tap)});
                }
                for (const auto& send : busSends) {
                    if (send == nullptr
                        || !active(send->sendGainDbL.get(), send->sendGainDbR.get()))
                        continue;
                    raw.channelToBus.push_back(
                        {send->channelId, send->busId, postFader(send->tap)});
                }
                for (const auto& route : busRoutes) {
                    if (route == nullptr
                        || !active(route->sendGainDbL.get(), route->sendGainDbR.get()))
                        continue;
                    raw.busToOutput.push_back(
                        {route->busId, route->outputId, postFader(route->tap)});
                }
                for (const auto& send : busBusSends) {
                    if (send == nullptr
                        || !active(send->sendGainDbL.get(), send->sendGainDbR.get()))
                        continue;
                    raw.busToBus.push_back(
                        {send->fromBusId, send->toBusId, postFader(send->tap)});
                }
                complete = true;
            } else {
                channelCount = channels.size();
                busCount = buses.size();
                outputCount = outputs.size();
                routeCount = routes.size();
                sendCount = busSends.size();
                busRouteCount = busRoutes.size();
                busBusCount = busBusSends.size();
            }
        }
        if (complete) break;
        raw.clear();
        raw.reserve(channelCount, busCount, outputCount, routeCount, sendCount,
                    busRouteCount, busBusCount);
    }

    // Everything below runs without stateLock: string conversion, container
    // building and the warning evaluation.
    const std::string defaultOutputStd = defaultOutput.toStdString();
    pluginrack::WarningSnapshot snapshot;
    snapshot.listenSolo = raw.listenSolo;
    snapshot.listenAfterFader = raw.listenAfterFader;
    snapshot.channels.reserve(raw.channels.size());
    for (const auto& copy : raw.channels) {
        pluginrack::WarningChannel warning;
        warning.strip.id = copy.id;
        warning.strip.name = copy.name.toStdString();
        warning.strip.clipping = copy.clipping;
        warning.muted = copy.muted;
        warning.soloed = copy.soloed;
        warning.systemLoopback = copy.inputDeviceName == WasapiLoopbackDevice::kDeviceName;
        snapshot.channels.push_back(std::move(warning));
    }
    snapshot.buses.reserve(raw.buses.size());
    for (const auto& copy : raw.buses) {
        pluginrack::WarningBus warning;
        warning.strip.id = copy.id;
        warning.strip.name = copy.name.toStdString();
        warning.strip.clipping = copy.clipping;
        warning.muted = copy.muted;
        snapshot.buses.push_back(std::move(warning));
    }
    snapshot.outputs.reserve(raw.outputs.size());
    for (const auto& copy : raw.outputs) {
        pluginrack::WarningOutput warning;
        warning.strip.id = copy.id;
        warning.strip.name = copy.name.toStdString();
        warning.strip.clipping = copy.clipping;
        warning.muted = copy.muted;
        warning.monitor = copy.monitor;
        warning.systemDefault = pluginrack::warningDeviceIsSystemDefault(
            copy.outputDeviceName.toStdString(), defaultOutputStd);
        snapshot.outputs.push_back(std::move(warning));
    }
    snapshot.channelToOutput = std::move(raw.channelToOutput);
    snapshot.channelToBus = std::move(raw.channelToBus);
    snapshot.busToOutput = std::move(raw.busToOutput);
    snapshot.busToBus = std::move(raw.busToBus);

    warningCache_ = std::move(snapshot);
    warningCacheDefaultOutput_ = defaultOutput;
    warningCacheRevision_ = revision;
    warningCacheClipHash_ = clipHash;
    warningCacheMs_ = nowMs;
    warningCacheValid_ = true;
    return warningCache_;
}

pluginrack::SafetyWarnings evaluateLiveWarnings(
    const AudioEngine& engine, const juce::String& resolvedDefaultOutputName) {
    return pluginrack::evaluateWarnings(
        engine.captureWarningSnapshot(resolvedDefaultOutputName));
}

SafetyWarningBar::SafetyWarningBar() {
    setAccessible(true);
    setInterceptsMouseClicks(false, false);
    setJustificationType(juce::Justification::centredLeft);
    setFont(theme::ui::captionFont());
    setColour(juce::Label::textColourId, theme::amber());
    setText({}, juce::dontSendNotification);
}

bool SafetyWarningBar::setWarnings(const pluginrack::SafetyWarnings& warnings) {
    const auto native = warnings.text();
    const auto next = juce::String::fromUTF8(native.c_str(), static_cast<int>(native.size()));
    if (getText() == next) return false;
    setText(next, juce::dontSendNotification);
    repaint();
    return true;
}

int SafetyWarningBar::preferredHeight() const {
    int lines = 1;
    for (int i = 0; i < getText().length(); ++i) {
        if (getText()[i] == '\n') ++lines;
    }
    return juce::jlimit(26, 84, 10 + lines * 16);
}

void SafetyWarningBar::paint(juce::Graphics& g) {
    auto bounds = getLocalBounds().toFloat().reduced(0.5f);
    g.setColour(theme::panel());
    g.fillRoundedRectangle(bounds, 4.0f);
    g.setColour(theme::amber().withAlpha(0.65f));
    g.drawRoundedRectangle(bounds, 4.0f, 1.0f);
    g.setColour(theme::amber());
    g.setFont(theme::ui::captionFont());
    const int lineHeight = juce::jmax(1, juce::roundToInt(theme::ui::captionFont().getHeight()));
    const int maxLines = juce::jmax(1, (getHeight() - 6) / lineHeight);
    g.drawFittedText(getText(), getLocalBounds().reduced(8, 3),
                     getJustificationType(), maxLines, 0.8f);
}
