#pragma once

#include <array>
#include <cmath>
#include <cstddef>

namespace pluginrack {

// True-peak detector for one stereo strip (ITU-R BS.1770 Annex 2 approach):
// the signal is oversampled 4x with a windowed-sinc interpolator and the
// largest magnitude of the oversampled stream is the true peak, in linear
// amplitude. Phase 0 of the interpolator is the original sample, so the result
// is never below the sample peak.
//
// The detector looks 12 samples ahead of the interpolated point, so it reports
// peaks 12 samples late; for a meter that is invisible. At 96 kHz and above
// the standard does not ask for oversampling, so the sample peak is returned.
//
// No allocation. Not thread-safe: one instance per strip, driven by the render
// thread.
class TruePeakDetector {
public:
    static constexpr int kOversample = 4;
    static constexpr int kHistory = 24;  // taps per interpolation phase
    static constexpr int kCentre = kHistory / 2;
    static constexpr double kMaxOversampledRate = 96000.0;

    TruePeakDetector() noexcept {
        constexpr double kPi = 3.14159265358979323846;
        for (int phase = 1; phase < kOversample; ++phase) {
            double sum = 0.0;
            for (int k = 0; k < kHistory; ++k) {
                // Sample c+k sits (k - phase/4) samples from the interpolated
                // point; k runs -(kCentre-1) .. kCentre.
                const double offset = static_cast<double>(k - kCentre + 1)
                                      - static_cast<double>(phase) / kOversample;
                const double x = kPi * offset;
                const double sinc = std::abs(x) < 1.0e-12 ? 1.0 : std::sin(x) / x;
                const double window =
                    0.5 * (1.0 + std::cos(kPi * offset / static_cast<double>(kCentre)));
                const double tap = sinc * window;
                taps_[static_cast<std::size_t>(phase - 1)][static_cast<std::size_t>(k)] =
                    static_cast<float>(tap);
                sum += tap;
            }
            // Unity DC gain per phase, so a held level reads exactly itself.
            for (int k = 0; k < kHistory; ++k) {
                taps_[static_cast<std::size_t>(phase - 1)][static_cast<std::size_t>(k)] =
                    static_cast<float>(
                        taps_[static_cast<std::size_t>(phase - 1)][static_cast<std::size_t>(k)]
                        / sum);
            }
        }
    }

    void reset() noexcept {
        for (auto& channel : history_) channel.fill(0.0f);
    }

    // Largest true peak (linear) of the block across both sides. Null sides
    // count as silence. Non-finite samples are ignored for the result.
    float process(const float* left, const float* right, int frames,
                  double sampleRate) noexcept {
        if (frames <= 0) return 0.0f;
        float peak = 0.0f;
        const bool oversample = sampleRate > 0.0 && sampleRate < kMaxOversampledRate;
        peak = std::fmax(peak, side(0, left, frames, oversample));
        peak = std::fmax(peak, side(1, right, frames, oversample));
        return peak;
    }

private:
    float side(int channel, const float* data, int frames, bool oversample) noexcept {
        auto& hist = history_[static_cast<std::size_t>(channel)];
        float peak = 0.0f;
        if (data == nullptr) {
            // Keep the interpolator state honest: a null side is silence.
            if (oversample) {
                for (int i = 0; i < frames; ++i) shift(hist, 0.0f);
            }
            return 0.0f;
        }
        for (int i = 0; i < frames; ++i) {
            const float x = data[i];
            const float ax = std::fabs(x);
            if (ax > peak) peak = ax;
            if (!oversample) continue;
            shift(hist, std::isfinite(x) ? x : 0.0f);
            for (const auto& phase : taps_) {
                float acc = 0.0f;
                for (int k = 0; k < kHistory; ++k) {
                    acc += phase[static_cast<std::size_t>(k)]
                           * hist[static_cast<std::size_t>(kHistory - 1 - k)];
                }
                const float a = std::fabs(acc);
                if (a > peak) peak = a;
            }
        }
        return peak;
    }

    // hist[i] is the sample i frames ago. A 24-float shift per sample is
    // cheaper than the branches of a circular index inside the tap loop.
    static void shift(std::array<float, kHistory>& hist, float x) noexcept {
        for (int i = kHistory - 1; i > 0; --i) {
            hist[static_cast<std::size_t>(i)] = hist[static_cast<std::size_t>(i - 1)];
        }
        hist[0] = x;
    }

    std::array<std::array<float, kHistory>, kOversample - 1> taps_{};
    std::array<std::array<float, kHistory>, 2> history_{};
};

} // namespace pluginrack
