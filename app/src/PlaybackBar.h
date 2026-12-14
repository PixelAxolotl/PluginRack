#pragma once

// UNCOMPILED: written without a Windows toolchain; mirrors MiniButton/LevelMeter style.

#include <JuceHeader.h>

#include <functional>

#include "Theme.h"

/** Thin position bar for a recorded-track source: shows elapsed / total and
    seeks when clicked or dragged. Purely a view; the engine owns the transport. */
class PlaybackBar final : public juce::Component, public juce::SettableTooltipClient {
public:
    PlaybackBar() {
        setMouseCursor(juce::MouseCursor::PointingHandCursor);
        setTooltip("Playback position - click or drag to seek");
    }

    // `fraction` in [0, 1]; `positionSeconds`/`lengthSeconds` feed the readout.
    void setPosition(double fraction, double positionSeconds, double lengthSeconds) {
        const double clamped = juce::jlimit(0.0, 1.0, fraction);
        if (dragging) return; // the user's hand wins while seeking
        if (clamped == progress && positionSeconds == position && lengthSeconds == length) return;
        progress = clamped;
        position = positionSeconds;
        length = lengthSeconds;
        repaint();
    }
    void setActive(bool isActive) {
        if (active == isActive) return;
        active = isActive;
        repaint();
    }
    // Called with the target fraction on click and on each drag step.
    std::function<void(double)> onSeek;

    void paint(juce::Graphics& g) override {
        auto r = getLocalBounds().toFloat().reduced(0.5f);
        g.setColour(theme::control());
        g.fillRoundedRectangle(r, 3.0f);
        if (active) {
            g.setColour(theme::cyan().withAlpha(0.45f));
            g.fillRoundedRectangle(r.withWidth(static_cast<float>(progress) * r.getWidth()), 3.0f);
        }
        g.setColour(theme::border());
        g.drawRoundedRectangle(r, 3.0f, 1.0f);
        g.setColour(active ? theme::text() : theme::dim());
        g.setFont(theme::ui::captionFont());
        g.drawText(format(position) + " / " + format(length), getLocalBounds(),
                   juce::Justification::centred);
    }

    void mouseDown(const juce::MouseEvent& e) override {
        if (!active) return;
        dragging = true;
        seekTo(e);
    }
    void mouseDrag(const juce::MouseEvent& e) override {
        if (dragging) seekTo(e);
    }
    void mouseUp(const juce::MouseEvent&) override { dragging = false; }

private:
    static juce::String format(double seconds) {
        const int total = static_cast<int>(juce::jmax(0.0, seconds));
        return juce::String::formatted("%d:%02d", total / 60, total % 60);
    }
    void seekTo(const juce::MouseEvent& e) {
        const double fraction =
            juce::jlimit(0.0, 1.0, static_cast<double>(e.x) / juce::jmax(1, getWidth()));
        progress = fraction;
        position = fraction * length;
        repaint();
        if (onSeek) onSeek(fraction);
    }

    double progress = 0.0;
    double position = 0.0;
    double length = 0.0;
    bool active = false;
    bool dragging = false;
};
