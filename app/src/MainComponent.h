#pragma once

#include <JuceHeader.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "AudioEngine.h"
#include "AutosavePolicy.h"
#include <pluginrack/SceneDocument.h>
#include "GettingStarted.h"
#include "SafeMode.h"
#include "SecondWindowPolicy.h"
#include "IoView.h"
#include "MixerComponent.h"
#include "PatchesView.h"
#include "RecordView.h"
#include "RackView.h"
#include "SavesView.h"
#include "SceneBridge.h"
#include "SettingsView.h"
#include "Theme.h"

enum class AppView { Rack = 0, Mixer, IO, Saves, Settings, Patches, Record };

// Persistent 56 px header: wordmark, view navigation, snapshot actions,
// audio status, error affordance, scene buttons. Paints the same bar the
// MainComponent used to paint directly.
class ToolbarComponent final : public juce::Component {
public:
    ToolbarComponent();

    void paint(juce::Graphics& g) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent& e) override;
    void lookAndFeelChanged() override;

    void setView(AppView view);
    void setClockText(const juce::String& text, bool isWarning);
    void setLatencyText(const juce::String& text, juce::Colour colour, const juce::String& tooltip);
    void setHasError(bool hasError);
    // Lit while any channel is soloed; the click clears every solo.
    void setSoloCount(int count);
    // Shows which named save the Save button overwrites and whether the live
    // scene has edits that are not in that file yet.
    void setSaveState(const juce::String& saveName, bool dirty);
    // Scene names for the active save; selecting one recalls its mix.
    void setScenes(const juce::StringArray& names, int activeIndex);
    // Snapshots belong to a named save. Until one is loaded the button is
    // disabled and says why on hover.
    void setSnapshotEnabled(bool enabled);
    // Controller (second-window) mode: Save/Snapshot/Controller buttons are
    // disabled because scene writes stay on the main window.
    void setControllerMode(bool isController);
    // View exclusivity for the controller: Racks renders in one window at
    // a time, so its tab locks while the main window shows it. Called on
    // the controller toolbar whenever the main window changes view.
    void setLockedView(AppView view);
    // Racks-only mode (controller): the controller keeps Racks alone while
    // the main window leaves it. The tab buttons hide on the controller;
    // the toggle itself stays visible.
    void setRacksOnlyMode(bool racksOnly);
    // Main window self-lock note while racks-only mode is on, and the
    // unlock that hands the Racks tab back when the mode ends.
    void setRacksTabNote(const juce::String& note);
    void clearLockedView();
    // Shows Cancel while a staged recall is loading and locks the recall
    // controls so a second selection cannot queue behind it.
    void setRestoreActive(bool active);
    // Record button + readout. `text` is the elapsed time while recording or
    // the pre-arm disk estimate while idle; `warning` paints it amber.
    void setRecordState(bool recording, const juce::String& text, bool warning,
                        const juce::String& tooltip);
    std::function<void()> onRecordToggle;

    std::function<void(AppView)> onViewSelected;
    std::function<void()> onSave;
    std::function<void()> onMenu;
    std::function<void()> onControllerWindow;
    std::function<void()> onRacksOnlyToggled;
    std::function<void()> onSnapshot;
    std::function<void(int)> onSceneSelected;
    std::function<void()> onCancelRestore;
    std::function<void()> onErrorClicked;
    std::function<void()> onClearSolos;

    juce::Component* getMenuTarget() { return &menuButton; }

