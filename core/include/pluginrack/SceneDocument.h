#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "pluginrack/Scene.h"
#include "pluginrack/SceneValidator.h"

namespace pluginrack {

// Schema 17 turns a save file into a document: one full session (the "base")
// plus mix-only scenes captured from it. A scene never owns device selection,
// input mapping, sample rate, buffer size or audio tuning, so recalling one
// cannot stop or reopen a stream. Plugin state blobs are stored once in a
// content-addressed table and referenced by each insert.
inline constexpr int kSceneDocumentSchemaVersion = 18;
inline constexpr std::size_t kMaxSceneDocumentScenes = 32;
inline constexpr std::size_t kMaxSceneDocumentNameLength = 64;

struct SceneDocument {
    int schemaVersion = kSceneDocumentSchemaVersion;
    std::string name;
    // Named save this autosave was written from, when there was one. Crash
    // recovery uses it to restore the save identity (Snapshot and Save).
    std::string sourceSave;
    // The complete session: devices, strip identity and audio settings.
    Scene base;
    // Mix-only scenes. Each one is applied on top of the live session.
    std::vector<Scene> scenes;
    // Scene that opens when this save is loaded. -1 only while there are no
    // scenes; every normalized document with scenes has a valid index.
    int defaultScene = -1;
    // Last scene selected when the save was written. Kept for diagnostics and
    // for a future "resume where I left off" option; loading opens defaultScene.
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

// True when two sessions agree on what a scene leaves out and a person sets:
// strip names and colours, devices, input mapping and audio settings. The
// sample rate and block size follow the device, so they are not compared.
bool sameSessionSetup(const Scene& a, const Scene& b);

// Put a scene's mix onto the live session. Device fields, input mapping, strip
// identity (name, colour), sample rate, buffer size and audio tuning come from
// `session`; levels, layout, record file names, inserts, effects, chain, buses
// and routing come from `mix`. Scene strips that no longer exist in the session
// are ignored.
// Routing for a strip the scene never saw is kept from the session, so a strip
// added after the scene was captured still reaches its outputs and buses.
// A kept session bus-bus edge that would close a cycle against the scene's
// own edges is dropped: the scene wins the conflict instead of merging a
// cycle the validator would refuse.
Scene applySceneMix(const Scene& session, const Scene& mix);

// True when adding fromBusId -> toBusId to edges would close a bus-bus
// cycle (self-loops count). Used at merge points that union a snapshot's
// edges with live ones so two individually valid mixes cannot combine into
// a cycle.
bool busBusEdgeClosesCycle(const std::vector<BusBusSend>& edges,
                           std::uint32_t fromBusId, std::uint32_t toBusId);

// Merge plus validation: the merged scene is returned only when `validate()`
// accepts it. A recall whose layout no longer matches the live input mapping
// (for example a stereo scene on a strip that is now mono with one channel)
// is refused here instead of silencing a channel and breaking the next save.
struct SceneMixResult {
    std::optional<Scene> scene; // engaged only when errors is empty
    std::vector<SceneError> errors;
};

SceneMixResult tryApplySceneMix(const Scene& session, const Scene& mix);

// A mono strip uses exactly one input. A recall can bring a mapping that still
// names two inputs the session has; those extra entries are dead, so truncate
// them to the first input instead of refusing the legal narrowing. Callers that
// copy a live mapping onto a recalled scene must run this again afterwards.
void truncateMonoMappings(Scene& scene);

// True when two scenes produce the same mix: every field copyStripMix moves,
// routing and the bus set. Name, device fields, sample rate, buffer, audio
// tuning, strip names and colour are ignored. Used to skip a recall that would
// not change a sample.
bool sameMix(const Scene& left, const Scene& right);

// Lowercase, trimmed form used to compare scene names case-insensitively.
std::string sceneNameKey(std::string_view name);

// Unicode code points in a scene name. The UI limit and the document validator
// must count the same thing; juce::String::length() counts UTF-16 units.
std::size_t sceneNameLength(std::string_view name);

// Drop everything in `mix` that refers to a channel or output the session no
// longer has: whole strips, routes, bus sends, bus routes and side-chain
// sources. Deleting a channel must not make every stored scene unsaveable or
// unloadable.
Scene pruneSceneMix(const Scene& session, Scene mix);

std::string toJson(const SceneDocument& document);
SceneDocumentLoadResult fromJsonDocument(std::string_view text);

// Bring a document under the one-Default rule and make defaultScene valid.
// - autosave: collapse every scene into one Default built from the mix that is
//   active now (or the base when no scene is selected), and select it.
// - named save: an empty list gains Default from the base; otherwise the first
//   scene is renamed Default when no scene carries that name yet. Later scenes
//   keep their names. A valid defaultScene is kept; otherwise it falls back to
//   Default (or the first scene). Loading selects defaultScene; activeScene is
//   clamped to -1 when it no longer points at a scene.
void normalizeDocumentScenes(SceneDocument& document, bool autosave);

std::vector<SceneError> validateDocument(const SceneDocument& document);

} // namespace pluginrack
