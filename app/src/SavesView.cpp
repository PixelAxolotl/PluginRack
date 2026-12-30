#include "SavesView.h"
#include "DialogOwner.h"

#include <pluginrack/SceneDocument.h>

#include "SafeMode.h"
#include "SceneBridge.h"
#include "Theme.h"

namespace {
void showSafeModeWriteBlocked() {
    juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::InfoIcon, "Safe mode",
                                           safeMode::kWriteBlockedMessage);
}
bool sessionWritesAllowed(bool saveMutationsAllowed) {
    return saveMutationsAllowed && safeMode::allowsSessionWrites();
}
} // namespace

SavesView::ExpandButton::ExpandButton()
    : juce::Button("Toggle snapshots") {
    setMouseCursor(juce::MouseCursor::PointingHandCursor);
}

void SavesView::ExpandButton::setExpanded(bool shouldBeExpanded) {
    if (expanded == shouldBeExpanded) return;
    expanded = shouldBeExpanded;
    repaint();
}

void SavesView::ExpandButton::paintButton(juce::Graphics& g, bool isMouseOver, bool isButtonDown) {
    g.setColour(isButtonDown ? theme::green() : isMouseOver ? theme::text() : theme::dim());
    const auto centre = getLocalBounds().toFloat().getCentre();
    const float half = 4.5f;
    juce::Path chevron;
    if (expanded) {
        chevron.startNewSubPath(centre.x - half, centre.y - 2.5f);
        chevron.lineTo(centre.x, centre.y + 2.5f);
        chevron.lineTo(centre.x + half, centre.y - 2.5f);
    } else {
        chevron.startNewSubPath(centre.x - 2.5f, centre.y - half);
        chevron.lineTo(centre.x + 2.5f, centre.y);
        chevron.lineTo(centre.x - 2.5f, centre.y + half);
    }
    g.strokePath(chevron, juce::PathStrokeType(1.8f));
}

SavesView::SaveRowComponent::SaveRowComponent(const juce::String& displayName, const juce::File& file,
                                              bool isDefaultIn, bool isSelectedIn, bool readOnlyIn,
                                              int sceneCount, bool expanded)
    : saveName(displayName)
    , isDefault(isDefaultIn)
    , isSelected(isSelectedIn)
    , isReadOnly(readOnlyIn)
    , hasScenes(sceneCount > 0) {
    nameLabel.setText(saveName, juce::dontSendNotification);
    nameLabel.setJustificationType(juce::Justification::centredLeft);
    nameLabel.setFont(theme::ui::itemFont());
    nameLabel.setColour(juce::Label::textColourId, isReadOnly ? theme::dim() : theme::text());
    nameLabel.setInterceptsMouseClicks(false, false);
    addAndMakeVisible(nameLabel);

    const auto modified = file.getLastModificationTime();
    juce::String meta;
    if (isReadOnly) {
        // The autosave is written on exit; its timestamp is the last session.
        meta = "Autosave - previous session";
    } else if (modified.toMilliseconds() != 0) {
        meta = "Modified " + modified.toString(true, false);
    }
    if (sceneCount == 1)
        meta += " - 1 snapshot";
    else if (sceneCount > 1)
        meta += " - " + juce::String(sceneCount) + " snapshots";
    metaLabel.setText(meta, juce::dontSendNotification);
    metaLabel.setJustificationType(juce::Justification::centredRight);
    metaLabel.setFont(theme::ui::captionFont());
    metaLabel.setColour(juce::Label::textColourId, theme::dim());
    metaLabel.setInterceptsMouseClicks(false, false);
    addAndMakeVisible(metaLabel);

    if (hasScenes) {
        expandButton.setExpanded(expanded);
        expandButton.setTooltip(expanded ? "Hide snapshots" : "Show snapshots");
        expandButton.onClick = [this] { if (onToggleExpand) onToggleExpand(); };
        addAndMakeVisible(expandButton);
    }

    defButton.setClickingTogglesState(true);
    defButton.setToggleState(isDefault, juce::dontSendNotification);
    defButton.setTooltip("Load this save at startup");
    defButton.onClick = [this] { if (onSetDefault) onSetDefault(); };
    addAndMakeVisible(defButton);

    renameButton.setTooltip("Rename this save");
    renameButton.onClick = [this] { if (onRename) onRename(); };
    addAndMakeVisible(renameButton);

    deleteButton.setTooltip("Delete this save");
    deleteButton.onClick = [this] { if (onDelete) onDelete(); };
    addAndMakeVisible(deleteButton);

    loadButton.setTooltip(isReadOnly ? "Load the previous session's autosave"
                                     : "Load this save into the live rig (replaces the current scene)");
    loadButton.onClick = [this] { if (onLoad) onLoad(); };
    addAndMakeVisible(loadButton);
    for (auto* button : {&defButton, &renameButton, &deleteButton, &loadButton})
        theme::ui::styleButton(*button);
    deleteButton.setColour(juce::TextButton::textColourOffId, theme::red());

    if (isReadOnly) {
        // The autosave file is rewritten on exit, so it can be loaded but not
        // renamed, deleted or made the startup default.
        defButton.setVisible(false);
        renameButton.setVisible(false);
        deleteButton.setVisible(false);
    }
    setWantsKeyboardFocus(true);
}

