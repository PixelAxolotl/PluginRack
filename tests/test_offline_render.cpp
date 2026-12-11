#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "pluginrack/DeviceRegistry.h"
#include "pluginrack/LimiterEffect.h"
#include "pluginrack/OfflineRenderer.h"
#include "pluginrack/PluginHost.h"
#include "pluginrack/SceneAvailability.h"
#include "pluginrack/WavWriter.h"

#include "support/TestPlugins.h"

namespace {

class AllPresent : public pluginrack::DeviceRegistry {
public:
    bool hasInput(const std::string&) const override { return true; }
    bool hasOutput(const std::string&) const override { return true; }
};

class FailProcessPlugin : public pluginrack::IPluginInstance {
public:
    void prepare(double /*sampleRate*/, int /*maxBlockFrames*/) override {}
    pluginrack::ProcessResult process(pluginrack::AudioBlock& /*block*/) noexcept override {
        return pluginrack::ProcessResult::Failed;
    }
    void reset() noexcept override {}
};

class FailProcessFactory : public pluginrack::IPluginFactory {
public:
    std::unique_ptr<pluginrack::IPluginInstance> create(
        const std::string& /*pluginPath*/, std::string* error) override {
        if (error != nullptr) {
            error->clear();
        }
        return std::make_unique<FailProcessPlugin>();
    }
};

pluginrack::Scene makeScene() {
    pluginrack::Scene scene;
    scene.schemaVersion = 1;
    scene.name = "offline";
    scene.sampleRate = 48000;
    scene.bufferFrames = 256;
    return scene;
}

void addChannel(pluginrack::Scene& scene, std::uint32_t id) {
    pluginrack::Channel channel;
    channel.id = id;
    channel.name = "ch" + std::to_string(id);
    channel.layout = pluginrack::ChannelLayout::Mono;
    channel.gainDb = 0.0f;
    channel.pan = 0.0f;
    scene.channels.push_back(channel);
}

void addOutput(pluginrack::Scene& scene, std::uint32_t id) {
    pluginrack::Output output;
    output.id = id;
    output.name = "out" + std::to_string(id);
    scene.outputs.push_back(output);
}

void addRoute(pluginrack::Scene& scene, std::uint32_t channelId, std::uint32_t outputId) {
    pluginrack::Route route;
    route.channelId = channelId;
    route.outputId = outputId;
    route.sendGainDb = 0.0f;
    scene.routes.push_back(route);
}

pluginrack::SceneAvailability allAvailable(const pluginrack::Scene& scene) {
    const AllPresent registry;
    return pluginrack::resolveAvailability(scene, registry);
}

void addInsert(pluginrack::Scene& scene, std::uint32_t slotId) {
    pluginrack::InsertSlot slot;
    slot.id = slotId;
    slot.pluginPath = "/halve";
    slot.pluginName = "test-plugin";
    scene.channels[0].inserts.push_back(slot);
    scene.channels[0].chain.push_back({pluginrack::ChainItemType::Insert, slotId});
}

float bufferPeak(const std::vector<std::vector<float>>& result) {
    float peak = 0.0f;
    for (const float sample : result[0]) {
        peak = std::max(peak, std::fabs(sample));
    }
    return peak;
}

} // namespace

TEST_CASE("sine render has the expected amplitude and frequency") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);

    constexpr int kFrames = 48000;
    const std::vector<std::vector<float>> result =
        pluginrack::renderSine(scene, allAvailable(scene), 440.0f, 1.0f, kFrames);
    REQUIRE(result.size() == 1);
    REQUIRE(result[0].size() == static_cast<std::size_t>(kFrames) * 2);

    float peak = 0.0f;
    for (const float sample : result[0]) {
        const float abs = std::fabs(sample);
        if (abs > peak) {
            peak = abs;
        }
    }
    REQUIRE(peak == Catch::Approx(0.70710678f).epsilon(0.01f));

    int lastSign = 0;
    int signChanges = 0;
    for (int i = 0; i < kFrames; ++i) {
        const float sample = result[0][static_cast<std::size_t>(i) * 2];
        const int sign = sample > 0.0f ? 1 : (sample < 0.0f ? -1 : 0);
        if (sign == 0) {
            continue;
        }
        if (lastSign != 0 && sign != lastSign) {
            ++signChanges;
        }
        lastSign = sign;
    }
    REQUIRE(std::abs(signChanges - 880) <= 2);
}

TEST_CASE("offline render matches the live engine's split send levels") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    scene.routes.front().sendGainDb = 0.0f;
    scene.routes.front().sendGainDbR = -60.0f;

    constexpr int kFrames = 512;
    const std::vector<std::vector<float>> result =
        pluginrack::renderSine(scene, allAvailable(scene), 440.0f, 1.0f, kFrames);
    REQUIRE(result.size() == 1);

    float peakLeft = 0.0f;
    float peakRight = 0.0f;
    for (int i = 0; i < kFrames; ++i) {
        peakLeft = std::max(peakLeft, std::fabs(result[0][static_cast<std::size_t>(i) * 2]));
        peakRight =
            std::max(peakRight, std::fabs(result[0][static_cast<std::size_t>(i) * 2 + 1]));
    }
    // Right send is -60 dB, so the right side carries no usable signal; the
    // old single-gain cache made both sides identical.
    REQUIRE(peakLeft > 0.5f);
    REQUIRE(peakRight < 0.002f);
}

