#include "RackView.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "EffectEdits.h"
#include "OpenEffectWindows.h"
#include "MultibandCurveComponent.h"
#include "NativeThumbnail.h"
#include "SafeMode.h"

namespace {
constexpr int kSlotGap = 4;
constexpr int kSlotInset = 4;
// Newest samples the dynamics thumbnails measure their level over; same
// window the dynamics panel uses.
constexpr int kLevelFrames = 512;
// Editor hosts kept warm ahead of the click, per selected chain. Each host is
// a full plugin instance (~125 MB measured), so the budget follows the chain
// length but stops at a ceiling for very long chains.
constexpr int kPrewarmCeiling = 8;
} // namespace

RackView::RackView(AudioEngine& engine) : audioEngine(engine), sideChainBar(engine) {
    setOpaque(true);
    nameLabel.setJustificationType(juce::Justification::centredLeft);
    nameLabel.setFont(juce::Font(juce::FontOptions(14.0f, juce::Font::bold)));
    nameLabel.setColour(juce::Label::textColourId, theme::text());
    nameLabel.setTooltip("Right-click to rename");
    // The label keeps its default click interception and forwards its own
    // events here: the label must see the mouse for the tooltip, and
    // RackView::mouseDown needs e.originalComponent == &nameLabel for the
    // rename. JUCE de-duplicates the listener list, so the parent callback
    // fires once, not again via propagation.
    nameLabel.addMouseListener(this, false);
    addAndMakeVisible(nameLabel);

    subLabel.setJustificationType(juce::Justification::centredLeft);
    subLabel.setFont(juce::Font(juce::FontOptions(11.0f)));
    subLabel.setColour(juce::Label::textColourId, theme::dim());
    addAndMakeVisible(subLabel);
    outputHeader.setColour(juce::Label::textColourId, theme::amber());

    gainCaption.setText("Gain", juce::dontSendNotification);
    gainCaption.setJustificationType(juce::Justification::centred);
    gainCaption.setFont(juce::Font(juce::FontOptions(10.0f)));
    gainCaption.setColour(juce::Label::textColourId, theme::dim());
    addAndMakeVisible(gainCaption);

    gainSlider.setSliderStyle(juce::Slider::LinearVertical);
    gainSlider.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 64, 20);
    gainSlider.setRange(-60.0, 12.0, 0.1);
    gainSlider.setWheelStep(3.0); // 3 dB per notch
    gainSlider.setTextValueSuffix(" dB");
    gainSlider.setDoubleClickReturnValue(true, 0.0);
    gainSlider.setColour(juce::Slider::trackColourId, theme::deepGreen());
    gainSlider.setColour(juce::Slider::backgroundColourId, theme::strip());
    gainSlider.setColour(juce::Slider::thumbColourId, theme::green());
    gainSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    gainSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    gainSlider.onValueChange = [this] {
        const float v = static_cast<float>(gainSlider.getValue());
        if (auto* ch = currentChannel()) audioEngine.setChannelGain(ch->id, v);
        else if (auto* out = currentOutput()) audioEngine.setOutputGain(out->id, v);
    };
    addAndMakeVisible(gainSlider);
    gainSlider.setName("Gain");

    trimCaption.setText("Trim", juce::dontSendNotification);
    trimCaption.setJustificationType(juce::Justification::centred);
    trimCaption.setFont(juce::Font(juce::FontOptions(10.0f)));
    trimCaption.setColour(juce::Label::textColourId, theme::dim());
    addAndMakeVisible(trimCaption);

    trimKnob.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    trimKnob.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 60, 20);
    trimKnob.setRange(-12.0, 12.0, 0.1);
    trimKnob.setTextValueSuffix(" dB");
    trimKnob.setDoubleClickReturnValue(true, 0.0);
    trimKnob.setColour(juce::Slider::rotarySliderFillColourId, theme::green());
    trimKnob.setColour(juce::Slider::rotarySliderOutlineColourId, theme::deepGreen());
    trimKnob.setColour(juce::Slider::textBoxTextColourId, theme::text());
    trimKnob.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    trimKnob.onValueChange = [this] {
        if (auto* ch = currentChannel())
            audioEngine.setChannelTrim(ch->id, static_cast<float>(trimKnob.getValue()));
    };
    addAndMakeVisible(trimKnob);
    trimKnob.setName("Trim");

    learnTrimButton = std::make_unique<AutoTrimButton>(audioEngine, [this]() -> std::uint32_t {
        auto* ch = currentChannel();
        return ch != nullptr ? ch->id : 0u;
    });
    learnTrimButton->onTrimApplied = [this](float v) {
        trimKnob.setValue(v, juce::dontSendNotification);
    };
    addAndMakeVisible(*learnTrimButton);

    panCaption.setText("Pan", juce::dontSendNotification);
    panCaption.setJustificationType(juce::Justification::centred);
    panCaption.setFont(juce::Font(juce::FontOptions(10.0f)));
    panCaption.setColour(juce::Label::textColourId, theme::dim());
    addAndMakeVisible(panCaption);

    panSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    panSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 60, 20);
    panSlider.setRange(-1.0, 1.0, 0.01);
    panSlider.setDoubleClickReturnValue(true, 0.0);
    panSlider.setColour(juce::Slider::rotarySliderFillColourId, theme::cyan());
    panSlider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
    panSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    panSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    panSlider.onValueChange = [this] {
        if (auto* ch = currentChannel())
            audioEngine.setChannelPan(ch->id, static_cast<float>(panSlider.getValue()));
    };
    addAndMakeVisible(panSlider);
    panSlider.setName("Pan");

    for (auto* b : {&muteButton, &soloButton}) {
        b->setClickingTogglesState(true);
        addAndMakeVisible(*b);
    }
    muteButton.setColour(juce::TextButton::buttonColourId, theme::control());
    muteButton.setColour(juce::TextButton::buttonOnColourId, theme::red());
    muteButton.setColour(juce::TextButton::textColourOffId, theme::text());
    muteButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::red()));
    muteButton.onClick = [this] {
        const bool muted = muteButton.getToggleState();
        if (auto* ch = currentChannel()) audioEngine.setChannelMuted(ch->id, muted);
        else if (auto* out = currentOutput()) audioEngine.setOutputMuted(out->id, muted);
    };
    soloButton.setColour(juce::TextButton::buttonColourId, theme::control());
    soloButton.setColour(juce::TextButton::buttonOnColourId, theme::amber());
    soloButton.setColour(juce::TextButton::textColourOffId, theme::text());
    soloButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::amber()));
    soloButton.onClick = [this] {
        if (auto* ch = currentChannel()) audioEngine.setChannelSoloed(ch->id, soloButton.getToggleState());
    };

    mixerButton.setColour(juce::TextButton::buttonColourId, theme::control());
    mixerButton.setColour(juce::TextButton::textColourOffId, theme::cyan());
    mixerButton.setTooltip("Show this chain in the Mixer view");
    mixerButton.onClick = [this] { jumpToMixer(); };
    addAndMakeVisible(mixerButton);

    channelCombo.onChange = [this] {
        const int i = channelCombo.getSelectedItemIndex();
        if (i < 0 || i >= (int)comboIds.size()) return;
        const int newId = comboIds[(size_t)i];
        const bool newOut = comboIsOutput[(size_t)i] != 0;
        if (newId == selectedId && newOut == selectedIsOutput) return;
        closeEffectWindows();
        closeEqWindow();
        closeDynamicsWindow();
        selectedId = newId;
        selectedIsOutput = newOut;
        // Same take-over rule as setSelectedChannel above.
        pin_.onLocalSelect();
        focusedInsertId = 0;
        inputEditing = false;
        rebuild();
    };
    channelCombo.getProperties().set("fontPx", 15.0f);
    channelCombo.getProperties().set("fontBold", true);
    addAndMakeVisible(channelCombo);
    channelCombo.setColour(juce::ComboBox::backgroundColourId, theme::control());
    channelCombo.setColour(juce::ComboBox::textColourId, theme::text());
    channelCombo.setColour(juce::ComboBox::arrowColourId, theme::dim());
    channelCombo.setColour(juce::ComboBox::outlineColourId, theme::border());

    inputChip.setColour(juce::TextButton::buttonColourId, theme::control());
    inputChip.setColour(juce::TextButton::buttonOnColourId, theme::line());
    inputChip.setColour(juce::TextButton::textColourOffId, theme::text());
    inputChip.setColour(juce::TextButton::textColourOnId, theme::text());
    inputChip.setClickingTogglesState(true);
    inputChip.setTooltip("Input channels - click to change");
    inputChip.onClick = [this] {
        inputEditing = inputChip.getToggleState();
        refreshInputControls();
        resized();
    };
    addAndMakeVisible(inputChip);

    modeCombo.addItem("MONO", 1);
    modeCombo.addItem("ST", 2);
    inputComboA.setTooltip("Physical input for this channel (1-based)");
    inputComboB.setTooltip("Physical input for the right side (1-based)");
    const auto styleInputCombo = [this](juce::ComboBox& combo) {
        combo.setColour(juce::ComboBox::backgroundColourId, theme::control());
        combo.setColour(juce::ComboBox::textColourId, theme::text());
        combo.setColour(juce::ComboBox::arrowColourId, theme::dim());
        combo.setColour(juce::ComboBox::outlineColourId, theme::border());
        combo.onChange = [this] { applyInputMapping(); };
        addAndMakeVisible(combo);
    };
    styleInputCombo(modeCombo);
    styleInputCombo(inputComboA);
    styleInputCombo(inputComboB);
    inputChip.setVisible(false);
    modeCombo.setVisible(false);
    inputComboA.setVisible(false);
    inputComboB.setVisible(false);

    const auto styleSectionHeader = [this](juce::Label& label, const juce::String& text) {
        label.setText(text, juce::dontSendNotification);
        label.setJustificationType(juce::Justification::centredLeft);
        label.setFont(juce::Font(juce::FontOptions(11.0f, juce::Font::bold)));
        label.setColour(juce::Label::textColourId, theme::dim());
        addAndMakeVisible(label);
    };
    // Two different concepts live in this column: the channel's own processors
    // and the VST inserts, so they get their own headings.
    styleSectionHeader(insertsHeader, "Inserts");

    chainMarker.setColour(juce::Label::backgroundColourId, theme::cyan());
    chainMarker.setInterceptsMouseClicks(false, false);
    slotContent.addAndMakeVisible(chainMarker);

    slotViewport.setViewedComponent(&slotContent, false);
    slotViewport.setScrollBarsShown(true, false);
    addAndMakeVisible(slotViewport);

    noEditorLabel.setJustificationType(juce::Justification::centred);
    noEditorLabel.setFont(theme::ui::bodyFont());
    noEditorLabel.setColour(juce::Label::textColourId, theme::text());
    editorHolder.addAndMakeVisible(noEditorLabel);

    noEditorBypass.setClickingTogglesState(true);
    noEditorBypass.setColour(juce::TextButton::buttonColourId, theme::control());
    noEditorBypass.setColour(juce::TextButton::buttonOnColourId, theme::amber());
    noEditorBypass.setColour(juce::TextButton::textColourOffId, theme::text());
    noEditorBypass.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::amber()));
    noEditorBypass.setTooltip("Bypass the focused plugin");
    noEditorBypass.onClick = [this] { setPluginBypass(focusedInsertId, noEditorBypass.getToggleState()); };
    editorHolder.addAndMakeVisible(noEditorBypass);

    editorViewport.setViewedComponent(&editorHolder, false);
    editorViewport.setScrollBarsShown(true, true);
    addAndMakeVisible(editorViewport);

    sideChainBar.onBusesChanged = [this] {
        if (onStructureChanged) onStructureChanged();
    };
    addChildComponent(sideChainBar);

    outputHeader.setText("Output", juce::dontSendNotification);
    outputHeader.setJustificationType(juce::Justification::centredLeft);
    outputHeader.setFont(theme::ui::itemFont());
    outputHeader.setColour(juce::Label::textColourId, theme::amber());
    addAndMakeVisible(outputHeader);
    outputHolder.setOpaque(false);
    outputHolder.setWantsKeyboardFocus(false);
    outputViewport.setViewedComponent(&outputHolder, false);
    outputViewport.setScrollBarsShown(true, false);
    addAndMakeVisible(outputViewport);
    addAndMakeVisible(sourceList);

    emptyLabel.setText("No chains yet - add a channel or output in the Mixer view.",
                       juce::dontSendNotification);
    emptyLabel.setJustificationType(juce::Justification::centred);
    emptyLabel.setFont(theme::ui::bodyFont());
    emptyLabel.setColour(juce::Label::textColourId, theme::dim());
    emptyLabel.setVisible(false);
    addAndMakeVisible(emptyLabel);

    addAndMakeVisible(touchBar);

    tapLeft.assign(static_cast<std::size_t>(MiniSpectrum::kFftSize), 0.0f);
    tapRight.assign(static_cast<std::size_t>(MiniSpectrum::kFftSize), 0.0f);
}

void RackView::lookAndFeelChanged() {
    nameLabel.setColour(juce::Label::textColourId, theme::text());
    subLabel.setColour(juce::Label::textColourId, theme::dim());
    outputHeader.setColour(juce::Label::textColourId, theme::amber());
    gainCaption.setColour(juce::Label::textColourId, theme::dim());

    const auto* ch = currentChannel();
    const auto* out = currentOutput();
    const float hue = ch != nullptr ? ch->colourHue
                                    : (out != nullptr ? out->colourHue : 0.0f);
    const auto stripAccent = theme::stripColour(hue);
    gainSlider.setColour(juce::Slider::trackColourId, stripAccent);
    gainSlider.setColour(juce::Slider::backgroundColourId, theme::strip());
    gainSlider.setColour(juce::Slider::thumbColourId, stripAccent);
    gainSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    gainSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());

    trimCaption.setColour(juce::Label::textColourId, theme::dim());
    trimKnob.setColour(juce::Slider::rotarySliderFillColourId, theme::green());
    trimKnob.setColour(juce::Slider::rotarySliderOutlineColourId, theme::deepGreen());
    trimKnob.setColour(juce::Slider::textBoxTextColourId, theme::text());
    trimKnob.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());

    panCaption.setColour(juce::Label::textColourId, theme::dim());
    panSlider.setColour(juce::Slider::rotarySliderFillColourId, theme::cyan());
    panSlider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
    panSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    panSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());

    muteButton.setColour(juce::TextButton::buttonColourId, theme::control());
    muteButton.setColour(juce::TextButton::buttonOnColourId, theme::red());
    muteButton.setColour(juce::TextButton::textColourOffId, theme::text());
    muteButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::red()));

    soloButton.setColour(juce::TextButton::buttonColourId, theme::control());
    soloButton.setColour(juce::TextButton::buttonOnColourId, theme::amber());
    soloButton.setColour(juce::TextButton::textColourOffId, theme::text());
    soloButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::amber()));

    mixerButton.setColour(juce::TextButton::buttonColourId, theme::control());
    mixerButton.setColour(juce::TextButton::textColourOffId, theme::cyan());

    for (auto* combo : {&channelCombo, &modeCombo, &inputComboA, &inputComboB}) {
        combo->setColour(juce::ComboBox::backgroundColourId, theme::control());
        combo->setColour(juce::ComboBox::textColourId, theme::text());
        combo->setColour(juce::ComboBox::arrowColourId, theme::dim());
        combo->setColour(juce::ComboBox::outlineColourId, theme::border());
    }

    inputChip.setColour(juce::TextButton::buttonColourId, theme::control());
    inputChip.setColour(juce::TextButton::buttonOnColourId, theme::line());
    inputChip.setColour(juce::TextButton::textColourOffId, theme::text());
    inputChip.setColour(juce::TextButton::textColourOnId, theme::text());

    insertsHeader.setColour(juce::Label::textColourId, theme::dim());
    chainMarker.setColour(juce::Label::backgroundColourId, theme::cyan());

    noEditorLabel.setColour(juce::Label::textColourId, theme::text());
    noEditorBypass.setColour(juce::TextButton::buttonColourId, theme::control());
    noEditorBypass.setColour(juce::TextButton::buttonOnColourId, theme::amber());
    noEditorBypass.setColour(juce::TextButton::textColourOffId, theme::text());
    noEditorBypass.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::amber()));

    emptyLabel.setColour(juce::Label::textColourId, theme::dim());

    const auto& outputs = audioEngine.getOutputs();
    for (int i = 0; i < outputButtons.size() && i < static_cast<int>(outputs.size()); ++i) {
        auto* btn = outputButtons[i];
        const auto chipOn = theme::stripColour(outputs[static_cast<std::size_t>(i)]->colourHue);
        btn->setColour(juce::TextButton::buttonColourId, theme::control());
        btn->setColour(juce::TextButton::buttonOnColourId, chipOn);
        btn->setColour(juce::TextButton::textColourOffId, theme::text());
        btn->setColour(juce::TextButton::textColourOnId, theme::onAccent(chipOn));
    }

    sourceList.repaint();
    repaint();
}

RackView::~RackView() {
    nameLabel.removeMouseListener(this);
    stopTimer();
    releaseMiniTap();
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();
    // Drop any pending capture before the editor it captures goes away. The
    // worker itself is shared and outlives this view.
    thumbnailWorker.clearRequest();
    closeDockedEditor();
}

std::uint32_t RackView::selectedChainId() const {
    return selectedId < 0 ? 0 : static_cast<std::uint32_t>(selectedId);
}

void RackView::setSelectedChannel(int channelId, bool isOutput) {
    // Cleared first, before the same-channel early return: a local strip
    // click on the already-selected channel still fires selection, and that
    // intent takes over. Mirrored picks never reach a pinned rack (the host
    // checks selectionPinned first), so this only ever sees local intent.
    const bool wasPinned = pin_.onLocalSelect();
    if (channelId == selectedId && isOutput == selectedIsOutput && channelId >= 0) {
        // Nothing else changes on this path, so the header keeps showing
        // the stale "- pinned" suffix unless it is refreshed here.
        if (wasPinned) refreshHeader();
        return;
    }
    closeEffectWindows();
    closeEqWindow();
    // The dynamics panel is bound to the strip it was opened on; leaving it up
    // would push its edits into whatever strip becomes selected next.
    closeDynamicsWindow();
    selectedId = channelId;
    selectedIsOutput = isOutput;
    focusedInsertId = 0;
    inputEditing = false;
    if (isVisible()) {
        rebuildDeferred_ = false;
        rebuild();
    } else {
        rebuildDeferred_ = true;
    }
}

void RackView::openInsertEditor(std::uint32_t insertId) {
    if (auto* insert = findInsertById(insertId)) insertActivated(insert);
}

AudioEngine::Channel* RackView::currentChannel() const {
    if (selectedIsOutput || selectedId < 0) return nullptr;
    return audioEngine.getChannelById(static_cast<std::uint32_t>(selectedId));
}

AudioEngine::Output* RackView::currentOutput() const {
    if (!selectedIsOutput || selectedId < 0) return nullptr;
    const auto id = static_cast<std::uint32_t>(selectedId);
    if (auto* out = audioEngine.getOutputById(id)) return out;
    return audioEngine.getBusById(id);
}

const std::vector<std::unique_ptr<AudioEngine::InsertSlot>>* RackView::currentInserts() const {
    if (selectedId < 0) return nullptr;
    const auto id = static_cast<std::uint32_t>(selectedId);
    if (!selectedIsOutput) {
        for (const auto& ch : audioEngine.getChannels())
            if (ch->id == id) return &ch->inserts;
    } else {
        for (const auto& out : audioEngine.getOutputs())
            if (out->id == id) return &out->inserts;
        for (const auto& bus : audioEngine.getBuses())
            if (bus->id == id) return &bus->inserts;
    }
    return nullptr;
}

AudioEngine::InsertSlot* RackView::findInsert(std::uint32_t insertId) {
    const auto* inserts = currentInserts();
    if (inserts == nullptr) return nullptr;
    for (const auto& insert : *inserts) {
        if (insert->id == insertId) return insert.get();
    }
    return nullptr;
}

void RackView::ensureSelection() {
    const auto id = selectedId < 0 ? 0 : static_cast<std::uint32_t>(selectedId);
    bool ok = false;
    if (selectedId >= 0) {
        ok = selectedIsOutput
                 ? (audioEngine.getOutputById(id) != nullptr
                    || audioEngine.getBusById(id) != nullptr)
                 : audioEngine.getChannelById(id) != nullptr;
    }
    if (!ok) {
        // Resolve the replacement first but keep it in locals: the closes below
        // mute taps on currentChannel()/currentOutput(), so they must run while
        // the *old* strip is still selected. Assigning selectedId/selectedIsOutput
        // earlier would leave the old strip's taps armed and mute the new one's.
        auto fallbackId = -1;
        auto fallbackIsOutput = selectedIsOutput;
        if (!audioEngine.getChannels().empty()) {
            fallbackId = static_cast<int>(audioEngine.getChannels().front()->id);
            fallbackIsOutput = false;
        } else if (!audioEngine.getOutputs().empty()) {
            fallbackId = static_cast<int>(audioEngine.getOutputs().front()->id);
            fallbackIsOutput = true;
        }
        if (fallbackId != selectedId || fallbackIsOutput != selectedIsOutput) {
            // Every panel is bound to the strip it was opened on, so a
            // selection that moves takes all of them down, not just the EQ.
            closeEffectWindows();
            closeEqWindow();
            closeDynamicsWindow();
            focusedInsertId = 0;
        }
        selectedId = fallbackId;
        selectedIsOutput = fallbackIsOutput;
        // The pin belonged to the removed strip: a fallback must never
        // inherit it (the header's dead-pin check is only the backstop).
        pin_.onFallback();
    }
}

void RackView::rebuildChannelCombo() {
    channelCombo.clear();
    comboIds.clear();
    comboIsOutput.clear();
    int item = 1;
    for (const auto& ch : audioEngine.getChannels()) {
        channelCombo.addItem(ch->name, item++);
        comboIds.push_back((int)ch->id);
        comboIsOutput.push_back(0);
    }
    for (const auto& out : audioEngine.getOutputs()) {
        channelCombo.addItem(out->name + " (out)", item++);
        comboIds.push_back((int)out->id);
        comboIsOutput.push_back(1);
    }
    for (const auto& bus : audioEngine.getBuses()) {
        channelCombo.addItem(bus->name + " (bus)", item++);
        comboIds.push_back((int)bus->id);
        comboIsOutput.push_back(1);
    }
    // select current without firing onChange
    for (size_t i = 0; i < comboIds.size(); ++i) {
        if (comboIds[i] == selectedId && (comboIsOutput[i] != 0) == selectedIsOutput) {
            channelCombo.setSelectedItemIndex((int)i, juce::dontSendNotification);
            break;
        }
    }
}

void RackView::refreshHeader() {
    auto* ch = currentChannel();
    auto* out = currentOutput();

    // Fader in the selected chain's own identity colour.
    const float hue = ch != nullptr ? ch->colourHue
                                  : (out != nullptr ? out->colourHue : 0.0f);
    const auto accent = theme::stripColour(hue);
    gainSlider.setColour(juce::Slider::trackColourId, accent);
    gainSlider.setColour(juce::Slider::thumbColourId, accent);

    meter.reset();
    if (ch != nullptr) {
        nameLabel.setText(ch->name, juce::dontSendNotification);
        const auto deviceState = audioEngine.getChannelDeviceState(ch->id);
        juce::String sub = deviceState.deviceName.isNotEmpty() ? deviceState.deviceName
                                                               : juce::String("No input");
        sub += ch->layout == pluginrack::ChannelLayout::Mono ? " - Mono" : " - Stereo";
        subLabel.setText(sub, juce::dontSendNotification);
        modeCombo.setSelectedId(ch->layout == pluginrack::ChannelLayout::Mono ? 1 : 2,
                                juce::dontSendNotification);
        refreshInputControls();
        gainSlider.setValue(ch->gainDb.get(), juce::dontSendNotification);
        trimKnob.setValue(ch->trimDb.get(), juce::dontSendNotification);
        learnTrimButton->syncToChannel();
        panSlider.setValue(ch->pan.get(), juce::dontSendNotification);
        muteButton.setToggleState(ch->muted.get(), juce::dontSendNotification);
        soloButton.setToggleState(ch->soloed.get(), juce::dontSendNotification);
        soloButton.setVisible(true);
        panCaption.setVisible(true);
        panSlider.setVisible(true);
        trimCaption.setVisible(true);
        trimKnob.setVisible(true);
        learnTrimButton->setVisible(true);
        meter = std::make_unique<LevelMeter>(meterTicker, gainSlider, ch->peakL, ch->peakR,
                                             ch->rmsL, ch->rmsR, &ch->lufs,
                                             &ch->extraMeters);
        meter->setStereo(ch->layout != pluginrack::ChannelLayout::Mono);
    } else if (out != nullptr) {
        nameLabel.setText(out->name, juce::dontSendNotification);
        if (isSelectedBus()) {
            subLabel.setText("Bus - summed from its sends", juce::dontSendNotification);
        } else {
            const auto deviceName = audioEngine.getOutputDeviceState(out->id).deviceName;
            subLabel.setText(deviceName.isNotEmpty() ? deviceName : juce::String("No device"),
                             juce::dontSendNotification);
        }
        inputEditing = false;
        inputChip.setVisible(false);
        modeCombo.setVisible(false);
        inputComboA.setVisible(false);
        inputComboB.setVisible(false);
        gainSlider.setValue(out->gainDb.get(), juce::dontSendNotification);
        muteButton.setToggleState(out->muted.get(), juce::dontSendNotification);
        soloButton.setVisible(false);
        panCaption.setVisible(false);
        panSlider.setVisible(false);
        trimCaption.setVisible(false);
        trimKnob.setVisible(false);
        learnTrimButton->setVisible(false);
        meter = std::make_unique<LevelMeter>(meterTicker, gainSlider, out->peakL, out->peakR,
                                             out->rmsL, out->rmsR, nullptr,
                                             &out->extraMeters, &out->programLoudness);
        meter->setStereo(out->layout != pluginrack::ChannelLayout::Mono);
    }
    // Pinned to a removed channel the engine no longer knows: release rather
    // than show a stuck pin on an empty page.
    if (ch == nullptr && out == nullptr) pin_.onChannelMissing();
    if (pin_.pinned)
        subLabel.setText(subLabel.getText() + " - pinned", juce::dontSendNotification);
    if (meter != nullptr) addAndMakeVisible(*meter);
}

void RackView::rebuildInputCombos(int count) {
    if (count == inputComboCount) return;
    inputComboCount = count;
    inputComboA.clear(juce::dontSendNotification);
    inputComboB.clear(juce::dontSendNotification);
    for (int i = 1; i <= count; ++i) {
        inputComboA.addItem("A" + juce::String(i), i);
        inputComboB.addItem("B" + juce::String(i), i);
    }
}

void RackView::refreshInputControls() {
    auto* ch = currentChannel();
    if (ch == nullptr) {
        inputChip.setVisible(false);
        modeCombo.setVisible(false);
        inputComboA.setVisible(false);
        inputComboB.setVisible(false);
        return;
    }

    const bool mono = ch->layout == pluginrack::ChannelLayout::Mono;
    const auto deviceState = audioEngine.getChannelDeviceState(ch->id);
    const bool hasInputDevice = deviceState.deviceName.isNotEmpty();
    const int a = ch->inputChannels.empty() ? 1 : ch->inputChannels[0] + 1;
    const int b = ch->inputChannels.size() > 1 ? ch->inputChannels[1] + 1 : a;
    modeCombo.setSelectedId(mono ? 1 : 2, juce::dontSendNotification);
    // The device decides how many inputs exist; the 16 floor keeps the control
    // usable before a device is open, and the mapping is always allowed so a
    // saved index above the device's count is shown, never silently moved.
    rebuildInputCombos(juce::jmax(16, deviceState.availableInputs, a, b));
    inputComboA.setSelectedId(a, juce::dontSendNotification);
    inputComboB.setSelectedId(b, juce::dontSendNotification);

    const juce::String aText = "A" + juce::String(a);
    if (!hasInputDevice) inputChip.setButtonText("No input");
    else if (inputEditing) inputChip.setButtonText("Done");
    else if (mono) inputChip.setButtonText(aText);
    else inputChip.setButtonText(aText + " + A" + juce::String(b));

    inputChip.setToggleState(inputEditing, juce::dontSendNotification);
    inputChip.setVisible(true);
    modeCombo.setVisible(hasInputDevice && inputEditing);
    inputComboA.setVisible(hasInputDevice && inputEditing);
    inputComboB.setVisible(hasInputDevice && inputEditing && !mono);
}

void RackView::applyInputMapping() {
    auto* ch = currentChannel();
    if (ch == nullptr) return;

    const bool mono = modeCombo.getSelectedId() == 1;
    const int a = juce::jmax(0, juce::jmax(1, inputComboA.getSelectedId()) - 1);
    std::vector<int> mapping;
    if (mono) {
        mapping = {a};
    } else {
        int b = juce::jmax(0, juce::jmax(1, inputComboB.getSelectedId()) - 1);
        if (b == a) b = a == 0 ? 1 : 0;
        mapping = {a, b};
    }
    audioEngine.setChannelMapping(ch->id,
                                  mono ? pluginrack::ChannelLayout::Mono
                                  : pluginrack::ChannelLayout::Stereo,
                                  mapping);
    refreshHeader();
    resized();
}