void SavesView::SaveRowComponent::lookAndFeelChanged() {
    nameLabel.setColour(juce::Label::textColourId, isReadOnly ? theme::dim() : theme::text());
    metaLabel.setColour(juce::Label::textColourId, theme::dim());
    for (auto* button : {&defButton, &renameButton, &deleteButton, &loadButton})
        theme::ui::styleButton(*button);
    deleteButton.setColour(juce::TextButton::textColourOffId, theme::red());
    repaint();
}

void SavesView::SaveRowComponent::setDefaultActive(bool isDefaultIn) {
    isDefault = isDefaultIn;
    defButton.setToggleState(isDefault, juce::dontSendNotification);
    repaint();
}

void SavesView::SaveRowComponent::setSelected(bool isSelectedIn) {
    if (isSelected == isSelectedIn) return;
    isSelected = isSelectedIn;
    repaint();
}

void SavesView::SaveRowComponent::setLoadEnabled(bool enabled) {
    loadButton.setEnabled(enabled);
}

void SavesView::SaveRowComponent::setActionsEnabled(bool enabled) {
    defButton.setEnabled(enabled);
    renameButton.setEnabled(enabled);
    deleteButton.setEnabled(enabled);
    expandButton.setEnabled(enabled);
}

void SavesView::SaveRowComponent::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kSpace3, theme::ui::kRowGap);
    if (hasScenes) {
        expandButton.setBounds(area.removeFromLeft(18).withSizeKeepingCentre(16, 16));
        area.removeFromLeft(theme::ui::kSpace1);
    }
    // Actions sit with the save they act on; the date follows that group as a
    // quiet column instead of being stranded at the far right of a wide row.
    const bool compact = area.getWidth() < 560;
    metaLabel.setVisible(!compact || isReadOnly);
    if (isReadOnly) {
        // Load only: the autosave cannot be renamed, deleted or made default.
        loadButton.setBounds(area.removeFromRight(60));
        area.removeFromRight(theme::ui::kRowGap);
        if (metaLabel.isVisible()) metaLabel.setBounds(area.removeFromRight(juce::jmin(220, area.getWidth() / 2)));
        nameLabel.setBounds(area);
        return;
    }
    const int nameW = compact ? juce::jmax(80, area.getWidth() / 2)
                              : juce::jmin(360, area.getWidth() / 3);
    nameLabel.setBounds(area.removeFromLeft(nameW));
    area.removeFromLeft(theme::ui::kSpace3);
    defButton.setBounds(area.removeFromLeft(50));
    area.removeFromLeft(theme::ui::kRowGap);
    loadButton.setBounds(area.removeFromLeft(60));
    area.removeFromLeft(theme::ui::kRowGap);
    renameButton.setBounds(area.removeFromLeft(60));
    area.removeFromLeft(theme::ui::kRowGap);
    deleteButton.setBounds(area.removeFromLeft(64));
    if (compact) return;
    area.removeFromLeft(theme::ui::kSectionGap);
    metaLabel.setBounds(area.removeFromLeft(220));
}

void SavesView::SaveRowComponent::paint(juce::Graphics& g) {
    g.fillAll(theme::panel());
    g.setColour(theme::border());
    g.drawRect(getLocalBounds(), 1);
    if (isSelected) {
        g.setColour(theme::green());
        g.drawRect(getLocalBounds().reduced(1), 2);
    } else if (isDefault) {
        g.setColour(theme::amber());
        g.drawRect(getLocalBounds().reduced(1), 1);
    }
}

void SavesView::SaveRowComponent::mouseUp(const juce::MouseEvent& event) {
    if (!event.mouseWasClicked()) return;
    grabKeyboardFocus();
    if (onSelect) onSelect();
}

bool SavesView::SaveRowComponent::keyPressed(const juce::KeyPress& key) {
    // The selected row drives the same actions as its buttons, so a save can be
    // loaded or removed without aiming at each button in turn.
    if (key == juce::KeyPress::returnKey) {
        if (onLoad) onLoad();
        return true;
    }
    if (isReadOnly) return false;
    if (key == juce::KeyPress::deleteKey || key == juce::KeyPress::backspaceKey) {
        if (onDelete) onDelete();
        return true;
    }
    if (key == juce::KeyPress(juce::KeyPress::F2Key)) {
        if (onRename) onRename();
        return true;
    }
    return false;
}

