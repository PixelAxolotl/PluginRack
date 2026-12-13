#include "DeEsserWindow.h"

#include "AnalyzerConfig.h"
#include <algorithm>
#include <cmath>

namespace {
// Analyzer idle gate shared by the FFT panels: a block whose loudest sample
// is below this reads as digital silence for display purposes.
constexpr float kSilentTapPeak = 1.0e-7f;

// True once every smoothed bin has settled at the -100 dBFS display floor, so
// a silent tap cannot move the trace (and the FFT would redraw nothing).
bool spectrumSettledAtFloor(const std::vector<float>& bins) {
    for (const float db : bins)
        if (db > -99.9f) return false;
    return true;
}
} // namespace

using namespace pluginrack;

DeEsserWindow::DeEsserWindow(const juce::String& title, const DeEsserEffect& initialEffect,
                             ApplyCallback applyCallback,
                             float initialRtaOffsetDb, int initialWeighting,
                             double initialSampleRateHz)
    : juce::DocumentWindow(title, theme::strip(), juce::DocumentWindow::allButtons),
      effect(initialEffect), apply(std::move(applyCallback)),
      sampleRateHz(initialSampleRateHz > 0.0 ? initialSampleRateHz : 48000.0),
      analyzerFft(std::make_unique<juce::dsp::FFT>(analyzer::kFftOrder)) {
    setResizable(false, false); setContentOwned(&content, false); setUsingNativeTitleBar(true);
    theme::ui::placeEffectWindow(*this, kWidth, kHeight);

    hannCoeffs.resize(static_cast<std::size_t>(kAnalyzerFftSize));
    for (int i = 0; i < kAnalyzerFftSize; ++i) {
        const double t = juce::MathConstants<double>::twoPi * i / kAnalyzerFftSize;
        hannCoeffs[static_cast<std::size_t>(i)] = static_cast<float>(0.5 - 0.5 * std::cos(t));
    }
    fftScratch.assign(static_cast<std::size_t>(kAnalyzerFftSize) * 2, 0.0f);
    tapL.assign(static_cast<std::size_t>(kAnalyzerFftSize), 0.0f);
    tapR.assign(static_cast<std::size_t>(kAnalyzerFftSize), 0.0f);
    spectrumDb.assign(static_cast<std::size_t>(kAnalyzerFftSize) / 2 + 1, 0.0f);
    spectrumAvg.assign(static_cast<std::size_t>(kAnalyzerFftSize) / 2 + 1, -100.0f);
    modeLabel.setText("DE-ESSER", juce::dontSendNotification);
    theme::ui::styleTitleLabel(modeLabel);
    content.addAndMakeVisible(modeLabel);
    content.addAndMakeVisible(analyzerLabel);
    content.addAndMakeVisible(rtaMinusButton);
    content.addAndMakeVisible(rtaOffsetLabel);
    content.addAndMakeVisible(rtaPlusButton);
    content.addAndMakeVisible(weightingZ);
    content.addAndMakeVisible(weightingA);
    content.addAndMakeVisible(weightingC);
    content.addAndMakeVisible(graph); content.addAndMakeVisible(enableButton);
    enableButton.setClickingTogglesState(true); enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    // Match the Multiband header-button treatment: themed face and text.
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(modeButton);
    theme::ui::styleCombo(presetCombo);
    enableButton.onClick = [this] { effect.bypassed = !enableButton.getToggleState(); if (apply) apply(effect, true); };
    content.addAndMakeVisible(modeButton);
    modeButton.onClick = [this] {
        effect.mode = effect.mode == DeEsserMode::Split ? DeEsserMode::Wideband : DeEsserMode::Split;
        modeButton.setButtonText(effect.mode == DeEsserMode::Split ? "Split" : "Wideband"); apply(effect, false); syncPresetLabel();
    };
    content.addAndMakeVisible(presetCombo);
    presetCombo.addItem("Custom", 1); presetCombo.addItem("Default", 2); presetCombo.addItem("Gentle", 3); presetCombo.addItem("Harsh", 4);
    presetCombo.setSelectedId(2, juce::dontSendNotification);
    presetCombo.onChange = [this] { applyPreset(presetCombo.getSelectedId()); };

    analyzerLabel.setJustificationType(juce::Justification::centredRight);
    analyzerLabel.setFont(juce::Font(juce::FontOptions(10.0f, juce::Font::bold)));
    analyzerLabel.setColour(juce::Label::textColourId, theme::dim());
    rtaMinusButton.setTooltip("RTA display: shift the analyzer down");
    rtaMinusButton.setFontSize(9.0f);
    rtaMinusButton.setClickAction([this] { setRtaOffsetDb(rtaOffsetDb - kTraceRtaStepDb); });
    rtaPlusButton.setTooltip("RTA display: shift the analyzer up");
    rtaPlusButton.setFontSize(9.0f);
    rtaPlusButton.setClickAction([this] { setRtaOffsetDb(rtaOffsetDb + kTraceRtaStepDb); });
    rtaOffsetLabel.setJustificationType(juce::Justification::centred);
    rtaOffsetLabel.setFont(juce::Font(juce::FontOptions(10.0f, juce::Font::bold)));
    rtaOffsetLabel.setColour(juce::Label::textColourId, theme::dim());
    rtaOffsetLabel.setTooltip("RTA display offset in dB, saved with the scene");
    const char* weightingTips[3] = {
        "Z: flat - the spectrum as measured", "A: A-weighting (IEC 61672)", "C: C-weighting (IEC 61672)"};
    for (int i = 0; i < 3; ++i) {
        weightingButtons[static_cast<std::size_t>(i)]->setTooltip(weightingTips[i]);
        weightingButtons[static_cast<std::size_t>(i)]->setFontSize(9.0f);
        weightingButtons[static_cast<std::size_t>(i)]->setClickAction(
            [this, i] { setWeightingIndex(i); });
    }
    setWeightingIndex(initialWeighting);
    setRtaOffsetDb(initialRtaOffsetDb);

    content.addAndMakeVisible(freq); content.addAndMakeVisible(freqLabel);
    content.addAndMakeVisible(q); content.addAndMakeVisible(qLabel);
    content.addAndMakeVisible(threshold); content.addAndMakeVisible(thresholdLabel);
    content.addAndMakeVisible(range); content.addAndMakeVisible(rangeLabel);
    content.addAndMakeVisible(attack); content.addAndMakeVisible(attackLabel);
    content.addAndMakeVisible(release); content.addAndMakeVisible(releaseLabel);

    // Match the app's default EQ/Dynamics rotary-slider treatment.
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
    styleRotary(freq, 100.0, 16000.0, 1.0, " Hz", 6000.0, theme::cyan());
    styleRotary(q, 0.1, 20.0, 0.01, "", 2.0, theme::violet());
    styleRotary(threshold, -60.0, 0.0, 0.1, " dB", -30.0, theme::cyan());
    styleRotary(range, 0.0, 36.0, 0.1, " dB", 12.0, theme::green());
    styleRotary(attack, 0.01, 200.0, 0.1, " ms", 2.0, theme::amber());
    styleRotary(release, 1.0, 1000.0, 0.1, " ms", 100.0, theme::violet());
    for (auto* label : {&freqLabel, &qLabel, &thresholdLabel, &rangeLabel, &attackLabel, &releaseLabel}) {
        label->setJustificationType(juce::Justification::centred);
        label->setFont(juce::Font(juce::FontOptions(11.0f)));
        label->setColour(juce::Label::textColourId, theme::dim());
    }
    freq.onValueChange = [this] { effect.freqHz = (float)freq.getValue(); apply(effect, false); syncPresetLabel(); };
    q.onValueChange = [this] { effect.q = (float)q.getValue(); apply(effect, false); syncPresetLabel(); };
    threshold.onValueChange = [this] { effect.thresholdDb = (float)threshold.getValue(); apply(effect, false); syncPresetLabel(); };
    range.onValueChange = [this] { effect.rangeDb = (float)range.getValue(); apply(effect, false); syncPresetLabel(); };
    attack.onValueChange = [this] { effect.attackMs = (float)attack.getValue(); apply(effect, false); syncPresetLabel(); };
    release.onValueChange = [this] { effect.releaseMs = (float)release.getValue(); apply(effect, false); syncPresetLabel(); };
    graph.setMode(TraceGraphMode::Frequency);
    graph.setOverlayPainter([this](juce::Graphics& g, juce::Rectangle<float> graphBounds) {
        const auto freqToX = [graphBounds](float frequency) {
            return graphBounds.getX() + analyzer::frequencyToFraction(frequency) * graphBounds.getWidth();
        };
        const auto thresholdY = graphBounds.getBottom()
            - analyzer::dbToFraction(effect.thresholdDb) * graphBounds.getHeight();
        g.setColour(theme::cyan().withAlpha(0.65f));
        g.drawHorizontalLine(juce::roundToInt(thresholdY), graphBounds.getX(), graphBounds.getRight());
        g.setColour(theme::text().withAlpha(0.8f));
        g.drawVerticalLine(juce::roundToInt(freqToX(effect.freqHz)), graphBounds.getY(), graphBounds.getBottom());
    });
    syncControls();
    syncPresetLabel();
    setVisible(true);
    startTimer(33);
}

