#pragma once

// Device-free harness for the live AudioEngine render path
// (app/src/AudioEngine.cpp). Owns an AudioEngine, restores the given Scene
// with devices off (the same way app/tests/test_staged_commit.cpp builds the
// engine), feeds per-channel stereo input through the engine's test input
// feed, renders one block per renderBlock call, and exposes the finished
// output/bus buffers render() leaves behind. No device is opened and no
// window or message loop is needed.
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
        // A restored scene leaves every route/send cached index at its
        // default, so render() would skip any strip past index 0 (its id
        // guard fails). The app's edits resolve them; tests do it here.
        engine_.refreshRoutingForTest();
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

private:
    AudioEngine engine_;
    int blockFrames_;
    std::vector<std::array<std::vector<float>, 2>> pendingInputs_;
    juce::AudioBuffer<float> silent_;
};