SavesView::SceneRowComponent::SceneRowComponent(const juce::String& sceneName, bool isActive,
                                                bool canRecall, bool canDelete,
                                                bool isDefault, bool canSetDefault,
                                                bool canEdit)
    : name(sceneName)
    , active(isActive)
    , recallable(canRecall)
    , deletable(canDelete)
    , isDefaultScene(isDefault)
    , defaultSettable(canSetDefault)
    , editable(canEdit) {
    nameLabel.setText(name, juce::dontSendNotification);
    nameLabel.setJustificationType(juce::Justification::centredLeft);
    nameLabel.setFont(theme::ui::itemFont());
    nameLabel.setColour(juce::Label::textColourId,
                        recallable ? theme::text() : theme::dim());
    nameLabel.setInterceptsMouseClicks(false, false);
    addAndMakeVisible(nameLabel);

    stateLabel.setText("ACTIVE", juce::dontSendNotification);
    stateLabel.setJustificationType(juce::Justification::centredRight);
    stateLabel.setFont(theme::ui::captionFont());
    stateLabel.setColour(juce::Label::textColourId, theme::amber());
    stateLabel.setInterceptsMouseClicks(false, false);
    addAndMakeVisible(stateLabel);
    stateLabel.setVisible(active);

    recallButton.setTooltip("Recall this mix; devices and audio settings do not change");
    recallButton.onClick = [this] { if (onRecall) onRecall(); };
    theme::ui::styleButton(recallButton);
    recallButton.setVisible(recallable);
    addAndMakeVisible(recallButton);

    defaultButton.setTooltip("Open this snapshot when the save is loaded");
    defaultButton.onClick = [this] { if (onSetDefault) onSetDefault(); };
    theme::ui::styleButton(defaultButton);
    defaultButton.setVisible(defaultSettable && !isDefaultScene);
    addAndMakeVisible(defaultButton);

    renameButton.setTooltip("Rename this snapshot");
    renameButton.onClick = [this] { if (onRename) onRename(); };
    theme::ui::styleButton(renameButton);
    addAndMakeVisible(renameButton);
    renameButton.setVisible(editable && !isDefaultScene);

    duplicateButton.setTooltip("Copy this snapshot");
    duplicateButton.onClick = [this] { if (onDuplicate) onDuplicate(); };
    theme::ui::styleButton(duplicateButton);
    duplicateButton.setVisible(editable);
    addAndMakeVisible(duplicateButton);

    upButton.setTooltip("Move this snapshot earlier");
    upButton.onClick = [this] { if (onMoveUp) onMoveUp(); };
    theme::ui::styleButton(upButton);
    upButton.setVisible(editable);
    addAndMakeVisible(upButton);

    downButton.setTooltip("Move this snapshot later");
    downButton.onClick = [this] { if (onMoveDown) onMoveDown(); };
    theme::ui::styleButton(downButton);
    downButton.setVisible(editable);
    addAndMakeVisible(downButton);

    deleteButton.setTooltip("Delete this snapshot from the save");
    deleteButton.onClick = [this] { if (onDelete) onDelete(); };
    theme::ui::styleButton(deleteButton);
    deleteButton.setColour(juce::TextButton::textColourOffId, theme::red());
    deleteButton.setVisible(deletable);
    addAndMakeVisible(deleteButton);
    setWantsKeyboardFocus(true);
}

void SavesView::SceneRowComponent::lookAndFeelChanged() {
    nameLabel.setColour(juce::Label::textColourId,
                        recallable ? theme::text() : theme::dim());
    stateLabel.setColour(juce::Label::textColourId, theme::amber());
    for (auto* button : {&recallButton, &defaultButton, &renameButton, &duplicateButton,
                         &upButton, &downButton, &deleteButton}) {
        theme::ui::styleButton(*button);
    }
    deleteButton.setColour(juce::TextButton::textColourOffId, theme::red());
    repaint();
}

void SavesView::SceneRowComponent::setActive(bool isActive) {
    if (active == isActive) return;
    active = isActive;
    stateLabel.setVisible(active);
    repaint();
}

void SavesView::SceneRowComponent::setRecallEnabled(bool enabled) {
    recallButton.setEnabled(enabled);
}

void SavesView::SceneRowComponent::setDeleteEnabled(bool enabled) {
    deleteButton.setEnabled(enabled);
}

void SavesView::SceneRowComponent::setMoveEnabled(bool canMoveUp, bool canMoveDown) {
    upButton.setEnabled(canMoveUp);
    downButton.setEnabled(canMoveDown);
}

void SavesView::SceneRowComponent::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kSpace2, 4);
    if (deletable) {
        deleteButton.setBounds(area.removeFromRight(64));
        area.removeFromRight(theme::ui::kRowGap);
    }
    if (editable) {
        downButton.setBounds(area.removeFromRight(44));
        area.removeFromRight(theme::ui::kRowGap);
        upButton.setBounds(area.removeFromRight(36));
        area.removeFromRight(theme::ui::kRowGap);
        duplicateButton.setBounds(area.removeFromRight(40));
        area.removeFromRight(theme::ui::kRowGap);
        if (!isDefaultScene) {
            renameButton.setBounds(area.removeFromRight(62));
            area.removeFromRight(theme::ui::kRowGap);
        }
    }
    if (defaultSettable && !isDefaultScene) {
        defaultButton.setBounds(area.removeFromRight(48));
        area.removeFromRight(theme::ui::kRowGap);
    }
    if (recallable) {
        recallButton.setBounds(area.removeFromRight(70));
        area.removeFromRight(theme::ui::kRowGap);
    }
    stateLabel.setBounds(area.removeFromRight(52));
    area.removeFromRight(theme::ui::kRowGap);
    nameLabel.setBounds(area);
}

