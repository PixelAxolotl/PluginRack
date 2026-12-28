#include "IoView.h"

namespace {
constexpr int kTabWidth = 96;
constexpr int kTabGap = 4; // tabs are one dense row, so they sit closer than controls
constexpr int kNoteHeight = 46;
} // namespace

IoView::IoView(AudioEngine& engine)
    : audioEngine(engine)
    , inputsBoard(engine)
    , outputsBoard(engine)
    , busesBoard(engine) {
    setOpaque(true);
    const auto styleTab = [this](juce::TextButton& tab, const juce::String& tooltip) {
        tab.setClickingTogglesState(true);
        theme::ui::styleButton(tab);
        tab.setTooltip(tooltip);
        addAndMakeVisible(tab);
    };
    styleTab(inputsTab, "Show the input channel strips");
    styleTab(outputsTab, "Show the output strips");
    styleTab(busesTab, "Show the bus strips");
    inputsTab.onClick = [this] { selectTab(Tab::Inputs); };
    outputsTab.onClick = [this] { selectTab(Tab::Outputs); };
    busesTab.onClick = [this] { selectTab(Tab::Buses); };

    inputsBoard.setSections(MixerComponent::Sections::InputsOnly);
    outputsBoard.setSections(MixerComponent::Sections::OutputsOnly);
    busesBoard.setSections(MixerComponent::Sections::BusesOnly);
    for (auto* board : { &inputsBoard, &outputsBoard, &busesBoard }) {
        board->onStructureChanged = [this] {
            if (onStructureChanged) onStructureChanged();
        };
        board->onStripStructureChanged = [this, board] {
            if (board != &inputsBoard) {
                inputsDirty_ = true;
                inputsBoard.clearStrips();
            }
            if (board != &outputsBoard) {
                outputsDirty_ = true;
                outputsBoard.clearStrips();
            }
            if (board != &busesBoard) {
                busesDirty_ = true;
                busesBoard.clearStrips();
            }
            if (onStripStructureChanged)
                onStripStructureChanged();
            else if (onStructureChanged)
                onStructureChanged();
        };
        board->onInsertsChanged = [this] {
            if (onInsertsChanged)
                onInsertsChanged();
            else if (onStructureChanged)
                onStructureChanged();
        };
        board->onDoubleClicked = [this](int id, bool isOut) {
            if (onDoubleClicked) onDoubleClicked(id, isOut);
        };
        board->onInsertEditorRequested =
            [this](std::uint32_t insertId, int id, bool isOut) {
                if (onInsertEditorRequested) onInsertEditorRequested(insertId, id, isOut);
            };
        board->onSelectionChanged = [this](int id, bool isOut) {
            if (onSelectionChanged) onSelectionChanged(id, isOut);
        };
    }
    addAndMakeVisible(inputsBoard);
    addAndMakeVisible(outputsBoard);
    addAndMakeVisible(busesBoard);

    // Defer building strips until the I/O tab is actually shown; ViewRouter
    // marks IO dirty and calls rebuild() on first visit.
    currentTab = Tab::Inputs;
    inputsTab.setToggleState(true, juce::dontSendNotification);
    outputsTab.setToggleState(false, juce::dontSendNotification);
    busesTab.setToggleState(false, juce::dontSendNotification);
    inputsBoard.setVisible(true);
    outputsBoard.setVisible(false);
    busesBoard.setVisible(false);
}

void IoView::lookAndFeelChanged() {
    for (auto* tab : { &inputsTab, &outputsTab, &busesTab })
        theme::ui::styleButton(*tab);
    repaint();
}

void IoView::selectTab(Tab tab) {
    currentTab = tab;
    inputsTab.setToggleState(tab == Tab::Inputs, juce::dontSendNotification);
    outputsTab.setToggleState(tab == Tab::Outputs, juce::dontSendNotification);
    busesTab.setToggleState(tab == Tab::Buses, juce::dontSendNotification);
    inputsBoard.setVisible(tab == Tab::Inputs);
    outputsBoard.setVisible(tab == Tab::Outputs);
    busesBoard.setVisible(tab == Tab::Buses);
    if (tab == Tab::Inputs && inputsDirty_) {
        inputsBoard.rebuild();
        inputsDirty_ = false;
    } else if (tab == Tab::Outputs && outputsDirty_) {
        outputsBoard.rebuild();
        outputsDirty_ = false;
    } else if (tab == Tab::Buses && busesDirty_) {
        busesBoard.rebuild();
        busesDirty_ = false;
    }
    activeBoard().refreshWarnings(cachedWarnings_);
    resized();
}