const pluginrack::DynamicsEffect* RackView::dynamicsEffectFor(std::uint32_t itemId) {
    const auto* effects = selectedIsOutput
                              ? (currentOutput() == nullptr ? nullptr : &currentOutput()->effects)
                              : (currentChannel() == nullptr ? nullptr : &currentChannel()->effects);
    if (effects == nullptr) return nullptr;
    const auto byId = std::find_if(effects->begin(), effects->end(),
                                   [itemId](const auto& effect) { return effect.id == itemId; });
    if (byId != effects->end()) return &*byId;
    // The chain row's order names the effect (row 1 compressor, row 2 gate),
    // which is also how the row is labelled. A scene saved while the gate had
    // a different id still resolves through it.
    const auto wanted = itemId == 1 ? pluginrack::DynamicsEffectType::Compressor
                                    : pluginrack::DynamicsEffectType::Gate;
    const auto byType = std::find_if(effects->begin(), effects->end(),
                                     [wanted](const auto& effect) { return effect.type == wanted; });
    return byType != effects->end() ? &*byType : nullptr;
}

const std::vector<pluginrack::ChainItem>* RackView::currentChain() const {
    // Delegate through the strip resolvers so buses are covered too: they are
    // Output objects currentOutput() already finds (the old duplicate loops
    // scanned getOutputs() only, leaving drag-reorder and insert/erase
    // dead on a bus).
    if (const auto* channel = currentChannel()) return &channel->chain;
    if (const auto* output = currentOutput()) return &output->chain;
    return nullptr;
}

const std::vector<pluginrack::DynamicsEffect>* RackView::currentEffects() const {
    if (const auto* channel = currentChannel()) return &channel->effects;
    if (const auto* output = currentOutput()) return &output->effects;
    return nullptr;
}

const pluginrack::DynamicsEffect* RackView::effectOfType(pluginrack::DynamicsEffectType type) const {
    const auto* effects = currentEffects();
    if (effects == nullptr) return nullptr;
    const auto found = std::find_if(effects->begin(), effects->end(),
                                    [type](const auto& effect) { return effect.type == type; });
    return found != effects->end() ? &*found : nullptr;
}

void RackView::notifyInsertsChanged() {
    if (onInsertsChanged) {
        onInsertsChanged();
        return;
    }
    if (onStructureChanged) onStructureChanged();
}

void RackView::notifySendsChanged() {
    // No structural fallback: sends never add or remove strips, and falling
    // back to an insert or structure notification would dirty or rebuild
    // the mixer board for a routing-only change.
    if (onSendsChanged) onSendsChanged();
}

void RackView::refreshSlots() {
    slots.clear();
    eqCard = nullptr;
    multibandCard = nullptr;
    deEsserCard = nullptr;
    limiterCard = nullptr;
    spectralDenoiserCard = nullptr;
    generatorCard = nullptr;
    saturationCard = nullptr;
    reverbCard = nullptr;
    delayCard = nullptr;
    dynamicsCard = nullptr;
    dynamicsCardPaired = false;
    vstCards.clear();
    const auto* inserts = currentInserts();
    const auto* chain = selectedIsOutput
                            ? (currentOutput() == nullptr ? nullptr : &currentOutput()->chain)
                            : (currentChannel() == nullptr ? nullptr : &currentChannel()->chain);
    // Empty chain means no built-ins loaded: draw nothing, not a placeholder
    // EQ/Dynamics pair. New channels start with defaultChain() == {}.
    const std::vector<pluginrack::ChainItem> noItems;
    const auto& items = chain != nullptr ? *chain : noItems;
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;

    int row = 0;
    int y = kSlotInset;
    const int width = juce::jmax(0, slotViewport.getWidth() - 2 * kSlotInset);
    // Rows no longer share a pitch: a card carrying a mini view is taller than
    // a plain one, so each row is placed from the running cursor.
    const auto place = [&](InsertSlotComponent* slot) {
        slotContent.addAndMakeVisible(*slot);
        slot->setBounds(kSlotInset, y, width, slot->preferredHeight());
        slot->setVisible(true);
        y += slot->preferredHeight() + kSlotGap;
        ++row;
    };

    const auto* effectList = currentEffects();
    static const std::vector<pluginrack::DynamicsEffect> fallbackEffects =
        pluginrack::defaultDynamicsEffects();
    const auto& effects = effectList != nullptr ? *effectList : fallbackEffects;
    const auto rows = pluginrack::buildChainRows(items, effects);

    // Exactly one of these is live: currentChannel() refuses an output
    // selection and currentOutput() refuses a channel one.
    auto* selectedChannel = currentChannel();
    auto* selectedOutput = selectedChannel == nullptr ? currentOutput() : nullptr;
    static const std::vector<pluginrack::EqBand> noEqBands;
    const auto& eqBands = selectedChannel != nullptr ? selectedChannel->eqBands
                          : selectedOutput != nullptr ? selectedOutput->eqBands
                                                      : noEqBands;
    const bool eqBypassed = selectedChannel != nullptr ? selectedChannel->eqBypassed.get()
                            : selectedOutput != nullptr ? selectedOutput->eqBypassed.get()
                                                        : false;
    const float eqDelayMs = selectedChannel != nullptr ? selectedChannel->eqDelayMs
                            : selectedOutput != nullptr ? selectedOutput->eqDelayMs
                                                        : 0.0f;
    const auto* compressor = effectOfType(pluginrack::DynamicsEffectType::Compressor);

    for (const auto& rowIndices : rows) {
        std::vector<pluginrack::ChainItem> rowItems;
        rowItems.reserve(rowIndices.size());
        for (const int index : rowIndices) rowItems.push_back(items[static_cast<std::size_t>(index)]);
        const auto item = rowItems.front();

        if (item.type == pluginrack::ChainItemType::Insert) {
            AudioEngine::InsertSlot* found = nullptr;
            if (inserts != nullptr)
                for (const auto& candidate : *inserts)
                    if (candidate->id == item.id) {
                        found = candidate.get();
                        break;
                    }
            if (found == nullptr) continue;
            auto* slot = slots.add(new InsertSlotComponent(*this, row));
            slot->setInsert(found, liveRateHz);
            auto mini = std::make_unique<InsertMiniView>();
            mini->showVst();
            if (const auto thumb = vstThumbs.find(found->id);
                thumb != vstThumbs.end() && thumb->second.pluginPath == found->pluginPath)
                mini->setVstSnapshot(thumb->second.image);
            slot->setMiniView(std::move(mini));
            slot->setSelected(dockedHost != nullptr && focusedInsertId == found->id);
            vstCards[found->id] = slot;
            place(slot);
            continue;
        }

        auto* slot = slots.add(new InsertSlotComponent(*this, row));
        if (rowItems.size() > 1) {
            // Compressor and gate share the Dynamics card: one switch each, and
            // the panel a click opens is the one that carries both.
            const int compIndex =
                pluginrack::compressorIndexInRow(items, effects, rowIndices);
            const int gateIndex =
                rowIndices.front() == compIndex ? rowIndices.back() : rowIndices.front();
            const auto compressorItem = items[static_cast<std::size_t>(compIndex)];
            const auto gateItem = items[static_cast<std::size_t>(gateIndex)];
            const auto* gate = effectOfType(pluginrack::DynamicsEffectType::Gate);
            CardSwitch compSwitch{compressorItem, compressor != nullptr && compressor->bypassed, "C",
                                  "Compressor: click to bypass, right-click to open the panel"};
            CardSwitch gateSwitch{gateItem, gate != nullptr && gate->bypassed, "G",
                                  "Gate: click to bypass, right-click to open the panel"};
            slot->setBuiltInPair("Dynamics", compressorItem, compSwitch, gateSwitch);
            auto mini = std::make_unique<InsertMiniView>();
            if (compressor != nullptr && gate != nullptr)
                mini->showDynamicsPair(*compressor, *gate);
            else if (const auto* single = compressor != nullptr ? compressor : gate)
                mini->showDynamics(*single);
            slot->setMiniView(std::move(mini));
            slot->setSelected(dynamicsFocused);
            dynamicsCard = slot;
            dynamicsCardPaired = true;
            place(slot);
            continue;
        }

        if (item.type == pluginrack::ChainItemType::Eq) {
            slot->setBuiltIn(item, "EQ", eqBypassed,
                             pluginrack::eqLatencySamples(true, eqBypassed, eqDelayMs, liveRateHz),
                             liveRateHz);
            auto mini = std::make_unique<InsertMiniView>();
            mini->showEq(eqBands, liveRateHz);
            slot->setMiniView(std::move(mini));
            slot->setSelected(eqFocused);
            eqCard = slot;
        } else if (item.type == pluginrack::ChainItemType::Multiband || item.type == pluginrack::ChainItemType::DeEsser || item.type == pluginrack::ChainItemType::Limiter || item.type == pluginrack::ChainItemType::FeedbackSuppressor || item.type == pluginrack::ChainItemType::SpectralDenoiser || item.type == pluginrack::ChainItemType::Generator || item.type == pluginrack::ChainItemType::Delay || item.type == pluginrack::ChainItemType::Reverb || item.type == pluginrack::ChainItemType::Saturation) {
            const juce::String name = item.type == pluginrack::ChainItemType::Multiband ? "Multiband Comp" : item.type == pluginrack::ChainItemType::DeEsser ? "De-esser" : item.type == pluginrack::ChainItemType::Limiter ? "Limiter" : item.type == pluginrack::ChainItemType::SpectralDenoiser ? "Spectral Denoiser" : item.type == pluginrack::ChainItemType::Generator ? "Generator" : item.type == pluginrack::ChainItemType::Saturation ? "Saturation" : item.type == pluginrack::ChainItemType::Reverb ? "Reverb" : item.type == pluginrack::ChainItemType::Delay ? "Delay" : "Feedback Suppressor";
            bool bp = false;
            if (auto* ch = currentChannel()) {
                if (item.type == pluginrack::ChainItemType::Multiband) for (auto& e : ch->multibandEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::DeEsser) for (auto& e : ch->deEsserEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Limiter) for (auto& e : ch->limiterEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) for (auto& e : ch->feedbackSuppressorEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::SpectralDenoiser) for (auto& e : ch->spectralDenoiserEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Generator) for (auto& e : ch->generatorEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Saturation) for (auto& e : ch->saturationEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Reverb) for (auto& e : ch->reverbEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Delay) for (auto& e : ch->delayEffects) if (e.id==item.id) bp=e.bypassed;
            } else if (auto* out = currentOutput()) {
                if (item.type == pluginrack::ChainItemType::Multiband) for (auto& e : out->multibandEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::DeEsser) for (auto& e : out->deEsserEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Limiter) for (auto& e : out->limiterEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) for (auto& e : out->feedbackSuppressorEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::SpectralDenoiser) for (auto& e : out->spectralDenoiserEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Generator) for (auto& e : out->generatorEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Saturation) for (auto& e : out->saturationEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Reverb) for (auto& e : out->reverbEffects) if (e.id==item.id) bp=e.bypassed;
                if (item.type == pluginrack::ChainItemType::Delay) for (auto& e : out->delayEffects) if (e.id==item.id) bp=e.bypassed;
            }
            int builtInLatency = 0;
            if (item.type == pluginrack::ChainItemType::Multiband) {
                const pluginrack::MultibandEffect* found = nullptr;
                if (selectedChannel != nullptr) {
                    for (const auto& e : selectedChannel->multibandEffects)
                        if (e.id == item.id) { found = &e; break; }
                } else if (selectedOutput != nullptr) {
                    for (const auto& e : selectedOutput->multibandEffects)
                        if (e.id == item.id) { found = &e; break; }
                }
                if (found != nullptr)
                    builtInLatency = pluginrack::multibandLatencySamples(*found, liveRateHz);
            } else if (item.type == pluginrack::ChainItemType::Limiter) {
                const pluginrack::LimiterEffect* found = nullptr;
                if (selectedChannel != nullptr) {
                    for (const auto& e : selectedChannel->limiterEffects)
                        if (e.id == item.id) { found = &e; break; }
                } else if (selectedOutput != nullptr) {
                    for (const auto& e : selectedOutput->limiterEffects)
                        if (e.id == item.id) { found = &e; break; }
                }
                if (found != nullptr)
                    builtInLatency = pluginrack::limiterLatencySamples(*found, liveRateHz);
            } else if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
                const pluginrack::SpectralDenoiserEffect* found = nullptr;
                if (selectedChannel != nullptr) {
                    for (const auto& e : selectedChannel->spectralDenoiserEffects)
                        if (e.id == item.id) { found = &e; break; }
                } else if (selectedOutput != nullptr) {
                    for (const auto& e : selectedOutput->spectralDenoiserEffects)
                        if (e.id == item.id) { found = &e; break; }
                }
                if (found != nullptr)
                    builtInLatency = pluginrack::spectralDenoiserLatencySamples(*found);
            } else if (item.type == pluginrack::ChainItemType::Saturation) {
                const pluginrack::SaturationEffect* found = nullptr;
                if (selectedChannel != nullptr) {
                    for (const auto& e : selectedChannel->saturationEffects)
                        if (e.id == item.id) { found = &e; break; }
                } else if (selectedOutput != nullptr) {
                    for (const auto& e : selectedOutput->saturationEffects)
                        if (e.id == item.id) { found = &e; break; }
                }
                if (found != nullptr)
                    builtInLatency = pluginrack::saturationLatencySamples(*found, liveRateHz);
            }
            slot->setBuiltIn(item, name, bp, builtInLatency, liveRateHz);
            if (item.type == pluginrack::ChainItemType::Multiband) {
                auto mini = std::make_unique<InsertMiniView>();
                const auto* selectedEffect = [&] {
                    if (selectedChannel != nullptr) {
                        for (const auto& e : selectedChannel->multibandEffects)
                            if (e.id == item.id) return &e;
                    } else if (selectedOutput != nullptr) {
                        for (const auto& e : selectedOutput->multibandEffects)
                            if (e.id == item.id) return &e;
                    }
                    return static_cast<const pluginrack::MultibandEffect*>(nullptr);
                }();
                if (selectedEffect != nullptr) mini->showMultiband(*selectedEffect, liveRateHz);
                slot->setMiniView(std::move(mini));
                slot->setSelected(multibandWindow != nullptr);
                multibandCard = slot;
            } else if (item.type == pluginrack::ChainItemType::DeEsser) {
                auto mini = std::make_unique<InsertMiniView>();
                const auto* selectedEffect = [&] {
                    if (selectedChannel != nullptr) {
                        for (const auto& e : selectedChannel->deEsserEffects)
                            if (e.id == item.id) return &e;
                    } else if (selectedOutput != nullptr) {
                        for (const auto& e : selectedOutput->deEsserEffects)
                            if (e.id == item.id) return &e;
                    }
                    return static_cast<const pluginrack::DeEsserEffect*>(nullptr);
                }();
                if (selectedEffect != nullptr) mini->showDeEsser(*selectedEffect, liveRateHz);
                slot->setMiniView(std::move(mini));
                slot->setSelected(deEsserWindow != nullptr);
                deEsserCard = slot;
            } else if (item.type == pluginrack::ChainItemType::Limiter) {
                auto mini = std::make_unique<InsertMiniView>();
                const auto* selectedEffect = [&] {
                    if (selectedChannel != nullptr) {
                        for (const auto& e : selectedChannel->limiterEffects)
                            if (e.id == item.id) return &e;
                    } else if (selectedOutput != nullptr) {
                        for (const auto& e : selectedOutput->limiterEffects)
                            if (e.id == item.id) return &e;
                    }
                    return static_cast<const pluginrack::LimiterEffect*>(nullptr);
                }();
                if (selectedEffect != nullptr) mini->showLimiter(*selectedEffect);
                slot->setMiniView(std::move(mini));
                slot->setSelected(limiterWindow != nullptr);
                limiterCard = slot;
            } else if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
                // Header-only card (no preview yet): the delay line is the
                // latency readout, same rule Patches uses per row.
                slot->setSelected(spectralDenoiserWindow != nullptr);
                spectralDenoiserCard = slot;
            } else if (item.type == pluginrack::ChainItemType::Generator) {
                // Header-only card, no latency (the generator adds none).
                slot->setSelected(generatorWindow != nullptr);
                generatorCard = slot;
            } else if (item.type == pluginrack::ChainItemType::Saturation) {
                auto mini = std::make_unique<InsertMiniView>();
                const auto* selectedEffect = [&] {
                    if (selectedChannel != nullptr) {
                        for (const auto& e : selectedChannel->saturationEffects)
                            if (e.id == item.id) return &e;
                    } else if (selectedOutput != nullptr) {
                        for (const auto& e : selectedOutput->saturationEffects)
                            if (e.id == item.id) return &e;
                    }
                    return static_cast<const pluginrack::SaturationEffect*>(nullptr);
                }();
                if (selectedEffect != nullptr) mini->showSaturation(*selectedEffect);
                slot->setMiniView(std::move(mini));
                slot->setSelected(saturationWindow != nullptr);
                saturationCard = slot;
            } else if (item.type == pluginrack::ChainItemType::Reverb) {
                auto mini = std::make_unique<InsertMiniView>();
                const auto* selectedEffect = [&] {
                    if (selectedChannel != nullptr) {
                        for (const auto& e : selectedChannel->reverbEffects)
                            if (e.id == item.id) return &e;
                    } else if (selectedOutput != nullptr) {
                        for (const auto& e : selectedOutput->reverbEffects)
                            if (e.id == item.id) return &e;
                    }
                    return static_cast<const pluginrack::ReverbEffect*>(nullptr);
                }();
                if (selectedEffect != nullptr) mini->showReverb(*selectedEffect);
                slot->setMiniView(std::move(mini));
                slot->setSelected(reverbWindow != nullptr);
                reverbCard = slot;
            } else if (item.type == pluginrack::ChainItemType::Delay) {
                auto mini = std::make_unique<InsertMiniView>();
                const auto* selectedEffect = [&] {
                    if (selectedChannel != nullptr) {
                        for (const auto& e : selectedChannel->delayEffects)
                            if (e.id == item.id) return &e;
                    } else if (selectedOutput != nullptr) {
                        for (const auto& e : selectedOutput->delayEffects)
                            if (e.id == item.id) return &e;
                    }
                    return static_cast<const pluginrack::DelayEffect*>(nullptr);
                }();
                if (selectedEffect != nullptr) mini->showDelay(*selectedEffect);
                slot->setMiniView(std::move(mini));
                slot->setSelected(delayWindow != nullptr);
                delayCard = slot;
            }
        } else {
            // A chain missing its partner leaves one dynamics effect on a row
            // of its own.
            const auto* effect = dynamicsEffectFor(item.id);
            const bool isCompressor =
                effect != nullptr ? effect->type == pluginrack::DynamicsEffectType::Compressor
                                  : item.id == 1;
            slot->setBuiltIn(item, isCompressor ? "Compressor" : "Gate",
                             effect != nullptr && effect->bypassed);
            if (effect != nullptr) {
                auto mini = std::make_unique<InsertMiniView>();
                mini->showDynamics(*effect);
                slot->setMiniView(std::move(mini));
                dynamicsCard = slot;
                dynamicsCardPaired = false;
                slot->setSelected(dynamicsFocused);
            }
        }
        place(slot);
    }
    chainRowCount = row;

    // The add row is the last row: whenever there is budget left there is
    // somewhere to click for the next plugin. At the global budget the add
    // row disappears so the picker can never open against a refusal.
    const bool canAddVst =
        inserts == nullptr || static_cast<int>(inserts->size()) < kChainVstSlots;
    const int totalRows = juce::jmax(chainRowCount, canAddVst ? chainRowCount + 1 : 0);
    for (; row < totalRows; ++row) {
        auto* slot = slots.add(new InsertSlotComponent(*this, row));
        slot->setAddSlot(row == chainRowCount);
        place(slot);
    }

    // A thumbnail outlives the card it was captured for and the strip being on
    // screen, but not the insert. One small image per insert that has been
    // opened, so the scene bounds the map.
    for (auto it = vstThumbs.begin(); it != vstThumbs.end();) {
        const auto* insert = findInsertAnywhere(it->first);
        const bool current = insert != nullptr && insert->pluginPath == it->second.pluginPath;
        it = current ? std::next(it) : vstThumbs.erase(it);
    }

    slotContent.setSize(juce::jmax(0, slotViewport.getWidth()), juce::jmax(0, y));
    if (chainDropTarget >= 0) {
        chainMarker.setBounds(kSlotInset, chainBoundaryY(chainDropTarget), width, 2);
        chainMarker.setVisible(true);
        chainMarker.toFront(false);
    } else {
        chainMarker.setVisible(false);
    }
    // Strip and bus lists change with the scene, so the side-chain bar re-reads
    // them whenever the cards are rebuilt. Re-resolve the focused insert first:
    // refresh() dereferences its target, and that insert may have died with the
    // old scene.
    updateSideChainBar();
    if (sideChainBarVisible) sideChainBar.refresh();
    startMiniTimer();
}

void RackView::layoutSlots() {
    // Re-place the existing cards after a resize. Rebuilding them here would
    // throw away every mini view (and its cached thumbnail) on any window
    // resize, and it is the expensive part of laying the dock out.
    const int width = juce::jmax(0, slotViewport.getWidth() - 2 * kSlotInset);
    int y = kSlotInset;
    for (auto* slot : slots) {
        if (slot == nullptr) continue;
        slot->setBounds(kSlotInset, y, width, slot->preferredHeight());
        y += slot->preferredHeight() + kSlotGap;
    }
    // Selecting an insert does not rebuild the cards (resized() only calls this
    // layout), so the highlight has to be refreshed here or the click appears to
    // do nothing until the next structural change.
    for (const auto& [id, card] : vstCards)
        if (card != nullptr)
            card->setSelected(dockedHost != nullptr && focusedInsertId == id);
    slotContent.setSize(juce::jmax(0, slotViewport.getWidth()), juce::jmax(0, y));
    if (chainDropTarget >= 0) {
        chainMarker.setBounds(kSlotInset, chainBoundaryY(chainDropTarget), width, 2);
        chainMarker.setVisible(true);
        chainMarker.toFront(false);
    } else {
        chainMarker.setVisible(false);
    }
}

void RackView::visibilityChanged() {
    // A remote editor is a foreign HWND parented to the main window, not a
    // JUCE child of editorHolder, so hiding this view does not hide it. Do
    // that explicitly, and bring it back when the rack tab returns.
    if (isVisible()) {
        if (rebuildDeferred_) {
            rebuildDeferred_ = false;
            rebuild();
        }
        showDockedEditor();
    } else {
        hideDockedEditor();
    }
    if (isShowing()) startMiniTimer();
    else {
        stopTimer();
        releaseMiniTap();
    }
}

AudioEngine::AnalyzerTap* RackView::currentTap() {
    // Mini previews read the strip-end legacy tap; each card's *editor*
    // reads that plugin's own per-plugin tap (eqTap/multibandTap/...).
    if (auto* channel = currentChannel()) return &channel->analyzerTap;
    if (auto* output = currentOutput()) return &output->analyzerTap;
    return nullptr;
}

AudioEngine::AnalyzerTap* RackView::currentPluginTap(pluginrack::ChainItemType type) {
    // Each built-in's independent RTA: the Multiband preview reads what
    // leaves the Multiband, the EQ preview reads what leaves the EQ, etc.
    // A later plugin in the chain can no longer tint an earlier RTA.
    if (auto* channel = currentChannel()) {
        switch (type) {
            case pluginrack::ChainItemType::Eq: return &channel->eqTap;
            case pluginrack::ChainItemType::Multiband: return &channel->multibandTap;
            case pluginrack::ChainItemType::DeEsser: return &channel->deEsserTap;
            case pluginrack::ChainItemType::Limiter: return &channel->limiterTap;
            case pluginrack::ChainItemType::Dynamics: return &channel->dynamicsTap;
            default: return &channel->analyzerTap;
        }
    }
    if (auto* output = currentOutput()) {
        switch (type) {
            case pluginrack::ChainItemType::Eq: return &output->eqTap;
            case pluginrack::ChainItemType::Multiband: return &output->multibandTap;
            case pluginrack::ChainItemType::DeEsser: return &output->deEsserTap;
            case pluginrack::ChainItemType::Limiter: return &output->limiterTap;
            case pluginrack::ChainItemType::Dynamics: return &output->dynamicsTap;
            default: return &output->analyzerTap;
        }
    }
    return nullptr;
}

void RackView::releaseMiniTap() {
    // Resolved by id, never by pointer: a scene restore destroys the strip the
    // tap lived on, so a stored pointer could outlive it.
    if (tapArmedId == 0) return;
    if (tapArmedIsOutput) {
        const auto release = [this](auto& strips) {
            for (const auto& strip : strips)
                if (strip->id == tapArmedId) {
                    strip->analyzerTap.setMode(AudioEngine::AnalyzerTap::kOff);
                    strip->eqTap.setMode(AudioEngine::AnalyzerTap::kOff);
                    strip->dynamicsTap.setMode(AudioEngine::AnalyzerTap::kOff);
                    strip->multibandTap.setMode(AudioEngine::AnalyzerTap::kOff);
                    strip->deEsserTap.setMode(AudioEngine::AnalyzerTap::kOff);
                    strip->limiterTap.setMode(AudioEngine::AnalyzerTap::kOff);
                }
        };
        release(audioEngine.getOutputs());
        release(audioEngine.getBuses());
    } else {
        for (const auto& channel : audioEngine.getChannels())
            if (channel->id == tapArmedId) {
                channel->analyzerTap.setMode(AudioEngine::AnalyzerTap::kOff);
                channel->eqTap.setMode(AudioEngine::AnalyzerTap::kOff);
                channel->dynamicsTap.setMode(AudioEngine::AnalyzerTap::kOff);
                channel->multibandTap.setMode(AudioEngine::AnalyzerTap::kOff);
                channel->deEsserTap.setMode(AudioEngine::AnalyzerTap::kOff);
                channel->limiterTap.setMode(AudioEngine::AnalyzerTap::kOff);
            }
    }
    tapArmedId = 0;
}

void RackView::startMiniTimer() {
    const bool hasMinis = eqCard != nullptr || dynamicsCard != nullptr
        || multibandCard != nullptr || deEsserCard != nullptr || limiterCard != nullptr
        || !vstCards.empty();
    if (!hasMinis) {
        stopTimer();
        releaseMiniTap();
        return;
    }
    // Deliberately not gated on isShowing(): visibilityChanged() can fire
    // before the window is on screen, and the callback already no-ops while
    // the view is hidden. Restarting only when the rate changes keeps a layout
    // pass from resetting the interval.
    const int fps = juce::jlimit(1, 60, audioEngine.getRackThumbnailFps());
    if (isTimerRunning() && fps == miniTimerHz) return;
    miniTimerHz = fps;
    startTimerHz(fps);
}

