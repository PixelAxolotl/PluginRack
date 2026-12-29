#include "GeneratorWindow.h"

using namespace pluginrack;

namespace {
constexpr int kIdSine = 1, kIdPink = 2, kIdWhite = 3, kIdSweep = 4;

int idForWaveform(GeneratorWaveform w) {
    switch (w) {
        case GeneratorWaveform::Sine: return kIdSine;
        case GeneratorWaveform::PinkNoise: return kIdPink;
        case GeneratorWaveform::WhiteNoise: return kIdWhite;
        case GeneratorWaveform::LogSweep: return kIdSweep;
    }
    return kIdSine;
}

GeneratorWaveform waveformForId(int id) {
    switch (id) {
        case kIdPink: return GeneratorWaveform::PinkNoise;
        case kIdWhite: return GeneratorWaveform::WhiteNoise;
        case kIdSweep: return GeneratorWaveform::LogSweep;
        default: return GeneratorWaveform::Sine;
    }
}
} // namespace

GeneratorWindow::GeneratorWindow(const juce::String& title, const GeneratorEffect& initialEffect,
                                 ApplyCallback applyCallback)
    : juce::DocumentWindow(title, theme::strip(), juce::DocumentWindow::allButtons),
      effect(initialEffect), apply(std::move(applyCallback)) {
    setResizable(false, false);
    setContentOwned(&content, false);
    setUsingNativeTitleBar(true);
    theme::ui::placeEffectWindow(*this, kWidth, kHeight);

    theme::ui::styleTitleLabel(modeLabel);
    content.addAndMakeVisible(modeLabel);
    content.addAndMakeVisible(enableButton);
    enableButton.setClickingTogglesState(true);
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    theme::ui::styleButton(enableButton);
    enableButton.onClick = [this] {
        effect.bypassed = !enableButton.getToggleState();
        push(true);
    };

    content.addAndMakeVisible(presetSelector);
    presetSelector.bind(effect, [this] {
        syncControls();
        updateVisibility();
        push();
    });
    content.addAndMakeVisible(waveformCombo);
    theme::ui::styleCombo(waveformCombo);
    waveformCombo.addItem("Sine", kIdSine);
    waveformCombo.addItem("Pink noise", kIdPink);
    waveformCombo.addItem("White noise", kIdWhite);
    waveformCombo.addItem("Log sweep", kIdSweep);
    waveformCombo.onChange = [this] {
        effect.waveform = waveformForId(waveformCombo.getSelectedId());
        updateVisibility();
        push();
    };

    for (auto* button : {&muteButton, &addButton}) {
        content.addAndMakeVisible(*button);
        button->setClickingTogglesState(true);
        theme::ui::styleButton(*button);
    }
    muteButton.onClick = [this] { effect.muted = muteButton.getToggleState(); push(); };
    addButton.onClick = [this] { effect.addToSignal = addButton.getToggleState(); push(); };

    const auto styleRotary = [this](ValueEditSlider& slider, juce::Label& label, double min,
                                    double max, double step, const juce::String& suffix,
                                    double resetValue, juce::Colour fill) {
        content.addAndMakeVisible(slider);
        content.addAndMakeVisible(label);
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
        label.setJustificationType(juce::Justification::centred);
        label.setFont(juce::Font(juce::FontOptions(11.0f)));
        label.setColour(juce::Label::textColourId, theme::dim());
    };
    styleRotary(level, levelLabel, kGeneratorMinLevelDb, kGeneratorMaxLevelDb, 0.1, " dBFS", -20.0, theme::cyan());
    styleRotary(frequency, frequencyLabel, kGeneratorMinHz, kGeneratorMaxHz, 1.0, " Hz", 1000.0, theme::green());
    frequency.setSkewFactorFromMidPoint(1000.0);
    styleRotary(sweepStart, sweepStartLabel, kGeneratorMinHz, kGeneratorMaxHz, 1.0, " Hz", 20.0, theme::amber());
    sweepStart.setSkewFactorFromMidPoint(1000.0);
    styleRotary(sweepEnd, sweepEndLabel, kGeneratorMinHz, kGeneratorMaxHz, 1.0, " Hz", 20000.0, theme::amber());
    sweepEnd.setSkewFactorFromMidPoint(1000.0);
    styleRotary(sweepSeconds, sweepSecondsLabel, kGeneratorMinSweepSeconds, kGeneratorMaxSweepSeconds, 0.5, " s", 10.0, theme::violet());

    level.onValueChange = [this] { effect.levelDb = static_cast<float>(level.getValue()); push(); };
    frequency.onValueChange = [this] { effect.frequencyHz = static_cast<float>(frequency.getValue()); push(); };
    sweepStart.onValueChange = [this] {
        // Keep start below end so the effect stays valid for the scene validator.
        effect.sweepStartHz = std::min(static_cast<float>(sweepStart.getValue()), effect.sweepEndHz - 1.0f);
        sweepStart.setValue(effect.sweepStartHz, juce::dontSendNotification);
        push();
    };
    sweepEnd.onValueChange = [this] {
        effect.sweepEndHz = std::max(static_cast<float>(sweepEnd.getValue()), effect.sweepStartHz + 1.0f);
        sweepEnd.setValue(effect.sweepEndHz, juce::dontSendNotification);
        push();
    };
    sweepSeconds.onValueChange = [this] { effect.sweepSeconds = static_cast<float>(sweepSeconds.getValue()); push(); };

    content.addAndMakeVisible(hintLabel);
    hintLabel.setJustificationType(juce::Justification::centredLeft);
    hintLabel.setFont(juce::Font(juce::FontOptions(11.0f)));
    hintLabel.setColour(juce::Label::textColourId, theme::dim());
    hintLabel.setText("Sine and sweep level is peak; noise level is RMS. By default the tone "
                      "replaces the signal at this point in the chain; Add mixes it in.",
                      juce::dontSendNotification);

    syncControls();
    updateVisibility();
    setVisible(true);
}

