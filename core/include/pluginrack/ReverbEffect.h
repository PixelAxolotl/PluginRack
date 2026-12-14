#pragma once

#include <cstdint>
#include <vector>

#include "pluginrack/FxCommon.h"

namespace pluginrack {

inline constexpr float kReverbMaxPreDelayMs = 200.0f;

// Small algorithmic stereo reverb (Freeverb topology: eight damped parallel
// comb filters into four series allpasses per channel, right channel spread
// by a fixed offset). Scene fields are additive: a missing key loads as the
// default below.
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
    static constexpr int kCombs = 8;
    static constexpr int kAllpasses = 4;

    // Allocates every delay line for this rate. Not real-time safe;
    // process() never allocates.
    void prepare(double sampleRate);
    void setEffect(const ReverbEffect& effect);
    // In place; a bypassed reverb returns without touching the buffers.
    void process(float* left, float* right, int frames) noexcept;
    void reset() noexcept;

private:
    struct Comb {
        std::vector<float> buffer;
        int index = 0;
        float store = 0.0f;
    };
    struct Allpass {
        std::vector<float> buffer;
        int index = 0;
    };

    double sampleRate_ = 48000.0;
    ReverbEffect effect_;
    Comb combL_[kCombs];
    Comb combR_[kCombs];
    Allpass allpassL_[kAllpasses];
    Allpass allpassR_[kAllpasses];
    std::vector<float> preDelay_;
    int preCapacity_ = 0;
    int preWrite_ = 0;
    fx::Smoother feedback_;
    fx::Smoother damping_;
    fx::Smoother width_;
    fx::Smoother mix_;
    fx::Smoother preDelaySamples_;
    bool wasBypassed_ = false;
};

} // namespace pluginrack