void RackView::timerCallback() {
    if (!isShowing()) {
        releaseMiniTap();
        return;
    }
    // The docked editor first, then the background loads that wait for it.
    syncRemoteEditor();
    watchRemoteEditorRect();
    pumpPrewarm();
    // JUCE re-syncs a plugin's native window whenever the plugin resizes itself;
    // keep it parked inside the bay.
    if (dockedEditor != nullptr) layoutDockedEditor();
    // For a couple of seconds after an editor change, a plugin may create a
    // natural-size window parked above the app; hide it before the OS paints
    // its white surface over the top bar.
    if (juce::Time::getMillisecondCounterHiRes() < offscreenGuardUntilMs)
        hideOffscreenPluginWindows();
    // A plugin can re-show the previous editor's native window a moment after
    // the swap, leaving it beside the new one. Keep only the docked editor's
    // window visible inside the app for a few seconds after every switch.
    if (dockedEditor != nullptr && !swappingEditor
        && juce::Time::getMillisecondCounterHiRes() < swapGuardUntilMs) {
        if (auto* peer = getPeer()) {
            const auto wr = nativedisplay::windowRect(peer->getNativeHandle());
            const int hidden = nativedisplay::hideJuceWindowsInRect(
                peer->getNativeHandle(), nativedisplay::pluginWindowOf(*dockedEditor),
                nullptr, wr.getX(), wr.getY(), wr.getRight(), wr.getBottom());
            if (hidden > 0) {
                juce::Logger::writeToLog("rack: guard hid " + juce::String(hidden));
                swapGuardUntilMs = juce::Time::getMillisecondCounterHiRes() + 1000.0;
            }
        }
    }
    const int fps = juce::jlimit(1, 60, audioEngine.getRackThumbnailFps());
    if (fps != miniTimerHz) {
        miniTimerHz = fps;
        startTimerHz(fps);
    }

    // An output's row list follows live routing and device state; both only
    // move on user action, so a few updates a second is plenty.
    if (selectedIsOutput && sourceList.isVisible()) {
        const auto now = juce::Time::getMillisecondCounter();
        if (lastSourceRefreshMs == 0 || now - lastSourceRefreshMs >= 250) {
            lastSourceRefreshMs = now;
            refreshSourceList();
        }
    } else {
        lastSourceRefreshMs = 0;
    }

    // Delay lines follow live knob moves (lookahead, EQ delay) while their
    // editor is open; a rebuild-only bill would stay stale until the strip
    // is reselected. Re-bill a few times a second, same pace as the list.
    {
        const auto now = juce::Time::getMillisecondCounter();
        if (lastLatencyRefreshMs == 0 || now - lastLatencyRefreshMs >= 250) {
            lastLatencyRefreshMs = now;
            const double rateHz = audioEngine.getLatencyReport().sampleRate;
            auto* ch = currentChannel();
            auto* out = currentOutput();
            if (eqCard != nullptr) {
                const bool bypassed = ch != nullptr ? ch->eqBypassed.get()
                                      : out != nullptr ? out->eqBypassed.get()
                                                       : true;
                const float delayMs = ch != nullptr ? ch->eqDelayMs
                                      : out != nullptr ? out->eqDelayMs
                                                       : 0.0f;
                eqCard->setBuiltInLatency(
                    pluginrack::eqLatencySamples(true, bypassed, delayMs, rateHz), rateHz);
            }
            if (multibandCard != nullptr) {
                const auto itemId = multibandCard->chainItemId().id;
                const pluginrack::MultibandEffect* found = nullptr;
                if (ch != nullptr) {
                    for (const auto& e : ch->multibandEffects)
                        if (e.id == itemId) { found = &e; break; }
                } else if (out != nullptr) {
                    for (const auto& e : out->multibandEffects)
                        if (e.id == itemId) { found = &e; break; }
                }
                multibandCard->setBuiltInLatency(
                    found != nullptr ? pluginrack::multibandLatencySamples(*found, rateHz) : 0,
                    rateHz);
            }
            if (limiterCard != nullptr) {
                const auto itemId = limiterCard->chainItemId().id;
                const pluginrack::LimiterEffect* found = nullptr;
                if (ch != nullptr) {
                    for (const auto& e : ch->limiterEffects)
                        if (e.id == itemId) { found = &e; break; }
                } else if (out != nullptr) {
                    for (const auto& e : out->limiterEffects)
                        if (e.id == itemId) { found = &e; break; }
                }
                limiterCard->setBuiltInLatency(
                    found != nullptr ? pluginrack::limiterLatencySamples(*found, rateHz) : 0,
                    rateHz);
            }
            if (spectralDenoiserCard != nullptr) {
                const auto itemId = spectralDenoiserCard->chainItemId().id;
                const pluginrack::SpectralDenoiserEffect* found = nullptr;
                if (ch != nullptr) {
                    for (const auto& e : ch->spectralDenoiserEffects)
                        if (e.id == itemId) { found = &e; break; }
                } else if (out != nullptr) {
                    for (const auto& e : out->spectralDenoiserEffects)
                        if (e.id == itemId) { found = &e; break; }
                }
                spectralDenoiserCard->setBuiltInLatency(
                    found != nullptr ? pluginrack::spectralDenoiserLatencySamples(*found) : 0,
                    rateHz);
            }
            if (saturationCard != nullptr) {
                const auto itemId = saturationCard->chainItemId().id;
                const pluginrack::SaturationEffect* found = nullptr;
                if (ch != nullptr) {
                    for (const auto& e : ch->saturationEffects)
                        if (e.id == itemId) { found = &e; break; }
                } else if (out != nullptr) {
                    for (const auto& e : out->saturationEffects)
                        if (e.id == itemId) { found = &e; break; }
                }
                saturationCard->setBuiltInLatency(
                    found != nullptr ? pluginrack::saturationLatencySamples(*found, rateHz) : 0,
                    rateHz);
            }
            for (const auto& kv : vstCards)
                if (kv.second != nullptr) kv.second->refreshDelayLabel();
        }
    }

    // Built-in thumbnails each read their own plugin's tap, so the EQ
    // card can't show the Multiband's output and vice versa. Re-armed
    // every tick because closing another view's panel switches taps off.
    auto* tap = (eqCard != nullptr || multibandCard != nullptr || deEsserCard != nullptr
                 || limiterCard != nullptr || dynamicsCard != nullptr || saturationCard != nullptr)
                    ? currentTap()
                    : nullptr;
    auto* eqTap = eqCard != nullptr ? currentPluginTap(pluginrack::ChainItemType::Eq) : nullptr;
    auto* mbTap = multibandCard != nullptr ? currentPluginTap(pluginrack::ChainItemType::Multiband) : nullptr;
    auto* dsTap = deEsserCard != nullptr ? currentPluginTap(pluginrack::ChainItemType::DeEsser) : nullptr;
    auto* limTap = limiterCard != nullptr ? currentPluginTap(pluginrack::ChainItemType::Limiter) : nullptr;
    if (tap != nullptr) {
        // Selecting another strip would otherwise leave the previous one
        // copying every block into its rings for the rest of the session.
        if (tapArmedId != 0
            && (tapArmedId != selectedChainId() || tapArmedIsOutput != selectedIsOutput)) {
            releaseMiniTap();
        }
        tap->setMode(AudioEngine::AnalyzerTap::kPost);
        if (eqTap != nullptr) eqTap->setMode(AudioEngine::AnalyzerTap::kPost);
        if (mbTap != nullptr) mbTap->setMode(AudioEngine::AnalyzerTap::kPost);
        if (dsTap != nullptr) dsTap->setMode(AudioEngine::AnalyzerTap::kPost);
        if (limTap != nullptr) limTap->setMode(AudioEngine::AnalyzerTap::kPost);
        tapArmedId = selectedChainId();
        tapArmedIsOutput = selectedIsOutput;
    }

    // The cards follow the engine, not just the layout: the EQ panel and the
    // dynamics knobs edit these values while the list stays on screen. The
    // rate is an atomic read, so this does not wait for the audio thread.
    const double liveRateHz = audioEngine.getCurrentSampleRate();
    const bool eqBypassed = selectedIsOutput
                                ? (currentOutput() != nullptr && currentOutput()->eqBypassed.get())
                                : (currentChannel() != nullptr && currentChannel()->eqBypassed.get());
    if (eqCard != nullptr) {
        if (auto* channel = currentChannel()) {
            if (auto* mini = eqCard->miniView()) {
                mini->setEqBands(channel->eqBands, liveRateHz);
                mini->setSpectrumOffsetDb(channel->eqRtaOffsetDb);
                mini->setWeighting(channel->eqRtaWeighting);
            }
        } else if (auto* output = currentOutput()) {
            if (auto* mini = eqCard->miniView()) {
                mini->setEqBands(output->eqBands, liveRateHz);
                mini->setSpectrumOffsetDb(output->eqRtaOffsetDb);
                mini->setWeighting(output->eqRtaWeighting);
            }
        }
        if (eqCard != nullptr) eqCard->setBuiltInBypassed(eqBypassed);
    }

    if (tap != nullptr && eqCard != nullptr) {
        (eqTap != nullptr ? eqTap : tap)->snapshot(true, tapLeft.data(), tapRight.data(), MiniSpectrum::kFftSize);
        miniSpectrum.refresh(tapLeft.data(), tapRight.data());
        if (auto* mini = eqCard->miniView())
            mini->setSpectrum(miniSpectrum.magnitudes(), miniSpectrum.numBins());
    }

    if (tap != nullptr && (multibandCard != nullptr || deEsserCard != nullptr)) {
        // Each card snapshots its own plugin's tap, so the Multiband and
        // De-esser RTAs can differ as soon as their settings differ.
        if (mbTap != nullptr) mbTap->snapshot(true, tapLeft.data(), tapRight.data(), MiniSpectrum::kFftSize);
        else if (tap != nullptr) tap->snapshot(true, tapLeft.data(), tapRight.data(), MiniSpectrum::kFftSize);
        if (multibandCard != nullptr) {
            multibandSpectrum.refresh(tapLeft.data(), tapRight.data());
            const auto* effect = [&] {
                if (auto* channel = currentChannel()) {
                    for (const auto& e : channel->multibandEffects)
                        if (!e.bypassed) return &e;
                } else if (auto* output = currentOutput()) {
                    for (const auto& e : output->multibandEffects)
                        if (!e.bypassed) return &e;
                }
                return static_cast<const pluginrack::MultibandEffect*>(nullptr);
            }();
            if (auto* mini = multibandCard->miniView()) {
                mini->setSpectrum(multibandSpectrum.magnitudes(), multibandSpectrum.numBins());
                if (effect != nullptr) {
                    mini->setMultiband(*effect, liveRateHz);
                    // clear() keeps the capacity, so the card's reductions do
                    // not allocate on every thumbnail tick.
                    // Per-band band-pass level, the same detector the editor
                    // runs, so the thumbnail and the editor agree on which
                    // bands are actually reducing.
                    MultibandCurveComponent::estimateBandReductions(
                        *effect, tapLeft.data(), tapRight.data(), MiniSpectrum::kFftSize,
                        liveRateHz > 0.0 ? liveRateHz : 48000.0, multibandReductionScratch_);
                    mini->setGainReduction(multibandReductionScratch_);
                }
            }
        }
        if (deEsserCard != nullptr) {
            if (dsTap != nullptr) dsTap->snapshot(true, tapLeft.data(), tapRight.data(), MiniSpectrum::kFftSize);
            deEsserSpectrum.refresh(tapLeft.data(), tapRight.data());
            const auto* effect = [&] {
                if (auto* channel = currentChannel()) {
                    for (const auto& e : channel->deEsserEffects)
                        if (!e.bypassed) return &e;
                } else if (auto* output = currentOutput()) {
                    for (const auto& e : output->deEsserEffects)
                        if (!e.bypassed) return &e;
                }
                return static_cast<const pluginrack::DeEsserEffect*>(nullptr);
            }();
            if (auto* mini = deEsserCard->miniView()) {
                mini->setSpectrum(deEsserSpectrum.magnitudes(), deEsserSpectrum.numBins());
                if (effect != nullptr) {
                    mini->setDeEsser(*effect, liveRateHz);
                    // Sibilance-band level — the same signal the audio
                    // processor reduces. Broadband peak (levelDb, shared
                    // with the Multiband card) hid quiet sibilance under a
                    // loud 440 Hz voice, so the red bar sat at zero.
                    const float bandLevelDb = deEsserBandLevelDb(
                        tapLeft.data(), tapRight.data(), MiniSpectrum::kFftSize,
                        *effect, liveRateHz > 0.0 ? liveRateHz : 48000.0,
                        deEsserDetS1L, deEsserDetS2L, deEsserDetS1R, deEsserDetS2R);
                    deEsserReductionDb = std::abs(deEsserStaticGainDb(bandLevelDb, *effect));
                    mini->setDeEsserGainReduction(deEsserReductionDb);
                }
            }
        }
    }

    if (tap != nullptr && limiterCard != nullptr) {
        auto* useTap = limTap != nullptr ? limTap : tap;
        useTap->snapshot(false, tapLeft.data(), tapRight.data(), kLevelFrames);
        float peak = 0.0f;
        for (int i = 0; i < kLevelFrames; ++i)
            peak = std::max(peak, std::max(std::abs(tapLeft[static_cast<std::size_t>(i)]),
                                           std::abs(tapRight[static_cast<std::size_t>(i)])));
        const float levelDb = 20.0f * std::log10(std::max(peak, 1.0e-6f));
        const auto* effect = [&]() -> const pluginrack::LimiterEffect* {
            if (auto* channel = currentChannel()) {
                for (const auto& e : channel->limiterEffects)
                    if (!e.bypassed) return &e;
            } else if (auto* output = currentOutput()) {
                for (const auto& e : output->limiterEffects)
                    if (!e.bypassed) return &e;
            }
            return nullptr;
        }();
        if (auto* mini = limiterCard->miniView()) {
            if (effect != nullptr) {
                mini->setLimiter(*effect);
                // Brickwall gain: input above the ceiling is reduced by the
                // overshoot, the same maths the audio processor applies.
                const float gr = effect->bypassed
                                     ? 0.0f
                                     : -std::max(0.0f, levelDb - effect->ceilingDb);
                mini->setLimiterGain(levelDb, gr);
            }
        }
    }

    // Reverb, Delay and Saturation thumbnails follow the engine's settings
    // (the editor edits them while the card stays on screen). Saturation also
    // gets a live input dot from the strip tap: the level at the end of the
    // chain, so it is indicative rather than the level at this insert.
    if (reverbCard != nullptr) {
        const auto itemId = reverbCard->chainItemId().id;
        const pluginrack::ReverbEffect* found = nullptr;
        if (auto* channel = currentChannel()) {
            for (const auto& e : channel->reverbEffects)
                if (e.id == itemId) { found = &e; break; }
        } else if (auto* output = currentOutput()) {
            for (const auto& e : output->reverbEffects)
                if (e.id == itemId) { found = &e; break; }
        }
        if (found != nullptr)
            if (auto* mini = reverbCard->miniView()) mini->setReverb(*found);
    }
    if (delayCard != nullptr) {
        const auto itemId = delayCard->chainItemId().id;
        const pluginrack::DelayEffect* found = nullptr;
        if (auto* channel = currentChannel()) {
            for (const auto& e : channel->delayEffects)
                if (e.id == itemId) { found = &e; break; }
        } else if (auto* output = currentOutput()) {
            for (const auto& e : output->delayEffects)
                if (e.id == itemId) { found = &e; break; }
        }
        if (found != nullptr)
            if (auto* mini = delayCard->miniView()) mini->setDelay(*found);
    }
    if (saturationCard != nullptr) {
        const auto itemId = saturationCard->chainItemId().id;
        const pluginrack::SaturationEffect* found = nullptr;
        if (auto* channel = currentChannel()) {
            for (const auto& e : channel->saturationEffects)
                if (e.id == itemId) { found = &e; break; }
        } else if (auto* output = currentOutput()) {
            for (const auto& e : output->saturationEffects)
                if (e.id == itemId) { found = &e; break; }
        }
        if (found != nullptr) {
            const auto levels = saturationLevels(selectedIsOutput, itemId);
            if (auto* mini = saturationCard->miniView()) mini->setSaturation(*found, levels);
        }
    }

    if (tap != nullptr && dynamicsCard != nullptr) {
        tap->snapshot(false, tapLeft.data(), tapRight.data(), kLevelFrames);
        const auto* compressorEffect = effectOfType(pluginrack::DynamicsEffectType::Compressor);
        const auto* gateEffect = effectOfType(pluginrack::DynamicsEffectType::Gate);

        // The card is one block, so it reports one combined reduction, the same
        // sum the editor's gauge shows.
        float levelDb = -60.0f;
        float combinedGainDb = 0.0f;
        if (compressorEffect != nullptr) {
            compressorMeter.update(tapLeft.data(), tapRight.data(), kLevelFrames,
                                   *compressorEffect, static_cast<double>(fps));
            levelDb = compressorMeter.inputDb;
            combinedGainDb += compressorMeter.gainDb;
        }
        if (gateEffect != nullptr) {
            gateMeter.update(tapLeft.data(), tapRight.data(), kLevelFrames, *gateEffect,
                             static_cast<double>(fps));
            if (compressorEffect == nullptr) levelDb = gateMeter.inputDb;
            combinedGainDb += gateMeter.gainDb;
        }

        if (dynamicsCardPaired) {
            dynamicsCard->setPairBypassed(compressorEffect != nullptr && compressorEffect->bypassed,
                                          gateEffect != nullptr && gateEffect->bypassed);
        } else if (const auto* single = compressorEffect != nullptr ? compressorEffect : gateEffect) {
            dynamicsCard->setBuiltInBypassed(single->bypassed);
        }

        if (auto* mini = dynamicsCard->miniView()) {
            if (compressorEffect != nullptr && gateEffect != nullptr)
                mini->setDynamicsPair(*compressorEffect, *gateEffect);
            else if (compressorEffect != nullptr)
                mini->setDynamics(*compressorEffect);
            else if (gateEffect != nullptr)
                mini->setDynamics(*gateEffect);
            if (compressorEffect != nullptr || gateEffect != nullptr)
                mini->setLiveGain(levelDb, combinedGainDb);
        }
    }

    // The incoming editor's native window is hidden until it is revealed, so
    // the plugin cannot raise a half-drawn window over the outgoing editor.

    // The focused VST's card shows what its editor looks like. JUCE hands out
    // one editor per processor, so a live thumbnail and the bay cannot
    // coexist; and a hosted VST3 editor paints itself into its own window, so
    // it is captured from that window when it has one.
    //
    // That capture must not run here: PrintWindow makes the plugin repaint its
    // whole UI, and doing that from a message-thread timer at display rates
    // starved every other message (the window froze while audio kept running).
    // The isolated editor lives in its own process, so dockedEditor stays
    // null for VST slots: capture its embedded HWND instead.
    // Only once it is really in the bay: the capture takes what the desktop has
    // at that place, which right after a show can still be the rack itself.
    void* remoteHwnd = remoteShownHere_ && remoteDock_.wasShown && remoteDocked()
                               && dockedHost->remoteEditorShown()
                               && !dockedHost->remoteEditorBusy()
                               && juce::Time::getMillisecondCounterHiRes() - lastRemoteShowMs_ > 300.0
                           ? dockedHost->remoteEditorHwnd() : nullptr;
    const bool remoteShowing = remoteHwnd != nullptr && focusedInsertId != 0
                                && !eqFocused && !dynamicsFocused
                                && !swappingEditor
                                && focusedEffectWindow == nullptr;
    const bool wantsThumbnail = (dockedEditor != nullptr && focusedInsertId != 0
                                && !eqFocused && !dynamicsFocused
                                && !swappingEditor
                                && dockedEditor->isShowing())
                                || remoteShowing;
    const int targetWidth = juce::jmax(32, slotViewport.getWidth() - 2 * kSlotInset);
    if (pumpPreviews(targetWidth)) {
        // The worker keeps only the newest request: leave it the preview's.
    } else if (wantsThumbnail) {
        void* pluginWindow = remoteHwnd;
        if (pluginWindow == nullptr && dockedEditor != nullptr)
            pluginWindow = nativedisplay::pluginWindowOf(*dockedEditor);
        if (pluginWindow != nullptr) {
            // The worker keeps only the newest request, so a slow plugin lowers
            // the thumbnail rate instead of backing the UI thread up.
            const auto insertId = focusedInsertId;
            const auto* insert = findInsertAnywhere(insertId);
            const auto path = insert != nullptr ? insert->pluginPath : juce::String();
            juce::Component::SafePointer<RackView> safe(this);
            thumbnailWorker.request(pluginWindow, targetWidth,
                                    [safe, insertId, path](juce::Image thumbnail) {
                if (safe != nullptr) safe->applyVstThumbnail(insertId, path, thumbnail);
            });
        } else if (dockedEditor != nullptr) {
            // A software-drawn editor can only be rendered on the message thread, so
            // pace it with what the previous snapshot cost.
            const auto now = juce::Time::getMillisecondCounter();
            const auto interval = static_cast<juce::uint32>(
                juce::jmax(1000 / juce::jmax(1, fps), 4 * lastSnapshotCostMs));
            if (now - lastSnapshotMs >= interval) {
                lastSnapshotMs = now;
                const auto started = juce::Time::getMillisecondCounterHiRes();
                const auto editorBounds = dockedEditor->getLocalBounds();
                juce::Image thumb;
                if (!editorBounds.isEmpty()) {
                    const float scale = juce::jlimit(0.02f, 1.0f,
                                                     static_cast<float>(targetWidth)
                                                         / static_cast<float>(editorBounds.getWidth()));
                    thumb = dockedEditor->createComponentSnapshot(editorBounds, true, scale);
                }
                lastSnapshotCostMs =
                    juce::roundToInt(juce::Time::getMillisecondCounterHiRes() - started);
                if (const auto* insert = findInsertAnywhere(focusedInsertId))
                    applyVstThumbnail(focusedInsertId, insert->pluginPath, thumb);
            }
        }
    } else {
        thumbnailWorker.clearRequest();
    }
}

void RackView::applyVstThumbnail(std::uint32_t insertId, const juce::String& pluginPath,
                                 const juce::Image& thumbnail) {
    if (thumbnail.isNull()) return;
    const auto* insert = findInsertAnywhere(insertId);
    if (insert == nullptr || insert->pluginPath != pluginPath) return;
    vstThumbs[insertId] = { thumbnail, insert->pluginPath };
    if (const auto card = vstCards.find(insertId); card != vstCards.end())
        if (auto* mini = card->second->miniView()) mini->setVstSnapshot(thumbnail);
}

bool RackView::pumpPreviews(int targetWidth) {
    constexpr int kPreviewShots = 3; // the first may catch a half-drawn editor
    constexpr int kPreviewTries = 12;
    constexpr double kPreviewGapMs = 400.0;
    const double now = juce::Time::getMillisecondCounterHiRes();

    if (const auto* inserts = currentInserts()) {
        for (const auto& slot : *inserts) {
            const auto card = vstCards.find(slot->id);
            if (card == vstCards.end()) continue;
            const bool pending = slot->pluginHost.remoteEditorStarting()
                || previewCaptures_.count(slot->id) != 0
                || std::find(prewarmQueue.begin(), prewarmQueue.end(), slot->id)
                       != prewarmQueue.end();
            if (auto* mini = card->second->miniView()) mini->setVstPreviewPending(pending);
        }
    }

    if (now < previewHoldUntilMs_) return true;
    for (auto it = previewCaptures_.begin(); it != previewCaptures_.end();) {
        const auto id = it->first;
        auto& capture = it->second;
        const auto* insert = findInsertAnywhere(id);
        auto* host = insert != nullptr ? const_cast<PluginHost*>(&insert->pluginHost) : nullptr;
        // Picked by the user, stopped or removed in the meantime.
        if (host == nullptr || host == dockedHost || !host->remoteEditorRunning()
            || host->remoteEditorShown()) {
            it = previewCaptures_.erase(it);
            continue;
        }
        if (host->remoteEditorBusy()) {
            ++it;
            continue;
        }
        if (capture.nextMs <= 0.0) capture.nextMs = now + kPreviewGapMs;
        if (now < capture.nextMs) {
            ++it;
            continue;
        }
        if (capture.taken >= kPreviewShots || capture.tries >= kPreviewTries) {
            // Off screen in its own window it would keep drawing for nobody.
            host->hideEditorInBay();
            it = previewCaptures_.erase(it);
            continue;
        }
        ++capture.tries;
        capture.nextMs = now + kPreviewGapMs;
        previewHoldUntilMs_ = now + 2000.0;
        juce::Component::SafePointer<RackView> safe(this);
        thumbnailWorker.request(host->remoteEditorHwnd(), targetWidth,
                                [safe, id, path = insert->pluginPath](juce::Image thumbnail) {
            if (safe == nullptr) return;
            safe->previewHoldUntilMs_ = 0.0;
            const auto entry = safe->previewCaptures_.find(id);
            if (entry != safe->previewCaptures_.end() && !thumbnail.isNull())
                ++entry->second.taken;
            safe->applyVstThumbnail(id, path, thumbnail);
        });
        return true;
    }
    return false;
}

void RackView::closeBuiltInWindows() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();
}

void RackView::releaseEditorsNow() {
    // Must run while every processor is still alive: a plugin editor's
    // destructor calls back into its processor, so deleting one after the
    // engine destroyed the insert is a use-after-free.
    knobWatcher.clear();
    thumbnailWorker.clearRequest();
    // The bar points at one insert. The caller is about to replace strips, so
    // drop that pointer before its insert dies.
    sideChainBar.clearTarget();
    // Preloaded editors are not docked: stop them here too, or their processes
    // would outlive the strips they were loaded for.
    stopPrewarmHosts();
    prewarmFailed_.clear();
    previewCaptures_.clear();

    const auto destroyEditor = [this](juce::AudioProcessorEditor* editor, PluginHost* host) {
        if (editor == nullptr) return;
        if (auto* parent = editor->getParentComponent())
            parent->removeChildComponent(editor);
        if (host != nullptr && pluginHostAlive(host)) {
            host->destroyDockEditor(editor);
        } else {
            // Already orphaned by a path that slipped past this one: deleting
            // it would call into freed plugin state, so leak it instead.
            juce::Logger::writeToLog(
                "rack: editor released after its processor; leaking it");
        }
    };

    if (dockedEditor == nullptr) {
        // The bay owns no component for an isolated editor: its process stops
        // here so the foreign window does not linger over the next view.
        undockEditor(false);
        return;
    }
    // A floating window may own the editor after a reparent; ~PluginHost
    // deletes that window before the processor, so release the pointer only.
    if (dockedEditor->getParentComponent() != nullptr
        && dockedEditor->getParentComponent() != &editorHolder) {
        dockedEditor = nullptr;
        dockedHost = nullptr;
        dockedEditorNaturalSize = {};
        dockedEditorScale = 1.0f;
        applyingDockedEditorScale = false;
        return;
    }
    dockedEditor->removeComponentListener(this);
    auto* editor = dockedEditor;
    auto* host = dockedHost;
    dockedEditor = nullptr;
    dockedHost = nullptr;
    dockedEditorNaturalSize = {};
    dockedEditorScale = 1.0f;
    applyingDockedEditorScale = false;
    destroyEditor(editor, host);
}

void RackView::destroyEditorWhenIdle(juce::AudioProcessorEditor* editor, PluginHost* host) {
    if (editor == nullptr) return;
    juce::Component::SafePointer<juce::AudioProcessorEditor> safe(editor);
    juce::Component::SafePointer<RackView> self(this);
    juce::Timer::callAfterDelay(80, [self, safe, host] {
        if (self == nullptr || safe == nullptr) return;
        if (self->thumbnailWorker.isCapturing()) {
            // Still printing this window; try again on a later turn.
            self->destroyEditorWhenIdle(safe.getComponent(), host);
            return;
        }
        auto* component = safe.getComponent();
        self->removeChildComponent(component);
        if (host == nullptr) {
            delete component;
        } else if (self->pluginHostAlive(host)) {
            host->destroyDockEditor(component);
        } else {
            // The processor is gone; deleting the editor now calls into freed
            // plugin state. releaseEditorsNow() should have handled this before
            // the strip died, so leak rather than crash if one slipped through.
            juce::Logger::writeToLog(
                "rack: deferred editor outlived its processor; leaking it");
        }
    });
}

