#pragma once

#include <JuceHeader.h>

#include <functional>

#include "AudioEngine.h"
#include "ChannelStrip.h"
#include "DeviceControl.h"
#include "EQWindow.h"
#include "DynamicsWindow.h"
#include "InsertHost.h"
#include "DeviceMenu.h"
#include "LevelMeter.h"
#include "SafetyStatus.h"
#include "SpectrumWindow.h"
#include "MeterTicker.h"
#include "MiniButton.h"
#include "StripDialog.h"
#include "Theme.h"
#include "SpectralDenoiserWindow.h"
#include "GeneratorWindow.h"
#include "SaturationWindow.h"
#include "ReverbWindow.h"
#include "DelayWindow.h"
#include "ValueEditSlider.h"

class MixerComponent final : public juce::Component {
public:
    // Which strip columns this board shows. The Mixer shows both; the I/O page
    // hosts one board per side so each side gets its own tab.
    enum class Sections { Both, InputsOnly, OutputsOnly, BusesOnly };

    explicit MixerComponent(AudioEngine& engine);

    void setSections(Sections sections);

    void resized() override;
    void lookAndFeelChanged() override;
    void rebuild();
    void appendChannelStrip(std::uint32_t id);
    void removeChannelStrip(std::uint32_t id);
    void appendOutputStrip(std::uint32_t id);
    void removeOutputStrip(std::uint32_t id);
    void appendBusStrip(std::uint32_t id);
    void removeBusStrip(std::uint32_t id);
    // Whichever of the three it is, with its windows, while the engine still
    // has the strip. Nothing happens when this board does not show it.
    void dropStrip(std::uint32_t id, bool isChannel);
    // Drops all strip components without rebuilding them. Used when a hidden
    // board is marked dirty so no hidden strip can retain a dangling reference
    // to a deleted engine Channel or Output.
    void clearStrips();
    // Re-reads the engine's device assignments (and their errors) into the
    // existing strips without rebuilding them. Used when a background device
    // open finishes, so a device that no longer exists turns red immediately.
    void refreshStrips();
    // Re-reads every strip's insert rows in place without rebuilding the
    // board and without firing onInsertsChanged. Used by the second window's
    // peer refresh: the originating window already notified its host, and
    // firing here would bounce the notification back across the peer link.
    // Each strip is re-laid-out like refreshAfterInsertChange does, minus
    // the notification.
    void refreshInsertRows();
    // Re-reads every strip's gain/trim/pan/mute controls from the engine.
    // No rebuilds, no notifications. The 4 Hz timer calls this on both
    // boards so a drag in one window converges in the other.
    void refreshControlValues();
    // Updates the accessible warning bar from the engine's cached meters and
    // routing; never changes the mix.
    void refreshWarnings(const pluginrack::SafetyWarnings& warnings);

    // Closes every open channel/output EQ window synchronously. Call this
    // while the engine strips are still alive (before any removeChannel /
    // removeOutput): the strips hold Channel&/Output& refs and their EQ
    // windows call back into those refs on destruction (analyzerTap), so
    // destroying the engine strips first and rebuilding after would leave
    // the teardown reading freed channels/outputs.
    void closeAllEqWindows();

