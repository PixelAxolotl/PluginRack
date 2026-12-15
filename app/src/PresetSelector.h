#pragma once

#include <JuceHeader.h>

#include <pluginrack/EffectPresets.h>
#include <pluginrack/UserPresets.h>

#include <functional>
#include <vector>

// The preset menu in an effect window's header (the slot between the title and
// Enable). It lists the built-in presets and the user's saved ones, applies the
// pick through the window's own parameter-change path, and shows the name of
// the preset the current settings equal exactly ("Custom" otherwise).
//
// A window binds it to its effect struct once:
//   presetSelector.bind(effect, [this] { syncControls(); apply(effect, false); });
// The callback runs after the preset's values are written into `effect`, so it
// is exactly what a knob move does: refresh the controls, then hand the whole
// struct to the owner. The selector never touches id or bypass state.
//
// User presets are JSON files under <app data>/presets/<effect kind>/, one per
// name (see UserPresets.h for the format and its validation).
// UNCOMPILED: written on Linux without JUCE.
class PresetSelector final : public juce::TextButton, private juce::Timer {
public:
    PresetSelector();
    ~PresetSelector() override = default;

    // Current parameters and a writer; bind() fills both for a struct member.
    std::function<pluginrack::PresetValues()> getValues;
    // Returns false when the values do not apply (nothing is changed then).
    std::function<bool(const pluginrack::PresetValues&)> applyValues;

    template <typename Effect>
    void bind(Effect& effect, std::function<void()> changed) {
        setKind(pluginrack::presetKindOf(effect));
        getValues = [&effect] { return pluginrack::presetValues(effect); };
        applyValues = [&effect, changed = std::move(changed)](const pluginrack::PresetValues& values) {
            if (!pluginrack::applyPresetValues(values, effect)) return false;
            if (changed) changed();
            return true;
        };
        refresh();
    }

    void setKind(pluginrack::PresetKind newKind);
    // Re-reads the settings and updates the shown name. Cheap; also runs on a
    // slow timer while visible, so knob edits flip the label to "Custom"
    // without every control having to call it.
    void refresh();
    void visibilityChanged() override;
    void lookAndFeelChanged() override;

    // The folder user presets of one kind live in.
    static juce::File folderFor(pluginrack::PresetKind kind);

private:
    void timerCallback() override;
    void showMenu();
    void handleChoice(int itemId);
    void applyPreset(const pluginrack::PresetValues& values, const juce::String& name);
    void promptSave();
    void saveAs(const juce::String& rawName);
    void confirmDelete(int userIndex);
    void reloadUserPresets();
    juce::String currentName() const;

    pluginrack::PresetKind kind = pluginrack::PresetKind::Eq;
    std::vector<pluginrack::UserPreset> userPresets;
    juce::String shownName{"Custom"};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PresetSelector)
};