void RackView::refreshEditor() {
    // A panel's backing is its chain row, not the effect object: removing the
    // card only erases the row and marks the effect bypassed, so the effect
    // vector cannot tell whether the panel still has a card to edit.
    auto* panelChannel = selectedIsOutput ? nullptr : currentChannel();
    auto* panelOutput = selectedIsOutput ? currentOutput() : nullptr;
    const auto hasRow = [panelChannel, panelOutput](pluginrack::ChainItemType type) {
        const auto matches = [type](const auto& item) { return item.type == type; };
        if (panelChannel != nullptr)
            return std::any_of(panelChannel->chain.begin(), panelChannel->chain.end(), matches);
        if (panelOutput != nullptr)
            return std::any_of(panelOutput->chain.begin(), panelOutput->chain.end(), matches);
        return false;
    };

    // A built-in panel owns the bay until it is closed: the card list rebuilds
    // that follow opening one must not tear the panel down again. Selection
    // changes close it first (setSelectedChannel / the strip combo), so the
    // panel here always belongs to the strip on screen.
    if (focusedEffectWindow != nullptr) {
        const bool backed =
            multibandWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::Multiband)
            : deEsserWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::DeEsser)
            : limiterWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::Limiter)
            : feedbackSuppressorWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::FeedbackSuppressor)
            : spectralDenoiserWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::SpectralDenoiser)
            : generatorWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::Generator)
            : saturationWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::Saturation)
            : reverbWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::Reverb)
            : delayWindow != nullptr
                ? hasRow(pluginrack::ChainItemType::Delay)
                : false;
        if (!backed) {
            closeEffectWindows();
        } else {
            hideDockedEditor();
            noEditorLabel.setVisible(false);
            noEditorBypass.setVisible(false);
            if (focusedEffectWindow->getParentComponent() != &editorHolder)
                editorHolder.addAndMakeVisible(focusedEffectWindow);
            resized();
            return;
        }
    }

    if (eqFocused && eqWindow != nullptr) {
        // Losing the EQ row leaves the panel nothing to edit, so it follows
        // its card out instead of re-docking against a strip without one.
        if (!hasRow(pluginrack::ChainItemType::Eq)) {
            closeEqWindow();
        } else {
            hideDockedEditor();
            if (eqWindow->getParentComponent() != &editorHolder)
                editorHolder.addAndMakeVisible(eqWindow);
            noEditorLabel.setVisible(false);
            noEditorBypass.setVisible(false);
            resized();
            return;
        }
    }
    // The dynamics panel owns the bay while it is open; docking an insert
    // editor here would paint it on top of the panel. Same row test as the
    // other panels: the card is the panel's backing.
    if (dynamicsFocused && dynamicsWindow != nullptr) {
        if (!hasRow(pluginrack::ChainItemType::Dynamics)) {
            closeDynamicsWindow();
        } else {
            hideDockedEditor();
            if (dynamicsWindow->getParentComponent() != &editorHolder)
                editorHolder.addAndMakeVisible(dynamicsWindow);
            noEditorLabel.setVisible(false);
            noEditorBypass.setVisible(false);
            resized();
            return;
        }
    }
    if (eqFocused) {
        eqFocused = false;
    }
    if (eqWindow != nullptr) {
        auto* doomed = eqWindow;
        eqWindow = nullptr;
        editorHolder.removeChildComponent(doomed);
        delete doomed;
    }

    auto* focus = focusedInsertId != 0 ? findInsert(focusedInsertId) : nullptr;
    if (focus == nullptr) {
        if (const auto* inserts = currentInserts(); inserts != nullptr && !inserts->empty()) {
            focus = inserts->front().get();
            focusedInsertId = focus->id;
        }
    }
    // Preload the chain's editor hosts in the background so the first click
    // on any card skips the plugin load. The timer starts them one at a time.
    queueChannelPrewarm();
    if (focus == nullptr) {
        // Kept warm: this strip has nothing to show, but the user may go right
        // back to the one that does.
        undockEditor(true);
        noEditorLabel.setText("No plugins on this strip.\nUse + Add VST3 above to load one.",
                              juce::dontSendNotification);
        noEditorLabel.setVisible(true);
        noEditorBypass.setVisible(false);
        resized();
        return;
    }

    // Knobs turned inside the plugin's own window become the touch strip's
    // target (the plugin reports the parameter change; the click itself never
    // reaches JUCE). Re-armed below after any closeDockedEditor() call.
    auto* pluginInstance = focus->pluginHost.getInstance();

    // Already docked for this insert: reuse the live editor (it may only be
    // hidden behind an EQ/dynamics panel) instead of rebuilding the VST UI.
    if (dockedEditor != nullptr && dockedHost == &focus->pluginHost) {
        noEditorLabel.setVisible(false);
        noEditorBypass.setVisible(false);
        if (dockedEditor->getParentComponent() != &editorHolder)
            editorHolder.addAndMakeVisible(dockedEditor);
        dockedEditor->setVisible(true);
        knobWatcher.setPlugin(pluginInstance);
        resized();
        return;
    }
    // The same for an isolated one. Every card rebuild lands here, so this must
    // not touch what syncRemoteEditor() already tried for this editor.
    if (dockedHost == &focus->pluginHost && remoteDocked()) {
        resized();
        return;
    }
    // An isolated editor that leaves the bay stays loaded and off screen, so
    // coming back to it is instant.
    if (dockedEditor == nullptr && dockedHost != nullptr) undockEditor(true);
    // Keep the current editor on screen while its replacement is created and
    // laid out. Removing it first leaves the bay empty for the whole time the
    // message thread spends building the new editor (200-400 ms on some
    // plugins), which the user sees as a flash.
    auto* previousEditor = dockedEditor;
    auto* previousHost = dockedHost;
    double swapPhaseStart = juce::Time::getMillisecondCounterHiRes();
    if (previousEditor != nullptr) previousEditor->removeComponentListener(this);
    // Only between two in-process editors. An isolated one is created in its
    // own process and appears finished, so there is nothing to cover up, and a
    // still frame over the whole window would hide the loading message.
    if (previousEditor != nullptr && !focus->pluginHost.hasRemoteEditor()) {
        // Freeze what is on screen right now. Both native editors are hidden
        // for the rest of the swap, so this still frame is what keeps the bay
        // looking unchanged instead of flashing black or showing two UIs.
        if (auto* peer = getPeer()) {
            const auto bay = editorHolder.getScreenBounds();
            const auto scale = peer->getPlatformScaleFactor();
            auto* mainWindow = peer->getNativeHandle();
            const auto windowPixels = nativedisplay::windowRect(mainWindow);
            // Stray natural-size plugin windows can be parked just above the
            // app during a switch. A screen grab would bake them into the
            // freeze frame, so clear them before capturing.
            nativedisplay::hideOffscreenJuceChildren(peer->getNativeHandle(), nullptr);
            // Capture the window as it appears on screen. PrintWindow renders
            // JUCE's own child components black (they do not answer WM_PRINT),
            // so it cannot be used for a whole-window freeze. The app is the
            // active window here (the user just clicked an insert), so a screen
            // copy is complete and correctly aligned.
            auto whole = nativedisplay::captureScreenRegion(
                windowPixels.getX(), windowPixels.getY(), windowPixels.getWidth(),
                windowPixels.getHeight());
            if (whole.isNull())
                whole = nativedisplay::captureWindowForOverlay(mainWindow);
            if (!whole.isNull()) {
                const auto bayPixels = juce::Rectangle<int>(
                    juce::roundToInt(bay.getX() * scale), juce::roundToInt(bay.getY() * scale),
                    juce::roundToInt(bay.getWidth() * scale),
                    juce::roundToInt(bay.getHeight() * scale)).translated(-windowPixels.getX(),
                                                                      -windowPixels.getY());
                frozenBayImage = whole.getClippedImage(
                    bayPixels.getIntersection(whole.getBounds()));
            }
            if (frozenBayImage.isNull())
                frozenBayImage = nativedisplay::captureScreenRegion(
                    juce::roundToInt(bay.getX() * scale), juce::roundToInt(bay.getY() * scale),
                    juce::roundToInt(bay.getWidth() * scale),
                    juce::roundToInt(bay.getHeight() * scale));
            frozenBayActive = !frozenBayImage.isNull();
            if (frozenBayActive) {
                // Put the still frame in its own always-on-top native window.
                // JUCE paints below plugin windows, so a component-level image
                // would be covered by whatever native window the plugin shows
                // during creation; this window is guaranteed to be above them.
                frozenOverlay = std::make_unique<juce::ImageComponent>();
                // Freeze the whole window, not just the bay: a plugin's native
                // window can be taller than its fitted editor and paint above
                // the bay, over the side-chain/top bar. Covering the full app
                // area hides every stray window until the swap completes.
                const bool wholeWindow = !whole.isNull() && windowPixels.getWidth() > 0;
                frozenOverlay->setImage(wholeWindow ? whole : frozenBayImage);
                frozenOverlay->setImagePlacement(juce::RectanglePlacement::stretchToFit);
                frozenOverlay->setInterceptsMouseClicks(false, false);
                frozenOverlay->setOpaque(true);
                frozenOverlay->setAlwaysOnTop(true);
                frozenOverlay->addToDesktop(juce::ComponentPeer::windowIgnoresMouseClicks
                                            | juce::ComponentPeer::windowIsTemporary);
                if (wholeWindow)
                    frozenOverlay->setBounds(juce::Rectangle<int>(
                        juce::roundToInt(windowPixels.getX() / scale),
                        juce::roundToInt(windowPixels.getY() / scale),
                        juce::roundToInt(windowPixels.getWidth() / scale),
                        juce::roundToInt(windowPixels.getHeight() / scale)));
                else
                    frozenOverlay->setBounds(editorHolder.getScreenBounds());
                frozenOverlay->setVisible(true);
                frozenOverlay->toFront(false);
                if (auto* overlayPeer = frozenOverlay->getPeer()) {
                    overlayPeer->performAnyPendingRepaintsNow();
                    // The still frame covers the window from now on, so hide
                    // every plugin window underneath it. Some plugins (Ozone,
                    // Ripeness) show their UI through extra top-level windows
                    // that the ordinary hide calls never reach; they would
                    // otherwise stay visible beside the incoming editor.
                    nativedisplay::hideJuceWindowsInRect(peer->getNativeHandle(), nullptr,
                                                         overlayPeer->getNativeHandle(),
                                                         windowPixels.getX(), windowPixels.getY(),
                                                         windowPixels.getRight(),
                                                         windowPixels.getBottom());
                    nativedisplay::hideOtherProcessWindows(peer->getNativeHandle(), nullptr,
                                                           overlayPeer->getNativeHandle());
                }
            }
        }
    }
    // Every dock path starts its own clock. A first show has no freeze phase,
    // so leaving the old value in place made the later logs print either the
    // raw high-res counter (when it was still 0) or the previous swap's start,
    // which read as a many-minute editor creation.
    swapStartedAt = swapPhaseStart;
    if (previousEditor != nullptr) {
        juce::Logger::writeToLog(
            "rack: swap freeze "
            + juce::String(juce::Time::getMillisecondCounterHiRes() - swapPhaseStart, 1)
            + " ms active=" + juce::String(frozenBayActive ? 1 : 0));
    }
    dockedEditor = nullptr;
    dockedHost = nullptr;
    dockedEditorNaturalSize = {};
    dockedEditorScale = 1.0f;
    applyingDockedEditorScale = false;
    dockedEditorLayoutPasses = 0;
    knobWatcher.clear();
    thumbnailWorker.clearRequest();
    // The old editor belongs to a different plugin instance, so it may stay
    // docked during the build. An editor a floating window reparented away is
    // owned by that window: never delete it here.
    const auto retirePrevious = [this, previousEditor, previousHost] {
        if (previousEditor == nullptr) return;
        if (auto* parent = previousEditor->getParentComponent()) {
            if (parent != &editorHolder) return;
            parent->removeChildComponent(previousEditor);
        }
        destroyEditorWhenIdle(previousEditor, previousHost);
    };

    auto* nextHost = &focus->pluginHost;
    dockedHost = nextHost;
    resetRemoteDock();
    dockedPluginName = focus->pluginName;
    dockedHost->closeFloatingEditor();
    if (dockedHost->hasRemoteEditor()) {
        retirePrevious();
        swappingEditor = false;
        editorWindowShown = false;
        frozenOverlay.reset();
        frozenBayActive = false;
        frozenBayImage = {};
        setEditorPlaceholder({});
        // Lays the bay out and ends in syncRemoteEditor(), which loads the
        // editor or shows it in the bay the side-chain strip leaves.
        resized();
        return;
    }
    dockedEditor = dockedHost->createEditorForDock();
    if (dockedEditor == nullptr) {
        dockedHost = nullptr;
        swappingEditor = false;
        editorWindowShown = false;
        retirePrevious();
        // No GUI: there is nothing to dock or touch (the card still shows the
        // plugin's name and its bypass switch).
        noEditorLabel.setText(safeMode::allowsPluginEditor()
                                  ? "This plugin has no editor"
                                  : "Plugin editors are disabled in safe mode",
                              juce::dontSendNotification);
        noEditorLabel.setVisible(true);
        noEditorBypass.setVisible(true);
        noEditorBypass.setToggleState(focus->bypassed.get(), juce::dontSendNotification);
        knobWatcher.setPlugin(pluginInstance);
        resized();
        return;
    }

    // The plugin's own size at 100%: the fit is measured from this, so no
    // layout pass ever feeds back into the size it scales from.
    dockedEditorNaturalSize = dockedEditor->getBounds();
    dockedEditorScale = 1.0f;
    juce::Logger::writeToLog("rack: natural "
                             + juce::String(dockedEditorNaturalSize.getWidth()) + "x"
                             + juce::String(dockedEditorNaturalSize.getHeight()));

    noEditorLabel.setVisible(false);
    noEditorBypass.setVisible(false);
    const auto dockStart = juce::Time::getMillisecondCounterHiRes();
    auto dockElapsed = [dockStart] {
        return juce::String(juce::Time::getMillisecondCounterHiRes() - dockStart, 1);
    };
    dockedEditorLayoutPasses = 0;
    swappingEditor = previousEditor != nullptr;
    swapOutgoing = previousEditor;
    juce::Logger::writeToLog(
        "rack: swap create "
        + juce::String(juce::Time::getMillisecondCounterHiRes() - swapStartedAt, 1) + " ms");
    editorWindowShown = false;
    offscreenGuardUntilMs = juce::Time::getMillisecondCounterHiRes() + 2500.0;
    dockedEditor->addComponentListener(this);
    // createEditorAndMakeActive() may leave the editor visible already. Taking
    // it out of the hierarchy's paint path before adding it is what keeps its
    // native window from being created over the outgoing editor during the
    // blocking layout below.
    if (swappingEditor)
        dockedEditor->setVisible(false);
    editorHolder.addChildComponent(dockedEditor);
    // A plugin's view is a separate HWND, and a newly created VST3 view paints
    // white at its initial (unscaled) size until it has handled the fit. When
    // an editor is being swapped in, keep the component itself invisible while
    // the layout runs: making it visible creates and shows its native window,
    // and the layout pass below blocks the message thread long enough for that
    // window (at its natural size, on top) to be composited over the outgoing
    // editor. The window is created afterwards, already parked outside the
    // holder, and only then is the fit applied to a visible editor.
    if (swappingEditor)
        // Park far above the window: the VST3 view creates its native window at
        // the plugin's natural size, which is taller than the fitted component,
        // so parking by the component height still left its bottom edge inside
        // the app flashing over the top bar.
        dockedEditor->setTopLeftPosition(0, -4000);
    else
        dockedEditor->setVisible(true);
    if (previousEditor != nullptr && previousEditor->getParentComponent() == &editorHolder) {
        previousEditor->toFront(false);
        if (auto* window = nativedisplay::pluginWindowOf(*previousEditor))
            nativedisplay::raiseWindow(window);
    }
    knobWatcher.setPlugin(pluginInstance);
    // Hide the incoming view before the blocking layout runs, not just after:
    // the host is created as soon as the component is parented, and any frame
    // it composites from here until `editorWindowShown` must stay off screen.
    if (swappingEditor && !editorWindowShown)
        if (auto* window = nativedisplay::pluginWindowOf(*dockedEditor))
            nativedisplay::hideWindow(window);
    // A selection swap does not change any geometry outside the bay. Running
    // the full resized() here re-lays the whole rack (100-250 ms on some
    // sessions); only the insert cards' selection state and the docked editor
    // need touching.
    if (swappingEditor) {
        layoutSlots();
        layoutDockedEditor();
    } else {
        resized();
    }
    if (swappingEditor && !editorWindowShown) {
        dockedEditor->setVisible(true);
        if (auto* window = nativedisplay::pluginWindowOf(*dockedEditor))
            nativedisplay::hideWindow(window);
        // Apply the scale now that the editor is visible but still off-screen:
        // the first layout ran with the editor hidden and did not touch it, so
        // the plugin never created a view over the outgoing editor.
        applyDockedEditorFit(editorHolder.getLocalBounds());
        layoutDockedEditor();
    }
    if (swappingEditor) {
        juce::Logger::writeToLog(
            "rack: swap layout "
            + juce::String(juce::Time::getMillisecondCounterHiRes() - swapStartedAt, 1) + " ms");
    }
    // Keep the outgoing editor on screen until the incoming one has been
    // fitted and has painted. The incoming window is hidden meanwhile, so its
    // unscaled white/black frames cannot show at all. Once the editor reports
    // its fitted size for two consecutive ticks (or the cap expires), hide the
    // old window and show the new one in the same message turn: only one
    // plugin is ever visible.
    if (previousEditor != nullptr && previousEditor->getParentComponent() == &editorHolder) {
        struct SwapState { int ticks = 0; int total = 0; int shownTicks = 0; int captures = 0;
                           bool shown = false; bool capturePending = false; };
        auto state = std::make_shared<SwapState>();
        auto poll = std::make_shared<std::function<void()>>();
        auto finish = std::make_shared<std::function<void()>>();
        juce::Component::SafePointer<RackView> safeSwap(this);
        auto* incoming = dockedEditor;
        auto* outgoing = previousEditor;
        auto retire = retirePrevious;
        auto* holder = &editorHolder;
        *finish = [safeSwap, incoming, outgoing, retire, state]() {
            auto* self = safeSwap.getComponent();
            if (self == nullptr) return;
            if (self->dockedEditor != incoming || outgoing->getParentComponent() != &self->editorHolder) {
                retire();
                return;
            }
            juce::Logger::writeToLog(
                "rack: swap done "
                + juce::String(juce::Time::getMillisecondCounterHiRes() - self->swapStartedAt, 1)
                + " ms ticks=" + juce::String(state->shownTicks)
                + " captures=" + juce::String(state->captures));
            self->swappingEditor = false;
            self->editorWindowShown = false;
            self->swapOutgoing = nullptr;
            self->swapGuardUntilMs = juce::Time::getMillisecondCounterHiRes() + 3000.0;
            // The incoming editor is already in the bay and has painted behind
            // the outgoing one. Reveal it in the same message turn as the old
            // one is hidden, so no blank frame is composited in between.
            self->layoutDockedEditor();
            // Hide every other native window in the bay (including the
            // outgoing editor and any copy the plugin created behind our back)
            // before revealing the incoming one, so exactly one UI is visible.
            auto* incomingWindow = nativedisplay::pluginWindowOf(*incoming);
            if (auto* peer = self->getPeer()) {
                const auto windowPixels = nativedisplay::windowRect(peer->getNativeHandle());
                void* overlayWindow = nullptr;
                if (self->frozenOverlay != nullptr)
                    if (auto* overlayPeer = self->frozenOverlay->getPeer())
                        overlayWindow = overlayPeer->getNativeHandle();
                nativedisplay::hideJuceWindowsInRect(peer->getNativeHandle(), incomingWindow,
                                                     overlayWindow, windowPixels.getX(),
                                                     windowPixels.getY(), windowPixels.getRight(),
                                                     windowPixels.getBottom());
            }
            if (auto* peer = self->getPeer()) {
                void* overlayWindow = nullptr;
                if (self->frozenOverlay != nullptr)
                    if (auto* overlayPeer = self->frozenOverlay->getPeer())
                        overlayWindow = overlayPeer->getNativeHandle();
                // Hide any top-level window the outgoing editor left at the
                // screen origin; those are the copies that cover the left side
                // during a switch.
                nativedisplay::hideOtherProcessWindows(peer->getNativeHandle(), incomingWindow,
                                                       overlayWindow);
            }
            if (auto* editorPeer = incoming->getPeer())
                if (editorPeer != self->editorHolder.getPeer())
                    nativedisplay::showWindowNoActivate(editorPeer->getNativeHandle());
            if (incomingWindow != nullptr) {
                nativedisplay::clearWindowClip(incomingWindow);
                incoming->toFront(false);
                nativedisplay::showWindowNoActivate(incomingWindow);
                nativedisplay::raiseWindow(incomingWindow);
                // Some plugins (Ripeness) create their root at the natural size
                // and do not follow a later host resize, leaving their UI in the
                // top-left of a white window. Bounce the bounds once while the
                // editor is visible so the wrapper sends a fresh onSize.
                const auto revealed = incoming->getBounds();
                incoming->setBounds(revealed.withWidth(revealed.getWidth() + 1));
                incoming->setBounds(revealed);
                nativedisplay::repaintWindowNow(incomingWindow);
            }
            if (auto* outgoingWindow = nativedisplay::pluginWindowOf(*outgoing))
                nativedisplay::hideWindow(outgoingWindow);
            if (self->frozenBayActive) {
                // The incoming UI is on screen now; drop the still frame in the
                // same turn so there is no blank gap between the two.
                self->frozenOverlay.reset();
                self->frozenBayActive = false;
                self->frozenBayImage = {};
                self->repaint(self->editorHolder.getBounds());
            }
            // The incoming plugin can park a natural-size window above the app
            // while it re-renders after the reveal; that window is what shows
            // as a white bar over the top bar.
            self->hideOffscreenPluginWindows();
            retire();
        };
        *poll = [safeSwap, incoming, outgoing, retire, state, poll, finish, holder]() mutable {
            auto* self = safeSwap.getComponent();
            if (self == nullptr) return;
            if (self->dockedEditor != incoming || outgoing->getParentComponent() != holder) {
                // Superseded by another selection: the newer swap owns the
                // incoming editor, so only retire the one this swap owned.
                retire();
                return;
            }
            auto* incomingWindow = nativedisplay::pluginWindowOf(*incoming);
            auto* outgoingWindow = nativedisplay::pluginWindowOf(*outgoing);
            // The editor may own a top-level peer of its own (the unscaled
            // window that paints white). It is created lazily after the first
            // layout pass, so re-apply the mask every tick, not only around
            // the fit.
            self->maskIncomingWindow();
            if (state->shown) {
                // The new window is on screen behind the old one. It only
                // produces its first frame when it is actually visible, so
                // wait for the capture worker to see real pixels, then flip.
                if (!self->frozenBayActive && outgoingWindow != nullptr && incomingWindow != nullptr) {
                    nativedisplay::placeWindowBelow(incomingWindow, outgoingWindow);
                    // The incoming host can still be at its natural size here;
                    // keep its region inside the outgoing editor so its
                    // unscaled overflow (white band) cannot show around it.
                    nativedisplay::clipWindowToWindow(incomingWindow, outgoingWindow);
                    nativedisplay::raiseWindow(outgoingWindow);
                    outgoing->toFront(false);
                }
                ++state->shownTicks;
                // PrintWindow is the only reliable paint signal for a VST3
                // view: GPU views never answer WM_PAINT. The worker runs it
                // off the message thread and the callback arrives async. Give
                // it a few ticks first so an all-background frame is not taken
                // for a finished one.
                // While the frozen frame covers the whole window, the swap is
                // invisible; a fixed short settle is enough for the incoming
                // view to produce its first frame. PrintWindow on a hidden or
                // clipped view can take hundreds of ms and then time out, which
                // is what made the switch feel slow.
                const int captureFrom = 6;
                if (!self->frozenBayActive && !state->capturePending && state->captures < 12
                    && state->shownTicks >= captureFrom && incomingWindow != nullptr) {
                    ++state->captures;
                    state->capturePending = true;
                    auto finishCopy = finish;
                    self->thumbnailWorker.request(incomingWindow, 16,
                        [state, finishCopy](juce::Image captured) mutable {
                            state->capturePending = false;
                            if (captured.isValid() && !captured.isNull())
                                (*finishCopy)();
                        });
                }
                if (state->shownTicks >= (self->frozenBayActive ? 4 : 20)) {
                    (*finish)();
                    return;
                }
                juce::Timer::callAfterDelay(16, [poll] { (*poll)(); });
                return;
            }
            // JUCE/the plugin can re-show the view during a resize; keep it
            // hidden until it is fitted, so it cannot peek over the old editor.
            if (incomingWindow != nullptr) {
                nativedisplay::hideWindow(incomingWindow);
                if (outgoingWindow != nullptr) {
                    // The host can be recreated by the plugin while it is being
                    // fitted; re-apply the mask every tick, not just after the
                    // fit, so a fresh unscaled window cannot show its white
                    // overflow around the outgoing editor.
                    nativedisplay::placeWindowBelow(incomingWindow, outgoingWindow);
                    nativedisplay::clipWindowToWindow(incomingWindow, outgoingWindow);
                    nativedisplay::raiseWindow(outgoingWindow);
                }
            }
            const auto visual = self->dockedEditorVisualBounds();
            const auto bay = holder->getLocalBounds();
            const bool fitted = visual.getWidth() > 0 && visual.getHeight() > 0
                && visual.getWidth() <= bay.getWidth() + 4
                && visual.getHeight() <= bay.getHeight() + 4;
            state->ticks = fitted ? state->ticks + 1 : 0;
            if (state->ticks >= 2 || ++state->total >= 25) {
                // The incoming editor has an accepted size now. Move it into the
                // bay while its native window is still hidden, then show it
                // directly below the old one: the old editor stays the only
                // visible UI while the new one renders its first frame.
                juce::Logger::writeToLog(
                    "rack: swap fitted at "
                    + juce::String(juce::Time::getMillisecondCounterHiRes() - self->swapStartedAt, 1)
                    + " ms ticks=" + juce::String(state->total));
                if (incomingWindow != nullptr) {
                    self->editorWindowShown = true;
                    self->layoutDockedEditor();
                    if (self->frozenBayActive) {
                        // The overlay window covers the bay, so let the incoming
                        // window show and paint underneath it. finish() removes
                        // the overlay in the same turn the old editor is hidden.
                        nativedisplay::showWindowNoActivate(incomingWindow);
                    } else {
                        nativedisplay::hideWindow(incomingWindow);
                        if (outgoingWindow != nullptr)
                            nativedisplay::placeWindowBelow(incomingWindow, outgoingWindow);
                        nativedisplay::showWindowNoActivate(incomingWindow);
                        if (outgoingWindow != nullptr) {
                            nativedisplay::placeWindowBelow(incomingWindow, outgoingWindow);
                            nativedisplay::clipWindowToWindow(incomingWindow, outgoingWindow);
                            nativedisplay::raiseWindow(outgoingWindow);
                        }
                    }
                }
                // The layout passes must not hide it or move it out of the bay
                // again; the swap flag stays set so the thumbnail timer does not
                // replace the readiness capture.
                self->editorWindowShown = true;
                if (!self->frozenBayActive && outgoingWindow != nullptr) {
                    nativedisplay::raiseWindow(outgoingWindow);
                    outgoing->toFront(false);
                }
                state->shown = true;
                juce::Timer::callAfterDelay(16, [poll] { (*poll)(); });
                return;
            }
            juce::Timer::callAfterDelay(16, [poll] { (*poll)(); });
        };
        juce::Timer::callAfterDelay(16, [poll] { (*poll)(); });
    } else {
        // Nothing to mask (first editor, or the old one was floating). The
        // incoming window was never hidden in this case.
        swappingEditor = false;
        editorWindowShown = false;
        if (auto* window = nativedisplay::pluginWindowOf(*dockedEditor)) {
            nativedisplay::raiseWindow(window);
            nativedisplay::repaintWindowNow(window);
        }
        retirePrevious();
    }
    // Some plugins create their own native window at their preferred size
    // and put it back after it has been placed. Re-apply the bay fit once
    // the plugin has settled instead of fighting it in a resize loop.
    //
    // The callbacks run on the message thread and are the only nest a
    // plugin-initiated resize can still land in: layoutDockedEditor() owns
    // its own guard, and the bay is only resized by resized() here.
    juce::Component::SafePointer<RackView> safe(this);
    for (const int delayMs : {400, 1200}) {
        juce::Timer::callAfterDelay(delayMs, [safe] {
            if (safe == nullptr) return;
            safe->dockedEditorLayoutPasses = 0;
            safe->layoutDockedEditor();
            safe->hideOffscreenPluginWindows();
        });
    }
    // Docking a native plugin UI is the slow part of adding one (some editors
    // take ~1-2.5 s to attach), so it is reported in the run log.
    juce::Logger::writeToLog("rack: editor docked " + dockElapsed() + " ms");
}

void RackView::updateSideChainBar() {
    // Built-in panels (EQ, dynamics, multiband, ...) fill the bay themselves;
    // the strip belongs to a docked plugin editor only.
    auto* focus = focusedInsertId != 0 ? findInsert(focusedInsertId) : nullptr;
    const bool stripExists = currentChannel() != nullptr || currentOutput() != nullptr;
    const bool show = focus != nullptr && stripExists && !eqFocused && !dynamicsFocused
                      && focusedEffectWindow == nullptr;
    sideChainBarVisible = show;
    sideChainBar.setVisible(show);
    if (!show) {
        // The focused insert may belong to the scene that was just released.
        sideChainBar.clearTarget();
        return;
    }
    const auto ownerKind = !selectedIsOutput ? SideChainBar::OwnerKind::Channel
                          : isSelectedBus()   ? SideChainBar::OwnerKind::Bus
                                              : SideChainBar::OwnerKind::Output;
    sideChainBar.setTarget(focus, ownerKind, static_cast<std::uint32_t>(selectedId));
}

void RackView::layoutEditorBay(const juce::Rectangle<int>& fullBay) {
    // One geometry for both paths: a show computed before this ran used the
    // taller pre-strip bay, and the next resize moved it 44px while the host
    // was painting the plugin's first frame (that refit timed out and killed
    // the editor).
    editorBayFullArea = fullBay;
    auto area = fullBay;
    updateSideChainBar();
    if (sideChainBarVisible) {
        sideChainBar.setBounds(area.removeFromTop(SideChainBar::kHeight));
        area.removeFromTop(theme::ui::kSpace1);
    }
    editorViewport.setBounds(area);
    editorHolder.setSize(juce::jmax(0, editorViewport.getWidth()),
                         juce::jmax(0, editorViewport.getHeight()));
    editorHolder.setTopLeftPosition(0, 0);
}


void RackView::maskIncomingWindow() {
    if (!swappingEditor || swapOutgoing == nullptr || dockedEditor == nullptr)
        return;

    hideOffscreenPluginWindows();

    if (frozenBayActive) {
        // The bay is covered by the overlay window, so nothing under it can be
        // seen. Keep the incoming editor (once it exists) so it can paint, and
        // hide every other plugin window in the bay, including the top-level
        // copies that pluginWindowOf() does not return.
        hideOffscreenPluginWindows();
        if (auto* peer = getPeer()) {
            auto* incoming = editorWindowShown ? nativedisplay::pluginWindowOf(*dockedEditor) : nullptr;
            void* overlayWindow = nullptr;
            if (frozenOverlay != nullptr)
                if (auto* overlayPeer2 = frozenOverlay->getPeer())
                    overlayWindow = overlayPeer2->getNativeHandle();
            const auto windowPixels = nativedisplay::windowRect(peer->getNativeHandle());
            nativedisplay::hideJuceWindowsInRect(peer->getNativeHandle(), incoming, overlayWindow,
                                                 windowPixels.getX(), windowPixels.getY(),
                                                 windowPixels.getRight(),
                                                 windowPixels.getBottom());
            // The incoming editor may also open an own top-level window at the
            // screen origin while it is created; keep every such stray hidden
            // while the frozen frame is on screen.
            nativedisplay::hideOtherProcessWindows(peer->getNativeHandle(), incoming, overlayWindow);
        }
        return;
    }

    // Some plugins (Ozone, Ripeness) expose their UI through a second native
    // window that pluginWindowOf() never returns. Those windows ignore every
    // hide/raise below, which is what leaves two plugins visible at once and
    // the white bar over the top bar. Hide everything in the bay except the
    // editors we intend to show: the outgoing one always, plus the incoming
    // one once it is parked behind it.
    if (auto* peer = getPeer()) {
        auto* outgoing = nativedisplay::pluginWindowOf(*swapOutgoing);
        auto* incoming = editorWindowShown ? nativedisplay::pluginWindowOf(*dockedEditor) : nullptr;
        const auto bay = editorHolder.getScreenBounds();
        nativedisplay::hideJuceWindowsInRect(peer->getNativeHandle(), outgoing, incoming,
                                             bay.getX(), bay.getY(),
                                             bay.getRight(), bay.getBottom());
    }

    if (editorWindowShown) return;
    auto* incoming = nativedisplay::pluginWindowOf(*dockedEditor);
    auto* outgoing = nativedisplay::pluginWindowOf(*swapOutgoing);
    if (incoming == nullptr || outgoing == nullptr) return;
    // Keep only the part of the incoming native window that overlaps the
    // editor it replaces. An unscaled VST3 view is wider/taller than the bay,
    // and its white unpainted overflow otherwise shows over the output column.
    nativedisplay::placeWindowBelow(incoming, outgoing);
    nativedisplay::clipWindowToWindow(incoming, outgoing);
    nativedisplay::raiseWindow(outgoing);
}

void RackView::hideOffscreenPluginWindows() {
    if (auto* peer = getPeer())
        nativedisplay::hideOffscreenJuceChildren(peer->getNativeHandle(), nullptr);
}