    // Full structural change: a split or reorder rebuilt the board. Hosts
    // refresh everything, including rebuilding the mixer board if needed.
    std::function<void()> onStructureChanged;
    // Incremental strip add/remove that this board already applied to itself.
    // Hosts refresh mirrored views without rebuilding this board.
    std::function<void()> onStripStructureChanged;
    // Strip-local change (a chain edit or a rename) that the strip already
    // applied to itself. Hosts must refresh the views that mirror engine state
    // (rack, routing, saves) but must NOT rebuild the mixer board: that would
    // close every strip's floating effect window and drop unrelated focus.
    std::function<void()> onInsertsChanged;
    std::function<void(int channelId, bool isOutput)> onSelectionChanged;
    std::function<void(int channelId, bool isOutput)> onDoubleClicked;
    // Double-clicked a VST row: jump to the rack with that insert's editor
    // docked. Strip id and isOutput say which rack page owns the insert.
    std::function<void(std::uint32_t insertId, int channelId, bool isOutput)>
        onInsertEditorRequested;

private:
    class OutputStrip final : public juce::Component, public IInsertHost {
    public:
        // Output EQ is keyed by scene-order position (Task 3 asymmetry), so the
        // strip captures its index at construction; rebuild() recreates strips
        // whenever the structure changes, keeping it fresh.
        OutputStrip(MeterTicker& ticker, AudioEngine::Output& output, AudioEngine& engine,
                    bool isBus = false);
        ~OutputStrip() override;
        // Cached at construction for the same reason as ChannelStrip: the
        // board removes the strip by id while the engine frees the Output.
        std::uint32_t getOutputId() const noexcept { return outputId_; }
        juce::String getStripName() const { return output.name; }
        void resized() override;
        void paint(juce::Graphics& g) override;
        void lookAndFeelChanged() override;
        void refresh();
        // In-place insert-row refresh without notifications (no onInsertsChanged
        // bounce). Public like ChannelStrip::refreshInserts so the board can
        // refresh a peer window's rows; the notification stays private to the
        // strip's own refreshAfterInsertChange path.
        void refreshInserts();
        // Re-reads the gain/trim/mute controls from the engine (see
        // ChannelStrip::refreshControlValues). Dragged or focused controls
        // are left alone.
        void refreshControlValues();
        // The gain slider takes the strip's identity colour, derived from the
        // output hue; a hue change after construction (a rename dialog, a
        // rack-side rename, a scene load) has to re-derive it, because the
        // accent bar paints from the live hue.
        void refreshColour();
        void openEqWindow();
        void engageEq(); // see ChannelStrip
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

        std::function<void()> onRemoveRequested;
        // Narrow notifications: the strip has already refreshed its own chain,
        // so the board only refreshes the mirrored views (a rename also
        // updates the channel strips' routing chips in place).
        std::function<void()> onInsertsChanged;
        std::function<void()> onRenamed;
        std::function<void()> onDeviceChanged;
        std::function<void()> onSelected;
        std::function<void()> onDoubleClicked;
        // A mixer VST row was double-clicked: the board routes this insert
        // into the rack's editor bay instead of floating a window.
        std::function<void(std::uint32_t insertId)> onInsertEditorRequested;

        void mouseDown(const juce::MouseEvent&) override;
        void mouseDoubleClick(const juce::MouseEvent&) override;
        void mouseDrag(const juce::MouseEvent&) override;
        void mouseUp(const juce::MouseEvent&) override;
        void mouseMove(const juce::MouseEvent&) override;

        // Output reordering: the top-left grip reports the drag in screen space
        // and the board maps it to an insertion index, exactly like the input
        // strips' handle.
        void setDragHandleVisible(bool visible);
        std::function<void()> onDragHandleStarted;
        std::function<void(juce::Point<int> screenPosition)> onDragHandleMoved;
        std::function<void()> onDragHandleFinished;

    private:
        int chainBoundaryY(int targetIndex) const;
        void paintDragHandle(juce::Graphics& g) const;

        juce::Rectangle<int> dragHandleBounds;
        bool dragHandleVisible = false;
        bool draggingHandle = false;

