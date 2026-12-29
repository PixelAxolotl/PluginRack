#include "PresetSelector.h"
#include "DialogOwner.h"

#include "AppPaths.h"
#include "Theme.h"

#include <algorithm>

namespace {
constexpr int kFactoryBase = 1000;
constexpr int kUserBase = 2000;
constexpr int kSaveId = 3000;
constexpr int kDeleteBase = 4000;
constexpr int kRefreshMs = 300;
} // namespace

PresetSelector::PresetSelector() : juce::TextButton("Custom") {
    theme::ui::styleButton(*this);
    setTooltip("Presets: pick a built-in or saved preset, or save the current settings");
    onClick = [this] { showMenu(); };
    // Runs all the time: visibilityChanged() is not called when the window
    // around the button appears, and that is how every effect window opens.
    startTimer(kRefreshMs);
}

juce::File PresetSelector::folderFor(pluginrack::PresetKind presetKind) {
    return appPaths::file("presets/" + juce::String(pluginrack::presetKindKey(presetKind)));
}

void PresetSelector::setKind(pluginrack::PresetKind newKind) {
    kind = newKind;
    reloadUserPresets();
    refresh();
}

void PresetSelector::lookAndFeelChanged() {
    juce::TextButton::lookAndFeelChanged();
    theme::ui::styleButton(*this);
}

void PresetSelector::visibilityChanged() {
    if (isShowing()) refresh();
}

void PresetSelector::timerCallback() {
    if (isShowing()) refresh();
}

juce::String PresetSelector::currentName() const {
    if (!getValues) return "Custom";
    const auto values = getValues();
    if (const auto factory = pluginrack::matchFactoryPreset(kind, values))
        return juce::String(*factory);
    for (const auto& preset : userPresets)
        if (pluginrack::presetValuesMatch(preset.values, values)) return juce::String(preset.name);
    return "Custom";
}

void PresetSelector::refresh() {
    const juce::String name = currentName();
    if (name == shownName) return;
    shownName = name;
    setButtonText(shownName);
}

void PresetSelector::reloadUserPresets() {
    userPresets.clear();
    const auto folder = folderFor(kind);
    if (!folder.isDirectory()) return;
    auto files = folder.findChildFiles(juce::File::findFiles, false, "*.json");
    files.sort();
    for (const auto& file : files) {
        if (file.getSize() > static_cast<juce::int64>(pluginrack::kMaxPresetFileBytes)) continue;
        const auto parsed = pluginrack::parseUserPreset(file.loadFileAsString().toStdString(), kind);
        if (!parsed.preset) continue;
        // A name a built-in already uses would be unreachable in the menu.
        if (pluginrack::isFactoryPresetName(kind, parsed.preset->name)) continue;
        userPresets.push_back(*parsed.preset);
    }
    std::sort(userPresets.begin(), userPresets.end(), [](const auto& a, const auto& b) {
        return juce::String(a.name).compareIgnoreCase(juce::String(b.name)) < 0;
    });
}

void PresetSelector::showMenu() {
    reloadUserPresets();
    const juce::String active = currentName();

    juce::PopupMenu menu;
    menu.addSectionHeader("Factory presets");
    const auto& factory = pluginrack::factoryPresets(kind);
    for (std::size_t i = 0; i < factory.size(); ++i) {
        const juce::String name(factory[i].name);
        menu.addItem(kFactoryBase + static_cast<int>(i), name, true, name == active);
    }
    if (!userPresets.empty()) {
        menu.addSeparator();
        menu.addSectionHeader("My presets");
        for (std::size_t i = 0; i < userPresets.size(); ++i) {
            const juce::String name(userPresets[i].name);
            menu.addItem(kUserBase + static_cast<int>(i), name, true, name == active);
        }
    }
    menu.addSeparator();
    menu.addItem(kSaveId, "Save current as preset...", static_cast<bool>(getValues), false);
    if (!userPresets.empty()) {
        juce::PopupMenu remove;
        for (std::size_t i = 0; i < userPresets.size(); ++i)
            remove.addItem(kDeleteBase + static_cast<int>(i), juce::String(userPresets[i].name));
        menu.addSubMenu("Delete preset", remove);
    }

    juce::Component::SafePointer<PresetSelector> safe(this);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this).withMinimumWidth(getWidth()),
                       [safe](int result) {
                           if (safe != nullptr && result != 0) safe->handleChoice(result);
                       });
}

