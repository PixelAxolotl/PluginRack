#include "SceneBridge.h"

#include "AppPaths.h"
#include "SafeMode.h"

#include <algorithm>

#include <pluginrack/SceneCodec.h>
#include <pluginrack/SceneDocument.h>
#include <pluginrack/SceneLimits.h>
#include <pluginrack/SceneValidator.h>

namespace {
constexpr int kMaxSaveNameLength = 64;

std::vector<juce::File> lastSceneCandidates(const juce::File& dir) {
    return {
        dir.getChildFile("last.json"),
        dir.getChildFile("last.json.bak"),
        dir.getChildFile("autosave.json"),
        dir.getChildFile("session.json"),
        dir.getChildFile("previous.json"),
        dir.getChildFile("lastscene.json")
    };
}

juce::File restoreCandidateMarkerFile(const juce::File& dir) {
    return dir.getChildFile("restore-candidate.txt");
}

juce::File blockedCandidateMarkerFile(const juce::File& dir) {
    return dir.getChildFile("restore-blocked.txt");
}

// Only a candidate file name is ever trusted back from disk; anything else in
// the marker is ignored rather than treated as a path.
std::optional<juce::File> recordedCandidate(const juce::File& dir) {
    const auto marker = restoreCandidateMarkerFile(dir);
    if (!marker.existsAsFile()) return std::nullopt;
    const auto name = marker.loadFileAsString().trim();
    for (const auto& candidate : lastSceneCandidates(dir)) {
        if (candidate.getFileName() == name) return candidate;
    }
    return std::nullopt;
}

void recordCandidate(const juce::File& dir, const juce::File& file) {
    const auto name = file.getFileName();
    for (const auto& candidate : lastSceneCandidates(dir)) {
        if (candidate.getFileName() == name) {
            restoreCandidateMarkerFile(dir).replaceWithText(name);
            blockedCandidateMarkerFile(dir).deleteFile();
            return;
        }
    }
}

void clearRecordedCandidate(const juce::File& dir) {
    restoreCandidateMarkerFile(dir).deleteFile();
    blockedCandidateMarkerFile(dir).deleteFile();
}

void markCandidateBlocked(const juce::File& dir) {
    blockedCandidateMarkerFile(dir).replaceWithText("blocked");
}

// Blocking starts only after an attempted set-aside leaves the failing file
// in place; a healthy restore still reads its selected candidate normally.
std::optional<juce::File> blockedCandidate(const juce::File& dir) {
    if (!blockedCandidateMarkerFile(dir).existsAsFile()) return std::nullopt;
    const auto recorded = recordedCandidate(dir);
    if (!recorded.has_value() || !recorded->existsAsFile()) return std::nullopt;
    return recorded;
}

std::vector<juce::File> loadableLastCandidates(const juce::File& dir) {
    auto candidates = lastSceneCandidates(dir);
    const auto blocked = blockedCandidate(dir);
    if (!blocked.has_value()) return candidates;
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                    [&blocked](const juce::File& file) {
                                        return file.getFullPathName()
                                               == blocked->getFullPathName();
                                    }),
                     candidates.end());
    return candidates;
}

juce::File saveFailureNoteFile() {
    return SceneBridge::getScenesDirectory().getChildFile("last-save-error.txt");
}

// The single error a save or load refused on, in the form the dialogs show.
juce::String firstValidationError(const pluginrack::Scene& scene) {
    const auto errors = pluginrack::validate(scene);
    if (errors.empty()) return {};
    return "Could not save the scene: " + juce::String(errors.front().message);
}

juce::String firstValidationError(const pluginrack::SceneDocument& document) {
    const auto errors = pluginrack::validateDocument(document);
    if (errors.empty()) return {};
    return "Could not save this session: " + juce::String(errors.front().message);
}

// Serialize once and refuse an oversized document before touching disk. A save
// the loader would reject is worse than a failed save: it would strand every
// scene in the file.
juce::String serializeDocumentForWrite(const pluginrack::SceneDocument& document,
                                       juce::String& json) {
    const auto validationError = firstValidationError(document);
    if (validationError.isNotEmpty()) return validationError;
    std::string text = pluginrack::toJson(document);
    if (text.size() > pluginrack::kMaxSceneDocumentBytes) {
        return "This session is too large to save (" +
               juce::String(static_cast<juce::int64>(text.size())) + " bytes, limit " +
               juce::String(static_cast<juce::int64>(pluginrack::kMaxSceneDocumentBytes)) +
               " bytes). Remove a snapshot or a plugin with a large state.";
    }
    json = juce::String(std::move(text));
    return {};
}

