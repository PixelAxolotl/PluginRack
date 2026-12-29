#include "ReverbWindow.h"

#include <algorithm>
#include <cmath>

void ReverbWindow::setupKnob(ValueEditSlider& slider, juce::Label& label,
                             const juce::String& name, double min, double max, double step,
                             double value, double defaultValue, float pluginrack::ReverbEffect::*field,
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
        graph.showReverb(effect);
        if (apply) apply(effect, false);
    };

    label.setText(name, juce::dontSendNotification);
    label.setJustificationType(juce::Justification::centred);
    label.setFont(juce::Font(juce::FontOptions(11.0f)));
    label.setColour(juce::Label::textColourId, theme::dim());
}

ReverbWindow::ReverbWindow(const juce::String& title, const pluginrack::ReverbEffect& initialEffect,
                            ApplyCallback applyCallback)
    : juce::DocumentWindow(title, theme::strip(), juce::DocumentWindow::allButtons),
      effect(initialEffect), apply(std::move(applyCallback)) {
    setResizable(false, false);
    setContentOwned(&content, false);
    setUsingNativeTitleBar(true);
    theme::ui::placeEffectWindow(*this, kWidth, kHeight);

    content.addAndMakeVisible(graph);
    graph.showReverb(effect);
    theme::ui::styleTitleLabel(modeLabel);
    content.addAndMakeVisible(modeLabel);
    content.addAndMakeVisible(enableButton);
    enableButton.setClickingTogglesState(true);
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    theme::ui::styleButton(enableButton);
    enableButton.onClick = [this] {
        effect.bypassed = !enableButton.getToggleState();
        graph.showReverb(effect);
        if (apply) apply(effect, true);
    };
    content.addAndMakeVisible(presetSelector);
    presetSelector.bind(effect, [this] {
        syncControls();
        graph.showReverb(effect);
        if (apply) apply(effect, false);
    });
    setupKnob(size, sizeLabel, "Size", 0.0, 100.0, 1.0, effect.size * 100.0, 50.0,
              &pluginrack::ReverbEffect::size, " %", 100.0);
    setupKnob(damping, dampingLabel, "Damping", 0.0, 100.0, 1.0, effect.damping * 100.0, 50.0,
              &pluginrack::ReverbEffect::damping, " %", 100.0);
    setupKnob(preDelay, preDelayLabel, "Pre-delay", 0.0, 200.0, 1.0, effect.preDelayMs * 1.0, 10.0,
              &pluginrack::ReverbEffect::preDelayMs, " ms", 1.0);
    setupKnob(width, widthLabel, "Width", 0.0, 100.0, 1.0, effect.width * 100.0, 100.0,
              &pluginrack::ReverbEffect::width, " %", 100.0);
    setupKnob(mix, mixLabel, "Mix", 0.0, 100.0, 1.0, effect.mix * 100.0, 25.0,
              &pluginrack::ReverbEffect::mix, " %", 100.0);

    setVisible(true);
}

void ReverbWindow::closeButtonPressed() {
    if (onClose) onClose();
}

void ReverbWindow::syncControls() {
    size.setValue(effect.size * 100.0, juce::dontSendNotification);
    damping.setValue(effect.damping * 100.0, juce::dontSendNotification);
    preDelay.setValue(effect.preDelayMs * 1.0, juce::dontSendNotification);
    width.setValue(effect.width * 100.0, juce::dontSendNotification);
    mix.setValue(effect.mix * 100.0, juce::dontSendNotification);
}

void ReverbWindow::setEffect(const pluginrack::ReverbEffect& newEffect) {
    effect = newEffect;
    syncControls();
    setBypassed(effect.bypassed); // draws the graph as well
    presetSelector.refresh();
}

void ReverbWindow::setBypassed(bool b) {
    effect.bypassed = b;
    graph.showReverb(effect);
    enableButton.setToggleState(!b, juce::dontSendNotification);
}

void ReverbWindow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawWindowHeader(
        g, getLocalBounds().reduced(theme::ui::kEffectPad)
               .removeFromTop(theme::ui::kEffectHeaderH));
    theme::ui::drawDeck(g, *this, { &size, &damping, &preDelay, &width, &mix }, &graph);
}

void ReverbWindow::lookAndFeelChanged() {
    juce::DocumentWindow::lookAndFeelChanged();
    setBackgroundColour(theme::bg());
    theme::ui::styleTitleLabel(modeLabel);
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(presetSelector);
    for (auto* label : { &sizeLabel, &dampingLabel, &preDelayLabel, &widthLabel, &mixLabel })
        label->setColour(juce::Label::textColourId, theme::dim());
    for (auto* slider : { &size, &damping, &preDelay, &width, &mix }) {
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

void ReverbWindow::resized() {
    auto* installedContent = getContentComponent();
    if (installedContent == nullptr) return;
    installedContent->setBounds(getLocalBounds());

    auto area = installedContent->getLocalBounds().reduced(theme::ui::kEffectPad);
    const auto header = theme::ui::layoutEffectHeader(area.removeFromTop(theme::ui::kEffectHeaderH));
    modeLabel.setBounds(header.title.reduced(12, 0));
    presetSelector.setBounds(header.preset);
    enableButton.setBounds(header.enable);

    area.removeFromTop(10);
    graph.setBounds(area.removeFromTop(kGraphHeight));
    area.removeFromTop(8);
    const int knobCount = 5;
    const int cellWidth = area.getWidth() / knobCount;
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            sizeLabel, size);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            dampingLabel, damping);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            preDelayLabel, preDelay);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            widthLabel, width);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            mixLabel, mix);
    }
}
