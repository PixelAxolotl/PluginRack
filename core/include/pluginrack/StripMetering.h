#pragma once

#include "ClipLatch.h"
#include "PhaseCorrelation.h"
#include "TruePeak.h"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace pluginrack {

// The extra per-strip meters that ride beside peak/RMS: true peak, the sticky
// clip latch and phase correlation. The render thread calls process() once per
// block on the post-fader stereo signal; the UI reads the atomics and clears
// the latch. All published values are relaxed atomics (no locks, no
// allocation). Session-only: none of it is stored in a scene.
class StripMetering {
public:
    // Audio thread.
    void process(const float* left, const float* right, int frames,
                 double sampleRate) noexcept {
        if (frames <= 0) return;
        const float truePeakNow = truePeak_.process(left, right, frames, sampleRate);
        float samplePeak = 0.0f;
        for (int i = 0; i < frames; ++i) {
            if (left != nullptr) samplePeak = std::max(samplePeak, std::fabs(left[i]));
            if (right != nullptr) samplePeak = std::max(samplePeak, std::fabs(right[i]));
        }
        clip_.observe(samplePeak, truePeakNow);
        // Release at 20 dB/s like MeterBank, so a 30 Hz UI never misses a peak
        // that fell between two of its reads.
        const double release =
            sampleRate > 0.0 ? std::pow(10.0, -static_cast<double>(frames) / sampleRate) : 0.0;
        heldTruePeak_ = std::max(truePeakNow, static_cast<float>(heldTruePeak_ * release));
        truePeakValue_.store(heldTruePeak_, std::memory_order_relaxed);
        correlationValue_.store(correlator_.process(left, right, frames, sampleRate),
                                std::memory_order_relaxed);
    }

    // UI thread. Held true peak (20 dB/s release), linear.
    float truePeak() const noexcept { return truePeakValue_.load(std::memory_order_relaxed); }
    float correlation() const noexcept {
        return correlationValue_.load(std::memory_order_relaxed);
    }
    bool clipLatched() const noexcept { return clip_.latched(); }
    void clearClip() noexcept { clip_.clear(); }

private:
    TruePeakDetector truePeak_;
    PhaseCorrelator correlator_;
    ClipLatch clip_;
    float heldTruePeak_ = 0.0f;  // audio thread only
    std::atomic<float> truePeakValue_{0.0f};
    std::atomic<float> correlationValue_{0.0f};
};

} // namespace pluginrack
