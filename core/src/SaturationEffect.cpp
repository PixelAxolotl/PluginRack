#include "pluginrack/SaturationEffect.h"

#include <algorithm>
#include <cmath>

#include "pluginrack/DspMath.h"

namespace pluginrack {

namespace {

using dsp::Pair;
using dsp::Quad;

constexpr int kDelay = kSaturationHalfbandDelay;
// Samples handled in one go.
constexpr int kRun = 64;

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
// the centre is exactly zero except the centre itself (0.5), so half of the
// samples only need a delay. The others need the taps at odd distances, which
// are the same on both sides of the centre.
struct Halfband {
    float centre = 0.0f;
    std::array<float, kDelay / 2> odd{}; // from the outside in

    Halfband() {
        constexpr double beta = 8.0;
        std::array<double, kDelay / 2> d{};
        double sum = 0.5;
        for (int j = 0; j < kDelay / 2; ++j) {
            const int off = kDelay - 1 - 2 * j;
            const double r = static_cast<double>(off) / kDelay;
            const double window = besselI0(beta * std::sqrt(1.0 - r * r)) / besselI0(beta);
            d[static_cast<std::size_t>(j)] = std::sin(dsp::kPi * off * 0.5) / (dsp::kPi * off) * window;
            sum += 2.0 * d[static_cast<std::size_t>(j)];
        }
        centre = static_cast<float>(0.5 / sum);
        for (std::size_t j = 0; j < odd.size(); ++j) odd[j] = static_cast<float>(d[j] / sum);
    }
};

const Halfband& halfband() {
    static const Halfband filter;
    return filter;
}

// The curves run up to eight times per sample and side, so they are evaluated
// four at a time. Both fits stay within 4e-7 of the exact function.
Quad fastTanh(Quad x) noexcept {
    const Quad limit = Quad::all(7.9f); // from here on it is 1
    x = Quad::min(Quad::max(x, Quad::all(-7.9f)), limit);
    const Quad z = x * x;
    Quad p = Quad::all(2.4105655e-11f);
    for (const float c : {-1.49064512e-08f, 9.9392646e-06f, 0.00299210614f, 0.129849181f, 1.0f}) p = p * z + Quad::all(c);
    Quad q = Quad::all(0.000238088061f);
    for (const float c : {0.0240531322f, 0.46318236f, 1.0f}) q = q * z + Quad::all(c);
    return x * p / q;
}

Quad fastAtan(Quad x) noexcept {
    const Quad zero = Quad::all(0.0f);
    const Quad one = Quad::all(1.0f);
    const Quad size = Quad::max(x, zero - x);
    // Beyond 1 it is a right angle less the arctangent of the reciprocal.
    const Quad a = Quad::min(size, one) / Quad::max(size, one);
    const Quad z = a * a;
    Quad p = Quad::all(0.00284988945f);
    for (const float c : {-0.0160686281f, 0.0426915176f, -0.0750429407f, 0.106409341f, -0.142036438f, 0.199926198f,
                          -0.333330721f, 1.0f})
        p = p * z + Quad::all(c);
    p = p * a;
    p = Quad::whereLess(one, size, Quad::all(1.57079633f) - p, p);
    return Quad::whereLess(x, zero, zero - p, p);
}

Quad shape(SaturationCurve curve, Quad x) noexcept {
    switch (curve) {
        case SaturationCurve::Tube: {
            // Asymmetric: the positive half clips harder than the negative
            // one, which adds even harmonics. Unity slope at the origin.
            const Quad zero = Quad::all(0.0f);
            const Quad y = fastTanh(Quad::whereLess(x, zero, Quad::all(1.25f) * x, x));
            return Quad::whereLess(x, zero, Quad::all(0.8f) * y, y);
        }
        case SaturationCurve::Tape:
            // Gentle arctangent knee, softer than tanh.
            return Quad::all(0.63661977f) * fastAtan(Quad::all(1.57079633f) * x);
        case SaturationCurve::SoftClip:
        default:
            return fastTanh(x);
    }
}

// Everything below works on groups of four samples, the last one too. The
// buffers have room for what that writes past the end.
constexpr int padded(int frames) noexcept { return frames + Quad::kSize; }

// A stretch of a signal with the samples before it in front.
template <int kFrames, std::size_t kMemory>
struct Line {
    float samples[static_cast<std::size_t>(padded(kFrames)) + kMemory];

