#include "MultibandWindow.h"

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

MultibandWindow::MultibandWindow(const juce::String& title,
                                 const MultibandEffect& initialEffect,
                                 ApplyCallback applyCallback,
                                 float initialRtaOffsetDb,
                                 int initialWeighting,
                                 double initialSampleRateHz)
    : juce::DocumentWindow(title, theme::strip(), juce::DocumentWindow::allButtons),
      effect(initialEffect), apply(std::move(applyCallback)),
      sampleRateHz(initialSampleRateHz > 0.0 ? initialSampleRateHz : 48000.0),
      analyzerFft(std::make_unique<juce::dsp::FFT>(analyzer::kFftOrder)) {
    MultibandCurveComponent::normaliseEffect(effect);
    setResizable(false, false);
    setContentOwned(&content, false);
    setUsingNativeTitleBar(true);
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

    modeLabel.setText("MULTIBAND", juce::dontSendNotification);
    theme::ui::styleTitleLabel(modeLabel);
    content.addAndMakeVisible(modeLabel);
    content.addAndMakeVisible(analyzerLabel);
    content.addAndMakeVisible(rtaMinusButton);
    content.addAndMakeVisible(rtaOffsetLabel);
    content.addAndMakeVisible(rtaPlusButton);
    content.addAndMakeVisible(weightingZ);
    content.addAndMakeVisible(weightingA);
    content.addAndMakeVisible(weightingC);
    content.addAndMakeVisible(curve);
    content.addAndMakeVisible(enableButton);
    content.addAndMakeVisible(presetCombo);
    content.addAndMakeVisible(bandLabel);
    content.addAndMakeVisible(freq);
    content.addAndMakeVisible(freqLabel);
    content.addAndMakeVisible(q);
    content.addAndMakeVisible(qLabel);
    content.addAndMakeVisible(threshold);
    content.addAndMakeVisible(thresholdLabel);
    content.addAndMakeVisible(range);
    content.addAndMakeVisible(rangeLabel);
    content.addAndMakeVisible(attack);
    content.addAndMakeVisible(attackLabel);
    content.addAndMakeVisible(release);
    content.addAndMakeVisible(releaseLabel);
    content.addAndMakeVisible(hold);
    content.addAndMakeVisible(holdLabel);
    content.addAndMakeVisible(inputGain);
    content.addAndMakeVisible(inputGainLabel);
    content.addAndMakeVisible(outputGain);
    content.addAndMakeVisible(outputGainLabel);
    content.addAndMakeVisible(mix);
    content.addAndMakeVisible(mixLabel);
    content.addAndMakeVisible(lookahead);
    content.addAndMakeVisible(lookaheadLabel);
    content.addAndMakeVisible(soloButton);
    content.addAndMakeVisible(muteButton);
    content.addAndMakeVisible(addBandButton);
    content.addAndMakeVisible(removeBandButton);
    content.addAndMakeVisible(autoMakeupButton);

    curve.setEffect(effect);
    curve.onBandSelected = [this] { selectBand(curve.getSelectedBand()); };
    curve.onEffectChanged = [this](const MultibandEffect& changed) {
        effect = changed;
        syncControls();
        syncPresetLabel();
        if (apply) apply(effect, false);
    };

    enableButton.setClickingTogglesState(true);
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(soloButton);
    theme::ui::styleButton(muteButton);
    theme::ui::styleButton(addBandButton);
    theme::ui::styleButton(removeBandButton);
    theme::ui::styleButton(autoMakeupButton);
    theme::ui::styleCombo(presetCombo);
    enableButton.setClickingTogglesState(true);
    enableButton.onClick = [this] {
        effect.bypassed = !enableButton.getToggleState();
        curve.setEffect(effect);
        if (apply) apply(effect, true);
    };

    presetCombo.addItem("Custom", 1);
    presetCombo.addItem("Default", 2);
    presetCombo.addItem("Gentle", 3);
    presetCombo.addItem("Tight", 4);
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
    curve.setSpectrumWeighting(SpectrumWeighting::Z);
    setWeightingIndex(initialWeighting);
    setRtaOffsetDb(initialRtaOffsetDb);

    auto styleRotary = [](ValueEditSlider& slider, double min, double max,
                          const juce::String& suffix, juce::Colour fill) {
        slider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
        slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 68, 20);
        slider.setRange(min, max, 0.1);
        slider.setTextValueSuffix(suffix);
        slider.setDoubleClickReturnValue(true, min <= 0.0 && max >= 0.0 ? 0.0 : min);
        slider.setColour(juce::Slider::rotarySliderFillColourId, fill);
        slider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
        slider.setColour(juce::Slider::textBoxTextColourId, theme::text());
        slider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
        slider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    };
    styleRotary(inputGain, -24.0, 24.0, " dB", theme::cyan());
    styleRotary(outputGain, -24.0, 24.0, " dB", theme::cyan());
    styleRotary(freq, 20.0, 20000.0, " Hz", theme::cyan());
    freq.setSkewFactorFromMidPoint(1000.0);
    styleRotary(q, 0.1, 18.0, "", theme::green());
    styleRotary(threshold, -60.0, 0.0, " dB", theme::cyan());
    styleRotary(range, -36.0, 36.0, " dB", theme::green());
    styleRotary(attack, 0.1, 200.0, " ms", theme::amber());
    // 10 ms floor: the engine clamps band release to std::max(band.releaseMs,
    // 10.0f), so offering less would show a value the engine never honours.
    styleRotary(release, 10.0, 1000.0, " ms", theme::violet());
    styleRotary(hold, 0.0, 1000.0, " ms", theme::violet());
    styleRotary(mix, 0.0, 100.0, " %", theme::amber());
    styleRotary(lookahead, 0.0, 5.0, " ms", theme::violet());
    // The mix knob spans 0..100, which the helper would reset to 0 (dry) on
    // double-click; the sensible default is fully wet.
    mix.setDoubleClickReturnValue(true, 100.0);

    freq.onValueChange = [this] {
        if (selectedBand >= 0 && selectedBand < static_cast<int>(effect.bands.size())) {
            effect.bands[static_cast<std::size_t>(selectedBand)].freqHz =
                static_cast<float>(freq.getValue());
            curve.setEffect(effect);
            if (apply) apply(effect, false);
            syncPresetLabel();
        }
    };
    q.onValueChange = [this] {
        if (selectedBand >= 0 && selectedBand < static_cast<int>(effect.bands.size())) {
            effect.bands[static_cast<std::size_t>(selectedBand)].q =
                static_cast<float>(q.getValue());
            curve.setEffect(effect);
            if (apply) apply(effect, false);
            syncPresetLabel();
        }
    };
    threshold.onValueChange = [this] {
        if (selectedBand >= 0 && selectedBand < static_cast<int>(effect.bands.size())) {
            effect.bands[static_cast<std::size_t>(selectedBand)].thresholdDb =
                static_cast<float>(threshold.getValue());
            curve.setEffect(effect);
            if (apply) apply(effect, false);
            syncPresetLabel();
        }
    };
    range.onValueChange = [this] {
        if (selectedBand >= 0 && selectedBand < static_cast<int>(effect.bands.size())) {
            effect.bands[static_cast<std::size_t>(selectedBand)].rangeDb =
                static_cast<float>(range.getValue());
            curve.setEffect(effect);
            if (apply) apply(effect, false);
            syncPresetLabel();
        }
    };
    attack.onValueChange = [this] {
        if (selectedBand >= 0 && selectedBand < static_cast<int>(effect.bands.size())) {
            effect.bands[static_cast<std::size_t>(selectedBand)].attackMs =
                static_cast<float>(attack.getValue());
            curve.setEffect(effect);
            if (apply) apply(effect, false);
            syncPresetLabel();
        }
    };
    release.onValueChange = [this] {
        if (selectedBand >= 0 && selectedBand < static_cast<int>(effect.bands.size())) {
            effect.bands[static_cast<std::size_t>(selectedBand)].releaseMs =
                static_cast<float>(release.getValue());
            curve.setEffect(effect);
            if (apply) apply(effect, false);
            syncPresetLabel();
        }
    };
    hold.onValueChange = [this] {
        if (selectedBand >= 0 && selectedBand < static_cast<int>(effect.bands.size())) {
            effect.bands[static_cast<std::size_t>(selectedBand)].holdMs =
                static_cast<float>(hold.getValue());
            curve.setEffect(effect);
            if (apply) apply(effect, false);
            syncPresetLabel();
        }
    };
    inputGain.onValueChange = [this] {
        effect.inputGainDb = static_cast<float>(inputGain.getValue());
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };
    outputGain.onValueChange = [this] {
        effect.outputGainDb = static_cast<float>(outputGain.getValue());
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };
    mix.onValueChange = [this] {
        effect.mixPercent = static_cast<float>(mix.getValue());
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };
    lookahead.onValueChange = [this] {
        effect.lookaheadMs = static_cast<float>(lookahead.getValue());
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };

    for (auto* label : {&freqLabel, &qLabel, &thresholdLabel, &rangeLabel, &attackLabel,
                        &releaseLabel, &holdLabel, &inputGainLabel, &outputGainLabel,
                        &mixLabel, &lookaheadLabel}) {
        label->setJustificationType(juce::Justification::centred);
        label->setFont(juce::Font(juce::FontOptions(10.0f, juce::Font::bold)));
        label->setColour(juce::Label::textColourId, theme::dim());
    }

    soloButton.setClickingTogglesState(true);
    soloButton.onClick = [this] {
        if (selectedBand < 0 || selectedBand >= static_cast<int>(effect.bands.size())) return;
        effect.bands[static_cast<std::size_t>(selectedBand)].soloed = soloButton.getToggleState();
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };
    muteButton.setClickingTogglesState(true);
    muteButton.onClick = [this] {
        if (selectedBand < 0 || selectedBand >= static_cast<int>(effect.bands.size())) return;
        effect.bands[static_cast<std::size_t>(selectedBand)].bypassed = muteButton.getToggleState();
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };
    addBandButton.onClick = [this] {
        if (effect.bands.size() >= 6) return;
        MultibandBand newBand;
        const float last = effect.bands.empty() ? 1000.0f : effect.bands.back().freqHz;
        newBand.freqHz = juce::jlimit(20.0f, 20000.0f, last * 1.7f);
        newBand.q = 1.0f;
        effect.bands.push_back(newBand);
        MultibandCurveComponent::normaliseEffect(effect);
        selectBand(static_cast<int>(effect.bands.size()) - 1);
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };
    removeBandButton.onClick = [this] {
        if (effect.bands.size() <= 2) return;
        effect.bands.pop_back();
        MultibandCurveComponent::normaliseEffect(effect);
        selectBand(std::min(selectedBand, static_cast<int>(effect.bands.size()) - 1));
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };
    autoMakeupButton.setClickingTogglesState(true);
    autoMakeupButton.setToggleState(effect.autoMakeup, juce::dontSendNotification);
    autoMakeupButton.onClick = [this] {
        effect.autoMakeup = autoMakeupButton.getToggleState();
        curve.setEffect(effect);
        if (apply) apply(effect, false);
        syncPresetLabel();
    };

    syncControls();
    syncPresetLabel();
    setVisible(true);
    startTimer(33);
}

