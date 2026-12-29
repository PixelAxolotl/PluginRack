#include "DynamicsWindow.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace {
// The dot's simulated attack/release run on this same tick.
constexpr float kTimerHz = 60.0f;
}

DynamicsWindow::DynamicsWindow(
    const juce::String& title,
    const pluginrack::DynamicsEffect& initialEffect,
    ApplyCallback applyCallback,
    const pluginrack::DynamicsEffect* gate)
    : juce::DocumentWindow(title, theme::strip(), juce::DocumentWindow::allButtons),
      effect(initialEffect), type(initialEffect.type), apply(std::move(applyCallback)) {
    setUsingNativeTitleBar(true);
    setResizable(false, false);
    setContentOwned(&content, false);
    // Used as-is when this opens as a floating window (the mixer strips): open
    // in the middle of the screen instead of JUCE's default top-left corner.
    // The rack docks it into the editor bay and overrides the bounds.
    theme::ui::placeEffectWindow(*this, kMinWidth, kMinHeight);
    // The gate row edits the strip's gate effect, which lives alongside the
    // compressor; only the compressor panel shows it.
    hasGate = type == pluginrack::DynamicsEffectType::Compressor && gate != nullptr;
    if (hasGate) gateEffect = *gate;
    modeLabel.setText("DYNAMICS", juce::dontSendNotification);
    theme::ui::styleTitleLabel(modeLabel);
    content.addAndMakeVisible(modeLabel);
    curve.setEffect(effect);
    curve.setVisible(type == pluginrack::DynamicsEffectType::Compressor);
    content.addAndMakeVisible(curve);
    gauge.setVisible(true);
    content.addAndMakeVisible(gauge);

    content.addAndMakeVisible(presetSelector);
    presetSelector.bind(effect, [this] {
        syncControls();
        curve.setEffect(effect);
        if (apply) apply(effect, false);
    });

    theme::ui::styleButton(enableButton);
    enableButton.setClickingTogglesState(true);
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    enableButton.setTooltip(type == pluginrack::DynamicsEffectType::Compressor
                                ? "Enable or bypass the compressor"
                                : "Enable or bypass the gate");
    enableButton.onClick = [this] {
        effect.bypassed = !enableButton.getToggleState();
        curve.setEffect(effect);
        // true: the switch itself moved, so the host must not restore the
        // bypass state it had before this edit.
        if (apply) apply(effect, true);
    };
    content.addAndMakeVisible(enableButton);

    theme::ui::styleButton(rmsButton);
    rmsButton.setClickingTogglesState(true);
    rmsButton.setToggleState(effect.rmsDetector, juce::dontSendNotification);
    rmsButton.setTooltip("Detect the compressor level with RMS averaging instead of peak");
    rmsButton.onClick = [this] {
        effect.rmsDetector = rmsButton.getToggleState();
        if (apply) apply(effect, false);
    };
    rmsButton.setVisible(type == pluginrack::DynamicsEffectType::Compressor);
    content.addAndMakeVisible(rmsButton);

    // The gate has its own preset list so the compressor's choice never
    // rewrites gate settings (and vice versa).
    if (hasGate) {
        content.addAndMakeVisible(gatePresetSelector);
        gatePresetSelector.bind(gateEffect, [this] {
            syncGateControls();
            curve.setGate(gateEffect, !gateEffect.bypassed);
            if (apply) apply(gateEffect, false);
        });
        // Always the gate family, whatever type the strip's copy reports.
        gatePresetSelector.setKind(pluginrack::PresetKind::Gate);
    }

    // Knob edits leave the preset shape; the selectors compare the settings
    // and fall back to Custom by themselves.
    const auto markCustom = [this] { presetSelector.refresh(); };
    const auto markGateCustom = [this] { gatePresetSelector.refresh(); };
    const auto styleSlider = [this](juce::Slider& slider, double min, double max, double value,
                                    const juce::String& suffix, double resetValue, juce::Colour fill) {
        theme::ui::styleWindowKnob(slider, min, max, 0.1, suffix, resetValue, fill);
        slider.setValue(value, juce::dontSendNotification);
        content.addAndMakeVisible(slider);
    };
    const auto setup = [this, markCustom, styleSlider](juce::Slider& slider, double min,
                                                       double max, double value,
                                                       const juce::String& suffix,
                                                       double resetValue, juce::Colour fill,
                                                       std::function<void(float)> changed) {
        styleSlider(slider, min, max, value, suffix, resetValue, fill);
        auto* target = &slider;
        slider.onValueChange = [target, changed, markCustom] {
            markCustom();
            changed(static_cast<float>(target->getValue()));
        };
    };
    // Gate knobs must not rename the compressor's preset.
    const auto setupGate = [this, markGateCustom, styleSlider](juce::Slider& slider, double min,
                                                               double max, double value,
                                                               const juce::String& suffix,
                                                               double resetValue, juce::Colour fill,
                                                               std::function<void(float)> changed) {
        styleSlider(slider, min, max, value, suffix, resetValue, fill);
        auto* target = &slider;
        slider.onValueChange = [target, changed, markGateCustom] {
            markGateCustom();
            changed(static_cast<float>(target->getValue()));
        };
    };
    // Double-click resets a knob to this effect type's session default.
    pluginrack::DynamicsEffect defaults;
    for (const auto& candidate : pluginrack::defaultDynamicsEffects())
        if (candidate.type == type) defaults = candidate;
    setup(threshold, -60.0, 0.0, effect.thresholdDb, " dB", defaults.thresholdDb, theme::cyan(),
          [this](float value) { effect.thresholdDb = value; curve.setEffect(effect); if (apply) apply(effect, false); });
    setup(ratio, 1.0, 20.0, effect.ratio,
          type == pluginrack::DynamicsEffectType::Gate ? " dB" : ":1", defaults.ratio, theme::green(),
          [this](float value) { effect.ratio = value; curve.setEffect(effect); if (apply) apply(effect, false); });
    setup(attack, 0.1, 200.0, effect.attackMs, " ms", defaults.attackMs, theme::amber(),
          [this](float value) { effect.attackMs = value; if (apply) apply(effect, false); });
    setup(release, 10.0, 1000.0, effect.releaseMs, " ms", defaults.releaseMs, theme::violet(),
          [this](float value) { effect.releaseMs = value; if (apply) apply(effect, false); });
    setup(makeup, -24.0, 24.0, effect.makeupDb, " dB", defaults.makeupDb, theme::green(),
          [this](float value) { effect.makeupDb = value; curve.setEffect(effect); if (apply) apply(effect, false); });
    setup(inputGain, -24.0, 24.0, effect.inputGainDb, " dB", defaults.inputGainDb, theme::cyan(),
          [this](float value) { effect.inputGainDb = value; curve.setEffect(effect); if (apply) apply(effect, false); });
    setup(knee, 0.0, 24.0, effect.kneeDb, " dB", defaults.kneeDb, theme::violet(),
          [this](float value) { effect.kneeDb = value; curve.setEffect(effect); if (apply) apply(effect, false); });
    setup(mix, pluginrack::kDynamicsMinMixPercent, pluginrack::kDynamicsMaxMixPercent,
          effect.mixPercent, " %", defaults.mixPercent, theme::amber(),
          [this](float value) { effect.mixPercent = value; if (apply) apply(effect, false); });
    for (auto* label : {&thresholdLabel, &ratioLabel, &attackLabel, &releaseLabel, &makeupLabel,
                        &inputGainLabel, &kneeLabel, &mixLabel}) {
        label->setJustificationType(juce::Justification::centred);
        label->setFont(juce::Font(juce::FontOptions(11.0f)));
        label->setColour(juce::Label::textColourId, theme::dim());
        content.addAndMakeVisible(*label);
    }
    // Names for the rack's touch-and-slide strip ("linked to ...").
    threshold.setName("Threshold");
    ratio.setName(type == pluginrack::DynamicsEffectType::Gate ? "Range" : "Ratio");
    attack.setName("Attack");
    release.setName("Release");
    makeup.setName("Output");
    inputGain.setName("Input");
    knee.setName("Knee");
    mix.setName("Mix");

    // Second row: the same strip's gate, so both panels drive one effect.
    if (hasGate) {
        pluginrack::DynamicsEffect gateDefaults;
        for (const auto& candidate : pluginrack::defaultDynamicsEffects())
            if (candidate.type == pluginrack::DynamicsEffectType::Gate)
                gateDefaults = candidate;
        gateCaption.setFont(juce::Font(juce::FontOptions(11.0f, juce::Font::bold)));
        gateCaption.setColour(juce::Label::textColourId, theme::dim());
        content.addAndMakeVisible(gateCaption);

        theme::ui::styleButton(gateEnableButton);
        gateEnableButton.setClickingTogglesState(true);
        gateEnableButton.setToggleState(!gateEffect.bypassed, juce::dontSendNotification);
        gateEnableButton.setTooltip("Enable or bypass the gate");
        gateEnableButton.onClick = [this] {
            gateEffect.bypassed = !gateEnableButton.getToggleState();
            curve.setGate(gateEffect, !gateEffect.bypassed);
            // true: the switch itself moved, so the host must not restore the
            // bypass state it had before this edit.
            if (apply) apply(gateEffect, true);
        };
        content.addAndMakeVisible(gateEnableButton);

        for (auto* label : {&gateThresholdLabel, &gateRangeLabel, &gateAttackLabel,
                            &gateReleaseLabel, &gateHoldLabel, &gateHysteresisLabel,
                            &gateSidechainLabel}) {
            label->setJustificationType(juce::Justification::centred);
            label->setFont(juce::Font(juce::FontOptions(11.0f)));
            label->setColour(juce::Label::textColourId, theme::dim());
            content.addAndMakeVisible(*label);
        }
        const auto gateChanged = [this] {
            curve.setGate(gateEffect, !gateEffect.bypassed);
            if (apply) apply(gateEffect, false);
        };
        setupGate(gateThreshold, -60.0, 0.0, gateEffect.thresholdDb, " dB",
                  gateDefaults.thresholdDb, theme::cyan(),
                  [this, gateChanged](float value) { gateEffect.thresholdDb = value; gateChanged(); });
        setupGate(gateRange, 1.0, 80.0, gateEffect.ratio, " dB", gateDefaults.ratio, theme::green(),
                  [this, gateChanged](float value) { gateEffect.ratio = value; gateChanged(); });
        setupGate(gateAttack, 0.1, 200.0, gateEffect.attackMs, " ms", gateDefaults.attackMs, theme::amber(),
                  [this, gateChanged](float value) { gateEffect.attackMs = value; gateChanged(); });
        setupGate(gateRelease, 10.0, 1000.0, gateEffect.releaseMs, " ms", gateDefaults.releaseMs, theme::violet(),
                  [this, gateChanged](float value) { gateEffect.releaseMs = value; gateChanged(); });
        setupGate(gateHold, pluginrack::kDynamicsMinHoldMs, pluginrack::kDynamicsMaxHoldMs,
                  gateEffect.holdMs, " ms", gateDefaults.holdMs, theme::cyan(),
                  [this, gateChanged](float value) { gateEffect.holdMs = value; gateChanged(); });
        setupGate(gateHysteresis, pluginrack::kDynamicsMinHysteresisDb,
                  pluginrack::kDynamicsMaxHysteresisDb, gateEffect.hysteresisDb, " dB",
                  gateDefaults.hysteresisDb, theme::amber(),
                  [this, gateChanged](float value) { gateEffect.hysteresisDb = value; gateChanged(); });
        setupGate(gateSidechain, pluginrack::kDynamicsMinSidechainHz,
                  pluginrack::kDynamicsMaxSidechainHz, gateEffect.sidechainHz, " Hz",
                  gateDefaults.sidechainHz, theme::violet(),
                  [this, gateChanged](float value) { gateEffect.sidechainHz = value; gateChanged(); });
        curve.setGate(gateEffect, !gateEffect.bypassed);
    }
    gateThreshold.setName("Gate Thresh");
    gateRange.setName("Gate Range");
    gateAttack.setName("Gate Attack");
    gateRelease.setName("Gate Rel");
    gateHold.setName("Gate Hold");
    gateHysteresis.setName("Gate Hyst");
    gateSidechain.setName("Gate SC");
    if (type == pluginrack::DynamicsEffectType::Gate) {
        ratioLabel.setText("Range", juce::dontSendNotification);
        makeup.setVisible(false);
        makeupLabel.setVisible(false);
        inputGain.setVisible(false);
        inputGainLabel.setVisible(false);
        knee.setVisible(false);
        kneeLabel.setVisible(false);
        mix.setVisible(false);
        mixLabel.setVisible(false);
    }
    // Match the other four built-in windows (860x560) so the header, knob row,
    // and curve are the same size everywhere. The old 780x520 and 680x250 sizes
    // were smaller than the row math below, so the 132 px knob rows ran past
    // the bottom edge and only the tops of the knobs showed. The gate row is
    // laid out inside the same 560 px height: a 132 px compressor row on top
    // of a 132 px gate row, plus padding, with the curve between them. That
    // keeps every built-in window the same height, so switching between them
    // never changes the panel size or leaves a black bar behind.
    setContentComponentSize(theme::ui::kEffectWindowW, theme::ui::kEffectWindowH);
    startTimerHz(static_cast<int>(kTimerHz));
}

