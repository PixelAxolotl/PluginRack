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
    static juce::File getLastSceneFile();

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
    static juce::File getCleanExitMarkerFile();
    static void writeCleanExitMarker();
    static bool hasUncleanAutosave();
    // Restore-attempted marker: written before a crash restore starts and
    // removed on the next clean exit. Still being present at launch means the
    // restored session itself probably crashed the app, so the autosave is set
    // aside instead of being restored into a crash loop.
    static juce::File getRestoreAttemptMarkerFile();
    static void writeRestoreAttemptMarker();
    static void clearRestoreAttemptMarker();
    static bool hasRestoreAttemptMarker();
    // Moves every autosave candidate out of the way (last-crashed-<stamp>-*.json)
    // and returns the first moved file. The sessions are preserved for manual
    // recovery, never deleted on a successful move.
    static juce::File quarantineCrashedAutosave();

    static std::optional<pluginrack::Scene> load(juce::String& errorMessage);
    static std::optional<pluginrack::Scene> load(const juce::File& file, juce::String& errorMessage);
    static std::optional<pluginrack::Scene> loadNamed(const juce::String& name, juce::String& errorMessage);
    static std::optional<pluginrack::Scene> loadLast(juce::String& errorMessage);
    // Loads the user-selected default save if one is set, otherwise the last
    // autosaved scene.
    static std::optional<pluginrack::Scene> loadDefaultOrLast(juce::String& errorMessage);

    // The document forms: the scene list and base travel together. The plain
    // load() calls above still work and return the document's active scene
    // mixed onto its base.
    static std::optional<pluginrack::SceneDocument> loadDocumentNamed(
        const juce::String& name, juce::String& errorMessage);
    static std::optional<pluginrack::SceneDocument> loadDocumentLast(
        juce::String& errorMessage);
    static std::optional<pluginrack::SceneDocument> loadDocumentDefaultOrLast(
        juce::String& errorMessage);
};