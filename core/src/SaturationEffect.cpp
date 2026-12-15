#include "pluginrack/SaturationEffect.h"

#include <algorithm>
#include <cmath>

#include "pluginrack/DspMath.h"

namespace pluginrack {

namespace {

constexpr int kDelay = kSaturationHalfbandDelay;
constexpr int kFirTaps = SaturationProcessor::kTaps;
constexpr int kUpTaps = SaturationProcessor::kUpHistory;

double besselI0(double x) {
    double sum = 1.0;
    double term = 1.0;
    const double q = x * x * 0.25;
    for (int k = 1; k < 60; ++k) {
        term *= q / (static_cast<double>(k) * k);
        sum += term;
        if (term < 1.0e-14 * sum) break;
    }
    return sum;
}

// Half-band low-pass (cutoff at a quarter of the stage's rate), Kaiser
// windowed, normalised to unity DC gain. Every tap at an even distance from
// the centre is exactly zero except the centre itself (0.5), which is what
// makes the even polyphase branch a pure delay.
struct HalfbandTables {
    std::array<float, kFirTaps> h{};
    // Odd-phase coefficients of the upsampler: odd[j] = h[2j + 1].
    std::array<float, kUpTaps> odd{};
    // Non-zero taps of the downsampler as (distance k, coefficient).
    std::array<int, kUpTaps + 1> downIndex{};
    std::array<float, kUpTaps + 1> downCoeff{};
    int downCount = 0;

