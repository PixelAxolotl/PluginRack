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

struct ParsedVersion {
    std::vector<long long> numbers;
    std::vector<std::string> prerelease;
    bool hasPrerelease = false;
};

ParsedVersion parseVersion(const std::string& version) {
    // Saturate instead of overflowing: a hostile or huge number still sorts
    // above every ordinary component without signed overflow.
    constexpr long long kMaxComponent = 1'000'000'000LL;
    ParsedVersion parsed;
    std::size_t i = 0;
    if (i < version.size() && (version[i] == 'v' || version[i] == 'V')) ++i;

    long long value = -1;
    while (i < version.size()) {
        const auto c = static_cast<unsigned char>(version[i]);
        if (std::isdigit(c)) {
            if (value < 0) value = 0;
            if (value < kMaxComponent)
                value = std::min(kMaxComponent, value * 10 + (c - '0'));
            ++i;
        } else if (c == '.') {
            parsed.numbers.push_back(value < 0 ? 0 : value);
            value = -1;
            ++i;
        } else {
            break;
        }
    }
    if (value >= 0) parsed.numbers.push_back(value);

    if (i < version.size() && version[i] == '-') {
        auto suffix = version.substr(i + 1);
        const auto plus = suffix.find('+');
        if (plus != std::string::npos) suffix.resize(plus);
        if (!suffix.empty()) {
            parsed.hasPrerelease = true;
            std::size_t start = 0;
            while (start <= suffix.size()) {
                const auto dot = suffix.find('.', start);
                const auto end = dot == std::string::npos ? suffix.size() : dot;
                auto identifier = suffix.substr(start, end - start);
                std::transform(identifier.begin(), identifier.end(), identifier.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                parsed.prerelease.push_back(std::move(identifier));
                if (dot == std::string::npos) break;
                start = dot + 1;
            }
        }
    }
    return parsed;
}

bool isNumericIdentifier(const std::string& id) {
    return !id.empty()
           && std::all_of(id.begin(), id.end(),
                          [](unsigned char c) { return std::isdigit(c) != 0; });
}

int compareNumericIdentifiers(const std::string& a, const std::string& b) {
    const auto trim = [](const std::string& id) {
        std::size_t i = 0;
        while (i + 1 < id.size() && id[i] == '0') ++i;
        return id.substr(i);
    };
    const auto x = trim(a);
    const auto y = trim(b);
    if (x.size() != y.size()) return x.size() < y.size() ? -1 : 1;
    if (x == y) return 0;
    return x < y ? -1 : 1;
}

int comparePrerelease(const ParsedVersion& a, const ParsedVersion& b) {
    if (!a.hasPrerelease && !b.hasPrerelease) return 0;
    // A prerelease sorts before the stable release with the same numbers.
    if (!a.hasPrerelease) return 1;
    if (!b.hasPrerelease) return -1;
    const auto count = std::max(a.prerelease.size(), b.prerelease.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (i >= a.prerelease.size()) return -1;
        if (i >= b.prerelease.size()) return 1;
        const auto& x = a.prerelease[i];
        const auto& y = b.prerelease[i];
        const bool xn = isNumericIdentifier(x);
        const bool yn = isNumericIdentifier(y);
        if (xn && yn) {
            const int cmp = compareNumericIdentifiers(x, y);
            if (cmp != 0) return cmp;
        } else if (xn != yn) {
            return xn ? -1 : 1;
        } else if (x != y) {
            return x < y ? -1 : 1;
        }
    }
    return 0;
}

bool isPrereleaseToken(const std::string& token) {
    if (token.empty()) return false;
    std::string base = token;
    while (!base.empty() && std::isdigit(static_cast<unsigned char>(base.back()))) base.pop_back();
    if (base.empty()) return false;
    static constexpr const char* words[] = {"alpha", "beta", "rc", "pre", "preview",
                                            "prerelease", "nightly", "snapshot", "dev",
                                            "a", "b"};
    for (const auto* word : words) {
        if (base == word) return true;
    }
    return false;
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

bool isValidReleaseTag(const std::string& tag) {
    constexpr std::size_t kMaxTagLength = 32;
    constexpr std::size_t kMaxComponentDigits = 9;
    if (tag.empty() || tag.size() > kMaxTagLength) return false;
    std::size_t i = 0;
    if (tag[0] == 'v' || tag[0] == 'V') ++i;
    if (i == tag.size()) return false;
    std::size_t digits = 0;
    bool componentHasDigits = false;
    for (; i < tag.size(); ++i) {
        const char c = tag[i];
        if (c >= '0' && c <= '9') {
            if (++digits > kMaxComponentDigits) return false;
            componentHasDigits = true;
        } else if (c == '.') {
            if (!componentHasDigits) return false;
            digits = 0;
            componentHasDigits = false;
        } else {
            return false;
        }
    }
    return componentHasDigits;
}

std::string releasePageUrl(const std::string& tag) {
    if (!isValidReleaseTag(tag) || isPrereleaseTag(tag)) return {};
    return std::string(kReleaseTagBaseUrl) + tag;
}

std::string redactPersonalInfo(const std::string& text) {
    // Drive-rooted, UNC, bare and legacy "Documents and Settings" profiles;
    // account names may contain spaces and run to the next separator or line end.
    static const std::regex userFolders(
        R"(((?:(?:[A-Za-z]:)?[\\/])?(?:Users|Documents and Settings)[\\/])[^\\/\r\n]+)",
        std::regex::icase);
    static const std::regex homeFolders(R"((/home/)[^/\r\n]+)", std::regex::icase);
    static const std::regex uncShares(R"((\\\\[^\\/\r\n]+)\\[^\\/\r\n]+)");
    static const std::regex emails(R"([A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,})");
    auto result = std::regex_replace(text, userFolders, "$1<user>");
    result = std::regex_replace(result, homeFolders, "$1<user>");
    result = std::regex_replace(result, uncShares, "\\\\<unc>");
    return std::regex_replace(result, emails, "<email>");
}

std::string buildSupportReport(const SupportCounters& c) {
    std::ostringstream out;
    const auto text = [](const std::string& value) {
        return value.empty() ? std::string("unknown") : value;
    };
    out << "PluginRack support report\n"
        << "Version: " << text(c.appVersion) << '\n'
        << "Platform: " << text(c.platform) << '\n';
    if (c.latencyAvailable) {
        out << "Sample rate: " << c.sampleRate << " Hz\n"
            << "Input buffer: " << c.inputBufferSize << " frames\n"
            << "Output buffer: " << c.outputBufferSize << " frames\n"
            << "Latency input: " << c.inputLatencyMs << " ms\n"
            << "Latency output: " << c.outputLatencyMs << " ms\n"
            << "Latency plugins: " << c.pluginLatencyMs << " ms\n"
            << "Latency FIFO: " << c.fifoMs << " ms\n"
            << "Latency total: " << c.totalLatencyMs << " ms\n"
            << "Device underruns: " << c.deviceUnderruns << '\n'
            << "Device overruns: " << c.deviceOverruns << '\n';
    } else {
        out << "Latency: unavailable\n";
    }
    if (c.fifoAvailable) {
        out << "Input overruns: " << c.inputOverruns << '\n'
            << "Input underruns: " << c.inputUnderruns << '\n'
            << "Input dropped frames: " << c.inputDroppedFrames << '\n'
            << "Output underruns: " << c.outputUnderruns << '\n'
            << "Output dropped frames: " << c.outputDroppedFrames << '\n'
            << "Output low watermarks: " << c.outputLowWatermarks << '\n'
            << "Render misses: " << c.renderMisses << '\n';
    } else {
        out << "FIFO counters: unavailable\n";
    }
    out << "Telemetry samples: " << c.renderSamples << '\n'
        << "Render p50: " << c.renderP50Ms << " ms\n"
        << "Render p95: " << c.renderP95Ms << " ms\n"
        << "Render p99: " << c.renderP99Ms << " ms\n"
        << "Render max: " << c.renderMaxMs << " ms\n"
        << "Telemetry render misses: " << c.telemetryRenderMisses << '\n'
        << "Oversized blocks: " << c.oversizedBlocks << '\n'
        << "Partial renders: " << c.partialRenders << '\n'
        << "Non-finite scrubs: " << c.nonFiniteScrubs << '\n';
    if (c.structureAvailable) {
        out << "Channels: " << c.channels << '\n'
            << "Outputs: " << c.outputs << '\n'
            << "Inserts: " << c.inserts << '\n'
            << "Streams green: " << c.streamsGreen << '\n'
            << "Streams yellow: " << c.streamsYellow << '\n'
            << "Streams red: " << c.streamsRed << '\n';
    } else {
        out << "Structure: unavailable\n";
    }
    return redactPersonalInfo(out.str());
}

ReleaseParseResult parseStableRelease(const std::string& releasesJson) {
    ReleaseParseResult result;
    const auto root = nlohmann::json::parse(releasesJson, nullptr, false);
    if (root.is_discarded() || !root.is_array()) {
        result.status = ReleaseParseStatus::InvalidResponse;
        return result;
    }

    ReleaseInfo best;
    for (const auto& item : root) {
        if (!item.is_object()) continue;
        if (releaseFlag(item, "draft") || releaseFlag(item, "prerelease")) continue;
        const auto tag = releaseText(item, "tag_name");
        if (!isValidReleaseTag(tag) || isPrereleaseTag(tag)) continue;
        if (best.found && compareVersions(tag, best.tag) <= 0) continue;
        best.found = true;
        best.tag = tag;
        best.name = releaseText(item, "name");
        best.publishedAt = releaseText(item, "published_at");
    }
    if (best.found) {
        result.status = ReleaseParseStatus::Ok;
        result.release = std::move(best);
    } else {
        result.status = ReleaseParseStatus::NoStableRelease;
    }
    return result;
}

int compareVersions(const std::string& a, const std::string& b) {
    const auto left = parseVersion(a);
    const auto right = parseVersion(b);
    const auto count = std::max(left.numbers.size(), right.numbers.size());
    for (std::size_t i = 0; i < count; ++i) {
        const long long x = i < left.numbers.size() ? left.numbers[i] : 0;
        const long long y = i < right.numbers.size() ? right.numbers[i] : 0;
        if (x != y) return x < y ? -1 : 1;
    }
    return comparePrerelease(left, right);
}

bool isNewerVersion(const std::string& candidate, const std::string& current) {
    return compareVersions(candidate, current) > 0;
}

} // namespace pluginrack