void DeEsserWindow::setRtaOffsetDb(float offsetDb) {
    const float clamped = juce::jlimit(kTraceRtaMinOffsetDb, kTraceRtaMaxOffsetDb, offsetDb);
    rtaOffsetDb = clamped;
    spectrumOffsetDb = kTraceRtaDefaultOffsetDb + clamped;
    const int shown = juce::roundToInt(clamped);
    rtaOffsetLabel.setText((shown > 0 ? "+" : "") + juce::String(shown), juce::dontSendNotification);
    if (applySpectrumOffset) applySpectrumOffset(clamped);
}

void DeEsserWindow::setWeightingIndex(int index) {
    const int clamped = juce::jlimit(0, 2, index);
    const bool changed = clamped != weightingIndex;
    weightingIndex = clamped;
    weighting = weightingFromIndex(clamped);
    for (int i = 0; i < 3; ++i)
        weightingButtons[static_cast<std::size_t>(i)]->setToggleState(i == clamped);
    if (!changed) return;
    if (applyWeighting) applyWeighting(clamped);
}

void DeEsserWindow::syncControls() {
    freq.setValue(effect.freqHz, juce::dontSendNotification);
    q.setValue(effect.q, juce::dontSendNotification);
    threshold.setValue(effect.thresholdDb, juce::dontSendNotification);
    range.setValue(effect.rangeDb, juce::dontSendNotification);
    attack.setValue(effect.attackMs, juce::dontSendNotification);
    release.setValue(effect.releaseMs, juce::dontSendNotification);
    modeButton.setButtonText(effect.mode == DeEsserMode::Split ? "Split" : "Wideband");
}

