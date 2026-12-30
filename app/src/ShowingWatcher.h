#pragma once

#include <JuceHeader.h>

#include <functional>

// Calls back when a component comes on screen or leaves it. visibilityChanged()
// is not enough: JUCE does not call it when a parent is hidden or shown, which
// is how the pages switch.
class ShowingWatcher final : private juce::ComponentMovementWatcher {
public:
    ShowingWatcher(juce::Component& component, std::function<void()> onChange)
        : juce::ComponentMovementWatcher(&component), changed(std::move(onChange)) {}

private:
    using juce::ComponentMovementWatcher::componentMovedOrResized;
    using juce::ComponentMovementWatcher::componentVisibilityChanged;
    void componentVisibilityChanged() override { changed(); }
    void componentMovedOrResized(bool, bool) override {}
    void componentPeerChanged() override {}

    std::function<void()> changed;
};
