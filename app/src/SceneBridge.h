#pragma once

#include <JuceHeader.h>

#include <optional>
#include <vector>

#include <pluginrack/Scene.h>
#include <pluginrack/SceneDocument.h>

class SceneBridge {
public:
    // The user-saved "default" scene file.
    static juce::File getSceneFile();
    // Directory containing all saved scenes.
    static juce::File getScenesDirectory();
    // The automatically saved scene from the previous session (used as a
    // fallback when no default scene has been saved yet).
    static juce::File getLastSceneFile(const juce::File& scenesDirectory = getScenesDirectory());

    static juce::StringArray getSaveNames();

    static juce::File getSaveFile(const juce::String& name);

    // The file stem a typed name will be stored under, and the validation error
    // for that name. The Save dialog uses both up front so activeSaveName_ is
    // the stem the Saves page can match, not the raw text the user typed.
    static juce::String cleanSaveName(const juce::String& name);
    static juce::String checkSaveName(const juce::String& name, juce::String& clean);

    static juce::String save(const pluginrack::Scene& scene);
    static juce::String save(const pluginrack::Scene& scene, const juce::File& file);
    static juce::String saveNamed(const pluginrack::Scene& scene, const juce::String& name);
    static juce::String saveLast(const pluginrack::Scene& scene);

    // Schema 16 documents carry the session plus its mix scenes. Named saves
    // and the last-session autosave are written as documents so a reopen keeps
    // the scene list.
    static juce::String saveDocumentNamed(const pluginrack::SceneDocument& document,
                                          const juce::String& name);
    static juce::String saveDocumentLast(const pluginrack::SceneDocument& document);

    static bool deleteSave(const juce::String& name);
    static juce::String renameSave(const juce::String& oldName, const juce::String& newName);

    static juce::String getDefaultSaveName();
    static void setDefaultSaveName(const juce::String& name);

    // The exit autosave runs in shutdown(), immediately before the process is
    // terminated, so it cannot open a dialog. The failure is left here instead
    // and shown on the next launch: without it a session that could not be
    // written would silently come back as the previous one.
    static void writeSaveFailureNote(const juce::String& error);
    // Returns the pending note and deletes it, so it is shown exactly once.
    static juce::String takeSaveFailureNote();

    // Clean-exit marker for crash recovery: shutdown() writes it after the
    // exit autosave, so a last-scene file newer than the marker means the
    // process died without exiting cleanly.
    static juce::File getCleanExitMarkerFile(
        const juce::File& scenesDirectory = getScenesDirectory());
    static void writeCleanExitMarker(const juce::File& scenesDirectory = getScenesDirectory());
    static bool hasUncleanAutosave(const juce::File& scenesDirectory = getScenesDirectory());
    // Restore-attempted marker: written before a crash restore starts and
    // cleared when that restore completes or the app exits cleanly. Still
    // present beside an unclean autosave at launch means the startup restore
    // failed or crashed, so the failing autosave is set aside instead of retried.
    static juce::File getRestoreAttemptMarkerFile(
        const juce::File& scenesDirectory = getScenesDirectory());
    static void writeRestoreAttemptMarker(
        const juce::File& scenesDirectory = getScenesDirectory());
    static void clearRestoreAttemptMarker(
        const juce::File& scenesDirectory = getScenesDirectory());
    static bool hasRestoreAttemptMarker(
        const juce::File& scenesDirectory = getScenesDirectory());
    // Moves the failing autosave candidate out of the way
    // (last-crashed-<stamp>-<name>) and returns the moved file. Older
    // candidates such as last.json.bak stay in place as the fallback
    // generation; the moved session is kept for manual recovery, never deleted
    // when the move or copy succeeds.
    static juce::File quarantineCrashedAutosave(
        const juce::File& scenesDirectory = getScenesDirectory());