void RackView::layoutDockedEditor() {
    if (dockedEditor == nullptr || layingOutDockedEditor) return;
    const juce::ScopedValueSetter<bool> guard(layingOutDockedEditor, true);
    const auto bay = editorHolder.getLocalBounds();
    if (bay.isEmpty()) return;

    // Hide before the fit and the bounds write: creating or resizing the
    // native window can take a whole frame, and an unpainted window on top of
    // the outgoing editor is exactly the black flash being removed.
    if (swappingEditor && !editorWindowShown)
        if (auto* window = nativedisplay::pluginWindowOf(*dockedEditor))
            nativedisplay::hideWindow(window);

    // Applying the content scale makes a VST3 wrapper create and show its view.
    // While an editor is being swapped in and has not been made visible yet,
    // leave the scale alone: the first layout after this one applies it while
    // the new window is already parked outside the bay and hidden.
    if (!swappingEditor || editorWindowShown)
        applyDockedEditorFit(bay);

    // What the editor paints now: a VST3 re-sizes itself when its content scale
    // changes, while a software-drawn editor keeps its own size and is scaled
    // by its transform instead. Either way the result is centred in the bay and
    // never leaves it.
    const auto visual = dockedEditorVisualBounds();
    const auto fitted = bay.withSizeKeepingCentre(
        juce::jmax(1, juce::jmin(visual.getWidth(), bay.getWidth())),
        juce::jmax(1, juce::jmin(visual.getHeight(), bay.getHeight())));

    auto placement = fitted;
    // While an editor is first being built, keep its native window parked
    // outside the bay: it is created during the bounds write below and may show
    // itself before we can hide it again. Once it has been shown (behind the
    // outgoing editor) it moves into the bay and stays there, so the frame it
    // paints while covered is the one the reveal shows.
    if (swappingEditor && !editorWindowShown)
        placement.setPosition(0, -4000);

    if (!dockedEditor->getTransform().isIdentity()) {
        // The transform scales away from the component's top-left, so the
        // position is what puts the scaled drawing in the middle.
        if (dockedEditor->getPosition() != placement.getPosition())
            dockedEditor->setTopLeftPosition(placement.getPosition());
    } else if (dockedEditor->getBounds() != placement) {
        // Writing sizes never deadlocks on its own: the fit itself is
        // synchronous here, and the pass cap below stops the layout from
        // re-entering through componentMovedOrResized().
        dockedEditor->setBounds(placement);
        juce::Logger::writeToLog("rack: editor placed " + placement.toString() + " in bay "
                                 + bay.toString());
    }
    // The plugin's native window is created when the editor first gets its
    // bounds, i.e. inside this call. Hide it straight away while a swap is in
    // progress, before this message turn can paint its unpainted surface over
    // the outgoing editor.
    if (swappingEditor && !editorWindowShown)
        if (auto* window = nativedisplay::pluginWindowOf(*dockedEditor))
            nativedisplay::hideWindow(window);

    // A plugin re-shows its view when its content scale changes. While a swap
    // is in progress, put the incoming window straight back below the outgoing
    // editor so that re-show cannot expose an unpainted frame.
    if (swappingEditor && editorWindowShown && swapOutgoing != nullptr) {
        if (auto* incoming = nativedisplay::pluginWindowOf(*dockedEditor))
            if (auto* outgoing = nativedisplay::pluginWindowOf(*swapOutgoing)) {
                nativedisplay::placeWindowBelow(incoming, outgoing);
                nativedisplay::raiseWindow(outgoing);
            }
    }
    maskIncomingWindow();
}

void RackView::applyDockedEditorFit(const juce::Rectangle<int>& bay) {
    if (dockedEditor == nullptr || bay.isEmpty()) return;
    const int naturalWidth = dockedEditorNaturalSize.getWidth();
    const int naturalHeight = dockedEditorNaturalSize.getHeight();
    if (naturalWidth <= 0 || naturalHeight <= 0) return;

    // Whichever of width/height is the tighter constraint decides the scale, so
    // one axis fills the bay and the plugin keeps its own aspect ratio.
    const auto fit = juce::jmin(static_cast<float>(bay.getWidth())
                                    / static_cast<float>(naturalWidth),
                                static_cast<float>(bay.getHeight())
                                    / static_cast<float>(naturalHeight));
    // Ignore sub-percent moves: dragging the window would otherwise re-lay out
    // the plugin UI on every pixel.
    if (fit <= 0.0f || std::abs(fit - dockedEditorScale) < 0.01f) return;

    if (swappingEditor && !editorWindowShown)
        if (auto* window = nativedisplay::pluginWindowOf(*dockedEditor))
            nativedisplay::hideWindow(window);

    const auto before = dockedEditorVisualBounds();
    {
        // The plugin re-sizes itself inside this call, and that resize is ours:
        // it must not be read as the plugin choosing a size of its own.
        const juce::ScopedValueSetter<bool> echoGuard(applyingDockedEditorScale, true);
        dockedEditor->setScaleFactor(fit);
    }
    // A plugin that does not support content scaling comes back at the size it
    // already had. Remember that no scale is in effect, so a size the plugin
    // picks later is still read as its own 100% size.
    const auto after = dockedEditorVisualBounds();
    const bool rescaled = after.getWidth() != before.getWidth()
                       || after.getHeight() != before.getHeight();
    dockedEditorScale = rescaled ? fit : 1.0f;
    juce::Logger::writeToLog("rack: fit " + juce::String(fit, 3) + " natural "
                             + juce::String(naturalWidth) + "x" + juce::String(naturalHeight)
                             + " before " + before.toString() + " after " + after.toString()
                             + " rescaled=" + juce::String(rescaled ? 1 : 0));
    // A VST3 wrapper may show the view when its content scale changes. Keep it
    // hidden while this editor is still the incoming one in a swap.
    if (swappingEditor && !editorWindowShown)
        if (auto* window = nativedisplay::pluginWindowOf(*dockedEditor))
            nativedisplay::hideWindow(window);

    // A plugin re-shows its view when its content scale changes. While a swap
    // is in progress, put the incoming window straight back below the outgoing
    // editor so that re-show cannot expose an unpainted frame.
    if (swappingEditor && editorWindowShown && swapOutgoing != nullptr) {
        if (auto* incoming = nativedisplay::pluginWindowOf(*dockedEditor))
            if (auto* outgoing = nativedisplay::pluginWindowOf(*swapOutgoing)) {
                nativedisplay::placeWindowBelow(incoming, outgoing);
                nativedisplay::raiseWindow(outgoing);
            }
    }
    maskIncomingWindow();
}

juce::Rectangle<int> RackView::dockedEditorVisualBounds() const {
    if (dockedEditor == nullptr) return {};
    // Only a pure scale is ever applied (AudioProcessorEditor::setScaleFactor
    // installs exactly AffineTransform::scale), so the matrix diagonals are it.
    const auto& transform = dockedEditor->getTransform();
    return { dockedEditor->getX(), dockedEditor->getY(),
             juce::roundToInt(static_cast<float>(dockedEditor->getWidth()) * transform.mat00),
             juce::roundToInt(static_cast<float>(dockedEditor->getHeight()) * transform.mat11) };
}

void RackView::componentMovedOrResized(juce::Component& component, bool, bool wasResized) {
    // Gated on a changed size: a move-only notification that outlived the
    // layout that triggered it must not reach a plugin that already called
    // closeDockedEditor() from its own paint, and a message-thread timer
    // pumping layout must never be re-entered from the render path.
    if (!wasResized || &component != dockedEditor || layingOutDockedEditor) return;

    if (!applyingDockedEditorScale && dockedEditorScale > 0.0f) {
        // A resize that is not ours is the plugin picking a new UI size (some
        // grow when a panel inside them is expanded). Move the baseline the fit
        // is measured from, or the next pass would shrink it straight back.
        const auto visual = dockedEditorVisualBounds();
        const auto natural = juce::Point<int>(
            juce::roundToInt(static_cast<float>(visual.getWidth()) / dockedEditorScale),
            juce::roundToInt(static_cast<float>(visual.getHeight()) / dockedEditorScale));
        const auto drifted = std::abs(natural.x - dockedEditorNaturalSize.getWidth())
                                 > juce::jmax(2, dockedEditorNaturalSize.getWidth() / 50)
                             || std::abs(natural.y - dockedEditorNaturalSize.getHeight())
                                 > juce::jmax(2, dockedEditorNaturalSize.getHeight() / 50);
        if (!visual.isEmpty() && drifted)
            dockedEditorNaturalSize = { 0, 0, natural.x, natural.y };
    }

    // A plugin is free to size itself once it is on screen; put it back, fitted
    // and centred in the bay. Two passes settle it without fighting a plugin
    // that keeps insisting on a size the bay cannot hold. A plugin parked in
    // a layout loop still stops after the cap: no resize reaches render past
    // this point, so nothing here can hold the message thread.
    if (dockedEditorLayoutPasses >= 2) return;
    ++dockedEditorLayoutPasses;
    juce::Component::SafePointer<RackView> safe(this);
    juce::MessageManager::callAsync([safe] {
        if (safe == nullptr) return;
        safe->layoutDockedEditor();
    });
}

void RackView::releaseOrphanedDockedEditor() {
    if (dockedHost != nullptr && dockedHostAlive()) return;
    undockEditor(false);
}

void RackView::closeDockedEditor() {
    // Stop the background loads too: nothing may keep loading for a rack that
    // is empty or going away.
    stopPrewarmHosts();
    undockEditor(false);
}

void RackView::undockEditor(bool keepRemoteWarm) {
    // The knob watcher reads the processor directly: drop it before the insert
    // (and with it the processor) can be destroyed.
    knobWatcher.clear();
    thumbnailWorker.clearRequest();
    swappingEditor = false;
    editorWindowShown = false;
    swapOutgoing = nullptr;
    frozenOverlay.reset();
    frozenBayActive = false;
    frozenBayImage = {};
    if (dockedEditor == nullptr) {
        // The bay owns no component for an isolated editor, only its process.
        // The host itself may already be gone with its insert.
        auto* host = dockedHostAlive() ? dockedHost : nullptr;
        const bool wasHere = remoteShownHere_;
        if (host != nullptr) {
            host->setRemoteParameterObserver(nullptr);
            host->setRemoteGestureResetObserver(nullptr);
        }
        parkRemoteEditor();
        dockedHost = nullptr;
        resetRemoteDock();
        dockedEditorScale = 1.0f;
        applyingDockedEditorScale = false;
        // The other window's rack may have the same editor in its bay.
        if (host == nullptr || (!wasHere && host->remoteEditorShown())) return;
        if (keepRemoteWarm) keepWarm(host);
        else host->stopUiHost();
        return;
    }
    if (dockedEditor == nullptr) {
        dockedHost = nullptr;
        return;
    }
    // A capture may be printing this editor's window. Never block on it:
    // PrintWindow asks this thread to paint, so a blocking wait deadlocks.
    dockedEditor->removeComponentListener(this);
    dockedEditorLayoutPasses = 0;
    // A floating window may have taken ownership of the editor (reparented
    // away from the dock): the window owns it now, so release our pointers
    // without deleting.
    if (dockedEditor->getParentComponent() != nullptr
        && dockedEditor->getParentComponent() != &editorHolder) {
        dockedEditor = nullptr;
        dockedHost = nullptr;
        dockedEditorNaturalSize = {};
        dockedEditorScale = 1.0f;
        applyingDockedEditorScale = false;
        return;
    }
    editorHolder.removeChildComponent(dockedEditor);
    destroyEditorWhenIdle(dockedEditor, dockedHost);
    dockedEditor = nullptr;
    dockedHost = nullptr;
    dockedEditorNaturalSize = {};
    dockedEditorScale = 1.0f;
    applyingDockedEditorScale = false;
}

void RackView::hideDockedEditor() {
    // Nothing to thumbnail while the bay shows a panel instead.
    thumbnailWorker.clearRequest();
    // An isolated editor is a foreign window: its own process takes it off
    // screen and stays alive for the next show.
    parkRemoteEditor();
    if (dockedEditor != nullptr) dockedEditor->setVisible(false);
}

juce::Rectangle<int> RackView::remoteBayClientRect(const juce::Rectangle<int>& screenBounds) {
    auto* bayPeer = getPeer();
    if (bayPeer == nullptr) return screenBounds;
    // Global-to-local lands in logical client pixels; SetParent needs the
    // physical ones, so scale both position and size.
    const auto local = bayPeer->globalToLocal(screenBounds);
    const auto scale = bayPeer->getPlatformScaleFactor();
    return { juce::roundToInt(local.getX() * scale), juce::roundToInt(local.getY() * scale),
             juce::roundToInt(local.getWidth() * scale),
             juce::roundToInt(local.getHeight() * scale) };
}

juce::Rectangle<int> RackView::remoteEditorClientRect(
    const juce::Rectangle<int>& screenBounds) {
    return remoteEditorClientRectFor(dockedHost, screenBounds);
}

juce::Rectangle<int> RackView::remoteEditorClientRectFor(
    PluginHost* host, const juce::Rectangle<int>& screenBounds) {
    auto client = remoteBayClientRect(screenBounds);
    if (host == nullptr) return client;
    const auto natural = juce::Point<int>(host->remoteEditorWidth(),
                                          host->remoteEditorHeight());
    if (natural.x <= 0 || natural.y <= 0) return client;
    auto* peer = getPeer();
    const auto scale = peer != nullptr
        ? static_cast<float>(peer->getPlatformScaleFactor()) : 1.0f;
    const auto physicalW = static_cast<float>(natural.x) * scale;
    const auto physicalH = static_cast<float>(natural.y) * scale;
    if (physicalW <= 0.0f || physicalH <= 0.0f) return client;
    // Fill the bay as far as the tighter axis allows. Scaling up as well as
    // down keeps a small editor from sitting in the middle of a large bay;
    // the aspect ratio stays native, so nothing is stretched.
    const auto fitW = static_cast<float>(client.getWidth()) / physicalW;
    const auto fitH = static_cast<float>(client.getHeight()) / physicalH;
    const auto fit = juce::jmin(fitW, fitH);
    const auto width = juce::roundToInt(physicalW * fit);
    const auto height = juce::roundToInt(physicalH * fit);
    return { client.getX() + (client.getWidth() - width) / 2,
             client.getY() + (client.getHeight() - height) / 2, width, height };
}

bool RackView::remoteDocked() const {
    return dockedHost != nullptr && dockedEditor == nullptr && dockedHostAlive()
           && dockedHost->hasRemoteEditor();
}

bool RackView::panelOwnsBay() const {
    return eqFocused || dynamicsFocused || focusedEffectWindow != nullptr;
}

void RackView::setEditorPlaceholder(const juce::String& text) {
    noEditorBypass.setVisible(false);
    noEditorLabel.setVisible(text.isNotEmpty());
    if (text.isEmpty()) return;
    noEditorLabel.setText(text, juce::dontSendNotification);
    noEditorLabel.setBounds(editorHolder.getLocalBounds());
}

void RackView::resetRemoteDock() {
    remoteDock_ = {};
    remoteShownHere_ = false;
    remoteKnobsArmed_ = false;
    lastRemoteBayBounds = {};
    lastRemoteClientRect = {};
    lastLoggedRemoteRect_ = {};
    dockedEditorNaturalSize = {};
    remoteWaitSinceMs_ = 0.0;
    remoteDockedAtMs_ = juce::Time::getMillisecondCounterHiRes();
}

void RackView::parkRemoteEditor() {
    if (remoteShownHere_ && dockedHostAlive()) dockedHost->hideEditorInBay();
    remoteShownHere_ = false;
    remoteWaitSinceMs_ = 0.0;
}

void RackView::syncRemoteEditorSoon() {
    if (remoteSyncQueued_) return;
    remoteSyncQueued_ = true;
    juce::Component::SafePointer<RackView> safe(this);
    juce::Timer::callAfterDelay(15, [safe] {
        if (safe == nullptr) return;
        safe->remoteSyncQueued_ = false;
        safe->syncRemoteEditor();
    });
}

void RackView::syncRemoteEditor() {
    if (remoteSyncActive_) return;
    if (!remoteDocked()) {
        // A failed reload leaves the insert without a process to edit.
        if (dockedHost != nullptr && dockedEditor == nullptr && !panelOwnsBay()
            && dockedHostAlive()) {
            remoteShownHere_ = false;
            setEditorPlaceholder("Editor unavailable: the plugin is not running.");
        }
        return;
    }
    const juce::ScopedValueSetter<bool> active(remoteSyncActive_, true);
    auto* host = dockedHost;
    // A finished load and a failed start lead straight to the next decision.
    // Three steps cover the longest chain (load failed, start again, wait).
    for (int step = 0; step < 3; ++step) {
        host->pumpRemoteEditor();
        if (remoteShownHere_ && host->remoteEditorRefusedShow()) {
            juce::Logger::writeToLog("rack: editor could not be shown: " + dockedPluginName + " "
                                     + host->remoteEditorError());
            // One that hung is closed by now and gets its restart instead.
            remoteDock_.failed = host->remoteEditorRunning();
            remoteShownHere_ = false;
        }

        const auto bounds = editorHolder.getScreenBounds();
        const double now = juce::Time::getMillisecondCounterHiRes();
        // The UI host publishes the editor's size at scale 1.0 whenever the
        // plugin resizes its own UI. The fit has to follow, or the editor grows
        // out of the bay and over the neighbouring columns.
        const int naturalW = host->remoteEditorWidth();
        const int naturalH = host->remoteEditorHeight();
        const auto differs = [](int size, int fitted) {
            return std::abs(size - fitted) > juce::jmax(2, fitted / 50);
        };
        const bool resizedItself = naturalW > 0 && naturalH > 0
            && (differs(naturalW, dockedEditorNaturalSize.getWidth())
                || differs(naturalH, dockedEditorNaturalSize.getHeight()));

        remote_editor::Inputs in;
        in.visible = isShowing() && !panelOwnsBay() && !bounds.isEmpty();
        in.starting = host->remoteEditorStarting();
        in.ready = host->remoteEditorRunning();
        in.shownHere = remoteShownHere_ && host->remoteEditorShown();
        in.bayMoved = bounds != lastRemoteBayBounds;
        // A bay move is the user's and rare; a plugin that animates its size
        // can resize on every frame.
        in.refitDue = resizedItself && now - lastRemoteRefitMs >= 250.0;
        in.audioStalled = host->childHostStatus().failed;

        const auto loadingText = [this] {
            return remoteDock_.wasShown ? "Reopening plugin editor..."
                                        : "Loading plugin editor...";
        };
        // A loaded editor usually appears within a few milliseconds, too fast
        // for a message. One that draws itself for the first time may need
        // seconds, and an empty bay would look broken.
        const auto waitForWindow = [this, now, &loadingText] {
            if (remoteWaitSinceMs_ <= 0.0) remoteWaitSinceMs_ = now;
            if (now - remoteWaitSinceMs_ > 150.0) setEditorPlaceholder(loadingText());
            syncRemoteEditorSoon();
        };
        switch (remote_editor::decide(remoteDock_, in)) {
            case remote_editor::Action::none:
                if (!in.visible) return;
                if (host->remoteEditorBusy()) { // sent, but not on screen yet
                    waitForWindow();
                    return;
                }
                remoteWaitSinceMs_ = 0.0;
                if (!remoteDock_.wasShown)
                    juce::Logger::writeToLog("rack: editor open after "
                                             + juce::String(juce::roundToInt(now - remoteDockedAtMs_))
                                             + " ms " + dockedPluginName);
                remoteDock_.wasShown = true;
                setEditorPlaceholder({});
                if (!remoteKnobsArmed_) {
                    remoteKnobsArmed_ = true;
                    armRemoteKnobWatcher(host);
                }
                return;
            case remote_editor::Action::hide:
                parkRemoteEditor();
                return;
            case remote_editor::Action::start: {
                if (remoteDock_.wasShown) {
                    knobWatcher.resetRemoteGesture();
                    juce::Logger::writeToLog("rack: restarting missing editor: "
                                             + dockedPluginName);
                }
                setEditorPlaceholder(loadingText());
                remote_editor::noteStart(remoteDock_);
                remoteShownHere_ = false;
                juce::String error;
                auto* parent = getPeer() != nullptr ? getPeer()->getNativeHandle() : nullptr;
                if (!host->beginStartUiHost(host->getStateAsBase64(), parent,
                                            PluginHost::kEditorStartTimeoutMs, error))
                    juce::Logger::writeToLog("rack: editor start failed: " + dockedPluginName
                                             + " " + error);
                break;
            }
            case remote_editor::Action::wait: {
                setEditorPlaceholder(loadingText());
                juce::String error;
                const int polled = host->pollStartUiHost(error);
                if (polled == 0) {
                    syncRemoteEditorSoon();
                    return;
                }
                if (polled < 0)
                    juce::Logger::writeToLog("rack: editor load failed: " + dockedPluginName
                                             + " " + error);
                break;
            }
            case remote_editor::Action::show:
                // Busy with the last command (a preload drawing itself, a state
                // restore): this one goes out when that is done.
                if (!host->remoteEditorBusy())
                    showRemoteEditor(bounds, resizedItself && remoteDock_.wasShown);
                waitForWindow();
                return;
            case remote_editor::Action::blocked:
                remoteShownHere_ = false;
                setEditorPlaceholder("Editor unavailable while plugin audio is stalled.");
                return;
            case remote_editor::Action::giveUp:
                remoteShownHere_ = false;
                setEditorPlaceholder(
                    remoteDock_.wasShown && !remoteDock_.failed
                        ? juce::String("Editor stopped. Reselect the plugin to retry.")
                        : "Editor unavailable: " + host->remoteEditorError()
                              + "\nReselect the plugin to retry.");
                return;
        }
    }
    syncRemoteEditorSoon();
}

void RackView::showRemoteEditor(const juce::Rectangle<int>& bounds, bool refit) {
    auto* peer = getPeer();
    if (peer == nullptr) return;
    // The size the fit is measured from, read before the show: a resize that
    // the show itself triggers is then a change and gets its own fit.
    const juce::Rectangle<int> natural(dockedHost->remoteEditorWidth(),
                                       dockedHost->remoteEditorHeight());
    const auto client = remoteEditorClientRect(bounds);
    remoteShownHere_ = dockedHost->showEditorInBay(peer->getNativeHandle(), client.getX(),
                                                   client.getY(), client.getWidth(),
                                                   client.getHeight());
    if (!remoteShownHere_) return;
    dockedEditorNaturalSize = natural;
    lastRemoteBayBounds = bounds;
    lastRemoteClientRect = client;
    lastRemoteShowMs_ = juce::Time::getMillisecondCounterHiRes();
    if (refit) lastRemoteRefitMs = lastRemoteShowMs_;
    if (refit || !remoteDock_.wasShown)
        juce::Logger::writeToLog(juce::String(refit ? "rack: remote refit bay "
                                                    : "rack: remote first show bay ")
                                 + bounds.toString() + " client " + client.toString()
                                 + " natural " + juce::String(natural.getWidth()) + "x"
                                 + juce::String(natural.getHeight()) + " " + dockedPluginName);
}

void RackView::watchRemoteEditorRect() {
    // The child pins its window to the last show rect on every tick. This only
    // reports a plugin that gets out anyway, each new position once.
    if (!remoteShownHere_ || !remoteDocked() || !dockedHost->remoteEditorShown()
        || dockedHost->remoteEditorBusy())
        return;
    const double now = juce::Time::getMillisecondCounterHiRes();
    if (now - lastRemoteShowMs_ < 500.0 || now - lastRemoteRectCheckMs_ < 500.0) return;
    lastRemoteRectCheckMs_ = now;
    void* hwnd = dockedHost->remoteEditorHwnd();
    void* parentHwnd = getPeer() != nullptr ? getPeer()->getNativeHandle() : nullptr;
    if (hwnd == nullptr || parentHwnd == nullptr || lastRemoteClientRect.isEmpty()) return;
    const auto native = nativedisplay::windowRect(hwnd);
    const auto origin =
        nativedisplay::clientToScreen(parentHwnd, lastRemoteClientRect.getPosition());
    const juce::Rectangle<int> expect(origin.x, origin.y, lastRemoteClientRect.getWidth(),
                                      lastRemoteClientRect.getHeight());
    // A plugin that does not scale sits centred in the rect, smaller than it.
    if (expect.expanded(2).contains(native)) {
        lastLoggedRemoteRect_ = {};
        return;
    }
    if (native == lastLoggedRemoteRect_) return;
    lastLoggedRemoteRect_ = native;
    juce::Logger::writeToLog("rack: remote editor outside its rect, expected "
                             + expect.toString() + " got " + native.toString() + " strips "
                             + juce::String(dockedHost->remoteGateStrips()) + " regates "
                             + juce::String(dockedHost->remoteGateRegates()) + " reentrant "
                             + juce::String(dockedHost->remoteGateReentrant()) + " "
                             + dockedPluginName);
}

void RackView::armRemoteKnobWatcher(PluginHost* host) {
    if (host == nullptr || !host->hasRemoteEditor()) return;
    // The touch strip follows the isolated editor. There is no in-process
    // instance, so the dials come from the child's parameter metadata and
    // strip moves leave through the UI host only: it applies them to its
    // instance and its listener echoes them back over toApp, and the app
    // drain is the only child writer. Writing straight to the child here would
    // make two writers again, so a UI-host state blob could miss an edit that
    // only reached the child ring. If the UI ring is full the edit waits in
    // pendingUiHostParams_ and the echo arrives later.
    // Editor-side edits arrive through the host's observer below.
    juce::Component::SafePointer<RackView> safe(this);
    host->requestParameterInfoAsync(5000, [safe, host](bool ok, const juce::String& error) {
        // The answer can take seconds: the bay may hold another plugin by now.
        if (safe == nullptr || safe->dockedHost != host || !safe->remoteDocked()) return;
        std::vector<PluginKnobWatcher::RemoteParameter> descriptors;
        if (ok) {
            for (const auto& info : host->parameterInfo()) {
                PluginKnobWatcher::RemoteParameter entry;
                entry.index = info.index;
                entry.name = info.name;
                entry.defaultValue = info.defaultValue;
                entry.numSteps = info.numSteps;
                descriptors.push_back(entry);
            }
        } else {
            juce::Logger::writeToLog("rack: remote parameter metadata unavailable (" + error
                                     + "); the touch strip stays empty");
        }
        auto* rack = safe.getComponent();
        rack->knobWatcher.setRemote(std::move(descriptors), [host](int index, float value) {
            host->pushParameterToHost(index, value);
        });
        host->setRemoteParameterObserver(
            [rack](int index, float value, bool gestureStart, bool gestureEnd,
                   const juce::String& text) {
                rack->knobWatcher.setRemoteValue(index, value, gestureStart, gestureEnd, text);
            });
        host->setRemoteGestureResetObserver([rack] { rack->knobWatcher.resetRemoteGesture(); });
    });
}

// Brings the insert editor back once no panel owns the bay any more.
void RackView::showDockedEditor() {
    if (remoteDocked()) {
        // A moment later and only once: switching panels closes one before it
        // opens the next, and picking another plugin closes them all first. The
        // editor must not flash up in between.
        if (remoteLayoutQueued_) return;
        remoteLayoutQueued_ = true;
        juce::Component::SafePointer<RackView> safe(this);
        juce::MessageManager::callAsync([safe] {
            if (safe == nullptr) return;
            safe->remoteLayoutQueued_ = false;
            safe->resized();
        });
        return;
    }
    if (dockedEditor == nullptr || eqFocused || dynamicsFocused || focusedEffectWindow != nullptr) return;
    if (dockedEditor->getParentComponent() != &editorHolder) return;
    dockedEditor->setVisible(true);
    resized();
}

bool RackView::pluginHostAlive(PluginHost* host) const {
    if (host == nullptr) return false;
    for (const auto& ch : audioEngine.getChannels()) {
        for (const auto& insert : ch->inserts) {
            if (&insert->pluginHost == host) return true;
        }
    }
    for (const auto& out : audioEngine.getOutputs()) {
        for (const auto& insert : out->inserts) {
            if (&insert->pluginHost == host) return true;
        }
    }
    for (const auto& bus : audioEngine.getBuses()) {
        for (const auto& insert : bus->inserts) {
            if (&insert->pluginHost == host) return true;
        }
    }
    return false;
}

bool RackView::dockedHostAlive() const {
    return pluginHostAlive(dockedHost);
}

