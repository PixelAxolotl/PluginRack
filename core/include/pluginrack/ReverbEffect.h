#pragma once

#include <cstdint>
#include <vector>

#include "pluginrack/FxCommon.h"

namespace pluginrack {

inline constexpr float kReverbMaxPreDelayMs = 200.0f;
// Decay time at size = 0 and size = 1; size maps between them exponentially.
inline constexpr float kReverbMinRt60 = 0.25f;
inline constexpr float kReverbMaxRt60 = 6.0f;
// Early reflections: 12 taps (ms after the pre-delayed input) fed from the
// mono pre-delay ring. The editor draws the same table the DSP reads.
inline constexpr int kReverbEarlyTapCount = 12;
inline constexpr float kReverbEarlyTapMs[kReverbEarlyTapCount] = {
    3.1f, 5.7f, 8.3f, 11.9f, 14.3f, 18.1f, 22.7f, 26.9f, 31.3f, 36.7f, 41.9f, 47.3f};
// Tap t is scaled by 0.88^t and alternates sign; kReverbEarlyGain is the
// level of the whole early block against the tail.
inline constexpr float kReverbEarlyGain = 0.4f;
// Per-tap decay factor and channel weights (tap t: t % 3 == 1 -> both sides
// at 0.5, even -> left, odd -> right).
inline constexpr float kReverbEarlyTapDecay = 0.88f;
// Left/right weight of early tap t (see above).
inline void reverbEarlyTapWeights(int t, float& left, float& right) noexcept {
    left = 0.0f;
    right = 0.0f;
    if ((t % 3) == 1) {
        left = 0.5f;
        right = 0.5f;
    } else if ((t & 1) == 0) {
        left = 1.0f;
    } else {
        right = 1.0f;
    }
}
// RT60 in seconds for a size in 0..1 (clamped).
float reverbRt60Seconds(float size) noexcept;

// Algorithmic stereo reverb: a mono pre-delay feeds four series diffusion
// allpasses and an 8-line feedback delay network (Householder mixing, per-line
// damping, slowly modulated line lengths so the tail cannot ring metallically
// like a fixed-comb reverb does). Scene fields are additive: a missing key
// loads as the default below.
struct ReverbEffect {
    std::uint32_t id = 0;
    bool bypassed = false;
    float size = 0.5f;        // 0..1, longer tail as it rises
    float damping = 0.5f;     // 0..1, darker tail as it rises
    float preDelayMs = 10.0f; // 0..kReverbMaxPreDelayMs
    float width = 1.0f;       // 0 = mono wet, 1 = full stereo
    float mix = 0.25f;        // 0 = dry, 1 = wet only
    bool operator==(const ReverbEffect&) const = default;
};

ReverbEffect makeDefaultReverbEffect(std::uint32_t id = 1);
std::vector<ReverbEffect> defaultReverbEffects();
// The reverb never delays the dry path, so it reports no latency (0 also
// while bypassed). One rule for every latency caller.
int reverbLatencySamples(const ReverbEffect& effect, double sampleRate) noexcept;

class ReverbProcessor {
public:
    static constexpr int kLines = 8;
    static constexpr int kDiffusers = 4;
    static constexpr int kEarlyTaps = kReverbEarlyTapCount;

    // Allocates every delay line for this rate. Not real-time safe;
    // process() never allocates.
    void prepare(double sampleRate);
    void setEffect(const ReverbEffect& effect);
    // In place; a bypassed reverb returns without touching the buffers.
    void process(float* left, float* right, int frames) noexcept;
    void reset() noexcept;

private:
    struct Line {
        std::vector<float> buffer;
        int write = 0;
        int baseLength = 0;
        float lowpass = 0.0f;
        float phase = 0.0f;
        float phaseStep = 0.0f;
    };
    struct Allpass {
        std::vector<float> buffer;
        int index = 0;
    };

    double sampleRate_ = 48000.0;
    ReverbEffect effect_;
    Line lines_[kLines];
    Allpass diffusers_[kDiffusers];
    Allpass loopAllpass_[kLines];
    float modDepth_ = 0.0f;
    float dampScale_[kLines] = {};
    float earlyLp_[2] = {};
    std::vector<float> preDelay_;
    int preCapacity_ = 0;
    int preWrite_ = 0;
    fx::Smoother rt60_;
    fx::Smoother damping_;
    fx::Smoother width_;
    fx::Smoother mix_;
    fx::Smoother preDelaySamples_;
    bool wasBypassed_ = false;
};

} // namespace pluginrack