// Parses and validates a save file. A file that is syntactically fine but
// semantically broken must never reach restoreScene(), which trusts what it is
// given.
std::optional<pluginrack::SceneDocument> loadValidatedDocument(
    const juce::File& file, juce::String& errorMessage, bool autosave) {
    errorMessage.clear();
    const auto fileSize = file.getSize();
    if (fileSize < 0 || fileSize > pluginrack::kMaxSceneDocumentBytes) {
        errorMessage = "The saved session is too large.";
        return std::nullopt;
    }
    auto result = pluginrack::fromJsonDocument(file.loadFileAsString().toStdString());
    if (!result.errors.empty()) {
        errorMessage = "Could not load the saved scene: " + juce::String(result.errors.front());
        return std::nullopt;
    }
    if (!result.document.has_value()) {
        errorMessage = "The saved scene is empty.";
        return std::nullopt;
    }
    // Normalize first: the autosave collapses to its active mix, so a stale
    // scene left behind by a deleted channel must not fail validation.
    pluginrack::normalizeDocumentScenes(*result.document, autosave);
    // A save opens its default scene. The autosave only has one scene anyway.
    if (!autosave) result.document->activeScene = result.document->defaultScene;
    const auto errors = pluginrack::validateDocument(*result.document);
    if (!errors.empty()) {
        errorMessage = "Could not load the saved scene: " + juce::String(errors.front().message);
        return std::nullopt;
    }
    return std::move(result.document);
}

std::optional<pluginrack::Scene> loadValidatedScene(const juce::File& file,
                                                    juce::String& errorMessage) {
    auto document = loadValidatedDocument(file, errorMessage, false);
    if (!document.has_value()) return std::nullopt;
    // Trust contract: loadValidatedDocument already validated the merged scene
    // (validateDocument checks every scene mixed with the base), so the raw
    // applySceneMix below replays a known-good mix without a second pass. A
    // caller that bypasses loadValidatedDocument must validate the merged
    // scene itself, as tryApplySceneMix does.
    if (document->activeScene >= 0 &&
        document->activeScene < static_cast<int>(document->scenes.size())) {
        return pluginrack::applySceneMix(
            document->base, document->scenes[static_cast<std::size_t>(document->activeScene)]);
    }
    return std::move(document->base);
}

std::optional<pluginrack::SceneDocument> loadDocumentFromFiles(
    const std::vector<juce::File>& files, juce::String& errorMessage, juce::File* sourceFile) {
    errorMessage.clear();
    juce::String firstError;
    bool anyExisting = false;
    for (const auto& file : files) {
        if (!file.existsAsFile()) continue;
        anyExisting = true;
        juce::String fileError;
        auto document = loadValidatedDocument(file, fileError, true);
        if (!document.has_value()) {
            // Keep looking: a corrupt last.json must not stop the older
            // autosave next to it from restoring the session.
            if (firstError.isEmpty()) firstError = fileError;
            continue;
        }
        if (sourceFile != nullptr) *sourceFile = file;
        return document;
    }
    if (anyExisting && firstError.isNotEmpty()) errorMessage = firstError;
    return std::nullopt;
}

bool isReservedSaveName(const juce::String& name) {
    const juce::String lower = name.toLowerCase();
    // "default" is the scene file SceneBridge::save() writes; a named save of
    // the same name would overwrite or delete it.
    return lower == "last" || lower == "autosave" || lower == "session"
        || lower == "previous" || lower == "lastscene" || lower == "default"
        || lower == "default_save";
}

juce::String sanitizeSaveName(const juce::String& name) {
    juce::String result = name.trim();
    // Strip any path components / extension supplied by the user.
    result = result.replaceCharacter('\\', '_').replaceCharacter('/', '_');
    // Windows rejects these in a file name; replacing them keeps the save
    // from failing with an unexplained create error.
    for (const auto character : juce::String(":*?\"<>|")) {
        result = result.replaceCharacter(character, '_');
    }
    // Trailing dots and spaces are dropped by Windows, so drop them here too.
    while (result.endsWithChar('.') || result.endsWithChar(' ')) {
        result = result.dropLastCharacters(1);
    }
    if (result.endsWithIgnoreCase(".json")) result = result.dropLastCharacters(5);
    return result;
}

bool isWindowsReservedName(const juce::String& name) {
    auto stem = name.upToFirstOccurrenceOf(".", false, false).toLowerCase();
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return true;
    if (stem.length() == 4 && (stem.startsWith("com") || stem.startsWith("lpt")))
        return stem[3] >= '1' && stem[3] <= '9';
    return false;
}

