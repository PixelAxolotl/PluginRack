#include "pluginrack/SceneDocument.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "pluginrack/SceneCodec.h"

namespace pluginrack {

namespace {

// Everything a scene is allowed to change. Identity fields (id, name, layout,
// colour) and device fields stay with the session that owns the save.
void copyStripMix(Strip& destination, const Strip& source) {
    destination.gainDb = source.gainDb;
    destination.muted = source.muted;
    destination.inserts = source.inserts;
    destination.effects = source.effects;
    destination.multibandEffects = source.multibandEffects;
    destination.deEsserEffects = source.deEsserEffects;
    destination.limiterEffects = source.limiterEffects;
    destination.feedbackSuppressorEffects = source.feedbackSuppressorEffects;
    destination.spectralDenoiserEffects = source.spectralDenoiserEffects;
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

// The mix as JSON: the full scene with every key the save owns removed. The
// reader rejects a scene that carries one of these keys anyway, so a file that
// was written by hand cannot smuggle a device change through a scene.
nlohmann::json sceneMixJson(const Scene& scene) {
    nlohmann::json json = nlohmann::json::parse(toJson(scene));
    json.erase("sampleRate");
    json.erase("bufferFrames");
    json.erase("audio");
    if (json.contains("channels")) {
        for (auto& channel : json["channels"]) {
            channel.erase("sourceKind");
            channel.erase("sourceDeviceId");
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
            for (const char* key : {"sourceKind", "sourceDeviceId", "inputChannels"})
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

    // A scene owns its bus set and the whole routing graph.
    result.buses = pruned.buses;
    result.routes = pruned.routes;
    result.busSends = pruned.busSends;
    result.busRoutes = pruned.busRoutes;
    return result;
}

std::string toJson(const SceneDocument& document) {
    nlohmann::json scenes = nlohmann::json::array();
    for (const Scene& scene : document.scenes) scenes.push_back(sceneMixJson(scene));
    const nlohmann::json json = {
        {"schemaVersion", kSceneDocumentSchemaVersion},
        {"name", document.name},
        {"activeScene", document.activeScene},
        {"base", nlohmann::json::parse(toJson(document.base))},
        {"scenes", std::move(scenes)},
    };
    return json.dump();
}

SceneDocumentLoadResult fromJsonDocument(std::string_view text) {
    SceneDocumentLoadResult result;
    try {
        const nlohmann::json json = nlohmann::json::parse(text);
        // Files written before the document existed are a plain scene. They
        // open as a save with no scenes, exactly like the old behaviour.
        if (!json.contains("base") || !json["base"].is_object()) {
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
            document.activeScene = -1;
            result.document = std::move(document);
            return result;
        }

        const int version = json.value("schemaVersion", 0);
        if (version != kSceneDocumentSchemaVersion) {
            result.errors.push_back(
                "unsupported document schemaVersion " + std::to_string(version) +
                ", expected " + std::to_string(kSceneDocumentSchemaVersion));
            return result;
        }

        const SceneLoadResult base = fromJson(json["base"].dump());
        if (!base.errors.empty() || !base.scene.has_value()) {
            result.errors = base.errors;
            if (result.errors.empty()) result.errors.push_back("document has no base scene");
            return result;
        }

        SceneDocument document;
        document.name = json.value("name", base.scene->name);
        document.base = *base.scene;
        document.activeScene = json.value("activeScene", -1);
        if (json.contains("scenes")) {
            if (!json["scenes"].is_array()) {
                result.errors.push_back("document scenes must be an array");
                return result;
            }
            for (const auto& sceneJson : json["scenes"]) {
                if (!sceneJson.is_object()) {
                    result.errors.push_back("document scene must be an object");
                    return result;
                }
                const std::string deviceKey = findSceneDeviceKey(sceneJson);
                if (!deviceKey.empty()) {
                    result.errors.push_back(
                        "scene carries device setting \"" + deviceKey +
                        "\"; only the save owns devices, input mapping and audio settings");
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
    if (autosave) {
        Scene active = document.base;
        if (document.activeScene >= 0 &&
            document.activeScene < static_cast<int>(document.scenes.size())) {
            active = applySceneMix(document.base,
                                   document.scenes[static_cast<std::size_t>(document.activeScene)]);
        }
        document.scenes.clear();
        document.scenes.push_back(captureSceneMix(std::move(active), "Default"));
        document.activeScene = 0;
        return;
    }

    if (document.scenes.empty()) {
        document.scenes.push_back(captureSceneMix(document.base, "Default"));
        document.activeScene = 0;
        return;
    }

    const bool hasDefault =
        std::any_of(document.scenes.begin(), document.scenes.end(),
                    [](const Scene& scene) { return scene.name == "Default"; });
    if (!hasDefault) document.scenes.front().name = "Default";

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
        } else if (scene.name.size() > kMaxSceneDocumentNameLength) {
            errors.push_back({SceneErrorCode::ValueOutOfRange, 0,
                              label + " name is longer than " +
                                  std::to_string(kMaxSceneDocumentNameLength) + " characters"});
        }
        if (!names.insert(scene.name).second) {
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
