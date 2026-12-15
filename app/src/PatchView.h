#pragma once

// UNCOMPILED: app/ is Windows-only and this file was written without a
// toolchain. It mirrors RecordView.

#include <JuceHeader.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "AudioEngine.h"
#include "Theme.h"

// The Record tab's patch bay. Two sections drawn with cables:
//   RECORD     strip -> file name   (arm it and choose the file it records to)
//   PLAY BACK  file  -> channel     (choose which channel plays each file of a take)
// Nothing is stored here: arm flags and record names live in the engine (the
// record name is saved with the scene) and a file's channel is the channel's
// own playback file.
class PatchView final : public juce::Component, private juce::Timer {
public:
    explicit PatchView(AudioEngine& engine);
    ~PatchView() override;

    void resized() override;
    void paint(juce::Graphics& g) override;
    void visibilityChanged() override;
    void lookAndFeelChanged() override;

private:
    class Content final : public juce::Component {
    public:
        std::function<void(juce::Graphics&)> onPaint;
        void paint(juce::Graphics& g) override {
            if (onPaint) onPaint(g);
        }
    };

    struct RecordRow {
        AudioEngine::RecordArmEntry entry;
        juce::ToggleButton arm;
        juce::Label source;
        juce::TextEditor fileName;
    };
    struct PlayRow {
        juce::File file;
        juce::Label label;
        juce::ComboBox target;
    };
    struct ChannelNode {
        std::uint32_t id = 0;
        juce::String name;
        juce::Label label;
        juce::TextButton unplug{"Unplug"};
    };

    void timerCallback() override;
    void rebuild();
    void layoutRows();
    void paintCables(juce::Graphics& g);
    juce::String computeSignature() const;
    void chooseTarget(PlayRow& row);

    AudioEngine& audioEngine;

    juce::Viewport viewport;
    Content content;
    juce::ComboBox takeCombo;
    juce::Array<juce::File> takes;
    juce::File selectedTake;
    std::vector<AudioEngine::RecordArmEntry> channelEntries;
    std::vector<std::unique_ptr<RecordRow>> recordRows;
    std::vector<std::unique_ptr<PlayRow>> playRows;
    std::vector<std::unique_ptr<ChannelNode>> channelNodes;
    juce::String signature;
    juce::Rectangle<int> recordCaption;
    juce::Rectangle<int> playCaption;
    juce::Rectangle<int> emptyNote;
    juce::String emptyText;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PatchView)
};
