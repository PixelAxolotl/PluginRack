#include "LimiterWindow.h"

#include "AnalyzerConfig.h"
#include <algorithm>
#include <cmath>
using namespace pluginrack;

LimiterWindow::LimiterWindow(const juce::String& title, const LimiterEffect& initialEffect, ApplyCallback applyCallback)
    : juce::DocumentWindow(title, theme::strip(), juce::DocumentWindow::allButtons),
      effect(initialEffect), apply(std::move(applyCallback)),
      historyInput(kHistorySamples, -60.0f), historyReduction(kHistorySamples, 0.0f),
      historyOutput(kHistorySamples, -60.0f) {
    setResizable(false, false); setContentOwned(&content, false); setUsingNativeTitleBar(true);
    theme::ui::placeEffectWindow(*this, kWidth, kHeight);
    modeLabel.setText("LIMITER", juce::dontSendNotification);
    theme::ui::styleTitleLabel(modeLabel);
    content.addAndMakeVisible(modeLabel); content.addAndMakeVisible(graph); content.addAndMakeVisible(enableButton);
    enableButton.setClickingTogglesState(true); enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    // Match the Multiband header-button treatment: themed face and text.
    theme::ui::styleButton(enableButton);
    theme::ui::styleCombo(presetCombo);
    enableButton.onClick = [this] { effect.bypassed = !enableButton.getToggleState(); if (apply) apply(effect, true); };
    content.addAndMakeVisible(presetCombo);
    presetCombo.addItem("Custom", 1); presetCombo.addItem("Default", 2); presetCombo.addItem("Safe", 3); presetCombo.addItem("Loud", 4);
    presetCombo.setSelectedId(2, juce::dontSendNotification);
    presetCombo.onChange = [this] { applyPreset(presetCombo.getSelectedId()); };
    content.addAndMakeVisible(inputGain); content.addAndMakeVisible(inputGainLabel);
    content.addAndMakeVisible(ceiling); content.addAndMakeVisible(ceilingLabel);
    content.addAndMakeVisible(lookahead); content.addAndMakeVisible(lookaheadLabel);
    content.addAndMakeVisible(release); content.addAndMakeVisible(releaseLabel);
    // Use the app's default EQ/Dynamics rotary-knob treatment.
    const auto styleRotary = [](ValueEditSlider& slider, double min, double max, double step,
                                const juce::String& suffix, double resetValue, juce::Colour fill) {
        slider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 68, 18);
        slider.setRange(min, max, step);
        slider.setTextValueSuffix(suffix);
        slider.setDoubleClickReturnValue(true, resetValue);
        slider.setColour(juce::Slider::rotarySliderFillColourId, fill);
        slider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
        slider.setColour(juce::Slider::textBoxTextColourId, theme::text());
        slider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
        slider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    };
    styleRotary(inputGain, -48.0, 48.0, 0.1, " dB", 0.0, theme::cyan());
    styleRotary(ceiling, -12.0, 0.0, 0.1, " dB", -1.0, theme::green());
    styleRotary(lookahead, 0.0, 10.0, 0.1, " ms", 3.0, theme::amber());
    styleRotary(release, 1.0, 2000.0, 0.1, " ms", 100.0, theme::violet());
    for (auto* label : {&inputGainLabel, &ceilingLabel, &lookaheadLabel, &releaseLabel}) {
        label->setJustificationType(juce::Justification::centred);
        label->setFont(juce::Font(juce::FontOptions(11.0f)));
        label->setColour(juce::Label::textColourId, theme::dim());
    }
    inputGain.onValueChange = [this] { effect.inputGainDb = (float)inputGain.getValue(); apply(effect, false); syncPresetLabel(); };
    ceiling.onValueChange = [this] { effect.ceilingDb = (float)ceiling.getValue(); apply(effect, false); syncPresetLabel(); };
    lookahead.onValueChange = [this] { effect.lookaheadMs = (float)lookahead.getValue(); apply(effect, false); syncPresetLabel(); };
    release.onValueChange = [this] { effect.releaseMs = (float)release.getValue(); apply(effect, false); syncPresetLabel(); };
    graph.setMode(TraceGraphMode::Time);
    graph.setTimeWindow(kHistorySamples, kHistoryTickMs / 1000.0);
    graph.setOverlayPainter([this](juce::Graphics& g, juce::Rectangle<float> graphBounds) {
        const auto ceilingY = graphBounds.getBottom()
            - analyzer::dbToFraction(effect.ceilingDb) * graphBounds.getHeight();
        // Same cyan-green as the Ceiling knob, so the line reads as that control.
        g.setColour(theme::green().withAlpha(0.85f));
        g.drawHorizontalLine(juce::roundToInt(ceilingY), graphBounds.getX(), graphBounds.getRight());
    });
    syncControls();
    syncPresetLabel();
    setVisible(true);
    startTimer(kHistoryTickMs);
}

void LimiterWindow::syncControls() {
    inputGain.setValue(effect.inputGainDb, juce::dontSendNotification);
    ceiling.setValue(effect.ceilingDb, juce::dontSendNotification);
    lookahead.setValue(effect.lookaheadMs, juce::dontSendNotification);
    release.setValue(effect.releaseMs, juce::dontSendNotification);
}

void LimiterWindow::applyPreset(int id) {
    if (id == 1) return; // Custom: nothing to write
    if (id == 2) effect = makeDefaultLimiterEffect();
    if (id == 3) { effect.ceilingDb = -1.0f; effect.inputGainDb = 0; effect.lookaheadMs = 3.0f; }
    if (id == 4) { effect.ceilingDb = -0.1f; effect.inputGainDb = 6.0f; }
    syncControls(); syncPresetLabel(); apply(effect, false);
}

