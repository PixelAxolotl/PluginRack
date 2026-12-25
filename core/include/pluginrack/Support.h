#pragma once

#include <cstdint>
#include <string>

namespace pluginrack {

// The official release service. The update check is manual only: the app
// fetches this on request and never downloads or installs a build.
inline constexpr const char* kReleasesApiUrl =
    "https://api.github.com/repos/PixelAxolotl/PluginRack/releases?per_page=20";

// Release pages are built from this prefix plus a validated tag; the
// response's own URL is never opened.
inline constexpr const char* kReleaseTagBaseUrl =
    "https://github.com/PixelAxolotl/PluginRack/releases/tag/";

// One stable release picked out of the GitHub releases JSON.
struct ReleaseInfo {
    bool found = false;
    std::string tag;
    std::string name;
    std::string publishedAt;
};

enum class ReleaseParseStatus {
    Ok,
    NoStableRelease,
    InvalidResponse,
};

struct ReleaseParseResult {
    ReleaseParseStatus status = ReleaseParseStatus::InvalidResponse;
    ReleaseInfo release;
};

// Everything the local support report may contain. Counters and version text
// only: no device names, plugin names, file paths, scene text or audio. The
// availability flags turn a failed try-lock read into "unavailable" instead of
// a zero that looks measured.
struct SupportCounters {
    std::string appVersion;
    std::string platform;
    bool latencyAvailable = false;
    bool fifoAvailable = false;
    bool structureAvailable = false;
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
// names (spaces, UNC and legacy profiles included) and email addresses.
std::string redactPersonalInfo(const std::string& text);

// True when the tag carries an alpha/beta/rc/pre/preview/nightly/snapshot/dev
// token, with or without trailing digits.
bool isPrereleaseTag(const std::string& tag);

// Strict release tag: optional leading v, dot-separated numeric components,
// bounded length. Anything else is rejected before it can reach a URL.
bool isValidReleaseTag(const std::string& tag);

// Empty when the tag is invalid or a prerelease.
std::string releasePageUrl(const std::string& tag);

// Parses the releases JSON and picks the highest non-draft, non-prerelease
// release whose tag is valid and not a prerelease.
ReleaseParseResult parseStableRelease(const std::string& releasesJson);

// Dotted numeric comparison ignoring a leading "v"/"V": -1, 0 or 1. A version
// with a prerelease suffix sorts before the same numeric version without one.
int compareVersions(const std::string& a, const std::string& b);
bool isNewerVersion(const std::string& candidate, const std::string& current);

} // namespace pluginrack
