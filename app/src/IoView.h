#pragma once

#include <JuceHeader.h>

#include <functional>

#include "AudioEngine.h"
#include "MixerComponent.h"
#include "Theme.h"

// The I/O page: the same strips the Mixer shows, split so inputs, outputs and
// buses each get their own tab. Device assignment stays on the strips, so this
// page and the Mixer can never disagree. Round-trip measurement lives in Settings.
//
// No page header: the tabs are the only title this page needs, and the clock
// and buffer numbers are already reported in Settings > Audio status.
class IoView final : public juce::Component {
public:
    explicit IoView(AudioEngine& engine);

    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;

    // Strips hold references to engine state, so callers rebuild after any
    // structural change (add/remove/restore) and before the strips die.
    void rebuild();
    // Marks all three tabs dirty and clears every board so hidden strips never
    // hold dangling references to removed engine channels or outputs.
    void markDirtyAndClearHidden();
    // Closes every effect window on the three boards. Strips hold engine
    // references, so this must run while the engine strips are still alive.
    void closeAllEffectWindows();
    // See MixerComponent::dropStrip.
    void dropStrip(std::uint32_t id, bool isChannel);
    // Device assignments changed in the engine (a background open finished);
    // update the strips in place instead of rebuilding them.
    void refreshDeviceStrips();
    // See MixerComponent::refreshControlValues.
    void refreshControlValues();
    // Stores the shared warning result and updates the active board only.
    void refreshWarnings(const pluginrack::SafetyWarnings& warnings);

    // A strip added, removed or renamed here changes every other view.
    std::function<void()> onStructureChanged;
    // Incremental strip add/remove/reorder already applied to the active I/O
    // board; host marks mirrored views dirty without rebuilding this view.
    std::function<void()> onStripStructureChanged;
    // Strip-local insert/chain edit already applied to the active I/O strip.
    std::function<void()> onInsertsChanged;
    // Forwarded from both boards so double-click in I/O jumps to the Rack
    // like it does in the Mixer.
    std::function<void(int channelId, bool isOutput)> onSelectionChanged;
    std::function<void(int channelId, bool isOutput)> onDoubleClicked;
    // Double-clicked a VST row here: jump to the Rack with that editor docked,
    // exactly like the Mixer boards do.
    std::function<void(std::uint32_t insertId, int channelId, bool isOutput)>
        onInsertEditorRequested;

private:
    enum class Tab { Inputs, Outputs, Buses };

    void selectTab(Tab tab);
    MixerComponent& activeBoard();

    AudioEngine& audioEngine;
    pluginrack::SafetyWarnings cachedWarnings_;

    juce::TextButton inputsTab{ "Inputs" };
    juce::TextButton outputsTab{ "Outputs" };
    juce::TextButton busesTab{ "Buses" };
    MixerComponent inputsBoard;
    MixerComponent outputsBoard;
    MixerComponent busesBoard;

    Tab currentTab = Tab::Inputs;
    bool inputsDirty_ = true;
    bool outputsDirty_ = true;
    bool busesDirty_ = true;

    // Untested-hardware caveats, drawn under the boards. Kept in the paint so a
    // long sentence needs no label sizing rules of its own.
    juce::Rectangle<int> noteBounds;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(IoView)
};