void DynamicsWindow::syncControls() {
    const std::array<std::pair<juce::Slider*, float>, 8> values{{
        { &inputGain, effect.inputGainDb },
        { &threshold, effect.thresholdDb },
        { &ratio, effect.ratio },
        { &attack, effect.attackMs },
        { &release, effect.releaseMs },
        { &knee, effect.kneeDb },
        { &makeup, effect.makeupDb },
        { &mix, effect.mixPercent },
    }};
    for (const auto& [slider, value] : values)
        slider->setValue(static_cast<double>(value), juce::dontSendNotification);
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    rmsButton.setToggleState(effect.rmsDetector, juce::dontSendNotification);
}

void DynamicsWindow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawWindowHeader(
        g, getLocalBounds().reduced(theme::ui::kEffectPad)
               .removeFromTop(theme::ui::kEffectHeaderH));
    theme::ui::drawDeck(g, *this, { &gateThreshold, &gateRange, &gateAttack, &gateRelease, &gateHold, &gateHysteresis, &gateSidechain });
    theme::ui::drawDeck(g, *this, { &threshold, &ratio, &attack, &release, &makeup, &inputGain, &knee, &mix });
}

void DynamicsWindow::lookAndFeelChanged() {
    juce::DocumentWindow::lookAndFeelChanged();
    setBackgroundColour(theme::bg());
    theme::ui::styleTitleLabel(modeLabel);
    theme::ui::styleButton(presetSelector);
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(rmsButton);
    for (auto* label : { &thresholdLabel, &ratioLabel, &attackLabel, &releaseLabel, &makeupLabel,
                         &inputGainLabel, &kneeLabel, &mixLabel }) {
        label->setColour(juce::Label::textColourId, theme::dim());
    }
    const auto restyleKnob = [](juce::Slider& slider, juce::Colour fill) {
        slider.setColour(juce::Slider::rotarySliderFillColourId, fill);
        slider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
        slider.setColour(juce::Slider::textBoxTextColourId, theme::text());
        slider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
        slider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    };
    restyleKnob(threshold, theme::cyan());
    restyleKnob(ratio, theme::green());
    restyleKnob(attack, theme::amber());
    restyleKnob(release, theme::violet());
    restyleKnob(makeup, theme::green());
    restyleKnob(inputGain, theme::cyan());
    restyleKnob(knee, theme::violet());
    restyleKnob(mix, theme::amber());
    if (hasGate) {
        theme::ui::styleButton(gatePresetSelector);
        gateCaption.setColour(juce::Label::textColourId, theme::dim());
        theme::ui::styleButton(gateEnableButton);
        for (auto* label : { &gateThresholdLabel, &gateRangeLabel, &gateAttackLabel,
                             &gateReleaseLabel, &gateHoldLabel, &gateHysteresisLabel,
                             &gateSidechainLabel }) {
            label->setColour(juce::Label::textColourId, theme::dim());
        }
        restyleKnob(gateThreshold, theme::cyan());
        restyleKnob(gateRange, theme::green());
        restyleKnob(gateAttack, theme::amber());
        restyleKnob(gateRelease, theme::violet());
        restyleKnob(gateHold, theme::cyan());
        restyleKnob(gateHysteresis, theme::amber());
        restyleKnob(gateSidechain, theme::violet());
    }
    content.repaint();
    repaint();
}

