#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pluginrack/Scene.h"
#include "pluginrack/SceneValidator.h"

namespace pluginrack {

// Schema 16 turns a save file into a document: one full session (the "base")
// plus mix-only scenes captured from it. A scene never owns device selection,
// input mapping, sample rate, buffer size or audio tuning, so recalling one
// cannot stop or reopen a stream.
inline constexpr int kSceneDocumentSchemaVersion = 16;
inline constexpr std::size_t kMaxSceneDocumentScenes = 32;
inline constexpr std::size_t kMaxSceneDocumentNameLength = 64;

struct SceneDocument {
    int schemaVersion = kSceneDocumentSchemaVersion;
    std::string name;
    // The complete session: devices, strip identity and audio settings.
    Scene base;
    // Mix-only scenes. Each one is applied on top of the live session.
    std::vector<Scene> scenes;
    // -1 means the base is active and no scene is selected.
    int activeScene = -1;

    bool operator==(const SceneDocument&) const = default;
};

struct SceneDocumentLoadResult {
    std::optional<SceneDocument> document; // engaged only when errors is empty
    std::vector<std::string> errors;
};

// Copy everything a scene is allowed to change (levels, inserts, plugin state,
// effects, chain order, routing and the bus set) under `name`. Device fields
// stay in the value but are omitted when the scene is serialized.
Scene captureSceneMix(const Scene& session, std::string name);

// Put a scene's mix onto the live session. Device fields, input mapping, strip
// identity (name, layout, colour), sample rate, buffer size and audio tuning
// come from `session`; levels, inserts, effects, chain, buses and routing come
// from `mix`. Scene strips that no longer exist in the session are ignored.
Scene applySceneMix(const Scene& session, const Scene& mix);

// Drop everything in `mix` that refers to a channel or output the session no
// longer has: whole strips, routes, bus sends, bus routes and side-chain
// sources. Deleting a channel must not make every stored scene unsaveable or
// unloadable.
Scene pruneSceneMix(const Scene& session, Scene mix);

std::string toJson(const SceneDocument& document);
SceneDocumentLoadResult fromJsonDocument(std::string_view text);

// Bring a document under the one-Default rule.
// - autosave: collapse every scene into one Default built from the mix that is
//   active now (or the base when no scene is selected), and select it.
// - named save: an empty list gains Default from the base; otherwise the first
//   scene is renamed Default when no scene carries that name yet. Later scenes
//   keep their names and the active index is preserved (clamped to -1 when it
//   no longer points at a scene).
void normalizeDocumentScenes(SceneDocument& document, bool autosave);

std::vector<SceneError> validateDocument(const SceneDocument& document);

} // namespace pluginrack