bool isValidSaveName(const juce::String& name) {
    return name.isNotEmpty() && name.length() <= kMaxSaveNameLength
        && !isWindowsReservedName(name);
}

bool sameFileContents(const juce::File& left, const juce::File& right) {
    if (left.getSize() != right.getSize()) return false;
    juce::MemoryBlock leftData, rightData;
    return left.loadFileAsData(leftData) && right.loadFileAsData(rightData)
        && leftData == rightData;
}

juce::String unreadableBackupName(const juce::File& file, int index) {
    return file.getFileName()
        + (index == 1 ? juce::String(".unreadable.bak")
                      : ".unreadable." + juce::String(index) + ".bak");
}

// Keep one generation of a file that is about to be overwritten. The copy is
// staged in a unique sibling and swapped in only after it verifies, so an old
// backup survives a failed copy and an existing unreadable backup holding
// different bytes is never replaced.
juce::String retainGeneration(const juce::File& file, bool readable) {
    if (!file.existsAsFile()) return {};
    const auto temporary = file.getParentDirectory().getChildFile(
        file.getFileName() + ".retain-" + juce::Uuid().toString() + ".tmp");
    if (!file.copyFileTo(temporary)) {
        temporary.deleteFile();
        return "Could not copy \"" + file.getFullPathName() + "\" to a temporary backup.";
    }

    juce::File backup;
    if (readable) {
        backup = file.getSiblingFile(file.getFileName() + ".bak");
    } else {
        for (int index = 1; index <= 1000; ++index) {
            const auto candidate = file.getSiblingFile(unreadableBackupName(file, index));
            if (!candidate.exists()) {
                backup = candidate;
                break;
            }
            if (candidate.existsAsFile() && sameFileContents(file, candidate)) {
                temporary.deleteFile();
                juce::Logger::writeToLog("SceneBridge: retained " + candidate.getFullPathName());
                return {};
            }
        }
        if (backup == juce::File()) {
            temporary.deleteFile();
            return "Could not find a free unreadable backup name for \"" +
                   file.getFullPathName() + "\".";
        }
    }

    if (!temporary.replaceFileIn(backup)) {
        temporary.deleteFile();
        return "Could not store the backup at \"" + backup.getFullPathName() + "\".";
    }
    juce::Logger::writeToLog("SceneBridge: retained " + backup.getFullPathName());
    return {};
}

// Retain the current generation before overwriting it. An unreadable original
// has no other copy, so a retention failure refuses the save; for a readable
// one the old backup stays in place and the save still proceeds.
juce::String retainBeforeOverwrite(const juce::File& file, bool autosave) {
    if (!file.existsAsFile()) return {};
    juce::String existingError;
    const bool readable =
        loadValidatedDocument(file, existingError, autosave).has_value();
    if (const auto error = retainGeneration(file, readable); error.isNotEmpty()) {
        if (!readable) {
            return "Could not save because the existing file could not be retained "
                   "for recovery: " + error;
        }
        juce::Logger::writeToLog("SceneBridge: previous backup kept, rotation failed: " + error);
    }
    return {};
}

// Validate a name the user is about to write under and return the cleaned
// stem. Empty result string means the name was accepted.
juce::String validateSaveName(const juce::String& name, juce::String& clean) {
    if (name.trim().endsWithIgnoreCase(".json"))
        return "The .json extension is added automatically. Please choose a name without it.";
    clean = sanitizeSaveName(name);
    if (clean.isEmpty()) return "Please enter a save name.";
    if (clean.length() > kMaxSaveNameLength)
        return "Save names must be 64 characters or fewer.";
    if (isWindowsReservedName(clean)) return "That name is reserved by Windows.";
    if (isReservedSaveName(clean)) return "That name is reserved. Please choose another.";
    return {};
}

juce::File saveFileIn(const juce::File& dir, const juce::String& name) {
    return dir.getChildFile(sanitizeSaveName(name) + ".json");
}
}

juce::File SceneBridge::getScenesDirectory() {
    return appPaths::file("scenes");
}

juce::File SceneBridge::getSceneFile() {
    return getScenesDirectory().getChildFile("default.json");
}

juce::File SceneBridge::getLastSceneFile(const juce::File& scenesDirectory) {
    for (const auto& file : lastSceneCandidates(scenesDirectory)) {
        if (file.existsAsFile()) return file;
    }
    return lastSceneCandidates(scenesDirectory).front();
}

