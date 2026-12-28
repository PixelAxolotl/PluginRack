#include "pluginrack/SceneDocument.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "pluginrack/SceneCodec.h"

namespace pluginrack {

bool busBusEdgeClosesCycle(const std::vector<BusBusSend>& edges,
                           std::uint32_t fromBusId, std::uint32_t toBusId) {
    // A path back from toBusId to fromBusId through the kept edges plus the
    // candidate edge itself is a cycle; a self-loop always is one.
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> adj;
    adj.reserve(edges.size() * 2 + 1);
    for (const auto& send : edges) adj[send.fromBusId].push_back(send.toBusId);
    adj[fromBusId].push_back(toBusId);
    std::unordered_map<std::uint32_t, int> state;
    std::function<bool(std::uint32_t)> dfs = [&](std::uint32_t id) -> bool {
        state[id] = 1;
        for (std::uint32_t next : adj[id]) {
            if (state[next] == 1) return true;
            if (state[next] == 0 && dfs(next)) return true;
        }
        state[id] = 2;
        return false;
    };
    for (const auto& [id, _] : adj) {
        if (state[id] == 0 && dfs(id)) return true;
    }
    return false;
}

namespace {

// Everything a scene is allowed to change. Identity fields (id, name, colour)
// and device fields stay with the session that owns the save. Layout and the
// record file name are mix data: a saved scene can widen a mono channel to
// stereo and carry the name its strip records under.
void copyStripMix(Strip& destination, const Strip& source) {
    destination.recordName = source.recordName;
    destination.layout = source.layout;
    destination.gainDb = source.gainDb;
    destination.muted = source.muted;
    destination.inserts = source.inserts;
    destination.effects = source.effects;
    destination.multibandEffects = source.multibandEffects;
    destination.deEsserEffects = source.deEsserEffects;
    destination.limiterEffects = source.limiterEffects;
    destination.feedbackSuppressorEffects = source.feedbackSuppressorEffects;
    destination.spectralDenoiserEffects = source.spectralDenoiserEffects;
    destination.generatorEffects = source.generatorEffects;
    destination.delayEffects = source.delayEffects;
    destination.reverbEffects = source.reverbEffects;
    destination.saturationEffects = source.saturationEffects;
    destination.multibandRtaOffsetDb = source.multibandRtaOffsetDb;
    destination.multibandRtaWeighting = source.multibandRtaWeighting;
    destination.deEsserRtaOffsetDb = source.deEsserRtaOffsetDb;
    destination.deEsserRtaWeighting = source.deEsserRtaWeighting;
    destination.feedbackSuppressorRtaOffsetDb = source.feedbackSuppressorRtaOffsetDb;
    destination.feedbackSuppressorRtaWeighting = source.feedbackSuppressorRtaWeighting;
    destination.chain = source.chain;
    destination.eqEnabled = source.eqEnabled;
    destination.eqBands = source.eqBands;
    destination.eqDelayMs = source.eqDelayMs;
    destination.eqPhaseFlip = source.eqPhaseFlip;
    destination.eqRtaOffsetDb = source.eqRtaOffsetDb;
    destination.eqRtaWeighting = source.eqRtaWeighting;
}

// A stable label for one plugin state blob. The label only has to be unique
// inside one document; a collision gets a numeric suffix before it is used.
std::string pluginStateKey(std::string_view state) {
    std::uint64_t hash = 1469598103934665603ull;
    for (const unsigned char byte : state) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    char text[24];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

void forEachStripJson(nlohmann::json& sceneJson,
                      const std::function<void(nlohmann::json&)>& visit) {
    for (const char* key : {"channels", "outputs", "buses"}) {
        if (!sceneJson.contains(key) || !sceneJson[key].is_array()) continue;
        for (auto& strip : sceneJson[key]) {
            if (strip.is_object()) visit(strip);
        }
    }
}

// Move every insert's pluginState out of the scene into `table`, leaving a
// pluginStateRef behind. Identical blobs across the base and every scene are
// therefore stored once, which is what keeps a document under the load cap.
void extractPluginStates(nlohmann::json& sceneJson, nlohmann::json& table) {
    forEachStripJson(sceneJson, [&](nlohmann::json& strip) {
        if (!strip.contains("inserts") || !strip["inserts"].is_array()) return;
        for (auto& insert : strip["inserts"]) {
            if (!insert.is_object() || !insert.contains("pluginState")) continue;
            if (!insert["pluginState"].is_string()) continue;
            const std::string state = insert["pluginState"].get<std::string>();
            insert.erase("pluginState");
            if (state.empty()) continue;
            std::string key = pluginStateKey(state);
            int suffix = 1;
            while (table.contains(key) && table[key].get<std::string>() != state) {
                key = pluginStateKey(state) + "-" + std::to_string(++suffix);
            }
            table[key] = state;
            insert["pluginStateRef"] = key;
        }
    });
}

bool inlinePluginStates(nlohmann::json& sceneJson, const nlohmann::json& table,
                        std::string& error) {
    bool ok = true;
    forEachStripJson(sceneJson, [&](nlohmann::json& strip) {
        if (!ok) return;
        if (!strip.contains("inserts") || !strip["inserts"].is_array()) return;
        for (auto& insert : strip["inserts"]) {
            if (!insert.is_object() || !insert.contains("pluginStateRef")) continue;
            if (!insert["pluginStateRef"].is_string()) {
                error = "insert pluginStateRef must be a string";
                ok = false;
                return;
            }
            const std::string key = insert["pluginStateRef"].get<std::string>();
            if (!table.contains(key) || !table[key].is_string()) {
                error = "insert references unknown plugin state \"" + key + "\"";
                ok = false;
                return;
            }
            if (insert.contains("pluginState")) {
                error = "insert carries both pluginState and pluginStateRef";
                ok = false;
                return;
            }
            insert["pluginState"] = table[key];
            insert.erase("pluginStateRef");
        }
    });
    return ok;
}

// The mix as JSON: the full scene with every key the save owns removed. The
// reader rejects a scene that carries one of these keys anyway, so a file that
// was written by hand cannot smuggle a device change through a scene.
nlohmann::json sceneMixJson(const Scene& scene, nlohmann::json& table) {
    nlohmann::json json = nlohmann::json::parse(toJson(scene));
    extractPluginStates(json, table);
    json.erase("sampleRate");
    json.erase("bufferFrames");
    json.erase("audio");
    if (json.contains("channels")) {
        for (auto& channel : json["channels"]) {
            channel.erase("sourceKind");
            channel.erase("sourceDeviceId");
            channel.erase("playbackFile");
            channel.erase("playbackLoop");
            channel.erase("inputChannels");
        }
    }
    if (json.contains("outputs")) {
        for (auto& output : json["outputs"]) {
            output.erase("kind");
            output.erase("deviceId");
            output.erase("firstChannel");
        }
    }
    return json;
}

// Return the first device key a scene carries, or an empty string. Checked on
// the raw JSON because the parsed model cannot tell "absent" from "default".
std::string findSceneDeviceKey(const nlohmann::json& sceneJson) {
    if (sceneJson.contains("channels") && sceneJson["channels"].is_array()) {
        for (const auto& channel : sceneJson["channels"]) {
            if (!channel.is_object()) continue;
            for (const char* key : {"sourceKind", "sourceDeviceId", "playbackFile", "playbackLoop", "inputChannels"})
                if (channel.contains(key)) return key;
        }
    }
    if (sceneJson.contains("outputs") && sceneJson["outputs"].is_array()) {
        for (const auto& output : sceneJson["outputs"]) {
            if (!output.is_object()) continue;
            for (const char* key : {"kind", "deviceId", "firstChannel"})
                if (output.contains(key)) return key;
        }
    }
    for (const char* key : {"sampleRate", "bufferFrames", "audio"})
        if (sceneJson.contains(key)) return key;
    return {};
}

void clearIdentity(Scene& scene) {
    scene.name.clear();
    scene.schemaVersion = 0;
    scene.sampleRate = 0.0;
    scene.bufferFrames = 0;
    scene.audio.reset();
    for (Channel& channel : scene.channels) {
        channel.name.clear();
        channel.colourHue = 0.0f;
        channel.sourceKind = SourceKind::Hardware;
        channel.sourceDeviceId.clear();
        channel.playbackFile.clear();
        channel.playbackLoop = false;
        channel.inputChannels.clear();
    }
    for (Output& output : scene.outputs) {
        output.name.clear();
        output.colourHue = 0.0f;
        output.kind = OutputKind::Physical;
        output.deviceId.clear();
        output.firstChannel = 0;
    }
    for (Bus& bus : scene.buses) {
        bus.name.clear();
        bus.colourHue = 0.0f;
    }
}

} // namespace

Scene captureSceneMix(const Scene& session, std::string name) {
    Scene mix = session;
    mix.schemaVersion = kSchemaVersion;
    mix.name = std::move(name);
    // Audio tuning and the device negotiation belong to the save, never to a
    // scene. They are also omitted by sceneMixJson.
    mix.audio.reset();
    return mix;
}

bool sameSessionSetup(const Scene& a, const Scene& b) {
    const auto same = [](const auto& left, const auto& right, auto equal) {
        return left.size() == right.size()
            && std::all_of(left.begin(), left.end(), [&](const auto& strip) {
                   return std::any_of(right.begin(), right.end(), [&](const auto& other) {
                       return strip.id == other.id && strip.name == other.name
                           && strip.colourHue == other.colourHue && equal(strip, other);
                   });
               });
    };
    return a.audio == b.audio
        && same(a.channels, b.channels, [](const Channel& x, const Channel& y) {
               return x.sourceKind == y.sourceKind && x.sourceDeviceId == y.sourceDeviceId
                   && x.playbackFile == y.playbackFile && x.playbackLoop == y.playbackLoop
                   && x.inputChannels == y.inputChannels;
           })
        && same(a.outputs, b.outputs, [](const Output& x, const Output& y) {
               return x.kind == y.kind && x.deviceId == y.deviceId && x.firstChannel == y.firstChannel;
           })
        && same(a.buses, b.buses, [](const Bus&, const Bus&) { return true; });
}

Scene pruneSceneMix(const Scene& session, Scene mix) {
    std::unordered_set<std::uint32_t> channelIds;
    channelIds.reserve(session.channels.size() * 2 + 1);
    for (const Channel& channel : session.channels) channelIds.insert(channel.id);
    std::unordered_set<std::uint32_t> outputIds;
    outputIds.reserve(session.outputs.size() * 2 + 1);
    for (const Output& output : session.outputs) outputIds.insert(output.id);
    std::unordered_set<std::uint32_t> busIds;
    busIds.reserve(mix.buses.size() * 2 + 1);
    for (const Bus& bus : mix.buses) busIds.insert(bus.id);

    std::erase_if(mix.channels, [&](const Channel& channel) {
        return !channelIds.contains(channel.id);
    });
    std::erase_if(mix.outputs, [&](const Output& output) {
        return !outputIds.contains(output.id);
    });

    const auto pruneSideChains = [&](Strip& strip) {
        for (InsertSlot& slot : strip.inserts) {
            bool missing = false;
            switch (slot.sideChainSource) {
                case SideChainSource::Channel:
                    missing = !channelIds.contains(slot.sideChainSourceId);
                    break;
                case SideChainSource::Output:
                    missing = !outputIds.contains(slot.sideChainSourceId);
                    break;
                case SideChainSource::Bus:
                    missing = !busIds.contains(slot.sideChainSourceId);
                    break;
                case SideChainSource::None:
                    break;
            }
            if (missing) {
                slot.sideChainSource = SideChainSource::None;
                slot.sideChainSourceId = 0;
            }
        }
    };
    for (Channel& channel : mix.channels) pruneSideChains(channel);
    for (Output& output : mix.outputs) pruneSideChains(output);
    for (Bus& bus : mix.buses) pruneSideChains(bus);

    std::erase_if(mix.routes, [&](const Route& route) {
        return !channelIds.contains(route.channelId) || !outputIds.contains(route.outputId);
    });
    std::erase_if(mix.busSends, [&](const BusSend& send) {
        return !channelIds.contains(send.channelId) || !busIds.contains(send.busId);
    });
    std::erase_if(mix.busRoutes, [&](const BusRoute& route) {
        return !busIds.contains(route.busId) || !outputIds.contains(route.outputId);
    });
    std::erase_if(mix.busBusSends, [&](const BusBusSend& send) {
        return !busIds.contains(send.fromBusId) || !busIds.contains(send.toBusId);
    });
    return mix;
}

Scene applySceneMix(const Scene& session, const Scene& mix) {
    const Scene pruned = pruneSceneMix(session, mix);

    Scene result = session;
    result.schemaVersion = session.schemaVersion;
    result.sampleRate = session.sampleRate;
    result.bufferFrames = session.bufferFrames;
    result.audio = session.audio;
    if (!pruned.name.empty()) result.name = pruned.name;

    std::unordered_map<std::uint32_t, const Channel*> mixChannels;
    mixChannels.reserve(pruned.channels.size() * 2 + 1);
    for (const Channel& channel : pruned.channels)
        mixChannels.emplace(channel.id, &channel);
    for (Channel& channel : result.channels) {
        const auto found = mixChannels.find(channel.id);
        if (found == mixChannels.end()) continue;
        const Channel& source = *found->second;
        copyStripMix(channel, source);
        channel.trimDb = source.trimDb;
        channel.pan = source.pan;
        channel.soloed = source.soloed;
    }

    std::unordered_map<std::uint32_t, const Output*> mixOutputs;
    mixOutputs.reserve(pruned.outputs.size() * 2 + 1);
    for (const Output& output : pruned.outputs)
        mixOutputs.emplace(output.id, &output);
    for (Output& output : result.outputs) {
        const auto found = mixOutputs.find(output.id);
        if (found == mixOutputs.end()) continue;
        const Output& source = *found->second;
        copyStripMix(output, source);
        output.flipped = source.flipped;
    }

    // A snapshot taken before a monitor was chosen names none. Recalling it
    // keeps the live monitor, so Listen solo never falls back to muting the mix.
    const bool mixNamesMonitor = std::any_of(pruned.outputs.begin(), pruned.outputs.end(),
                                             [](const Output& o) { return o.monitor; });
    if (mixNamesMonitor) {
        for (Output& output : result.outputs) {
            const auto found = mixOutputs.find(output.id);
            output.monitor = found != mixOutputs.end() && found->second->monitor;
        }
    }

    // A scene owns its bus set and the routing between the strips it contains.
    // A strip the scene never saw keeps the live routing instead of going
    // silent: this is the common case after adding a channel to an older save.
    result.buses = pruned.buses;
    result.routes = pruned.routes;
    result.busSends = pruned.busSends;
    result.busRoutes = pruned.busRoutes;
    result.busBusSends = pruned.busBusSends;

    std::unordered_set<std::uint32_t> sceneChannels;
    for (const Channel& channel : pruned.channels) sceneChannels.insert(channel.id);
    std::unordered_set<std::uint32_t> sceneOutputs;
    for (const Output& output : pruned.outputs) sceneOutputs.insert(output.id);
    std::unordered_set<std::uint32_t> sceneBuses;
    for (const Bus& bus : pruned.buses) sceneBuses.insert(bus.id);

    const auto hasRoute = [&](std::uint32_t channelId, std::uint32_t outputId) {
        return std::any_of(result.routes.begin(), result.routes.end(),
                           [&](const Route& route) {
                               return route.channelId == channelId &&
                                      route.outputId == outputId;
                           });
    };
    for (const Route& live : session.routes) {
        if (sceneChannels.contains(live.channelId) && sceneOutputs.contains(live.outputId))
            continue;
        if (hasRoute(live.channelId, live.outputId)) continue;
        result.routes.push_back(live);
    }

    const auto hasBusSend = [&](std::uint32_t channelId, std::uint32_t busId) {
        return std::any_of(result.busSends.begin(), result.busSends.end(),
                           [&](const BusSend& send) {
                               return send.channelId == channelId && send.busId == busId;
                           });
    };
    for (const BusSend& live : session.busSends) {
        // The scene owns which buses exist. A send to a bus it removed stays
        // removed; a send from a channel it never saw keeps working.
        if (!sceneBuses.contains(live.busId) || sceneChannels.contains(live.channelId))
            continue;
        if (hasBusSend(live.channelId, live.busId)) continue;
        result.busSends.push_back(live);
    }

    // Same rule for bus outputs: a scene that never saw an output keeps the
    // live bus route feeding it. The scene's own bus routes still win for
    // outputs it did see.
    const auto hasBusRoute = [&](std::uint32_t busId, std::uint32_t outputId) {
        return std::any_of(result.busRoutes.begin(), result.busRoutes.end(),
                           [&](const BusRoute& route) {
                               return route.busId == busId && route.outputId == outputId;
                           });
    };
    for (const BusRoute& live : session.busRoutes) {
        if (!sceneBuses.contains(live.busId) || sceneOutputs.contains(live.outputId))
            continue;
        if (hasBusRoute(live.busId, live.outputId)) continue;
        result.busRoutes.push_back(live);
    }

    // Bus-bus edges have no keep-live rule: the scene owns its bus set, so
    // a live edge with an endpoint outside it names a strip that no longer
    // exists, and a live edge between two strips the scene owns is routing
    // the scene deliberately drops. Keeping either would resurrect an
    // unwanted cable on recall, or fail validation when the scene's older
    // chain lacks the row the kept edge lands on.
    // A kept live cable can still name a row the recalled chains never had
    // (patched after the snapshot). Refusing the whole recall over one
    // stale landing is wrong; retarget to the delete-path fallbacks so the
    // cable survives at the strip sum instead of failing validation.
    const auto retargetStranded = [&](Tap& tap, std::uint32_t stripId,
                                      const auto& strips, Tap::Kind fallback) {
        if (tap.kind != Tap::Kind::Item) return;
        for (const auto& strip : strips) {
            if (strip.id != stripId) continue;
            if (firstChainItemIndex(strip.chain, tap) < 0) tap.kind = fallback;
            return;
        }
    };
    for (auto& route : result.routes) {
        retargetStranded(route.tap, route.channelId, result.channels, Tap::Kind::Output);
        retargetStranded(route.destTap, route.outputId, result.outputs, Tap::Kind::Input);
    }
    for (auto& send : result.busSends) {
        retargetStranded(send.tap, send.channelId, result.channels, Tap::Kind::Output);
        retargetStranded(send.destTap, send.busId, result.buses, Tap::Kind::Input);
    }
    for (auto& route : result.busRoutes) {
        retargetStranded(route.tap, route.busId, result.buses, Tap::Kind::Output);
        retargetStranded(route.destTap, route.outputId, result.outputs, Tap::Kind::Input);
    }
    return result;
}

void truncateMonoMappings(Scene& scene) {
    for (Channel& channel : scene.channels) {
        if (channel.layout == ChannelLayout::Mono && channel.inputChannels.size() > 1) {
            channel.inputChannels.resize(1);
        }
    }
}

SceneMixResult tryApplySceneMix(const Scene& session, const Scene& mix) {
    SceneMixResult result;
    Scene merged = applySceneMix(session, mix);
    // A snapshot that narrows a strip to mono carries the mapping it was saved
    // with, which can name two inputs the live session still has. Those extra
    // entries are dead for a mono strip; truncating before validation keeps the
    // legal narrowing from being refused as an illegal widen.
    truncateMonoMappings(merged);
    result.errors = validate(merged);
    if (result.errors.empty()) result.scene = std::move(merged);
    return result;
}

bool sameMix(const Scene& left, const Scene& right) {
    Scene a = left;
    Scene b = right;
    clearIdentity(a);
    clearIdentity(b);
    return a == b;
}

// Count Unicode code points, not UTF-8 bytes. The UI limit is characters and a
// 40-character non-ASCII name must not fail validation after it was accepted.
std::size_t sceneNameLength(std::string_view name) {
    std::size_t count = 0;
    for (unsigned char c : name) {
        if ((c & 0xC0) != 0x80) ++count;
    }
    return count;
}

std::string sceneNameKey(std::string_view name) {
    const auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
    std::size_t first = 0;
    std::size_t last = name.size();
    while (first < last && isSpace(static_cast<unsigned char>(name[first]))) ++first;
    while (last > first && isSpace(static_cast<unsigned char>(name[last - 1]))) --last;
    std::string key;
    key.reserve(last - first);
    for (std::size_t i = first; i < last; ++i) {
        key.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(name[i]))));
    }
    return key;
}