void RackView::focusEq() {
    closeDynamicsWindow();
    if (eqWindow != nullptr) {
        eqFocused = true;
        hideDockedEditor();
        if (eqWindow->getParentComponent() != &editorHolder)
            editorHolder.addAndMakeVisible(eqWindow);
        resized();
        return;
    }
    if (auto* ch = currentChannel()) {
        juce::Component::SafePointer<RackView> safe(this);
        const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
        auto* window = new EQWindow(
            "EQ - " + ch->name, ch->eqBands,
            [safe](const std::vector<pluginrack::EqBand>& bands) {
                if (safe == nullptr) return;
                safe->audioEngine.setChannelEqBypassed(safe->selectedChainId(), false);
                safe->audioEngine.setChannelEq(safe->selectedChainId(), bands);
            },
            liveRateHz, true, ch->eqRtaOffsetDb, ch->eqRtaWeighting);
        window->applySpectrumOffset = [safe](float offsetDb) {
            if (safe == nullptr) return;
            safe->audioEngine.setChannelEqRtaOffset(safe->selectedChainId(), offsetDb);
        };
        window->applyWeighting = [safe](int weighting) {
            if (safe == nullptr) return;
            safe->audioEngine.setChannelEqRtaWeighting(safe->selectedChainId(), weighting);
        };
        window->pullAnalyzerTap = [safe](bool postEq, float* destL, float* destR) {
            if (safe == nullptr) return;
            if (auto* c = safe->currentChannel())
                c->eqTap.snapshot(postEq, destL, destR, EQWindow::kAnalyzerFftSize);
        };
        window->setAnalyzerTapMode = [safe](int mode) {
            if (safe == nullptr) return;
            if (auto* c = safe->currentChannel())
                c->eqTap.setMode(static_cast<std::uint32_t>(mode));
        };
        window->setAnalyzerMode(EQWindow::kAnalyzerPost);
        // Delay knob: seed from the channel and persist through the engine,
        // engaging the EQ on edit (same rule as a band drag).
        window->setDelayMs(ch->eqDelayMs);
        window->applyDelayMs = [safe](float delayMs) {
            if (safe == nullptr) return;
            const auto channelId = safe->selectedChainId();
            safe->audioEngine.setChannelEqBypassed(channelId, false);
            safe->audioEngine.setChannelEqDelay(channelId, delayMs);
        };
        window->setPhaseFlip(ch->eqPhaseFlip.get());
        window->applyPhaseFlip = [safe](bool flipped) {
            if (safe == nullptr) return;
            const auto channelId = safe->selectedChainId();
            safe->audioEngine.setChannelEqBypassed(channelId, false);
            safe->audioEngine.setChannelEqPhaseFlip(channelId, flipped);
        };
        // Whole-EQ enable: seed from the channel's bypass flag, persist
        // clicks through the engine, and keep the card badge in step.
        window->setEqEnabled(!ch->eqBypassed.get());
        window->applyEnabled = [safe](bool enabled) {
            if (safe == nullptr) return;
            safe->audioEngine.setChannelEqBypassed(safe->selectedChainId(), !enabled);
            safe->refreshSlots();
        };
        eqWindow = window;
        eqFocused = true;
        hideDockedEditor();
        editorHolder.addAndMakeVisible(eqWindow);
        window->onCloseRequest = [safe] {
            if (safe == nullptr) return;
            safe->closeEqWindow();
        };
        resized();
    } else if (auto* out = currentOutput()) {
        const std::uint32_t outputId = (std::uint32_t)selectedId;
        juce::Component::SafePointer<RackView> safe(this);
        const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
        auto* window = new EQWindow(
            "EQ - " + out->name, out->eqBands,
            [safe, outputId](const std::vector<pluginrack::EqBand>& bands) {
                if (safe == nullptr) return;
                safe->audioEngine.setOutputEqBypassed(outputId, false);
                safe->audioEngine.setOutputEq(outputId, bands);
            },
            liveRateHz, true, out->eqRtaOffsetDb, out->eqRtaWeighting);
        window->applySpectrumOffset = [safe, outputId](float offsetDb) {
            if (safe == nullptr) return;
            safe->audioEngine.setOutputEqRtaOffset(outputId, offsetDb);
        };
        window->applyWeighting = [safe, outputId](int weighting) {
            if (safe == nullptr) return;
            safe->audioEngine.setOutputEqRtaWeighting(outputId, weighting);
        };
        window->pullAnalyzerTap = [safe](bool postEq, float* destL, float* destR) {
            if (safe == nullptr) return;
            if (auto* o = safe->currentOutput())
                o->eqTap.snapshot(postEq, destL, destR, EQWindow::kAnalyzerFftSize);
        };
        window->setAnalyzerTapMode = [safe](int mode) {
            if (safe == nullptr) return;
            if (auto* o = safe->currentOutput())
                o->eqTap.setMode(static_cast<std::uint32_t>(mode));
        };
        window->setAnalyzerMode(EQWindow::kAnalyzerPost);
        // Delay knob, same contract as the channel branch above.
        window->setDelayMs(out->eqDelayMs);
        window->applyDelayMs = [safe, outputId](float delayMs) {
            if (safe == nullptr) return;
            safe->audioEngine.setOutputEqBypassed(outputId, false);
            safe->audioEngine.setOutputEqDelay(outputId, delayMs);
        };
        window->setPhaseFlip(out->eqPhaseFlip.get());
        window->applyPhaseFlip = [safe, outputId](bool flipped) {
            if (safe == nullptr) return;
            safe->audioEngine.setOutputEqBypassed(outputId, false);
            safe->audioEngine.setOutputEqPhaseFlip(outputId, flipped);
        };
        // Whole-EQ enable, same contract as the channel branch above.
        window->setEqEnabled(!out->eqBypassed.get());
        window->applyEnabled = [safe, outputId](bool enabled) {
            if (safe == nullptr) return;
            safe->audioEngine.setOutputEqBypassed(outputId, !enabled);
            safe->refreshSlots();
        };
        eqWindow = window;
        eqFocused = true;
        hideDockedEditor();
        editorHolder.addAndMakeVisible(eqWindow);
        window->onCloseRequest = [safe] {
            if (safe == nullptr) return;
            safe->closeEqWindow();
        };
        resized();
    }
}

void RackView::closeEqWindow() {
    if (eqWindow == nullptr) return;
    auto* doomed = eqWindow;
    eqWindow = nullptr;
    eqFocused = false;
    editorHolder.removeChildComponent(doomed);
    delete doomed;
    if (focusedEffectWindow == nullptr) showDockedEditor();
}

void RackView::closeEffectWindows() {
    if (focusedEffectWindow == nullptr) return;
    // Each panel's RTA reads its own plugin's tap; switching that tap off with
    // the panel keeps the next surface opened on this strip from reading a
    // ring nobody writes any more.
    const bool hadMultiband = multibandWindow != nullptr;
    const bool hadDeEsser = deEsserWindow != nullptr;
    const bool hadLimiter = limiterWindow != nullptr;
    const bool hadFeedback = feedbackSuppressorWindow != nullptr;
    const auto muteTaps = [hadMultiband, hadDeEsser, hadLimiter, hadFeedback](auto& strip) {
        if (hadMultiband) strip.multibandTap.setMode(AudioEngine::AnalyzerTap::kOff);
        if (hadDeEsser) strip.deEsserTap.setMode(AudioEngine::AnalyzerTap::kOff);
        if (hadLimiter) strip.limiterTap.setMode(AudioEngine::AnalyzerTap::kOff);
        if (hadFeedback) strip.feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
    };
    if (auto* c = currentChannel()) muteTaps(*c);
    if (auto* o = currentOutput()) muteTaps(*o);
    auto* doomed = focusedEffectWindow;
    focusedEffectWindow = nullptr;
    multibandWindow = nullptr;
    deEsserWindow = nullptr;
    limiterWindow = nullptr;
    feedbackSuppressorWindow = nullptr;
    delayWindow = nullptr;
    reverbWindow = nullptr;
    saturationWindow = nullptr;
    spectralDenoiserWindow = nullptr;
    generatorWindow = nullptr;
    eqFocused = false;
    dynamicsFocused = false;
    editorHolder.removeChildComponent(doomed);
    delete doomed;
    showDockedEditor();
}

void RackView::focusMultiband() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    const bool isOutput = selectedIsOutput;
    auto* channel = isOutput ? nullptr : currentChannel();
    auto* output = isOutput ? currentOutput() : nullptr;
    if (channel == nullptr && output == nullptr) return;

    juce::Component::SafePointer<RackView> safe(this);
    if (isOutput) {
        if (output->multibandEffects.empty()) {
            auto effects = output->multibandEffects;
            effects.push_back(pluginrack::makeDefaultMultibandEffect(1));
            audioEngine.setOutputMultiband(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::Multiband, 1});
        }
    } else if (channel->multibandEffects.empty()) {
        auto effects = channel->multibandEffects;
        effects.push_back(pluginrack::makeDefaultMultibandEffect(1));
        audioEngine.setChannelMultiband(channel->id, effects);
        audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::Multiband, 1});
    }
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    // The engine setters copy the vector into the strip under the state lock,
    // so front() below already reads the effect the empty-check added.
    const auto& stripName = isOutput ? output->name : channel->name;
    const auto& initial = isOutput ? output->multibandEffects : channel->multibandEffects;
    auto* window = new MultibandWindow(
        "Multiband Compressor - " + stripName, initial.front(),
        [safe, isOutput](const pluginrack::MultibandEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* out = safe->currentOutput();
                if (out == nullptr) return;
                auto effects = out->multibandEffects;
                effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputMultiband(out->id, effects);
            } else {
                auto* ch = safe->currentChannel();
                if (ch == nullptr) return;
                auto effects = ch->multibandEffects;
                effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelMultiband(ch->id, effects);
            }
        }, isOutput ? output->multibandRtaOffsetDb : channel->multibandRtaOffsetDb,
        isOutput ? output->multibandRtaWeighting : channel->multibandRtaWeighting,
        liveRateHz);
    window->applySpectrumOffset = [safe, isOutput](float offsetDb) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput())
                safe->audioEngine.setOutputMultibandRtaOffset(out->id, offsetDb);
        } else if (auto* ch = safe->currentChannel()) {
            safe->audioEngine.setChannelMultibandRtaOffset(ch->id, offsetDb);
        }
    };
    window->applyWeighting = [safe, isOutput](int weighting) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput())
                safe->audioEngine.setOutputMultibandRtaWeighting(out->id, weighting);
        } else if (auto* ch = safe->currentChannel()) {
            safe->audioEngine.setChannelMultibandRtaWeighting(ch->id, weighting);
        }
    };
    if (isOutput) output->multibandTap.setMode(AudioEngine::AnalyzerTap::kPost);
    else channel->multibandTap.setMode(AudioEngine::AnalyzerTap::kPost);
    window->pullAnalyzerTap = [safe, isOutput](bool post, float* l, float* r, int n) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput()) out->multibandTap.snapshot(post, l, r, n);
        } else {
            if (auto* ch = safe->currentChannel()) ch->multibandTap.snapshot(post, l, r, n);
        }
    };
    window->onClose = [safe] { if (safe != nullptr) safe->closeEffectWindows(); };
    multibandWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    rebuild();
    resized();
}

void RackView::focusDeEsser() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    const bool isOutput = selectedIsOutput;
    auto* channel = isOutput ? nullptr : currentChannel();
    auto* output = isOutput ? currentOutput() : nullptr;
    if (channel == nullptr && output == nullptr) return;

    juce::Component::SafePointer<RackView> safe(this);
    if (isOutput) {
        if (output->deEsserEffects.empty()) {
            auto effects = output->deEsserEffects;
            effects.push_back(pluginrack::makeDefaultDeEsserEffect(1));
            audioEngine.setOutputDeEssers(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::DeEsser, 1});
        }
    } else if (channel->deEsserEffects.empty()) {
        auto effects = channel->deEsserEffects;
        effects.push_back(pluginrack::makeDefaultDeEsserEffect(1));
        audioEngine.setChannelDeEssers(channel->id, effects);
        audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::DeEsser, 1});
    }
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    const auto& stripName = isOutput ? output->name : channel->name;
    const auto& initial = isOutput ? output->deEsserEffects : channel->deEsserEffects;
    auto* window = new DeEsserWindow(
        "De-esser - " + stripName, initial.front(),
        [safe, isOutput](const pluginrack::DeEsserEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* out = safe->currentOutput();
                if (out == nullptr) return;
                auto effects = out->deEsserEffects;
                effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputDeEssers(out->id, effects);
            } else {
                auto* ch = safe->currentChannel();
                if (ch == nullptr) return;
                auto effects = ch->deEsserEffects;
                effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelDeEssers(ch->id, effects);
            }
        }, isOutput ? output->deEsserRtaOffsetDb : channel->deEsserRtaOffsetDb,
        isOutput ? output->deEsserRtaWeighting : channel->deEsserRtaWeighting,
        liveRateHz);
    window->applySpectrumOffset = [safe, isOutput](float offsetDb) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput())
                safe->audioEngine.setOutputDeEsserRtaOffset(out->id, offsetDb);
        } else if (auto* ch = safe->currentChannel()) {
            safe->audioEngine.setChannelDeEsserRtaOffset(ch->id, offsetDb);
        }
    };
    window->applyWeighting = [safe, isOutput](int weighting) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput())
                safe->audioEngine.setOutputDeEsserRtaWeighting(out->id, weighting);
        } else if (auto* ch = safe->currentChannel()) {
            safe->audioEngine.setChannelDeEsserRtaWeighting(ch->id, weighting);
        }
    };
    if (isOutput) output->deEsserTap.setMode(AudioEngine::AnalyzerTap::kPost);
    else channel->deEsserTap.setMode(AudioEngine::AnalyzerTap::kPost);
    window->pullAnalyzerTap = [safe, isOutput](bool post, float* l, float* r, int n) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput()) out->deEsserTap.snapshot(post, l, r, n);
        } else {
            if (auto* ch = safe->currentChannel()) ch->deEsserTap.snapshot(post, l, r, n);
        }
    };
    window->onClose = [safe] { if (safe != nullptr) safe->closeEffectWindows(); };
    deEsserWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    rebuild();
    resized();
}

void RackView::focusLimiter() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    const bool isOutput = selectedIsOutput;
    auto* channel = isOutput ? nullptr : currentChannel();
    auto* output = isOutput ? currentOutput() : nullptr;
    if (channel == nullptr && output == nullptr) return;

    juce::Component::SafePointer<RackView> safe(this);
    if (isOutput) {
        if (output->limiterEffects.empty()) {
            auto effects = output->limiterEffects;
            effects.push_back(pluginrack::makeDefaultLimiterEffect(1));
            audioEngine.setOutputLimiters(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::Limiter, 1});
        }
    } else if (channel->limiterEffects.empty()) {
        auto effects = channel->limiterEffects;
        effects.push_back(pluginrack::makeDefaultLimiterEffect(1));
        audioEngine.setChannelLimiters(channel->id, effects);
        audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::Limiter, 1});
    }
    const auto& stripName = isOutput ? output->name : channel->name;
    const auto& initial = isOutput ? output->limiterEffects : channel->limiterEffects;
    auto* window = new LimiterWindow(
        "Limiter - " + stripName, initial.front(),
        [safe, isOutput](const pluginrack::LimiterEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* out = safe->currentOutput();
                if (out == nullptr) return;
                auto effects = out->limiterEffects;
                effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputLimiters(out->id, effects);
            } else {
                auto* ch = safe->currentChannel();
                if (ch == nullptr) return;
                auto effects = ch->limiterEffects;
                effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelLimiters(ch->id, effects);
            }
        });
    if (isOutput) output->limiterTap.setMode(AudioEngine::AnalyzerTap::kPost);
    else channel->limiterTap.setMode(AudioEngine::AnalyzerTap::kPost);
    window->pullAnalyzerTap = [safe, isOutput](bool post, float* l, float* r, int n) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput()) out->limiterTap.snapshot(post, l, r, n);
        } else {
            if (auto* ch = safe->currentChannel()) ch->limiterTap.snapshot(post, l, r, n);
        }
    };
    window->onClose = [safe] { if (safe != nullptr) safe->closeEffectWindows(); };
    limiterWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    // Same as the Multiband/De-esser focus paths: opening here can have just
    // added the limiter, and the card list must show it before the layout.
    rebuild();
    resized();
}

void RackView::focusFeedbackSuppressor() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    const bool isOutput = selectedIsOutput;
    auto* channel = isOutput ? nullptr : currentChannel();
    auto* output = isOutput ? currentOutput() : nullptr;
    if (channel == nullptr && output == nullptr) return;
    juce::Component::SafePointer<RackView> safe(this);
    if (isOutput) {
        if (output->feedbackSuppressorEffects.empty()) {
            auto effects = output->feedbackSuppressorEffects;
            effects.push_back(pluginrack::makeDefaultFeedbackSuppressorEffect(1));
            audioEngine.setOutputFeedbackSuppressors(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::FeedbackSuppressor, 1});
        }
    } else if (channel->feedbackSuppressorEffects.empty()) {
        auto effects = channel->feedbackSuppressorEffects;
        effects.push_back(pluginrack::makeDefaultFeedbackSuppressorEffect(1));
        audioEngine.setChannelFeedbackSuppressors(channel->id, effects);
        audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::FeedbackSuppressor, 1});
    }
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    const auto& stripName = isOutput ? output->name : channel->name;
    const auto& initial = isOutput ? output->feedbackSuppressorEffects : channel->feedbackSuppressorEffects;
    auto* window = new FeedbackSuppressorWindow(
        "Feedback Suppressor - " + stripName, initial.front(),
        [safe, isOutput](const pluginrack::FeedbackSuppressorEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* out = safe->currentOutput();
                if (out == nullptr) return;
                auto effects = out->feedbackSuppressorEffects;
                const auto it = std::find_if(effects.begin(), effects.end(), [&effect](const auto& e) {
                    return e.id == effect.id;
                });
                if (it == effects.end())
                    effects.push_back(effect);
                else
                    effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputFeedbackSuppressors(out->id, effects);
            } else {
                auto* ch = safe->currentChannel();
                if (ch == nullptr) return;
                auto effects = ch->feedbackSuppressorEffects;
                const auto it = std::find_if(effects.begin(), effects.end(), [&effect](const auto& e) {
                    return e.id == effect.id;
                });
                if (it == effects.end())
                    effects.push_back(effect);
                else
                    effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelFeedbackSuppressors(ch->id, effects);
            }
        }, isOutput ? output->feedbackSuppressorRtaOffsetDb : channel->feedbackSuppressorRtaOffsetDb,
        isOutput ? output->feedbackSuppressorRtaWeighting : channel->feedbackSuppressorRtaWeighting,
        liveRateHz);
    window->applySpectrumOffset = [safe, isOutput](float offsetDb) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput())
                safe->audioEngine.setOutputFeedbackSuppressorRtaOffset(out->id, offsetDb);
        } else if (auto* ch = safe->currentChannel()) {
            safe->audioEngine.setChannelFeedbackSuppressorRtaOffset(ch->id, offsetDb);
        }
    };
    window->applyWeighting = [safe, isOutput](int weighting) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput())
                safe->audioEngine.setOutputFeedbackSuppressorRtaWeighting(out->id, weighting);
        } else if (auto* ch = safe->currentChannel()) {
            safe->audioEngine.setChannelFeedbackSuppressorRtaWeighting(ch->id, weighting);
        }
    };
    if (isOutput) output->feedbackTap.setMode(AudioEngine::AnalyzerTap::kPost);
    else channel->feedbackTap.setMode(AudioEngine::AnalyzerTap::kPost);
    window->pullAnalyzerTap = [safe, isOutput](bool postEq, float* l, float* r, int n) {
        if (safe == nullptr) return;
        if (isOutput) {
            if (auto* out = safe->currentOutput()) out->feedbackTap.snapshot(postEq, l, r, n);
        } else {
            if (auto* ch = safe->currentChannel()) ch->feedbackTap.snapshot(postEq, l, r, n);
        }
    };
    window->pullNotches = [safe, isOutput](float* f, float* d, int n) {
        if (safe == nullptr) return 0;
        if (isOutput) {
            const auto* out = safe->currentOutput();
            if (out == nullptr) return 0;
            return safe->audioEngine.getOutputFeedbackNotches(out->id, f, d, n);
        }
        const auto* ch = safe->currentChannel();
        if (ch == nullptr) return 0;
        return safe->audioEngine.getChannelFeedbackNotches(ch->id, f, d, n);
    };
    window->onClose = [safe] {
        if (safe == nullptr) return;
        if (auto* c = safe->currentChannel()) c->feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
        if (auto* o = safe->currentOutput()) o->feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
        safe->closeEffectWindows();
    };
    feedbackSuppressorWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    // Opening here can have just added the suppressor; the card list must show
    // it before the layout, like the other focus paths.
    rebuild();
    resized();
}


void RackView::focusSpectralDenoiser() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    juce::Component::SafePointer<RackView> safe(this);
    const bool isOutput = selectedIsOutput;
    std::uint32_t stripId = 0;
    const pluginrack::SpectralDenoiserEffect* initial = nullptr;

    if (isOutput) {
        auto* output = currentOutput();
        if (output == nullptr) return;
        if (output->spectralDenoiserEffects.empty()) {
            auto effects = output->spectralDenoiserEffects;
            effects.push_back(pluginrack::makeDefaultSpectralDenoiserEffect(1));
            audioEngine.setOutputSpectralDenoisers(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::SpectralDenoiser, 1});
        }
        stripId = output->id;
        initial = &output->spectralDenoiserEffects.front();
    } else {
        auto* channel = currentChannel();
        if (channel == nullptr) return;
        if (channel->spectralDenoiserEffects.empty()) {
            auto effects = channel->spectralDenoiserEffects;
            effects.push_back(pluginrack::makeDefaultSpectralDenoiserEffect(1));
            audioEngine.setChannelSpectralDenoisers(channel->id, effects);
            audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::SpectralDenoiser, 1});
        }
        stripId = channel->id;
        initial = &channel->spectralDenoiserEffects.front();
    }

    auto* window = new SpectralDenoiserWindow(
        "Spectral Denoiser - " + juce::String(isOutput ? currentOutput()->name : currentChannel()->name),
        *initial, audioEngine, isOutput, stripId,
        [safe, isOutput](const pluginrack::SpectralDenoiserEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* output = safe->currentOutput();
                if (output == nullptr) return;
                auto effects = output->spectralDenoiserEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputSpectralDenoisers(output->id, effects);
            } else {
                auto* channel = safe->currentChannel();
                if (channel == nullptr) return;
                auto effects = channel->spectralDenoiserEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelSpectralDenoisers(channel->id, effects);
            }
        });
    window->onClose = [safe] { if (safe != nullptr) safe->closeEffectWindows(); };
    spectralDenoiserWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    resized();
}

void RackView::focusGenerator() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    juce::Component::SafePointer<RackView> safe(this);
    const bool isOutput = selectedIsOutput;
    const pluginrack::GeneratorEffect* initial = nullptr;
    juce::String stripName;

    if (isOutput) {
        auto* output = currentOutput();
        if (output == nullptr) return;
        if (output->generatorEffects.empty()) {
            auto effects = output->generatorEffects;
            effects.push_back(pluginrack::makeDefaultGeneratorEffect(1));
            audioEngine.setOutputGenerators(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::Generator, 1});
        }
        stripName = output->name;
        initial = &output->generatorEffects.front();
    } else {
        auto* channel = currentChannel();
        if (channel == nullptr) return;
        if (channel->generatorEffects.empty()) {
            auto effects = channel->generatorEffects;
            effects.push_back(pluginrack::makeDefaultGeneratorEffect(1));
            audioEngine.setChannelGenerators(channel->id, effects);
            audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::Generator, 1});
        }
        stripName = channel->name;
        initial = &channel->generatorEffects.front();
    }

    auto* window = new GeneratorWindow(
        "Generator - " + stripName, *initial,
        [safe, isOutput](const pluginrack::GeneratorEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* output = safe->currentOutput();
                if (output == nullptr) return;
                auto effects = output->generatorEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputGenerators(output->id, effects);
            } else {
                auto* channel = safe->currentChannel();
                if (channel == nullptr) return;
                auto effects = channel->generatorEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelGenerators(channel->id, effects);
            }
        });
    window->onClose = [safe] { if (safe != nullptr) safe->closeEffectWindows(); };
    generatorWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    rebuild();
    resized();
}

pluginrack::SaturationLevels RackView::saturationLevels(bool isOutput, std::uint32_t effectId) const {
    // Same UI-thread read of the engine's effect lists as the card refresh;
    // the peaks themselves are lock-free atomics written by the render thread.
    const auto lookup = [effectId](const auto& effects, const auto& meters) {
        for (std::size_t i = 0; i < effects.size() && i < meters.size(); ++i)
            if (effects[i].id == effectId) return meters[i].read();
        return pluginrack::SaturationLevels{};
    };
    if (isOutput) {
        if (const auto* output = currentOutput())
            return lookup(output->saturationEffects, output->saturationMeters);
    } else if (const auto* channel = currentChannel()) {
        return lookup(channel->saturationEffects, channel->saturationMeters);
    }
    return pluginrack::SaturationLevels{};
}

void RackView::focusSaturation() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    juce::Component::SafePointer<RackView> safe(this);
    const bool isOutput = selectedIsOutput;
    const pluginrack::SaturationEffect* initial = nullptr;

    if (isOutput) {
        auto* output = currentOutput();
        if (output == nullptr) return;
        if (output->saturationEffects.empty()) {
            auto effects = output->saturationEffects;
            effects.push_back(pluginrack::makeDefaultSaturationEffect(1));
            audioEngine.setOutputSaturations(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::Saturation, 1});
        }
        initial = &output->saturationEffects.front();
    } else {
        auto* channel = currentChannel();
        if (channel == nullptr) return;
        if (channel->saturationEffects.empty()) {
            auto effects = channel->saturationEffects;
            effects.push_back(pluginrack::makeDefaultSaturationEffect(1));
            audioEngine.setChannelSaturations(channel->id, effects);
            audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::Saturation, 1});
        }
        initial = &channel->saturationEffects.front();
    }

    auto* window = new SaturationWindow(
        "Saturation - " + juce::String(isOutput ? currentOutput()->name : currentChannel()->name),
        *initial,
        [safe, isOutput](const pluginrack::SaturationEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* output = safe->currentOutput();
                if (output == nullptr) return;
                auto effects = output->saturationEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputSaturations(output->id, effects);
            } else {
                auto* channel = safe->currentChannel();
                if (channel == nullptr) return;
                auto effects = channel->saturationEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelSaturations(channel->id, effects);
            }
        });
    window->onClose = [safe] { if (safe != nullptr) safe->closeEffectWindows(); };
    window->pullLevels = [safe, isOutput, effectId = initial->id]() {
        if (safe == nullptr) return pluginrack::SaturationLevels{};
        return safe->saturationLevels(isOutput, effectId);
    };
    saturationWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    resized();
}

void RackView::focusReverb() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    juce::Component::SafePointer<RackView> safe(this);
    const bool isOutput = selectedIsOutput;
    const pluginrack::ReverbEffect* initial = nullptr;

    if (isOutput) {
        auto* output = currentOutput();
        if (output == nullptr) return;
        if (output->reverbEffects.empty()) {
            auto effects = output->reverbEffects;
            effects.push_back(pluginrack::makeDefaultReverbEffect(1));
            audioEngine.setOutputReverbs(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::Reverb, 1});
        }
        initial = &output->reverbEffects.front();
    } else {
        auto* channel = currentChannel();
        if (channel == nullptr) return;
        if (channel->reverbEffects.empty()) {
            auto effects = channel->reverbEffects;
            effects.push_back(pluginrack::makeDefaultReverbEffect(1));
            audioEngine.setChannelReverbs(channel->id, effects);
            audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::Reverb, 1});
        }
        initial = &channel->reverbEffects.front();
    }

    auto* window = new ReverbWindow(
        "Reverb - " + juce::String(isOutput ? currentOutput()->name : currentChannel()->name),
        *initial,
        [safe, isOutput](const pluginrack::ReverbEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* output = safe->currentOutput();
                if (output == nullptr) return;
                auto effects = output->reverbEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputReverbs(output->id, effects);
            } else {
                auto* channel = safe->currentChannel();
                if (channel == nullptr) return;
                auto effects = channel->reverbEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelReverbs(channel->id, effects);
            }
        });
    window->onClose = [safe] { if (safe != nullptr) safe->closeEffectWindows(); };
    reverbWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    resized();
}

void RackView::focusDelay() {
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();

    juce::Component::SafePointer<RackView> safe(this);
    const bool isOutput = selectedIsOutput;
    const pluginrack::DelayEffect* initial = nullptr;

    if (isOutput) {
        auto* output = currentOutput();
        if (output == nullptr) return;
        if (output->delayEffects.empty()) {
            auto effects = output->delayEffects;
            effects.push_back(pluginrack::makeDefaultDelayEffect(1));
            audioEngine.setOutputDelays(output->id, effects);
            audioEngine.ensureOutputChainItem(output->id, {pluginrack::ChainItemType::Delay, 1});
        }
        initial = &output->delayEffects.front();
    } else {
        auto* channel = currentChannel();
        if (channel == nullptr) return;
        if (channel->delayEffects.empty()) {
            auto effects = channel->delayEffects;
            effects.push_back(pluginrack::makeDefaultDelayEffect(1));
            audioEngine.setChannelDelays(channel->id, effects);
            audioEngine.ensureChannelChainItem(channel->id, {pluginrack::ChainItemType::Delay, 1});
        }
        initial = &channel->delayEffects.front();
    }

    auto* window = new DelayWindow(
        "Delay - " + juce::String(isOutput ? currentOutput()->name : currentChannel()->name),
        *initial,
        [safe, isOutput](const pluginrack::DelayEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            if (isOutput) {
                auto* output = safe->currentOutput();
                if (output == nullptr) return;
                auto effects = output->delayEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputDelays(output->id, effects);
            } else {
                auto* channel = safe->currentChannel();
                if (channel == nullptr) return;
                auto effects = channel->delayEffects;
                const auto it = std::find_if(effects.begin(), effects.end(),
                    [&effect](const auto& e) { return e.id == effect.id; });
                if (it == effects.end()) effects.push_back(effect);
                else effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelDelays(channel->id, effects);
            }
        });
    window->onClose = [safe] { if (safe != nullptr) safe->closeEffectWindows(); };
    delayWindow = window;
    focusedEffectWindow = window;
    hideDockedEditor();
    editorHolder.addAndMakeVisible(window);
    resized();
}

void RackView::focusDiagnosticsWindow(pluginrack::ChainItemType type) {
    if (type == pluginrack::ChainItemType::SpectralDenoiser) focusSpectralDenoiser();
    else if (type == pluginrack::ChainItemType::FeedbackSuppressor) focusFeedbackSuppressor();
}