void SavesView::SceneRowComponent::paint(juce::Graphics& g) {
    g.fillAll(theme::control());
    g.setColour(theme::border());
    g.drawRect(getLocalBounds(), 1);
    g.setColour(active ? theme::amber() : theme::line());
    g.fillRect(getLocalBounds().removeFromLeft(3));
}

void SavesView::SceneRowComponent::mouseUp(const juce::MouseEvent& event) {
    if (!event.mouseWasClicked()) return;
    grabKeyboardFocus();
    if (recallable && onRecall) onRecall();
}

bool SavesView::SceneRowComponent::keyPressed(const juce::KeyPress& key) {
    if (!recallable) return false;
    if (key == juce::KeyPress::returnKey || key == juce::KeyPress::spaceKey) {
        if (onRecall) onRecall();
        return true;
    }
    return false;
}

SavesView::SavesView(std::function<juce::String(const pluginrack::Scene&, std::function<void(const juce::String&)>)>
                         onRestoreIn,
                     std::function<void(const juce::String&)> onLoadedIn,
                     std::function<void(const juce::String&, const juce::String&)>
                         onSaveIdentityChangedIn,
                     std::function<juce::String(const juce::String&, int,
                                                std::function<void(const juce::String&)>)>
                         onRecallSceneIn,
                     std::function<juce::String(const juce::String&, int)> onDeleteSceneIn,
                     std::function<juce::String(const juce::String&, int)> onSetDefaultSceneIn,
                     std::function<juce::String(const juce::String&, int, const juce::String&)>
                         onRenameSceneIn,
                     std::function<juce::String(const juce::String&, int)> onDuplicateSceneIn,
                     std::function<juce::String(const juce::String&, int, int)> onMoveSceneIn)
    : onRestore(std::move(onRestoreIn))
    , onLoaded(std::move(onLoadedIn))
    , onSaveIdentityChanged(std::move(onSaveIdentityChangedIn))
    , onRecallScene(std::move(onRecallSceneIn))
    , onDeleteScene(std::move(onDeleteSceneIn))
    , onSetDefaultScene(std::move(onSetDefaultSceneIn))
    , onRenameScene(std::move(onRenameSceneIn))
    , onDuplicateScene(std::move(onDuplicateSceneIn))
    , onMoveScene(std::move(onMoveSceneIn)) {
    setOpaque(true);
    addAndMakeVisible(header);

    viewport.setViewedComponent(&content, false);
    viewport.setScrollBarsShown(true, false);
    addAndMakeVisible(viewport);
}

SavesView::~SavesView() = default;

void SavesView::lookAndFeelChanged() {
    repaint();
}

void SavesView::rebuild() {
    const auto names = SceneBridge::getSaveNames();
    defaultSaveName_ = SceneBridge::getDefaultSaveName();
    const auto lastFile = SceneBridge::getLastSceneFile();

    entries.clear();
    for (const auto& name : names) {
        Entry entry;
        entry.name = name;
        entry.file = SceneBridge::getSaveFile(name);
        entry.readOnly = false;
        entries.push_back(std::move(entry));
    }
    if (lastFile.existsAsFile()) {
        Entry entry;
        entry.name = "Autosave";
        entry.file = lastFile;
        entry.readOnly = true;
        entries.push_back(std::move(entry));
    }

    // Scene names are read from the document without validating its plugin
    // graph: a save that cannot load must still be visible so it can be
    // deleted, and listing must stay cheap. Cache parsed metadata by file
    // size and modification time so revisiting Saves does not re-read and
    // re-parse unchanged JSON documents (which embed plugin state blobs).
    std::map<juce::String, CachedSaveMeta> nextCache;
    for (auto& entry : entries) {
        const auto key = entry.file.getFullPathName();
        const auto fileSize = entry.file.getSize();
        const auto modTimeMs = entry.file.getLastModificationTime().toMilliseconds();
        const auto it = parsedCache_.find(key);
        if (it != parsedCache_.end() && it->second.fileSize == fileSize &&
            it->second.modTimeMs == modTimeMs) {
            entry.sceneNames = it->second.sceneNames;
            entry.activeScene = it->second.activeScene;
            entry.defaultScene = it->second.defaultScene;
            nextCache.emplace(key, it->second);
            continue;
        }

        CachedSaveMeta meta;
        meta.fileSize = fileSize;
        meta.modTimeMs = modTimeMs;
        const auto text = entry.file.loadFileAsString();
        if (text.isNotEmpty()) {
            auto parsed = pluginrack::fromJsonDocument(text.toStdString());
            if (parsed.document.has_value()) {
                pluginrack::normalizeDocumentScenes(*parsed.document, entry.readOnly);
                meta.sceneNames.reserve(parsed.document->scenes.size());
                for (const auto& scene : parsed.document->scenes)
                    meta.sceneNames.push_back(juce::String::fromUTF8(scene.name.c_str()));
                meta.activeScene = parsed.document->activeScene;
                meta.defaultScene = parsed.document->defaultScene;
            }
        }
        entry.sceneNames = meta.sceneNames;
        entry.activeScene = meta.activeScene;
        entry.defaultScene = meta.defaultScene;
        nextCache.emplace(key, std::move(meta));
    }
    parsedCache_ = std::move(nextCache);

    rebuildRowComponents();
}

