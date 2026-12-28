#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include <pluginrack/Scene.h>

// The rig "Reset to Defaults" loads: one channel into the first of three
// outputs. The strips that stay keep their name, colour and device, and the
// audio settings stay as they are; everything else starts over.
inline pluginrack::Scene defaultRig(const pluginrack::Scene& live) {
    constexpr std::size_t kOutputs = 3;
    constexpr float kSendOffDb = -60.0f;
    const auto identity = [](pluginrack::Strip& strip, const pluginrack::Strip& from) {
        strip.id = from.id;
        strip.name = from.name;
        strip.recordName = from.recordName;
        strip.colourHue = from.colourHue;
        strip.layout = pluginrack::ChannelLayout::Stereo;
    };

    pluginrack::Scene rig;
    rig.sampleRate = live.sampleRate;
    rig.bufferFrames = live.bufferFrames;
    rig.audio = live.audio;

    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "Channel 1";
    channel.layout = pluginrack::ChannelLayout::Stereo;
    if (!live.channels.empty()) {
        const auto& kept = live.channels.front();
        identity(channel, kept);
        channel.sourceKind = kept.sourceKind;
        channel.sourceDeviceId = kept.sourceDeviceId;
        channel.playbackFile = kept.playbackFile;
        channel.playbackLoop = kept.playbackLoop;
    }
    channel.inputChannels = {0, 1};

    // Outputs and buses share one range of ids.
    std::uint32_t nextId = 1;
    for (const auto& output : live.outputs) nextId = std::max(nextId, output.id + 1);
    for (const auto& bus : live.buses) nextId = std::max(nextId, bus.id + 1);
    for (std::size_t i = 0; i < kOutputs; ++i) {
        pluginrack::Output output;
        if (i < live.outputs.size()) {
            const auto& kept = live.outputs[i];
            identity(output, kept);
            output.kind = kept.kind;
            output.deviceId = kept.deviceId;
            output.firstChannel = kept.firstChannel;
        } else {
            output.id = nextId++;
            output.name = "A" + std::to_string(i + 1);
        }
        pluginrack::Route route;
        route.channelId = channel.id;
        route.outputId = output.id;
        route.sendGainDb = i == 0 ? 0.0f : kSendOffDb;
        rig.routes.push_back(route);
        rig.outputs.push_back(std::move(output));
    }
    rig.channels.push_back(std::move(channel));

    if (rig.audio.has_value()) {
        std::erase_if(rig.audio->watchedDevices, [&rig](const pluginrack::WatchedDevice& device) {
            const auto is = [&device](const auto& strip) { return strip.id == device.stripId; };
            return device.isInput ? std::none_of(rig.channels.begin(), rig.channels.end(), is)
                                  : std::none_of(rig.outputs.begin(), rig.outputs.end(), is);
        });
    }
    return rig;
}
