#pragma once

#include <JuceHeader.h>

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <vector>

#include <pluginrack/Scene.h>

#include "PageHeader.h"

class SavesView final : public juce::Component {
public:
    // onRestore starts a staged restore and returns an immediate error; the
    // completion it receives gets the plugin load errors once the engine has
    // committed the new strips. All of it runs on the message thread: the
    // engine instantiates plugins and destroys JUCE components, which must
    // not happen off that thread.
    // onLoaded tells the host which save is now active, so the toolbar Save
    // button overwrites it instead of asking for a new name.
    // onSaveIdentityChanged reports a rename (old, new) or a delete (old, {})
    // so the host can keep the toolbar's active save name in step.
    // onRecallScene loads the named save ({} means the autosave) and recalls
    // one of its mix scenes. It follows the same immediate-error/completion
    // contract as onRestore.
    // onDeleteScene removes one snapshot from the loaded save; it returns an
    // immediate error or {} when the file was rewritten.
    // onSetDefaultScene marks one snapshot as the scene the save opens next
    // time. Only the loaded save can change it.
    explicit SavesView(std::function<juce::String(const pluginrack::Scene&, std::function<void(const juce::String&)>)>
                           onRestore,
                       std::function<void(const juce::String&)> onLoaded = {},
                       std::function<void(const juce::String&, const juce::String&)>
                           onSaveIdentityChanged = {},
                       std::function<juce::String(const juce::String&, int,
                                                  std::function<void(const juce::String&)>)>
                           onRecallScene = {},
                       std::function<juce::String(const juce::String&, int)> onDeleteScene = {},
                       std::function<juce::String(const juce::String&, int)> onSetDefaultScene = {},
                       std::function<juce::String(const juce::String&, int, const juce::String&)>
                           onRenameScene = {},
                       std::function<juce::String(const juce::String&, int)> onDuplicateScene = {},
                       std::function<juce::String(const juce::String&, int, int)> onMoveScene = {});
    ~SavesView() override;

    void rebuild();
    // Save-level mutations (rename/delete a save file, change the default
    // save) write through SceneBridge from this view's own buttons, bypassing
    // the host's guarded paths. The controller disables them; scene recall
    // stays enabled.
    void setSaveMutationsAllowed(bool allowed) { saveMutationsAllowed_ = allowed; }
    // Marks the scene that is live right now. Only the save currently loaded
    // can have an active scene; the others show their snapshots without one.
    void setLiveScene(const juce::String& saveName, int sceneIndex);
    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;

private:
    // A chevron that matches the Patches view's disclosure control. Being a
    // Button keeps it focusable and named for accessibility.
    class ExpandButton final : public juce::Button {
    public:
        ExpandButton();
        void setExpanded(bool shouldBeExpanded);
        void paintButton(juce::Graphics& g, bool isMouseOver, bool isButtonDown) override;