void SavesView::rebuildRowComponents() {
    if (expandedSave.isNotEmpty()) {
        bool stillThere = false;
        for (const auto& entry : entries)
            if (entry.name == expandedSave && !entry.sceneNames.empty()) stillThere = true;
        if (!stillThere) expandedSave.clear();
    }

    // Keep the selection on the same save by name: a rename, delete or a new
    // save shifts the row indices.
    int index = -1;
    for (int i = 0; i < (int)entries.size(); ++i)
        if (entries[(size_t)i].name == selectedName) {
            index = i;
            break;
        }
    if (index < 0) index = entries.empty() ? -1 : 0;
    selectedRow = index;
    selectedName = index >= 0 ? entries[(size_t)index].name : juce::String();

    rows.clear();
    sceneRows.clear();
    content.removeAllChildren();
    const bool writesAllowed = sessionWritesAllowed(saveMutationsAllowed_);

    for (int i = 0; i < (int)entries.size(); ++i) {
        const auto& entry = entries[(size_t)i];
        const bool expanded = expandedSave == entry.name && !entry.sceneNames.empty();
        auto row = std::make_unique<SaveRowComponent>(entry.name, entry.file,
                                                      !entry.readOnly && entry.name == defaultSaveName_,
                                                      i == selectedRow, entry.readOnly,
                                                      (int)entry.sceneNames.size(), expanded);
        row->onSelect = [this, i] {
            selectedRow = i;
            selectedName = entries[(size_t)i].name;
            updateSelection();
        };
        // The Load button is disabled in read-only (controller) mode, and the
        // keyboard must not reach the loader either: leaving onLoad wired
        // would show a refused-load warning on every Return keypress.
        if (saveMutationsAllowed_) row->onLoad = [this, i] { loadSave(entries[(size_t)i]); };
        row->onToggleExpand = [this, name = entry.name] {
            // Toggling rebuilds the row list, so defer it out of this button's
            // own click handler. Rebuilding inside the handler would delete the
            // button that is still dispatching the click.
            juce::Component::SafePointer<SavesView> safe(this);
            juce::MessageManager::callAsync([safe, name] {
                if (safe == nullptr) return;
                safe->expandedSave = safe->expandedSave == name ? juce::String() : name;
                safe->rebuildRowComponents();
            });
        };
        row->onSetDefault = [this, name = entry.name, writesAllowed] {
            if (!saveMutationsAllowed_) return;
            if (!writesAllowed) {
                showSafeModeWriteBlocked();
                return;
            }
            // A real toggle: switching the active default off clears it, so the
            // next launch restores the last exit autosave instead of this save.
            const juce::String nextDefault =
                SceneBridge::getDefaultSaveName().equalsIgnoreCase(name) ? juce::String() : name;
            SceneBridge::setDefaultSaveName(nextDefault);
            defaultSaveName_ = nextDefault;
            for (int j = 0; j < (int)rows.size() && j < (int)entries.size(); ++j) {
                const auto& e = entries[(size_t)j];
                rows[(size_t)j]->setDefaultActive(!e.readOnly && e.name == defaultSaveName_);
            }
        };
        row->onRename = [this, name = entry.name, writesAllowed] {
            if (!saveMutationsAllowed_) return;
            if (!writesAllowed) {
                showSafeModeWriteBlocked();
                return;
            }
            promptRename(name);
        };
        row->onDelete = [this, name = entry.name, writesAllowed] {
            if (!saveMutationsAllowed_) return;
            if (!writesAllowed) {
                showSafeModeWriteBlocked();
                return;
            }
            confirmDelete(name);
        };
        row->setLoadEnabled(!loading_.load() && saveMutationsAllowed_);
        row->setActionsEnabled(!loading_.load() && saveMutationsAllowed_);
        content.addAndMakeVisible(row.get());
        rows.push_back(std::move(row));

        if (!expanded) continue;
        const bool liveRow = (entry.name == "Autosave" ? juce::String() : entry.name) == liveSaveName;
        for (int s = 0; s < (int)entry.sceneNames.size(); ++s) {
            const bool canDelete = liveRow && writesAllowed
                && entry.sceneNames[(size_t)s] != "Default";
            const bool canSetDefault = liveRow && writesAllowed;
            const bool isDefault = entry.defaultScene == s;
            auto sceneRow = std::make_unique<SceneRowComponent>(entry.sceneNames[(size_t)s],
                                                               liveRow && s == liveSceneIndex,
                                                               liveRow, canDelete,
                                                               isDefault, canSetDefault,
                                                               liveRow && writesAllowed);
            sceneRow->setRecallEnabled(!loading_.load());
            sceneRow->setDeleteEnabled(!loading_.load());
            sceneRow->setMoveEnabled(s > 1, !isDefault && s + 1 < (int)entry.sceneNames.size());
            // Recall stays available on the controller; the mutation rows are
            // host-guarded anyway, but they are not wired at all when saves
            // are read-only so they never prompt.
            if (liveRow) sceneRow->onRecall = [this, i, s] { recallSceneFromSave(i, s); };
            if (liveRow && writesAllowed) {
                sceneRow->onRename = [this, i, s] { promptRenameScene(i, s); };
                sceneRow->onDuplicate = [this, i, s] { duplicateSceneFromSave(i, s); };
                sceneRow->onMoveUp = [this, i, s] { moveSceneFromSave(i, s, -1); };
                sceneRow->onMoveDown = [this, i, s] { moveSceneFromSave(i, s, 1); };
            }
            if (canSetDefault)
                sceneRow->onSetDefault = [this, i, s] { setDefaultSceneFromSave(i, s); };
            if (canDelete)
                sceneRow->onDelete = [this, i, s] { confirmDeleteScene(i, s); };
            content.addAndMakeVisible(sceneRow.get());
            sceneRows.push_back({i, s, std::move(sceneRow)});
        }
    }

    layoutRows();
    repaint();
}

