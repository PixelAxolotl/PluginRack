#include <pluginrack/ClipLatch.h>
#include <pluginrack/SafetyWarnings.h>
#include <pluginrack/StripMetering.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace {

constexpr double kRate = 48000.0;
constexpr double kPi = 3.14159265358979323846;

std::vector<float> sineWave(double amplitude, double freq, double phase, int frames) {
    std::vector<float> out(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        out[static_cast<std::size_t>(i)] = static_cast<float>(
            amplitude * std::sin(2.0 * kPi * freq * i / kRate + phase));
    }
    return out;
}

bool contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

pluginrack::WarningSnapshot basicSnapshot() {
    pluginrack::WarningSnapshot snapshot;
    snapshot.channels.push_back({{1, "Mic", false}, false});
    snapshot.channels.push_back({{2, "System", false}, true});
    snapshot.outputs.push_back({{10, "Mains", false}, true, false});
    snapshot.outputs.push_back({{11, "Headphones", false}, false, false});
    return snapshot;
}

} // namespace

TEST_CASE("a normal peak below full scale is not a clipping warning", "[warnings]") {
    pluginrack::StripMetering strip;
    const auto normal = sineWave(0.8, 1000.0, 0.0, 480);
    strip.process(normal.data(), normal.data(), 480, kRate);
    REQUIRE_FALSE(strip.clipLatched());
    REQUIRE(strip.truePeak() < 1.0f);

    pluginrack::ClipLatch latch;
    latch.observe(0.99f, 0.999f);
    REQUIRE_FALSE(latch.latched());

    pluginrack::WarningSnapshot snapshot;
    snapshot.channels.push_back({{1, "Normal", strip.clipLatched()}, false});
    const auto warnings = pluginrack::evaluateWarnings(snapshot);
    REQUIRE(warnings.clipping.empty());
    REQUIRE(warnings.feedback.empty());
    REQUIRE(warnings.empty());
    REQUIRE(warnings.text().empty());
}

TEST_CASE("latched full-scale peaks become named clipping warnings", "[warnings]") {
    pluginrack::StripMetering hotChannel;
    const auto hot = sineWave(1.0, kRate / 4.0, kPi / 4.0, 2400);
    hotChannel.process(hot.data(), hot.data(), 2400, kRate);
    REQUIRE(hotChannel.clipLatched());

    pluginrack::StripMetering normalChannel;
    const auto quiet = sineWave(0.5, 1000.0, 0.0, 480);
    normalChannel.process(quiet.data(), quiet.data(), 480, kRate);
    REQUIRE_FALSE(normalChannel.clipLatched());

    pluginrack::WarningSnapshot snapshot;
    snapshot.channels.push_back({{1, "Hot", hotChannel.clipLatched()}, false});
    snapshot.channels.push_back({{2, "Quiet", normalChannel.clipLatched()}, false});
    snapshot.outputs.push_back({{10, "Mains", hotChannel.clipLatched()}, true, false});

    const auto warnings = pluginrack::evaluateWarnings(snapshot);
    REQUIRE(warnings.clipping.size() == 2);
    REQUIRE(warnings.clipping[0] == "Hot");
    REQUIRE(warnings.clipping[1] == "Mains");
    REQUIRE(warnings.feedback.empty());
    REQUIRE(warnings.text().rfind("Clipping: Hot, Mains", 0) == 0);
    REQUIRE_FALSE(contains(warnings.text(), "Quiet"));
}

TEST_CASE("only a system loopback reaching a system default output warns",
          "[warnings]") {
    auto snapshot = basicSnapshot();
    snapshot.channelToOutput.push_back({2, 10}); // loopback -> default output
    snapshot.channelToOutput.push_back({1, 10}); // mic -> default output (safe)
    snapshot.channelToOutput.push_back({2, 11}); // loopback -> headphones (safe)
    snapshot.channelToBus.push_back({2, 20});    // loopback -> bus -> default
    snapshot.busToOutput.push_back({20, 10});
    snapshot.buses.push_back({20, "Monitor bus", false});

    const auto warnings = pluginrack::evaluateWarnings(snapshot);
    REQUIRE(warnings.feedback.size() == 1);
    REQUIRE(contains(warnings.feedback[0], "'System' (system loopback)"));
    REQUIRE(contains(warnings.feedback[0], "'Mains' (system default output)"));
    REQUIRE_FALSE(contains(warnings.feedback[0], "Mic"));
    REQUIRE(contains(warnings.text(), "Possible feedback loop: "));
}

TEST_CASE("safe routes stay quiet", "[warnings]") {
    {
        auto snapshot = basicSnapshot();
        snapshot.channelToOutput.push_back({1, 10}); // mic to default output
        REQUIRE(pluginrack::evaluateWarnings(snapshot).empty());
    }
    {
        auto snapshot = basicSnapshot();
        snapshot.channelToOutput.push_back({2, 11}); // loopback to named output
        REQUIRE(pluginrack::evaluateWarnings(snapshot).empty());
    }
    {
        pluginrack::WarningSnapshot snapshot;
        snapshot.channels.push_back({{1, "System", false}, true});
        snapshot.outputs.push_back({{10, "Mains", false}, true, true}); // muted
        snapshot.channelToOutput.push_back({1, 10});
        REQUIRE(pluginrack::evaluateWarnings(snapshot).empty());
    }
    REQUIRE(pluginrack::evaluateWarnings(basicSnapshot()).empty());
}

TEST_CASE("feedback through a bus chain is named and graph cycles terminate",
          "[warnings]") {
    pluginrack::WarningSnapshot snapshot;
    snapshot.channels.push_back({{1, "System", false}, true});
    snapshot.buses.push_back({10, "Bus A", false});
    snapshot.buses.push_back({11, "Bus B", false});
    snapshot.outputs.push_back({{20, "Mains", false}, true, false});
    snapshot.channelToBus.push_back({1, 10});
    snapshot.busToBus.push_back({10, 11});
    snapshot.busToBus.push_back({11, 10}); // cycle in the snapshot
    snapshot.busToOutput.push_back({11, 20});

    const auto warnings = pluginrack::evaluateWarnings(snapshot);
    REQUIRE(warnings.feedback.size() == 1);
    REQUIRE(warnings.feedback[0]
            == "'System' (system loopback) -> 'Bus A' -> 'Bus B' -> 'Mains' (system default output)");
}
