#include <catch2/catch_test_macros.hpp>

#include <pluginrack/Support.h>

namespace {

using pluginrack::buildSupportReport;
using pluginrack::compareVersions;
using pluginrack::isNewerVersion;
using pluginrack::isPrereleaseTag;
using pluginrack::isValidReleaseTag;
using pluginrack::parseStableRelease;
using pluginrack::redactPersonalInfo;
using pluginrack::releasePageUrl;
using pluginrack::ReleaseParseStatus;
using pluginrack::SupportCounters;

} // namespace

TEST_CASE("privacy filter removes user folders and email addresses", "[support][privacy]") {
    const auto redacted = redactPersonalInfo(
        "C:\\Users\\alice\\Music\\take.wav\n"
        "D:/Users/bob/recordings\n"
        "/home/carol/show.wav\n"
        "/Users/dave/notes\n"
        "contact alice@example.com or bob.smith+tag@sub.example.co.uk\n"
        "48000 Hz 128 frames\n");

    CHECK(redacted.find("alice") == std::string::npos);
    CHECK(redacted.find("bob") == std::string::npos);
    CHECK(redacted.find("carol") == std::string::npos);
    CHECK(redacted.find("dave") == std::string::npos);
    CHECK(redacted.find('@') == std::string::npos);
    CHECK(redacted.find("C:\\Users\\<user>\\Music\\take.wav") != std::string::npos);
    CHECK(redacted.find("D:/Users/<user>/recordings") != std::string::npos);
    CHECK(redacted.find("/home/<user>/show.wav") != std::string::npos);
    CHECK(redacted.find("/Users/<user>/notes") != std::string::npos);
    CHECK(redacted.find("<email>") != std::string::npos);
    CHECK(redacted.find("48000 Hz 128 frames") != std::string::npos);
}

TEST_CASE("privacy filter covers spaces, UNC and legacy profiles", "[support][privacy]") {
    const auto redacted = redactPersonalInfo(
        "C:\\Users\\John Smith\\Music\\take.wav\n"
        "C:/Users/Jane Doe/Documents\\mix.wav\n"
        "\\\\fileserver\\Users\\Mary Jane\\show.wav\n"
        "\\\\fileserver\\Documents and Settings\\Old User\\My Documents\\a.wav\n"
        "C:\\Documents and Settings\\Another Name\\Desktop\\b.wav\n"
        "\\\\fileserver\\recordings\\show.wav\n");

    CHECK(redacted.find("John Smith") == std::string::npos);
    CHECK(redacted.find("Jane Doe") == std::string::npos);
    CHECK(redacted.find("Mary Jane") == std::string::npos);
    CHECK(redacted.find("Old User") == std::string::npos);
    CHECK(redacted.find("Another Name") == std::string::npos);
    CHECK(redacted.find("fileserver") == std::string::npos);
    CHECK(redacted.find("recordings") == std::string::npos);
    CHECK(redacted.find("C:\\Users\\<user>\\Music\\take.wav") != std::string::npos);
    CHECK(redacted.find("C:/Users/<user>/Documents\\mix.wav") != std::string::npos);
    CHECK(redacted.find("C:\\Documents and Settings\\<user>\\Desktop\\b.wav") != std::string::npos);
    CHECK(redacted.find("<user>") != std::string::npos);
}

TEST_CASE("support report carries counters and labels unavailable sections", "[support][privacy]") {
    SupportCounters counters;
    counters.appVersion = "2.4.0-beta.1";
    counters.platform = "Windows";
    counters.latencyAvailable = true;
    counters.fifoAvailable = true;
    counters.structureAvailable = true;
    counters.sampleRate = 48000.0;
    counters.renderMisses = 3;
    counters.inputUnderruns = 7;
    counters.streamsRed = 1;

    const auto report = buildSupportReport(counters);
    CHECK(report.find("Version: 2.4.0-beta.1") != std::string::npos);
    CHECK(report.find("Render misses: 3") != std::string::npos);
    CHECK(report.find("Input underruns: 7") != std::string::npos);
    CHECK(report.find("Streams red: 1") != std::string::npos);
    CHECK(report.find("unavailable") == std::string::npos);
    // Path separators only appear in redacted user folders, and there are none.
    CHECK(report.find('\\') == std::string::npos);
    CHECK(report.find('/') == std::string::npos);

    SupportCounters unavailable;
    unavailable.appVersion = "2.3.0";
    const auto missing = buildSupportReport(unavailable);
    CHECK(missing.find("Latency: unavailable") != std::string::npos);
    CHECK(missing.find("FIFO counters: unavailable") != std::string::npos);
    CHECK(missing.find("Structure: unavailable") != std::string::npos);
    CHECK(missing.find("Render misses:") == std::string::npos);
    CHECK(missing.find("Streams red:") == std::string::npos);
}