void RackView::focusDynamics(pluginrack::DynamicsEffectType type) {
    // The bay holds one panel at a time: a plugin-backed panel would otherwise
    // stay docked beside the Dynamics panel, keep its FFT timer alive and leave
    // its analyzer tap armed. Both the reuse and the fresh-open paths land here
    // first, so the other panels come down before the Dynamics window is made.
    closeEffectWindows();
    if (dynamicsWindow != nullptr) {
        if (dynamicsWindow->getType() != type) {
            closeDynamicsWindow();
        } else {
            dynamicsFocused = true;
            hideDockedEditor();
            closeEqWindow();
            if (dynamicsWindow->getParentComponent() != &editorHolder)
                editorHolder.addAndMakeVisible(dynamicsWindow);
            refreshDynamicsButtons();
            resized();
            return;
        }
    }

    const auto effectName = [type] {
        switch (type) {
            case pluginrack::DynamicsEffectType::Compressor: return juce::String("Compressor");
            case pluginrack::DynamicsEffectType::Gate: return juce::String("Gate");
        }
        return juce::String("Effect");
    };
    const auto findEffect = [type](std::vector<pluginrack::DynamicsEffect>& effects) {
        return std::find_if(effects.begin(), effects.end(),
                            [type](const auto& effect) { return effect.type == type; });
    };
    const auto findGate = [](std::vector<pluginrack::DynamicsEffect>& effects) {
        return std::find_if(effects.begin(), effects.end(), [](const auto& effect) {
            return effect.type == pluginrack::DynamicsEffectType::Gate;
        });
    };

    juce::Component::SafePointer<RackView> safe(this);
    if (auto* ch = currentChannel()) {
        auto it = findEffect(ch->effects);
        if (it == ch->effects.end()) return;
        auto gateIt = findGate(ch->effects);
        auto* window = new DynamicsWindow(
            effectName() + " - " + ch->name, *it,
            [safe](const pluginrack::DynamicsEffect& effect, bool bypassChanged) {
                if (safe == nullptr) return;
                auto* channel = safe->currentChannel();
                if (channel == nullptr) return;
                auto effects = channel->effects;
                effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setChannelEffects(channel->id, effects);
                safe->refreshDynamicsButtons();
            },
            gateIt != ch->effects.end() ? &*gateIt : nullptr);
        // The dot and GR gauge model the dynamics' own input, so the window
        // pulls the pre ring; `post` is forwarded for any caller that wants
        // the compressor/gate output.
        window->pullAnalyzerTap = [safe](bool post, float* left, float* right, int frames) {
            if (safe == nullptr) return;
            if (auto* channel = safe->currentChannel()) {
                channel->dynamicsTap.setMode(AudioEngine::AnalyzerTap::kPre);
                channel->dynamicsTap.snapshot(post, left, right, frames);
            }
        };
        ch->dynamicsTap.setMode(AudioEngine::AnalyzerTap::kPre);
        dynamicsWindow = window;
    } else if (auto* out = currentOutput()) {
        auto it = findEffect(out->effects);
        if (it == out->effects.end()) return;
        auto gateIt = findGate(out->effects);
        auto* window = new DynamicsWindow(
            effectName() + " - " + out->name, *it,
            [safe](const pluginrack::DynamicsEffect& effect, bool bypassChanged) {
                if (safe == nullptr) return;
                auto* output = safe->currentOutput();
                if (output == nullptr) return;
                auto effects = output->effects;
                effectedit::applyEdit(effects, effect, bypassChanged);
                safe->audioEngine.setOutputEffects(output->id, effects);
                safe->refreshDynamicsButtons();
            },
            gateIt != out->effects.end() ? &*gateIt : nullptr);
        window->pullAnalyzerTap = [safe](bool post, float* left, float* right, int frames) {
            if (safe == nullptr) return;
            if (auto* output = safe->currentOutput()) {
                output->dynamicsTap.setMode(AudioEngine::AnalyzerTap::kPre);
                output->dynamicsTap.snapshot(post, left, right, frames);
            }
        };
        out->dynamicsTap.setMode(AudioEngine::AnalyzerTap::kPre);
        dynamicsWindow = window;
    } else {
        return;
    }

    dynamicsFocused = true;
    closeEqWindow();
    hideDockedEditor();
    editorHolder.addAndMakeVisible(dynamicsWindow);
    refreshDynamicsButtons();
    resized();
}

void RackView::closeDynamicsWindow() {
    if (dynamicsWindow == nullptr) return;
    auto* doomed = dynamicsWindow;
    dynamicsWindow = nullptr;
    dynamicsFocused = false;
    if (auto* ch = currentChannel()) {
        ch->dynamicsTap.setMode(AudioEngine::AnalyzerTap::kOff);
    } else if (auto* out = currentOutput()) {
        out->dynamicsTap.setMode(AudioEngine::AnalyzerTap::kOff);
    }
    editorHolder.removeChildComponent(doomed);
    delete doomed;
    refreshDynamicsButtons();
    showDockedEditor();
}


void RackView::refreshDynamicsButtons() {
    // No standalone buttons left: the Dynamics card carries the bypass
    // switches. Still syncs an open Dynamics window with the chain state.
    const std::vector<pluginrack::DynamicsEffect>* effects = nullptr;
    if (auto* ch = currentChannel()) effects = &ch->effects;
    else if (auto* out = currentOutput()) effects = &out->effects;
    if (effects == nullptr || dynamicsWindow == nullptr) return;
    const auto type = dynamicsWindow->getType();
    const auto found = std::find_if(effects->begin(), effects->end(),
                                    [type](const auto& effect) { return effect.type == type; });
    if (found == effects->end()) return;
    dynamicsWindow->setBypassed(found->bypassed);
    if (type == pluginrack::DynamicsEffectType::Compressor) {
        const auto gateIt = std::find_if(
            effects->begin(), effects->end(), [](const auto& effect) {
                return effect.type == pluginrack::DynamicsEffectType::Gate;
            });
        if (gateIt != effects->end()) dynamicsWindow->setGate(*gateIt);
    }
}

void RackView::SourceRowList::setRows(juce::StringArray channelNames,
                                      juce::StringArray deviceNames,
                                      const std::vector<float>& channelHues,
                                      juce::StringArray sectionHeaders) {
    if (names == channelNames && devices == deviceNames && hues == channelHues
        && headers == sectionHeaders)
        return;
    names = std::move(channelNames);
    devices = std::move(deviceNames);
    hues = channelHues;
    headers = std::move(sectionHeaders);
    repaint();
}

void RackView::SourceRowList::paint(juce::Graphics& g) {
    if (names.isEmpty()) {
        g.setColour(theme::dim());
        g.setFont(theme::ui::captionFont());
        g.drawFittedText("Nothing is routed to this output yet.",
                         getLocalBounds().removeFromTop(60), juce::Justification::centredTop, 3);
        return;
    }

    auto area = getLocalBounds();
    for (int i = 0; i < names.size() && area.getHeight() > 0; ++i) {
        if (i < headers.size() && headers[i].isNotEmpty()) {
            auto headerRow = area.removeFromTop(kHeaderH);
            if (i > 0) {
                g.setColour(theme::border());
                g.fillRect(headerRow.removeFromTop(1));
                headerRow.removeFromTop(3);
            }
            g.setColour(theme::dim());
            g.setFont(theme::ui::captionFont());
            g.drawFittedText(headers[i], headerRow, juce::Justification::centredLeft, 1);
            continue;
        }
        auto row = area.removeFromTop(kRowH);
        const float hue = (i < (int)hues.size()) ? hues[static_cast<std::size_t>(i)] : 0.0f;
        const auto accent = theme::stripColour(hue);
        g.setColour(accent);
        g.fillRoundedRectangle(row.toFloat().reduced(0.0f, 1.0f), 3.0f);

        auto text = row.reduced(6, 3);
        const auto onAccent = theme::onAccent(accent);
        g.setColour(onAccent);
        g.setFont(theme::ui::bodyBoldFont());
        g.drawFittedText(names[i], text.removeFromTop(15), juce::Justification::centredLeft, 1);
        g.setColour(onAccent.withAlpha(0.75f));
        g.setFont(theme::ui::captionFont());
        g.drawFittedText(devices[i], text, juce::Justification::centredLeft, 1);
        area.removeFromTop(theme::ui::kTightGap);
    }
}

void RackView::refreshSourceList() {
    juce::StringArray sourceNames;
    juce::StringArray sourceDevices;
    juce::StringArray sourceHeaders;
    std::vector<float> sourceHues;
    const auto addHeader = [&](const juce::String& text) {
        sourceNames.add(juce::String{});
        sourceDevices.add(juce::String{});
        sourceHues.push_back(0.0f);
        sourceHeaders.add(text);
    };
    const auto addRow = [&](const juce::String& name, float hue, const juce::String& device) {
        sourceNames.add(name);
        sourceHues.push_back(hue);
        sourceDevices.add(device);
        sourceHeaders.add({});
    };
    if (const auto* out = currentOutput()) {
        if (isSelectedBus()) {
            // A bus is fed by bus sends, not channel->output routes, so list
            // the channels whose send into this bus is above the floor.
            addHeader("Inputs");
            for (const auto& send : audioEngine.getBusSends()) {
                if (send->busId != out->id) continue;
                if (send->sendGainDbL.get() <= AudioEngine::kSendOffDb
                    && send->sendGainDbR.get() <= AudioEngine::kSendOffDb)
                    continue;
                for (const auto& channel : audioEngine.getChannels()) {
                    if (channel->id != send->channelId) continue;
                    const auto device = audioEngine.getChannelDeviceState(channel->id).deviceName;
                    addRow(channel->name, channel->colourHue,
                           device.isNotEmpty() ? device : juce::String("No input device"));
                }
            }
            // The bus's own destinations: outputs it is routed to.
            addHeader("Outputs");
            for (const auto& route : audioEngine.getBusRoutes()) {
                if (route->busId != out->id) continue;
                if (route->sendGainDbL.get() <= AudioEngine::kSendOffDb
                    && route->sendGainDbR.get() <= AudioEngine::kSendOffDb)
                    continue;
                for (const auto& target : audioEngine.getOutputs()) {
                    if (target->id != route->outputId) continue;
                    const auto device = audioEngine.getOutputDeviceState(target->id).deviceName;
                    addRow(target->name, target->colourHue,
                           device.isNotEmpty() ? device : juce::String("No output device"));
                }
            }
        } else {
            for (const auto& channel : audioEngine.getChannels()) {
                if (audioEngine.getSendGain(channel->id, out->id) <= -30.0f) continue;
                const auto device = audioEngine.getChannelDeviceState(channel->id).deviceName;
                addRow(channel->name, channel->colourHue,
                       device.isNotEmpty() ? device : juce::String("No input device"));
            }
        }
    }
    sourceList.setRows(std::move(sourceNames), std::move(sourceDevices),
                       std::move(sourceHues), std::move(sourceHeaders));
}

void RackView::refreshOutputButtons() {
    outputButtons.clear();
    const auto* ch = currentChannel();
    const auto* out = currentOutput();
    const auto& outputs = audioEngine.getOutputs();
    const auto& buses = audioEngine.getBuses();

    // With an output selected the column shows its inputs instead of the sends
    // (an output has no sends of its own): which channels feed it, and the
    // device each of those channels is receiving from.
    refreshSourceList();
    outputHeader.setText(isSelectedBus() ? "Inputs / Outputs"
                                         : (out != nullptr ? "Inputs" : "Output / Bus"),
                         juce::dontSendNotification);

    const auto styleChip = [](juce::TextButton& btn, float hue) {
        btn.setClickingTogglesState(true);
        btn.setColour(juce::TextButton::buttonColourId, theme::control());
        // Active send lights in the destination's own identity colour.
        const auto chipOn = theme::stripColour(hue);
        btn.setColour(juce::TextButton::buttonOnColourId, chipOn);
        btn.setColour(juce::TextButton::textColourOffId, theme::text());
        btn.setColour(juce::TextButton::textColourOnId, theme::onAccent(chipOn));
    };

    for (const auto& output : outputs) {
        auto* btn = outputButtons.add(new juce::TextButton(output->name));
        styleChip(*btn, output->colourHue);
        btn->setTooltip(output->name);
        const std::uint32_t outId = output->id;
        // initial state
        bool on = false;
        if (ch != nullptr) {
            const float g = audioEngine.getSendGain((std::uint32_t)selectedId, outId);
            on = g > -30.0f;
        }
        btn->setToggleState(on, juce::dontSendNotification);
        btn->onClick = [this, btn, outId] {
            if (currentChannel() == nullptr) return;
            const bool on = btn->getToggleState();
            audioEngine.setSendGain((std::uint32_t)selectedId, outId, on ? 0.0f : -60.0f);
            // The chip shows its own toggle; the rack rows everywhere else
            // (and the peer window) follow through the send notification,
            // which skips the mixer dirty-marking inserts need.
            notifySendsChanged();
        };
        outputHolder.addAndMakeVisible(*btn);
    }

    // Buses are Output objects with their own ids, so they route like an
    // output here: a chip sends the selected channel into the bus.
    for (const auto& bus : buses) {
        const std::uint32_t busId = bus->id;
        auto* btn = outputButtons.add(new juce::TextButton(bus->name + " (bus)"));
        styleChip(*btn, bus->colourHue);
        btn->setTooltip(bus->name);
        bool on = false;
        if (ch != nullptr) {
            for (const auto& send : audioEngine.getBusSends()) {
                if (send != nullptr && send->channelId == ch->id && send->busId == busId
                    && (send->sendGainDbL.get() > AudioEngine::kSendAudibleDb
                        || send->sendGainDbR.get() > AudioEngine::kSendAudibleDb)) {
                    on = true;
                    break;
                }
            }
        }
        btn->setToggleState(on, juce::dontSendNotification);
        btn->onClick = [this, btn, busId] {
            if (currentChannel() == nullptr) return;
            const float gain = btn->getToggleState() ? 0.0f : AudioEngine::kSendOffDb;
            audioEngine.setBusSend((std::uint32_t)selectedId, busId, gain, gain);
            // Same cross-window follow as the output send chips above.
            notifySendsChanged();
        };
        outputHolder.addAndMakeVisible(*btn);
    }
    // disable when output selected
    const bool isChannel = (currentChannel() != nullptr);
    for (auto* b : outputButtons) b->setEnabled(isChannel);
    for (auto* b : outputButtons) b->setVisible(isChannel);
    outputViewport.setVisible(isChannel);
    sourceList.setVisible(!isChannel && selectedId >= 0);
    repaint();
}

void RackView::rebuild() {
    rebuildDeferred_ = false;
    ensureSelection();
    const bool hasChain = selectedId >= 0;
    emptyLabel.setVisible(!hasChain);
    touchBar.setVisible(hasChain);

    nameLabel.setVisible(hasChain);
    subLabel.setVisible(hasChain);
    gainCaption.setVisible(hasChain);
    gainSlider.setVisible(hasChain);
    inputChip.setVisible(hasChain && currentChannel() != nullptr);
    modeCombo.setVisible(false);
    inputComboA.setVisible(false);
    inputComboB.setVisible(false);
    muteButton.setVisible(hasChain);
    soloButton.setVisible(hasChain && currentChannel() != nullptr);
    // Racks-only controller: the Mixer jump would leave Racks while the
    // main tab stays locked out, so the button hides for the mode.
    mixerButton.setVisible(second_window::mixerJumpVisible(hasChain, racksOnlyMode_));
    channelCombo.setVisible(true);
    insertsHeader.setVisible(hasChain);
    slotViewport.setVisible(hasChain);
    editorViewport.setVisible(hasChain);
    outputHeader.setVisible(hasChain);
    outputViewport.setVisible(hasChain);
    for (auto* b : outputButtons) b->setVisible(hasChain);
    sourceList.setVisible(false);

    if (!hasChain) {
        closeEqWindow();
        closeDynamicsWindow();
        closeDockedEditor();
        slots.clear();
        outputButtons.clear();
        resized();
        return;
    }

    rebuildChannelCombo();
    refreshHeader();
    refreshSlots();
    refreshEditor();
    refreshOutputButtons();
    refreshDynamicsButtons();
    resized();
}

void RackView::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kRowGap);
    if (emptyLabel.isVisible()) {
        emptyLabel.setBounds(area);
        return;
    }

    const int leftW = 160;
    const int pluginW = 220;
    const int rightW = 110;
    const int touchW = 64;
    const int gap = theme::ui::kRowGap;

    auto leftArea = area.removeFromLeft(leftW);
    area.removeFromLeft(gap);
    auto rightArea = area.removeFromRight(rightW);
    area.removeFromRight(gap);
    auto touchArea = area.removeFromRight(touchW);
    area.removeFromRight(gap);
    auto pluginArea = area.removeFromLeft(pluginW);
    area.removeFromLeft(gap);
    auto centerArea = area;

    touchBar.setBounds(touchArea);

    // left column — one shared scale for the gutters between groups
    auto la = leftArea.reduced(theme::ui::kSpace1);
    la.removeFromTop(theme::ui::kSpace3);
    auto selectorRow = la.removeFromTop(32);
    channelCombo.setBounds(selectorRow);
    la.removeFromTop(theme::ui::kRowGap);
    nameLabel.setBounds(la.removeFromTop(20));
    subLabel.setBounds(la.removeFromTop(16));
    la.removeFromTop(theme::ui::kSpace2);

    if (currentChannel() != nullptr) {
        auto inputRow = la.removeFromTop(theme::metrics::kFieldH);
        if (inputEditing) {
            modeCombo.setBounds(inputRow.removeFromLeft(44));
            inputRow.removeFromLeft(theme::ui::kTightGap);
            inputComboA.setBounds(inputRow.removeFromLeft(36));
            inputRow.removeFromLeft(theme::ui::kTightGap);
            if (inputComboB.isVisible()) {
                inputComboB.setBounds(inputRow.removeFromLeft(36));
                inputRow.removeFromLeft(theme::ui::kTightGap);
            }
            inputChip.setBounds(inputRow);
        } else {
            inputChip.setBounds(inputRow);
        }
        la.removeFromTop(theme::ui::kTightGap);
    }

    // Trim and Pan share one row, matching the Mixer channel strip.
    if (currentChannel() != nullptr) {
        auto controlsRow = la.removeFromTop(74);
        const int knobCellW = (controlsRow.getWidth() - theme::ui::kSpace1) / 2;
        auto trimCell = controlsRow.removeFromLeft(knobCellW);
        controlsRow.removeFromLeft(theme::ui::kSpace1);
        auto panCell = controlsRow.removeFromLeft(knobCellW);
        auto trimCaptionRow = trimCell.removeFromTop(14);
        learnTrimButton->setBounds(trimCaptionRow.removeFromRight(46));
        trimCaption.setBounds(trimCaptionRow);
        trimKnob.setBounds(trimCell.reduced(theme::ui::kTightGap));
        panCaption.setBounds(panCell.removeFromTop(14));
        panSlider.setBounds(panCell.reduced(theme::ui::kTightGap));
        la.removeFromTop(theme::ui::kSpace1);
    }

    la.removeFromBottom(theme::ui::kRowGap); // breathing room above the panel edge
    auto btnRow = la.removeFromBottom(24);
    la.removeFromBottom(theme::ui::kSpace3);

    auto faderRow = la;
    auto meterColumn = faderRow.removeFromRight(LevelMeter::kPreferredWidth);
    faderRow.removeFromRight(theme::ui::kSpace1);
    gainCaption.setBounds(faderRow.removeFromTop(14));
    gainSlider.setBounds(faderRow.reduced(0, theme::ui::kSpace1));
    // The meter lines its bars up with the fader's travel itself, and takes
    // the strip above that travel for the Peak/RMS readouts.
    if (meter != nullptr) meter->setBounds(meterColumn);

    if (!mixerButton.isVisible()) {
        // Racks-only controller: the Mixer jump is gone, so mute (and solo)
        // share the row it leaves behind instead of leaving a gap.
        const int n = soloButton.isVisible() ? 2 : 1;
        const int w = (btnRow.getWidth() - (n - 1) * theme::ui::kSpace1) / n;
        muteButton.setBounds(btnRow.removeFromLeft(w));
        if (soloButton.isVisible()) {
            btnRow.removeFromLeft(theme::ui::kSpace1);
            soloButton.setBounds(btnRow);
        }
    } else if (soloButton.isVisible()) {
        const int third = btnRow.getWidth() / 3 - theme::ui::kSpace1;
        muteButton.setBounds(btnRow.removeFromLeft(third));
        btnRow.removeFromLeft(theme::ui::kSpace1);
        soloButton.setBounds(btnRow.removeFromLeft(third));
        btnRow.removeFromLeft(theme::ui::kSpace1);
        mixerButton.setBounds(btnRow);
    } else {
        const int half = btnRow.getWidth() / 2 - theme::ui::kTightGap;
        muteButton.setBounds(btnRow.removeFromLeft(half));
        btnRow.removeFromLeft(theme::ui::kSpace1);
        mixerButton.setBounds(btnRow);
    }

    // plugin column
    auto pa = pluginArea.reduced(theme::ui::kSpace1);
    // Built-in effects and VST inserts share one ordered list in the rack.
    pa.removeFromTop(theme::ui::kSpace3);
    insertsHeader.setBounds(pa.removeFromTop(16));
    pa.removeFromTop(theme::ui::kSpace1);
    slotViewport.setBounds(pa);
    layoutSlots();

    // Keep embedded editors inside the framed center bay. The viewport and
    // its child editors paint opaque surfaces, so using the panel bounds
    // directly would cover the panel outline. A focused VST insert also gets
    // the side-chain strip pinned above its editor.
    layoutEditorBay(centerArea.reduced(theme::ui::kTightGap));
    if (eqFocused && eqWindow != nullptr) {
        eqWindow->setBounds(editorHolder.getLocalBounds());
        noEditorLabel.setVisible(false);
        noEditorBypass.setVisible(false);
    }
    if (dynamicsFocused && dynamicsWindow != nullptr) {
        dynamicsWindow->setBounds(editorHolder.getLocalBounds());
        noEditorLabel.setVisible(false);
        noEditorBypass.setVisible(false);
    }
    if (focusedEffectWindow != nullptr) {
        // Same bay fill for the Multiband/De-esser/Limiter/Feedback/Denoiser
        // panels: their graphs and knob rows stretch to the whole bay instead
        // of a fixed 860px holder with dead space on the right.
        focusedEffectWindow->setBounds(editorHolder.getLocalBounds());
        noEditorLabel.setVisible(false);
        noEditorBypass.setVisible(false);
    }
    if (dockedHost != nullptr && dockedEditor == nullptr && !panelOwnsBay()) {
        // An isolated editor: placed by syncRemoteEditor() below.
        noEditorLabel.setBounds(editorHolder.getLocalBounds());
    } else if (dockedEditor != nullptr && focusedEffectWindow == nullptr) {
        // The bay is the allocation: keep the holder at the visible size; the
        // layout scales the plugin to fit that whole area.
        layoutDockedEditor();
        noEditorLabel.setBounds(editorHolder.getLocalBounds());
    } else if (focusedEffectWindow == nullptr) {
        auto noArea = editorHolder.getLocalBounds();
        if (noEditorBypass.isVisible()) {
            noEditorBypass.setBounds(noArea.removeFromTop(24).removeFromRight(100));
            noArea.removeFromTop(theme::ui::kSpace1);
        }
        noEditorLabel.setBounds(noArea);
    }

    // right column
    auto ra = rightArea.reduced(theme::ui::kSpace1);
    ra.removeFromTop(theme::ui::kSpace3);
    outputHeader.setBounds(ra.removeFromTop(20));
    ra.removeFromTop(theme::ui::kSpace1);
    sourceList.setBounds(ra);
    outputViewport.setBounds(ra);
    int y = 0;
    const int btnH = 26;
    const int btnGap = theme::ui::kSpace1;
    const int outW = ra.getWidth();
    for (auto* b : outputButtons) {
        b->setBounds(0, y, outW, btnH);
        y += btnH + btnGap;
    }
    outputHolder.setSize(outW, outputButtons.isEmpty() ? 0 : y - btnGap);

    // Last, with the bay where it belongs: places the isolated editor in it.
    syncRemoteEditor();
}

void RackView::paintOverChildren(juce::Graphics& g) {
    if (!frozenBayActive || frozenBayImage.isNull()) return;
    // The frozen frame is painted last: both native editors are hidden while a
    // swap is in flight, so this is what the bay shows instead of going black.
    const auto target = editorHolder.getBounds();
    g.drawImage(frozenBayImage, target.toFloat(),
                juce::RectanglePlacement::stretchToFit, false);
}

void RackView::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    if (emptyLabel.isVisible()) return;

    auto area = getLocalBounds().reduced(theme::ui::kRowGap);
    const int leftW = 160;
    const int pluginW = 220;
    const int rightW = 110;
    const int touchW = 64;
    const int gap = theme::ui::kRowGap;
    auto leftArea = area.removeFromLeft(leftW);
    area.removeFromLeft(gap);
    auto rightArea = area.removeFromRight(rightW);
    area.removeFromRight(gap);
    auto touchArea = area.removeFromRight(touchW);
    area.removeFromRight(gap);
    auto pluginArea = area.removeFromLeft(pluginW);
    area.removeFromLeft(gap);
    const auto centerArea = area;

    const auto drawPanel = [&g](juce::Rectangle<int> bounds, juce::Colour fill,
                                juce::Colour outline) {
        theme::ui::drawPanel(g, bounds, fill, outline);
    };

    drawPanel(leftArea, theme::recessed(theme::panel(), 0.08f), theme::border());
    drawPanel(pluginArea, theme::panel(), theme::border());
    drawPanel(centerArea, theme::recessed(theme::bg(), 0.16f), theme::line().withAlpha(0.8f));
    drawPanel(rightArea, theme::recessed(theme::panel(), 0.08f), theme::border());

    // Channel identity colour: the left strip panel carries the selected
    // channel/output's accent along its bottom edge, like the mixer strips.
    // Bounds (not raw width/height) so the bar lands on the panel's own
    // edge instead of the view's — the old version drew from x=0 and
    // overlapped the button row.
    if (const auto* ch = currentChannel())
        theme::drawStripAccent(g, leftArea, ch->colourHue);
    else if (const auto* out = currentOutput())
        theme::drawStripAccent(g, leftArea, out->colourHue);
    // The touch strip paints its own panel; this keeps the column framed if it
    // is ever hidden (no chain selected).
    drawPanel(touchArea, theme::recessed(theme::panel(), 0.08f), theme::border());

    theme::ui::drawSectionCaption(g, { leftArea.getX() + 8, leftArea.getY() + 4, 70, 12 }, "INPUT");
    theme::ui::drawSectionCaption(g, { pluginArea.getX() + 8, pluginArea.getY() + 4, 80, 12 }, "INSERTS");
    theme::ui::drawSectionCaption(g, { centerArea.getX() + 10, centerArea.getY() + 6, 110, 12 },
                                  "PLUGIN EDITOR");
    theme::ui::drawSectionCaption(g, { rightArea.getX() + 8, rightArea.getY() + 4, 70, 12 },
                                  selectedIsOutput ? "Inputs" : "Output");
}

void RackView::jumpToMixer() {
    if (onJumpToMixer) onJumpToMixer();
}

void RackView::mouseDown(const juce::MouseEvent& e) {
    if (e.mods.isRightButtonDown() && e.originalComponent == &nameLabel && selectedId >= 0) {
        // Controller: the label hosts both gestures, so offer pin and rename
        // together. Main keeps its direct rename.
        if (pin_.enabled) {
            juce::PopupMenu menu;
            menu.addItem(1, pin_.pinned ? "Unpin rack" : "Pin rack to this channel");
            menu.addItem(2, "Rename...");
            juce::Component::SafePointer<RackView> safe(this);
            menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(&nameLabel),
                               [safe](int result) {
                                   if (safe == nullptr) return;
                                   if (result == 1) safe->toggleSelectionPin();
                                   else if (result == 2) safe->renameSelectedChain();
                               });
            return;
        }
        renameSelectedChain();
        return;
    }
    // Controller pin: a right-click on the rack locks it to the current
    // channel, so the main window's mixer/IO picks stop retargeting it. A
    // second right-click releases it. Main window racks ignore this (rename
    // above is their only right-click).
    if (e.mods.isRightButtonDown() && pin_.enabled && selectedId >= 0) {
        toggleSelectionPin();
        return;
    }
    juce::Component::mouseDown(e);
}

void RackView::toggleSelectionPin() {
    if (pin_.toggle(selectedId >= 0)) refreshHeader();
}

void RackView::refreshControlValues() {
    // Same convergence contract as the mixer strips: the 4 Hz timer re-reads
    // both windows' rack headers from the engine, so a gain drag on one
    // window's rack page shows on the other's. A control being held or typed
    // into is left alone.
    auto* ch = currentChannel();
    auto* out = currentOutput();
    if (ch == nullptr && out == nullptr) return;
    const auto held = [](juce::Slider& s) {
        bool typing = false;
        const auto* focused = juce::Component::getCurrentlyFocusedComponent();
        if (dynamic_cast<const juce::TextEditor*>(focused) != nullptr)
            for (const auto* c = focused; c != nullptr; c = c->getParentComponent())
                if (c == &s) { typing = true; break; }
        return !second_window::shouldFollowEngineValue(s.isMouseButtonDown(), typing);
    };
    const auto follow = [&held](juce::Slider& s, double engineValue) {
        if (!held(s)) s.setValue(engineValue, juce::dontSendNotification);
    };
    if (ch != nullptr) {
        follow(gainSlider, ch->gainDb.get());
        follow(trimKnob, ch->trimDb.get());
        follow(panSlider, ch->pan.get());
        muteButton.setToggleState(ch->muted.get(), juce::dontSendNotification);
        soloButton.setToggleState(ch->soloed.get(), juce::dontSendNotification);
    } else {
        follow(gainSlider, out->gainDb.get());
        muteButton.setToggleState(out->muted.get(), juce::dontSendNotification);
    }
    const auto followPanels = [this](const auto& strip) {
        effectedit::followStrip(strip, eqWindow, dynamicsWindow, multibandWindow, deEsserWindow, limiterWindow,
                                feedbackSuppressorWindow, spectralDenoiserWindow, generatorWindow,
                                saturationWindow, reverbWindow, delayWindow);
    };
    if (ch != nullptr) followPanels(*ch);
    else followPanels(*out);
}

void RackView::setRacksOnlyMode(bool racksOnly) {
    if (racksOnlyMode_ == racksOnly) return;
    racksOnlyMode_ = racksOnly;
    rebuild();
}

