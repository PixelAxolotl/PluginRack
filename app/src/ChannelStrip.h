#pragma once

#include <JuceHeader.h>

#include <functional>

#include "AudioEngine.h"
#include "DeviceControl.h"
#include "DeviceMenu.h"
#include "EQWindow.h"
#include "DynamicsWindow.h"
#include "MultibandWindow.h"
#include "DeEsserWindow.h"
#include "LimiterWindow.h"
#include "FeedbackSuppressorWindow.h"
#include "SpectralDenoiserWindow.h"
#include "GeneratorWindow.h"
#include "SaturationWindow.h"
#include "ReverbWindow.h"
#include "DelayWindow.h"
#include "InsertHost.h"
#include "LevelMeter.h"
#include "AutoTrimButton.h"
#include "MeterTicker.h"
#include "MiniButton.h"
#include "PlaybackBar.h"
#include "StripDialog.h"
#include "Theme.h"
#include "ValueEditSlider.h"

class ChannelStrip final : public juce::Component, public IInsertHost {
public:
    ChannelStrip(MeterTicker& ticker, AudioEngine::Channel& channel, AudioEngine& engine);
    ~ChannelStrip() override;

    // Cached at construction: the board removes the strip by id while
    // AudioEngine::removeChannel() is freeing the Channel, so reading
    // channel.id here would be a use-after-free.
    std::uint32_t getChannelId() const noexcept { return channelId_; }

    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void refreshInserts();
    void refreshInput();
    // Re-reads the gain/pan/trim/mute/solo controls from the engine without
    // rebuilding anything. A drag in the other window (or a scene recall that
    // skips the board rebuild) moves the engine value under this strip; the
    // 4 Hz timer calls this on both boards so they converge. A control the
    // user is holding or typing into is left alone.
    void refreshControlValues();
    void openEqWindow();
    void closeEqWindow();
    void closeAllEffectWindows();
    void openDynamicsWindow(pluginrack::DynamicsEffectType type);
    void openMultibandWindow();
    void openDeEsserWindow();
    void openLimiterWindow();
    void openFeedbackSuppressorWindow();
    void openSpectralDenoiserWindow();
    void openGeneratorWindow();
    void openSaturationWindow();
    void openReverbWindow();
    void openDelayWindow();
    void refreshDynamicsButtons();

    // IInsertHost
    juce::String insertPlugin(const juce::File&, int pluginUniqueId = 0) override;
    void erasePlugin(std::uint32_t insertId) override;
    void setPluginBypass(std::uint32_t insertId, bool bypassed) override;
    void reloadPlugin(std::uint32_t insertId) override;
    void refreshAfterInsertChange() override;
    void reorderChainItem(pluginrack::ChainItem item, int targetIndex) override;
    void previewChainItem(int targetIndex) override;
    void clearChainPreview() override;
    int chainDropIndexAt(juce::Point<int> parentPoint) override;
    void setBuiltInBypass(pluginrack::ChainItem item, bool bypassed) override;
    void activateBuiltIn(pluginrack::ChainItem item) override;
    void insertBuiltIn(pluginrack::ChainItem item, int chainIndex) override;
    void eraseBuiltIn(pluginrack::ChainItem item) override;
    bool insertDoubleClicked(AudioEngine::InsertSlot* insert) override;

public:
    std::function<void()> onRemoveRequested;
    // Structural edits only (the split creates new channels, so the whole
    // board has to be rebuilt).
    std::function<void()> rebuildCallback;
    // Narrow notifications for edits this strip has already applied to itself
    // (a chain/insert change, a rename). They let the host refresh the views
    // that mirror engine state without rebuilding the mixer board, which would
    // close every strip's floating effect window and drop unrelated focus.
    std::function<void()> onInsertsChanged;
    std::function<void()> onRenamed;
    std::function<void()> onSelected;
    std::function<void()> onDoubleClicked;
    // A mixer VST row was double-clicked: the board routes this insert into
    // the rack's editor bay instead of floating a window.
    std::function<void(std::uint32_t insertId)> onInsertEditorRequested;

    // Channel reordering (mixer only): the grip at the strip's top-left reports
    // the drag in screen space; the owner maps it to a target index and owns the
    // resulting rebuild. Hidden unless the hosting board asks for it.
    std::function<void()> onDragHandleStarted;
    std::function<void(juce::Point<int> screenPosition)> onDragHandleMoved;
    std::function<void()> onDragHandleFinished;
    void setDragHandleVisible(bool visible);

