#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneValidator.h"
#include "pluginrack/MixerEngine.h"
#include "pluginrack/SpectralDenoiserEffect.h"

namespace {

constexpr double kSampleRate = 48000.0;

std::vector<float> noise(std::size_t size, std::uint32_t seed = 0x12345678u) {
    std::vector<float> samples(size, 0.0f);
    std::uint32_t state = seed;
    for (auto& sample : samples) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        sample = static_cast<float>(state) / static_cast<float>(std::numeric_limits<std::uint32_t>::max())
            * 2.0f - 1.0f;
    }
    return samples;
}

float rms(const std::vector<float>& samples, std::size_t begin) {
    double sum = 0.0;
    std::size_t count = 0;
    for (std::size_t i = begin; i < samples.size(); ++i) {
        sum += static_cast<double>(samples[i]) * samples[i];
        ++count;
    }
    return count == 0 ? 0.0f : static_cast<float>(std::sqrt(sum / static_cast<double>(count)));
}

void processInBlocks(pluginrack::SpectralDenoiserProcessor& processor, std::vector<float>& left,
                     std::vector<float>& right, int blockSize = 512) {
    for (std::size_t offset = 0; offset < left.size(); offset += static_cast<std::size_t>(blockSize)) {
        const int frames = static_cast<int>(std::min<std::size_t>(
            static_cast<std::size_t>(blockSize), left.size() - offset));
        processor.process(left.data() + offset, right.data() + offset, frames);
    }
}

} // namespace

TEST_CASE("spectral denoiser reports one frame of latency") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.reductionDb = 0.0f;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);
    REQUIRE(processor.latencySamples() == 512);

    auto input = noise(8192);
    auto left = input;
    auto right = input;
    processInBlocks(processor, left, right);

    for (std::size_t i = 1024; i < input.size(); ++i) {
        REQUIRE(left[i] == Catch::Approx(input[i - 512]).margin(1.0e-4f));
        REQUIRE(right[i] == Catch::Approx(input[i - 512]).margin(1.0e-4f));
    }
}

TEST_CASE("spectral denoiser latency does not depend on the host block size") {
    for (const int blockSize : {1, 17, 64, 128, 333, 1024, 4096}) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.reductionDb = 0.0f;
        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);

        auto input = noise(4096, 0x0badf00du);
        auto left = input;
        auto right = input;
        processInBlocks(processor, left, right, blockSize);

        for (std::size_t i = 1024; i < input.size(); ++i) {
            REQUIRE(left[i] == Catch::Approx(input[i - 512]).margin(1.0e-4f));
        }
    }
}

TEST_CASE("spectral denoiser learned profile protects a tone above the noise") {
    pluginrack::SpectralDenoiserEffect learning = pluginrack::makeDefaultSpectralDenoiserEffect();
    pluginrack::SpectralDenoiserProcessor learner;
    learner.prepare(kSampleRate);
    learner.setEffect(learning);
    learner.startLearning();

    auto trainingLeft = noise(static_cast<std::size_t>(kSampleRate * 1.5), 0x2468ace0u);
    for (auto& sample : trainingLeft) sample *= 0.02f;
    auto trainingRight = trainingLeft;
    processInBlocks(learner, trainingLeft, trainingRight);

    std::vector<float> profile;
    double profileRate = 0.0;
    REQUIRE(learner.takeLearnedProfile(profile, profileRate));
    REQUIRE(profileRate == Catch::Approx(kSampleRate));
    REQUIRE(profile.size() == static_cast<std::size_t>(pluginrack::kSpectralDenoiserBinCount));

    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.mode = pluginrack::SpectralDenoiserMode::Learn;
    effect.reductionDb = 18.0f;
    effect.noiseProfile = profile;
    effect.profileSampleRate = profileRate;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    std::vector<float> left(static_cast<std::size_t>(kSampleRate * 2.0));
    for (std::size_t i = 0; i < left.size(); ++i) {
        left[i] = 0.5f * std::sin(2.0 * 3.14159265358979323846 * 1000.0
                                  * static_cast<double>(i) / kSampleRate);
    }
    auto right = left;
    processInBlocks(processor, left, right);

    REQUIRE(rms(left, left.size() / 2) > 0.30f);
}

TEST_CASE("spectral denoiser remaps a learned profile to another sample rate") {
    pluginrack::SpectralDenoiserProcessor learner;
    learner.prepare(44100.0);
    learner.setEffect(pluginrack::makeDefaultSpectralDenoiserEffect());
    learner.startLearning();

    auto trainingLeft = noise(static_cast<std::size_t>(44100.0 * 1.5), 0x13579bdfu);
    for (auto& sample : trainingLeft) sample *= 0.02f;
    auto trainingRight = trainingLeft;
    processInBlocks(learner, trainingLeft, trainingRight);

    std::vector<float> profile;
    double profileRate = 0.0;
    REQUIRE(learner.takeLearnedProfile(profile, profileRate));
    REQUIRE(profileRate == Catch::Approx(44100.0));

    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.mode = pluginrack::SpectralDenoiserMode::Learn;
    effect.reductionDb = 24.0f;
    effect.noiseProfile = profile;
    effect.profileSampleRate = profileRate;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    auto input = noise(static_cast<std::size_t>(kSampleRate * 1.5), 0x2468ace0u);
    for (auto& sample : input) sample *= 0.02f;
    auto left = input;
    auto right = input;
    processInBlocks(processor, left, right);

    REQUIRE(rms(left, input.size() / 2) < rms(input, input.size() / 2) * 0.6f);
}

