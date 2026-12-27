#pragma once

#include <JuceHeader.h>

#include <functional>

#include "Theme.h"

/** Small square console button used inside insert slots. */
class MiniButton final : public juce::Component, public juce::SettableTooltipClient {
public:
    explicit MiniButton(juce::String text) : label(std::move(text)) {
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
        setWantsKeyboardFocus(true);
        // Focus by Tab only. After a click the slot may already show another
        // plugin, and a stray space bar must not press its button.
        setMouseClickGrabsKeyboardFocus(false);
    }

    void setToggleState(bool state) {
        if (on == state) return;
        on = state;
        repaint();
    }
    bool getToggleState() const { return on; }
    void setLabel(juce::String newLabel) {
        if (label == newLabel) return;
        label = std::move(newLabel);
        repaint();
    }
    void setClickAction(std::function<void()> action) { clickAction = std::move(action); }
    // Strip convention (EqButton): the left button toggles, the right button
    // opens the effect's editor.
    std::function<void()> onRightClick;
    void setEnabledState(bool state) {
        if (active == state) return;
        active = state;
        repaint();
    }
    void setFontSize(float size) {
        if (fontSize == size) return;
        fontSize = size;
        repaint();
    }

    void paint(juce::Graphics& g) override {
        auto r = getLocalBounds().toFloat().reduced(0.5f);
        juce::Colour face = on ? theme::violet() : theme::control();
        if (!active) face = face.withAlpha(0.35f);
        else if (hovered) face = theme::hover(face, 0.1f);
        if (pressed && active) face = theme::pressed(face, 0.12f);

        g.setColour(face);
        g.fillRoundedRectangle(r, 3.0f);
        g.setColour(active ? theme::border() : theme::border().withAlpha(0.4f));
        g.drawRoundedRectangle(r, 3.0f, 1.0f);

        if (hasKeyboardFocus(true)) {
            g.setColour(theme::cyan());
            g.drawRoundedRectangle(r.reduced(1.0f), 3.0f, 1.0f);
        }

        juce::Colour textColour = theme::text();
        if (on) textColour = theme::onAccent(face);
        if (!active) textColour = theme::dim().withAlpha(0.5f);
        g.setColour(textColour);
        g.setFont(juce::Font(juce::FontOptions(fontSize, juce::Font::bold)));
        g.drawText(label, getLocalBounds(), juce::Justification::centred);
    }

    void mouseEnter(const juce::MouseEvent&) override { hovered = true; repaint(); }
    void mouseExit(const juce::MouseEvent&) override { hovered = false; pressed = false; repaint(); }
    // Acts on release inside the button, like every other button: a press on
    // the wrong one (the remove cross included) can still be dragged off.
    void mouseUp(const juce::MouseEvent& e) override {
        const bool fire = pressed && active && getLocalBounds().contains(e.getPosition());
        pressed = false;
        repaint();
        if (fire) trigger();
    }
    // The button takes keyboard focus and draws a focus ring, so it has to
    // answer the keys too.
    bool keyPressed(const juce::KeyPress& key) override {
        if (!active || (key != juce::KeyPress::spaceKey && key != juce::KeyPress::returnKey))
            return false;
        trigger();
        return true;
    }

    void mouseDown(const juce::MouseEvent& e) override {
        if (!active) return;
        if (e.mods.isPopupMenu()) {
            if (onRightClick) onRightClick();
            return;
        }
        pressed = true;
        repaint();
    }

private:
    void trigger() {
        // Copied: the action may delete this button or replace the action.
        if (const auto action = clickAction) action();
    }

    juce::String label;
    std::function<void()> clickAction;
    float fontSize = 10.0f;
    bool on = false;
    bool active = true;
    bool hovered = false;
    bool pressed = false;
};