void SavesView::setLiveScene(const juce::String& saveName, int sceneIndex) {
    if (liveSaveName == saveName && liveSceneIndex == sceneIndex) return;
    liveSaveName = saveName;
    liveSceneIndex = sceneIndex;
    for (auto& ref : sceneRows) {
        if (ref.entry < 0 || ref.entry >= (int)entries.size()) continue;
        const auto& entry = entries[(size_t)ref.entry];
        const bool liveRow = (entry.name == "Autosave" ? juce::String() : entry.name) == liveSaveName;
        ref.row->setActive(liveRow && ref.scene == liveSceneIndex);
    }
}

void SavesView::layoutRows() {
    int width = viewport.getWidth();
    if (width <= 0) width = getWidth();
    width = juce::jmax(100, width);
    int y = 0;
    std::size_t sceneCursor = 0;
    for (int i = 0; i < (int)rows.size(); ++i) {
        rows[(size_t)i]->setBounds(0, y, width, kRowHeight);
        y += kRowHeight;
        while (sceneCursor < sceneRows.size() && sceneRows[sceneCursor].entry == i) {
            auto& ref = sceneRows[sceneCursor];
            ref.row->setBounds(kSceneIndent, y, juce::jmax(80, width - kSceneIndent), kSceneRowHeight);
            y += kSceneRowHeight + theme::ui::kSpace1;
            ++sceneCursor;
        }
        y += kRowGap;
    }
    if (y > 0) y -= kRowGap;
    content.setSize(width, juce::jmax(y, viewport.getHeight()));
}

void SavesView::updateSelection() {
    for (int i = 0; i < (int)rows.size(); ++i) rows[(size_t)i]->setSelected(i == selectedRow);
}

void SavesView::setLoading(bool isLoading) {
    header.setStatus(isLoading ? "Loading..." : juce::String());
    for (auto& row : rows) {
        row->setLoadEnabled(!isLoading && saveMutationsAllowed_);
        row->setActionsEnabled(!isLoading && saveMutationsAllowed_);
    }
    for (auto& ref : sceneRows) {
        ref.row->setRecallEnabled(!isLoading);
        ref.row->setDeleteEnabled(!isLoading);
    }
}

void SavesView::loadSave(const Entry& entry) {
    // The host starts a staged restore: it returns an immediate error, or runs
    // the completion once the engine has committed the new strips. loading_
    // keeps the rows disabled until then.
    if (loading_.exchange(true)) return;
    juce::String error;
    const auto saved = entry.readOnly ? SceneBridge::load(entry.file, error)
                                      : SceneBridge::loadNamed(entry.name, error);
    if (error.isNotEmpty()) {
        loading_.store(false);
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
        return;
    }
    if (!saved.has_value()) {
        loading_.store(false);
        return;
    }
    setLoading(true);
    juce::Component::SafePointer<SavesView> safe(this);
    // The autosave is not a named save, so the host clears its active save
    // name: the toolbar Save asks for a name instead of overwriting the
    // autosave on exit.
    const auto loadedName = entry.readOnly ? juce::String() : entry.name;
    auto onFinished = [safe, loadedName](const juce::String& pluginErrors) {
        if (safe == nullptr) return;
        safe->loading_.store(false);
        safe->setLoading(false);
        // The old rig is still live, so it keeps its save name: taking the new
        // one here would point Save at a file this rig did not come from.
        if (!SceneBridge::rigWasReplaced(pluginErrors)) {
            const auto reason = SceneBridge::whyNotStarted(pluginErrors);
            if (reason.isNotEmpty())
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                                       "PluginRack", reason);
            return;
        }
        if (pluginErrors.isNotEmpty())
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack",
                "The scene was loaded, but some plugins could not be restored:\n" + pluginErrors);
        // The rig was replaced either way, so the save identity and its scene
        // list must follow even when a plugin was skipped.
        if (safe->onLoaded)
            safe->onLoaded(loadedName);
    };
    if (!onRestore) {
        onFinished({});
        return;
    }
    const auto startError = onRestore(*saved, onFinished);
    if (startError.isNotEmpty()) {
        loading_.store(false);
        setLoading(false);
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack",
                                               startError);
    }
}

