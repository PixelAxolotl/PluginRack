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

pluginrack::WarningChannel channel(std::uint32_t id, std::string name,
                                   bool loopback = false, bool muted = false,
                                   bool soloed = false) {
    pluginrack::WarningChannel out;
    out.strip = {id, std::move(name), false};
    out.systemLoopback = loopback;
    out.muted = muted;
    out.soloed = soloed;
    return out;
}

pluginrack::WarningBus bus(std::uint32_t id, std::string name, bool muted = false) {
    pluginrack::WarningBus out;
    out.strip = {id, std::move(name), false};
    out.muted = muted;
    return out;
}

pluginrack::WarningOutput output(std::uint32_t id, std::string name,
                                 bool systemDefault = false, bool muted = false,
                                 bool monitor = false) {
    pluginrack::WarningOutput out;
    out.strip = {id, std::move(name), false};
    out.systemDefault = systemDefault;
    out.muted = muted;
    out.monitor = monitor;
    return out;
}

pluginrack::WarningSnapshot basicSnapshot() {
    pluginrack::WarningSnapshot snapshot;
    snapshot.channels.push_back(channel(1, "Mic"));
    snapshot.channels.push_back(channel(2, "System", true));
    snapshot.outputs.push_back(output(10, "Mains", true));
    snapshot.outputs.push_back(output(11, "Headphones"));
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
    auto normalChannel = channel(1, "Normal");
    normalChannel.strip.clipping = strip.clipLatched();
    snapshot.channels.push_back(normalChannel);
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
    auto hotWarning = channel(1, "Hot");
    hotWarning.strip.clipping = hotChannel.clipLatched();
    snapshot.channels.push_back(hotWarning);
    auto quietWarning = channel(2, "Quiet");
    quietWarning.strip.clipping = normalChannel.clipLatched();
    snapshot.channels.push_back(quietWarning);
    auto mains = output(10, "Mains", true);
    mains.strip.clipping = hotChannel.clipLatched();
    snapshot.outputs.push_back(mains);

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
    snapshot.buses.push_back(bus(20, "Monitor bus"));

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
        snapshot.channels.push_back(channel(1, "System", true));
        snapshot.outputs.push_back(output(10, "Mains", true, true)); // muted
        snapshot.channelToOutput.push_back({1, 10});
        REQUIRE(pluginrack::evaluateWarnings(snapshot).empty());
    }
    REQUIRE(pluginrack::evaluateWarnings(basicSnapshot()).empty());
}

TEST_CASE("channel mute and solo silence only post-fader taps", "[warnings]") {
    {
        auto snapshot = basicSnapshot();
        snapshot.channels[1].muted = true;
        snapshot.channelToOutput.push_back({2, 10, true});
        REQUIRE(pluginrack::evaluateWarnings(snapshot).empty());
    }
    {
        auto snapshot = basicSnapshot();
        snapshot.channels[1].muted = true;
        snapshot.channelToOutput.push_back({2, 10, false}); // Input/Item tap
        REQUIRE(pluginrack::evaluateWarnings(snapshot).feedback.size() == 1);
    }
    {
        auto snapshot = basicSnapshot();
        snapshot.channels.push_back(channel(3, "Soloed", false, false, true));
        snapshot.channelToOutput.push_back({2, 10, true}); // solo-in-place
        REQUIRE(pluginrack::evaluateWarnings(snapshot).empty());
    }
    {
        auto snapshot = basicSnapshot();
        snapshot.channels.push_back(channel(3, "Soloed", false, false, true));
        snapshot.channelToOutput.push_back({2, 10, false}); // pre-fader
        REQUIRE(pluginrack::evaluateWarnings(snapshot).feedback.size() == 1);
    }
    {
        auto snapshot = basicSnapshot();
        snapshot.channels[1].soloed = true;
        snapshot.channelToOutput.push_back({2, 10, true});
        REQUIRE(pluginrack::evaluateWarnings(snapshot).feedback.size() == 1);
    }
}