void DynamicsWindow::resized() {
    content.setBounds(getLocalBounds());
    auto area = content.getLocalBounds().reduced(theme::ui::kEffectPad);

    const auto header = theme::ui::layoutEffectHeader(area.removeFromTop(theme::ui::kEffectHeaderH));
    modeLabel.setBounds(header.title.reduced(12, 0));
    presetSelector.setBounds(header.preset);
    enableButton.setBounds(header.enable);
    // The RMS switch shares the header bar's free middle, left of the preset
    // box, so it never competes with the knob row for space.
    if (type == pluginrack::DynamicsEffectType::Compressor) {
        rmsButton.setBounds(header.preset.withWidth(64).translated(
            -(64 + theme::ui::kEffectHeaderGap), 0));
    }
    area.removeFromTop(theme::ui::kEffectGap);

    std::vector<std::pair<juce::Label*, juce::Slider*>> mainKnobs{
        { &inputGainLabel, &inputGain },
        { &thresholdLabel, &threshold },
        { &ratioLabel, &ratio },
        { &attackLabel, &attack },
        { &releaseLabel, &release },
        { &kneeLabel, &knee },
        { &makeupLabel, &makeup },
    };
    // The gate page has no dry/wet blend; the compressor panel gains one knob.
    if (type == pluginrack::DynamicsEffectType::Compressor) {
        mainKnobs.push_back({ &mixLabel, &mix });
    }
    const std::vector<std::pair<juce::Label*, juce::Slider*>> gateKnobs{
        { &gateThresholdLabel, &gateThreshold },
        { &gateRangeLabel, &gateRange },
        { &gateAttackLabel, &gateAttack },
        { &gateReleaseLabel, &gateRelease },
        { &gateHoldLabel, &gateHold },
        { &gateHysteresisLabel, &gateHysteresis },
        { &gateSidechainLabel, &gateSidechain },
    };

    if (type == pluginrack::DynamicsEffectType::Compressor) {
        if (hasGate) {
            // The gate row needs its own breathing room: a labelled header
            // separated from both the compressor knobs above and its own
            // knobs below, instead of a caption wedged against the combo.
            auto gateRow = area.removeFromBottom(theme::ui::kEffectDeckH);
            {
                const int gateSlots = static_cast<int>(gateKnobs.size());
                const int gateSlotW = juce::jmax(1, gateRow.getWidth() / gateSlots);
                for (int i = 0; i < gateSlots; ++i) {
                    auto slot = juce::Rectangle<int>(gateRow.getX() + i * gateSlotW,
                                                     gateRow.getY(), gateSlotW,
                                                     gateRow.getHeight());
                    theme::ui::placeWindowKnob(slot, *gateKnobs[(std::size_t)i].first,
                                               *gateKnobs[(std::size_t)i].second);
                }
            }
            area.removeFromBottom(8);
            auto gateHeader = area.removeFromBottom(26);
            gateHeader.removeFromLeft(2);
            gateCaption.setBounds(gateHeader.removeFromLeft(58));
            gateHeader.removeFromLeft(6);
            gatePresetSelector.setBounds(gateHeader.removeFromLeft(176));
            gateHeader.removeFromLeft(10);
            gateEnableButton.setBounds(gateHeader.removeFromLeft(72).withSizeKeepingCentre(72, 22));
            area.removeFromBottom(8);
        }
        auto knobsRow = area.removeFromBottom(theme::ui::kEffectDeckH);
        area.removeFromBottom(8);

        gauge.setBounds(area.removeFromRight(juce::jmin(260, area.getWidth() / 2)));
        area.removeFromRight(8);
        curve.setBounds(area);
        {
            const int mainSlots = static_cast<int>(mainKnobs.size());
            const int slotW = juce::jmax(1, knobsRow.getWidth() / mainSlots);
            for (int i = 0; i < mainSlots; ++i) {
                auto slot = juce::Rectangle<int>(knobsRow.getX() + i * slotW,
                                                 knobsRow.getY(), slotW,
                                                 knobsRow.getHeight());
                theme::ui::placeWindowKnob(slot, *mainKnobs[(std::size_t)i].first,
                                           *mainKnobs[(std::size_t)i].second);
            }
        }
    } else {
        auto knobsRow = area.removeFromTop(theme::ui::kEffectDeckH);
        area.removeFromTop(8);
        gauge.setBounds(area.removeFromRight(180));
        area.removeFromRight(8);
        {
            const int mainSlots = static_cast<int>(mainKnobs.size());
            const int slotW = juce::jmax(1, knobsRow.getWidth() / mainSlots);
            for (int i = 0; i < mainSlots; ++i) {
                auto slot = juce::Rectangle<int>(knobsRow.getX() + i * slotW,
                                                 knobsRow.getY(), slotW,
                                                 knobsRow.getHeight());
                theme::ui::placeWindowKnob(slot, *mainKnobs[(std::size_t)i].first,
                                           *mainKnobs[(std::size_t)i].second);
            }
        }
        curve.setBounds(area);
    }
}

