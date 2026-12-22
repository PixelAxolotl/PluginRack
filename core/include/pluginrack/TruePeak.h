#pragma once

#include <array>
#include <cmath>
#include <cstddef>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define PLUGINRACK_TRUE_PEAK_SSE2 1
#endif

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
            std::array<double, kHistory> raw{};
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
                raw[static_cast<std::size_t>(k)] = tap;
                sum += tap;
            }
            // Unity DC gain per phase, so a held level reads exactly itself.
            for (int k = 0; k < kHistory; ++k) {
                tapsPacked_[static_cast<std::size_t>(k)][static_cast<std::size_t>(phase - 1)] =
                    static_cast<float>(raw[static_cast<std::size_t>(k)] / sum);
            }
        }
        // Lane 3 stays zero; it pads the three interpolated phases to a vector.
    }

    void reset() noexcept {
        for (auto& ring : rings_) ring.fill(0.0f);
        ringWrite_.fill(0);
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
    static constexpr unsigned kRingSize = 32;  // power of two, >= kHistory
    static constexpr unsigned kRingMask = kRingSize - 1;

    float side(int channel, const float* data, int frames, bool oversample) noexcept {
        auto& ring = rings_[static_cast<std::size_t>(channel)];
        unsigned& write = ringWrite_[static_cast<std::size_t>(channel)];
        if (data == nullptr) {
            // Keep the interpolator state honest: a null side is silence.
            if (oversample) {
                for (int i = 0; i < frames; ++i) {
                    ring[write] = 0.0f;
                    write = (write + 1u) & kRingMask;
                }
            }
            return 0.0f;
        }
        float peak = 0.0f;
#ifdef PLUGINRACK_TRUE_PEAK_SSE2
        __m128 peakVec = _mm_setzero_ps();
        const __m128 signMask = _mm_set1_ps(-0.0f);
#endif
        for (int i = 0; i < frames; ++i) {
            const float x = data[i];
            const float ax = std::fabs(x);
            if (ax > peak) peak = ax;
            if (!oversample) continue;
            ring[write] = std::isfinite(x) ? x : 0.0f;
            write = (write + 1u) & kRingMask;
            const unsigned newest = (write - 1u) & kRingMask;
#ifdef PLUGINRACK_TRUE_PEAK_SSE2
            __m128 acc = _mm_setzero_ps();
            for (int k = 0; k < kHistory; ++k) {
                const __m128 sample = _mm_set1_ps(
                    ring[(newest - static_cast<unsigned>(k)) & kRingMask]);
                const __m128 taps =
                    _mm_load_ps(tapsPacked_[static_cast<std::size_t>(k)].data());
                acc = _mm_add_ps(acc, _mm_mul_ps(taps, sample));
            }
            peakVec = _mm_max_ps(peakVec, _mm_andnot_ps(signMask, acc));
#else
            for (int phase = 0; phase < kOversample - 1; ++phase) {
                float acc = 0.0f;
                for (int k = 0; k < kHistory; ++k) {
                    const float sample =
                        ring[(newest - static_cast<unsigned>(k)) & kRingMask];
                    acc += tapsPacked_[static_cast<std::size_t>(k)]
                                       [static_cast<std::size_t>(phase)]
                           * sample;
                }
                const float a = std::fabs(acc);
                if (a > peak) peak = a;
            }
#endif
        }
#ifdef PLUGINRACK_TRUE_PEAK_SSE2
        alignas(16) float lanes[4];
        _mm_store_ps(lanes, peakVec);
        peak = std::fmax(peak, lanes[0]);
        peak = std::fmax(peak, lanes[1]);
        peak = std::fmax(peak, lanes[2]);
#endif
        return peak;
    }

    // Transposed taps: one 4-lane row per history tap, lanes 0..2 = phases
    // 1..3 of the 4x oversampling. Vectorizing across phases keeps the per-phase
    // accumulation order and avoids a 24-float history shift per sample.
    alignas(16) std::array<std::array<float, kOversample>, kHistory> tapsPacked_{};
    std::array<std::array<float, kRingSize>, 2> rings_{};
    std::array<unsigned, 2> ringWrite_{};
};

} // namespace pluginrack