void SavesView::recallSceneFromSave(int entryIndex, int sceneIndex) {
    if (loading_.exchange(true)) return;
    if (entryIndex < 0 || entryIndex >= (int)entries.size() || !onRecallScene) {
        loading_.store(false);
        return;
    }
    const auto entry = entries[(size_t)entryIndex];
    setLoading(true);

    juce::Component::SafePointer<SavesView> safe(this);
    auto onFinished = [safe, name = entry.name](const juce::String& pluginErrors) {
        if (safe == nullptr) return;
        safe->loading_.store(false);
        safe->setLoading(false);
        // The completion can arrive synchronously for an unchanged mix. Refresh
        // outside the caller's stack so this view never deletes the scene row
        // whose click is still being dispatched.
        juce::MessageManager::callAsync([safe, name, pluginErrors] {
            if (safe == nullptr) return;
            const auto message =
                pluginErrors.isNotEmpty() && SceneBridge::rigWasReplaced(pluginErrors)
                    ? "The scene was recalled, but some plugins could not be restored:\n"
                          + pluginErrors
                    : SceneBridge::whyNotStarted(pluginErrors);
            if (message.isNotEmpty())
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                                       "PluginRack", message);
            safe->selectedName = name;
            safe->rebuild();
        });
    };

    const auto startError = onRecallScene(entry.readOnly ? juce::String() : entry.name, sceneIndex,
                                          onFinished);
    if (startError.isNotEmpty()) {
        loading_.store(false);
        setLoading(false);
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack",
                                               startError);
    }
}

void SavesView::confirmDeleteScene(int entryIndex, int sceneIndex) {
    if (loading_.load()) return;
    if (entryIndex < 0 || entryIndex >= (int)entries.size()) return;
    const auto entry = entries[(size_t)entryIndex];
    if (sceneIndex < 0 || sceneIndex >= (int)entry.sceneNames.size()) return;
    const auto sceneName = entry.sceneNames[(size_t)sceneIndex];
    juce::Component::SafePointer<SavesView> safe(this);
    juce::AlertWindow::showOkCancelBox(
        juce::MessageBoxIconType::QuestionIcon, "Delete snapshot",
        "Delete \"" + sceneName + "\" from \"" + entry.name + "\"?", "Delete", "Cancel", nullptr,
        juce::ModalCallbackFunction::create([safe, entry, sceneIndex](int result) {
            if (result != 1 || safe == nullptr) return;
            const auto saveName = entry.readOnly ? juce::String() : entry.name;
            const auto error = safe->onDeleteScene ? safe->onDeleteScene(saveName, sceneIndex)
                                                   : juce::String("Snapshot delete is unavailable.");
            if (error.isNotEmpty()) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
                return;
            }
            safe->selectedName = entry.name;
            // The row that dispatched this dialog is gone once the list is
            // rebuilt, so refresh after the modal callback has returned.
            juce::MessageManager::callAsync([safe, entry] {
                if (safe == nullptr) return;
                safe->selectedName = entry.name;
                safe->rebuild();
            });
        }));
}

void SavesView::setDefaultSceneFromSave(int entryIndex, int sceneIndex) {
    if (loading_.load()) return;
    if (entryIndex < 0 || entryIndex >= (int)entries.size()) return;
    const auto entry = entries[(size_t)entryIndex];
    if (entry.readOnly || sceneIndex < 0 || sceneIndex >= (int)entry.sceneNames.size()) return;
    const auto error = onSetDefaultScene ? onSetDefaultScene(entry.name, sceneIndex)
                                         : juce::String("Set default is unavailable.");
    if (error.isNotEmpty()) {
        juce::AlertWindow::showMessageBoxAsync(
            juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
        return;
    }
    juce::Component::SafePointer<SavesView> safe(this);
    juce::MessageManager::callAsync([safe, name = entry.name] {
        if (safe == nullptr) return;
        safe->selectedName = name;
        safe->rebuild();
    });
}

void SavesView::promptRenameScene(int entryIndex, int sceneIndex) {
    if (loading_.load()) return;
    if (entryIndex < 0 || entryIndex >= (int)entries.size()) return;
    const auto entry = entries[(size_t)entryIndex];
    if (entry.readOnly || sceneIndex < 0 || sceneIndex >= (int)entry.sceneNames.size()) return;
    const auto oldName = entry.sceneNames[(size_t)sceneIndex];
    auto* w = new juce::AlertWindow("Rename snapshot", "New name for \"" + oldName + "\".",
                                    juce::MessageBoxIconType::QuestionIcon);
    w->addTextEditor("name", oldName, "Snapshot name");
    w->addButton("Rename", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    juce::Component::SafePointer<SavesView> safe(this);
    dialogs::attachToAppWindow(*w);
    w->enterModalState(true, juce::ModalCallbackFunction::create(
                                 [safe, w, entry, sceneIndex](int result) {
        if (result == 1 && safe != nullptr) {
            const auto newName = w->getTextEditorContents("name").trim();
            const auto error = safe->onRenameScene
                                   ? safe->onRenameScene(entry.name, sceneIndex, newName)
                                   : juce::String("Snapshot rename is unavailable.");
            if (error.isNotEmpty()) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
            } else {
                juce::MessageManager::callAsync([safe, name = entry.name] {
                    if (safe == nullptr) return;
                    safe->selectedName = name;
                    safe->rebuild();
                });
            }
        }
        delete w;
    }), true);
}

void SavesView::duplicateSceneFromSave(int entryIndex, int sceneIndex) {
    if (loading_.load()) return;
    if (entryIndex < 0 || entryIndex >= (int)entries.size()) return;
    const auto entry = entries[(size_t)entryIndex];
    if (entry.readOnly || sceneIndex < 0 || sceneIndex >= (int)entry.sceneNames.size()) return;
    const auto error = onDuplicateScene
                           ? onDuplicateScene(entry.name, sceneIndex)
                           : juce::String("Snapshot duplicate is unavailable.");
    if (error.isNotEmpty()) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack",
                                               error);
        return;
    }
    juce::Component::SafePointer<SavesView> safe(this);
    juce::MessageManager::callAsync([safe, name = entry.name] {
        if (safe == nullptr) return;
        safe->selectedName = name;
        safe->rebuild();
    });
}

