#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace pluginrack {

struct RecoveredPart {
    std::filesystem::path source;
    std::filesystem::path output; // empty when skipped or failed
    bool recovered = false;
    std::uint64_t frames = 0;
    std::string error;
};

// Recovers orphan ".wav.part" files in the take folders directly under
// `baseFolder` into new playable ".wav" copies. The active take folder (if
// given) is excluded. Only PluginRack live-recording headers (24-bit PCM or
// 32-bit float, mono/stereo) with at least one complete frame are copied; a
// trailing incomplete frame is dropped. Sources are never modified or deleted,
// and existing files are never overwritten: collisions get a numeric suffix.
// Blocking: call from a worker thread.
std::vector<RecoveredPart> recoverInterruptedParts(
    const std::filesystem::path& baseFolder,
    const std::filesystem::path& activeTakeFolder = {},
    const std::atomic<bool>* cancel = nullptr);

} // namespace pluginrack
