#include "DelayWindow.h"

#include <algorithm>
#include <cmath>

void DelayWindow::setupKnob(ValueEditSlider& slider, juce::Label& label,
                            const juce::String& name, double min, double max, double step,
                            double value, double defaultValue, float pluginrack::DelayEffect::*field,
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
        graph.showDelay(effect);
        if (apply) apply(effect, false);
    };

    label.setText(name, juce::dontSendNotification);
    label.setJustificationType(juce::Justification::centred);
    label.setFont(juce::Font(juce::FontOptions(11.0f)));
    label.setColour(juce::Label::textColourId, theme::dim());
}

DelayWindow::DelayWindow(const juce::String& title, const pluginrack::DelayEffect& initialEffect,
                          ApplyCallback applyCallback)
    : juce::DocumentWindow(title, theme::strip(), juce::DocumentWindow::allButtons),
      effect(initialEffect), apply(std::move(applyCallback)) {
    setResizable(false, false);
    setContentOwned(&content, false);
    setUsingNativeTitleBar(true);
    theme::ui::placeEffectWindow(*this, kWidth, kHeight);

    content.addAndMakeVisible(graph);
    graph.showDelay(effect);
    theme::ui::styleTitleLabel(modeLabel);
    content.addAndMakeVisible(modeLabel);
    content.addAndMakeVisible(enableButton);
    enableButton.setClickingTogglesState(true);
    enableButton.setToggleState(!effect.bypassed, juce::dontSendNotification);
    theme::ui::styleButton(enableButton);
    enableButton.onClick = [this] {
        effect.bypassed = !enableButton.getToggleState();
        graph.showDelay(effect);
        if (apply) apply(effect, true);
    };

    content.addAndMakeVisible(pingPongButton);
    pingPongButton.setClickingTogglesState(true);
    pingPongButton.setToggleState(effect.pingPong, juce::dontSendNotification);
    theme::ui::styleButton(pingPongButton);
    pingPongButton.onClick = [this] {
        effect.pingPong = pingPongButton.getToggleState();
        graph.showDelay(effect);
        if (apply) apply(effect, false);
    };
    content.addAndMakeVisible(presetSelector);
    presetSelector.bind(effect, [this] {
        syncControls();
        graph.showDelay(effect);
        if (apply) apply(effect, false);
    });
    setupKnob(time, timeLabel, "Time", 1.0, 2000.0, 1.0, effect.timeMs * 1.0, 350.0,
              &pluginrack::DelayEffect::timeMs, " ms", 1.0);
    setupKnob(feedback, feedbackLabel, "Feedback", 0.0, 95.0, 1.0, effect.feedback * 100.0, 35.0,
              &pluginrack::DelayEffect::feedback, " %", 100.0);
    setupKnob(lowCut, lowCutLabel, "Low Cut", 20.0, 2000.0, 1.0, effect.lowCutHz * 1.0, 20.0,
              &pluginrack::DelayEffect::lowCutHz, " Hz", 1.0);
    setupKnob(highCut, highCutLabel, "High Cut", 500.0, 20000.0, 10.0, effect.highCutHz * 1.0, 20000.0,
              &pluginrack::DelayEffect::highCutHz, " Hz", 1.0);
    setupKnob(mix, mixLabel, "Mix", 0.0, 100.0, 1.0, effect.mix * 100.0, 30.0,
              &pluginrack::DelayEffect::mix, " %", 100.0);

    setVisible(true);
}

void DelayWindow::closeButtonPressed() {
    if (onClose) onClose();
}

void DelayWindow::syncControls() {
    time.setValue(effect.timeMs * 1.0, juce::dontSendNotification);
    feedback.setValue(effect.feedback * 100.0, juce::dontSendNotification);
    lowCut.setValue(effect.lowCutHz * 1.0, juce::dontSendNotification);
    highCut.setValue(effect.highCutHz * 1.0, juce::dontSendNotification);
    mix.setValue(effect.mix * 100.0, juce::dontSendNotification);
    pingPongButton.setToggleState(effect.pingPong, juce::dontSendNotification);
}

void DelayWindow::setEffect(const pluginrack::DelayEffect& newEffect) {
    effect = newEffect;
    syncControls();
    setBypassed(effect.bypassed); // draws the graph as well
    presetSelector.refresh();
}

void DelayWindow::setBypassed(bool b) {
    effect.bypassed = b;
    graph.showDelay(effect);
    enableButton.setToggleState(!b, juce::dontSendNotification);
}

void DelayWindow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawWindowHeader(
        g, getLocalBounds().reduced(theme::ui::kEffectPad)
               .removeFromTop(theme::ui::kEffectHeaderH));
    theme::ui::drawDeck(g, *this, { &time, &feedback, &lowCut, &highCut, &mix }, &graph);
}

void DelayWindow::lookAndFeelChanged() {
    juce::DocumentWindow::lookAndFeelChanged();
    setBackgroundColour(theme::bg());
    theme::ui::styleTitleLabel(modeLabel);
    theme::ui::styleButton(enableButton);
    theme::ui::styleButton(presetSelector);
    theme::ui::styleButton(pingPongButton);
    for (auto* label : { &timeLabel, &feedbackLabel, &lowCutLabel, &highCutLabel, &mixLabel })
        label->setColour(juce::Label::textColourId, theme::dim());
    for (auto* slider : { &time, &feedback, &lowCut, &highCut, &mix }) {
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

void DelayWindow::resized() {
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
    pingPongButton.setBounds(topRow.removeFromLeft(110));
    topRow.removeFromLeft(8);

    area.removeFromTop(10);
    graph.setBounds(area.removeFromTop(kGraphHeight));
    area.removeFromTop(8);
    const int knobCount = 5;
    const int cellWidth = area.getWidth() / knobCount;
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            timeLabel, time);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            feedbackLabel, feedback);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            lowCutLabel, lowCut);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            highCutLabel, highCut);
    }
    {
        auto cell = area.removeFromLeft(cellWidth);
        theme::ui::placeWindowKnob(
            cell.withSizeKeepingCentre(juce::jmin(150, cell.getWidth()), juce::jmin(150, cell.getHeight())),
            mixLabel, mix);
    }
}
