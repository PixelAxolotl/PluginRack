#pragma once

#include <cstdint>
#include <string>

namespace pluginrack {

// The official release service. The update check is manual only: the app
// fetches this on request and never downloads or installs a build.
inline constexpr const char* kReleasesApiUrl =
    "https://api.github.com/repos/PixelAxolotl/PluginRack/releases?per_page=20";

// One stable release picked out of the GitHub releases JSON.
struct ReleaseInfo {
    bool found = false;
    std::string tag;
    std::string name;
    std::string url;
    std::string publishedAt;
};

// Everything the local support report may contain. Counters and version text
// only: no device names, plugin names, file paths, scene text or audio.
struct SupportCounters {
    std::string appVersion;
    std::string platform;
    double sampleRate = 0.0;
    int inputBufferSize = 0;
    int outputBufferSize = 0;
    int channels = 0;
    int outputs = 0;
    int inserts = 0;
    double inputLatencyMs = 0.0;
    double outputLatencyMs = 0.0;
    double pluginLatencyMs = 0.0;
    double fifoMs = 0.0;
    double totalLatencyMs = 0.0;
    std::uint64_t deviceUnderruns = 0;
    std::uint64_t deviceOverruns = 0;
    std::uint64_t inputOverruns = 0;
    std::uint64_t inputUnderruns = 0;
    std::uint64_t inputDroppedFrames = 0;
    std::uint64_t outputUnderruns = 0;
    std::uint64_t outputDroppedFrames = 0;
    std::uint64_t outputLowWatermarks = 0;
    std::uint64_t renderMisses = 0;
    int renderSamples = 0;
    double renderP50Ms = 0.0;
    double renderP95Ms = 0.0;
    double renderP99Ms = 0.0;
    double renderMaxMs = 0.0;
    std::uint64_t telemetryRenderMisses = 0;
    std::uint64_t oversizedBlocks = 0;
    std::uint64_t partialRenders = 0;
    std::uint64_t nonFiniteScrubs = 0;
    int streamsGreen = 0;
    int streamsYellow = 0;
    int streamsRed = 0;
};

std::string buildSupportReport(const SupportCounters& counters);

// Defense in depth for any free text that reaches a report: drops user folder
// names and email addresses. A counter-only report has nothing to match.
std::string redactPersonalInfo(const std::string& text);

// Newest release that is neither a draft nor a prerelease, and whose tag is
// not a prerelease tag (a beta tag is excluded even when GitHub marks the
// release stable). Returns found = false when none qualifies.
ReleaseInfo newestStableRelease(const std::string& releasesJson);

// Dotted numeric comparison ignoring a leading "v"/"V": -1, 0 or 1.
int compareVersions(const std::string& a, const std::string& b);
bool isNewerVersion(const std::string& candidate, const std::string& current);

} // namespace pluginrack
