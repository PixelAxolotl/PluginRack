#pragma once

#include <cstdint>
#include <vector>

#include "pluginrack/FxCommon.h"

namespace pluginrack {

struct LimiterEffect {
    std::uint32_t id = 0;
    bool bypassed = false;
    float inputGainDb = 0.0f;
    float ceilingDb = -0.1f;
    float lookaheadMs = 1.5f;
    float releaseMs = 100.0f;
    bool operator==(const LimiterEffect&) const = default;
};

LimiterEffect makeDefaultLimiterEffect(std::uint32_t id = 1);
std::vector<LimiterEffect> defaultLimiterEffects();
// Look-ahead delay in samples this limiter imposes on a strip (0 when
// bypassed), for latency compensation. Uses effect.lookaheadMs clamped to
// [0, 10] ms at the given rate; a non-positive or non-finite rate reports 0.
int limiterLatencySamples(const LimiterEffect& effect, double sampleRate) noexcept;

class LimiterProcessor {
public:
    void prepare(double sampleRate);
    void setEffect(const LimiterEffect& effect);
    void process(float* left, float* right, int frames) noexcept;
    void reset() noexcept;
    float gainReductionDb() const noexcept { return reductionDb_; }

    // True-peak detector: four interpolated sub-samples per input frame over
    // the last kTruePeakTaps frames. Detector only: the audio path and the
    // reported look-ahead latency are unchanged.
    static constexpr int kTruePeakPhases = 4;
    static constexpr int kTruePeakTaps = 8;

private:
    double sampleRate_ = 48000.0;
    LimiterEffect effect_;
    fx::Smoother input_;
    // The ceiling set, 0 until the first block. After it moves, the one in use
    // gets there from ceilingFrom_ over the samples of a fade.
    float ceiling_ = 0.0f;
    float ceilingFrom_ = 0.0f;
    int fadeLength_ = 1;
    int fadeLeft_ = 0;
    std::vector<float> delayL_;
    std::vector<float> delayR_;
    int delayCapacity_ = 0;
    int delayWrite_ = 0;
    float gain_ = 1.0f;
    // Sliding maximum of the peaks over the ceiling still inside the look-ahead
    // line: a ring of candidates, oldest and highest first. Peaks and not gains,
    // so that they hold for whatever the ceiling is when they leave.
    std::vector<float> windowPeak_;
    std::vector<std::uint32_t> windowAt_;
    int windowHead_ = 0;
    int windowCount_ = 0;
    std::uint32_t frameCounter_ = 0;
    float reductionDb_ = 0.0f;
    // Samples handled in one go.
    static constexpr int kRun = 64;
    // The last inputs, oldest first, and the windowed-sinc interpolation kernels
    // the true-peak detector reads them with.
    float historyL_[kTruePeakTaps] = {};
    float historyR_[kTruePeakTaps] = {};
    float truePeakKernel_[kTruePeakPhases][kTruePeakTaps] = {};
    // No interpolated value is further above the samples it is made of.
    float truePeakReach_ = 0.0f;
    void processRun(float* left, float* right, int frames, float ceiling, float release,
                    int lookahead) noexcept;
    void ensureDelay();
    float ceilingInUse() const noexcept;
    void designTruePeakKernel();
    float pushPeak(float peak, int lookahead) noexcept;
    int lookaheadSamples() const noexcept;
};

} // namespace pluginrack