juce::StringArray SceneBridge::getSaveNames() {
    juce::StringArray names;
    const auto dir = getScenesDirectory();
    if (!dir.exists()) return names;
    // The auto-saved session files and the default scene are not user saves.
    std::vector<juce::File> reserved = lastSceneCandidates(getScenesDirectory());
    reserved.push_back(getSceneFile());
    for (const auto& file : dir.findChildFiles(juce::File::findFiles, false, "*.json")) {
        bool isReserved = false;
        for (const auto& candidate : reserved) {
            if (file.getFullPathName() == candidate.getFullPathName()) {
                isReserved = true;
                break;
            }
        }
        if (isReserved) continue;
        names.add(file.getFileNameWithoutExtension());
    }
    names.sort(true);
    return names;
}

juce::File SceneBridge::getSaveFile(const juce::String& name) {
    return saveFileIn(getScenesDirectory(), name);
}

juce::String SceneBridge::cleanSaveName(const juce::String& name) {
    return sanitizeSaveName(name);
}

juce::String SceneBridge::checkSaveName(const juce::String& name, juce::String& clean) {
    return validateSaveName(name, clean);
}

juce::String SceneBridge::save(const pluginrack::Scene& scene) {
    return save(scene, getSceneFile());
}

juce::String SceneBridge::save(const pluginrack::Scene& scene, const juce::File& file) {
    if (!safeMode::allowsSessionWrites()) return safeMode::kWriteBlockedMessage;
    const auto validationError = firstValidationError(scene);
    if (validationError.isNotEmpty()) return validationError;

    const auto directoryResult = file.getParentDirectory().createDirectory();
    if (directoryResult.failed()) {
        return directoryResult.getErrorMessage();
    }
    if (const auto retainError = retainBeforeOverwrite(file, false); retainError.isNotEmpty())
        return retainError;
    if (!file.replaceWithText(pluginrack::toJson(scene))) {
        return "Could not write the scene to " + file.getFullPathName();
    }
    return {};
}

juce::String SceneBridge::saveNamed(const pluginrack::Scene& scene, const juce::String& name) {
    if (!safeMode::allowsSessionWrites()) return safeMode::kWriteBlockedMessage;
    // "Mix" and "Mix.json" both sanitize to Mix.json, so the second save
    // would overwrite the first without a word.
    juce::String clean;
    if (const auto error = validateSaveName(name, clean); error.isNotEmpty()) return error;

    return save(scene, getSaveFile(clean));
}

juce::String SceneBridge::saveDocumentNamed(const pluginrack::SceneDocument& document,
                                            const juce::String& name) {
    if (!safeMode::allowsSessionWrites()) return safeMode::kWriteBlockedMessage;
    juce::String clean;
    if (const auto error = validateSaveName(name, clean); error.isNotEmpty()) return error;

    juce::String json;
    if (const auto error = serializeDocumentForWrite(document, json); error.isNotEmpty())
        return error;

    const auto file = getSaveFile(clean);
    const auto directoryResult = file.getParentDirectory().createDirectory();
    if (directoryResult.failed()) return directoryResult.getErrorMessage();
    // One previous generation for a named save too. Overwriting a snapshot
    // list is destructive and there is no trash UI yet.
    if (const auto retainError = retainBeforeOverwrite(file, false); retainError.isNotEmpty())
        return retainError;
    if (!file.replaceWithText(json))
        return "Could not write the save to " + file.getFullPathName();
    return {};
}

juce::String SceneBridge::saveDocumentLast(const pluginrack::SceneDocument& document) {
    if (!safeMode::allowsSessionWrites()) return safeMode::kWriteBlockedMessage;
    juce::String json;
    if (const auto error = serializeDocumentForWrite(document, json); error.isNotEmpty())
        return error;

    // One canonical autosave plus one real previous generation. The other old
    // names stay readable but are no longer written, so a bad write cannot
    // poison five files at once.
    const auto file = lastSceneCandidates(getScenesDirectory()).front();
    const auto directoryResult = file.getParentDirectory().createDirectory();
    if (directoryResult.failed()) return directoryResult.getErrorMessage();
    if (const auto retainError = retainBeforeOverwrite(file, true); retainError.isNotEmpty())
        return retainError;
    if (!file.replaceWithText(json))
        return "Could not write the scene to " + file.getFullPathName();
    // A fresh autosave replaces any earlier failed attempt and its candidate.
    clearRestoreAttemptMarker(getScenesDirectory());
    clearRecordedCandidate(getScenesDirectory());
    return {};
}