void IoView::markDirtyAndClearHidden() {
    inputsDirty_ = true;
    outputsDirty_ = true;
    busesDirty_ = true;
    inputsBoard.clearStrips();
    outputsBoard.clearStrips();
    busesBoard.clearStrips();
}

void IoView::closeAllEffectWindows() {
    inputsBoard.closeAllEqWindows();
    outputsBoard.closeAllEqWindows();
    busesBoard.closeAllEqWindows();
}

void IoView::dropStrip(std::uint32_t id, bool isChannel) {
    for (auto* board : { &inputsBoard, &outputsBoard, &busesBoard }) board->dropStrip(id, isChannel);
}

void IoView::rebuild() {
    inputsDirty_ = true;
    outputsDirty_ = true;
    busesDirty_ = true;
    if (currentTab == Tab::Inputs) {
        outputsBoard.clearStrips();
        busesBoard.clearStrips();
        inputsBoard.rebuild();
        inputsDirty_ = false;
    } else if (currentTab == Tab::Outputs) {
        inputsBoard.clearStrips();
        busesBoard.clearStrips();
        outputsBoard.rebuild();
        outputsDirty_ = false;
    } else {
        inputsBoard.clearStrips();
        outputsBoard.clearStrips();
        busesBoard.rebuild();
        busesDirty_ = false;
    }
    activeBoard().refreshWarnings(cachedWarnings_);
    resized();
    repaint();
}

void IoView::refreshDeviceStrips() {
    if (!inputsDirty_) inputsBoard.refreshStrips();
    if (!outputsDirty_) outputsBoard.refreshStrips();
    if (!busesDirty_) busesBoard.refreshStrips();
}

void IoView::refreshControlValues() {
    // A tab that has to be rebuilt holds no strips.
    for (auto* board : { &inputsBoard, &outputsBoard, &busesBoard }) board->refreshControlValues();
}

MixerComponent& IoView::activeBoard() {
    switch (currentTab) {
    case Tab::Inputs: return inputsBoard;
    case Tab::Outputs: return outputsBoard;
    case Tab::Buses: return busesBoard;
    }
    return inputsBoard;
}

void IoView::refreshWarnings(const pluginrack::SafetyWarnings& warnings) {
    cachedWarnings_ = warnings;
    activeBoard().refreshWarnings(cachedWarnings_);
}

void IoView::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kPagePad);

    // The tab row is the top of the page: no title band above it.
    auto tabs = area.removeFromTop(theme::ui::kControlH);
    inputsTab.setBounds(tabs.removeFromLeft(kTabWidth));
    tabs.removeFromLeft(kTabGap);
    outputsTab.setBounds(tabs.removeFromLeft(kTabWidth));
    tabs.removeFromLeft(kTabGap);
    busesTab.setBounds(tabs.removeFromLeft(kTabWidth));
    area.removeFromTop(theme::ui::kRowGap);

    // Two lines of caveat under the boards. Neither is a defect, and saying so
    // is cheaper than a user discovering it mid-session.
    noteBounds = area.removeFromBottom(kNoteHeight);
    area.removeFromBottom(theme::ui::kRowGap);

    inputsBoard.setBounds(area);
    outputsBoard.setBounds(area);
    busesBoard.setBounds(area);
}

void IoView::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    g.setColour(theme::dim());
    g.setFont(theme::ui::captionFont());
    g.drawFittedText(
        "System loopback (WASAPI) is capture-only and never owns the clock. It captures "
        "the Windows default multimedia output, so playback sent to another endpoint can "
        "read silence. \"App audio\" inputs capture one running app on any output (Windows 11, or "
        "Linux with PipeWire); "
        "the app still plays on its own output unless you mute it in Windows. Restoring a "
        "rewritten endpoint format is unit-tested only.",
        noteBounds, juce::Justification::centredLeft, 3);
}