void DynamicsWindow::setBypassed(bool bypassed) {
    effect.bypassed = bypassed;
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    curve.setEffect(effect);
}

void DynamicsWindow::setEffect(const pluginrack::DynamicsEffect& newEffect) {
    effect = newEffect;
    syncControls();
    curve.setEffect(effect);
    presetSelector.refresh();
}

void DynamicsWindow::setGate(const pluginrack::DynamicsEffect& newGate) {
    if (!hasGate) return;
    gateEffect = newGate;
    syncGateControls();
    curve.setGate(gateEffect, !gateEffect.bypassed);
    gatePresetSelector.refresh();
}

void DynamicsWindow::syncGateControls() {
    gateThreshold.setValue(static_cast<double>(gateEffect.thresholdDb), juce::dontSendNotification);
    gateRange.setValue(static_cast<double>(gateEffect.ratio), juce::dontSendNotification);
    gateAttack.setValue(static_cast<double>(gateEffect.attackMs), juce::dontSendNotification);
    gateRelease.setValue(static_cast<double>(gateEffect.releaseMs), juce::dontSendNotification);
    gateHold.setValue(static_cast<double>(gateEffect.holdMs), juce::dontSendNotification);
    gateHysteresis.setValue(static_cast<double>(gateEffect.hysteresisDb), juce::dontSendNotification);
    gateSidechain.setValue(static_cast<double>(gateEffect.sidechainHz), juce::dontSendNotification);
    gateEnableButton.setToggleState(!gateEffect.bypassed, juce::dontSendNotification);
}

