#include "SafetyStatus.h"

#include "AudioEngine.h"
#include "Theme.h"
#include "WasapiLoopbackCapture.h"

#include <utility>

pluginrack::WarningSnapshot AudioEngine::captureWarningSnapshot(
    const juce::String& resolvedDefaultOutputName) const {
    const juce::String defaultOutput = resolvedDefaultOutputName.isNotEmpty()
        ? resolvedDefaultOutputName
        : DeviceEnumeration::defaultOutputNameCached();
    const std::string defaultOutputStd = defaultOutput.toStdString();

    pluginrack::WarningSnapshot snapshot;
    const auto active = [](float gainL, float gainR) {
        return gainL > AudioEngine::kSendOffDb || gainR > AudioEngine::kSendOffDb;
    };
    const auto postFader = [](const pluginrack::Tap& tap) {
        return tap.kind == pluginrack::Tap::Kind::Output;
    };

    const juce::ScopedLock lock(stateLock);
    snapshot.listenSolo = listenSolo_.load();
    snapshot.listenAfterFader = listenAfterFader_.load();
    for (const auto& channel : channels) {
        if (channel == nullptr) continue;
        pluginrack::WarningChannel warning;
        warning.strip.id = channel->id;
        warning.strip.name = channel->name.toStdString();
        warning.strip.clipping = channel->extraMeters.clipLatched();
        warning.muted = channel->muted.get();
        warning.soloed = channel->soloed.get();
        warning.systemLoopback = channel->inputDeviceName == WasapiLoopbackDevice::kDeviceName;
        snapshot.channels.push_back(std::move(warning));
    }
    for (const auto& bus : buses) {
        if (bus == nullptr) continue;
        pluginrack::WarningBus warning;
        warning.strip.id = bus->id;
        warning.strip.name = bus->name.toStdString();
        warning.strip.clipping = bus->extraMeters.clipLatched();
        warning.muted = bus->muted.get();
        snapshot.buses.push_back(std::move(warning));
    }
    for (const auto& output : outputs) {
        if (output == nullptr) continue;
        pluginrack::WarningOutput warning;
        warning.strip.id = output->id;
        warning.strip.name = output->name.toStdString();
        warning.strip.clipping = output->extraMeters.clipLatched();
        warning.muted = output->muted.get();
        warning.monitor = output->monitor.get();
        warning.systemDefault = pluginrack::warningDeviceIsSystemDefault(
            output->outputDeviceName.toStdString(), defaultOutputStd);
        snapshot.outputs.push_back(std::move(warning));
    }

    for (const auto& route : routes) {
        if (route == nullptr) continue;
        if (!active(route->sendGainDbL.get(), route->sendGainDbR.get())) continue;
        snapshot.channelToOutput.push_back(
            {route->channelId, route->outputId, postFader(route->tap)});
    }
    for (const auto& send : busSends) {
        if (send == nullptr) continue;
        if (!active(send->sendGainDbL.get(), send->sendGainDbR.get())) continue;
        snapshot.channelToBus.push_back(
            {send->channelId, send->busId, postFader(send->tap)});
    }
    for (const auto& route : busRoutes) {
        if (route == nullptr) continue;
        if (!active(route->sendGainDbL.get(), route->sendGainDbR.get())) continue;
        snapshot.busToOutput.push_back(
            {route->busId, route->outputId, postFader(route->tap)});
    }
    for (const auto& send : busBusSends) {
        if (send == nullptr) continue;
        if (!active(send->sendGainDbL.get(), send->sendGainDbR.get())) continue;
        snapshot.busToBus.push_back(
            {send->fromBusId, send->toBusId, postFader(send->tap)});
    }
    return snapshot;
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