juce::String SceneBridge::saveLast(const pluginrack::Scene& scene) {
    if (!safeMode::allowsSessionWrites()) return safeMode::kWriteBlockedMessage;
    const auto validationError = firstValidationError(scene);
    if (validationError.isNotEmpty()) return validationError;

    juce::String firstError;
    bool anySuccess = false;
    for (const auto& file : lastSceneCandidates(getScenesDirectory())) {
        const auto directoryResult = file.getParentDirectory().createDirectory();
        if (directoryResult.failed()) {
            if (firstError.isEmpty()) firstError = directoryResult.getErrorMessage();
            continue;
        }
        if (!file.replaceWithText(pluginrack::toJson(scene))) {
            if (firstError.isEmpty()) firstError = "Could not write the scene to " + file.getFullPathName();
            continue;
        }
        anySuccess = true;
    }
    if (!anySuccess) {
        return firstError.isNotEmpty() ? firstError : "Could not save the scene.";
    }
    return {};
}

bool SceneBridge::deleteSave(const juce::String& name) {
    if (!safeMode::allowsSessionWrites()) return false;
    const auto clean = sanitizeSaveName(name);
    if (clean.isEmpty() || isReservedSaveName(clean)) return false;
    const auto file = getSaveFile(clean);
    if (!file.existsAsFile()) return false;
    // Deleting a save is irreversible; keep one copy for manual recovery.
    juce::String existingError;
    if (loadValidatedDocument(file, existingError, false).has_value()) {
        const auto backup = file.getSiblingFile(file.getFileName() + ".deleted");
        if (backup.existsAsFile()) backup.deleteFile();
        juce::ignoreUnused(file.copyFileTo(backup));
    }
    const bool ok = file.deleteFile();
    if (ok && getDefaultSaveName().equalsIgnoreCase(clean)) setDefaultSaveName({});
    return ok;
}

juce::String SceneBridge::renameSave(const juce::String& oldName, const juce::String& newName) {
    if (!safeMode::allowsSessionWrites()) return safeMode::kWriteBlockedMessage;
    if (newName.trim().endsWithIgnoreCase(".json"))
        return "The .json extension is added automatically. Please choose a name without it.";
    const auto oldClean = sanitizeSaveName(oldName);
    const auto newClean = sanitizeSaveName(newName);
    if (oldClean.isEmpty() || newClean.isEmpty()) return "Please enter a valid name.";
    if (newClean.length() > kMaxSaveNameLength)
        return "Save names must be 64 characters or fewer.";
    if (isWindowsReservedName(newClean))
        return "That name is reserved by Windows.";
    if (isReservedSaveName(newClean)) return "That name is reserved. Please choose another.";
    if (oldClean.equalsIgnoreCase(newClean)) return {};

    const auto oldFile = getSaveFile(oldClean);
    const auto newFile = getSaveFile(newClean);
    if (!oldFile.existsAsFile()) return "The save does not exist.";
    if (newFile.existsAsFile()) return "A save with that name already exists.";

    const auto dirResult = newFile.getParentDirectory().createDirectory();
    if (dirResult.failed()) return dirResult.getErrorMessage();
    if (!oldFile.moveFileTo(newFile)) return "Could not rename the save.";

    if (getDefaultSaveName().equalsIgnoreCase(oldClean)) setDefaultSaveName(newClean);
    return {};
}

juce::String SceneBridge::getDefaultSaveName() {
    const auto file = getScenesDirectory().getChildFile("default_save.txt");
    if (!file.existsAsFile()) return {};
    return file.loadFileAsString().trim();
}

void SceneBridge::setDefaultSaveName(const juce::String& name) {
    if (!safeMode::allowsSessionWrites()) return;
    const auto dirResult = getScenesDirectory().createDirectory();
    if (dirResult.failed()) return;
    const auto file = getScenesDirectory().getChildFile("default_save.txt");
    if (name.trim().isEmpty()) {
        file.deleteFile();
        return;
    }
    file.replaceWithText(sanitizeSaveName(name));
}

void SceneBridge::writeSaveFailureNote(const juce::String& error) {
    if (!safeMode::allowsRecoveryWrites()) return;
    const auto directoryResult = getScenesDirectory().createDirectory();
    if (directoryResult.failed()) return;
    saveFailureNoteFile().replaceWithText(error.substring(0, 4096));
}