std::string toJson(const SceneDocument& document) {
    nlohmann::json table = nlohmann::json::object();
    nlohmann::json scenes = nlohmann::json::array();
    for (const Scene& scene : document.scenes) scenes.push_back(sceneMixJson(scene, table));

    nlohmann::json base = nlohmann::json::parse(toJson(document.base));
    extractPluginStates(base, table);

    nlohmann::json json = {
        {"schemaVersion", kSceneDocumentSchemaVersion},
        {"name", document.name},
        {"defaultScene", document.defaultScene},
        {"activeScene", document.activeScene},
        {"base", std::move(base)},
        {"scenes", std::move(scenes)},
    };
    if (!document.sourceSave.empty()) json["sourceSave"] = document.sourceSave;
    if (!table.empty()) json["pluginStates"] = std::move(table);
    return json.dump();
}

SceneDocumentLoadResult fromJsonDocument(std::string_view text) {
    SceneDocumentLoadResult result;
    try {
        const nlohmann::json json = nlohmann::json::parse(text);
        const int version = json.value("schemaVersion", 0);
        // Files written before the document existed are a plain scene. They
        // open as a save with no scenes, exactly like the old behaviour.
        if (!json.contains("base") || !json["base"].is_object()) {
            // A bare scene has channels but no document fields. Anything else
            // at document versions is a malformed document, not a legacy file.
            const bool looksLikeScene = json.contains("channels") && !json.contains("scenes");
            if (!looksLikeScene && version >= 16) {
                result.errors.push_back("document schemaVersion " + std::to_string(version) +
                                        " has no base scene");
                return result;
            }
            const SceneLoadResult legacy = fromJson(text);
            if (!legacy.errors.empty()) {
                result.errors = legacy.errors;
                return result;
            }
            if (!legacy.scene.has_value()) {
                result.errors.push_back("scene file has no scene data");
                return result;
            }
            SceneDocument document;
            document.name = legacy.scene->name;
            document.base = *legacy.scene;
            document.defaultScene = -1;
            document.activeScene = -1;
            result.document = std::move(document);
            return result;
        }

        if (version != 16 && version != kSceneDocumentSchemaVersion) {
            if (version > kSceneDocumentSchemaVersion) {
                result.errors.push_back("document was saved by a newer version of PluginRack (schemaVersion " +
                                        std::to_string(version) + ", this build reads " +
                                        std::to_string(kSceneDocumentSchemaVersion) + ")");
            } else {
                result.errors.push_back(
                    "unsupported document schemaVersion " + std::to_string(version) +
                    ", expected 16 or " + std::to_string(kSceneDocumentSchemaVersion));
            }
            return result;
        }

        const nlohmann::json table =
            version >= 17 && json.contains("pluginStates") && json["pluginStates"].is_object()
                ? json["pluginStates"]
                : nlohmann::json::object();

        nlohmann::json baseJson = json["base"];
        std::string inlineError;
        if (!inlinePluginStates(baseJson, table, inlineError)) {
            result.errors.push_back("base scene: " + inlineError);
            return result;
        }
        const SceneLoadResult base = fromJson(baseJson.dump());
        if (!base.errors.empty() || !base.scene.has_value()) {
            result.errors = base.errors;
            if (result.errors.empty()) result.errors.push_back("document has no base scene");
            return result;
        }

        SceneDocument document;
        document.schemaVersion = kSceneDocumentSchemaVersion;
        document.name = json.value("name", base.scene->name);
        document.sourceSave = json.value("sourceSave", std::string{});
        document.base = *base.scene;
        document.activeScene = json.value("activeScene", -1);
        document.defaultScene = json.value("defaultScene", -1);
        if (json.contains("scenes")) {
            if (!json["scenes"].is_array()) {
                result.errors.push_back("document scenes must be an array");
                return result;
            }
            for (const auto& rawScene : json["scenes"]) {
                if (!rawScene.is_object()) {
                    result.errors.push_back("document scene must be an object");
                    return result;
                }
                const std::string deviceKey = findSceneDeviceKey(rawScene);
                if (!deviceKey.empty()) {
                    result.errors.push_back(
                        "scene carries device setting \"" + deviceKey +
                        "\"; only the save owns devices, input mapping and audio settings");
                    return result;
                }
                nlohmann::json sceneJson = rawScene;
                if (!inlinePluginStates(sceneJson, table, inlineError)) {
                    result.errors.push_back("scene: " + inlineError);
                    return result;
                }
                const SceneLoadResult scene = fromJson(sceneJson.dump());
                if (!scene.errors.empty() || !scene.scene.has_value()) {
                    result.errors = scene.errors;
                    if (result.errors.empty())
                        result.errors.push_back("document has an empty scene");
                    return result;
                }
                document.scenes.push_back(*scene.scene);
            }
        }
        result.document = std::move(document);
    } catch (const std::exception& error) {
        result.errors.push_back(error.what());
        result.document.reset();
    }
    return result;
}

