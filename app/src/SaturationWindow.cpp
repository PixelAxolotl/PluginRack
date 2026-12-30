#include "SaturationWindow.h"

#include <algorithm>
#include <cmath>

void SaturationWindow::setupKnob(ValueEditSlider& slider, juce::Label& label,
                                 const juce::String& name, double min, double max, double step,
                                 double value, double defaultValue, float pluginrack::SaturationEffect::*field,
                                 const juce::String& suffix, double scale) {
    content.addAndMakeVisible(slider);
    content.addAndMakeVisible(label);
    slider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    slider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 68, 18);
    slider.setRange(min, max, step);
    slider.setTextValueSuffix(suffix);
    slider.setDoubleClickReturnValue(true, defaultValue);
    slider.setColour(juce::Slider::rotarySliderFillColourId, theme::cyan());
    slider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
    slider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    slider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    slider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    slider.setValue(value, juce::dontSendNotification);
    slider.onValueChange = [this, &slider, field, scale] {
        effect.*field = static_cast<float>(slider.getValue() / scale);
        graph.showSaturation(effect);
        if (apply) apply(effect, false);
    };

    label.setText(name, juce::dontSendNotification);
    label.setJustificationType(juce::Justification::centred);
    label.setFont(juce::Font(juce::FontOptions(11.0f)));
    label.setColour(juce::Label::textColourId, theme::dim());
}

SaturationWindow::SaturationWindow(const juce::String& title, const pluginrack::SaturationEffect& initialEffect,
                                    ApplyCallback applyCallback)
    : juce::DocumentWindow(title, theme::strip(), juce::DocumentWindow::allButtons),
      effect(initialEffect), apply(std::move(applyCallback)) {
    setResizable(false, false);
    setContentOwned(&content, false);
    setUsingNativeTitleBar(true);
    theme::ui::placeEffectWindow(*this, kWidth, kHeight);

    content.addAndMakeVisible(graph);
    graph.showSaturation(effect);
    theme::ui::styleTitleLabel(modeLabel);
    content.addAndMakeVisible(modeLabel);
    content.addAndMakeVisible(enableButton);
    enableButton.setClickingTogglesState(true);
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    theme::ui::styleButton(enableButton);
    enableButton.onClick = [this] {
        effect.bypassed = !enableButton.getToggleState();
        graph.showSaturation(effect);
        if (apply) apply(effect, true);
    };

    content.addAndMakeVisible(presetSelector);
    presetSelector.bind(effect, [this] {
        syncControls();
        graph.showSaturation(effect);
        if (apply) apply(effect, false);
    });
    theme::ui::styleCombo(curveCombo);
    curveCombo.addItem("Soft Clip", 1);
    curveCombo.addItem("Tube", 2);
    curveCombo.addItem("Tape", 3);
    {
        int selected = 1;
        if (effect.curve == pluginrack::SaturationCurve::SoftClip) selected = 1;
        if (effect.curve == pluginrack::SaturationCurve::Tube) selected = 2;
        if (effect.curve == pluginrack::SaturationCurve::Tape) selected = 3;
        curveCombo.setSelectedId(selected, juce::dontSendNotification);
    }
    content.addAndMakeVisible(curveCombo);
    curveCombo.onChange = [this] {
        static constexpr pluginrack::SaturationCurve kValues[] = {pluginrack::SaturationCurve::SoftClip, pluginrack::SaturationCurve::Tube, pluginrack::SaturationCurve::Tape};
        const int index = curveCombo.getSelectedId() - 1;
        if (index < 0 || index >= 3) return;
        effect.curve = kValues[index];
        graph.showSaturation(effect);
        if (apply) apply(effect, false);
    };
    content.addAndMakeVisible(curveLabel);
    curveLabel.setJustificationType(juce::Justification::centredRight);
    curveLabel.setFont(juce::Font(juce::FontOptions(11.0f)));
    curveLabel.setColour(juce::Label::textColourId, theme::dim());

    theme::ui::styleCombo(oversamplingCombo);
    oversamplingCombo.addItem("Off", 1);
    oversamplingCombo.addItem("2x", 2);
    oversamplingCombo.addItem("4x", 3);
    {
        int selected = 1;
        if (effect.oversampling == 1) selected = 1;
        if (effect.oversampling == 2) selected = 2;
        if (effect.oversampling == 4) selected = 3;
        oversamplingCombo.setSelectedId(selected, juce::dontSendNotification);
    }
    content.addAndMakeVisible(oversamplingCombo);
    oversamplingCombo.onChange = [this] {
        static constexpr int kValues[] = {1, 2, 4};
        const int index = oversamplingCombo.getSelectedId() - 1;
        if (index < 0 || index >= 3) return;
        effect.oversampling = kValues[index];
        graph.showSaturation(effect);
        if (apply) apply(effect, false);
    };
    content.addAndMakeVisible(oversamplingLabel);
    oversamplingLabel.setJustificationType(juce::Justification::centredRight);
    oversamplingLabel.setFont(juce::Font(juce::FontOptions(11.0f)));
    oversamplingLabel.setColour(juce::Label::textColourId, theme::dim());
    setupKnob(drive, driveLabel, "Drive", 0.0, 36.0, 0.5, effect.driveDb * 1.0, 6.0,
              &pluginrack::SaturationEffect::driveDb, " dB", 1.0);
    setupKnob(tone, toneLabel, "Tone", -100.0, 100.0, 1.0, effect.tone * 100.0, 0.0,
              &pluginrack::SaturationEffect::tone, " %", 100.0);
    setupKnob(mix, mixLabel, "Mix", 0.0, 100.0, 1.0, effect.mix * 100.0, 100.0,
              &pluginrack::SaturationEffect::mix, " %", 100.0);
    setupKnob(output, outputLabel, "Output", -24.0, 12.0, 0.5, effect.outputDb * 1.0, 0.0,
              &pluginrack::SaturationEffect::outputDb, " dB", 1.0);

    startTimerHz(30);
    setVisible(true);
}

