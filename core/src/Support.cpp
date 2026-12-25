#include <pluginrack/Support.h>

#include <algorithm>
#include <cctype>
#include <regex>
#include <sstream>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace pluginrack {
namespace {

std::vector<long long> versionParts(const std::string& version) {
    std::size_t i = 0;
    if (i < version.size() && (version[i] == 'v' || version[i] == 'V')) ++i;

    std::vector<long long> parts;
    long long value = -1;
    for (; i < version.size(); ++i) {
        const auto c = static_cast<unsigned char>(version[i]);
        if (std::isdigit(c)) {
            if (value < 0) value = 0;
            value = value * 10 + (c - '0');
        } else if (c == '.') {
            parts.push_back(value < 0 ? 0 : value);
            value = -1;
        } else {
            break;
        }
    }
    if (value >= 0) parts.push_back(value);
    return parts;
}

bool isPrereleaseToken(const std::string& token) {
    static constexpr const char* words[] = {"alpha", "beta", "rc", "pre",
                                            "preview", "nightly", "snapshot", "dev"};
    for (const auto* word : words) {
        if (token == word) return true;
    }
    // b1/a2/rc3 style suffixes.
    if (token.size() >= 2 && (token[0] == 'b' || token[0] == 'a')
        && std::all_of(token.begin() + 1, token.end(),
                       [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return true;
    }
    if (token.size() >= 3 && token.compare(0, 2, "rc") == 0
        && std::all_of(token.begin() + 2, token.end(),
                       [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return true;
    }
    return false;
}

bool isPrereleaseTag(const std::string& tag) {
    std::string token;
    for (const auto raw : tag) {
        const auto c = static_cast<unsigned char>(raw);
        if (std::isalnum(c)) {
            token.push_back(static_cast<char>(std::tolower(c)));
        } else {
            if (isPrereleaseToken(token)) return true;
            token.clear();
        }
    }
    return isPrereleaseToken(token);
}

struct ReleaseRecord {
    std::string tag;
    std::string name;
    std::string url;
    std::string publishedAt;
    bool draft = false;
    bool prerelease = false;
};

ReleaseInfo selectNewestStable(const std::vector<ReleaseRecord>& releases) {
    ReleaseInfo best;
    for (const auto& release : releases) {
        if (release.draft || release.prerelease) continue;
        if (release.tag.empty() || isPrereleaseTag(release.tag)) continue;
        if (best.found && compareVersions(release.tag, best.tag) <= 0) continue;
        best.found = true;
        best.tag = release.tag;
        best.name = release.name;
        best.url = release.url;
        best.publishedAt = release.publishedAt;
    }
    return best;
}

std::string releaseText(const nlohmann::json& item, const char* key) {
    const auto it = item.find(key);
    return it != item.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

bool releaseFlag(const nlohmann::json& item, const char* key) {
    const auto it = item.find(key);
    return it != item.end() && it->is_boolean() && it->get<bool>();
}

} // namespace

std::string redactPersonalInfo(const std::string& text) {
    // Drive-rooted user folders first, then the POSIX spellings, so a
    // "C:\\Users\\name" path is not half-matched by the "/Users/" rule.
    static const std::regex windowsUser(R"(([A-Za-z]:[\\/]Users[\\/])[^\\/\s]+)",
                                       std::regex::icase);
    static const std::regex posixUser(R"((/(?:home|Users)/)[^/\s]+)",
                                     std::regex::icase);
    static const std::regex email(R"([A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,})");
    auto result = std::regex_replace(text, windowsUser, "$1<user>");
    result = std::regex_replace(result, posixUser, "$1<user>");
    return std::regex_replace(result, email, "<email>");
}

std::string buildSupportReport(const SupportCounters& c) {
    std::ostringstream out;
    const auto text = [](const std::string& value) {
        return value.empty() ? std::string("unknown") : value;
    };
    out << "PluginRack support report\n"
        << "Version: " << text(c.appVersion) << '\n'
        << "Platform: " << text(c.platform) << '\n'
        << "Sample rate: " << c.sampleRate << " Hz\n"
        << "Input buffer: " << c.inputBufferSize << " frames\n"
        << "Output buffer: " << c.outputBufferSize << " frames\n"
        << "Channels: " << c.channels << '\n'
        << "Outputs: " << c.outputs << '\n'
        << "Inserts: " << c.inserts << '\n'
        << "Latency input: " << c.inputLatencyMs << " ms\n"
        << "Latency output: " << c.outputLatencyMs << " ms\n"
        << "Latency plugins: " << c.pluginLatencyMs << " ms\n"
        << "Latency FIFO: " << c.fifoMs << " ms\n"
        << "Latency total: " << c.totalLatencyMs << " ms\n"
        << "Device underruns: " << c.deviceUnderruns << '\n'
        << "Device overruns: " << c.deviceOverruns << '\n'
        << "Input overruns: " << c.inputOverruns << '\n'
        << "Input underruns: " << c.inputUnderruns << '\n'
        << "Input dropped frames: " << c.inputDroppedFrames << '\n'
        << "Output underruns: " << c.outputUnderruns << '\n'
        << "Output dropped frames: " << c.outputDroppedFrames << '\n'
        << "Output low watermarks: " << c.outputLowWatermarks << '\n'
        << "Render misses: " << c.renderMisses << '\n'
        << "Telemetry samples: " << c.renderSamples << '\n'
        << "Render p50: " << c.renderP50Ms << " ms\n"
        << "Render p95: " << c.renderP95Ms << " ms\n"
        << "Render p99: " << c.renderP99Ms << " ms\n"
        << "Render max: " << c.renderMaxMs << " ms\n"
        << "Telemetry render misses: " << c.telemetryRenderMisses << '\n'
        << "Oversized blocks: " << c.oversizedBlocks << '\n'
        << "Partial renders: " << c.partialRenders << '\n'
        << "Non-finite scrubs: " << c.nonFiniteScrubs << '\n'
        << "Streams green: " << c.streamsGreen << '\n'
        << "Streams yellow: " << c.streamsYellow << '\n'
        << "Streams red: " << c.streamsRed << '\n';
    return redactPersonalInfo(out.str());
}

ReleaseInfo newestStableRelease(const std::string& releasesJson) {
    const auto root = nlohmann::json::parse(releasesJson, nullptr, false);
    if (root.is_discarded() || !root.is_array()) return {};

    std::vector<ReleaseRecord> releases;
    releases.reserve(root.size());
    for (const auto& item : root) {
        if (!item.is_object()) continue;
        ReleaseRecord release;
        release.tag = releaseText(item, "tag_name");
        release.name = releaseText(item, "name");
        release.url = releaseText(item, "html_url");
        release.publishedAt = releaseText(item, "published_at");
        release.draft = releaseFlag(item, "draft");
        release.prerelease = releaseFlag(item, "prerelease");
        releases.push_back(std::move(release));
    }
    return selectNewestStable(releases);
}

int compareVersions(const std::string& a, const std::string& b) {
    const auto left = versionParts(a);
    const auto right = versionParts(b);
    const auto count = std::max(left.size(), right.size());
    for (std::size_t i = 0; i < count; ++i) {
        const long long x = i < left.size() ? left[i] : 0;
        const long long y = i < right.size() ? right[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

bool isNewerVersion(const std::string& candidate, const std::string& current) {
    return compareVersions(candidate, current) > 0;
}

} // namespace pluginrack
