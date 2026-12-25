#include "SafetyStatus.h"

#include "AudioEngine.h"
#include "DeviceNames.h"
#include "Theme.h"
#include "WasapiLoopbackCapture.h"

#include <utility>

pluginrack::WarningSnapshot captureWarningSnapshot(const AudioEngine& engine) {
    pluginrack::WarningSnapshot snapshot;
    const auto active = [](float gainL, float gainR) {
        return gainL > AudioEngine::kSendOffDb || gainR > AudioEngine::kSendOffDb;
    };

    for (const auto& channel : engine.getChannels()) {
        if (channel == nullptr) continue;
        pluginrack::WarningChannel warning;
        warning.strip.id = channel->id;
        warning.strip.name = channel->name.toStdString();
        warning.strip.clipping = channel->extraMeters.clipLatched();
        warning.systemLoopback = engine.getChannelDeviceState(channel->id).deviceName
                                 == WasapiLoopbackDevice::kDeviceName;
        snapshot.channels.push_back(std::move(warning));
    }
    for (const auto& bus : engine.getBuses()) {
        if (bus == nullptr) continue;
        pluginrack::WarningStrip warning;
        warning.id = bus->id;
        warning.name = bus->name.toStdString();
        warning.clipping = bus->extraMeters.clipLatched();
        snapshot.buses.push_back(std::move(warning));
    }
    for (const auto& output : engine.getOutputs()) {
        if (output == nullptr) continue;
        pluginrack::WarningOutput warning;
        warning.strip.id = output->id;
        warning.strip.name = output->name.toStdString();
        warning.strip.clipping = output->extraMeters.clipLatched();
        warning.muted = output->muted.get();
        warning.systemDefault = isSystemDefaultName(
            engine.getOutputDeviceState(output->id).deviceName);
        snapshot.outputs.push_back(std::move(warning));
    }

    for (const auto& route : engine.getRoutes()) {
        if (route == nullptr) continue;
        if (!active(route->sendGainDbL.get(), route->sendGainDbR.get())) continue;
        snapshot.channelToOutput.push_back({route->channelId, route->outputId});
    }
    for (const auto& send : engine.getBusSends()) {
        if (send == nullptr) continue;
        if (!active(send->sendGainDbL.get(), send->sendGainDbR.get())) continue;
        snapshot.channelToBus.push_back({send->channelId, send->busId});
    }
    for (const auto& route : engine.getBusRoutes()) {
        if (route == nullptr) continue;
        if (!active(route->sendGainDbL.get(), route->sendGainDbR.get())) continue;
        snapshot.busToOutput.push_back({route->busId, route->outputId});
    }
    for (const auto& send : engine.getBusBusSends()) {
        if (send == nullptr) continue;
        if (!active(send->sendGainDbL.get(), send->sendGainDbR.get())) continue;
        snapshot.busToBus.push_back({send->fromBusId, send->toBusId});
    }
    return snapshot;
}

pluginrack::SafetyWarnings evaluateLiveWarnings(const AudioEngine& engine) {
    return pluginrack::evaluateWarnings(captureWarningSnapshot(engine));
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