TEST_CASE("spectral denoiser bypass keeps the delay") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.bypassed = true;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    auto input = noise(8192, 0xabcdef01u);
    auto left = input;
    auto right = input;
    processInBlocks(processor, left, right);

    for (std::size_t i = 1024; i < input.size(); ++i) {
        REQUIRE(left[i] == Catch::Approx(input[i - 512]).margin(1.0e-4f));
    }
}

TEST_CASE("spectral denoiser bypass opens without a step and then passes everything on") {
    for (const float stereoLink : {100.0f, 20.0f}) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.reductionDb = 24.0f;
        effect.stereoLinkPercent = stereoLink;
        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);

        const auto input = noise(static_cast<std::size_t>(kSampleRate) * 3);
        const std::size_t off = 48000;
        const auto play = [&](std::size_t from, std::size_t to, std::vector<float>& out) {
            for (std::size_t i = from; i < to; i += 128) {
                std::vector<float> left(input.begin() + static_cast<std::ptrdiff_t>(i),
                                        input.begin() + static_cast<std::ptrdiff_t>(i + 128));
                auto right = left;
                processor.process(left.data(), right.data(), 128);
                out.insert(out.end(), left.begin(), left.end());
            }
        };
        std::vector<float> output;
        play(0, off, output);
        effect.bypassed = true;
        processor.setEffect(effect);
        play(off, input.size(), output);

        // The level rises from held down to untouched, never back.
        const auto level = [&](std::size_t from) {
            double sum = 0.0;
            for (std::size_t i = from; i < from + 4800; ++i) sum += static_cast<double>(output[i]) * output[i];
            return std::sqrt(sum / 4800.0);
        };
        REQUIRE(level(off - 4800) < 0.3);
        double before = 0.0;
        for (std::size_t i = off; i + 4800 <= output.size(); i += 4800) {
            REQUIRE(level(i) > before * 0.97);
            before = level(i);
        }
        for (std::size_t i = off + 72000; i < output.size(); ++i) {
            REQUIRE(output[i] == Catch::Approx(input[i - 512]).margin(2.0e-5));
        }
    }
}

TEST_CASE("spectral denoiser keeps its noise estimate when a setting changes") {
    // It used to start over with every knob movement. What played at that
    // moment became the noise, a voice as well, and was held down for seconds.
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.reductionDb = 24.0f;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    auto hiss = noise(static_cast<std::size_t>(kSampleRate) * 3);
    for (auto& sample : hiss) sample *= 0.003f;
    auto left = hiss;
    auto right = hiss;
    processInBlocks(processor, left, right);
    REQUIRE(rms(left, 48000) < rms(hiss, 48000) * 0.5f);

    auto voice = hiss;
    voice.resize(24000);
    for (std::size_t i = 0; i < voice.size(); ++i) {
        voice[i] += 0.3f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 1000.0 * static_cast<double>(i) / kSampleRate));
    }
    left = voice;
    right = voice;
    processInBlocks(processor, left, right);
    REQUIRE(rms(left, 4800) > rms(voice, 4800) * 0.8f);

    effect.thresholdOffsetDb = 0.5f;
    effect.mixPercent = 99.95f;
    processor.setEffect(effect);
    left = voice;
    right = voice;
    processInBlocks(processor, left, right);
    REQUIRE(rms(left, 4800) > rms(voice, 4800) * 0.8f);
}

TEST_CASE("spectral denoiser recovers from an absurd sample") {
    // Its power does not fit into a float: the noise estimate became infinite and
    // stayed so, which held everything down for good.
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.reductionDb = 24.0f;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    auto left = noise(static_cast<std::size_t>(kSampleRate) * 8);
    for (auto& sample : left) sample *= 0.003f;
    left[24000] = 1.0e25f;
    auto right = left;
    processInBlocks(processor, left, right);

    std::vector<float> tone(24000);
    for (std::size_t i = 0; i < tone.size(); ++i) {
        tone[i] = 0.3f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 1000.0 * static_cast<double>(i) / kSampleRate));
    }
    left = tone;
    right = tone;
    processInBlocks(processor, left, right);
    REQUIRE(rms(left, 4800) > rms(tone, 4800) * 0.8f);
}

TEST_CASE("spectral denoiser reduces steady noise") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.reductionDb = 24.0f;
    effect.mode = pluginrack::SpectralDenoiserMode::Adaptive;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    auto input = noise(96000, 0x0badc0deu);
    for (auto& sample : input) {
        sample *= 0.1f;
    }
    auto left = input;
    auto right = input;
    processInBlocks(processor, left, right);

    const float inputLevel = rms(input, 48000);
    const float outputLevel = rms(left, 48000);
    REQUIRE(outputLevel < inputLevel * 0.5f);
    REQUIRE(processor.currentReductionDb() > 6.0f);
}

TEST_CASE("spectral denoiser publishes band gain reduction") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.reductionDb = 24.0f;
    effect.mode = pluginrack::SpectralDenoiserMode::Adaptive;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    auto input = noise(96000, 0x13572468u);
    for (auto& sample : input) {
        sample *= 0.1f;
    }
    auto left = input;
    auto right = input;
    processInBlocks(processor, left, right);

    float peak = 0.0f;
    for (int band = 0; band < pluginrack::kSpectralDenoiserTrimBandCount; ++band) {
        const float reduction = processor.bandReductionDb(band);
        REQUIRE(std::isfinite(reduction));
        REQUIRE(reduction >= 0.0f);
        REQUIRE(reduction <= pluginrack::kSpectralDenoiserMaxReductionDb);
        peak = std::max(peak, reduction);
    }
    REQUIRE(peak > 6.0f);

    // Low log bands contain no bin of their own; the meter samples the gain
    // curve so every bar stays populated.
    for (int band = 0; band < pluginrack::kSpectralDenoiserTrimBandCount; ++band) {
        REQUIRE(processor.bandReductionDb(band) > 0.5f);
    }

    // Out-of-range bands read as silence rather than touching memory.
    REQUIRE(processor.bandReductionDb(-1) == 0.0f);
    REQUIRE(processor.bandReductionDb(pluginrack::kSpectralDenoiserTrimBandCount) == 0.0f);

    processor.reset();
    for (int band = 0; band < pluginrack::kSpectralDenoiserTrimBandCount; ++band) {
        REQUIRE(processor.bandReductionDb(band) == 0.0f);
    }
}

