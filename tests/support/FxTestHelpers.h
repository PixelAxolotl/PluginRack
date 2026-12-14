#pragma once

// Small helpers shared by the delay, reverb and saturation test files.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "pluginrack/DeviceRegistry.h"
#include "pluginrack/OfflineRenderer.h"
#include "pluginrack/Scene.h"
#include "pluginrack/SceneAvailability.h"

namespace fxtest {

class AllPresent : public pluginrack::DeviceRegistry {
public:
    bool hasInput(const std::string&) const override { return true; }
    bool hasOutput(const std::string&) const override { return true; }
};

// One mono channel routed to one output, with `bufferFrames` block size.
inline pluginrack::Scene oneChannelScene(int bufferFrames = 256) {
    pluginrack::Scene scene;
    scene.schemaVersion = 1;
    scene.name = "fx";
    scene.sampleRate = 48000;
    scene.bufferFrames = bufferFrames;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch1";
    channel.layout = pluginrack::ChannelLayout::Mono;
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "out1";
    scene.outputs.push_back(output);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);
    return scene;
}

inline std::vector<float> renderLeft(const pluginrack::Scene& scene, float toneHz,
                                     float amplitude, int frames) {
    const AllPresent registry;
    const auto availability = pluginrack::resolveAvailability(scene, registry);
    const auto result = pluginrack::renderSine(scene, availability, toneHz, amplitude, frames);
    std::vector<float> left(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) left[static_cast<std::size_t>(i)] = result[0][static_cast<std::size_t>(i) * 2];
    return left;
}

inline bool bitEqual(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size()
           && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

// Deterministic noise in [-amplitude, amplitude].
inline std::vector<float> noise(int frames, float amplitude, std::uint32_t seed = 12345u) {
    std::vector<float> out(static_cast<std::size_t>(frames));
    std::uint32_t s = seed;
    for (auto& v : out) {
        s = s * 1664525u + 1013904223u;
        v = (static_cast<float>(s >> 8) / 8388608.0f - 1.0f) * amplitude;
    }
    return out;
}

inline bool anyDenormal(const std::vector<float>& v) {
    for (const float x : v) {
        if (x != 0.0f && std::fabs(x) < std::numeric_limits<float>::min()) return true;
    }
    return false;
}

inline bool allFinite(const std::vector<float>& v) {
    for (const float x : v) {
        if (!std::isfinite(x)) return false;
    }
    return true;
}

// Magnitude of one DFT bin (Goertzel), normalised so a unit sine reads ~1.
inline double binMagnitude(const std::vector<float>& x, int from, int count, double freqHz,
                           double sampleRate) {
    const double w = 2.0 * 3.14159265358979323846 * freqHz / sampleRate;
    double re = 0.0;
    double im = 0.0;
    for (int i = 0; i < count; ++i) {
        const double v = x[static_cast<std::size_t>(from + i)];
        re += v * std::cos(w * i);
        im -= v * std::sin(w * i);
    }
    return 2.0 * std::sqrt(re * re + im * im) / count;
}

} // namespace fxtest
