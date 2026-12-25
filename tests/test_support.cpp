#include <catch2/catch_test_macros.hpp>

#include <pluginrack/Support.h>

namespace {

using pluginrack::buildSupportReport;
using pluginrack::compareVersions;
using pluginrack::isNewerVersion;
using pluginrack::newestStableRelease;
using pluginrack::redactPersonalInfo;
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

TEST_CASE("support report carries counters and no free text", "[support][privacy]") {
    SupportCounters counters;
    counters.appVersion = "2.3.0";
    counters.platform = "Windows";
    counters.sampleRate = 48000.0;
    counters.renderMisses = 3;
    counters.inputUnderruns = 7;
    counters.streamsRed = 1;

    const auto report = buildSupportReport(counters);
    CHECK(report.find("Version: 2.3.0") != std::string::npos);
    CHECK(report.find("Render misses: 3") != std::string::npos);
    CHECK(report.find("Input underruns: 7") != std::string::npos);
    CHECK(report.find("Streams red: 1") != std::string::npos);
    // Path separators only appear in redacted user folders, and there are none.
    CHECK(report.find('\\') == std::string::npos);
    CHECK(report.find('/') == std::string::npos);
}

TEST_CASE("release parsing picks the highest stable version", "[support][release]") {
    const std::string json = R"([
        {"tag_name":"v2.4.0-beta.2","name":"Beta","html_url":"https://example.com/beta","draft":false,"prerelease":false,"published_at":"2026-12-20T00:00:00Z"},
        {"tag_name":"v2.3.1","name":"Patch","html_url":"https://example.com/231","draft":false,"prerelease":false,"published_at":"2026-11-01T00:00:00Z"},
        {"tag_name":"v2.4.0","name":"Stable","html_url":"https://example.com/240","draft":false,"prerelease":false,"published_at":"2026-12-01T00:00:00Z"},
        {"tag_name":"v2.5.0","name":"Draft","html_url":"https://example.com/draft","draft":true,"prerelease":false,"published_at":""},
        {"tag_name":"v2.6.0-rc1","name":"RC","html_url":"https://example.com/rc","draft":false,"prerelease":false,"published_at":""},
        {"tag_name":"v2.7.0","name":"Flagged pre","html_url":"https://example.com/pre","draft":false,"prerelease":true,"published_at":""}
    ])";

    const auto release = newestStableRelease(json);
    REQUIRE(release.found);
    CHECK(release.tag == "v2.4.0");
    CHECK(release.url == "https://example.com/240");
}

TEST_CASE("release parsing rejects malformed or empty input", "[support][release]") {
    CHECK_FALSE(newestStableRelease("").found);
    CHECK_FALSE(newestStableRelease("not json").found);
    CHECK_FALSE(newestStableRelease("[]").found);
    CHECK_FALSE(newestStableRelease(R"([{"tag_name":"v1.0.0","prerelease":true}])").found);
    CHECK_FALSE(newestStableRelease(R"([{"name":"no tag","draft":false}])").found);
}

TEST_CASE("version comparison is dotted and ignores a leading v", "[support][release]") {
    CHECK(compareVersions("v2.4.0", "2.3.9") > 0);
    CHECK(compareVersions("2.4", "2.4.0") == 0);
    CHECK(compareVersions("2.10.0", "2.9.9") > 0);
    CHECK(compareVersions("2.3.0", "v2.3.0") == 0);
    CHECK(isNewerVersion("v2.4.0", "2.3.0"));
    CHECK_FALSE(isNewerVersion("v2.3.0", "2.3.0"));
    CHECK_FALSE(isNewerVersion("2.2.9", "2.3.0"));
}