TEST_CASE("spectral denoiser interpolates trims between bands") {
    std::vector<float> trims(pluginrack::kSpectralDenoiserTrimBandCount, 0.0f);
    trims[4] = 12.0f;

    const double nyquist = 24000.0;
    const double low = pluginrack::kSpectralDenoiserTrimLowHz;
    const double ratio = nyquist / low;
    const auto frequencyAt = [&](double position) {
        return low * std::pow(ratio, position / pluginrack::kSpectralDenoiserTrimBandCount);
    };

    // Each band keeps its own value at its centre.
    REQUIRE(pluginrack::spectralDenoiserTrimDbAt(trims, frequencyAt(4.5), nyquist)
            == Catch::Approx(12.0f));
    REQUIRE(pluginrack::spectralDenoiserTrimDbAt(trims, frequencyAt(5.5), nyquist)
            == Catch::Approx(0.0f));

    // The curve blends across the boundary between bands.
    REQUIRE(pluginrack::spectralDenoiserTrimDbAt(trims, frequencyAt(5.0), nyquist)
            == Catch::Approx(6.0f));

    REQUIRE(pluginrack::spectralDenoiserTrimDbAt({}, frequencyAt(4.5), nyquist) == 0.0f);
}

TEST_CASE("spectral denoiser learns a noise profile") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.mode = pluginrack::SpectralDenoiserMode::Learn;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    auto left = noise(static_cast<std::size_t>(kSampleRate * 1.5), 0x5eed1234u);
    for (auto& sample : left) {
        sample *= 0.05f;
    }
    auto right = left;
    processor.startLearning();
    REQUIRE(processor.isLearning());
    processInBlocks(processor, left, right);

    REQUIRE_FALSE(processor.isLearning());
    REQUIRE(processor.learnProgress() == Catch::Approx(1.0f));

    std::vector<float> profile;
    double profileRate = 0.0;
    REQUIRE(processor.takeLearnedProfile(profile, profileRate));
    REQUIRE(profileRate == Catch::Approx(kSampleRate));
    REQUIRE(profile.size() == static_cast<std::size_t>(pluginrack::kSpectralDenoiserBinCount));
    double total = 0.0;
    for (float bin : profile) {
        REQUIRE(std::isfinite(bin));
        REQUIRE(bin >= 0.0f);
        total += bin;
    }
    REQUIRE(total > 0.0);
    REQUIRE_FALSE(processor.takeLearnedProfile(profile, profileRate));
}

TEST_CASE("spectral denoiser learns again after an untaken or cleared profile") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.mode = pluginrack::SpectralDenoiserMode::Learn;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    auto left = noise(static_cast<std::size_t>(kSampleRate * 1.5), 0x51ee7u);
    for (auto& sample : left) {
        sample *= 0.05f;
    }
    auto right = left;

    processor.startLearning();
    processInBlocks(processor, left, right);
    REQUIRE_FALSE(processor.isLearning());
    REQUIRE(processor.learnProgress() == Catch::Approx(1.0f));

    // The window never took the first profile (or the profile was cleared).
    // A second Learn must start from zero instead of reporting the stale
    // result as already finished.
    processor.startLearning();
    REQUIRE(processor.learnProgress() == Catch::Approx(0.0f));
    REQUIRE(processor.isLearning());
    processInBlocks(processor, left, right);
    REQUIRE_FALSE(processor.isLearning());

    std::vector<float> profile;
    double profileRate = 0.0;
    REQUIRE(processor.takeLearnedProfile(profile, profileRate));
    REQUIRE(profileRate == Catch::Approx(kSampleRate));
    REQUIRE_FALSE(processor.takeLearnedProfile(profile, profileRate));
}

TEST_CASE("spectral denoiser band trim changes how hard a band is cut") {
    pluginrack::SpectralDenoiserProcessor learner;
    learner.prepare(kSampleRate);
    learner.setEffect(pluginrack::makeDefaultSpectralDenoiserEffect());
    learner.startLearning();

    auto training = noise(static_cast<std::size_t>(kSampleRate * 1.5), 0x0ddc0ffe);
    for (auto& sample : training) sample *= 0.02f;
    auto trainingRight = training;
    processInBlocks(learner, training, trainingRight);

    std::vector<float> profile;
    double profileRate = 0.0;
    REQUIRE(learner.takeLearnedProfile(profile, profileRate));

    auto render = [&](float trimDb) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.mode = pluginrack::SpectralDenoiserMode::Learn;
        effect.reductionDb = 18.0f;
        effect.noiseProfile = profile;
        effect.profileSampleRate = profileRate;
        effect.profileTrimDb.assign(pluginrack::kSpectralDenoiserTrimBandCount, trimDb);

        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);

        const auto size = static_cast<std::size_t>(kSampleRate * 1.5);
        std::vector<float> left(size);
        const auto signal = noise(size, 0x0ddc0ffe);
        for (std::size_t i = 0; i < size; ++i) {
            left[i] = 0.04f * signal[i];
        }
        auto right = left;
        processInBlocks(processor, left, right);

        return rms(left, size / 2);
    };

    const float protectedNoise = render(pluginrack::kSpectralDenoiserMinTrimDb);
    const float trimmedNoise = render(pluginrack::kSpectralDenoiserMaxTrimDb);
    REQUIRE(trimmedNoise < protectedNoise * 0.5f);
}