juce::String SceneBridge::takeSaveFailureNote() {
    if (!safeMode::allowsRecoveryWrites()) return {};
    const auto file = saveFailureNoteFile();
    if (!file.existsAsFile()) return {};
    const auto note = file.loadFileAsString().trim();
    file.deleteFile();
    return note;
}

juce::File SceneBridge::getCleanExitMarkerFile(const juce::File& scenesDirectory) {
    return scenesDirectory.getChildFile("clean-exit.txt");
}

void SceneBridge::writeCleanExitMarker(const juce::File& scenesDirectory) {
    if (!safeMode::allowsRecoveryWrites()) return;
    const auto directoryResult = scenesDirectory.createDirectory();
    if (directoryResult.failed()) return;
    getCleanExitMarkerFile(scenesDirectory).replaceWithText(
        juce::String(juce::Time::currentTimeMillis()));
}

bool SceneBridge::hasUncleanAutosave(const juce::File& scenesDirectory) {
    // No marker (first run, or an install from before the marker existed) is
    // treated as a clean state: assuming a crash there would restore on every
    // upgrade. The only cost is a crash before the first clean exit on the new
    // version restores silently.
    const auto marker = getCleanExitMarkerFile(scenesDirectory);
    if (!marker.existsAsFile()) return false;
    const auto last = getLastSceneFile(scenesDirectory);
    if (!last.existsAsFile()) return false;
    return last.getLastModificationTime() > marker.getLastModificationTime();
}

juce::File SceneBridge::getRestoreAttemptMarkerFile(const juce::File& scenesDirectory) {
    return scenesDirectory.getChildFile("restore-attempted.txt");
}

void SceneBridge::writeRestoreAttemptMarker(const juce::File& scenesDirectory) {
    if (!safeMode::allowsRecoveryWrites()) return;
    const auto directoryResult = scenesDirectory.createDirectory();
    if (directoryResult.failed()) return;
    getRestoreAttemptMarkerFile(scenesDirectory).replaceWithText("restore in progress");
}

void SceneBridge::clearRestoreAttemptMarker(const juce::File& scenesDirectory) {
    if (!safeMode::allowsRecoveryWrites()) return;
    getRestoreAttemptMarkerFile(scenesDirectory).deleteFile();
}

bool SceneBridge::hasRestoreAttemptMarker(const juce::File& scenesDirectory) {
    return getRestoreAttemptMarkerFile(scenesDirectory).existsAsFile();
}

juce::File SceneBridge::quarantineCrashedAutosave(const juce::File& scenesDirectory) {
    if (!safeMode::allowsRecoveryWrites()) return {};
    // Only the candidate the failed restore actually selected moves aside; a
    // backup left beside it stays available as the normal fallback.
    auto failing = recordedCandidate(scenesDirectory);
    if (!failing.has_value()) {
        const auto first = getLastSceneFile(scenesDirectory);
        if (!first.existsAsFile()) {
            clearRecordedCandidate(scenesDirectory);
            return {};
        }
        failing = first;
        recordCandidate(scenesDirectory, first);
    }
    if (!failing->existsAsFile()) {
        clearRecordedCandidate(scenesDirectory);
        return {};
    }
    const auto stamp = juce::String(juce::Time::currentTimeMillis());
    juce::File target;
    int attempt = 0;
    do {
        const auto suffix = attempt == 0 ? juce::String() : "-" + juce::String(attempt + 1);
        target = scenesDirectory.getChildFile(
            "last-crashed-" + stamp + suffix + "-" + failing->getFileName());
        ++attempt;
    } while (target.existsAsFile() && attempt < 1000);
    if (failing->moveFileTo(target)) {
        clearRecordedCandidate(scenesDirectory);
        return target;
    }
    if (failing->copyFileTo(target)
        && failing->deleteFile()
        && !failing->existsAsFile()) {
        clearRecordedCandidate(scenesDirectory);
        return target;
    }
    // The source is still in place (move failed and copy either failed or
    // could not delete it): keep its recorded name and mark it blocked so a
    // normal load skips it until the set-aside actually removes the source.
    markCandidateBlocked(scenesDirectory);
    return {};
}