void PresetSelector::handleChoice(int itemId) {
    if (itemId == kSaveId) {
        promptSave();
    } else if (itemId >= kDeleteBase) {
        confirmDelete(itemId - kDeleteBase);
    } else if (itemId >= kUserBase) {
        const auto index = static_cast<std::size_t>(itemId - kUserBase);
        if (index < userPresets.size())
            applyPreset(userPresets[index].values, juce::String(userPresets[index].name));
    } else if (itemId >= kFactoryBase) {
        const auto& factory = pluginrack::factoryPresets(kind);
        const auto index = static_cast<std::size_t>(itemId - kFactoryBase);
        if (index < factory.size()) applyPreset(factory[index].values, juce::String(factory[index].name));
    }
}

void PresetSelector::applyPreset(const pluginrack::PresetValues& values, const juce::String& name) {
    if (!applyValues || !applyValues(values)) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack",
                                               "The preset \"" + name + "\" could not be applied.");
        return;
    }
    refresh();
}

void PresetSelector::promptSave() {
    if (!getValues) return;
    auto* window = new juce::AlertWindow("Save preset", "Name for this preset:",
                                         juce::MessageBoxIconType::NoIcon);
    window->addTextEditor("name", "", "");
    window->addButton("Save", 1, juce::KeyPress(juce::KeyPress::returnKey));
    window->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    juce::Component::SafePointer<PresetSelector> safe(this);
    dialogs::attachToAppWindow(*window);
    window->enterModalState(
        true,
        juce::ModalCallbackFunction::create([safe, window](int result) {
            if (result != 1 || safe == nullptr) return;
            safe->saveAs(window->getTextEditorContents("name"));
        }),
        true);
}

void PresetSelector::saveAs(const juce::String& rawName) {
    const auto name = pluginrack::normalizePresetName(rawName.toStdString());
    if (!name) {
        juce::AlertWindow::showMessageBoxAsync(
            juce::MessageBoxIconType::WarningIcon, "PluginRack",
            "Preset names must be 1 to " + juce::String(static_cast<int>(pluginrack::kMaxPresetNameBytes))
                + " bytes.");
        return;
    }
    if (pluginrack::isFactoryPresetName(kind, *name)) {
        juce::AlertWindow::showMessageBoxAsync(
            juce::MessageBoxIconType::WarningIcon, "PluginRack",
            "\"" + juce::String(*name) + "\" is a built-in preset name. Pick another name.");
        return;
    }

    pluginrack::UserPreset preset;
    preset.kind = kind;
    preset.name = *name;
    preset.values = getValues();
    const auto folder = folderFor(kind);
    const auto file = folder.getChildFile(juce::String(pluginrack::userPresetFileStem(*name)) + ".json");
    const auto json = juce::String(pluginrack::serializeUserPreset(preset));

    const auto write = [safe = juce::Component::SafePointer<PresetSelector>(this), folder, file, json] {
        if (safe == nullptr) return;
        if (!folder.createDirectory().wasOk() || !file.replaceWithText(json)) {
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack",
                                                   "The preset could not be saved to " + file.getFullPathName());
            return;
        }
        safe->reloadUserPresets();
        safe->refresh();
    };

    if (!file.existsAsFile()) {
        write();
        return;
    }
    juce::AlertWindow::showOkCancelBox(
        juce::MessageBoxIconType::QuestionIcon, "PluginRack",
        "A preset named \"" + juce::String(*name) + "\" already exists. Replace it?", "Replace", "Cancel",
        nullptr, juce::ModalCallbackFunction::create([write](int result) {
            if (result == 1) write();
        }));
}

void PresetSelector::confirmDelete(int userIndex) {
    if (userIndex < 0 || static_cast<std::size_t>(userIndex) >= userPresets.size()) return;
    const juce::String name(userPresets[static_cast<std::size_t>(userIndex)].name);
    const auto file = folderFor(kind).getChildFile(
        juce::String(pluginrack::userPresetFileStem(name.toStdString())) + ".json");
    juce::Component::SafePointer<PresetSelector> safe(this);
    juce::AlertWindow::showOkCancelBox(
        juce::MessageBoxIconType::QuestionIcon, "PluginRack", "Delete the preset \"" + name + "\"?",
        "Delete", "Cancel", nullptr, juce::ModalCallbackFunction::create([safe, file](int result) {
            if (result != 1 || safe == nullptr) return;
            file.deleteFile();
            safe->reloadUserPresets();
            safe->refresh();
        }));
}