private:
    void selectView(AppView view);
    void updateNavToggles();

    juce::TextButton racksButton{"Racks"};
    juce::TextButton mixerButton{"Mixer"};
    juce::TextButton patchesButton{"Patches"};
    juce::TextButton ioButton{"I/O"};
    juce::TextButton settingsButton{"Settings"};
    juce::TextButton snapshotButton{"Snapshot"};
    juce::ComboBox sceneSelector;
    juce::TextButton cancelRestoreButton{"Cancel"};
    juce::Label latencyLabel;
    juce::TextButton errorButton{"!"};
    juce::TextButton clearSoloButton{"Clear solo"};
    int soloCount_ = 0;
    juce::TextButton saveButton{"Save"};
    juce::TextButton savesButton{"Saves"};
    juce::TextButton recordViewButton{"Record"};
    juce::TextButton menuButton{"Menu"};
    juce::TextButton controllerButton{"Controller"};
    juce::TextButton recordButton{"Record"};
    juce::Label recordLabel;
    juce::Image logoImage;
    juce::String clockText;
    juce::Colour clockColour = theme::dim();
    bool clockIsWarning = false;
    juce::String lastLatencyText;
    juce::Colour lastLatencyColour;
    juce::String lastLatencyTooltip;
    bool latencyStateInitialised = false;
    juce::String lastSaveName;
    bool saveDirty = false;
    bool saveStateInitialised = false;
    bool controllerMode_ = false;
    // Racks-only mode (controller): the Racks tab stays filled blue as the
    // lock indicator, and its release-hint tooltip survives view locks.
    bool racksOnlyMode_ = false;
    // Racks is the only exclusive view: while the main window shows it,
    // the controller's Racks tab stays locked.
    AppView lockedView_ = AppView::Rack;
    bool viewLocked_ = false;
    juce::Rectangle<int> clockBounds;
    AppView currentView = AppView::Rack;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ToolbarComponent)
};

// Content area below the toolbar. Hosts the real mixer and rack views plus
// lightweight placeholders for the views later tasks will build out. Default is Rack.
class ViewRouter final : public juce::Component {
public:
    ViewRouter(AudioEngine& engine, MixerComponent& mixerView);

    void setView(AppView view);
    AppView getView() const { return currentView; }
    void refreshViews();
    void refreshSavesView();
    void clearMixerDirty() noexcept { clearViewDirty(AppView::Mixer); }
    void markMixerDirty() noexcept { markViewDirty(AppView::Mixer); }
    void setLiveScene(const juce::String& saveName, int sceneIndex) {
        savesView.setLiveScene(saveName, sceneIndex);
    }
    // Device state changed underneath the strips (a background open finished):
    // refresh the device readouts in place so a missing device shows red.
    void refreshDeviceStrips();
    // Everything that shows a fader or an open effect window follows the engine.
    void refreshControlValues() {
        mixerView.refreshControlValues();
        rackView.refreshControlValues();
        ioView.refreshControlValues();
    }
    // One cached-meter/device/routing snapshot per tick shared by every view's
    // warning bar; no scene capture and no audio/mix changes.
    void refreshWarnings();
    // Structural catch-up for the peer window: a strip add/remove this
    // board did not apply (peer of a narrow onStripStructureChanged path).
    // Gives this window's strip boards the same rebuild-or-clear treatment
    // refreshViews(true) gives the originator's, without touching views
    // (the regular fan-out already covered those). There is no narrow path
    // here: reading a strip bound to a removed channel is a use-after-free.
    void syncStripBoards();
    // The main window computes warnings once per visible tick and shares the
    // same result with both routers; hidden views receive it when shown.
    void applyWarnings(const pluginrack::SafetyWarnings& warnings);
    bool showsWarnings() const noexcept;
    SettingsView& getSettingsView() { return settingsView; }
    RackView& getRackView() { return rackView; }
    PatchesView& getPatchesView() { return patchesView; }
    SavesView& getSavesView() { return savesView; }
    RecordView& getRecordView() { return recordView; }
    void resized() override;