void RackView::renameSelectedChain() {
    juce::String currentName;
    float currentHue = 0.0f;
    const int selected = selectedId;
    const bool isOut = selectedIsOutput;
    if (auto* ch = currentChannel()) {
        currentName = ch->name;
        currentHue = ch->colourHue;
    } else if (auto* out = currentOutput()) {
        currentName = out->name;
        currentHue = out->colourHue;
    }

    juce::Component::SafePointer<RackView> safe(this);
    StripDialog::show("Rename", currentName, currentHue,
                      [safe, selected, isOut](const juce::String& newName, float newHue) -> juce::String {
        if (safe == nullptr) return {};
        const auto id = static_cast<std::uint32_t>(selected);
        const auto error = isOut ? safe->audioEngine.renameOutput(id, newName)
                                 : safe->audioEngine.renameChannel(id, newName);
        if (error.isNotEmpty()) return error;
        if (!isOut) {
            safe->audioEngine.setChannelColourHue(id, newHue);
        } else {
            safe->audioEngine.setOutputColourHue(id, newHue);
        }
        safe->rebuild();
        // The rename can change the identity colour too, which the mixer
        // strips derive from the engine; tell the mirrored views.
        safe->notifyInsertsChanged();
        return {};
    });
}

juce::String RackView::insertPlugin(const juce::File& file, int pluginUniqueId) {
    // The load runs on the message thread because that is the only thread these
    // plugins tolerate, and some of them spend seconds initialising (Native
    // Instruments' Raum needs ~3.5 s). Show a wait cursor now so the window
    // explains the stall instead of just freezing. JUCE posts creation back to
    // the message thread even when the call starts on a worker, so a worker
    // cannot keep the UI responsive.
    juce::Component::SafePointer<RackView> safe(this);
    juce::MouseCursor::showWaitCursor();
    auto finish = [safe](juce::String error) {
        if (safe != nullptr) {
            safe->refreshAfterInsertChange();
            if (error.isNotEmpty()) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
            }
        }
        juce::MouseCursor::hideWaitCursor();
    };
    if (auto* ch = currentChannel()) {
        const auto channelId = ch->id;
        audioEngine.addPluginAsync(channelId, file, pluginUniqueId, finish);
        return {};
    }
    if (auto* out = currentOutput()) {
        const auto outputId = out->id;
        audioEngine.addOutputPluginAsync(outputId, file, pluginUniqueId, finish);
        return {};
    }
    juce::MouseCursor::hideWaitCursor();
    return "No chain is selected.";
}

void RackView::erasePlugin(std::uint32_t insertId) {
    // Release the docked editor while its processor is still alive: erasing
    // first would delete an in-process editor whose processor is already gone.
    // An isolated editor of another insert is not touched by this, so it stays.
    const auto* doomed = findInsert(insertId);
    if (!remoteDocked() || (doomed != nullptr && dockedHost == &doomed->pluginHost))
        undockEditor(false);
    if (auto* ch = currentChannel()) audioEngine.removePlugin(ch->id, insertId);
    else if (auto* out = currentOutput()) audioEngine.removeOutputPlugin(out->id, insertId);
}

void RackView::setPluginBypass(std::uint32_t insertId, bool bypassed) {
    if (auto* ch = currentChannel()) audioEngine.setPluginBypassed(ch->id, insertId, bypassed);
    else if (auto* out = currentOutput()) audioEngine.setOutputPluginBypassed(out->id, insertId, bypassed);
}

void RackView::reloadPlugin(std::uint32_t insertId) {
    if (auto* ch = currentChannel()) audioEngine.reloadInsert(ch->id, insertId);
    else if (auto* out = currentOutput()) audioEngine.reloadInsert(out->id, insertId);
    // The reload stopped its editor and is a fresh start for it.
    prewarmFailed_.erase(insertId);
    if (const auto* insert = findInsert(insertId);
        insert != nullptr && dockedHost == &insert->pluginHost && dockedEditor == nullptr)
        resetRemoteDock();
    refreshSlots();
    syncRemoteEditorSoon();
}

int RackView::chainBoundaryY(int targetIndex) const {
    if (chainRowCount <= 0) return 2;
    const int target = juce::jlimit(0, chainRowCount, targetIndex);
    if (target < chainRowCount) return juce::jmax(0, slots[target]->getY() - 3);
    return slots[chainRowCount - 1]->getBottom() + 1;
}

int RackView::chainDropIndexAt(juce::Point<int> parentPoint) {
    int index = 0;
    for (int i = 0; i < chainRowCount; ++i)
        if (parentPoint.y > slots[i]->getBounds().getCentreY()) index = i + 1;
    return index;
}

void RackView::previewChainItem(int targetIndex) {
    chainDropTarget = juce::jlimit(0, chainRowCount, targetIndex);
    chainMarker.setBounds(4, chainBoundaryY(chainDropTarget),
                          juce::jmax(0, slotViewport.getWidth() - 8), 2);
    chainMarker.setVisible(true);
    chainMarker.toFront(false);
}

void RackView::clearChainPreview() {
    chainDropTarget = -1;
    chainMarker.setVisible(false);
}

void RackView::moveChainItemRaw(pluginrack::ChainItem item, int chainIndex) {
    if (selectedIsOutput)
        audioEngine.moveOutputChainItem(selectedId, item, chainIndex);
    else
        audioEngine.moveChannelChainItem(selectedId, item, chainIndex);
}

void RackView::moveChainCard(const std::vector<pluginrack::ChainItem>& items, int targetRowIndex) {
    if (items.empty()) return;
    const auto* chain = currentChain();
    if (chain == nullptr) return;
    const auto* effects = currentEffects();
    static const std::vector<pluginrack::DynamicsEffect> fallbackEffects =
        pluginrack::defaultDynamicsEffects();
    const auto rows =
        pluginrack::buildChainRows(*chain, effects != nullptr ? *effects : fallbackEffects);

    // Plan the whole card against a simulated chain: the engine erases each
    // item before inserting it, so the followers must not be shifted by one
    // when the card drops below its own rows.
    const auto moves = pluginrack::planChainCardMoves(*chain, rows, targetRowIndex, items);
    for (const auto& move : moves) moveChainItemRaw(move.item, move.targetIndex);
}

void RackView::reorderChainItem(pluginrack::ChainItem item, int targetIndex) {
    // A card moves as one, so collect every chain entry it covers.
    std::vector<pluginrack::ChainItem> cardItems{ item };
    if (const auto* chain = currentChain()) {
        if (const auto* effects = currentEffects()) {
            for (const auto& row : pluginrack::buildChainRows(*chain, *effects)) {
                const bool holdsItem =
                    std::any_of(row.begin(), row.end(), [&](int index) {
                        return (*chain)[static_cast<std::size_t>(index)] == item;
                    });
                if (!holdsItem) continue;
                if (row.size() > 1) {
                    cardItems.clear();
                    for (const int index : row)
                        cardItems.push_back((*chain)[static_cast<std::size_t>(index)]);
                }
                break;
            }
        }
    }
    moveChainCard(cardItems, targetIndex);
    // The slot that reported this is still inside its own mouseUp() call, so
    // rebuilding the rows now would delete the component mid-event.
    juce::Component::SafePointer<RackView> safe(this);
    juce::MessageManager::callAsync([safe] {
        if (safe == nullptr) return;
        safe->chainDropTarget = -1;
        safe->chainMarker.setVisible(false);
        safe->refreshSlots();
        safe->notifyInsertsChanged();
    });
}

void RackView::setBuiltInBypass(pluginrack::ChainItem item, bool bypassed) {
    if (item.type == pluginrack::ChainItemType::Eq) {
        if (selectedIsOutput) {
            audioEngine.setOutputEqBypassed(static_cast<std::uint32_t>(selectedId), bypassed);
        } else {
            audioEngine.setChannelEqBypassed(static_cast<std::uint32_t>(selectedId), bypassed);
        }
        // The card is the panel's other bypass switch, so the panel follows it.
        if (eqWindow != nullptr) eqWindow->setEqEnabled(!bypassed);
    } else if (item.type == pluginrack::ChainItemType::Multiband) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->multibandEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputMultiband(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->multibandEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelMultiband(channel->id, effects);
        }
        if (multibandWindow != nullptr) multibandWindow->setBypassed(bypassed);
    } else if (item.type == pluginrack::ChainItemType::DeEsser) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->deEsserEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputDeEssers(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->deEsserEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelDeEssers(channel->id, effects);
        }
        if (deEsserWindow != nullptr) deEsserWindow->setBypassed(bypassed);
    } else if (item.type == pluginrack::ChainItemType::Limiter) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->limiterEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputLimiters(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->limiterEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelLimiters(channel->id, effects);
        }
        if (limiterWindow != nullptr) limiterWindow->setBypassed(bypassed);
    } else if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->feedbackSuppressorEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputFeedbackSuppressors(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->feedbackSuppressorEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelFeedbackSuppressors(channel->id, effects);
        }
        if (feedbackSuppressorWindow != nullptr) feedbackSuppressorWindow->setBypassed(bypassed);
    } else if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->spectralDenoiserEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputSpectralDenoisers(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->spectralDenoiserEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelSpectralDenoisers(channel->id, effects);
        }
        if (spectralDenoiserWindow != nullptr) spectralDenoiserWindow->setBypassed(bypassed);
    } else if (item.type == pluginrack::ChainItemType::Generator) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->generatorEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputGenerators(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->generatorEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelGenerators(channel->id, effects);
        }
        if (generatorWindow != nullptr) generatorWindow->setBypassed(bypassed);
    } else if (item.type == pluginrack::ChainItemType::Saturation) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->saturationEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputSaturations(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->saturationEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelSaturations(channel->id, effects);
        }
        if (saturationWindow != nullptr) saturationWindow->setBypassed(bypassed);
    } else if (item.type == pluginrack::ChainItemType::Reverb) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->reverbEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputReverbs(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->reverbEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelReverbs(channel->id, effects);
        }
        if (reverbWindow != nullptr) reverbWindow->setBypassed(bypassed);
    } else if (item.type == pluginrack::ChainItemType::Delay) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                auto effects = output->delayEffects;
                effectedit::setBypass(effects, item.id, bypassed);
                audioEngine.setOutputDelays(output->id, effects);
            }
        } else if (auto* channel = currentChannel()) {
            auto effects = channel->delayEffects;
            effectedit::setBypass(effects, item.id, bypassed);
            audioEngine.setChannelDelays(channel->id, effects);
        }
        if (delayWindow != nullptr) delayWindow->setBypassed(bypassed);
    } else {
        // Resolve like the card does: a scene keeps the effect ids it was
        // saved with, which can differ from the chain row's id.
        const auto* resolved = dynamicsEffectFor(item.id);
        const auto targetId = resolved != nullptr ? resolved->id : item.id;
        std::vector<pluginrack::DynamicsEffect> effects;
        std::uint32_t ownerId = 0;
        if (selectedIsOutput) {
            if (auto* output = currentOutput()) {
                effects = output->effects;
                ownerId = output->id;
            }
        } else if (auto* channel = currentChannel()) {
            effects = channel->effects;
            ownerId = channel->id;
        }
        if (ownerId == 0) return;

        effectedit::setBypass(effects, targetId, bypassed);
        if (selectedIsOutput) audioEngine.setOutputEffects(ownerId, effects);
        else audioEngine.setChannelEffects(ownerId, effects);

        // The panel is open on these same effects, so its switches follow the
        // card instead of going stale until it is reopened. Guarded on the
        // page type: a gate page's own effect is the gate, not the compressor.
        if (dynamicsWindow != nullptr) {
            for (const auto& effect : effects) {
                if (effect.type == pluginrack::DynamicsEffectType::Compressor
                    && dynamicsWindow->getType() == pluginrack::DynamicsEffectType::Compressor)
                    dynamicsWindow->setBypassed(effect.bypassed);
                else if (effect.type == pluginrack::DynamicsEffectType::Gate)
                    dynamicsWindow->setGate(effect);
            }
        }
    }
}

void RackView::activateBuiltIn(pluginrack::ChainItem item) {
    if (item.type == pluginrack::ChainItemType::Eq) focusEq();
    else if (item.type == pluginrack::ChainItemType::Dynamics) focusDynamics(pluginrack::DynamicsEffectType::Compressor);
    else if (item.type == pluginrack::ChainItemType::Multiband) focusMultiband();
    else if (item.type == pluginrack::ChainItemType::DeEsser) focusDeEsser();
    else if (item.type == pluginrack::ChainItemType::Limiter) focusLimiter();
    else if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) focusFeedbackSuppressor();
    else if (item.type == pluginrack::ChainItemType::SpectralDenoiser) focusSpectralDenoiser();
    else if (item.type == pluginrack::ChainItemType::Generator) focusGenerator();
    else if (item.type == pluginrack::ChainItemType::Saturation) focusSaturation();
    else if (item.type == pluginrack::ChainItemType::Reverb) focusReverb();
    else if (item.type == pluginrack::ChainItemType::Delay) focusDelay();
}

void RackView::insertBuiltIn(pluginrack::ChainItem item, int chainIndex) {
    if (selectedIsOutput) {
        if (auto* output = currentOutput()) audioEngine.ensureOutputChainItem(output->id, item);
    } else if (auto* channel = currentChannel()) {
        audioEngine.ensureChannelChainItem(channel->id, item);
    }
    if (selectedIsOutput) {
        if (auto* output = currentOutput()) {
            if (item.type == pluginrack::ChainItemType::Multiband && std::none_of(output->multibandEffects.begin(), output->multibandEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->multibandEffects; fx.push_back(pluginrack::makeDefaultMultibandEffect(item.id)); audioEngine.setOutputMultiband(output->id, fx); }
            if (item.type == pluginrack::ChainItemType::DeEsser && std::none_of(output->deEsserEffects.begin(), output->deEsserEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->deEsserEffects; fx.push_back(pluginrack::makeDefaultDeEsserEffect(item.id)); audioEngine.setOutputDeEssers(output->id, fx); }
            if (item.type == pluginrack::ChainItemType::Limiter && std::none_of(output->limiterEffects.begin(), output->limiterEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->limiterEffects; fx.push_back(pluginrack::makeDefaultLimiterEffect(item.id)); audioEngine.setOutputLimiters(output->id, fx); }
            if (item.type == pluginrack::ChainItemType::FeedbackSuppressor && std::none_of(output->feedbackSuppressorEffects.begin(), output->feedbackSuppressorEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->feedbackSuppressorEffects; fx.push_back(pluginrack::makeDefaultFeedbackSuppressorEffect(item.id)); audioEngine.setOutputFeedbackSuppressors(output->id, fx); }
            if (item.type == pluginrack::ChainItemType::SpectralDenoiser && std::none_of(output->spectralDenoiserEffects.begin(), output->spectralDenoiserEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->spectralDenoiserEffects; fx.push_back(pluginrack::makeDefaultSpectralDenoiserEffect(item.id)); audioEngine.setOutputSpectralDenoisers(output->id, fx); }
            if (item.type == pluginrack::ChainItemType::Generator && std::none_of(output->generatorEffects.begin(), output->generatorEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->generatorEffects; fx.push_back(pluginrack::makeDefaultGeneratorEffect(item.id)); audioEngine.setOutputGenerators(output->id, fx); }
            if (item.type == pluginrack::ChainItemType::Saturation && std::none_of(output->saturationEffects.begin(), output->saturationEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->saturationEffects; fx.push_back(pluginrack::makeDefaultSaturationEffect(item.id)); audioEngine.setOutputSaturations(output->id, fx); }
            if (item.type == pluginrack::ChainItemType::Reverb && std::none_of(output->reverbEffects.begin(), output->reverbEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->reverbEffects; fx.push_back(pluginrack::makeDefaultReverbEffect(item.id)); audioEngine.setOutputReverbs(output->id, fx); }
            if (item.type == pluginrack::ChainItemType::Delay && std::none_of(output->delayEffects.begin(), output->delayEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = output->delayEffects; fx.push_back(pluginrack::makeDefaultDelayEffect(item.id)); audioEngine.setOutputDelays(output->id, fx); }
        }
    } else if (auto* channel = currentChannel()) {
        if (item.type == pluginrack::ChainItemType::Multiband && std::none_of(channel->multibandEffects.begin(), channel->multibandEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->multibandEffects; fx.push_back(pluginrack::makeDefaultMultibandEffect(item.id)); audioEngine.setChannelMultiband(channel->id, fx); }
        if (item.type == pluginrack::ChainItemType::DeEsser && std::none_of(channel->deEsserEffects.begin(), channel->deEsserEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->deEsserEffects; fx.push_back(pluginrack::makeDefaultDeEsserEffect(item.id)); audioEngine.setChannelDeEssers(channel->id, fx); }
        if (item.type == pluginrack::ChainItemType::Limiter && std::none_of(channel->limiterEffects.begin(), channel->limiterEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->limiterEffects; fx.push_back(pluginrack::makeDefaultLimiterEffect(item.id)); audioEngine.setChannelLimiters(channel->id, fx); }
        if (item.type == pluginrack::ChainItemType::FeedbackSuppressor && std::none_of(channel->feedbackSuppressorEffects.begin(), channel->feedbackSuppressorEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->feedbackSuppressorEffects; fx.push_back(pluginrack::makeDefaultFeedbackSuppressorEffect(item.id)); audioEngine.setChannelFeedbackSuppressors(channel->id, fx); }
        if (item.type == pluginrack::ChainItemType::SpectralDenoiser && std::none_of(channel->spectralDenoiserEffects.begin(), channel->spectralDenoiserEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->spectralDenoiserEffects; fx.push_back(pluginrack::makeDefaultSpectralDenoiserEffect(item.id)); audioEngine.setChannelSpectralDenoisers(channel->id, fx); }
        if (item.type == pluginrack::ChainItemType::Generator && std::none_of(channel->generatorEffects.begin(), channel->generatorEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->generatorEffects; fx.push_back(pluginrack::makeDefaultGeneratorEffect(item.id)); audioEngine.setChannelGenerators(channel->id, fx); }
        if (item.type == pluginrack::ChainItemType::Saturation && std::none_of(channel->saturationEffects.begin(), channel->saturationEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->saturationEffects; fx.push_back(pluginrack::makeDefaultSaturationEffect(item.id)); audioEngine.setChannelSaturations(channel->id, fx); }
        if (item.type == pluginrack::ChainItemType::Reverb && std::none_of(channel->reverbEffects.begin(), channel->reverbEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->reverbEffects; fx.push_back(pluginrack::makeDefaultReverbEffect(item.id)); audioEngine.setChannelReverbs(channel->id, fx); }
        if (item.type == pluginrack::ChainItemType::Delay && std::none_of(channel->delayEffects.begin(), channel->delayEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto fx = channel->delayEffects; fx.push_back(pluginrack::makeDefaultDelayEffect(item.id)); audioEngine.setChannelDelays(channel->id, fx); }
    }
    if (item.type == pluginrack::ChainItemType::Dynamics) {
        if (const auto* effects = currentEffects()) {
            for (const auto& effect : *effects)
                if (effect.id != item.id) {
                    if (selectedIsOutput) {
                        if (auto* output = currentOutput())
                            audioEngine.ensureOutputChainItem(
                                output->id, {pluginrack::ChainItemType::Dynamics, effect.id});
                    } else if (auto* channel = currentChannel()) {
                        audioEngine.ensureChannelChainItem(
                            channel->id, {pluginrack::ChainItemType::Dynamics, effect.id});
                    }
                }
        }
    }
    std::vector<pluginrack::ChainItem> cardItems{ item };
    if (const auto* chain = currentChain()) {
        if (const auto* effects = currentEffects()) {
            for (const auto& row : pluginrack::buildChainRows(*chain, *effects)) {
                const bool holdsItem =
                    std::any_of(row.begin(), row.end(), [&](int index) {
                        return (*chain)[static_cast<std::size_t>(index)] == item;
                    });
                if (!holdsItem) continue;
                if (row.size() > 1) {
                    cardItems.clear();
                    for (const int index : row)
                        cardItems.push_back((*chain)[static_cast<std::size_t>(index)]);
                }
                break;
            }
        }
    }
    moveChainCard(cardItems, chainIndex);
    setBuiltInBypass(item, false);
    refreshAfterInsertChange();
}

void RackView::eraseBuiltIn(pluginrack::ChainItem item) {
    // The Dynamics card is one node: removing it takes both effects, so
    // expand to the full pair like the move path does.
    std::vector<pluginrack::ChainItem> cardItems{ item };
    if (const auto* chain = currentChain()) {
        if (const auto* effects = currentEffects()) {
            for (const auto& row : pluginrack::buildChainRows(*chain, *effects)) {
                const bool holdsItem =
                    std::any_of(row.begin(), row.end(), [&](int index) {
                        return (*chain)[static_cast<std::size_t>(index)] == item;
                    });
                if (!holdsItem) continue;
                if (row.size() > 1) {
                    cardItems.clear();
                    for (const int index : row)
                        cardItems.push_back((*chain)[static_cast<std::size_t>(index)]);
                }
                break;
            }
        }
    }
    for (const auto& entry : cardItems) {
        if (selectedIsOutput) {
            if (auto* output = currentOutput())
                audioEngine.removeOutputChainItem(output->id, entry);
        } else if (auto* channel = currentChannel()) {
            audioEngine.removeChannelChainItem(channel->id, entry);
        }
    }
    if (item.type == pluginrack::ChainItemType::FeedbackSuppressor
        && feedbackSuppressorWindow != nullptr) {
        if (auto* c = currentChannel()) c->feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
        if (auto* o = currentOutput()) o->feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
        closeEffectWindows();
    }
    if (item.type == pluginrack::ChainItemType::SpectralDenoiser
        && spectralDenoiserWindow != nullptr) {
        closeEffectWindows();
    }
    if (item.type == pluginrack::ChainItemType::Generator
        && generatorWindow != nullptr) {
        closeEffectWindows();
    }
    if (item.type == pluginrack::ChainItemType::Saturation
        && saturationWindow != nullptr) {
        closeEffectWindows();
    }
    if (item.type == pluginrack::ChainItemType::Reverb
        && reverbWindow != nullptr) {
        closeEffectWindows();
    }
    if (item.type == pluginrack::ChainItemType::Delay
        && delayWindow != nullptr) {
        closeEffectWindows();
    }
    refreshAfterInsertChange();
}

void RackView::refreshAfterInsertChange() {
    const auto* inserts = currentInserts();
    bool found = false;
    if (inserts != nullptr) {
        for (const auto& insert : *inserts) {
            if (insert->id == focusedInsertId) {
                found = true;
                break;
            }
        }
    }
    if (!found) {
        focusedInsertId = (inserts != nullptr && !inserts->empty()) ? inserts->back()->id : 0;
    }
    refreshSlots();
    refreshEditor();
    juce::Component::SafePointer<RackView> safe(this);
    juce::MessageManager::callAsync([safe] {
        if (safe == nullptr) return;
        safe->notifyInsertsChanged();
    });
}

bool RackView::insertActivated(AudioEngine::InsertSlot* insert) {
    if (insert == nullptr) return false;
    // Clicking a slot opens that insert in the bay: clear every docked
    // built-in first, or a stuck Multiband/De-esser/Limiter keeps the bay
    // and the VST editor never appears.
    closeEffectWindows();
    closeEqWindow();
    closeDynamicsWindow();
    focusedInsertId = insert->id;
    // The user asked for this one, so an editor that failed before gets
    // another try. Nothing else resets that, or a crashing one would loop.
    prewarmFailed_.erase(insert->id);
    if (dockedHost == &insert->pluginHost
        && !(remoteShownHere_ && dockedHost->remoteEditorShown()))
        remoteDock_ = {};
    refreshEditor();
    return true;
}

AudioEngine::InsertSlot* RackView::findInsertById(std::uint32_t id) const {
    if (const auto* inserts = currentInserts()) {
        for (const auto& slot : *inserts)
            if (slot->id == id) return slot.get();
    }
    if (auto* out = currentOutput()) {
        for (const auto& slot : out->inserts)
            if (slot->id == id) return slot.get();
    }
    return nullptr;
}

const AudioEngine::InsertSlot* RackView::findInsertAnywhere(std::uint32_t id) const {
    const auto findIn = [id](const auto& strips) -> const AudioEngine::InsertSlot* {
        for (const auto& strip : strips)
            for (const auto& slot : strip->inserts)
                if (slot->id == id) return slot.get();
        return nullptr;
    };
    if (const auto* slot = findIn(audioEngine.getChannels())) return slot;
    if (const auto* slot = findIn(audioEngine.getOutputs())) return slot;
    return findIn(audioEngine.getBuses());
}

bool RackView::wantsPrewarm(const AudioEngine::InsertSlot& slot) const {
    const auto& host = slot.pluginHost;
    return host.hasRemoteEditor() && !slot.failed.get() && &host != dockedHost
           && !host.remoteEditorRunning() && !host.remoteEditorStarting()
           && prewarmFailed_.count(slot.id) == 0;
}

void RackView::queueChannelPrewarm() {
    // Rebuilt every time: only the strip on screen is worth loading ahead.
    prewarmQueue.clear();
    if (!safeMode::allowsPluginEditor()) return;
    if (const auto* inserts = currentInserts())
        for (const auto& slot : *inserts)
            if (wantsPrewarm(*slot)) prewarmQueue.push_back(slot->id);
}

void RackView::pumpPrewarm() {
    if (!safeMode::allowsPluginEditor()) return;
    const auto* inserts = currentInserts();
    const auto notePrewarmFailure = [this, inserts](PluginHost* host, const juce::String& error) {
        if (inserts == nullptr) return;
        for (const auto& slot : *inserts) {
            if (&slot->pluginHost != host) continue;
            prewarmFailed_.insert(slot->id);
            juce::Logger::writeToLog("rack: preload failed: " + slot->pluginName + " " + error);
        }
    };

    // One load at a time, and the editor the user is waiting for goes first.
    bool loading = remoteDocked() && dockedHost->remoteEditorStarting();
    for (auto it = prewarmHosts.begin(); it != prewarmHosts.end();) {
        auto* host = *it;
        // A docked host belongs to syncRemoteEditor().
        if (host == dockedHost || !pluginHostAlive(host)) {
            it = prewarmHosts.erase(it);
            continue;
        }
        if (host->remoteEditorStarting()) {
            juce::String error;
            const int polled = host->pollStartUiHost(error);
            if (polled > 0) prepareWarmHost(host);
            else if (polled < 0) notePrewarmFailure(host, error);
            else loading = true;
        }
        it = host->remoteEditorRunning() || host->remoteEditorStarting()
                 ? std::next(it) : prewarmHosts.erase(it);
    }

    const auto limit = static_cast<std::size_t>(juce::jlimit(
        3, kPrewarmCeiling, inserts != nullptr ? static_cast<int>(inserts->size()) : 0));
    retireWarmHosts(limit, true);

    while (!loading && !prewarmQueue.empty()) {
        auto* slot = findInsertById(prewarmQueue.front());
        if (slot == nullptr || !wantsPrewarm(*slot)) {
            prewarmQueue.erase(prewarmQueue.begin());
            continue;
        }
        auto* peer = getPeer();
        if (peer == nullptr) return;
        if (!retireWarmHosts(limit - 1, false)) {
            prewarmQueue.clear(); // full of this strip's own editors
            return;
        }
        prewarmQueue.erase(prewarmQueue.begin());
        auto* host = &slot->pluginHost;
        juce::String error;
        if (host->beginStartUiHost(host->getStateAsBase64(), peer->getNativeHandle(),
                                   PluginHost::kEditorStartTimeoutMs, error)) {
            prewarmHosts.push_back(host);
            loading = true;
        } else {
            notePrewarmFailure(host, error);
        }
    }
}

bool RackView::retireWarmHosts(std::size_t limit, bool evictChain) {
    const auto inChain = [this](const PluginHost* host) {
        // One in the other window's bay is in use, whatever strip it is from.
        if (!pluginHostAlive(const_cast<PluginHost*>(host))) return false;
        if (host->remoteEditorShown()) return true;
        if (const auto* inserts = currentInserts())
            for (const auto& slot : *inserts)
                if (&slot->pluginHost == host) return true;
        return false;
    };
    while (prewarmHosts.size() > limit) {
        std::vector<bool> keep;
        for (const auto* host : prewarmHosts) keep.push_back(inChain(host));
        const int index = remote_editor::warmHostToRetire(keep, limit, evictChain);
        if (index < 0) return false;
        auto* host = prewarmHosts[static_cast<std::size_t>(index)];
        prewarmHosts.erase(prewarmHosts.begin() + index);
        if (pluginHostAlive(host) && !host->remoteEditorShown()) host->stopUiHost();
    }
    return true;
}

void RackView::stopPrewarmHosts() {
    prewarmQueue.clear();
    for (auto* host : prewarmHosts)
        if (host != dockedHost && pluginHostAlive(host) && !host->remoteEditorShown())
            host->stopUiHost();
    prewarmHosts.clear();
}

void RackView::keepWarm(PluginHost* host) {
    if (host == nullptr || host == dockedHost || !pluginHostAlive(host)) return;
    if (!host->remoteEditorRunning() && !host->remoteEditorStarting()) return;
    // Newest last: the oldest is the first to go.
    prewarmHosts.erase(std::remove(prewarmHosts.begin(), prewarmHosts.end(), host),
                       prewarmHosts.end());
    prewarmHosts.push_back(host);
}

void RackView::prepareWarmHost(PluginHost* host) {
    if (host == nullptr || !host->remoteEditorRunning() || host->remoteEditorShown()) return;
    auto* peer = getPeer();
    if (peer == nullptr || !isShowing()) return;
    const auto bounds = editorHolder.getScreenBounds();
    if (bounds.isEmpty()) return;
    const auto client = remoteEditorClientRectFor(host, bounds);
    if (!host->prepareEditorInBay(peer->getNativeHandle(), client.getX(), client.getY(),
                                  client.getWidth(), client.getHeight()))
        return;
    if (const auto* inserts = currentInserts())
        for (const auto& slot : *inserts)
            if (&slot->pluginHost == host) previewCaptures_[slot->id] = {};
}

