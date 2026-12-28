#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

#include "DspMath.h"

namespace pluginrack {

// True-peak detector for one stereo strip (ITU-R BS.1770 Annex 2 approach):
// the signal is oversampled 4x with a windowed-sinc interpolator and the
// largest magnitude of the oversampled stream is the true peak, in linear
// amplitude. Phase 0 of the interpolator is the original sample, so the result
// is never below the sample peak. Stretches that provably stay below the peak
// already found are not interpolated, which is most of an ordinary signal.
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

    TruePeakDetector() noexcept : filter_(&sharedFilter()) {}

    void reset() noexcept {
        for (auto& past : past_) past.fill(0.0f);
    }

    // Largest true peak (linear) of the block across both sides, or `floor` when
    // none is above it: a caller that has no use for smaller peaks saves the
    // work of measuring them. Null sides count as silence. Non-finite samples
    // are ignored for the result.
    float process(const float* left, const float* right, int frames,
                  double sampleRate, float floor = 0.0f) noexcept {
        if (frames <= 0) return floor;
        float peak = floor;
        const bool oversample = sampleRate > 0.0 && sampleRate < kMaxOversampledRate;
        peak = side(0, left, frames, oversample, peak);
        peak = side(1, right, frames, oversample, peak);
        return peak;
    }

private:
    static constexpr int kPhases = kOversample - 1;  // phase 0 is the sample itself
    static constexpr int kLanes = 4;
    static constexpr int kGroup = 2 * kLanes;  // samples interpolated per round
    static constexpr int kPast = 4 * kGroup;   // samples kept from the block before
    static constexpr int kChunk = 256;

    struct Filter {
        // Every tap four times over, ready to multiply four samples at once.
        alignas(16) float taps[kHistory][kPhases][kLanes]{};
        // The taps reproduce a straight line exactly. What they add to the line
        // between the two neighbours of a point is a weighted sum of the bends
        // (second differences) around it; this is the largest sum of weights.
        float reach = 0.0f;
    };

    static const Filter& sharedFilter() noexcept {
        static const Filter filter = makeFilter();
        return filter;
    }