    // Fired when this router changes view, with the previous view: the host
    // syncs the toolbar and enforces controller/main view exclusivity.
    // Unwired while the router sets its initial view in the constructor.
    std::function<void(AppView, AppView)> onViewChanged;
    std::function<void()> onStructureChanged;
    // Fired when the Saves view loads a save, so the host can mark it as
    // the active save the toolbar Save button overwrites.
    std::function<void(const juce::String&)> onSaveLoaded;
    // Fired when this router applied a narrow change itself (I/O strip or
    // insert edit) and the peer window must mirror it. Wired by the host to
    // the peer's guarded refresh; marking and rebuilding are local state, so
    // there is no bounce back.
    std::function<void()> onMirrorPeer;
    // Fired when this router applied a strip add/remove itself and the peer
    // window's boards must rebuild-or-clear instead of re-reading rows.
    // Wired by the host to the peer's syncStripBoards.
    std::function<void()> onMirrorPeerStructure;
    // Fired when the user picks a channel/output in this router's Mixer or
    // I/O view. The host can mirror the pick into the peer window's rack so
    // a tablet follows the main session's selection. Only the main window
    // wires it: the controller's own picks stay local.
    std::function<void(int, bool)> onSelectionMirrored;
    // Fired before a Mixer/I/O double-click or dock jump opens a rack page.
    // Returning true claims the jump (racks-only mode opens it on the
    // controller's rack instead of this router's). Insert id 0 means the
    // jump shows the page without docking an editor.
    std::function<bool(int, bool, std::uint32_t)> onRackJumpRequested;
    // A save was renamed (old, new) or deleted (old, {}). The host keeps the
    // toolbar's active save name pointing at a file that still exists.
    std::function<void(const juce::String&, const juce::String&)> onSaveIdentityChanged;
    // Wired by MainComponent to its synchronous scene apply. The Saves view
    // parses save files but never touches the engine: restoreScene mutates
    // plugins and JUCE components that belong to the message thread, so the
    // load request round-trips through the host.
    // onRestoreRequested starts a staged restore and returns an immediate
    // error, or {} when the load started; the completion receives the plugin
    // load errors once the commit lands.
    std::function<juce::String(const pluginrack::Scene&,
                               std::function<void(const juce::String&)>)>
        onRestoreRequested;
    // Recalls one snapshot from a save shown on the Saves page. saveName is
    // empty for the autosave row. Same contract as onRestoreRequested.
    std::function<juce::String(const juce::String&, int,
                               std::function<void(const juce::String&)>)>
        onRecallSceneRequested;
    // Deletes one snapshot from the loaded save. Returns an immediate error.
    std::function<juce::String(const juce::String&, int)> onDeleteSceneRequested;
    // Marks one snapshot as the scene the save opens next time.
    std::function<juce::String(const juce::String&, int)> onSetDefaultSceneRequested;
    std::function<juce::String(const juce::String&, int, const juce::String&)>
        onRenameSceneRequested;
    std::function<juce::String(const juce::String&, int)> onDuplicateSceneRequested;
    std::function<juce::String(const juce::String&, int, int)> onMoveSceneRequested;

    // MainComponent calls this before engine strip mutation: every rack editor
    // is backed by a strip's plugin instance, and an editor whose processor
    // dies first is unsafe to delete. This must be synchronous - a queued
    // timer would run after restoreScene has freed the processor.
    void releaseDockedEditor() {
        rackView.releaseEditorsNow();
    }
    // Closes every editor and effect window on this window's boards. Called
    // from the engine's pre-commit hook: the windows hold Channel&/Output&
    // refs into the strips the swap is about to free.
    void releaseSceneSwapEditors();
    // The same for one strip that is about to be removed.
    void releaseStrip(std::uint32_t id, bool isChannel);
    void releaseOrphanedEditor() { rackView.releaseOrphanedDockedEditor(); }
    // Mirrors a narrow local change to the peer window. No-op until the host
    // wires onMirrorPeer in setPeer.
    void mirrorToPeer() {
        if (onMirrorPeer) onMirrorPeer();
    }
    // Mirrors a strip add/remove to the peer window's boards. Chain edits
    // keep every channel alive so the narrow path is safe for them; a
    // removed channel frees its object, so the peer must rebuild-or-clear
    // instead of re-reading rows. No-op until the host wires
    // onMirrorPeerStructure in setPeer.
    void mirrorPeerStructure() {
        if (onMirrorPeerStructure) onMirrorPeerStructure();
    }

private:
    static constexpr std::uint32_t viewBit(AppView view) noexcept {
        return std::uint32_t{1} << static_cast<std::uint32_t>(view);
    }
    void markViewDirty(AppView view) noexcept { dirtyViews_ |= viewBit(view); }
    bool isViewDirty(AppView view) const noexcept { return (dirtyViews_ & viewBit(view)) != 0u; }
    void clearViewDirty(AppView view) noexcept { dirtyViews_ &= ~viewBit(view); }
    void markOtherViewsDirty(AppView activeView) noexcept;
    void applyWarningsToCurrentView();