void DeEsserWindow::applyPreset(int id) {
    if (id == 1) return; // Custom: nothing to write
    if (id == 2) effect = makeDefaultDeEsserEffect();
    if (id == 3) { effect.freqHz = 6500; effect.q = 2; effect.thresholdDb = -36; effect.rangeDb = 8; }
    if (id == 4) { effect.freqHz = 5500; effect.q = 4; effect.thresholdDb = -24; effect.rangeDb = 18; }
    syncControls(); syncPresetLabel(); apply(effect, false);
}

void DeEsserWindow::syncPresetLabel() {
    // Default compares every DSP field (id/bypassed excluded: the header
    // preset describes the curve, not the enable state). Gentle/Harsh only
    // rewrite freq/q/threshold/range, so attack/release/mode are ignored for
    // those two (inexact by construction — see report).
    int match = 1;
    auto def = makeDefaultDeEsserEffect(effect.id);
    def.bypassed = effect.bypassed;
    if (effect == def) {
        match = 2;
    } else if (effect.freqHz == 6500.0f && effect.q == 2.0f && effect.thresholdDb == -36.0f
               && effect.rangeDb == 8.0f) {
        match = 3;
    } else if (effect.freqHz == 5500.0f && effect.q == 4.0f && effect.thresholdDb == -24.0f
               && effect.rangeDb == 18.0f) {
        match = 4;
    }
    // Notification off: re-entrant onChange would re-apply a preset, as in EQWindow.
    presetCombo.setSelectedId(match, juce::dontSendNotification);
}