TEST_CASE("spectral denoiser threshold offset changes how hard noise is cut") {
    pluginrack::SpectralDenoiserProcessor learner;
    learner.prepare(kSampleRate);
    learner.setEffect(pluginrack::makeDefaultSpectralDenoiserEffect());
    learner.startLearning();

    auto training = noise(static_cast<std::size_t>(kSampleRate * 1.5), 0x0ddc0ffe);
    for (auto& sample : training) sample *= 0.02f;
    auto trainingRight = training;
    processInBlocks(learner, training, trainingRight);

    std::vector<float> profile;
    double profileRate = 0.0;
    REQUIRE(learner.takeLearnedProfile(profile, profileRate));

    auto render = [&](float offsetDb) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.mode = pluginrack::SpectralDenoiserMode::Learn;
        effect.reductionDb = 18.0f;
        effect.noiseProfile = profile;
        effect.profileSampleRate = profileRate;
        effect.thresholdOffsetDb = offsetDb;

        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);

        const auto size = static_cast<std::size_t>(kSampleRate * 1.5);
        std::vector<float> left(size);
        const auto signal = noise(size, 0x0ddc0ffe);
        for (std::size_t i = 0; i < size; ++i) {
            left[i] = 0.04f * signal[i];
        }
        auto right = left;
        processInBlocks(processor, left, right);

        return rms(left, size / 2);
    };

    const float protectedNoise = render(pluginrack::kSpectralDenoiserMinThresholdOffsetDb);
    const float trimmedNoise = render(pluginrack::kSpectralDenoiserMaxThresholdOffsetDb);
    REQUIRE(trimmedNoise < protectedNoise * 0.5f);
}

TEST_CASE("spectral denoiser effect settings serialize") {
    pluginrack::SpectralDenoiserEffect effect = pluginrack::makeDefaultSpectralDenoiserEffect(9);
    effect.mode = pluginrack::SpectralDenoiserMode::Learn;
    effect.reductionDb = 18.0f;
    effect.noiseProfile.assign(
        static_cast<std::size_t>(pluginrack::kSpectralDenoiserBinCount), 0.5f);
    effect.profileSampleRate = 44100.0;
    effect.profileTrimDb.assign(pluginrack::kSpectralDenoiserTrimBandCount, 0.0f);
    effect.profileTrimDb[3] = 6.5f;
    effect.thresholdOffsetDb = 7.5f;
    effect.mixPercent = 55.0f;
    effect.speed = 1.5f;
    effect.learnSeconds = 2.5f;
    effect.stereoLinkPercent = 40.0f;
    effect.listen = true;

    pluginrack::Scene scene;
    scene.schemaVersion = pluginrack::kSchemaVersion;
    scene.sampleRate = 48000;
    scene.bufferFrames = 256;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.spectralDenoiserEffects = {effect};
    channel.chain = {{pluginrack::ChainItemType::SpectralDenoiser, 9}};
    scene.channels.push_back(channel);
    scene.outputs.push_back({1, "Out"});

    const auto json = pluginrack::toJson(scene);
    REQUIRE(json.find("SpectralDenoiser") != std::string::npos);
    REQUIRE(json.find("noiseProfile") != std::string::npos);
    REQUIRE(json.find("profileTrimDb") != std::string::npos);
    REQUIRE(json.find("thresholdOffsetDb") != std::string::npos);
    REQUIRE(json.find("mixPercent") != std::string::npos);
    REQUIRE(json.find("speed") != std::string::npos);
    REQUIRE(json.find("learnSeconds") != std::string::npos);
    REQUIRE(json.find("stereoLinkPercent") != std::string::npos);
    REQUIRE(json.find("listen") == std::string::npos);

    const auto loaded = pluginrack::fromJson(json);
    REQUIRE(loaded.errors.empty());
    REQUIRE(loaded.scene.has_value());
    const auto& restored = loaded.scene->channels.front().spectralDenoiserEffects.front();
    REQUIRE(restored.id == 9);
    REQUIRE(restored.mode == pluginrack::SpectralDenoiserMode::Learn);
    REQUIRE(restored.reductionDb == Catch::Approx(18.0f));
    REQUIRE(restored.profileSampleRate == Catch::Approx(44100.0));
    REQUIRE(restored.noiseProfile.size() == static_cast<std::size_t>(pluginrack::kSpectralDenoiserBinCount));
    REQUIRE(restored.noiseProfile.front() == Catch::Approx(0.5f));
    REQUIRE(restored.profileTrimDb.size()
            == static_cast<std::size_t>(pluginrack::kSpectralDenoiserTrimBandCount));
    REQUIRE(restored.profileTrimDb[3] == Catch::Approx(6.5f));
    REQUIRE(restored.thresholdOffsetDb == Catch::Approx(7.5f));
    REQUIRE(restored.mixPercent == Catch::Approx(55.0f));
    REQUIRE(restored.speed == Catch::Approx(1.5f));
    REQUIRE(restored.learnSeconds == Catch::Approx(2.5f));
    REQUIRE(restored.stereoLinkPercent == Catch::Approx(40.0f));
    REQUIRE_FALSE(restored.listen);
}

