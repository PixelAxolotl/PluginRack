#pragma once

#include <cstdint>
#include <vector>

#include "pluginrack/DspMath.h"
#include "pluginrack/FxCommon.h"

namespace pluginrack {

inline constexpr float kDelayMinTimeMs = 1.0f;
inline constexpr float kDelayMaxTimeMs = 2000.0f;
inline constexpr float kDelayMaxFeedback = 0.95f;
inline constexpr float kDelayMinLowCutHz = 20.0f;
inline constexpr float kDelayMaxLowCutHz = 2000.0f;
inline constexpr float kDelayMinHighCutHz = 500.0f;
inline constexpr float kDelayMaxHighCutHz = 20000.0f;

// Stereo delay. The feedback path runs through a high-pass and a low-pass so
// repeats get darker and thinner as they recirculate. With pingPong on, the
// input enters the left line and every repeat crosses to the other side.
// Scene fields are additive: a missing key loads as the default below.
struct DelayEffect {
    std::uint32_t id = 0;
    bool bypassed = false;
    float timeMs = 350.0f;
    float feedback = 0.35f;
    float lowCutHz = 20.0f;      // high-pass in the feedback path (20 = off)
    float highCutHz = 20000.0f;  // low-pass in the feedback path (20000 = off)
    bool pingPong = false;
    float mix = 0.3f;            // 0 = dry, 1 = wet only
    bool operator==(const DelayEffect&) const = default;
};

DelayEffect makeDefaultDelayEffect(std::uint32_t id = 1);
std::vector<DelayEffect> defaultDelayEffects();
// A delay adds no look-ahead: the dry path is never held back, so the strip
// latency it reports is always 0 (also while bypassed). Kept as a function so
// every latency caller bills the delay through one rule.
int delayLatencySamples(const DelayEffect& effect, double sampleRate) noexcept;

class DelayProcessor {
public:
    // Allocates the delay rings for the longest time at this rate. Not
    // real-time safe; process() never allocates.
    void prepare(double sampleRate);
    void setEffect(const DelayEffect& effect);
    // In place; a bypassed delay returns without touching the buffers.
    void process(float* left, float* right, int frames) noexcept;
    void reset() noexcept;

private:
    double sampleRate_ = 48000.0;
    DelayEffect effect_;
    std::vector<float> ringL_;
    std::vector<float> ringR_;
    int capacity_ = 0;
    int write_ = 0;
    fx::Smoother time_;      // delay time in samples
    fx::Smoother mix_;
    fx::Smoother feedback_;
    dsp::Biquad highPass_;
    dsp::Biquad lowPass_;
    float hpS1_[2] = {};
    float hpS2_[2] = {};
    float lpS1_[2] = {};
    float lpS2_[2] = {};
    bool lowCutOn_ = false;
    bool highCutOn_ = false;
    bool wasBypassed_ = false;
    void designFilters();
};

} // namespace pluginrack
