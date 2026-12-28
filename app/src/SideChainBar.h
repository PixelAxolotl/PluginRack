#pragma once

#include <JuceHeader.h>

#include <cstdint>

#include "AudioEngine.h"
#include "ShowingWatcher.h"

// Compact strip above the docked plugin editor: chooses the insert's
// side-chain source (a channel, an output or a dedicated aux bus), the point
// in that strip the signal is tapped from, and its trim. The bar edits the
// focused insert in place; the engine owns the routing.
class SideChainBar final : public juce::Component, private juce::Timer {
public:
    enum class OwnerKind { Channel, Output, Bus };

    explicit SideChainBar(AudioEngine& engine);

    // The focused insert. ownerId is the channel, output or bus that holds it.
    void setTarget(AudioEngine::InsertSlot* insert, OwnerKind ownerKind, std::uint32_t ownerId);
    // Drops the insert pointer before the engine frees that insert. A stale
    // target would otherwise be dereferenced by the 20 Hz level timer.
    void clearTarget();
    // Re-reads the engine's lists and the insert's values. Call after strips or
    // buses change.
    void refresh();

    // The bar added or removed a bus: every other view shows buses too.
    std::function<void()> onBusesChanged;

    void paint(juce::Graphics& g) override;
    void resized() override;
    void lookAndFeelChanged() override;
    void timerCallback() override;

    static constexpr int kHeight = 40;

private:
    pluginrack::SideChainSource selectedSource() const;
    void rebuildSourceIds();
    void refreshValues();
    void apply();
    void addBus();
    void editBusSources();
    void updateTimerState();
    void setKeyLevelText(const juce::String& text);

    AudioEngine& audioEngine;
    AudioEngine::InsertSlot* target = nullptr;
    // The level is read by id: the timer restarts when the page returns, and
    // must not depend on the slot still being there.
    std::uint32_t targetId = 0;
    OwnerKind ownerKind = OwnerKind::Channel;
    std::uint32_t ownerId = 0;
    // Guards the onChange callbacks while the bar writes values back.
    bool updating = false;
    juce::String lastKeyText_{"Key -inf"};

    juce::Label caption;
    juce::ComboBox sourceCombo;
    juce::ComboBox sourceIdCombo;
    juce::ComboBox tapCombo;
    juce::Slider gainSlider;
    juce::TextButton addBusButton{"+ Bus"};
    juce::TextButton sourcesButton{"Sources"};
    juce::Label keyLevel;
    ShowingWatcher showingWatcher{*this, [this] { updateTimerState(); }};
};
