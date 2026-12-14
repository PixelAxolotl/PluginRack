#include "pluginrack/GeneratorEffect.h"

#include "pluginrack/DspMath.h"

#include <algorithm>
#include <cmath>

namespace pluginrack {

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;
// Paul Kellet's refined pink filter fed with unit-RMS white noise has this
// output RMS; dividing by it gives unit RMS.
constexpr double kPinkRawRms = 3.0513;  // measured over 2e7 samples, seed 1
constexpr double kGainSmoothMs = 5.0;

std::uint32_t nextRandom(std::uint32_t& state) noexcept {
    // xorshift32; state must be non-zero.
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

// Uniform white noise in [-1, 1).
double whiteUniform(std::uint32_t& state) noexcept {
    return static_cast<double>(nextRandom(state)) / 2147483648.0 - 1.0;
}

} // namespace

GeneratorEffect makeDefaultGeneratorEffect(std::uint32_t id) {
    GeneratorEffect effect;
    effect.id = id;
    return effect;
}

bool isGeneratorEffectValid(const GeneratorEffect& e) noexcept {
    const auto inRange = [](float v, float lo, float hi) {
        return std::isfinite(v) && v >= lo && v <= hi;
    };
    return inRange(e.levelDb, kGeneratorMinLevelDb, kGeneratorMaxLevelDb)
        && inRange(e.frequencyHz, kGeneratorMinHz, kGeneratorMaxHz)
        && inRange(e.sweepStartHz, kGeneratorMinHz, kGeneratorMaxHz)
        && inRange(e.sweepEndHz, kGeneratorMinHz, kGeneratorMaxHz)
        && e.sweepStartHz < e.sweepEndHz
        && inRange(e.sweepSeconds, kGeneratorMinSweepSeconds, kGeneratorMaxSweepSeconds);
}

void GeneratorProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    applyConfig();
    reset();
}

void GeneratorProcessor::setEffect(const GeneratorEffect& effect) {
    const bool restart = !configured_ || effect.waveform != effect_.waveform
        || effect.seed != effect_.seed || effect.sweepStartHz != effect_.sweepStartHz
        || effect.sweepEndHz != effect_.sweepEndHz
        || effect.sweepSeconds != effect_.sweepSeconds;
    effect_ = effect;
    configured_ = true;
    applyConfig();
    if (restart) reset();
}

void GeneratorProcessor::applyConfig() {
    const double start = std::clamp<double>(effect_.sweepStartHz, kGeneratorMinHz, kGeneratorMaxHz);
    const double end = std::clamp<double>(effect_.sweepEndHz, start, kGeneratorMaxHz);
    const double seconds = std::clamp<double>(effect_.sweepSeconds, kGeneratorMinSweepSeconds,
                                              kGeneratorMaxSweepSeconds);
    sweepEndHz_ = end;
    sweepRatio_ = end > start ? std::exp(std::log(end / start) / (seconds * sampleRate_)) : 1.0;
}

void GeneratorProcessor::reset() noexcept {
    phase_ = 0.0;
    sweepHz_ = std::clamp<double>(effect_.sweepStartHz, kGeneratorMinHz, kGeneratorMaxHz);
    rng_ = effect_.seed != 0 ? effect_.seed : 0x9E3779B9u;
    for (double& v : pink_) v = 0.0;
    gainValid_ = false;
}

float GeneratorProcessor::targetGain() const noexcept {
    if (effect_.muted) return 0.0f;
    const float db = std::clamp(effect_.levelDb, kGeneratorMinLevelDb, kGeneratorMaxLevelDb);
    return dsp::dbToGain(db);
}

float GeneratorProcessor::nextSample(float gain) noexcept {
    switch (effect_.waveform) {
    case GeneratorWaveform::Sine: {
        const double hz = std::clamp<double>(effect_.frequencyHz, kGeneratorMinHz,
                                             std::min<double>(kGeneratorMaxHz, sampleRate_ * 0.49));
        const double s = std::sin(kTwoPi * phase_);
        phase_ += hz / sampleRate_;
        if (phase_ >= 1.0) phase_ -= std::floor(phase_);
        return static_cast<float>(s) * gain;
    }
    case GeneratorWaveform::LogSweep: {
        const double s = std::sin(kTwoPi * phase_);
        phase_ += std::min(sweepHz_, sampleRate_ * 0.49) / sampleRate_;
        if (phase_ >= 1.0) phase_ -= std::floor(phase_);
        sweepHz_ *= sweepRatio_;
        if (sweepHz_ >= sweepEndHz_) {
            sweepHz_ = std::clamp<double>(effect_.sweepStartHz, kGeneratorMinHz, kGeneratorMaxHz);
        }
        return static_cast<float>(s) * gain;
    }
    case GeneratorWaveform::WhiteNoise:
        // Uniform [-1,1) has RMS 1/sqrt(3); scale to unit RMS.
        return static_cast<float>(whiteUniform(rng_) * 1.7320508075688772) * gain;
    case GeneratorWaveform::PinkNoise: {
        const double w = whiteUniform(rng_) * 1.7320508075688772;
        pink_[0] = 0.99886 * pink_[0] + w * 0.0555179;
        pink_[1] = 0.99332 * pink_[1] + w * 0.0750759;
        pink_[2] = 0.96900 * pink_[2] + w * 0.1538520;
        pink_[3] = 0.86650 * pink_[3] + w * 0.3104856;
        pink_[4] = 0.55000 * pink_[4] + w * 0.5329522;
        pink_[5] = -0.7616 * pink_[5] - w * 0.0168980;
        const double out = pink_[0] + pink_[1] + pink_[2] + pink_[3] + pink_[4] + pink_[5]
                         + pink_[6] + w * 0.5362;
        pink_[6] = w * 0.115926;
        return static_cast<float>(out * (1.0 / kPinkRawRms)) * gain;
    }
    }
    return 0.0f;
}

void GeneratorProcessor::process(float* left, float* right, int frames) noexcept {
    if (effect_.bypassed || frames <= 0 || left == nullptr) return;
    const float target = targetGain();
    if (!gainValid_) {
        gain_ = target;
        gainValid_ = true;
    }
    const float coeff = dsp::smoothingCoeff(sampleRate_, static_cast<float>(kGainSmoothMs));
    for (int i = 0; i < frames; ++i) {
        gain_ += (target - gain_) * coeff;
        const float s = nextSample(gain_);
        if (effect_.addToSignal) {
            left[i] += s;
            if (right != nullptr) right[i] += s;
        } else {
            left[i] = s;
            if (right != nullptr) right[i] = s;
        }
    }
}

} // namespace pluginrack