void MultibandWindow::setRtaOffsetDb(float offsetDb) {
    const float clamped = juce::jlimit(kTraceRtaMinOffsetDb, kTraceRtaMaxOffsetDb, offsetDb);
    rtaOffsetDb = clamped;
    spectrumOffsetDb = kTraceRtaDefaultOffsetDb + clamped;
    curve.setSpectrumOffsetDb(spectrumOffsetDb);
    const int shown = juce::roundToInt(clamped);
    rtaOffsetLabel.setText((shown > 0 ? "+" : "") + juce::String(shown), juce::dontSendNotification);
    if (applySpectrumOffset) applySpectrumOffset(clamped);
}

void MultibandWindow::setWeightingIndex(int index) {
    const int clamped = juce::jlimit(0, 2, index);
    const bool changed = clamped != weightingIndex;
    weightingIndex = clamped;
    weighting = weightingFromIndex(clamped);
    for (int i = 0; i < 3; ++i)
        weightingButtons[static_cast<std::size_t>(i)]->setToggleState(i == clamped);
    if (!changed) return;
    curve.setSpectrumWeighting(weighting);
    if (applyWeighting) applyWeighting(clamped);
}

void MultibandWindow::selectBand(int index) {
    if (index < 0 || index >= static_cast<int>(effect.bands.size())) return;
    selectedBand = index;
    curve.setSelectedBand(index);
    syncControls();
}