SceneBridge::StartupRecovery SceneBridge::beginStartupRecovery(
    const juce::File& scenesDirectory) {
    StartupRecovery plan;
    if (!safeMode::allowsRecoveryWrites()) return plan;
    if (!hasUncleanAutosave(scenesDirectory)) {
        // Nothing to restore; clear markers whose autosave is already gone.
        clearRestoreAttemptMarker(scenesDirectory);
        clearRecordedCandidate(scenesDirectory);
        return plan;
    }
    if (hasRestoreAttemptMarker(scenesDirectory)) {
        // The previous launch opened a restore and never closed it, so that
        // restore failed or crashed the app. Set aside only the failing
        // autosave (its backup stays) instead of restoring it into a loop.
        plan.action = StartupRecovery::Action::SetAsideFailed;
        plan.quarantined = quarantineCrashedAutosave(scenesDirectory);
        const auto remaining = recordedCandidate(scenesDirectory);
        if (!remaining.has_value() || !remaining->existsAsFile()) {
            clearRestoreAttemptMarker(scenesDirectory);
            clearRecordedCandidate(scenesDirectory);
        }
        return plan;
    }
    writeRestoreAttemptMarker(scenesDirectory);
    clearRecordedCandidate(scenesDirectory);
    plan.action = StartupRecovery::Action::RestoreCrash;
    return plan;
}

juce::File SceneBridge::finishRestoreAttempt(bool restored, const juce::File& scenesDirectory) {
    if (!safeMode::allowsRecoveryWrites()) return {};
    if (restored) {
        // The attempt is complete; a later crash is a new crash, not this one.
        clearRestoreAttemptMarker(scenesDirectory);
        clearRecordedCandidate(scenesDirectory);
        return {};
    }
    // The attempt ended without a restored rig: close it and move the failing
    // candidate aside so the next launch does not try it again.
    auto failing = recordedCandidate(scenesDirectory);
    if (!failing.has_value()) {
        const auto first = getLastSceneFile(scenesDirectory);
        if (first.existsAsFile()) {
            failing = first;
            recordCandidate(scenesDirectory, first);
        }
    }
    const auto quarantined = quarantineCrashedAutosave(scenesDirectory);
    if (failing.has_value() && failing->existsAsFile()) {
        // Move and copy both failed: keep the attempt marker and recorded
        // candidate so the next launch neither retries the restore nor
        // normal-loads the failing file.
        return {};
    }
    clearRestoreAttemptMarker(scenesDirectory);
    clearRecordedCandidate(scenesDirectory);
    return quarantined;
}

SceneBridge::CrashRestore SceneBridge::loadCrashedSession(const juce::File& scenesDirectory) {
    CrashRestore result;
    juce::File documentSource;
    juce::String error;
    auto crashedDocument =
        loadDocumentFromFiles(lastSceneCandidates(scenesDirectory), error, &documentSource);
    if (crashedDocument.has_value() && !crashedDocument->sourceSave.empty()) {
        result.sourceSave = juce::String::fromUTF8(crashedDocument->sourceSave.c_str());
        if (!saveFileIn(scenesDirectory, result.sourceSave).existsAsFile())
            result.sourceSave.clear();
    }
    const auto first = getLastSceneFile(scenesDirectory);
    const bool firstExists = first.existsAsFile();
    juce::File selected = firstExists ? first : juce::File();
    error.clear();
    auto saved = load(first, error);
    if (!saved.has_value() && crashedDocument.has_value()) {
        // last.json can be damaged while the .bak or the document's scene list
        // is still readable. Rebuild the scene the same way the normal loader
        // does: the saved mix over the base, or the base alone when the
        // document has no mix selected.
        const int index = crashedDocument->activeScene;
        if (index >= 0 && index < static_cast<int>(crashedDocument->scenes.size())) {
            saved = pluginrack::applySceneMix(
                crashedDocument->base,
                crashedDocument->scenes[static_cast<std::size_t>(index)]);
        } else {
            saved = crashedDocument->base;
        }
        selected = documentSource;
        error.clear();
    }
    if (selected.getFullPathName().isNotEmpty() && selected.existsAsFile()) {
        recordCandidate(scenesDirectory, selected);
    } else {
        clearRecordedCandidate(scenesDirectory);
    }
    result.scene = std::move(saved);
    if (!result.scene.has_value()) result.error = error;
    return result;
}

bool SceneBridge::rigWasReplaced(const juce::String& result) {
    return !result.startsWith(kLoadCancelled) && !result.startsWith(kRecallCancelled)
        && !result.startsWith(kNotStarted);
}

juce::String SceneBridge::whyNotStarted(const juce::String& result) {
    return result.startsWith(kNotStarted)
               ? result.fromFirstOccurrenceOf(kNotStarted, false, false)
               : juce::String();
}