TEST_CASE("render returns one buffer per output") {    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addOutput(scene, 2);
    addRoute(scene, 1, 1);
    addRoute(scene, 1, 2);

    constexpr int kFrames = 512;
    const std::vector<std::vector<float>> result =
        pluginrack::renderSine(scene, allAvailable(scene), 440.0f, 1.0f, kFrames);
    REQUIRE(result.size() == 2);
    REQUIRE(result[0].size() == static_cast<std::size_t>(kFrames) * 2);
    REQUIRE(result[1].size() == static_cast<std::size_t>(kFrames) * 2);
}

TEST_CASE("offline chain passes the eq high-pass slope through to the output") {
    // End-to-end audio check for the slope setting: the same 60 Hz tone
    // rendered through a 500 Hz high-pass must come out quieter at 48 dB/oct
    // than at 12 dB/oct.
    auto renderWithSlope = [](int slope) {
        pluginrack::Scene scene = makeScene();
        addChannel(scene, 1);
        addOutput(scene, 1);
        addRoute(scene, 1, 1);
        scene.channels[0].eqEnabled = true;
        scene.channels[0].chain = {{pluginrack::ChainItemType::Eq, 0}};
        auto bands = pluginrack::defaultEqBands();
        bands[0].freqHz = 500.0f;
        bands[0].slopeDbPerOct = slope;
        scene.channels[0].eqBands = bands;
        const auto buffer =
            pluginrack::renderSine(scene, allAvailable(scene), 60.0f, 0.5f, 24000);
        float peak = 0.0f;
        for (std::size_t i = 12000 * 2; i < buffer[0].size(); ++i) {
            peak = std::max(peak, std::fabs(buffer[0][i]));
        }
        return peak;
    };

    const float gentle = renderWithSlope(12);
    const float steep = renderWithSlope(48);
    REQUIRE(gentle > 0.0f);
    REQUIRE(steep < gentle * 0.5f);
}

TEST_CASE("offline chain holds the limiter ceiling on a loud sine") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    // A default strip carries no limiter: add one and route it in the chain.
    pluginrack::LimiterEffect limiter;
    limiter.ceilingDb = -6.0f;
    scene.channels[0].limiterEffects = {limiter};
    scene.channels[0].chain = {{pluginrack::ChainItemType::Limiter, 0}};

    auto measurePeak = [](const std::vector<std::vector<float>>& buffer) {
        float peak = 0.0f;
        for (std::size_t i = 12000 * 2; i < buffer[0].size(); ++i) {
            peak = std::max(peak, std::fabs(buffer[0][i]));
        }
        return peak;
    };

    pluginrack::Scene plain = scene;
    plain.channels[0].limiterEffects.clear();
    plain.channels[0].chain.clear();
    const float reference =
        measurePeak(pluginrack::renderSine(plain, allAvailable(plain), 440.0f, 1.0f, 24000));

    const float limited =
        measurePeak(pluginrack::renderSine(scene, allAvailable(scene), 440.0f, 1.0f, 24000));
    REQUIRE(reference > 0.1f);
    // -6 dBFS is 0.5012 of full scale: the limited peak lands near that
    // fraction of the unprocessed one.
    REQUIRE(limited / reference <= 0.53f);
    REQUIRE(limited / reference > 0.44f);
}

TEST_CASE("wav header is 16-bit stereo at 48 kHz") {
    const std::vector<float> samples(100 * 2, 0.0f);
    const std::string path =
        (std::filesystem::temp_directory_path() / "pluginrack-wav-test.wav").string();
    REQUIRE(pluginrack::writeWav(path, samples, 2, 48000));

    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.good());
    char header[44] = {};
    file.read(header, sizeof(header));
    REQUIRE(file.gcount() == sizeof(header));
    REQUIRE(std::string(header, 4) == "RIFF");
    REQUIRE(std::string(header + 8, 4) == "WAVE");
    const auto u16 = [&](int offset) {
        return static_cast<unsigned int>(static_cast<unsigned char>(header[offset])) |
               (static_cast<unsigned int>(static_cast<unsigned char>(header[offset + 1]))
                << 8);
    };
    const auto u32 = [&](int offset) {
        return u16(offset) | (u16(offset + 2) << 16);
    };
    REQUIRE(u16(22) == 2);
    REQUIRE(u32(24) == 48000);
    REQUIRE(u16(34) == 16);
    file.seekg(0, std::ios::end);
    REQUIRE(file.tellg() == 44 + 100 * 4);

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST_CASE("wav conversion maps non-finite samples to zero") {
    const std::vector<float> samples = {
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        0.25f,
    };
    const std::string path =
        (std::filesystem::temp_directory_path() / "pluginrack-wav-non-finite-test.wav").string();
    REQUIRE(pluginrack::writeWav(path, samples, 2, 48000));

    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.good());
    file.seekg(44);
    char data[8] = {};
    file.read(data, sizeof(data));
    REQUIRE(file.gcount() == sizeof(data));
    const auto s16 = [&](int offset) {
        const auto low = static_cast<unsigned int>(static_cast<unsigned char>(data[offset]));
        const auto high = static_cast<unsigned int>(static_cast<unsigned char>(data[offset + 1]));
        return static_cast<std::int16_t>(low | (high << 8));
    };
    REQUIRE(s16(0) == 0);
    REQUIRE(s16(2) == 0);
    REQUIRE(s16(4) == 0);
    REQUIRE(s16(6) == 8192);

    std::error_code ec;
    file.close();
    std::filesystem::remove(path, ec);
}