        AudioEngine::Output& output;
            AudioEngine& audioEngine;
        const bool bus;
        const std::uint32_t outputId_;
        float appliedHue = -1.0f;
        DeviceControl deviceControl;
        MiniButton removeOutputButton{juce::String::fromUTF8("\xc3\x97")};
        juce::ComboBox modeCombo;
        MiniButton flipButton{"Flip"};
        MiniButton spectrumButton{"Spec"};
        std::unique_ptr<SpectrumWindow> spectrumWindow;
        juce::OwnedArray<InsertSlotComponent> slots;
        int chainDropTarget = -1;
        int chainRowCount = 0;
        juce::Label vstHeader{"", "VST RACK"};
        ValueEditSlider gainSlider;
        ValueEditSlider trimSlider;
        juce::Label trimLabel{"", "TRIM"};
        LevelMeter meter;
        juce::TextButton muteButton{"Mute"};
        juce::TextButton recButton{"Rec"};
        EQWindow* eqWindow = nullptr;
        DynamicsWindow* dynamicsWindow = nullptr;
        MultibandWindow* multibandWindow = nullptr;
        DeEsserWindow* deEsserWindow = nullptr;
        LimiterWindow* limiterWindow = nullptr;
        FeedbackSuppressorWindow* feedbackSuppressorWindow = nullptr;
        DelayWindow* delayWindow = nullptr;
        ReverbWindow* reverbWindow = nullptr;
        SaturationWindow* saturationWindow = nullptr;
        SpectralDenoiserWindow* spectralDenoiserWindow = nullptr;
        GeneratorWindow* generatorWindow = nullptr;    };

    // Asks before a strip is removed; runs onConfirmed only on "Remove".
    void confirmStripRemoval(const juce::String& kind, const juce::String& name,
                             std::function<void()> onConfirmed);
    ChannelStrip* createChannelStrip(AudioEngine::Channel& ch);
    OutputStrip* createOutputStrip(AudioEngine::Output& out);
    OutputStrip* createBusStrip(AudioEngine::Bus& bus);
    int channelIndexForId(std::uint32_t id) const;
    int outputIndexForId(std::uint32_t id) const;
    int busIndexForId(std::uint32_t id) const;
    void rebuildChannelStrips();
    void rebuildOutputStrips();
    void rebuildBusStrips();
    void notifyStripStructureChanged();
    // Routes a strip-local edit to the narrow host notification. Hosts that
    // have not wired it yet keep the previous full-structure notification.
    void notifyInsertsChanged();
    void layoutChannelStrips(juce::Rectangle<int> viewportBounds);
    void layoutOutputStrips(juce::Rectangle<int> panelBounds);
    void layoutBusStrips(juce::Rectangle<int> panelBounds);
    void updateChannelDrag(juce::Point<int> screenPosition);
    void finishChannelDrag(std::uint32_t channelId, int sourceIndex);
    void updateOutputDrag(juce::Point<int> screenPosition);
    void finishOutputDrag(std::uint32_t outputId, int sourceIndex);
    // Boundary index (0..count) in the pre-move list -> the index the engine
    // inserts at after removal. Dropping to the right of the dragged strip's
    // own slot shifts by one.
    static int moveTargetIndex(int insertionIndex, int sourceIndex, int count);
    // X of the light-blue insertion bar for a boundary, always inside the
    // gutter so the neighbouring strips cannot paint over it.
    static float insertionBarX(int insertionIndex, int inset, int step, int gap);

    // Hosts the strips and paints the light-blue insertion bar while one is
    // dragged by its handle (same marker vocabulary as the VST chain drag).
    class StripLane final : public juce::Component {
    public:
        void paint(juce::Graphics& g) override;
        float dropMarkerX = -1.0f;
    };

    AudioEngine& audioEngine;
    Sections sections_ = Sections::Both;
    juce::TextButton addChannelButton{"+ Ch"};
    juce::TextButton addBusButton{"+ Bus"};
    juce::TextButton addOutputButton{"+ Out"};
    juce::Label inputHeader{"", "INPUTS"};
    SafetyWarningBar warningBar;
    juce::Viewport channelViewport;
    StripLane stripContent;
    int channelInsertIndex = -1;
    // One beat for every meter on the board; declared before the strips so it
    // outlives them.
    MeterTicker meterTicker;
    juce::OwnedArray<ChannelStrip> strips;

    juce::Component masterPanel;
    juce::Label masterHeader{"", "OUTPUTS"};
    juce::Viewport masterViewport;
    StripLane masterContent;
    int outputInsertIndex = -1;
    juce::OwnedArray<OutputStrip> outputStrips;

    juce::Component busPanel;
    juce::Label busHeader{"", "BUSES"};
    juce::Viewport busViewport;
    StripLane busContent;
    juce::OwnedArray<OutputStrip> busStrips;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MixerComponent)
};