    AudioEngine& audioEngine;
    MixerComponent& mixerView;
    RackView rackView;
    PatchesView patchesView;
    IoView ioView;
    SavesView savesView;
    SettingsView settingsView;
    RecordView recordView;
    AppView currentView = AppView::Rack;
    pluginrack::SafetyWarnings cachedWarnings_;
    std::uint32_t dirtyViews_ = 0x3Fu;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ViewRouter)
};

class UpdateCheck;

class MainComponent final : public juce::Component, private juce::Timer {
public:
    MainComponent();
    // Controller (second-window) form: shares the main window's engine and
    // mirrors its views. Never opens devices, never writes saves. Takes a
    // pointer so the default constructor can delegate with nullptr (owned
    // engine) while the controller passes the shared one.
    MainComponent(AudioEngine* sharedEngine, bool controller);
    ~MainComponent() override;

    void resized() override;
    void paint(juce::Graphics& g) override;
    void paintOverChildren(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void selectView(AppView view);
    // Visual-diagnostics support for --screenshot; production UI does not
    // expose these helpers to users.
    const std::vector<std::unique_ptr<AudioEngine::Channel>>& getChannelsForDiagnostics();
    juce::Component* focusDiagnosticsEffect(pluginrack::ChainItemType type);
    // Loads a named save exactly like the Saves view does, for --test-load-save.
    // Reproduces scene-swap lifecycle crashes without driving the UI.
    juce::String loadSaveForDiagnostics(const juce::String& name);
    void feedDiagnosticsSignal(int numBins, double sampleRateHz);
    void saveSceneOnExit();
    void initialiseAudio();
    // Safe mode is a one-session, process-local read-only recovery state:
    // plugin scans/loads/editors and every session write are refused.
    bool isSafeMode() const;
    bool blocksSessionWrites() const;
    bool blocksRecoveryWrites() const;
    bool exitCountsAsClean() const;
    void enableSafeModeForSession();
    void startSafeModeSession(const juce::String& reason = {});
    // On failed recovery: offer a safe-mode session, or run continueNormally.
    void offerSafeModeAfterFailedRecovery(const juce::String& failure,
                                          std::function<void()> startSafe,
                                          std::function<void()> continueNormally);
    SettingsView& settings() { return router.getSettingsView(); }
    RecordView& recordTab() { return router.getRecordView(); }
    RackView& rack() { return router.getRackView(); }
    AudioEngine& engine() { return audioEngine; }
    bool isController() const { return isController_; }
    // Racks-only mode: the controller keeps Racks alone and the main window
    // leaves it; main-side dock jumps open on the controller instead.
    // Order is fixed, not entry-point dependent: the main window leaves
    // Racks before the controller claims it, so the exclusivity swap never
    // fires in between.
    void setControllerRacksOnly(bool on) {
        if (controllerRacksOnly_ == on
            && (peer_ == nullptr || peer_->controllerRacksOnly_ == on))
            return;
        controllerRacksOnly_ = on;
        if (peer_ != nullptr) peer_->controllerRacksOnly_ = on;
        MainComponent* main = isController_ ? peer_ : this;
        MainComponent* controller = isController_ ? this : peer_;
        if (main != nullptr) main->applyRacksOnlyMain();
        if (controller != nullptr) controller->applyRacksOnlyController();
    }
    void setPeer(MainComponent* peer) {
        peer_ = peer;
        // Narrow ViewRouter changes (I/O strip, insert edits) reach the peer
        // through here. Chain edits never destroy channels, so no rebuild.
        // The peer's guarded refresh stops any bounce.
        router.onMirrorPeer = [peer] {
            if (peer != nullptr) peer->refreshViewsFromPeer(/*rebuildMixer=*/false);
        };
        // Strip add/remove the peer's boards did not apply: they rebuild
        // or clear instead of re-reading rows bound to freed channels.
        router.onMirrorPeerStructure = [peer] {
            if (peer != nullptr) peer->router.syncStripBoards();
        };
        if (!isController_ && peer_ != nullptr) {
            // View exclusivity starts here: the controller toolbar locks
            // Racks while main shows it, and the controller moves off it
            // when both open on it. Other views render in both windows.
            peer_->toolbar.setLockedView(router.getView());
            if (racksConflict(peer_->router.getView(), router.getView()))
                peer_->selectView(controllerRackFallback());
        }
    }
    // Fan-out entry for the peer window: mirrors this window's refresh,
    // including the board rebuild when the change was structural. A rebuild
    // is what drops stale strips; skipping it left the peer reading freed
    // channels (crash 2026-12-14 in buildChainRows).
    void refreshViewsFromPeer(bool rebuildMixer);
    // Racks is the only exclusive view: it renders in one window at a
    // time, while Mixer, IO and Patches render in both.
    static AppView controllerRackFallback();
    static bool racksConflict(AppView controllerView, AppView mainView);
    // Mirrors the main window's scene list into the controller toolbar.
    void syncScenesFrom(const MainComponent& main);
    // A recall issued on the controller lands on the main window too, so the
    // selector, Save button and dirty prompt agree on both windows.
    void mirrorRecallFrom(const MainComponent& controller);
    std::function<void()> onOpenSecondWindow;
    std::function<void()> onSceneListChanged;

private:
    // The live rig as one capture started reading it: what a save wrote, and
    // the counters that tell which edits came later.
    struct CaptureMark {
        autosave::Fingerprint structure;
        juce::uint64 structureRevision = 0;
        juce::uint64 pluginRevision = 0;
    };

    void saveScene();
    void saveSceneAs();
    void saveScenePrompt(const juce::String& initialName);
    // Completion of the staged autosave capture started by autosaveIfChanged.
    void finishAutosave(pluginrack::Scene scene, bool unchangedSinceCapture);
    // Snapshot: captures the live mix under a name into the active save.
    void captureSnapshot();
    void captureSnapshotWithLive(pluginrack::Scene live, const CaptureMark& mark);
    // Recalls a stored mix tree on top of the live device base.
    void recallScene(int index);
    // Shared by the toolbar selector and the Saves page. Returns the immediate
    // start error, or {} when the recall started; onFinished receives plugin
    // load errors.
    juce::String recallSceneAt(int index, std::function<void(const juce::String&)> onFinished);
    // Recalls a snapshot listed under any save on the Saves page. The active
    // save recalls in place; another save is loaded at that scene first.
    juce::String recallSavedScene(const juce::String& saveName, int sceneIndex,
                                  std::function<void(const juce::String&)> finished);

    // Headless measurement harness: `--recall-probe "<save>" <sceneIndex>`
    // recalls one scene through the same path the toolbar uses, prints the
    // elapsed time, peak working set and render telemetry as one line on
    // stdout, then quits. It exists because the Saves list and the scene
    // selector cannot be driven through the Windows accessibility layer, so a
    // before/after comparison could not be reproduced by hand or by script.
    void startRecallProbeIfRequested();
    void finishRecallProbe(const juce::String& result);
    // Deletes one snapshot from the loaded save's stored document. The live
    // mix is untouched; only the file and the listed scenes change.
    juce::String deleteSceneFromSave(const juce::String& saveName, int sceneIndex);
    // Marks one snapshot as the save's default (the scene opened on load).
    // Only the loaded save can change it; the file is rewritten immediately.
    juce::String setDefaultSceneFromSave(const juce::String& saveName, int sceneIndex);
    // Rename, copy, or move a snapshot inside the loaded save. These edit only
    // the stored document; the live mix and base are untouched.
    juce::String renameSceneInSave(const juce::String& saveName, int sceneIndex,
                                   const juce::String& newName);
    juce::String duplicateSceneInSave(const juce::String& saveName, int sceneIndex);
    juce::String moveSceneInSave(const juce::String& saveName, int sceneIndex, int delta);
    // Writes the current session (base) plus the scene list to the active save,
    // or to the last-session autosave when the save is untitled.
    juce::String writeActiveDocument(bool updateActiveScene);
    // Writes a document from an already captured base. Callers that must not
    // freeze use captureLiveSceneAsync() first.
    juce::String writeActiveDocumentFromBase(pluginrack::Scene base, bool updateActiveScene);
    // Captures plugin state one insert at a time with a modal progress window.
    void captureLiveSceneAsync(
        std::function<void(pluginrack::Scene, const CaptureMark&)> done);
    // Builds the document every write path uses: name, base and scenes with
    // references to strips the base no longer has already dropped.
    pluginrack::SceneDocument makeDocumentForWrite(pluginrack::Scene base) const;
    // The autosave always holds exactly one Default taken from this rig, even
    // while a named save is the active identity.
    pluginrack::SceneDocument makeAutosaveDocument(pluginrack::Scene base) const;
    void refreshSceneSelector();
    void adoptDocumentForName(const juce::String& name);
    void adoptLastDocument();
    // Captures the live rig together with the save identity, snapshots and
    // dirty flag it belongs to, for the one-level undo slot.
    SceneBridge::SessionUndo captureUndoState(pluginrack::Scene scene) const;
    // Puts back the rig, save identity and snapshots from before the most
    // recent load. One level only; it covers the "I loaded the wrong save"
    // mistake without introducing a full undo stack during a live session.
    void undoLastLoad();
    // For a load or recall that is refused after its own dialog, when there is
    // no caller left to return the error to.
    void reportNotStarted(const juce::String& error,
                          const std::function<void(const juce::String&)>& onFinished);
    // True while a staged restore owns the rig: a save then would capture the
    // half-replaced strips, so the caller shows the message and stops.
    bool refuseSaveWhileRestoring();
    bool refuseWriteInSafeMode();
    void queuePluginScan();
    void flushPendingPluginScan();
    void startPluginScan();
    void showSafeModeReason(const juce::String& reason);
    // Debounced autosave: a cheap poll notices edits, then last.json is
    // written once, 30 seconds after the last edit, so a process that never
    // reaches shutdown() still leaves the session on disk.
    void pollSceneChanges();
    // Slow full-scene comparison for plugins that change state without
    // notifying a parameter (preset load, program change).
    void checkFullSceneSafetyNet();
    // Compares one look with the safety net's baseline and marks the session
    // unsaved when it moved.
    void noteSafetyNetLook(const autosave::Observation& now);
    // Writes last.json once the debounce expires, unless the scene already
    // matches what is on disk.
    void autosaveIfChanged();
    // A load or recall put another rig in place: it is the new baseline of the
    // change checks, not an edit.
    void noteRigReplaced();
    // The live rig is newer than last.json, the file crash recovery restores.
    void armSessionAutosave();
    // The active named save now holds the rig as it was at the mark.
    void noteNamedSaveWritten(const CaptureMark& saved);
    // Reads every plugin's state one insert per message turn, so the window
    // keeps painting between plugins. onDone is skipped when another rig went
    // live meanwhile: what was read then mixes the two.
    void captureRigInTurns(std::function<void(pluginrack::Scene)> onDone);
    void loadScene(bool showMissingMessage);
    // Crash recovery: restores the newest last-scene file after an unclean
    // exit, or starts the normal startup scene when the user declines.
    void restoreCrashedSession();
    void startNormalSession();
    // Applies a parsed scene synchronously and returns plugin load errors.
    // Diagnostics and tests use this blocking form; the UI goes through
    // applySceneAsync below so slow plugins do not freeze the window.
    juce::String applyScene(const pluginrack::Scene& scene, bool openDevicesNow = true);
    // Staged variant for user-initiated loads: the engine instantiates one
    // plugin per message-loop turn and calls onFinished when the swap lands.
    // Returns an immediate error when a load is already running or audio is
    // still starting up.
    juce::String applySceneAsync(const pluginrack::Scene& scene, bool openDevicesNow,
                                 std::function<void(const juce::String&)> onFinished,
                                 bool keepClockRunning = false,
                                 const pluginrack::Scene* liveScene = nullptr,
                                 bool captureUndo = true);
    void showMenu();
    // Support entries are their own helper so the first-run guide can be added
    // or removed without touching the rest of the menu.
    void addSupportMenuItems(juce::PopupMenu& menu);
    void exportDiagnostics();
    void checkForUpdates();
    void pollUpdateCheck();
    // Help submenu, kept out of showMenu so each support action can add its
    // own entries where it lives.
    juce::PopupMenu buildHelpMenu();
    void showGuide(guide::Topic topic, bool firstRun = false);
    void maybeShowFirstRunGuide();
    // Loads a muted example rig after confirmation, through the same staged
    // restore (and one-level undo) a save load uses.
    void loadExampleRig(const guide::ExampleRig& example);
    void resetToDefaults();
    // The live rig no longer belongs to a save: Save asks for a name.
    void leaveSave();
    // Runs `proceed` at once, or after a yes when the save has unsaved changes.
    void askBeforeDiscarding(const juce::String& action, std::function<void()> proceed);
    // Edits are noticed on the main window only; the controller asks there.
    void mirrorUnsavedMark() {
        if (isController_ && peer_ != nullptr) namedSaveDirty_ = peer_->namedSaveDirty_;
    }
    // Only the main window can undo a load, so a recall from the controller is
    // kept there too.
    SceneBridge::SessionUndoSlot& undoSlot() {
        return isController_ && peer_ != nullptr ? peer_->sessionUndo_ : sessionUndo_;
    }
    void showAudioErrors();
    void refreshViews(bool rebuildMixer = true);
    // Releases both windows' docked editors and effect windows. Must run
    // immediately before strips are swapped or removed.
    void releaseEditorsForSceneSwap();
    // Device-health readout refresh on both windows: the controller never
    // probes, but it displays the same strips.
    void refreshDeviceStripsBoth();
    // Main window only: samples warnings when a warning view is actually
    // showing and shares one result with the controller window.
    void refreshWarningsIfVisible();
    void showError(const juce::String& message);
    void timerCallback() override;
    void updateRecordReadout();

    std::unique_ptr<juce::FileChooser> fileChooser;
    std::unique_ptr<AudioEngine> ownedEngine;
    AudioEngine& audioEngine;
    MixerComponent mixer;
    ToolbarComponent toolbar;
    ViewRouter router;
    // Name of the save the Save button overwrites. Set when a scene is
    // loaded or saved by name; empty means "untitled, ask for a name".
    juce::String activeSaveName_;
    // The rig and save identity captured just before the last load, for
    // one-level undo.
    SceneBridge::SessionUndoSlot sessionUndo_;
    // The guide window, owned per MainComponent so the controller's copy
    // cannot reuse the main window's guide (or its example policy).
    std::unique_ptr<juce::DocumentWindow> guideWindow_;
    // The first-run check has an answer for this session (shown or suppressed).
    bool firstRunGuideResolved_ = false;
    // Set while the discard-changes confirmation is calling back into recall,
    // so the same prompt is not shown again.
    bool suppressRecallDirtyPrompt_ = false;
    // Set for the one re-entry after the user confirms discarding unsaved
    // edits when recalling a snapshot from another save.
    bool suppressCrossSaveDirtyPrompt_ = false;
    // Mix scenes stored in the active save. Scenes belong to their save and
    // are never applied to another one.
    std::vector<pluginrack::Scene> scenes_;
    int activeScene_ = -1;
    int defaultScene_ = 0;
    double smoothedLatencyMs = -1.0;
    static constexpr int kGlitchNoticeTicks = 240; // one minute
    int glitchNoticeTicks_ = 0;
    std::uint64_t glitchesSeen_ = 0;
    std::atomic<bool> sceneLoading_{false};
    // One manual update check at a time; cleared when the result is handled.
    std::atomic<bool> updateCheckInFlight_{false};
    std::unique_ptr<UpdateCheck> updateCheck_;
    // True only for a scene recall, not a full save load: Cancel in the
    // toolbar must not abort startup or a crash restore.
    std::atomic<bool> recallInProgress_{false};
    // Counts UI ticks between device-availability checks (see timerCallback).
    int availabilityTicks_ = 0;
    // Autosave is a debounce: the cheap poll notices an edit (a structural
    // change or a knob moved inside a plugin editor) and the scene is written
    // once it has been quiet (see autosave::Schedule). The full-scene check is a
    // slow safety net for plugins that change state without notifying a
    // parameter. The saved fingerprint stops a redundant write when an edit is
    // undone back to what is already on disk.
    double nextScenePollMs_ = 0.0;
    double nextFullSceneCheckMs_ = 0.0;
    // Deep safety-net checks (which ask every plugin for its state blob) run
    // less often than the cheap structural pass; a hung plugin must not block
    // the message thread every 30 seconds.
    int fullSceneChecks_ = 0;
    autosave::Schedule autosaveSchedule_;
    // One staged state capture at a time: it spans several message turns, and
    // the 4 Hz timer would otherwise start a second one over the first.
    bool stateCaptureInFlight_ = false;
    // Counts the rigs a load or recall put in place.
    std::uint64_t rigGeneration_ = 0;
    // The mix as it was loaded, until the first poll once its devices are open.
    std::optional<autosave::Fingerprint> loadedMix_;
    // Edits not yet in the active *named* save. Autosave writes the session
    // snapshot, not the named file, so it must never clear this flag.
    bool namedSaveDirty_ = false;

    // Set from the command line; consumed once the session is up.
    juce::String recallProbeSave_;
    int recallProbeScene_ = -1;
    bool recallProbePending_ = false;
    // Any --recall-probe run is headless: there is nobody to dismiss an alert,
    // so showError logs instead of stopping on a modal that would wedge it.
    bool headlessProbe_ = false;
    int recallProbePass_ = 0;
    double recallProbeStartMs_ = 0.0;
    // One warning per session when autosave cannot write: a failing validator
    // used to leave the user with no save and only a log line.
    bool autosaveFailureShown_ = false;
    bool haveChangeBaseline_ = false;
    autosave::Fingerprint lastStructure_;
    juce::uint64 lastStructureRevision_ = 0;
    juce::uint64 lastPluginRevision_ = 0;
    // The rig the last autosave wrote with the save it named as its source, and
    // what the safety net saw last.
    std::optional<std::pair<autosave::Fingerprint, juce::String>> lastSaved_;
    autosave::SafetyNet safetyNet_;
    // Startup: the audio restore is queued from the first paint, never from
    // the constructor, so the window is on screen before any device work.
    // Starts the deferred audio start-up and plugin scan once. Called from the
    // first paint, or from the timer if the window never paints (started
    // minimised, behind another window or in the tray).
    void queueDeferredStartup();
    const juce::uint32 constructedAtMs_ = juce::Time::getMillisecondCounter();
    bool audioInitQueued_ = false;
    // Same rule for the plugin scan: it spawns a child process per bundle.
    bool pluginScanQueued_ = false;
    // Startup recovery and failed-recovery decision gate scans and writes
    // explicitly; never inferred from file timestamps during paint re-entry.
    safeMode::RecoveryPhase recoveryPhase_ = safeMode::RecoveryPhase::StartupPending;
    safeMode::PendingPluginScan pendingPluginScan_;
    // Second-window (tablet controller) mode: shares the main window's
    // engine, never opens devices, never writes saves. Selection and current
    // view stay local because every view object is per-window.
    bool isController_ = false;
    MainComponent* peer_ = nullptr;
    // Racks-only mode flag, mirrored to the peer by setControllerRacksOnly.
    bool controllerRacksOnly_ = false;
    void applyRacksOnlyMain();
    void applyRacksOnlyController();
    bool refreshingPeer_ = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MainComponent)
};