void MultibandWindow::syncControls() {
    if (selectedBand < 0 || selectedBand >= static_cast<int>(effect.bands.size())) return;
    const auto& band = effect.bands[static_cast<std::size_t>(selectedBand)];
    freq.setValue(band.freqHz, juce::dontSendNotification);
    q.setValue(band.q, juce::dontSendNotification);
    threshold.setValue(band.thresholdDb, juce::dontSendNotification);
    range.setValue(band.rangeDb, juce::dontSendNotification);
    attack.setValue(band.attackMs, juce::dontSendNotification);
    release.setValue(band.releaseMs, juce::dontSendNotification);
    hold.setValue(band.holdMs, juce::dontSendNotification);
    inputGain.setValue(effect.inputGainDb, juce::dontSendNotification);
    outputGain.setValue(effect.outputGainDb, juce::dontSendNotification);
    mix.setValue(effect.mixPercent, juce::dontSendNotification);
    lookahead.setValue(effect.lookaheadMs, juce::dontSendNotification);
    soloButton.setToggleState(band.soloed, juce::dontSendNotification);
    muteButton.setToggleState(band.bypassed, juce::dontSendNotification);
    bandLabel.setText("Band " + juce::String(selectedBand + 1) + " / "
                          + juce::String(static_cast<int>(effect.bands.size())),
                      juce::dontSendNotification);
}