TEST_CASE("spectral denoiser validator rejects bad settings") {
    pluginrack::Scene scene;
    scene.schemaVersion = pluginrack::kSchemaVersion;
    scene.sampleRate = 48000;
    scene.bufferFrames = 256;
    pluginrack::Channel channel;
    channel.id = 1;
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect(2);
    effect.reductionDb = 99.0f;
    effect.noiseProfile = {0.1f, 0.2f};
    effect.profileSampleRate = 48000.0;
    channel.spectralDenoiserEffects = {effect};
    scene.channels.push_back(channel);
    scene.outputs.push_back({1, "Out"});

    REQUIRE_FALSE(pluginrack::validate(scene).empty());

    scene.channels.front().spectralDenoiserEffects.front() =
        pluginrack::makeDefaultSpectralDenoiserEffect(2);
    REQUIRE(pluginrack::validate(scene).empty());

    auto trimmed = pluginrack::makeDefaultSpectralDenoiserEffect(2);
    trimmed.profileTrimDb = {1.0f, 2.0f};
    scene.channels.front().spectralDenoiserEffects = {trimmed};
    REQUIRE_FALSE(pluginrack::validate(scene).empty());

    trimmed.profileTrimDb.assign(pluginrack::kSpectralDenoiserTrimBandCount, 0.0f);
    trimmed.profileTrimDb[7] = 99.0f;
    scene.channels.front().spectralDenoiserEffects = {trimmed};
    REQUIRE_FALSE(pluginrack::validate(scene).empty());

    trimmed.profileTrimDb[7] = -6.0f;
    scene.channels.front().spectralDenoiserEffects = {trimmed};
    REQUIRE(pluginrack::validate(scene).empty());

    auto offset = pluginrack::makeDefaultSpectralDenoiserEffect(2);
    offset.thresholdOffsetDb = 99.0f;
    scene.channels.front().spectralDenoiserEffects = {offset};
    REQUIRE_FALSE(pluginrack::validate(scene).empty());

    offset.thresholdOffsetDb = -6.0f;
    scene.channels.front().spectralDenoiserEffects = {offset};
    REQUIRE(pluginrack::validate(scene).empty());

    auto mix = pluginrack::makeDefaultSpectralDenoiserEffect(2);
    mix.mixPercent = 101.0f;
    scene.channels.front().spectralDenoiserEffects = {mix};
    REQUIRE_FALSE(pluginrack::validate(scene).empty());

    mix.mixPercent = 50.0f;
    scene.channels.front().spectralDenoiserEffects = {mix};
    REQUIRE(pluginrack::validate(scene).empty());

    auto speed = pluginrack::makeDefaultSpectralDenoiserEffect(2);
    speed.speed = 0.1f;
    scene.channels.front().spectralDenoiserEffects = {speed};
    REQUIRE_FALSE(pluginrack::validate(scene).empty());

    speed.speed = 2.0f;
    scene.channels.front().spectralDenoiserEffects = {speed};
    REQUIRE(pluginrack::validate(scene).empty());

    auto learnSeconds = pluginrack::makeDefaultSpectralDenoiserEffect(2);
    learnSeconds.learnSeconds = 4.0f;
    scene.channels.front().spectralDenoiserEffects = {learnSeconds};
    REQUIRE_FALSE(pluginrack::validate(scene).empty());

    learnSeconds.learnSeconds = 2.0f;
    scene.channels.front().spectralDenoiserEffects = {learnSeconds};
    REQUIRE(pluginrack::validate(scene).empty());

    auto link = pluginrack::makeDefaultSpectralDenoiserEffect(2);
    link.stereoLinkPercent = -1.0f;
    scene.channels.front().spectralDenoiserEffects = {link};
    REQUIRE_FALSE(pluginrack::validate(scene).empty());

    link.stereoLinkPercent = 0.0f;
    scene.channels.front().spectralDenoiserEffects = {link};
    REQUIRE(pluginrack::validate(scene).empty());
}

TEST_CASE("spectral denoiser runs in the mixer chain") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect(1);
    effect.reductionDb = 24.0f;

    pluginrack::Scene scene;
    scene.schemaVersion = pluginrack::kSchemaVersion;
    scene.sampleRate = 48000;
    scene.bufferFrames = 256;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.layout = pluginrack::ChannelLayout::Mono;
    channel.spectralDenoiserEffects = {effect};
    channel.chain = {{pluginrack::ChainItemType::SpectralDenoiser, 1}};
    scene.channels.push_back(channel);
    scene.outputs.push_back({1, "Out"});
    scene.routes.push_back({1, 1, 0.0f});

    pluginrack::MixerEngine engine;
    std::string error;
    REQUIRE(engine.prepare(scene, 256, &error));

    auto input = noise(48000, 0x77777777u);
    for (auto& sample : input) {
        sample *= 0.1f;
    }
    std::vector<float> outputLeft(input.size(), 0.0f);
    std::vector<float> outputRight(input.size(), 0.0f);

    constexpr int blockFrames = 256;
    for (std::size_t offset = 0; offset < input.size(); offset += blockFrames) {
        const int frames = static_cast<int>(std::min<std::size_t>(
            blockFrames, input.size() - offset));
        float* inputChannels[2] = {input.data() + offset, input.data() + offset};
        float* outputChannels[2] = {outputLeft.data() + offset, outputRight.data() + offset};
        pluginrack::AudioBlock inputs[] = {{inputChannels, 2, frames}};
        pluginrack::AudioBlock outputs[] = {{outputChannels, 2, frames}};
        engine.render(inputs, outputs);
    }

    const float inputLevel = rms(input, 24000);
    const float outputLevel = rms(outputLeft, 24000);
    REQUIRE(outputLevel < inputLevel * 0.5f);
}

