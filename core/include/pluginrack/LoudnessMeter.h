#pragma once

#include "DspMath.h"

#include <algorithm>
#include <cmath>

namespace pluginrack {

// Momentary loudness (LUFS-M) of one stereo strip. The signal runs through the
// BS.1770 K-weighting, is averaged over 400 ms and offset by the standard
// -0.691 dB. The filters are rebuilt for the device sample rate from the
// standard's analog prototypes (shelf 1682 Hz, +4 dB; high-pass 38 Hz), so a
// 96 kHz device reads the same loudness as a 48 kHz one.
//
// Not thread-safe: one instance per strip, updated by the render thread and
// published to the UI through an atomic by the caller.
class LoudnessMeter {
public:
    static constexpr double kWindowSeconds = 0.4;
    static constexpr float kSilenceLufs = -70.0f;
    static constexpr float kMaxLufs = 6.0f;

    void reset() noexcept {
        for (auto& channel : state_) {
            for (auto& stage : channel) {
                stage[0] = 0.0f;
                stage[1] = 0.0f;
            }
        }
        power_ = 0.0;
        lastBlockPower_ = 0.0;
        prepared_ = false;
    }

    // Processes one block and returns the updated momentary loudness. Both
    // pointers may be null, which counts as silence for that side.
    float process(const float* left, const float* right, int frames,
                  double sampleRate) noexcept {
        if (frames <= 0 || sampleRate <= 0.0) {
            return currentLufs();
        }
        prepare(sampleRate);

        double weighted = accumulate(left, right, frames);
        // BS.1770 sums the channel powers, it does not average them: a stereo
        // sine at -23 dBFS per side reads -23 LUFS (EBU Tech 3341, signal 1).
        weighted /= static_cast<double>(frames);
        // Not a number, or louder than any sound: a plugin has blown up. Let in,
        // one such block decides the integrated loudness for good.
        if (!(weighted <= static_cast<double>(dsp::kLoudestSample) * dsp::kLoudestSample)) {
            reset();
            lastBlockPower_ = 0.0;
            return currentLufs();
        }
        lastBlockPower_ = weighted;

        const double blend = 1.0 - std::exp(-static_cast<double>(frames)
                                            / (kWindowSeconds * sampleRate));
        lastBlockPower_ = weighted;
        power_ += (weighted - power_) * blend;
        return currentLufs();
    }

    // K-weighted power (both sides summed) of the block most recently passed to process(),
    // for gated loudness statistics built on top of this meter.
    double lastBlockPower() const noexcept { return lastBlockPower_; }

    float currentLufs() const noexcept {
        if (!(power_ > 1.0e-10)) {
            return kSilenceLufs;
        }
        const double lufs = -0.691 + 10.0 * std::log10(power_);
        return static_cast<float>(std::clamp(lufs, static_cast<double>(kSilenceLufs),
                                             static_cast<double>(kMaxLufs)));
    }

private:
    void prepare(double sampleRate) noexcept {
        if (prepared_ && rate_ == sampleRate) {
            return;
        }
        // Analog prototypes from BS.1770-4, bilinear-transformed at the rate in
        // use. At 48 kHz this reproduces the published tables; the design also
        // keeps the weighting correct at 44.1/96/192 kHz instead of detuning
        // the fixed 48 kHz coefficients.
        constexpr double kShelfF0 = 1681.974450955533;
        constexpr double kShelfGainDb = 3.999843853973347;
        constexpr double kShelfQ = 0.7071752369554196;
        constexpr double kHighPassF0 = 38.13547087602444;
        constexpr double kHighPassQ = 0.5003270373238773;
        constexpr double kPi = 3.14159265358979323846;

        const double kShelf = std::tan(kPi * kShelfF0 / sampleRate);
        const double vh = std::pow(10.0, kShelfGainDb / 20.0);
        const double vb = std::pow(vh, 0.4996667741545416);
        const double shelfA0 = 1.0 + kShelf / kShelfQ + kShelf * kShelf;
        shelf_ = dsp::Biquad{
            static_cast<float>((vh + vb * kShelf / kShelfQ + kShelf * kShelf) / shelfA0),
            static_cast<float>(2.0 * (kShelf * kShelf - vh) / shelfA0),
            static_cast<float>((vh - vb * kShelf / kShelfQ + kShelf * kShelf) / shelfA0),
            static_cast<float>(2.0 * (kShelf * kShelf - 1.0) / shelfA0),
            static_cast<float>((1.0 - kShelf / kShelfQ + kShelf * kShelf) / shelfA0)};

        const double kHighPass = std::tan(kPi * kHighPassF0 / sampleRate);
        const double highPassA0 = 1.0 + kHighPass / kHighPassQ + kHighPass * kHighPass;
        hpf_ = dsp::Biquad{
            static_cast<float>(1.0 / highPassA0),
            static_cast<float>(-2.0 / highPassA0),
            static_cast<float>(1.0 / highPassA0),
            static_cast<float>(2.0 * (kHighPass * kHighPass - 1.0) / highPassA0),
            static_cast<float>((1.0 - kHighPass / kHighPassQ + kHighPass * kHighPass)
                               / highPassA0)};

        // A rate change invalidates the filter state of the old design.
        for (auto& channel : state_)
            for (auto& stage : channel) {
                stage[0] = 0.0f;
                stage[1] = 0.0f;
            }
        rate_ = sampleRate;
        prepared_ = true;
    }

    // K-weighted energy of the block, both sides together. The two filters run
    // on left and right at once, with their state in local copies: this meter
    // sits on every strip.
    double accumulate(const float* left, const float* right, int frames) noexcept {
        using dsp::Pair;
        struct Stage {
            Pair b0, b1, b2, a1, a2, z1, z2;
            Pair run(Pair x) noexcept {
                const Pair y = b0 * x + z1;
                z1 = b1 * x - a1 * y + z2;
                z2 = b2 * x - a2 * y;
                return y;
            }
        };
        const auto load = [this](const dsp::Biquad& c, int stage) {
            return Stage{Pair::both(c.b0), Pair::both(c.b1), Pair::both(c.b2),
                         Pair::both(c.a1), Pair::both(c.a2),
                         Pair::of(state_[0][stage][0], state_[1][stage][0]),
                         Pair::of(state_[0][stage][1], state_[1][stage][1])};
        };
        Stage shelf = load(shelf_, 0);
        Stage hpf = load(hpf_, 1);
        double sumLeft = 0.0;
        double sumRight = 0.0;
        for (int i = 0; i < frames; ++i) {
            const Pair x = Pair::of(left != nullptr ? left[i] : 0.0f,
                                    right != nullptr ? right[i] : 0.0f);
            const Pair weight = hpf.run(shelf.run(x));
            const double l = weight.left();
            const double r = weight.right();
            sumLeft += l * l;
            sumRight += r * r;
        }
        const Stage* const stages[2] = {&shelf, &hpf};
        for (int stage = 0; stage < 2; ++stage) {
            state_[0][stage][0] = stages[stage]->z1.left();
            state_[1][stage][0] = stages[stage]->z1.right();
            state_[0][stage][1] = stages[stage]->z2.left();
            state_[1][stage][1] = stages[stage]->z2.right();
        }
        return sumLeft + sumRight;
    }

    dsp::Biquad shelf_{};
    dsp::Biquad hpf_{};
    // [channel][stage][z1 or z2]
    float state_[2][2][2]{};
    double rate_ = 0.0;
    double power_ = 0.0;
    double lastBlockPower_ = 0.0;
    bool prepared_ = false;
};

} // namespace pluginrack