void GeneratorWindow::syncControls() {
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    waveformCombo.setSelectedId(idForWaveform(effect.waveform), juce::dontSendNotification);
    muteButton.setToggleState(effect.muted, juce::dontSendNotification);
    addButton.setToggleState(effect.addToSignal, juce::dontSendNotification);
    level.setValue(effect.levelDb, juce::dontSendNotification);
    frequency.setValue(effect.frequencyHz, juce::dontSendNotification);
    sweepStart.setValue(effect.sweepStartHz, juce::dontSendNotification);
    sweepEnd.setValue(effect.sweepEndHz, juce::dontSendNotification);
    sweepSeconds.setValue(effect.sweepSeconds, juce::dontSendNotification);
}

void GeneratorWindow::updateVisibility() {
    const bool tone = effect.waveform == GeneratorWaveform::Sine;
    const bool sweep = effect.waveform == GeneratorWaveform::LogSweep;
    frequency.setVisible(tone);
    frequencyLabel.setVisible(tone);
    for (auto* c : std::initializer_list<juce::Component*>{&sweepStart, &sweepEnd, &sweepSeconds,
                                                           &sweepStartLabel, &sweepEndLabel,
                                                           &sweepSecondsLabel})
        c->setVisible(sweep);
    resized();
}

void GeneratorWindow::setEffect(const GeneratorEffect& newEffect) {
    effect = newEffect;
    syncControls();
    updateVisibility();
    presetSelector.refresh();
}

void GeneratorWindow::setBypassed(bool b) {
    effect.bypassed = b;
    enableButton.setToggleState(!b, juce::dontSendNotification);
}

void GeneratorWindow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawWindowHeader(
        g, getLocalBounds().reduced(theme::ui::kEffectPad).removeFromTop(theme::ui::kEffectHeaderH));
    theme::ui::drawDeck(g, *this, { &level, &frequency, &sweepStart, &sweepEnd, &sweepSeconds });
}

void GeneratorWindow::lookAndFeelChanged() {
    juce::DocumentWindow::lookAndFeelChanged();
    setBackgroundColour(theme::bg());
    theme::ui::styleTitleLabel(modeLabel);
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(presetSelector);
    theme::ui::styleButton(muteButton);
    theme::ui::styleButton(addButton);
    theme::ui::styleCombo(waveformCombo);
    for (auto* label : {&levelLabel, &frequencyLabel, &sweepStartLabel, &sweepEndLabel,
                        &sweepSecondsLabel, &hintLabel})
        label->setColour(juce::Label::textColourId, theme::dim());
    repaint();
}

void GeneratorWindow::resized() {
    auto* installedContent = getContentComponent();
    if (installedContent == nullptr) return;
    installedContent->setBounds(getLocalBounds());
    auto area = installedContent->getLocalBounds().reduced(theme::ui::kEffectPad);
    const auto header = theme::ui::layoutEffectHeader(area.removeFromTop(theme::ui::kEffectHeaderH));
    modeLabel.setBounds(header.title.reduced(12, 0));
    presetSelector.setBounds(header.preset);
    enableButton.setBounds(header.enable);
    area.removeFromTop(theme::ui::kEffectGap);
    auto toggles = area.removeFromTop(28);
    muteButton.setBounds(toggles.removeFromLeft(100));
    toggles.removeFromLeft(8);
    addButton.setBounds(toggles.removeFromLeft(130));
    toggles.removeFromLeft(8);
    waveformCombo.setBounds(toggles.removeFromLeft(140));
    area.removeFromTop(8);
    hintLabel.setBounds(area.removeFromBottom(22));
    area.removeFromBottom(theme::ui::kEffectGap);
    // The knobs sit in one deck row, the same height as every other window.
    auto controls = area.removeFromTop(theme::ui::kEffectDeckH);
    const int knobWidth = juce::jmax(90, controls.getWidth() / 5);
    auto place = [&](ValueEditSlider& slider, juce::Label& label) {
        auto slot = controls.removeFromLeft(knobWidth);
        theme::ui::placeWindowKnob(slot, label, slider);
    };
    place(level, levelLabel);
    if (effect.waveform == GeneratorWaveform::Sine) place(frequency, frequencyLabel);
    if (effect.waveform == GeneratorWaveform::LogSweep) {
        place(sweepStart, sweepStartLabel);
        place(sweepEnd, sweepEndLabel);
        place(sweepSeconds, sweepSecondsLabel);
    }
}