void LimiterWindow::syncPresetLabel() {
    // Default compares every DSP field (id/bypassed excluded: the header
    // preset describes the curve, not the enable state). Safe only rewrites
    // ceiling/input/lookahead and Loud only ceiling/input, so release (and
    // lookahead for Loud) are ignored for those two (inexact by
    // construction — see report).
    int match = 1;
    auto def = makeDefaultLimiterEffect(effect.id);
    def.bypassed = effect.bypassed;
    if (effect == def) {
        match = 2;
    } else if (effect.ceilingDb == -1.0f && effect.inputGainDb == 0.0f
               && effect.lookaheadMs == 3.0f) {
        match = 3;
    } else if (effect.ceilingDb == -0.1f && effect.inputGainDb == 6.0f) {
        match = 4;
    }
    // Notification off: re-entrant onChange would re-apply a preset, as in EQWindow.
    presetCombo.setSelectedId(match, juce::dontSendNotification);
}

void LimiterWindow::setBypassed(bool b) { effect.bypassed = b; enableButton.setToggleState(!b, juce::dontSendNotification); }
void LimiterWindow::setAnalyzerMode(int m) { if (m == 0) stopTimer(); else startTimer(kHistoryTickMs); }

void LimiterWindow::timerCallback() {
    // A hidden panel has nothing to draw: skip the taps, the trace update and
    // the paint until the owner shows the window again (same guard as RackView).
    if (!isShowing()) return;
    if (!pullAnalyzerTap) return;
    pullAnalyzerTap(false, preTapL.data(), preTapR.data(), static_cast<int>(preTapL.size()));
    pullAnalyzerTap(true, postTapL.data(), postTapR.data(), static_cast<int>(postTapL.size()));

    const auto measurePeakDb = [](const auto& left, const auto& right) {
        float peak = 0.0f;
        for (std::size_t i = 0; i < left.size(); ++i)
            peak = std::max(peak, std::max(std::fabs(left[i]), std::fabs(right[i])));
        return 20.0f * std::log10(std::max(peak, 1.0e-8f));
    };
    const float inputDb = measurePeakDb(preTapL, preTapR) + effect.inputGainDb;
    const float outputDb = measurePeakDb(postTapL, postTapR);
    const float reductionDb = std::max(0.0f, inputDb - outputDb);
    levelHistory.push(inputDb, reductionDb, outputDb);
    levelHistory.copyOrderedTo(std::span<float>(historyInput),
                               std::span<float>(historyReduction),
                               std::span<float>(historyOutput));
    // Fill the member trace in place (assign keeps the member's capacity for
    // every tick) instead of building three temporary vectors per tick.
    const auto count = levelHistory.size();
    const auto end = historyInput.begin() + static_cast<std::ptrdiff_t>(count);
    timeTrace.inputDb.assign(historyInput.begin(), end);
    timeTrace.reductionDb.assign(historyReduction.begin(),
                                 historyReduction.begin() + static_cast<std::ptrdiff_t>(count));
    timeTrace.outputDb.assign(historyOutput.begin(),
                              historyOutput.begin() + static_cast<std::ptrdiff_t>(count));
    // The graph repaints itself when its data changed, so no explicit repaint.
    graph.setTimeData(timeTrace);
    peakDb = outputDb;
    grDb = reductionDb;
}

void LimiterWindow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawWindowHeader(
        g, getLocalBounds().reduced(theme::ui::kEffectPad)
               .removeFromTop(theme::ui::kEffectHeaderH));
}

void LimiterWindow::lookAndFeelChanged() {
    juce::DocumentWindow::lookAndFeelChanged();
    setBackgroundColour(theme::bg());
    theme::ui::styleTitleLabel(modeLabel);
    theme::ui::styleButton(enableButton);
    theme::ui::styleCombo(presetCombo);
    for (auto* label : { &inputGainLabel, &ceilingLabel, &lookaheadLabel, &releaseLabel }) {
        label->setColour(juce::Label::textColourId, theme::dim());
    }
    const auto restyleKnob = [](juce::Slider& slider, juce::Colour fill) {
        slider.setColour(juce::Slider::rotarySliderFillColourId, fill);
        slider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
        slider.setColour(juce::Slider::textBoxTextColourId, theme::text());
        slider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
        slider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    };
    restyleKnob(inputGain, theme::cyan());
    restyleKnob(ceiling, theme::green());
    restyleKnob(lookahead, theme::amber());
    restyleKnob(release, theme::violet());
    content.repaint();
    repaint();
}

void LimiterWindow::resized() {
    auto* installedContent = getContentComponent();
    if (installedContent == nullptr) return;
    installedContent->setBounds(getLocalBounds());
    auto area = installedContent->getLocalBounds().reduced(theme::ui::kEffectPad);
    const auto header = theme::ui::layoutEffectHeader(area.removeFromTop(theme::ui::kEffectHeaderH));
    modeLabel.setBounds(header.title.reduced(12, 0));
    presetCombo.setBounds(header.preset);
    enableButton.setBounds(header.enable);
    area.removeFromTop(6);
    auto controls = area.removeFromBottom(132);
    area.removeFromBottom(8);
    graph.setBounds(area);
    const int knobWidth = juce::jmax(70, controls.getWidth() / 4);
    auto placeKnob = [&](ValueEditSlider& slider, juce::Label& label) {
        auto slot = controls.removeFromLeft(knobWidth);
        theme::ui::placeWindowKnob(slot, label, slider);
    };
    placeKnob(inputGain, inputGainLabel);
    placeKnob(ceiling, ceilingLabel);
    placeKnob(lookahead, lookaheadLabel);
    placeKnob(release, releaseLabel);
}