void DynamicsWindow::timerCallback() {
    // A hidden panel has nothing to draw: skip the tap and the curve/gauge
    // update until the owner shows the window again (same guard as RackView).
    if (!isShowing()) return;
    if (!pullAnalyzerTap) return;
    // Pre-effect tap: the dot and the gauge model the compressor's own input,
    // so they must read the ring the engine writes before the processor runs.
    pullAnalyzerTap(false, tapL.data(), tapR.data(), static_cast<int>(tapL.size()));

    float peak = 0.0f;
    for (std::size_t i = 0; i < tapL.size(); ++i)
        peak = std::max(peak, std::max(std::abs(tapL[i]), std::abs(tapR[i])));
    const float inputDb = juce::jlimit(-60.0f, 0.0f,
        20.0f * std::log10(std::max(peak, 1.0e-6f)));

    // The tap sits before the effect, so the dot starts at the trimmed input.
    const float trimDb = effect.bypassed ? 0.0f : effect.inputGainDb;
    const float dotInputDb = juce::jlimit(-60.0f, 0.0f, inputDb + trimDb);
    const float targetGainDb =
        effect.bypassed ? 0.0f : DynamicsCurveComponent::staticGainDb(dotInputDb, effect);

    // UI-rate detector ballistics: attack chases more reduction, release backs
    // off, so the dot can trail the curve and overshoot it on the way down.
    const auto coefficient = [](float milliseconds) {
        return 1.0f - std::exp(-1.0f / (kTimerHz * std::max(milliseconds, 0.1f) * 0.001f));
    };
    const float rate = targetGainDb < smoothedGainDb ? coefficient(effect.attackMs)
                                                     : coefficient(effect.releaseMs);
    smoothedGainDb += (targetGainDb - smoothedGainDb) * rate;

    // The gate owns the low end of the curve, so the dot has to fall with it.
    const float gateTargetDb = (hasGate && !gateEffect.bypassed)
                                   ? DynamicsCurveComponent::gateGainDb(dotInputDb, gateEffect)
                                   : 0.0f;
    const float gateRate = gateTargetDb < smoothedGateGainDb
                               ? coefficient(gateEffect.attackMs)
                               : coefficient(gateEffect.releaseMs);
    smoothedGateGainDb += (gateTargetDb - smoothedGateGainDb) * gateRate;

    if (type == pluginrack::DynamicsEffectType::Compressor) {
        const float totalGainDb = smoothedGainDb + smoothedGateGainDb;
        curve.setLivePoint(dotInputDb, dotInputDb + totalGainDb);
        gauge.setReductionDb(-totalGainDb);
    } else {
        const float totalGainDb = effect.bypassed ? 0.0f :
            DynamicsCurveComponent::gateGainDb(dotInputDb, effect);
        curve.setLivePoint(dotInputDb, dotInputDb + totalGainDb);
        gauge.setReductionDb(-totalGainDb);
    }
}

