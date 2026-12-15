#pragma once

#include <cmath>

namespace pluginrack::fx {

// Shared audio-thread helpers for the delay, reverb and saturation built-ins.
// Everything here is allocation-free and block-size independent, so the live
// engine and the offline renderer produce the same samples.

// Anything below this magnitude is flushed to zero before it is stored in a
// recirculating state, so feedback tails never decay into denormals.
inline constexpr float kDenormalFloor = 1.0e-20f;

inline float flushDenormal(float v) noexcept {
    return (v > -kDenormalFloor && v < kDenormalFloor) ? 0.0f : v;
}

// A NaN or infinity must never reach a feedback ring: it would circulate
// long after the input is clean again.
inline float sanitize(float v) noexcept { return std::isfinite(v) ? v : 0.0f; }

// Per-sample one-pole parameter smoother. The first target after reset()
// snaps, so a freshly prepared effect starts at its settings instead of
// gliding from a default.
class Smoother {
public:
    void reset() noexcept { primed_ = false; }
    void setTime(double sampleRate, float ms) noexcept {
        const double samples = sampleRate * static_cast<double>(ms) * 0.001;
        coeff_ = samples > 1.0 ? static_cast<float>(1.0 - std::exp(-1.0 / samples)) : 1.0f;
    }
    void setTarget(float target) noexcept {
        target_ = target;
        if (!primed_) {
            value_ = target;
            primed_ = true;
        }
    }
    float next() noexcept {
        value_ += (target_ - value_) * coeff_;
        if (std::fabs(target_ - value_) < 1.0e-7f) value_ = target_;
        return value_;
    }
    float value() const noexcept { return value_; }
    bool settled() const noexcept { return value_ == target_; }

private:
    float value_ = 0.0f;
    float target_ = 0.0f;
    float coeff_ = 1.0f;
    bool primed_ = false;
};

} // namespace pluginrack::fx