void MultibandWindow::applyPreset(int id) {
    if (id == 1) return; // Custom: nothing to write
    if (id == 2) {
        effect = makeDefaultMultibandEffect(effect.id);
    } else if (id == 3) {
        for (auto& band : effect.bands) {
            band.thresholdDb = -18.0f;
            band.rangeDb = -6.0f;
            band.attackMs = 20.0f;
            band.releaseMs = 200.0f;
        }
    } else if (id == 4) {
        for (auto& band : effect.bands) {
            band.thresholdDb = -12.0f;
            band.rangeDb = -18.0f;
            band.attackMs = 3.0f;
            band.releaseMs = 80.0f;
        }
    }
    MultibandCurveComponent::normaliseEffect(effect);
    curve.setEffect(effect);
    syncControls();
    syncPresetLabel();
    if (apply) apply(effect, false);
}

void MultibandWindow::syncPresetLabel() {
    // Default is the only exact match: the factory shape including band
    // count, crossovers and every band field (id/bypassed excluded: the
    // header preset describes the curve, not the enable state).
    int match = 1;
    auto def = makeDefaultMultibandEffect(effect.id);
    def.bypassed = effect.bypassed;
    if (effect == def) {
        match = 2;
    } else {
        // Gentle/Tight only rewrite threshold/range/attack/release on every
        // band, so the match checks just those four fields; knee, makeup,
        // global input/output, slope, crossovers, band count and auto-makeup
        // are ignored (inexact by construction — see report).
        const auto allBands = [&](float thr, float rng, float atk, float rel) {
            if (effect.bands.empty()) return false;
            for (const auto& b : effect.bands)
                if (b.thresholdDb != thr || b.rangeDb != rng || b.attackMs != atk
                    || b.releaseMs != rel)
                    return false;
            return true;
        };
        if (allBands(-18.0f, -6.0f, 20.0f, 200.0f)) match = 3;
        else if (allBands(-12.0f, -18.0f, 3.0f, 80.0f)) match = 4;
    }
    // Notification off: re-entrant onChange would re-apply a preset, as in EQWindow.
    presetCombo.setSelectedId(match, juce::dontSendNotification);
}