    explicit Line(const std::array<float, kMemory>& memory) noexcept {
        std::copy(memory.begin(), memory.end(), samples);
    }
    float* now() noexcept { return samples + kMemory; }
    void remember(std::array<float, kMemory>& memory, int frames) const noexcept {
        std::copy_n(samples + frames, kMemory, memory.begin());
    }
};

// The filter's odd taps: for each sample, over it and the 31 before.
void filterOdd(const float* in, float* out, int frames) noexcept {
    const auto& taps = halfband().odd;
    for (int i = 0; i < frames; i += Quad::kSize) {
        const float* const newest = in + i;
        const float* const oldest = in + i - (kDelay - 1);
        Quad sum = Quad::all(0.0f);
        for (int j = 0; j < kDelay / 2; ++j)
            sum = sum + Quad::all(taps[static_cast<std::size_t>(j)]) * (Quad::load(newest - j) + Quad::load(oldest + j));
        sum.store(out + i);
    }
}

// Doubles the rate: the samples in between go to `odd`.
void upsample(const float* in, float* even, float* odd, int frames) noexcept {
    const Quad centre = Quad::all(2.0f * halfband().centre);
    const Quad two = Quad::all(2.0f);
    filterOdd(in, odd, frames);
    for (int i = 0; i < frames; i += Quad::kSize) {
        (centre * Quad::load(in + i - kDelay / 2)).store(even + i);
        (two * Quad::load(odd + i)).store(odd + i);
    }
}

// And halves it again.
void downsample(const float* even, const float* odd, float* out, int frames) noexcept {
    const Quad centre = Quad::all(halfband().centre);
    filterOdd(odd - 1, out, frames);
    for (int i = 0; i < frames; i += Quad::kSize)
        (Quad::load(out + i) + centre * Quad::load(even + i - kDelay / 2)).store(out + i);
}

void shapeRun(SaturationCurve curve, const float* gain, float* samples, int frames) noexcept {
    for (int i = 0; i < frames; i += Quad::kSize)
        shape(curve, Quad::load(samples + i) * Quad::load(gain + i)).store(samples + i);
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

// ---- processor --------------------------------------------------------------

void SaturationProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 && std::isfinite(sampleRate) ? sampleRate : 48000.0;
    (void)halfband(); // built here, off the audio thread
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
    channels_[0] = channels_[1] = {};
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
        channels_[0] = channels_[1] = {};
    }
    wasBypassed_ = effect_.bypassed;
}

float saturationShape(SaturationCurve curve, float x) noexcept {
    float y[Quad::kSize];
    shape(curve, Quad::all(x)).store(y);
    return y[0];
}

// One side through the curve, oversampled: `in` has the samples before it in
// front.
void SaturationProcessor::drive(Channel& channel, const float* in, const float* gain, float* out,
                                int frames) const noexcept {
    const int factor = saturationOversamplingOrDefault(effect_.oversampling);
    if (factor == 1) {
        std::copy_n(in, frames, out);
        shapeRun(effect_.curve, gain, out, frames);
        return;
    }
    Line<kRun, kMemory> even(channel.evenA);
    Line<kRun, kMemory> odd(channel.oddA);
    upsample(in, even.now(), odd.now(), frames);
    if (factor == 2) {
        shapeRun(effect_.curve, gain, even.now(), frames);
        shapeRun(effect_.curve, gain, odd.now(), frames);
    } else {
        Line<2 * kRun, kMemory> doubled(channel.doubled);
        float doubledGain[padded(2 * kRun)];
        for (int i = 0; i < frames; ++i) {
            doubled.now()[2 * i] = even.now()[i];
            doubled.now()[2 * i + 1] = odd.now()[i];
            doubledGain[2 * i] = doubledGain[2 * i + 1] = gain[i];
        }
        Line<2 * kRun, kMemory> evenB(channel.evenB);
        Line<2 * kRun, kMemory> oddB(channel.oddB);
        upsample(doubled.now(), evenB.now(), oddB.now(), 2 * frames);
        shapeRun(effect_.curve, doubledGain, evenB.now(), 2 * frames);
        shapeRun(effect_.curve, doubledGain, oddB.now(), 2 * frames);
        float back[padded(2 * kRun)];
        downsample(evenB.now(), oddB.now(), back, 2 * frames);
        for (int i = 0; i < frames; ++i) {
            even.now()[i] = back[2 * i];
            odd.now()[i] = back[2 * i + 1];
        }
        doubled.remember(channel.doubled, 2 * frames);
        evenB.remember(channel.evenB, 2 * frames);
        oddB.remember(channel.oddB, 2 * frames);
    }
    downsample(even.now(), odd.now(), out, frames);
    even.remember(channel.evenA, frames);
    odd.remember(channel.oddA, frames);
}

// What follows the curve, both sides at once: takes the offset out, tilts the
// sound and mixes the dry signal in.
template <bool tape>
void SaturationProcessor::finish(float* left, float* right, const float* dryLeft, const float* dryRight,
                                 int frames) noexcept {
    float tone[kRun];
    float mix[kRun];
    float gain[kRun];
    tone_.next(tone, frames);
    mix_.next(mix, frames);
    output_.next(gain, frames);

    auto& l = channels_[0];
    auto& r = channels_[1];
    Pair dcX = Pair::of(l.dcX, r.dcX);
    Pair dcY = Pair::of(l.dcY, r.dcY);
    Pair toneLow = Pair::of(l.toneLow, r.toneLow);
    Pair tapeLow = Pair::of(l.tapeLow, r.tapeLow);
    const Pair dcCoeff = Pair::both(dcCoeff_);
    const Pair toneCoeff = Pair::both(toneCoeff_);
    const Pair tapeCoeff = Pair::both(tapeCoeff_);
    // Tilt around 1 kHz: low band down while the high band goes up.
    Pair lowGain = Pair::both(0.0f);
    Pair highGain = Pair::both(0.0f);
    for (int i = 0; i < frames; ++i) {
        if (i == 0 || tone[i] != tone[i - 1]) {
            lowGain = Pair::both(std::exp(-tone[i] * 0.6931472f));
            highGain = Pair::both(std::exp(tone[i] * 0.6931472f));
        }
        const Pair in = Pair::of(left[i], right[i]);
        // DC blocker: the tube curve is asymmetric and leaves an offset.
        Pair wet = in - dcX + dcCoeff * dcY;
        dcX = in;
        dcY = fx::flushDenormal(wet);
        if constexpr (tape) wet = tapeLow = fx::flushDenormal(tapeLow + tapeCoeff * (wet - tapeLow));
        toneLow = fx::flushDenormal(toneLow + toneCoeff * (wet - toneLow));
        wet = (toneLow * lowGain + (wet - toneLow) * highGain) * Pair::both(gain[i]);
        const Pair out = Pair::of(dryLeft[i], dryRight[i]) * Pair::both(1.0f - mix[i]) + wet * Pair::both(mix[i]);
        left[i] = out.left();
        right[i] = out.right();
    }
    l.dcX = dcX.left();
    r.dcX = dcX.right();
    l.dcY = dcY.left();
    r.dcY = dcY.right();
    l.toneLow = toneLow.left();
    r.toneLow = toneLow.right();
    l.tapeLow = tapeLow.left();
    r.tapeLow = tapeLow.right();
}

void SaturationProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed) return;
    const int latency = saturationLatencySamples(effect_, sampleRate_);
    drive_.setTarget(dsp::dbToGain(std::clamp(fx::sanitize(effect_.driveDb), kSaturationMinDriveDb, kSaturationMaxDriveDb)));
    tone_.setTarget(std::clamp(fx::sanitize(effect_.tone), -1.0f, 1.0f));
    mix_.setTarget(std::clamp(fx::sanitize(effect_.mix), 0.0f, 1.0f));
    output_.setTarget(dsp::dbToGain(std::clamp(fx::sanitize(effect_.outputDb), kSaturationMinOutputDb, kSaturationMaxOutputDb)));
    for (int count = 0; frames > 0; frames -= count, left += count, right += count) {
        count = std::min(frames, kRun);
        float gain[padded(kRun)] = {};
        drive_.next(gain, count);
        Line<kRun, kMemory> inLeft(channels_[0].input);
        Line<kRun, kMemory> inRight(channels_[1].input);
        dsp::copyFinite(left, inLeft.now(), count);
        dsp::copyFinite(right, inRight.now(), count);
        float outLeft[padded(kRun)];
        float outRight[padded(kRun)];
        drive(channels_[0], inLeft.now(), gain, outLeft, count);
        drive(channels_[1], inRight.now(), gain, outRight, count);
        // The dry side waits the same time the oversampling filters take.
        const float* const dryLeft = inLeft.now() - latency;
        const float* const dryRight = inRight.now() - latency;
        if (effect_.curve == SaturationCurve::Tape) finish<true>(outLeft, outRight, dryLeft, dryRight, count);
        else finish<false>(outLeft, outRight, dryLeft, dryRight, count);
        std::copy_n(outLeft, count, left);
        std::copy_n(outRight, count, right);
        inLeft.remember(channels_[0].input, count);
        inRight.remember(channels_[1].input, count);
    }
}

} // namespace pluginrack