void normalizeDocumentScenes(SceneDocument& document, bool autosave) {
    document.schemaVersion = kSceneDocumentSchemaVersion;
    if (autosave) {
        Scene active = document.base;
        if (document.activeScene >= 0 &&
            document.activeScene < static_cast<int>(document.scenes.size())) {
            active = applySceneMix(document.base,
                                   document.scenes[static_cast<std::size_t>(document.activeScene)]);
        }
        document.scenes.clear();
        document.scenes.push_back(captureSceneMix(std::move(active), "Default"));
        document.defaultScene = 0;
        document.activeScene = 0;
        return;
    }

    if (document.scenes.empty()) {
        document.scenes.push_back(captureSceneMix(document.base, "Default"));
        document.defaultScene = 0;
        document.activeScene = 0;
        return;
    }

    const auto defaultIt = std::find_if(
        document.scenes.begin(), document.scenes.end(), [](const Scene& scene) {
            return sceneNameKey(scene.name) == "default";
        });
    if (defaultIt == document.scenes.end()) {
        document.scenes.front().name = "Default";
    } else {
        // Default is the first scene by contract, not merely by index checks
        // in the UI. Hand-edited and old documents may have it anywhere.
        const auto from = static_cast<int>(std::distance(document.scenes.begin(), defaultIt));
        if (from != 0) {
            Scene scene = std::move(*defaultIt);
            document.scenes.erase(defaultIt);
            document.scenes.insert(document.scenes.begin(), std::move(scene));
            const auto remap = [from](int index) {
                if (index == from) return 0;
                if (index >= 0 && index < from) return index + 1;
                return index;
            };
            document.defaultScene = remap(document.defaultScene);
            document.activeScene = remap(document.activeScene);
        }
    }

    if (document.defaultScene < 0 ||
        document.defaultScene >= static_cast<int>(document.scenes.size())) {
        document.defaultScene = 0;
        for (int i = 0; i < static_cast<int>(document.scenes.size()); ++i) {
            if (sceneNameKey(document.scenes[static_cast<std::size_t>(i)].name) == "default") {
                document.defaultScene = i;
                break;
            }
        }
    }

    if (document.activeScene < -1 ||
        document.activeScene >= static_cast<int>(document.scenes.size())) {
        document.activeScene = -1;
    }
}