TEST_CASE("wav writer rejects incomplete frames") {
    const std::vector<float> samples = {0.0f, 0.0f, 0.0f};
    const std::string path =
        (std::filesystem::temp_directory_path() / "pluginrack-wav-invalid-test.wav").string();
    std::error_code ec;
    std::filesystem::remove(path, ec);
    REQUIRE_FALSE(pluginrack::writeWav(path, samples, 2, 48000));
    REQUIRE_FALSE(std::filesystem::exists(path));
}

TEST_CASE("offline render runs inserts through the factory") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    addInsert(scene, 1);

    constexpr int kFrames = 48000;
    pluginrack::test::HalfFactory factory;
    const std::vector<std::vector<float>> withInsert = pluginrack::renderSine(
        scene, allAvailable(scene), 440.0f, 1.0f, kFrames, &factory);
    REQUIRE(withInsert.size() == 1);

    pluginrack::Scene plain = scene;
    plain.channels[0].inserts.clear();
    plain.channels[0].chain.clear();
    const std::vector<std::vector<float>> withoutInsert = pluginrack::renderSine(
        plain, allAvailable(plain), 440.0f, 1.0f, kFrames, &factory);
    REQUIRE(withoutInsert.size() == 1);

    // HalvePlugin multiplies by 0.5, so the insert peak is half the dry peak.
    REQUIRE(bufferPeak(withoutInsert) > 0.1f);
    REQUIRE(bufferPeak(withInsert) ==
            Catch::Approx(bufferPeak(withoutInsert) * 0.5f).epsilon(0.01f));
}

TEST_CASE("offline render throws without factory when inserts exist") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    addInsert(scene, 1);

    REQUIRE_THROWS_WITH(pluginrack::renderSine(scene, allAvailable(scene), 440.0f, 1.0f,
                                               512),
                        "renderSine: scene has inserts but no plugin factory");
}

TEST_CASE("offline render fails when factory cannot create") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    addInsert(scene, 1);

    pluginrack::test::FailingFactory factory;
    REQUIRE_THROWS_MATCHES(pluginrack::renderSine(scene, allAvailable(scene), 440.0f, 1.0f,
                                                  512, &factory),
                           std::runtime_error,
                           Catch::Matchers::MessageMatches(Catch::Matchers::StartsWith(
                               "renderSine: plugin factory failed to create")));
}

TEST_CASE("offline render feeds an item tap on a bypassed insert") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addOutput(scene, 2);
    addRoute(scene, 1, 1);
    addInsert(scene, 1);
    scene.channels[0].inserts[0].bypassed = true;

    pluginrack::Route tapped;
    tapped.channelId = 1;
    tapped.outputId = 2;
    tapped.tap.kind = pluginrack::Tap::Kind::Item;
    tapped.tap.itemId = 1;
    tapped.tap.hasItemType = true;
    tapped.tap.itemType = pluginrack::ChainItemType::Insert;
    scene.routes.push_back(tapped);

    // This factory can never create a plugin, so a successful render proves
    // the bypassed slot never reached it. The tapped output must still carry
    // the dry pre-fader signal (the unit sine at full amplitude) instead of
    // the silence an unbuilt InsertChain would feed it.
    pluginrack::test::FailingFactory factory;
    const auto rendered = pluginrack::renderSine(scene, allAvailable(scene), 440.0f, 1.0f,
                                                  48000, &factory);
    REQUIRE(rendered.size() == 2);
    const std::vector<std::vector<float>> tappedOnly{rendered[1]};
    REQUIRE(bufferPeak(tappedOnly) == Catch::Approx(1.0f).epsilon(0.02f));
    REQUIRE(bufferPeak(rendered) > 0.1f);
}

TEST_CASE("offline render fails when an insert fails mid-render") {
    pluginrack::Scene scene = makeScene();
    addChannel(scene, 1);
    addOutput(scene, 1);
    addRoute(scene, 1, 1);
    addInsert(scene, 1);

    FailProcessFactory factory;
    REQUIRE_THROWS_MATCHES(pluginrack::renderSine(scene, allAvailable(scene), 440.0f, 1.0f,
                                                  512, &factory),
                           std::runtime_error,
                           Catch::Matchers::MessageMatches(Catch::Matchers::StartsWith(
                               "renderSine: an insert failed while rendering")));
}
