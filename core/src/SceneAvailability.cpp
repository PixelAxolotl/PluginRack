#include "pluginrack/SceneAvailability.h"
#include "pluginrack/Utf8Path.h"

#include <filesystem>
#include <system_error>
#include <unordered_set>

namespace pluginrack {

SceneAvailability resolveAvailability(const Scene& scene, const DeviceRegistry& registry) {
    SceneAvailability availability;
    std::unordered_set<std::string> seenInputs;
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(scene.channels.size()); ++i) {
        if (scene.channels[i].sourceKind == SourceKind::Recording) {
            // A recorded track needs no device, only its file. A missing file
            // is silence plus a warning; it never blocks the scene.
            const std::string& file = scene.channels[i].playbackFile;
            std::error_code ec;
            if (file.empty() || !std::filesystem::is_regular_file(utf8Path(file), ec)) {
                availability.stoppedChannels.push_back(i);
                if (!file.empty() && seenInputs.insert("recording:" + file).second) {
                    availability.warnings.push_back("recording '" + file + "' not found");
                }
            }
            continue;
        }
        if (!registry.hasInput(scene.channels[i].sourceDeviceId)) {
            availability.stoppedChannels.push_back(i);
            if (seenInputs.insert(scene.channels[i].sourceDeviceId).second) {
                availability.warnings.push_back("input '" + scene.channels[i].sourceDeviceId +
                                                "' unavailable");
            }
        }
    }
    std::unordered_set<std::string> seenOutputs;
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(scene.outputs.size()); ++i) {
        if (!registry.hasOutput(scene.outputs[i].deviceId)) {
            availability.disabledOutputs.push_back(i);
            if (seenOutputs.insert(scene.outputs[i].deviceId).second) {
                availability.warnings.push_back("output '" + scene.outputs[i].deviceId +
                                                "' unavailable");
            }
        }
    }
    return availability;
}

} // namespace pluginrack