void MultibandWindow::setBypassed(bool bypassed) {
    effect.bypassed = bypassed;
    enableButton.setToggleState(!bypassed, juce::dontSendNotification);
    curve.setEffect(effect);
}

void MultibandWindow::setAnalyzerMode(int mode) {
    if (mode == 0) {
        stopTimer();
        curve.setSpectrum(nullptr, 0);
    } else {
        startTimer(33);
    }
}

void MultibandWindow::timerCallback() {
    // A hidden panel has nothing to draw: skip the taps, the FFT and the paint
    // until the owner shows the window again (same guard as RackView).
    if (!isShowing()) return;
    // Two pulls of the same buffers: the per-band gain-reduction bars model
    // each band's compressor input, so they read the pre-effect ring; the RTA
    // shows the multiband's output, so it reads the post ring.
    if (pullAnalyzerTap) pullAnalyzerTap(false, tapL.data(), tapR.data(), kAnalyzerFftSize);

    // Per-band level from the pre-effect tap: each band's own band-pass level
    // drives its Range law, so the live curve dips on the bands that are
    // actually above threshold instead of on the whole mix's RMS.
    const std::size_t bandCount = effect.bands.size();
    if (gainReductionDb.size() != bandCount) gainReductionDb.assign(bandCount, 0.0f);
    if (displayHoldMs.size() != bandCount) displayHoldMs.assign(bandCount, 0.0f);
    const double nowSeconds = juce::Time::getMillisecondCounterHiRes() * 0.001;
    double dt = lastTimerSeconds > 0.0 ? nowSeconds - lastTimerSeconds : 0.016;
    dt = juce::jlimit(0.001, 0.25, dt);
    lastTimerSeconds = nowSeconds;
    for (std::size_t b = 0; b < bandCount; ++b) {
        const auto coeffs = pluginrack::multibandBandCoefficients(effect.bands[b], sampleRateHz);
        float s1L = 0.0f, s2L = 0.0f, s1R = 0.0f, s2R = 0.0f;
        float peak = 0.0f;
        for (int i = 0; i < kAnalyzerFftSize; ++i) {
            const std::size_t idx = static_cast<std::size_t>(i);
            const float bl = pluginrack::dsp::applyBiquadSample(tapL[idx], coeffs, s1L, s2L);
            const float br = pluginrack::dsp::applyBiquadSample(tapR[idx], coeffs, s1R, s2R);
            // Peak, not RMS: the render path's detector compares a peak
            // envelope against the threshold, so this matches when it engages.
            peak = std::max(peak, std::max(std::abs(bl), std::abs(br)));
        }
        const float bandLevelDb = 20.0f * std::log10(std::max(1.0e-5f, peak));
        // Signed dB change: negative compresses, positive expands. Smooth it
        // with the band's attack/release (and hold) so the amber curve follows
        // the audio instead of snapping to the static law.
        const auto& band = effect.bands[b];
        float targetDb = MultibandCurveComponent::compressionGainDb(
            bandLevelDb, band, effect.inputGainDb);
        const bool engaged = band.rangeDb < 0.0f ? targetDb < 0.0f
                           : band.rangeDb > 0.0f ? targetDb > 0.0f : false;
        if (engaged) {
            displayHoldMs[b] = std::max(0.0f, band.holdMs);
        } else if (displayHoldMs[b] > 0.0f) {
            displayHoldMs[b] = std::max(0.0f, displayHoldMs[b] - static_cast<float>(dt) * 1000.0f);
            targetDb = gainReductionDb[b]; // hold the displayed reduction
        }
        const float tauMs = std::abs(targetDb) > std::abs(gainReductionDb[b])
            ? band.attackMs : band.releaseMs;
        const float tau = std::max(tauMs, 0.1f) * 0.001f;
        const float coef = 1.0f - std::exp(-static_cast<float>(dt) / tau);
        gainReductionDb[b] += (targetDb - gainReductionDb[b]) * coef;
    }
    curve.setGainReduction(gainReductionDb);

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
    curve.setSpectrum(spectrumAvg.data(), static_cast<int>(spectrumAvg.size()), sampleRateHz);
}