void DynamicsWindow::GainReductionGauge::paint(juce::Graphics& g) {
    auto bounds = getLocalBounds().toFloat().reduced(1.0f);
    theme::ui::drawDisplay(g, bounds);

    g.setColour(theme::dim());
    g.setFont(juce::Font(juce::FontOptions(10.0f)));
    g.drawText("gain reduction", bounds.toNearestInt().removeFromTop(18),
               juce::Justification::centred);

    const auto face = bounds.reduced(12.0f, 24.0f);
    const float radius = juce::jmin(face.getWidth() * 0.5f, face.getHeight() * 0.5f);
    if (radius < 8.0f) return;
    const auto arcBox = juce::Rectangle<float>(radius * 2.0f, radius)
                            .withCentre(face.getCentre());
    const auto centre = juce::Point<float>(arcBox.getCentreX(), arcBox.getBottom());
    const auto angleFor = [](float reductionDb) {
        return juce::MathConstants<float>::halfPi -
               (reductionDb / kMaxReductionDb) * juce::MathConstants<float>::pi;
    };

    juce::Path scale;
    scale.addCentredArc(centre.x, centre.y, radius, radius, 0.0f,
                        -juce::MathConstants<float>::halfPi,
                        juce::MathConstants<float>::halfPi, true);
    g.setColour(theme::line().withAlpha(0.6f));
    g.strokePath(scale, juce::PathStrokeType(1.5f));
    g.drawLine(centre.x - radius, centre.y, centre.x + radius, centre.y, 1.0f);

    constexpr int kTickCount = 12;
    for (int i = 0; i <= kTickCount; ++i) {
        const float angle = angleFor(kMaxReductionDb * static_cast<float>(i) /
                                     static_cast<float>(kTickCount));
        const float inner = radius - (i % 3 == 0 ? 10.0f : 6.0f);
        const juce::Point<float> tickStart(centre.x + std::sin(angle) * inner,
                                           centre.y - std::cos(angle) * inner);
        const juce::Point<float> tickEnd(centre.x + std::sin(angle) * radius,
                                         centre.y - std::cos(angle) * radius);
        g.drawLine({ tickStart, tickEnd }, i % 3 == 0 ? 1.6f : 1.0f);
    }

    g.setFont(juce::Font(juce::FontOptions(8.0f)));
    g.setColour(theme::dim());
    for (int db = 0; db <= static_cast<int>(kMaxReductionDb); db += 6) {
        const float angle = angleFor(static_cast<float>(db));
        const juce::Point<float> label(centre.x + std::sin(angle) * (radius - 12.0f),
                                       centre.y - std::cos(angle) * (radius - 12.0f));
        g.drawText(juce::String(db),
                   juce::Rectangle<int>(juce::roundToInt(label.x) - 12,
                                        juce::roundToInt(label.y) - 5, 24, 10),
                   juce::Justification::centred);
    }

    if (reductionDb > 0.0f) {
        juce::Path active;
        active.addCentredArc(centre.x, centre.y, radius - 4.0f, radius - 4.0f, 0.0f,
                             angleFor(reductionDb), juce::MathConstants<float>::halfPi, true);
        g.setColour(theme::green());
        g.strokePath(active, juce::PathStrokeType(3.0f));
    }

    const float needleAngle = angleFor(reductionDb);
    const juce::Point<float> tip(centre.x + std::sin(needleAngle) * (radius - 22.0f),
                                 centre.y - std::cos(needleAngle) * (radius - 22.0f));
    g.setColour(theme::text());
    g.drawLine({ centre, tip }, 2.0f);
    g.setColour(theme::text());
    g.fillEllipse(centre.x - 3.0f, centre.y - 3.0f, 6.0f, 6.0f);
}