    HalfbandTables() {
        constexpr double beta = 8.0;
        std::array<double, kFirTaps> d{};
        double sum = 0.0;
        for (int k = 0; k < kFirTaps; ++k) {
            const int off = k - kDelay;
            double sinc;
            if (off == 0) {
                sinc = 0.5;
            } else if ((off & 1) == 0) {
                sinc = 0.0;
            } else {
                sinc = std::sin(dsp::kPi * off * 0.5) / (dsp::kPi * off);
            }
            const double r = static_cast<double>(off) / kDelay;
            const double window = besselI0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / besselI0(beta);
            d[static_cast<std::size_t>(k)] = sinc * window;
            sum += d[static_cast<std::size_t>(k)];
        }
        for (int k = 0; k < kFirTaps; ++k) {
            h[static_cast<std::size_t>(k)] = static_cast<float>(d[static_cast<std::size_t>(k)] / sum);
        }
        for (int j = 0; j < kUpTaps; ++j) odd[static_cast<std::size_t>(j)] = h[static_cast<std::size_t>(2 * j + 1)];
        downCount = 0;
        for (int k = 0; k < kFirTaps; ++k) {
            if (h[static_cast<std::size_t>(k)] != 0.0f) {
                downIndex[static_cast<std::size_t>(downCount)] = k;
                downCoeff[static_cast<std::size_t>(downCount)] = h[static_cast<std::size_t>(k)];
                ++downCount;
            }
        }
    }
};

const HalfbandTables& tables() {
    static const HalfbandTables t;
    return t;
}

} // namespace

SaturationEffect makeDefaultSaturationEffect(std::uint32_t id) {
    SaturationEffect effect;
    effect.id = id;
    return effect;
}

std::vector<SaturationEffect> defaultSaturationEffects() { return {makeDefaultSaturationEffect(1)}; }

int saturationOversamplingOrDefault(int oversampling) noexcept {
    return (oversampling == 1 || oversampling == 2 || oversampling == 4) ? oversampling : 2;
}

int saturationLatencySamples(const SaturationEffect& effect, double sampleRate) noexcept {
    if (effect.bypassed || !(sampleRate > 0.0) || !std::isfinite(sampleRate)) return 0;
    switch (saturationOversamplingOrDefault(effect.oversampling)) {
        case 2: return kSaturationHalfbandDelay;
        case 4: return kSaturationHalfbandDelay + kSaturationHalfbandDelay / 2;
        default: return 0;
    }
}

// ---- oversampling stages --------------------------------------------------

void SaturationProcessor::Upsampler::process(float x, float& even, float& odd) noexcept {
    // Newest sample at buffer[pos]; x[n - j] is buffer[pos + j] (mirrored copy
    // keeps the read contiguous).
    pos = (pos + kUpTaps - 1) % kUpTaps;
    buffer[static_cast<std::size_t>(pos)] = x;
    buffer[static_cast<std::size_t>(pos + kUpTaps)] = x;
    const HalfbandTables& t = tables();
    // Even output: the centre tap only, a pure delay of kDelay/2 samples.
    even = 2.0f * t.h[static_cast<std::size_t>(kDelay)] * buffer[static_cast<std::size_t>(pos + kDelay / 2)];
    float acc = 0.0f;
    for (int j = 0; j < kUpTaps; ++j) acc += t.odd[static_cast<std::size_t>(j)] * buffer[static_cast<std::size_t>(pos + j)];
    odd = 2.0f * acc;
}

void SaturationProcessor::Downsampler::push(float x) noexcept {
    pos = (pos + kTaps - 1) % kTaps;
    buffer[static_cast<std::size_t>(pos)] = x;
    buffer[static_cast<std::size_t>(pos + kTaps)] = x;
}

float SaturationProcessor::Downsampler::output() const noexcept {
    const HalfbandTables& t = tables();
    float acc = 0.0f;
    for (int i = 0; i < t.downCount; ++i) {
        acc += t.downCoeff[static_cast<std::size_t>(i)]
               * buffer[static_cast<std::size_t>(pos + t.downIndex[static_cast<std::size_t>(i)])];
    }
    return acc;
}

void SaturationProcessor::Channel::clear() noexcept {
    upA.clear();
    upB.clear();
    downA.clear();
    downB.clear();
    dry.fill(0.0f);
    dcX = dcY = toneLow = tapeLow = 0.0f;
}

// ---- processor --------------------------------------------------------------

void SaturationProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 && std::isfinite(sampleRate) ? sampleRate : 48000.0;
    (void)tables(); // build the filter tables off the audio thread
    dcCoeff_ = static_cast<float>(1.0 - 2.0 * dsp::kPi * 10.0 / sampleRate_);
    toneCoeff_ = static_cast<float>(1.0 - std::exp(-2.0 * dsp::kPi * 1000.0 / sampleRate_));
    tapeCoeff_ = static_cast<float>(1.0 - std::exp(-2.0 * dsp::kPi * std::min(15000.0, sampleRate_ * 0.45) / sampleRate_));
    drive_.setTime(sampleRate_, 10.0f);
    tone_.setTime(sampleRate_, 20.0f);
    mix_.setTime(sampleRate_, 10.0f);
    output_.setTime(sampleRate_, 10.0f);
    reset();
}

void SaturationProcessor::reset() noexcept {
    channels_[0].clear();
    channels_[1].clear();
    dryWrite_ = 0;
    drive_.reset();
    tone_.reset();
    mix_.reset();
    output_.reset();
}

void SaturationProcessor::setEffect(const SaturationEffect& effect) {
    const int oldFactor = saturationOversamplingOrDefault(effect_.oversampling);
    effect_ = effect;
    const int factor = saturationOversamplingOrDefault(effect_.oversampling);
    // A new oversampling factor or a return from bypass starts from clean
    // filter state: stale history would leak a burst into the output.
    if (factor != oldFactor || (wasBypassed_ && !effect_.bypassed)) {
        channels_[0].clear();
        channels_[1].clear();
        dryWrite_ = 0;
    }
    wasBypassed_ = effect_.bypassed;
}

float saturationShape(SaturationCurve curve, float x) noexcept {
    switch (curve) {
        case SaturationCurve::Tube:
            // Asymmetric: the positive half clips harder than the negative
            // one, which adds even harmonics. Unity slope at the origin.
            return x >= 0.0f ? std::tanh(x) : 0.8f * std::tanh(1.25f * x);
        case SaturationCurve::Tape:
            // Gentle arctangent knee, softer than tanh.
            return 0.63661977f * std::atan(1.57079633f * x);
        case SaturationCurve::SoftClip:
        default:
            return std::tanh(x);
    }
}