TEST_CASE("release tag validation rejects anything but dotted numbers", "[support][release]") {
    CHECK(isValidReleaseTag("v2.4.0"));
    CHECK(isValidReleaseTag("2.4.0"));
    CHECK(isValidReleaseTag("V2.4.0"));
    CHECK(isValidReleaseTag("v2"));
    CHECK(isValidReleaseTag("v2.4.0.1"));
    CHECK(releasePageUrl("v2.4.0")
          == "https://github.com/PixelAxolotl/PluginRack/releases/tag/v2.4.0");

    for (const char* hostile : {
             "", "v", "vv2.4.0", "v2.4.0-beta.1", "v2.4.0-beta1", "v2.4.0/../v1",
             "v2.4.0?x=1", "v2.4.0#frag", "v2.4.0 beta", "javascript:alert(1)",
             "https://evil.example/x", "v2..4", "v2.4.", "v2.4.0-", "v1234567890",
             "v2.4.0;calc", "v2.4.0%2f..", "v1.2.3.4.5.6.7.8.9.10.11.12.13.14"}) {
        INFO("tag: " << hostile);
        CHECK_FALSE(isValidReleaseTag(hostile));
        CHECK(releasePageUrl(hostile).empty());
    }
}

TEST_CASE("prerelease words with trailing digits are rejected", "[support][release]") {
    CHECK(isPrereleaseTag("v2.4.0-beta1"));
    CHECK(isPrereleaseTag("v2.4.0-preview1"));
    CHECK(isPrereleaseTag("v2.4.0-rc2"));
    CHECK(isPrereleaseTag("v2.4.0-alpha.1"));
    CHECK(isPrereleaseTag("v2.4.0-beta"));
    CHECK(isPrereleaseTag("2.4.0-BETA1"));
    CHECK_FALSE(isPrereleaseTag("v2.4.0"));
    CHECK_FALSE(isPrereleaseTag("v2.4.0-1"));
    CHECK_FALSE(isPrereleaseTag("v2.4.0-build1"));
}

TEST_CASE("release parsing picks the highest stable version", "[support][release]") {
    const std::string json = R"([
        {"tag_name":"v2.4.0-beta.2","name":"Beta","html_url":"https://example.com/beta","draft":false,"prerelease":false,"published_at":"2026-12-20T00:00:00Z"},
        {"tag_name":"v2.4.0-beta1","name":"Beta1","html_url":"https://example.com/beta1","draft":false,"prerelease":false,"published_at":"2026-12-20T00:00:00Z"},
        {"tag_name":"v2.3.1","name":"Patch","html_url":"https://example.com/231","draft":false,"prerelease":false,"published_at":"2026-11-01T00:00:00Z"},
        {"tag_name":"v2.4.0","name":"Stable","html_url":"https://example.com/240","draft":false,"prerelease":false,"published_at":"2026-12-01T00:00:00Z"},
        {"tag_name":"v2.5.0","name":"Draft","html_url":"https://example.com/draft","draft":true,"prerelease":false,"published_at":""},
        {"tag_name":"v2.6.0-rc1","name":"RC","html_url":"https://example.com/rc","draft":false,"prerelease":false,"published_at":""},
        {"tag_name":"v2.7.0","name":"Flagged pre","html_url":"https://example.com/pre","draft":false,"prerelease":true,"published_at":""}
    ])";

    const auto parsed = parseStableRelease(json);
    REQUIRE(parsed.status == ReleaseParseStatus::Ok);
    REQUIRE(parsed.release.found);
    CHECK(parsed.release.tag == "v2.4.0");
    CHECK(parsed.release.name == "Stable");
    // The URL comes from the compile-time prefix and validated tag only.
    CHECK(releasePageUrl(parsed.release.tag)
          == "https://github.com/PixelAxolotl/PluginRack/releases/tag/v2.4.0");
}