namespace {

float toneMagnitude(const std::vector<float>& samples, std::size_t begin,
                    double frequencyHz, double sampleRate) {
    const double step = 2.0 * 3.14159265358979323846 * frequencyHz / sampleRate;
    double real = 0.0;
    double imaginary = 0.0;
    for (std::size_t n = 0; begin + n < samples.size(); ++n) {
        const double phase = step * static_cast<double>(n);
        real += static_cast<double>(samples[begin + n]) * std::cos(phase);
        imaginary += static_cast<double>(samples[begin + n]) * std::sin(phase);
    }
    const auto count = static_cast<double>(samples.size() - begin);
    return static_cast<float>(std::sqrt(real * real + imaginary * imaginary) / count);
}

} // namespace

TEST_CASE("spectral denoiser mix blends wet with delayed dry") {
    auto base = pluginrack::makeDefaultSpectralDenoiserEffect();
    base.reductionDb = 40.0f;

    const auto size = static_cast<std::size_t>(kSampleRate);
    std::vector<float> dry(size);
    const auto signal = noise(size, 0x51ee7u);
    for (std::size_t i = 0; i < size; ++i) {
        dry[i] = 0.1f * signal[i];
    }

    const auto render = [&](float mixPercent) {
        auto effect = base;
        effect.mixPercent = mixPercent;
        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);
        auto left = dry;
        auto right = dry;
        processInBlocks(processor, left, right);
        return left;
    };

    const auto dryOnly = render(0.0f);
    for (std::size_t i = 2048; i < size; ++i) {
        REQUIRE(dryOnly[i] == Catch::Approx(dry[i - pluginrack::kSpectralDenoiserLatencySamples])
                                   .margin(1.0e-6f));
    }

    const auto wetOnly = render(100.0f);
    const auto half = render(50.0f);
    REQUIRE(rms(wetOnly, size / 2) < rms(dryOnly, size / 2) * 0.9f);

    for (std::size_t i = 4096; i < size; ++i) {
        const float delayed = dry[i - pluginrack::kSpectralDenoiserLatencySamples];
        const float expected = 0.5f * delayed + 0.5f * wetOnly[i];
        REQUIRE(half[i] == Catch::Approx(expected).margin(1.0e-5f));
    }
}

TEST_CASE("spectral denoiser listen outputs the removed signal") {
    auto base = pluginrack::makeDefaultSpectralDenoiserEffect();
    base.reductionDb = 24.0f;

    const auto size = static_cast<std::size_t>(kSampleRate);
    std::vector<float> dry(size);
    const auto signal = noise(size, 0x1a57e7u);
    for (std::size_t i = 0; i < size; ++i) {
        dry[i] = 0.1f * signal[i];
    }

    const auto render = [&](bool listen) {
        auto effect = base;
        effect.listen = listen;
        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);
        auto left = dry;
        auto right = dry;
        processInBlocks(processor, left, right);
        return left;
    };

    const auto wet = render(false);
    const auto removed = render(true);
    for (std::size_t i = 4096; i < size; ++i) {
        const float expected = dry[i - pluginrack::kSpectralDenoiserLatencySamples] - wet[i];
        REQUIRE(removed[i] == Catch::Approx(expected).margin(1.0e-5f));
    }
    REQUIRE(rms(removed, size / 2) > 1.0e-3f);
}

TEST_CASE("spectral denoiser speed changes how fast the gain closes") {
    pluginrack::SpectralDenoiserProcessor learner;
    learner.prepare(kSampleRate);
    learner.setEffect(pluginrack::makeDefaultSpectralDenoiserEffect());
    learner.startLearning();

    auto training = noise(static_cast<std::size_t>(kSampleRate * 1.5), 0x5eed1234u);
    for (auto& sample : training) {
        sample *= 0.02f;
    }
    auto trainingRight = training;
    processInBlocks(learner, training, trainingRight);

    std::vector<float> profile;
    double profileRate = 0.0;
    REQUIRE(learner.takeLearnedProfile(profile, profileRate));

    const auto size = static_cast<std::size_t>(kSampleRate * 1.5);
    const auto drop = static_cast<std::size_t>(kSampleRate * 0.75);
    std::vector<float> signal(size);
    const auto loud = noise(size, 0x5eed5678u);
    const auto quiet = noise(size, 0x5eed9abcu);
    for (std::size_t i = 0; i < size; ++i) {
        signal[i] = 0.2f * loud[i];
        if (i >= drop) {
            signal[i] = 0.02f * quiet[i];
        }
    }

    const auto render = [&](float speed) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.mode = pluginrack::SpectralDenoiserMode::Learn;
        effect.reductionDb = 24.0f;
        effect.speed = speed;
        effect.noiseProfile = profile;
        effect.profileSampleRate = profileRate;

        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);
        auto left = signal;
        auto right = signal;
        processInBlocks(processor, left, right);
        // Measure just after the level drops, while the attack is still in
        // progress: the fast setting should already be closed.
        const auto begin = drop + 1024;
        const auto end = std::min(left.size(), begin + 480);
        const std::vector<float> window(left.begin() + static_cast<std::ptrdiff_t>(begin),
                                        left.begin() + static_cast<std::ptrdiff_t>(end));
        return rms(window, 0);
    };

    const float fast = render(pluginrack::kSpectralDenoiserMaxSpeed);
    const float slow = render(pluginrack::kSpectralDenoiserMinSpeed);
    REQUIRE(fast < slow * 0.5f);
}