float SaturationProcessor::shape(float x) const noexcept { return saturationShape(effect_.curve, x); }

float SaturationProcessor::processSample(Channel& ch, float in, int factor, float drive, float toneT,
                                         float outGain, float mix, int latency) noexcept {
    float wet;
    if (factor == 1) {
        wet = shape(in * drive);
    } else if (factor == 2) {
        float e, o;
        ch.upA.process(in, e, o);
        const float ye = shape(e * drive);
        const float yo = shape(o * drive);
        ch.downA.push(ye);
        wet = ch.downA.output();
        ch.downA.push(yo);
    } else {
        float e, o;
        ch.upA.process(in, e, o);
        float wetA[2];
        const float evenIn[2] = {e, o};
        for (int i = 0; i < 2; ++i) {
            float e2, o2;
            ch.upB.process(evenIn[i], e2, o2);
            const float y0 = shape(e2 * drive);
            const float y1 = shape(o2 * drive);
            ch.downB.push(y0);
            wetA[i] = ch.downB.output();
            ch.downB.push(y1);
        }
        ch.downA.push(wetA[0]);
        wet = ch.downA.output();
        ch.downA.push(wetA[1]);
    }
    // DC blocker: the tube curve is asymmetric and leaves an offset.
    const float dcOut = wet - ch.dcX + dcCoeff_ * ch.dcY;
    ch.dcX = wet;
    ch.dcY = fx::flushDenormal(dcOut);
    wet = dcOut;
    if (effect_.curve == SaturationCurve::Tape) {
        ch.tapeLow = fx::flushDenormal(ch.tapeLow + tapeCoeff_ * (wet - ch.tapeLow));
        wet = ch.tapeLow;
    }
    // Tilt around 1 kHz: low band down while the high band goes up.
    ch.toneLow = fx::flushDenormal(ch.toneLow + toneCoeff_ * (wet - ch.toneLow));
    const float high = wet - ch.toneLow;
    wet = (ch.toneLow * std::exp(-toneT * 0.6931472f) + high * std::exp(toneT * 0.6931472f)) * outGain;

    // The dry side waits the same time the oversampling filters take.
    ch.dry[static_cast<std::size_t>(dryWrite_)] = in;
    const int readIndex = (dryWrite_ - latency + 64) & 63;
    const float dry = latency > 0 ? ch.dry[static_cast<std::size_t>(readIndex)] : in;
    return dry * (1.0f - mix) + wet * mix;
}

void SaturationProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed) return;
    const int factor = saturationOversamplingOrDefault(effect_.oversampling);
    const int latency = saturationLatencySamples(effect_, sampleRate_);
    drive_.setTarget(dsp::dbToGain(std::clamp(fx::sanitize(effect_.driveDb), kSaturationMinDriveDb, kSaturationMaxDriveDb)));
    tone_.setTarget(std::clamp(fx::sanitize(effect_.tone), -1.0f, 1.0f));
    mix_.setTarget(std::clamp(fx::sanitize(effect_.mix), 0.0f, 1.0f));
    output_.setTarget(dsp::dbToGain(std::clamp(fx::sanitize(effect_.outputDb), kSaturationMinOutputDb, kSaturationMaxOutputDb)));
    for (int i = 0; i < frames; ++i) {
        const float drive = drive_.next();
        const float toneT = tone_.next();
        const float mix = mix_.next();
        const float outGain = output_.next();
        const float inL = fx::sanitize(left[i]);
        const float inR = fx::sanitize(right[i]);
        const float outL = processSample(channels_[0], inL, factor, drive, toneT, outGain, mix, latency);
        const float outR = processSample(channels_[1], inR, factor, drive, toneT, outGain, mix, latency);
        dryWrite_ = (dryWrite_ + 1) & 63;
        left[i] = outL;
        right[i] = outR;
    }
}

} // namespace pluginrack