    // Startup recovery decision in one place so its marker and file rules can
    // be tested without the UI. RestoreCrash: an unclean autosave is waiting
    // and an attempt is now open; the caller loads it and closes the attempt
    // with finishRestoreAttempt. SetAsideFailed: the previous launch opened a
    // restore attempt and never closed it, so the failing autosave was set
    // aside (backup kept) and the caller starts a normal session.
    struct StartupRecovery {
        enum class Action { StartNormal, RestoreCrash, SetAsideFailed };
        Action action = Action::StartNormal;
        juce::File quarantined;
    };
    static StartupRecovery beginStartupRecovery(
        const juce::File& scenesDirectory = getScenesDirectory());
    // Closes the attempt opened by beginStartupRecovery. A completed restore
    // only clears the marker so a later crash is its own crash; a failed
    // restore also sets the failing autosave aside and returns it.
    static juce::File finishRestoreAttempt(
        bool restored, const juce::File& scenesDirectory = getScenesDirectory());
    // Loads the autosave that crash recovery restores: the validated
    // document's base plus active mix (falling back to the older candidate
    // when the newest autosave is damaged) and the named save it came from.
    struct CrashRestore {
        std::optional<pluginrack::Scene> scene;
        juce::String sourceSave;
        juce::String error;
    };
    static CrashRestore loadCrashedSession(
        const juce::File& scenesDirectory = getScenesDirectory());

    // What a load or recall reports when it ends: the plugins it could not
    // restore, or nothing. One of these instead when the rig that was playing is
    // still the live one; kNotStarted is followed by the reason.
    static constexpr const char* kLoadCancelled = "Load cancelled.";
    static constexpr const char* kRecallCancelled = "Scene recall cancelled.";
    static constexpr const char* kNotStarted = "Not started: ";
    static bool rigWasReplaced(const juce::String& result);
    // The reason after kNotStarted, or empty for any other result.
    static juce::String whyNotStarted(const juce::String& result);

    // One-level undo entry: the live rig together with the save identity,
    // snapshots and dirty flag it belonged to. Restoring the rig alone would
    // leave Save pointed at whatever save was loaded since, so all of it is
    // captured and put back together, including sessions with no save name.
    struct SessionUndo {
        pluginrack::Scene scene;
        juce::String saveName;
        std::vector<pluginrack::Scene> scenes;
        int activeScene = -1;
        int defaultScene = 0;
        bool namedSaveDirty = false;
    };
    static void applySessionUndo(const SessionUndo& undo, juce::String& saveName,
                                 std::vector<pluginrack::Scene>& scenes, int& activeScene,
                                 int& defaultScene, bool& namedSaveDirty);
    // Holds the undo entry across staged restores. A restore snapshot becomes
    // the entry only when the restore commits, so a cancelled recall or a
    // restore that cannot start leaves the previous entry in place.
    class SessionUndoSlot {
    public:
        void beginRestore(SessionUndo snapshot);
        void cancelRestore();
        bool finishRestore(const juce::String& restoreResult);
        void commit(SessionUndo snapshot);
        void clear();
        bool available() const noexcept { return current_.has_value(); }
        const SessionUndo& snapshot() const noexcept { return *current_; }
    private:
        std::optional<SessionUndo> current_;
        std::optional<SessionUndo> pending_;
    };

    static std::optional<pluginrack::Scene> load(juce::String& errorMessage);
    static std::optional<pluginrack::Scene> load(const juce::File& file, juce::String& errorMessage);
    static std::optional<pluginrack::Scene> loadNamed(const juce::String& name, juce::String& errorMessage);
    static std::optional<pluginrack::Scene> loadLast(
        juce::String& errorMessage,
        const juce::File& scenesDirectory = getScenesDirectory());
    // Loads the user-selected default save if one is set, otherwise the last
    // autosaved scene.
    static std::optional<pluginrack::Scene> loadDefaultOrLast(juce::String& errorMessage);

    // The document forms: the scene list and base travel together. The plain
    // load() calls above still work and return the document's active scene
    // mixed onto its base.
    static std::optional<pluginrack::SceneDocument> loadDocumentNamed(
        const juce::String& name, juce::String& errorMessage);
    static std::optional<pluginrack::SceneDocument> loadDocumentLast(
        juce::String& errorMessage,
        const juce::File& scenesDirectory = getScenesDirectory());
    static std::optional<pluginrack::SceneDocument> loadDocumentDefaultOrLast(
        juce::String& errorMessage);
};