TEST_CASE("spectral denoiser learn time controls the pass length") {
    const auto measure = [](float seconds) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.learnSeconds = seconds;
        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);
        processor.startLearning();

        auto samples = noise(static_cast<std::size_t>(kSampleRate * 0.8), 0x1ea2c0u);
        for (auto& sample : samples) {
            sample *= 0.02f;
        }
        auto right = samples;
        processInBlocks(processor, samples, right);
        return processor.learnProgress();
    };

    const float shortPass = measure(pluginrack::kSpectralDenoiserMinLearnSeconds);
    const float longPass = measure(pluginrack::kSpectralDenoiserMaxLearnSeconds);
    REQUIRE(shortPass >= 0.999f);
    REQUIRE(longPass > 0.1f);
    REQUIRE(longPass < 0.5f);
}

TEST_CASE("spectral denoiser stereo link trades separation for a shared mask") {
    pluginrack::SpectralDenoiserProcessor learner;
    learner.prepare(kSampleRate);
    learner.setEffect(pluginrack::makeDefaultSpectralDenoiserEffect());
    learner.startLearning();

    const auto size = static_cast<std::size_t>(kSampleRate * 1.5);
    auto training = noise(size, 0x2a2a2a2au);
    for (auto& sample : training) {
        sample *= 0.02f;
    }
    auto trainingRight = training;
    processInBlocks(learner, training, trainingRight);

    std::vector<float> profile;
    double profileRate = 0.0;
    REQUIRE(learner.takeLearnedProfile(profile, profileRate));

    const auto render = [&](float linkPercent) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.mode = pluginrack::SpectralDenoiserMode::Learn;
        effect.reductionDb = 24.0f;
        effect.stereoLinkPercent = linkPercent;
        effect.noiseProfile = profile;
        effect.profileSampleRate = profileRate;

        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);

        std::vector<float> left(size);
        std::vector<float> right(size);
        const auto leftNoise = noise(size, 0x2a2a2a2au);
        const auto rightNoise = noise(size, 0x3b3b3b3bu);
        for (std::size_t i = 0; i < size; ++i) {
            left[i] = 0.02f * leftNoise[i];
            right[i] = 0.02f * rightNoise[i];
            // A tone in the right channel only; the linked mask opens for it
            // on both sides, so the left channel's noise leaks through.
            right[i] += 0.3f * static_cast<float>(std::sin(
                2.0 * 3.14159265358979323846 * 937.5 * static_cast<double>(i) / kSampleRate));
        }
        processInBlocks(processor, left, right);
        return left;
    };

    const auto linked = render(pluginrack::kSpectralDenoiserMaxStereoLinkPercent);
    const auto separate = render(pluginrack::kSpectralDenoiserMinStereoLinkPercent);

    const auto window = static_cast<std::size_t>(kSampleRate);
    const auto linkedLeak = toneMagnitude(linked, window, 937.5, kSampleRate);
    const auto separateLeak = toneMagnitude(separate, window, 937.5, kSampleRate);
    REQUIRE(linkedLeak > separateLeak * 4.0f);
}

TEST_CASE("spectral denoiser keeps non-finite input out of the chain") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    std::vector<float> left(4096, std::numeric_limits<float>::quiet_NaN());
    std::vector<float> right(4096, std::numeric_limits<float>::infinity());
    processInBlocks(processor, left, right);

    for (float sample : left) {
        REQUIRE(std::isfinite(sample));
    }
    for (float sample : right) {
        REQUIRE(std::isfinite(sample));
    }
}

namespace {

double rmsBounded(const std::vector<float>& samples, std::size_t begin, std::size_t end) {
    double sum = 0.0;
    std::size_t count = 0;
    for (std::size_t i = begin; i < end && i < samples.size(); ++i) {
        sum += static_cast<double>(samples[i]) * samples[i];
        ++count;
    }
    return count == 0 ? 0.0 : std::sqrt(sum / static_cast<double>(count));
}

std::vector<float> tone1k(std::size_t size) {
    std::vector<float> out(size);
    for (std::size_t i = 0; i < size; ++i) {
        out[i] = 0.4f * static_cast<float>(std::sin(
            2.0 * 3.14159265358979323846 * 1000.0 * static_cast<double>(i) / kSampleRate));
    }
    return out;
}

} // namespace

TEST_CASE("spectral denoiser seeds the adaptive estimate in every bin") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.mode = pluginrack::SpectralDenoiserMode::Adaptive;
    effect.reductionDb = 24.0f;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    const auto size = static_cast<std::size_t>(kSampleRate);
    const auto input = tone1k(size);
    auto left = input;
    auto right = left;
    processInBlocks(processor, left, right);

    // The first adaptive frame must seed every bin's noise floor from its own
    // power, so even the tone bins read SNR 0 and the mask closes toward the
    // -24 dB floor within a few hops. When only bin 0 was seeded, the tone
    // sailed through at nearly unity level in this early window.
    const double early = rmsBounded(left, 1024, 4096);
    const double reference = rmsBounded(input, 1024, 4096);
    REQUIRE(early < reference * 0.5);
    REQUIRE(processor.currentReductionDb() > 6.0f);
}