void SaturationWindow::timerCallback() {
    // A hidden panel has nothing to draw (same guard as DynamicsWindow).
    if (!isShowing() || !pullLevels) return;
    graph.setLiveLevels(pullLevels());
}

void SaturationWindow::closeButtonPressed() {
    if (onClose) onClose();
}

void SaturationWindow::syncControls() {
    drive.setValue(effect.driveDb * 1.0, juce::dontSendNotification);
    tone.setValue(effect.tone * 100.0, juce::dontSendNotification);
    mix.setValue(effect.mix * 100.0, juce::dontSendNotification);
    output.setValue(effect.outputDb * 1.0, juce::dontSendNotification);
    curveCombo.setSelectedId(static_cast<int>(effect.curve) + 1, juce::dontSendNotification);
    oversamplingCombo.setSelectedId(effect.oversampling == 4 ? 3 : (effect.oversampling == 2 ? 2 : 1),
                                    juce::dontSendNotification);
}

void SaturationWindow::setEffect(const pluginrack::SaturationEffect& newEffect) {
    effect = newEffect;
    syncControls();
    setBypassed(effect.bypassed); // draws the graph as well
    presetSelector.refresh();
}

void SaturationWindow::setBypassed(bool b) {
    effect.bypassed = b;
    graph.showSaturation(effect);
    enableButton.setToggleState(!b, juce::dontSendNotification);
}

void SaturationWindow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawWindowHeader(
        g, getLocalBounds().reduced(theme::ui::kEffectPad)
               .removeFromTop(theme::ui::kEffectHeaderH));
    theme::ui::drawDeck(g, *this, { &drive, &tone, &mix, &output }, &graph);
}

void SaturationWindow::lookAndFeelChanged() {
    juce::DocumentWindow::lookAndFeelChanged();
    setBackgroundColour(theme::bg());
    theme::ui::styleTitleLabel(modeLabel);
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(presetSelector);
    theme::ui::styleCombo(curveCombo);
    theme::ui::styleCombo(oversamplingCombo);
    for (auto* label : { &driveLabel, &toneLabel, &mixLabel, &outputLabel, &curveLabel, &oversamplingLabel })
        label->setColour(juce::Label::textColourId, theme::dim());
    for (auto* slider : { &drive, &tone, &mix, &output }) {
        slider->setColour(juce::Slider::rotarySliderFillColourId, theme::cyan());
        slider->setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
        slider->setColour(juce::Slider::textBoxTextColourId, theme::text());
        slider->setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
        slider->setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    }
    content.repaint();
    graph.repaint();
    repaint();
}

void SaturationWindow::resized() {
    auto* installedContent = getContentComponent();
    if (installedContent == nullptr) return;
    installedContent->setBounds(getLocalBounds());

    auto area = installedContent->getLocalBounds().reduced(theme::ui::kEffectPad);
    const auto header = theme::ui::layoutEffectHeader(area.removeFromTop(theme::ui::kEffectHeaderH));
    modeLabel.setBounds(header.title.reduced(12, 0));
    presetSelector.setBounds(header.preset);
    enableButton.setBounds(header.enable);

    area.removeFromTop(10);
    auto topRow = area.removeFromTop(28);
    curveLabel.setBounds(topRow.removeFromLeft(96));
    topRow.removeFromLeft(4);
    curveCombo.setBounds(topRow.removeFromLeft(110));
    topRow.removeFromLeft(12);
    oversamplingLabel.setBounds(topRow.removeFromLeft(96));
    topRow.removeFromLeft(4);
    oversamplingCombo.setBounds(topRow.removeFromLeft(110));
    topRow.removeFromLeft(12);

    area.removeFromTop(10);
    graph.setBounds(area.removeFromTop(kGraphHeight));
    area.removeFromTop(8);
    const int knobCount = 4;
    const int cellWidth = area.getWidth() / knobCount;
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            driveLabel, drive);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            toneLabel, tone);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            mixLabel, mix);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            outputLabel, output);
    }
}
