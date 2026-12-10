#pragma once

// Device-free harness for the live AudioEngine render path
// (app/src/AudioEngine.cpp). Owns an AudioEngine, restores the given Scene
// with devices off (the same way app/tests/test_staged_commit.cpp builds the
// engine), feeds per-channel stereo input through the engine's test input
// feed, renders one block per renderBlock call, and exposes the finished
// output/bus buffers render() leaves behind. No device is opened and no
// window or message loop is needed. No routing workaround is needed either:
// the restore commit resolves cached route/send indexes itself
// (rebuildRenderPlan refreshes the alignment under stateLock after the swap).
//
// Channel indexing: inputs[i] feeds channels[i] in getChannels() order.
// Short legs leave the rest of the block silent; missing entries feed
// silence. output(i)/bus(i) index getOutputs()/getBuses() order and return
// a silent buffer when out of range (e.g. a scene with no strips).

#include <algorithm>
#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

#include <JuceHeader.h>

#include "AudioEngine.h"

#include <pluginrack/Scene.h>

struct EngineHarness {
    explicit EngineHarness(const pluginrack::Scene& scene, int blockFrames = 256)
        : blockFrames_(juce::jmax(1, blockFrames)) {
        const juce::String error = engine_.restoreScene(scene, false);
        if (error.isNotEmpty())
            throw std::runtime_error("EngineHarness: restoreScene failed: "
                                     + error.toStdString());
        engine_.prepareToPlay(blockFrames_);
        // No routing fix-up here: the restore commit resolves every cached
        // route/send index itself (rebuildRenderPlan refreshes the alignment
        // under stateLock after the strip swap), proven by the
        // "restored routes reach strips past index 0" test below.
        silent_.setSize(2, blockFrames_);
        silent_.clear();
        engine_.setTestInputFeed([this](AudioEngine::Channel& channel, int frames) {
            const auto& channels = engine_.getChannels();
            std::size_t index = channels.size();
            for (std::size_t i = 0; i < channels.size(); ++i) {
                if (channels[i].get() == &channel) {
                    index = i;
                    break;
                }
            }
            if (index >= pendingInputs_.size()) return;
            const auto& legs = pendingInputs_[index];
            const int capacity = channel.buffer.getNumSamples();
            const int n = juce::jmin(frames, capacity);
            const int l = juce::jmin(n, static_cast<int>(legs[0].size()));
            const int r = juce::jmin(n, static_cast<int>(legs[1].size()));
            if (l > 0) {
                std::copy_n(legs[0].data(), static_cast<std::size_t>(l),
                            channel.buffer.getWritePointer(0));
            }
            if (r > 0) {
                std::copy_n(legs[1].data(), static_cast<std::size_t>(r),
                            channel.buffer.getWritePointer(1));
            }
        });
    }

    // Renders one block. inputs[i] is the {left, right} stereo feed for
    // channels[i]; fewer entries (or shorter legs) than the strip/frame
    // count feed silence for the remainder.
    void renderBlock(const std::vector<std::array<std::vector<float>, 2>>& inputs) {
        pendingInputs_ = inputs;
        engine_.render(blockFrames_);
    }

    const juce::AudioBuffer<float>& output(int index) const {
        const auto& outputs = engine_.getOutputs();
        if (index < 0 || static_cast<std::size_t>(index) >= outputs.size()
            || outputs[static_cast<std::size_t>(index)] == nullptr)
            return silent_;
        return outputs[static_cast<std::size_t>(index)]->buffer;
    }

    const juce::AudioBuffer<float>& bus(int index) const {
        const auto& buses = engine_.getBuses();
        if (index < 0 || static_cast<std::size_t>(index) >= buses.size()
            || buses[static_cast<std::size_t>(index)] == nullptr)
            return silent_;
        return buses[static_cast<std::size_t>(index)]->buffer;
    }

    int numOutputs() const {
        return static_cast<int>(engine_.getOutputs().size());
    }

    int numBuses() const {
        return static_cast<int>(engine_.getBuses().size());
    }

    // Arms the engine's scene-swap fade: the next totalFrames samples ramp
    // from silence on every output (see AudioEngine::startSceneFade).
    void startSceneFade(int totalFrames) {
        engine_.startSceneFade(totalFrames);
    }

    // Attaches a plugin-free side-chain probe insert to a channel (see
    // AudioEngine::addTestSideChainProbe) and returns its insert id.
    std::uint32_t addSideChainProbe(std::uint32_t channelId,
                                    pluginrack::SideChainSource source,
                                    std::uint32_t sourceId,
                                    pluginrack::SideChainTap tap) {
        return engine_.addTestSideChainProbe(channelId, source, sourceId, tap);
    }

    // The key buffer a probe insert filled on the last render(), or nullptr
    // when the channel/insert is unknown. Read between blocks.
    const juce::AudioBuffer<float>* insertKey(std::uint32_t channelId,
                                             std::uint32_t insertId) const {
        return engine_.channelSideChainKey(channelId, insertId);
    }

    // Test-only access to the live engine for state assertions (telemetry,
    // stage diagnostics, makeScene) between blocks.
    AudioEngine& engine() { return engine_; }
    const AudioEngine& engine() const { return engine_; }

private:
    AudioEngine engine_;
    int blockFrames_;
    std::vector<std::array<std::vector<float>, 2>> pendingInputs_;
    juce::AudioBuffer<float> silent_;
};