std::vector<SceneError> validateDocument(const SceneDocument& document) {
    std::vector<SceneError> errors;
    if (document.schemaVersion != kSceneDocumentSchemaVersion) {
        errors.push_back({SceneErrorCode::UnsupportedSchemaVersion, 0,
                          "unsupported document schemaVersion " +
                              std::to_string(document.schemaVersion) + ", expected " +
                              std::to_string(kSceneDocumentSchemaVersion)});
    }

    auto baseErrors = validate(document.base);
    for (auto& error : baseErrors) {
        error.message = "base scene: " + error.message;
        errors.push_back(std::move(error));
    }

    if (document.scenes.size() > kMaxSceneDocumentScenes) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "document has " + std::to_string(document.scenes.size()) +
                              " scenes, expected at most " +
                              std::to_string(kMaxSceneDocumentScenes)});
    }
    if (document.activeScene < -1 ||
        document.activeScene >= static_cast<int>(document.scenes.size())) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "activeScene " + std::to_string(document.activeScene) +
                              " is not -1 or a valid scene index"});
    }
    if (document.defaultScene < -1 ||
        document.defaultScene >= static_cast<int>(document.scenes.size())) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "defaultScene " + std::to_string(document.defaultScene) +
                              " is not -1 or a valid scene index"});
    } else if (!document.scenes.empty() && document.defaultScene < 0) {
        errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                          "defaultScene must be set when the document has scenes"});
    }

    std::unordered_set<std::uint32_t> baseChannels;
    for (const Channel& channel : document.base.channels) baseChannels.insert(channel.id);
    std::unordered_set<std::uint32_t> baseOutputs;
    for (const Output& output : document.base.outputs) baseOutputs.insert(output.id);

    std::unordered_set<std::string> names;
    for (const Scene& scene : document.scenes) {
        const std::string label =
            scene.name.empty() ? std::string("unnamed scene") : "scene \"" + scene.name + "\"";
        if (scene.name.empty()) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                              "scene name must not be empty"});
        } else if (sceneNameLength(scene.name) > kMaxSceneDocumentNameLength) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                              label + " name is longer than " +
                                  std::to_string(kMaxSceneDocumentNameLength) + " characters"});
        }
        if (!names.insert(sceneNameKey(scene.name)).second) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                              "document has duplicate scene name \"" + scene.name + "\""});
        }
        for (const Channel& channel : scene.channels) {
            if (!baseChannels.contains(channel.id)) {
                errors.push_back({SceneErrorCode::ValueOutOfRange, channel.id,
                                  label + " references unknown channel " +
                                      std::to_string(channel.id)});
            }
        }
        for (const Output& output : scene.outputs) {
            if (!baseOutputs.contains(output.id)) {
                errors.push_back({SceneErrorCode::ValueOutOfRange, output.id,
                                  label + " references unknown output " +
                                      std::to_string(output.id)});
            }
        }
        // Validate the scene as it will be recalled, so routing and side-chain
        // ids are checked against the same channel/output/bus sets the engine
        // will see.
        for (auto& error : validate(applySceneMix(document.base, scene))) {
            error.message = label + ": " + error.message;
            errors.push_back(std::move(error));
        }
    }
    return errors;
}

} // namespace pluginrack
