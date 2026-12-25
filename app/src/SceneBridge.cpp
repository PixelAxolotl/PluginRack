#include "SceneBridge.h"

#include "AppPaths.h"

#include <pluginrack/SceneCodec.h>
#include <pluginrack/SceneDocument.h>
#include <pluginrack/SceneLimits.h>
#include <pluginrack/SceneValidator.h>

namespace {
constexpr int kMaxSaveNameLength = 64;

std::vector<juce::File> lastSceneCandidates() {
    const auto dir = appPaths::file("scenes");
    return {
        dir.getChildFile("last.json"),
        dir.getChildFile("last.json.bak"),
        dir.getChildFile("autosave.json"),
        dir.getChildFile("session.json"),
        dir.getChildFile("previous.json"),
        dir.getChildFile("lastscene.json")
    };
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
}

juce::File SceneBridge::getScenesDirectory() {
    return appPaths::file("scenes");
}

juce::File SceneBridge::getSceneFile() {
    return getScenesDirectory().getChildFile("default.json");
}

juce::File SceneBridge::getLastSceneFile() {
    for (const auto& file : lastSceneCandidates()) {
        if (file.existsAsFile()) return file;
    }
    return lastSceneCandidates().front();
}

juce::StringArray SceneBridge::getSaveNames() {
    juce::StringArray names;
    const auto dir = getScenesDirectory();
    if (!dir.exists()) return names;
    // The auto-saved session files and the default scene are not user saves.
    std::vector<juce::File> reserved = lastSceneCandidates();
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
    return getScenesDirectory().getChildFile(sanitizeSaveName(name) + ".json");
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
    // "Mix" and "Mix.json" both sanitize to Mix.json, so the second save
    // would overwrite the first without a word.
    juce::String clean;
    if (const auto error = validateSaveName(name, clean); error.isNotEmpty()) return error;

    return save(scene, getSaveFile(clean));
}

juce::String SceneBridge::saveDocumentNamed(const pluginrack::SceneDocument& document,
                                            const juce::String& name) {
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
    juce::String json;
    if (const auto error = serializeDocumentForWrite(document, json); error.isNotEmpty())
        return error;

    // One canonical autosave plus one real previous generation. The other old
    // names stay readable but are no longer written, so a bad write cannot
    // poison five files at once.
    const auto file = lastSceneCandidates().front();
    const auto directoryResult = file.getParentDirectory().createDirectory();
    if (directoryResult.failed()) return directoryResult.getErrorMessage();
    if (const auto retainError = retainBeforeOverwrite(file, true); retainError.isNotEmpty())
        return retainError;
    if (!file.replaceWithText(json))
        return "Could not write the scene to " + file.getFullPathName();
    return {};
}

juce::String SceneBridge::saveLast(const pluginrack::Scene& scene) {
    const auto validationError = firstValidationError(scene);
    if (validationError.isNotEmpty()) return validationError;

    juce::String firstError;
    bool anySuccess = false;
    for (const auto& file : lastSceneCandidates()) {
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
    const auto directoryResult = getScenesDirectory().createDirectory();
    if (directoryResult.failed()) return;
    saveFailureNoteFile().replaceWithText(error.substring(0, 4096));
}

juce::String SceneBridge::takeSaveFailureNote() {
    const auto file = saveFailureNoteFile();
    if (!file.existsAsFile()) return {};
    const auto note = file.loadFileAsString().trim();
    file.deleteFile();
    return note;
}

juce::File SceneBridge::getCleanExitMarkerFile() {
    return getScenesDirectory().getChildFile("clean-exit.txt");
}

void SceneBridge::writeCleanExitMarker() {
    const auto directoryResult = getScenesDirectory().createDirectory();
    if (directoryResult.failed()) return;
    getCleanExitMarkerFile().replaceWithText(juce::String(juce::Time::currentTimeMillis()));
}

bool SceneBridge::hasUncleanAutosave() {
    // No marker (first run, or an install from before the marker existed) is
    // treated as a clean state: assuming a crash there would restore on every
    // upgrade. The only cost is a crash before the first clean exit on the new
    // version restores silently.
    const auto marker = getCleanExitMarkerFile();
    if (!marker.existsAsFile()) return false;
    const auto last = getLastSceneFile();
    if (!last.existsAsFile()) return false;
    return last.getLastModificationTime() > marker.getLastModificationTime();
}

juce::File SceneBridge::getRestoreAttemptMarkerFile() {
    return getScenesDirectory().getChildFile("restore-attempted.txt");
}

void SceneBridge::writeRestoreAttemptMarker() {
    const auto directoryResult = getScenesDirectory().createDirectory();
    if (directoryResult.failed()) return;
    getRestoreAttemptMarkerFile().replaceWithText("restore in progress");
}

void SceneBridge::clearRestoreAttemptMarker() {
    getRestoreAttemptMarkerFile().deleteFile();
}

bool SceneBridge::hasRestoreAttemptMarker() {
    return getRestoreAttemptMarkerFile().existsAsFile();
}

juce::File SceneBridge::quarantineCrashedAutosave() {
    // Move every autosave candidate, not just last.json: loadDefaultOrLast
    // walks the same list, so a .bak or a legacy file left behind would
    // hand the crashing session straight back to the next launch.
    const auto stamp = juce::String(juce::Time::currentTimeMillis());
    juce::File primary;
    for (const auto& file : lastSceneCandidates()) {
        if (!file.existsAsFile()) continue;
        auto target = getScenesDirectory().getChildFile(
            "last-crashed-" + stamp + "-" + file.getFileName());
        bool moved = file.moveFileTo(target);
        if (!moved && file.copyFileTo(target)) {
            file.deleteFile();
            moved = true;
        }
        if (!moved && file.existsAsFile()) {
            // Last resort: move and copy both failed. Rename the file out of
            // the candidate list (preserving it when the rename works), and
            // delete it only when even that fails, so a disk error cannot
            // resurrect the crash loop on the next launch.
            auto renamed = getScenesDirectory().getChildFile(
                "quarantined-" + stamp + "-" + file.getFileName());
            if (file.moveFileTo(renamed)) {
                target = renamed;
            } else {
                file.deleteFile();
            }
        }
        if (!primary.existsAsFile() && target.existsAsFile()) {
            primary = target;
        }
    }
    return primary;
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

std::optional<pluginrack::Scene> SceneBridge::loadLast(juce::String& errorMessage) {
    errorMessage.clear();
    juce::String firstError;
    bool anyExisting = false;
    for (const auto& file : lastSceneCandidates()) {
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
    juce::String& errorMessage) {
    errorMessage.clear();
    juce::String firstError;
    bool anyExisting = false;
    for (const auto& file : lastSceneCandidates()) {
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
        return document;
    }
    if (anyExisting && firstError.isNotEmpty()) errorMessage = firstError;
    return std::nullopt;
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