void MultibandWindow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawWindowHeader(
        g, getLocalBounds().reduced(theme::ui::kEffectPad)
               .removeFromTop(theme::ui::kEffectHeaderH));
}

void MultibandWindow::lookAndFeelChanged() {
    juce::DocumentWindow::lookAndFeelChanged();
    setBackgroundColour(theme::bg());
    theme::ui::styleTitleLabel(modeLabel);
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(soloButton);
    theme::ui::styleButton(muteButton);
    theme::ui::styleButton(addBandButton);
    theme::ui::styleButton(removeBandButton);
    theme::ui::styleButton(autoMakeupButton);
    theme::ui::styleCombo(presetCombo);
    for (auto* label : { &analyzerLabel, &rtaOffsetLabel, &freqLabel, &qLabel, &thresholdLabel,
                         &rangeLabel, &attackLabel, &releaseLabel, &holdLabel, &inputGainLabel,
                         &outputGainLabel, &mixLabel, &lookaheadLabel }) {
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
    restyleKnob(outputGain, theme::cyan());
    restyleKnob(freq, theme::cyan());
    restyleKnob(q, theme::green());
    restyleKnob(threshold, theme::cyan());
    restyleKnob(range, theme::green());
    restyleKnob(attack, theme::amber());
    restyleKnob(release, theme::violet());
    restyleKnob(hold, theme::violet());
    restyleKnob(mix, theme::amber());
    restyleKnob(lookahead, theme::violet());
    content.repaint();
    repaint();
}

void MultibandWindow::resized() {
    auto* installedContent = getContentComponent();
    if (installedContent == nullptr) return;
    installedContent->setBounds(getLocalBounds());
    auto area = installedContent->getLocalBounds().reduced(theme::ui::kEffectPad);

    const auto header = theme::ui::layoutEffectHeader(area.removeFromTop(theme::ui::kEffectHeaderH));
    modeLabel.setBounds(header.title.reduced(12, 0));
    presetCombo.setBounds(header.preset);
    enableButton.setBounds(header.enable);

    // One knob size for the whole window: the global strip and the band row
    // share the same slot width and height, so Input/Output/Dry-Wet/Lookahead
    // read at the same size as Freq/Gain/Q/...
    const int bandSlotWidth = juce::jmax(64, (area.getWidth() - 158) / 7);
    auto globalStrip = area.removeFromTop(120);
    {
        auto knobs = globalStrip;
        auto placeGlobal = [&](ValueEditSlider& slider, juce::Label& label) {
            auto slot = knobs.removeFromLeft(bandSlotWidth);
            theme::ui::placeWindowKnob(slot, label, slider);
        };
        placeGlobal(inputGain, inputGainLabel);
        placeGlobal(outputGain, outputGainLabel);
        placeGlobal(mix, mixLabel);
        placeGlobal(lookahead, lookaheadLabel);
        knobs.removeFromLeft(8);
        autoMakeupButton.setBounds(knobs.removeFromLeft(120).withSizeKeepingCentre(120, 26));
    }

    auto controls = area.removeFromBottom(120);
    area.removeFromBottom(8);
    auto analyzerRow = area.removeFromTop(28);
    analyzerRow.removeFromBottom(3);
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
    curve.setBounds(area);

    auto command = controls.removeFromLeft(150);
    bandLabel.setBounds(command.removeFromTop(20));
    command.removeFromTop(4);
    auto soloRow = command.removeFromTop(24);
    soloButton.setBounds(soloRow.removeFromLeft(68));
    soloRow.removeFromLeft(4);
    muteButton.setBounds(soloRow.removeFromLeft(68));
    command.removeFromTop(4);
    auto bandRow = command.removeFromTop(24);
    addBandButton.setBounds(bandRow.removeFromLeft(68));
    bandRow.removeFromLeft(4);
    removeBandButton.setBounds(bandRow.removeFromLeft(68));

    controls.removeFromLeft(8);
    const int knobWidth = bandSlotWidth;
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
    placeKnob(hold, holdLabel);
}