void DeEsserWindow::setBypassed(bool b) { effect.bypassed = b; enableButton.setToggleState(!b, juce::dontSendNotification); }
void DeEsserWindow::setAnalyzerMode(int m) { if (m == 0) stopTimer(); else startTimer(33); }

void DeEsserWindow::timerCallback() {
    // A hidden panel has nothing to draw: skip the taps, the FFT and the paint
    // until the owner shows the window again (same guard as RackView).
    if (!isShowing()) return;
    // Two pulls of the same buffers: the gain-reduction trace models the
    // sibilance detector's input, so it reads the pre-effect ring; the RTA
    // shows what the de-esser actually passed, so it reads the post ring.
    if (pullAnalyzerTap) pullAnalyzerTap(false, tapL.data(), tapR.data(), kAnalyzerFftSize);
    // Sibilance-band level, not broadband RMS: a 440 Hz voice at -6 dB
    // must not hide a quiet 6 kHz sibilance from the detector (or the bar).
    const float levelDb = deEsserBandLevelDb(
        tapL.data(), tapR.data(), kAnalyzerFftSize, effect, sampleRateHz,
        detS1L, detS2L, detS1R, detS2R);
    gainReductionDb = std::abs(deEsserStaticGainDb(levelDb, effect));

    if (pullAnalyzerTap) pullAnalyzerTap(true, tapL.data(), tapR.data(), kAnalyzerFftSize);
    float tapPeak = 0.0f;
    for (int i = 0; i < kAnalyzerFftSize; ++i) {
        const std::size_t idx = static_cast<std::size_t>(i);
        fftScratch[idx] = (tapL[idx] + tapR[idx]) * 0.5f * hannCoeffs[idx];
        tapPeak = std::max(tapPeak, std::max(std::abs(tapL[idx]), std::abs(tapR[idx])));
    }
    // Digital silence and a smoothed trace already resting on the floor: the
    // FFT could only redraw the same flat line, so skip it (and the repaint)
    // until audio returns. Both tap pulls above still run.
    if (tapPeak < kSilentTapPeak && spectrumSettledAtFloor(spectrumAvg)) return;

    analyzerFft->performFrequencyOnlyForwardTransform(fftScratch.data(), true);
    constexpr float normalisation = 4.0f / static_cast<float>(kAnalyzerFftSize);
    for (std::size_t i = 0; i < spectrumDb.size(); ++i) {
        const float magnitude = fftScratch[i] * normalisation;
        spectrumDb[i] = juce::jmax(-100.0f, 20.0f * std::log10(juce::jmax(1.0e-5f, magnitude)));
    }
    for (std::size_t bin = 0; bin < spectrumDb.size(); ++bin) {
        const float fresh = spectrumDb[bin];
        float& held = spectrumAvg[bin];
        held += (fresh - held) * (fresh > held ? 0.6f : 0.15f);
    }
    // Fill the member trace in place: its vectors keep their capacity, so a
    // tick no longer builds a fresh FrequencyTraceData with three copies.
    // targetDb stays empty (no target curve on this panel).
    frequencyTrace.activityDb.assign(spectrumAvg.begin(), spectrumAvg.end());
    frequencyTrace.reductionDb =
        makeDeEsserGainReductionTrace(effect, gainReductionDb, spectrumAvg.size(),
                                      20.0f, 20000.0f, sampleRateHz);
    frequencyTrace.spectrumSampleRateHz = sampleRateHz;
    frequencyTrace.spectrumDisplayOffsetDb = spectrumOffsetDb;
    frequencyTrace.spectrumWeighting = weighting;
    graph.setFrequencyData(frequencyTrace);
}