TEST_CASE("bus mute silences post-fader taps but pre-fader taps still carry",
          "[warnings]") {
    {
        pluginrack::WarningSnapshot snapshot;
        snapshot.channels.push_back(channel(1, "System", true));
        snapshot.buses.push_back(bus(20, "Bus A", true));
        snapshot.outputs.push_back(output(10, "Mains", true));
        snapshot.channelToBus.push_back({1, 20, true});
        snapshot.busToOutput.push_back({20, 10, true});
        REQUIRE(pluginrack::evaluateWarnings(snapshot).empty());
    }
    {
        pluginrack::WarningSnapshot snapshot;
        snapshot.channels.push_back(channel(1, "System", true));
        snapshot.buses.push_back(bus(20, "Bus A", true));
        snapshot.outputs.push_back(output(10, "Mains", true));
        snapshot.channelToBus.push_back({1, 20, true});
        snapshot.busToOutput.push_back({20, 10, false}); // pre-fader bus tap
        REQUIRE(pluginrack::evaluateWarnings(snapshot).feedback.size() == 1);
    }
}

TEST_CASE("Listen solo keeps non-soloed channels unless the monitor is soloed",
          "[warnings]") {
    {
        auto snapshot = basicSnapshot();
        snapshot.listenSolo = true;
        snapshot.outputs.push_back(output(12, "Cue", false, false, true));
        snapshot.channels.push_back(channel(3, "Other", false, false, true));
        snapshot.channelToOutput.push_back({2, 10, true});
        REQUIRE(pluginrack::evaluateWarnings(snapshot).feedback.size() == 1);
    }
    {
        pluginrack::WarningSnapshot snapshot;
        snapshot.listenSolo = true;
        snapshot.channels.push_back(channel(1, "System", true, false, true));
        snapshot.outputs.push_back(output(10, "Mains", true, false, true));
        REQUIRE(pluginrack::evaluateWarnings(snapshot).feedback.size() == 1);
    }
    {
        pluginrack::WarningSnapshot snapshot;
        snapshot.listenSolo = true;
        snapshot.listenAfterFader = true;
        snapshot.channels.push_back(channel(1, "System", true, true, true));
        snapshot.outputs.push_back(output(10, "Mains", true, false, true));
        REQUIRE(pluginrack::evaluateWarnings(snapshot).empty());
    }
}

TEST_CASE("resolved Windows default named output matches the default endpoint",
          "[warnings]") {
    REQUIRE(pluginrack::warningDeviceIsSystemDefault("System Default", {}));
    REQUIRE(pluginrack::warningDeviceIsSystemDefault("Speakers (Realtek)", "Speakers (Realtek)"));
    REQUIRE_FALSE(pluginrack::warningDeviceIsSystemDefault("Headphones", "Speakers (Realtek)"));
    REQUIRE_FALSE(pluginrack::warningDeviceIsSystemDefault("", "Speakers (Realtek)"));
    REQUIRE_FALSE(pluginrack::warningDeviceIsSystemDefault("None - silent", "Speakers (Realtek)"));
}

TEST_CASE("feedback through a bus chain is named and graph cycles terminate",
          "[warnings]") {
    pluginrack::WarningSnapshot snapshot;
    snapshot.channels.push_back(channel(1, "System", true));
    snapshot.buses.push_back(bus(10, "Bus A"));
    snapshot.buses.push_back(bus(11, "Bus B"));
    snapshot.outputs.push_back(output(20, "Mains", true));
    snapshot.channelToBus.push_back({1, 10});
    snapshot.busToBus.push_back({10, 11});
    snapshot.busToBus.push_back({11, 10}); // cycle in the snapshot
    snapshot.busToOutput.push_back({11, 20});

    const auto warnings = pluginrack::evaluateWarnings(snapshot);
    REQUIRE(warnings.feedback.size() == 1);
    REQUIRE(warnings.feedback[0]
            == "'System' (system loopback) -> 'Bus A' -> 'Bus B' -> 'Mains' (system default output)");
}