void SceneBridge::applySessionUndo(const SessionUndo& undo, juce::String& saveName,
                                   std::vector<pluginrack::Scene>& scenes, int& activeScene,
                                   int& defaultScene, bool& namedSaveDirty) {
    saveName = undo.saveName;
    scenes = undo.scenes;
    activeScene = undo.activeScene;
    defaultScene = undo.defaultScene;
    namedSaveDirty = undo.namedSaveDirty;
}

void SceneBridge::SessionUndoSlot::beginRestore(SessionUndo snapshot) {
    pending_ = std::move(snapshot);
}

void SceneBridge::SessionUndoSlot::cancelRestore() {
    pending_.reset();
}

bool SceneBridge::SessionUndoSlot::finishRestore(const juce::String& restoreResult) {
    if (!pending_.has_value()) return false;
    if (!rigWasReplaced(restoreResult)) {
        pending_.reset();
        return false;
    }
    current_ = std::move(*pending_);
    pending_.reset();
    return true;
}

void SceneBridge::SessionUndoSlot::commit(SessionUndo snapshot) {
    current_ = std::move(snapshot);
    pending_.reset();
}

void SceneBridge::SessionUndoSlot::clear() {
    current_.reset();
    pending_.reset();
}

std::optional<pluginrack::Scene> SceneBridge::load(juce::String& errorMessage) {
    return load(getSceneFile(), errorMessage);
}

std::optional<pluginrack::Scene> SceneBridge::load(const juce::File& file, juce::String& errorMessage) {
    errorMessage.clear();
    if (!file.existsAsFile()) {
        return std::nullopt;
    }
    return loadValidatedScene(file, errorMessage);
}

std::optional<pluginrack::Scene> SceneBridge::loadNamed(const juce::String& name, juce::String& errorMessage) {
    const auto clean = sanitizeSaveName(name);
    if (!isValidSaveName(clean)) {
        errorMessage = "Please enter a save name.";
        return std::nullopt;
    }
    return load(getSaveFile(clean), errorMessage);
}

std::optional<pluginrack::Scene> SceneBridge::loadLast(juce::String& errorMessage,
                                                       const juce::File& scenesDirectory) {
    errorMessage.clear();
    juce::String firstError;
    bool anyExisting = false;
    for (const auto& file : loadableLastCandidates(scenesDirectory)) {
        if (!file.existsAsFile()) continue;
        anyExisting = true;
        juce::String fileError;
        auto scene = loadValidatedScene(file, fileError);
        if (!scene.has_value()) {
            // Keep looking: a corrupt last.json must not stop the older
            // autosave next to it from restoring the session.
            if (firstError.isEmpty()) firstError = fileError;
            continue;
        }
        return scene;
    }
    if (anyExisting && firstError.isNotEmpty()) {
        errorMessage = firstError;
    }
    return std::nullopt;
}

std::optional<pluginrack::Scene> SceneBridge::loadDefaultOrLast(juce::String& errorMessage) {
    errorMessage.clear();
    const auto defaultName = getDefaultSaveName();
    if (defaultName.isNotEmpty()) {
        auto scene = loadNamed(defaultName, errorMessage);
        if (!scene.has_value() && errorMessage.isEmpty()) {
            errorMessage = "The selected default save '" + defaultName +
                            "' could not be loaded.";
        }
        return scene;
    }
    return loadLast(errorMessage);
}

std::optional<pluginrack::SceneDocument> SceneBridge::loadDocumentNamed(
    const juce::String& name, juce::String& errorMessage) {
    errorMessage.clear();
    const auto clean = sanitizeSaveName(name);
    if (!isValidSaveName(clean)) {
        errorMessage = "Please enter a save name.";
        return std::nullopt;
    }
    const auto file = getSaveFile(clean);
    if (!file.existsAsFile()) return std::nullopt;
    return loadValidatedDocument(file, errorMessage, false);
}

std::optional<pluginrack::SceneDocument> SceneBridge::loadDocumentLast(
    juce::String& errorMessage, const juce::File& scenesDirectory) {
    return loadDocumentFromFiles(loadableLastCandidates(scenesDirectory), errorMessage, nullptr);
}

std::optional<pluginrack::SceneDocument> SceneBridge::loadDocumentDefaultOrLast(
    juce::String& errorMessage) {
    errorMessage.clear();
    const auto defaultName = getDefaultSaveName();
    if (defaultName.isNotEmpty()) {
        auto document = loadDocumentNamed(defaultName, errorMessage);
        if (!document.has_value() && errorMessage.isEmpty()) {
            errorMessage = "The selected default save '" + defaultName +
                           "' could not be loaded.";
        }
        return document;
    }
    return loadDocumentLast(errorMessage);
}