void DeEsserWindow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawWindowHeader(
        g, getLocalBounds().reduced(theme::ui::kEffectPad)
               .removeFromTop(theme::ui::kEffectHeaderH));
}

void DeEsserWindow::lookAndFeelChanged() {
    juce::DocumentWindow::lookAndFeelChanged();
    setBackgroundColour(theme::bg());
    theme::ui::styleTitleLabel(modeLabel);
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(modeButton);
    theme::ui::styleCombo(presetCombo);
    for (auto* label : { &analyzerLabel, &rtaOffsetLabel, &freqLabel, &qLabel, &thresholdLabel,
                         &rangeLabel, &attackLabel, &releaseLabel }) {
        label->setColour(juce::Label::textColourId, theme::dim());
    }
    const auto restyleKnob = [](juce::Slider& slider, juce::Colour fill) {
        slider.setColour(juce::Slider::rotarySliderFillColourId, fill);
        slider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
        slider.setColour(juce::Slider::textBoxTextColourId, theme::text());
        slider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
        slider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    };
    restyleKnob(freq, theme::cyan());
    restyleKnob(q, theme::violet());
    restyleKnob(threshold, theme::cyan());
    restyleKnob(range, theme::green());
    restyleKnob(attack, theme::amber());
    restyleKnob(release, theme::violet());
    content.repaint();
    repaint();
}

void DeEsserWindow::resized() {
    auto* installedContent = getContentComponent();
    if (installedContent == nullptr) return;
    installedContent->setBounds(getLocalBounds());
    auto area = installedContent->getLocalBounds().reduced(theme::ui::kEffectPad);
    const auto header = theme::ui::layoutEffectHeader(area.removeFromTop(theme::ui::kEffectHeaderH));
    modeLabel.setBounds(header.title.reduced(12, 0));
    presetCombo.setBounds(header.preset);
    enableButton.setBounds(header.enable);
    area.removeFromTop(6);
    auto analyzerRow = area.removeFromTop(28);
    analyzerLabel.setBounds(analyzerRow.removeFromLeft(60));
    analyzerRow.removeFromLeft(4);
    rtaPlusButton.setBounds(analyzerRow.removeFromRight(28).reduced(1, 1));
    analyzerRow.removeFromRight(2);
    rtaOffsetLabel.setBounds(analyzerRow.removeFromRight(34));
    analyzerRow.removeFromRight(2);
    rtaMinusButton.setBounds(analyzerRow.removeFromRight(28).reduced(1, 1));
    analyzerRow.removeFromRight(6);
    for (int i = 2; i >= 0; --i) {
        weightingButtons[static_cast<std::size_t>(i)]
            ->setBounds(analyzerRow.removeFromRight(24).reduced(1, 1));
        analyzerRow.removeFromRight(2);
    }
    area.removeFromTop(8);
    auto controls = area.removeFromBottom(132);
    area.removeFromBottom(8);
    graph.setBounds(area);
    modeButton.setBounds(controls.removeFromLeft(110));
    controls.removeFromLeft(8);
    const int knobWidth = juce::jmax(70, controls.getWidth() / 6);
    auto placeKnob = [&](ValueEditSlider& slider, juce::Label& label) {
        auto slot = controls.removeFromLeft(knobWidth);
        theme::ui::placeWindowKnob(slot, label, slider);
    };
    placeKnob(freq, freqLabel);
    placeKnob(q, qLabel);
    placeKnob(threshold, thresholdLabel);
    placeKnob(range, rangeLabel);
    placeKnob(attack, attackLabel);
    placeKnob(release, releaseLabel);
}