TEST_CASE("hostile tags and URLs never become the release page", "[support][release]") {
    const std::string json = R"json([
        {"tag_name":"javascript:alert(1)","name":"Hostile","html_url":"javascript:alert(1)","draft":false,"prerelease":false},
        {"tag_name":"v2.4.0?x=1","name":"Query","html_url":"https://evil.example/x","draft":false,"prerelease":false},
        {"tag_name":"v2.4.0/../v9","name":"Traversal","html_url":"https://evil.example/y","draft":false,"prerelease":false},
        {"tag_name":"v2.4.0\\evil","name":"Slash","html_url":"https://evil.example/z","draft":false,"prerelease":false},
        {"tag_name":"v2.9.0","name":"Good","html_url":"https://evil.example/not-the-release","draft":false,"prerelease":false}
    ])json";

    const auto parsed = parseStableRelease(json);
    REQUIRE(parsed.status == ReleaseParseStatus::Ok);
    CHECK(parsed.release.tag == "v2.9.0");
    const auto url = releasePageUrl(parsed.release.tag);
    CHECK(url == "https://github.com/PixelAxolotl/PluginRack/releases/tag/v2.9.0");
    CHECK(url.find("evil.example") == std::string::npos);

    const auto onlyHostile = parseStableRelease(R"json([
        {"tag_name":"javascript:alert(1)","draft":false,"prerelease":false},
        {"tag_name":"v2.4.0-beta1","draft":false,"prerelease":false}
    ])json");
    CHECK(onlyHostile.status == ReleaseParseStatus::NoStableRelease);
    CHECK_FALSE(onlyHostile.release.found);
}

TEST_CASE("parse failure is distinct from no stable release", "[support][release]") {
    CHECK(parseStableRelease("").status == ReleaseParseStatus::InvalidResponse);
    CHECK(parseStableRelease("not json").status == ReleaseParseStatus::InvalidResponse);
    CHECK(parseStableRelease("{}").status == ReleaseParseStatus::InvalidResponse);
    CHECK(parseStableRelease("null").status == ReleaseParseStatus::InvalidResponse);
    CHECK(parseStableRelease("[]").status == ReleaseParseStatus::NoStableRelease);
    CHECK(parseStableRelease(R"([{"tag_name":"v1.0.0","prerelease":true}])").status
          == ReleaseParseStatus::NoStableRelease);
    CHECK(parseStableRelease(R"([{"name":"no tag","draft":false}])").status
          == ReleaseParseStatus::NoStableRelease);
}

TEST_CASE("version comparison is dotted and handles prerelease suffixes", "[support][release]") {
    CHECK(compareVersions("v2.4.0", "2.3.9") > 0);
    CHECK(compareVersions("2.4", "2.4.0") == 0);
    CHECK(compareVersions("2.10.0", "2.9.9") > 0);
    CHECK(compareVersions("2.3.0", "v2.3.0") == 0);
    CHECK(isNewerVersion("v2.4.0", "2.3.0"));
    CHECK_FALSE(isNewerVersion("v2.3.0", "2.3.0"));
    CHECK_FALSE(isNewerVersion("2.2.9", "2.3.0"));

    CHECK(compareVersions("2.4.0-beta.1", "2.4.0") < 0);
    CHECK(compareVersions("2.4.0", "2.4.0-beta.1") > 0);
    CHECK(compareVersions("2.4.0", "2.4.0") == 0);
    CHECK(compareVersions("2.4.0-beta.1", "2.4.0-beta.1") == 0);
    CHECK(compareVersions("2.4.0-beta.1", "2.3.9") > 0);
    CHECK(isNewerVersion("2.4.0-beta.1", "2.3.9"));
    CHECK(compareVersions("2.4.0-beta.2", "2.4.0-beta.1") > 0);
    CHECK(compareVersions("2.4.0-beta.10", "2.4.0-beta.2") > 0);
    CHECK(compareVersions("2.4.0-rc.1", "2.4.0-beta.1") > 0);
    CHECK(compareVersions("v2.4.0-beta.1", "2.4.0") < 0);
    CHECK(isNewerVersion("v2.4.0", "2.4.0-beta.1"));
    CHECK_FALSE(isNewerVersion("v2.4.0-beta.1", "2.4.0"));
    CHECK_FALSE(isNewerVersion("v2.4.0-beta.1", "2.4.0-beta.1"));

    // Huge components saturate instead of overflowing signed arithmetic.
    CHECK(compareVersions("v99999999999999999999999999.0", "v2.0") > 0);
    CHECK(compareVersions("99999999999999999999999999", "99999999999999999999999999") == 0);
}