void SavesView::moveSceneFromSave(int entryIndex, int sceneIndex, int delta) {
    if (loading_.load()) return;
    if (entryIndex < 0 || entryIndex >= (int)entries.size()) return;
    const auto entry = entries[(size_t)entryIndex];
    if (entry.readOnly || sceneIndex < 0 || sceneIndex >= (int)entry.sceneNames.size()) return;
    const auto error = onMoveScene ? onMoveScene(entry.name, sceneIndex, delta)
                                   : juce::String("Snapshot move is unavailable.");
    if (error.isNotEmpty()) {
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack",
                                               error);
        return;
    }
    juce::Component::SafePointer<SavesView> safe(this);
    juce::MessageManager::callAsync([safe, name = entry.name] {
        if (safe == nullptr) return;
        safe->selectedName = name;
        safe->rebuild();
    });
}

void SavesView::promptRename(const juce::String& oldName) {
    if (!saveMutationsAllowed_) return;
    if (!sessionWritesAllowed(saveMutationsAllowed_)) {
        showSafeModeWriteBlocked();
        return;
    }
    auto* w = new juce::AlertWindow("Rename Save", "New name for '" + oldName + "'.", juce::MessageBoxIconType::QuestionIcon);
    w->addTextEditor("name", oldName, "New name");
    w->addButton("Rename", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    juce::Component::SafePointer<SavesView> safe(this);
    dialogs::attachToAppWindow(*w);
    w->enterModalState(true, juce::ModalCallbackFunction::create([safe, w, oldName](int result) {
        if (result == 1 && safe != nullptr) {
            const auto newName = w->getTextEditorContents("name");
            const auto error = SceneBridge::renameSave(oldName, newName);
            if (error.isNotEmpty()) {
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
            } else {
                if (safe->onSaveIdentityChanged)
                    safe->onSaveIdentityChanged(
                        oldName, SceneBridge::getSaveFile(newName).getFileNameWithoutExtension());
                safe->rebuild();
            }
        }
        delete w;
    }), true);
}

void SavesView::confirmDelete(const juce::String& name) {
    if (!saveMutationsAllowed_) return;
    if (!sessionWritesAllowed(saveMutationsAllowed_)) {
        showSafeModeWriteBlocked();
        return;
    }
    int scenes = 0;
    const auto file = SceneBridge::getSaveFile(name);
    if (file.existsAsFile()) {
        const auto parsed = pluginrack::fromJsonDocument(file.loadFileAsString().toStdString());
        if (parsed.document.has_value()) {
            scenes = static_cast<int>(parsed.document->scenes.size());
        }
    }
    const auto countNote = scenes > 0
        ? " and its " + juce::String(scenes) + " snapshot" + (scenes == 1 ? "" : "s")
        : juce::String();
    juce::Component::SafePointer<SavesView> safe(this);
    juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon, "PluginRack",
        "Delete save '" + name + "'" + countNote + "? A backup copy is kept.",
        "Delete", "Cancel", nullptr,
        juce::ModalCallbackFunction::create([safe, name](int result) {
            if (result == 1 && safe != nullptr) {
                if (SceneBridge::deleteSave(name) && safe->onSaveIdentityChanged)
                    safe->onSaveIdentityChanged(name, {});
                safe->rebuild();
            }
        }));
}

void SavesView::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    if (!rows.empty() || !entries.empty()) return;
    g.setColour(theme::dim());
    g.setFont(theme::ui::itemFont());
    g.drawFittedText("No saves yet. Use Save in the toolbar or Save Scene As in the menu.",
                     viewport.getBounds().reduced(theme::ui::kSpace3), juce::Justification::centred, 2);
}

void SavesView::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kPagePad);
    header.setBounds(area.removeFromTop(theme::ui::kHeaderH));
    area.removeFromTop(theme::ui::kHeaderGap);
    viewport.setBounds(area);
    layoutRows();
}
