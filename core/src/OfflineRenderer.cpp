#include "pluginrack/OfflineRenderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

#include "pluginrack/AudioBlock.h"
#include "pluginrack/FilePlayer.h"
#include "pluginrack/MixerEngine.h"

namespace pluginrack {

namespace {

constexpr int kBlockFrames = 256;
constexpr double kTwoPi = 6.28318530717958647692;

// An insert the factory would have to instantiate: bypassed slots never
// reach the factory (InsertChain skips them). They still differ with and
// without one when routing taps an insert row: only a built InsertChain
// feeds item taps, so tapped renders must pass a factory even when every
// slot is bypassed (pluginrack-render passes a stub on --ignore-inserts).
bool hasActiveInserts(const Scene& scene) {
    const auto has = [](const auto& strips) {
        for (const auto& strip : strips) {
            for (const InsertSlot& slot : strip.inserts) {
                if (!slot.bypassed) {
                    return true;
                }
            }
        }
        return false;
    };
    return has(scene.channels) || has(scene.outputs) || has(scene.buses);
}

} // namespace

std::vector<std::vector<float>> renderSine(const Scene& scene,
                                           const SceneAvailability& availability,
                                           float toneHz, float amplitude,
                                           int numFrames, IPluginFactory* factory,
                                           std::vector<std::string>* warnings) {
    MixerEngine engine;
    if (factory != nullptr) {
        engine.setPluginFactory(factory);
    } else if (hasActiveInserts(scene)) {
        throw std::runtime_error("renderSine: scene has inserts but no plugin factory");
    }
    std::string error;
    if (!engine.prepare(scene, availability, kBlockFrames, &error)) {
        throw std::runtime_error("renderSine: " + error);
    }
    if (const std::vector<std::uint32_t> failed = engine.failedPluginSlots();
        !failed.empty()) {
        std::string message = "renderSine: plugin factory failed to create " +
                              std::to_string(failed.size()) + " insert(s) (slot ids:";
        for (const std::uint32_t id : failed) {
            message += " " + std::to_string(id);
        }
        throw std::runtime_error(message + ")");
    }
    const std::size_t numChannels = scene.channels.size();
    const std::size_t numOutputs = scene.outputs.size();
    std::vector<std::vector<float>> result(numOutputs);
    if (numFrames <= 0) {
        return result;
    }
    for (auto& buffer : result) {
        buffer.reserve(static_cast<std::size_t>(numFrames) * 2);
    }

    const double sampleRate = scene.sampleRate > 0.0 ? scene.sampleRate : 48000.0;
    const double phaseStep = static_cast<double>(toneHz) * kTwoPi / sampleRate;

    std::vector<std::vector<float>> inLeft(numChannels, std::vector<float>(kBlockFrames));
    std::vector<std::vector<float>> inRight(numChannels, std::vector<float>(kBlockFrames));
    std::vector<std::vector<float>> outLeft(numOutputs, std::vector<float>(kBlockFrames));
    std::vector<std::vector<float>> outRight(numOutputs, std::vector<float>(kBlockFrames));
    std::vector<std::array<float*, 2>> inPtrs(numChannels);
    std::vector<std::array<float*, 2>> outPtrs(numOutputs);
    std::vector<AudioBlock> inputBlocks(numChannels);
    std::vector<AudioBlock> outputBlocks(numOutputs);
    for (std::size_t c = 0; c < numChannels; ++c) {
        inPtrs[c] = {inLeft[c].data(), inRight[c].data()};
    }
    for (std::size_t o = 0; o < numOutputs; ++o) {
        outPtrs[o] = {outLeft[o].data(), outRight[o].data()};
    }

    // Recorded-track channels read their file inline; an unreadable file is
    // silence plus a warning.
    std::vector<OfflineFilePlayback> playback(numChannels);
    std::vector<char> fromFile(numChannels, 0);
    for (std::size_t c = 0; c < numChannels; ++c) {
        const Channel& channel = scene.channels[c];
        if (channel.sourceKind != SourceKind::Recording) {
            continue;
        }
        fromFile[c] = 1;
        if (channel.playbackFile.empty()) {
            continue;
        }
        std::string openError;
        if (!playback[c].open(channel.playbackFile, sampleRate, channel.playbackLoop, &openError) &&
            warnings != nullptr) {
            warnings->push_back("recording '" + channel.playbackFile + "' unreadable: " + openError);
        }
    }

    int rendered = 0;
    while (rendered < numFrames) {
        const int blockFrames = std::min(kBlockFrames, numFrames - rendered);
        for (std::size_t c = 0; c < numChannels; ++c) {
            if (fromFile[c] != 0) {
                if (playback[c].isOpen()) {
                    playback[c].render(inLeft[c].data(), inRight[c].data(), blockFrames);
                    if (scene.channels[c].layout == ChannelLayout::Mono) {
                        foldToMono(inLeft[c].data(), inRight[c].data(), blockFrames);
                    }
                } else {
                    std::fill_n(inLeft[c].begin(), blockFrames, 0.0f);
                    std::fill_n(inRight[c].begin(), blockFrames, 0.0f);
                }
                inputBlocks[c] = AudioBlock{inPtrs[c].data(), 2, blockFrames};
                continue;
            }
            for (int i = 0; i < blockFrames; ++i) {
                const double phase =
                    phaseStep * static_cast<double>(rendered + i);
                const float sine = amplitude * static_cast<float>(std::sin(phase));
                inLeft[c][static_cast<std::size_t>(i)] = sine;
                inRight[c][static_cast<std::size_t>(i)] = sine;
            }
            inputBlocks[c] = AudioBlock{inPtrs[c].data(), 2, blockFrames};
        }
        for (std::size_t o = 0; o < numOutputs; ++o) {
            outputBlocks[o] = AudioBlock{outPtrs[o].data(), 2, blockFrames};
        }
        engine.render(inputBlocks, outputBlocks);
        for (std::size_t o = 0; o < numOutputs; ++o) {
            for (int i = 0; i < blockFrames; ++i) {
                result[o].push_back(outLeft[o][static_cast<std::size_t>(i)]);
                result[o].push_back(outRight[o][static_cast<std::size_t>(i)]);
            }
        }
        rendered += blockFrames;
    }
    // A slot can fail only once it is processing (a host that died mid-render,
    // for example). Checking after the arrange loop keeps renderSine from
    // returning a dry bounce as if the insert had rendered.
    if (const std::vector<std::uint32_t> failed = engine.failedPluginSlots();
        !failed.empty()) {
        std::string message =
            "renderSine: an insert failed while rendering (slot ids:";
        for (const std::uint32_t id : failed) {
            message += " " + std::to_string(id);
        }
        throw std::runtime_error(message + ")");
    }
    return result;
}

} // namespace pluginrack