    void mouseDown(const juce::MouseEvent&) override;
    void mouseDrag(const juce::MouseEvent&) override;
    void mouseUp(const juce::MouseEvent&) override;
    void mouseMove(const juce::MouseEvent&) override;
    void mouseDoubleClick(const juce::MouseEvent&) override;

private:
    void layoutSlots();
    int chainBoundaryY(int targetIndex) const;
    void applyInputMapping();
    // Recorded-track source (UNCOMPILED): the choose-file flow and the
    // transport row that replaces the input chip while a recording is the source.
    void browseForRecording();
    void chooseRecording(const juce::File& file);
    void refreshPlaybackControls();
    void splitIntoMonoChannels();
    void rebuildInputCombos(int count);
    void paintDragHandle(juce::Graphics& g) const;
    // The fader's track and thumb take the strip's identity colour, which is
    // derived from the channel hue. A hue change after the strip was built (a
    // rename dialog, a rack-side rename, a scene load) has to re-derive them -
    // the accent bar already paints from the live hue, so without this the
    // fader keeps its construction-time colour.
    void refreshColour();
    void refreshThemeColours();

    AudioEngine::Channel& channel;
    AudioEngine& audioEngine;
    const std::uint32_t channelId_;
    float appliedHue = -1.0f;
    DeviceControl deviceControl;
    MiniButton removeChannelButton{juce::String::fromUTF8("\xc3\x97")};
    MiniButton splitButton{"Split"};
    juce::Label vstHeader{"", "VST RACK"};

    juce::TextButton inputChip;
    bool inputEditing = false;
    // True while the strip's source is a recorded track. Mirrors the engine
    // (refreshed with the input) so resized() can swap the chip for transport.
    bool recordingMode_ = false;
    MiniButton playButton{juce::String::fromUTF8("\xe2\x96\xb6")};
    MiniButton stopButton{juce::String::fromUTF8("\xe2\x96\xa0")};
    MiniButton loopButton{"Loop"};
    PlaybackBar playbackBar;
    std::unique_ptr<juce::FileChooser> recordingChooser;
    juce::Rectangle<int> dragHandleBounds;
    bool dragHandleVisible = false;
    bool draggingHandle = false;
    // Mapping combos are ~30-44 px wide: JUCE's default LookAndFeel reserves
    // 30 px for the arrow, leaving no room for the text ("..."). This one
    // draws no arrow and gives the label the full width.
    class NoArrowComboLookAndFeel final : public juce::LookAndFeel_V4 {
    public:
        void drawComboBox(juce::Graphics& g, int width, int height, bool,
                          int, int, int, int, juce::ComboBox& box) override {
            juce::Rectangle<int> boxBounds(0, 0, width, height);
            g.setColour(box.findColour(juce::ComboBox::backgroundColourId));
            g.fillRoundedRectangle(boxBounds.toFloat(), 3.0f);
            g.setColour(box.findColour(juce::ComboBox::outlineColourId));
            g.drawRoundedRectangle(boxBounds.toFloat().reduced(0.5f, 0.5f), 3.0f, 1.0f);
        }
        juce::Font getComboBoxFont(juce::ComboBox&) override {
            return juce::Font(juce::FontOptions(11.0f));
        }
        void positionComboBoxText(juce::ComboBox& box, juce::Label& label) override {
            label.setBounds(1, 1, box.getWidth() - 2, box.getHeight() - 2);
            label.setFont(getComboBoxFont(box));
            label.setJustificationType(juce::Justification::centred);
        }
    };
    // Declared before the combos so it outlives them.
    NoArrowComboLookAndFeel noArrowLookAndFeel;
    juce::ComboBox modeCombo;
    juce::ComboBox inputComboA;
    juce::ComboBox inputComboB;
    // How many entries the input combos currently hold, so they are rebuilt
    // only when the device's input count or the saved mapping changes.
    int inputComboCount = 0;

    juce::OwnedArray<InsertSlotComponent> slots;
    int chainDropTarget = -1;
    int chainRowCount = 0;

    juce::Label levelLabel{"", "Level"};
    ValueEditSlider levelKnob;
    std::unique_ptr<AutoTrimButton> learnTrimButton;  // auto mic trim
    juce::Label panLabel{"", "Pan"};
    ValueEditSlider panKnob;

    juce::Label faderLabel{"", "dB"};
    ValueEditSlider faderSlider;
    LevelMeter levelMeter;

    juce::TextButton muteButton{"Mute"};
    // Record arm (session state). Shows a red dot while a take is running.
    juce::TextButton recButton{"Rec"};
    juce::TextButton soloButton{"Solo"};
    EQWindow* eqWindow = nullptr;
    DynamicsWindow* dynamicsWindow = nullptr;
    MultibandWindow* multibandWindow = nullptr;
    DeEsserWindow* deEsserWindow = nullptr;
    LimiterWindow* limiterWindow = nullptr;
    FeedbackSuppressorWindow* feedbackSuppressorWindow = nullptr;
    SpectralDenoiserWindow* spectralDenoiserWindow = nullptr;
    GeneratorWindow* generatorWindow = nullptr;
    SaturationWindow* saturationWindow = nullptr;
    ReverbWindow* reverbWindow = nullptr;
    DelayWindow* delayWindow = nullptr;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ChannelStrip)
};