    static Filter makeFilter() noexcept {
        Filter filter;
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
            const double fraction = static_cast<double>(phase) / kOversample;
            double slope = 0.0;
            double weight = 0.0;
            double reach = 0.0;
            for (int k = 0; k < kHistory; ++k) {
                const double tap = raw[static_cast<std::size_t>(k)] / sum;
                std::fill_n(filter.taps[k][phase - 1], kLanes, static_cast<float>(tap));
                slope += tap;
                if (k == kCentre - 1) slope -= 1.0 - fraction;
                if (k == kCentre) slope -= fraction;
                weight += slope;
                reach += std::abs(weight);
            }
            filter.reach = std::max(filter.reach, static_cast<float>(reach));
        }
        return filter;
    }

    // Raises `peak` to the largest one of this side.
    float side(int channel, const float* data, int frames, bool oversample, float peak) noexcept {
        if (!oversample) {
            for (int i = 0; data != nullptr && i < frames; ++i) {
                const float ax = std::fabs(data[i]);
                if (ax > peak) peak = ax;
            }
            return peak;
        }
        // The last samples of the block before, then a chunk of this one.
        auto& past = past_[static_cast<std::size_t>(channel)];
        std::array<float, kPast + kChunk> row;
        std::copy(past.begin(), past.end(), row.begin());
        float* const fresh = row.data() + kPast;
        for (int start = 0; start < frames; start += kChunk) {
            const int count = std::min(kChunk, frames - start);
            if (data != nullptr) {
                peak = std::fmax(peak, takeSamples(data + start, fresh, count));
                peak = interpolate(fresh, count, peak);
            } else {
                // Keep the interpolator state honest: a null side is silence.
                std::fill_n(fresh, count, 0.0f);
            }
            std::copy(row.begin() + count, row.begin() + count + kPast, row.begin());
        }
        std::copy(row.begin(), row.begin() + kPast, past.begin());
        return peak;
    }

    // Copies the samples, zero in place of non-finite ones, and returns the
    // largest magnitude.
    static float takeSamples(const float* from, float* to, int count) noexcept {
        float peak = 0.0f;
        int i = 0;
#ifdef PLUGINRACK_SSE2
        const __m128 finite = _mm_set1_ps(std::numeric_limits<float>::max());
        __m128 best = _mm_setzero_ps();
        for (; i + kLanes <= count; i += kLanes) {
            const __m128 x = _mm_loadu_ps(from + i);
            const __m128 ax = magnitude(x);
            best = _mm_max_ps(ax, best); // keeps `best` where ax is NaN
            _mm_storeu_ps(to + i, _mm_and_ps(x, _mm_cmple_ps(ax, finite)));
        }
        peak = highest(best);
#endif
        for (; i < count; ++i) {
            const float ax = std::fabs(from[i]);
            if (ax > peak) peak = ax;
            to[i] = std::isfinite(from[i]) ? from[i] : 0.0f;
        }
        return peak;
    }

    // Raises `peak` to the largest magnitude between the samples. `x` has kPast
    // older samples in front of it.
    float interpolate(const float* x, int count, float peak) const noexcept {
        const auto& taps = filter_->taps;
        int i = 0;
#ifdef PLUGINRACK_SSE2
        // The points of a round lie among the samples of the two groups before
        // it, and take in those of three.
        static_assert(kCentre + kLanes == 2 * kGroup && kHistory == 3 * kGroup);
        Group third = groupAt(x - 3 * kGroup);
        Group second = groupAt(x - 2 * kGroup);
        Group last = groupAt(x - kGroup);
        for (; i + kGroup <= count; i += kGroup) {
            const Group now = groupAt(x + i);
            const __m128 around = _mm_max_ps(second.sample, last.sample);
            const __m128 anywhere = _mm_max_ps(around, _mm_max_ps(third.sample, now.sample));
            const __m128 bend = _mm_max_ps(_mm_max_ps(third.bend, second.bend),
                                           _mm_max_ps(last.bend, now.bend));
            third = second;
            second = last;
            last = now;
            const float rounding = 1.0e-5f * highest(anywhere);
            if (highest(around) + filter_->reach * highest(bend) + rounding <= peak) continue;

            __m128 a0 = _mm_setzero_ps(), a1 = _mm_setzero_ps();
            __m128 b0 = _mm_setzero_ps(), b1 = _mm_setzero_ps();
            __m128 c0 = _mm_setzero_ps(), c1 = _mm_setzero_ps();
            for (int k = 0; k < kHistory; ++k) {
                const __m128 near = _mm_loadu_ps(x + i - k);
                const __m128 far = _mm_loadu_ps(x + i - k + kLanes);
                const __m128 tapA = _mm_load_ps(taps[k][0]);
                const __m128 tapB = _mm_load_ps(taps[k][1]);
                const __m128 tapC = _mm_load_ps(taps[k][2]);
                a0 = _mm_add_ps(a0, _mm_mul_ps(near, tapA));
                a1 = _mm_add_ps(a1, _mm_mul_ps(far, tapA));
                b0 = _mm_add_ps(b0, _mm_mul_ps(near, tapB));
                b1 = _mm_add_ps(b1, _mm_mul_ps(far, tapB));
                c0 = _mm_add_ps(c0, _mm_mul_ps(near, tapC));
                c1 = _mm_add_ps(c1, _mm_mul_ps(far, tapC));
            }
            __m128 best = _mm_setzero_ps();
            for (const __m128 sums : {a0, a1, b0, b1, c0, c1})
                best = _mm_max_ps(best, magnitude(sums));
            peak = std::fmax(peak, highest(best));
        }
#endif
        for (; i < count; ++i) {
            for (int phase = 0; phase < kPhases; ++phase) {
                float sum = 0.0f;
                for (int k = 0; k < kHistory; ++k) sum += x[i - k] * taps[k][phase][0];
                peak = std::fmax(peak, std::fabs(sum));
            }
        }
        return peak;
    }

#ifdef PLUGINRACK_SSE2
    // Largest sample and largest bend of a group, spread over the lanes. The
    // bends sit one sample further back: they need a sample on either side.
    struct Group {
        __m128 sample;
        __m128 bend;
    };

    static Group groupAt(const float* x) noexcept {
        return {_mm_max_ps(magnitude(_mm_loadu_ps(x)), magnitude(_mm_loadu_ps(x + kLanes))),
                _mm_max_ps(bendsAt(x), bendsAt(x + kLanes))};
    }

    static __m128 bendsAt(const float* x) noexcept {
        const __m128 middle = _mm_loadu_ps(x - 1);
        return magnitude(_mm_sub_ps(_mm_sub_ps(_mm_loadu_ps(x), middle),
                                    _mm_sub_ps(middle, _mm_loadu_ps(x - 2))));
    }

    static __m128 magnitude(__m128 v) noexcept { return _mm_andnot_ps(_mm_set1_ps(-0.0f), v); }

    static float highest(__m128 v) noexcept {
        const __m128 pairs = _mm_max_ps(v, _mm_movehl_ps(v, v));
        return _mm_cvtss_f32(_mm_max_ss(pairs, _mm_shuffle_ps(pairs, pairs, 1)));
    }
#endif

    const Filter* filter_;
    // The newest samples of each side.
    std::array<std::array<float, kPast>, 2> past_{};
};

} // namespace pluginrack