    private:
        bool expanded = false;
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ExpandButton)
    };

    class SaveRowComponent final : public juce::Component {
    public:
        SaveRowComponent(const juce::String& displayName, const juce::File& file, bool isDefault,
                         bool isSelected, bool readOnly, int sceneCount, bool expanded);

        void setDefaultActive(bool isDefault);
        void setSelected(bool isSelected);
        void setLoadEnabled(bool enabled);
        void setActionsEnabled(bool enabled);

        void resized() override;
        void paint(juce::Graphics& g) override;
        void lookAndFeelChanged() override;
        void mouseUp(const juce::MouseEvent& event) override;
        bool keyPressed(const juce::KeyPress& key) override;

        std::function<void()> onSelect;
        std::function<void()> onLoad;
        std::function<void()> onSetDefault;
        std::function<void()> onRename;
        std::function<void()> onDelete;
        std::function<void()> onToggleExpand;

    private:
        juce::String saveName;
        bool isDefault = false;
        bool isSelected = false;
        bool isReadOnly = false;
        bool hasScenes = false;

        juce::Label nameLabel;
        juce::Label metaLabel;
        ExpandButton expandButton;
        juce::TextButton defButton{"DEF"};
        juce::TextButton renameButton{"Edit"};
        juce::TextButton deleteButton{"Delete"};
        juce::TextButton loadButton{"Load"};

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SaveRowComponent)
    };

    // One snapshot inside an expanded save. Rows under the loaded save can be
    // recalled (and deleted unless they are Default); rows under any other
    // save are read-only names.
    class SceneRowComponent final : public juce::Component {
    public:
        SceneRowComponent(const juce::String& sceneName, bool isActive, bool canRecall,
                          bool canDelete, bool isDefault, bool canSetDefault, bool canEdit);

        void setActive(bool isActive);
        void setRecallEnabled(bool enabled);
        void setDeleteEnabled(bool enabled);
        void setMoveEnabled(bool canMoveUp, bool canMoveDown);
        void resized() override;
        void paint(juce::Graphics& g) override;
        void lookAndFeelChanged() override;
        void mouseUp(const juce::MouseEvent& event) override;
        bool keyPressed(const juce::KeyPress& key) override;

        std::function<void()> onRecall;
        std::function<void()> onDelete;
        std::function<void()> onSetDefault;
        std::function<void()> onRename;
        std::function<void()> onDuplicate;
        std::function<void()> onMoveUp;
        std::function<void()> onMoveDown;

    private:
        juce::String name;
        bool active = false;
        bool recallable = true;
        bool deletable = false;
        bool isDefaultScene = false;
        bool defaultSettable = false;
        bool editable = false;
        juce::Label nameLabel;
        juce::Label stateLabel;
        juce::TextButton recallButton{"Recall"};
        juce::TextButton defaultButton{"DEF"};
        juce::TextButton renameButton{"Rename"};
        juce::TextButton duplicateButton{"Dup"};
        juce::TextButton upButton{"Up"};
        juce::TextButton downButton{"Down"};
        juce::TextButton deleteButton{"Delete"};

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SceneRowComponent)
    };

    // A named save, or the previous session's autosave shown read-only.
    struct Entry {
        juce::String name;
        juce::File file;
        bool readOnly = false;
        std::vector<juce::String> sceneNames;
        int activeScene = -1;
        int defaultScene = 0;
    };

    struct SceneRowRef {
        int entry = -1;
        int scene = -1;
        std::unique_ptr<SceneRowComponent> row;
    };

    struct CachedSaveMeta {
        juce::int64 fileSize = -1;
        juce::int64 modTimeMs = 0;
        std::vector<juce::String> sceneNames;
        int activeScene = -1;
        int defaultScene = 0;
    };

    void rebuildRowComponents();
    void layoutRows();
    void updateSelection();
    void setLoading(bool isLoading);
    void loadSave(const Entry& entry);
    void recallSceneFromSave(int entryIndex, int sceneIndex);
    void confirmDeleteScene(int entryIndex, int sceneIndex);
    void setDefaultSceneFromSave(int entryIndex, int sceneIndex);
    void promptRenameScene(int entryIndex, int sceneIndex);
    void duplicateSceneFromSave(int entryIndex, int sceneIndex);
    void moveSceneFromSave(int entryIndex, int sceneIndex, int delta);
    void promptRename(const juce::String& oldName);
    void confirmDelete(const juce::String& name);

    std::function<juce::String(const pluginrack::Scene&, std::function<void(const juce::String&)>)>
        onRestore;
    std::function<void(const juce::String&)> onLoaded;
    std::function<void(const juce::String&, const juce::String&)> onSaveIdentityChanged;
    std::function<juce::String(const juce::String&, int, std::function<void(const juce::String&)>)>
        onRecallScene;
    std::function<juce::String(const juce::String&, int)> onDeleteScene;
    std::function<juce::String(const juce::String&, int)> onSetDefaultScene;
    std::function<juce::String(const juce::String&, int, const juce::String&)> onRenameScene;
    std::function<juce::String(const juce::String&, int)> onDuplicateScene;
    std::function<juce::String(const juce::String&, int, int)> onMoveScene;

    PageHeader header{"Saves"};
    juce::Viewport viewport;
    juce::Component content;
    std::vector<std::unique_ptr<SaveRowComponent>> rows;
    std::vector<SceneRowRef> sceneRows;
    std::vector<Entry> entries;
    std::map<juce::String, CachedSaveMeta> parsedCache_;
    juce::String defaultSaveName_;
    int selectedRow = -1;
    juce::String selectedName;
    juce::String expandedSave;
    // The identity of the rig that is live. Empty save name means the autosave
    // row; -1 means no snapshot is selected.
    juce::String liveSaveName;
    int liveSceneIndex = -1;
    std::atomic<bool> loading_{false};
    // False on the controller window: save rename/delete/default buttons are
    // disabled and their handlers refuse, since they write files directly.
    bool saveMutationsAllowed_ = true;

    static constexpr int kRowHeight = 64;
    static constexpr int kRowGap = 8;
    static constexpr int kSceneRowHeight = 40;
    static constexpr int kSceneIndent = 28;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SavesView)
};
