#pragma once

#include <algorithm>
#include <cmath>

namespace pluginrack {

// Stereo phase correlation: +1 is identical (mono-compatible), 0 is
// uncorrelated, -1 is polarity-inverted. The three running sums (L*R, L*L,
// R*R) are smoothed with a one-pole average over about 300 ms, so the reading
// is steady on music and still settles within a fraction of a second.
//
// Cheap (three multiply-adds per frame), no allocation. Not thread-safe: the
// render thread owns it and publishes correlation() through an atomic.
class PhaseCorrelator {
public:
    static constexpr double kWindowSeconds = 0.3;

    void reset() noexcept {
        lr_ = ll_ = rr_ = 0.0;
    }

    // Returns the updated correlation. A null side counts as silence.
    float process(const float* left, const float* right, int frames,
                  double sampleRate) noexcept {
        if (frames <= 0 || sampleRate <= 0.0) return correlation();
        double lr = 0.0;
        double ll = 0.0;
        double rr = 0.0;
        for (int i = 0; i < frames; ++i) {
            const double l = left != nullptr ? left[i] : 0.0;
            const double r = right != nullptr ? right[i] : 0.0;
            lr += l * r;
            ll += l * l;
            rr += r * r;
        }
        const double n = static_cast<double>(frames);
        lr /= n;
        ll /= n;
        rr /= n;
        if (!std::isfinite(lr) || !std::isfinite(ll) || !std::isfinite(rr)) {
            reset();
            return 0.0f;
        }
        const double blend = 1.0 - std::exp(-n / (kWindowSeconds * sampleRate));
        lr_ += (lr - lr_) * blend;
        ll_ += (ll - ll_) * blend;
        rr_ += (rr - rr_) * blend;
        return correlation();
    }

    float correlation() const noexcept {
        const double denom = std::sqrt(ll_ * rr_);
        // Below about -100 dBFS RMS the ratio is noise: report "no signal".
        if (!(denom > 1.0e-10)) return 0.0f;
        return static_cast<float>(std::clamp(lr_ / denom, -1.0, 1.0));
    }

private:
    double lr_ = 0.0;
    double ll_ = 0.0;
    double rr_ = 0.0;
};

} // namespace pluginrack