TEST_CASE("spectral denoiser forgets its adaptive estimate on reset") {
    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.mode = pluginrack::SpectralDenoiserMode::Adaptive;
    effect.reductionDb = 24.0f;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);

    const auto size = static_cast<std::size_t>(kSampleRate);
    const auto input = tone1k(size);
    {
        auto left = input;
        auto right = left;
        processInBlocks(processor, left, right);
        // The tone became its own noise floor: the mask is closed.
        REQUIRE(processor.currentReductionDb() > 12.0f);
    }

    processor.reset();
    // Reset drops the meter along with the estimate.
    REQUIRE(processor.currentReductionDb() == Catch::Approx(0.0f));

    std::vector<float> silence(9600, 0.0f);
    auto silenceRight = silence;
    processInBlocks(processor, silence, silenceRight);

    auto left = input;
    auto right = left;
    processInBlocks(processor, left, right);

    // After reset the seed flag must be cleared so the silence re-seeds a
    // fresh floor; the returning tone is program material over silence and
    // must pass at nearly full level, not stay buried under the stale
    // tone-sized estimate. The min-over-bins meter is not a usable witness
    // here: with the estimate re-seeded at kSilencePower, near-empty bins
    // legitimately pin the minimum at the floor while the tone passes.
    const double late = rmsBounded(left, size - 36000, size);
    const double reference = rmsBounded(input, size - 36000, size);
    REQUIRE(late > reference * 0.8);
}

TEST_CASE("spectral denoiser runs at every fft size") {
    for (const int fftSize : pluginrack::kSpectralDenoiserFftSizes) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.fftSize = fftSize;
        effect.reductionDb = 24.0f;
        effect.mode = pluginrack::SpectralDenoiserMode::Adaptive;
        pluginrack::SpectralDenoiserProcessor processor;
        processor.prepare(kSampleRate);
        processor.setEffect(effect);
        REQUIRE(processor.latencySamples() == fftSize);

        // A steady sine must stay finite at every size.
        const auto toneSize = static_cast<std::size_t>(kSampleRate);
        auto toneLeft = tone1k(toneSize);
        auto toneRight = toneLeft;
        processInBlocks(processor, toneLeft, toneRight);
        for (float sample : toneLeft) {
            REQUIRE(std::isfinite(sample));
        }
        for (float sample : toneRight) {
            REQUIRE(std::isfinite(sample));
        }
        processor.reset();

        // And steady noise must still be reduced, after the one-frame ramp.
        auto noisy = noise(static_cast<std::size_t>(kSampleRate * 2.0),
                           0x51ee0000u + static_cast<std::uint32_t>(fftSize));
        for (auto& sample : noisy) {
            sample *= 0.1f;
        }
        auto left = noisy;
        auto right = noisy;
        processInBlocks(processor, left, right);
        const float inputLevel = rms(noisy, static_cast<std::size_t>(kSampleRate));
        const float outputLevel = rms(left, static_cast<std::size_t>(kSampleRate));
        REQUIRE(outputLevel < inputLevel * 0.5f);
    }
}

TEST_CASE("spectral denoiser default fft size keeps the original block") {
    pluginrack::SpectralDenoiserEffect defaults;
    REQUIRE(defaults.fftSize == 512);
    REQUIRE(pluginrack::spectralDenoiserLatencySamples(defaults) == 512);

    auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
    effect.bypassed = true;
    pluginrack::SpectralDenoiserProcessor processor;
    processor.prepare(kSampleRate);
    processor.setEffect(effect);
    REQUIRE(processor.latencySamples() == 512);

    const auto input = noise(8192, 0x51ee7u);
    auto left = input;
    auto right = input;
    processInBlocks(processor, left, right);
    for (std::size_t i = 1024; i < input.size(); ++i) {
        REQUIRE(left[i] == Catch::Approx(input[i - 512]).margin(1.0e-4f));
    }
}

TEST_CASE("spectral denoiser switching fft size mid-stream starts clean") {
    const auto makeEffect = [](int fftSize) {
        auto effect = pluginrack::makeDefaultSpectralDenoiserEffect();
        effect.fftSize = fftSize;
        effect.reductionDb = 24.0f;
        effect.mode = pluginrack::SpectralDenoiserMode::Adaptive;
        return effect;
    };

    const auto input = noise(static_cast<std::size_t>(kSampleRate * 2.0), 0x0ff51234u);
    const auto split = static_cast<std::size_t>(kSampleRate);

    pluginrack::SpectralDenoiserProcessor switched;
    switched.prepare(kSampleRate);
    switched.setEffect(makeEffect(512));
    auto warmLeft = std::vector<float>(input.begin(), input.begin() + split);
    auto warmRight = warmLeft;
    processInBlocks(switched, warmLeft, warmRight);

    // The new size reallocates and resets, so the stream continues exactly
    // like a processor that was just built at that size.
    switched.setEffect(makeEffect(2048));
    REQUIRE(switched.latencySamples() == 2048);

    pluginrack::SpectralDenoiserProcessor fresh;
    fresh.prepare(kSampleRate);
    fresh.setEffect(makeEffect(2048));

    auto tailLeft = std::vector<float>(input.begin() + split, input.end());
    auto tailRight = tailLeft;
    auto referenceLeft = tailLeft;
    auto referenceRight = referenceLeft;
    processInBlocks(switched, tailLeft, tailRight);
    processInBlocks(fresh, referenceLeft, referenceRight);

    for (std::size_t i = 0; i < tailLeft.size(); ++i) {
        REQUIRE(std::isfinite(tailLeft[i]));
        REQUIRE(tailLeft[i] == Catch::Approx(referenceLeft[i]).margin(1.0e-6f));
    }
    // After the new size's one-frame ramp the effect is denoising again; the
    // switch left no stale frame of the old size behind.
    REQUIRE(rms(tailLeft, 4096) > 1.0e-4f);
}
