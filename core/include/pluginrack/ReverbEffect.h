#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "pluginrack/FxCommon.h"

namespace pluginrack {

inline constexpr float kReverbMaxPreDelayMs = 200.0f;
// Decay time at size = 0 and size = 1; size maps between them exponentially.
inline constexpr float kReverbMinRt60 = 0.25f;
inline constexpr float kReverbMaxRt60 = 6.0f;
// Early reflections: 16 taps (ms after the pre-delayed input) fed from the
// mono pre-delay ring. The editor draws the same table the DSP reads.
inline constexpr int kReverbEarlyTapCount = 16;
inline constexpr float kReverbEarlyTapMs[kReverbEarlyTapCount] = {
    3.1f, 5.3f, 7.9f, 10.7f, 13.3f, 16.3f, 19.7f, 23.3f, 27.1f, 31.3f, 35.9f, 40.7f, 45.9f, 51.7f, 57.3f, 63.1f};
// Tap t is scaled by 0.93^t and alternates sign; kReverbEarlyGain is the
// level of the whole early block against the tail.
inline constexpr float kReverbEarlyGain = 0.3f;
// Per-tap decay factor and channel weights (even taps favour the left side,
// odd taps the right).
inline constexpr float kReverbEarlyTapDecay = 0.93f;
// Left/right weight of early tap t (see above).
inline void reverbEarlyTapWeights(int t, float& left, float& right) noexcept {
    // Every tap reaches both sides (the near side at full level) so the
    // build-up is even on each channel.
    const bool leftSide = (t & 1) == 0;
    left = leftSide ? 1.0f : 0.4f;
    right = leftSide ? 0.4f : 1.0f;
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
    // The audio is worked on in runs. No delay in the network is shorter than a
    // run, so nothing a run reads is written by the same run and each step can
    // take the whole run at once, four samples at a time.
    static constexpr int kRun = 32;
    static constexpr int kPadded = kRun + dsp::Quad::kSize; // room for a last group

    struct Ring {
        std::vector<float> data;
        int write = 0;

        void resize(int samples) { data.assign(static_cast<std::size_t>(samples), 0.0f); }
        int size() const noexcept { return static_cast<int>(data.size()); }
        void clear() noexcept { std::fill(data.begin(), data.end(), 0.0f); }
        void put(const float* from, int count) noexcept;
        const float* get(int back, int count, float* scratch) const noexcept;
    };
    struct Line {
        Ring ring;
        int baseLength = 0;
        // Length on top of the shortest one, and loop gain: both move in a
        // straight line from here to their aim over an interval.
        float mod = 0.0f, modStep = 0.0f, modAim = 0.0f;
        float gain = 0.0f, gainStep = 0.0f, gainAim = 0.0f;
        double phase = 0.0;
        double phaseStep = 0.0; // per interval
    };

    void clearAudio() noexcept;
    void startInterval() noexcept;
    void processRun(float* left, float* right, int count) noexcept;
    void readInput(int behind, int count, float delay, float* feed, float* earlyL,
                   float* earlyR) const noexcept;
    void readLine(const Line& line, const float* ramp, int count, float* out) const noexcept;
    static void diffuse(Ring& ring, float* x, int count, float feedback) noexcept;

    double sampleRate_ = 48000.0;
    ReverbEffect effect_;
    Line lines_[kLines];
    float lowpass_[kLines] = {};
    Ring diffusers_[kDiffusers];
    Ring loopAllpass_[kLines];
    float modDepth_ = 0.0f;
    int modReach_ = 0; // modDepth_ in whole samples
    float decayTime_ = 0.0f; // the gains aim for this RT60, 0 = none yet
    int runLimit_ = 0;
    int intervalLeft_ = 0;
    float dampScale_[kLines] = {};
    float earlyLp_[2] = {};
    float inputLp_[2] = {};
    Ring preDelay_;
    int earlyWhole_[kEarlyTaps] = {}; // offset of each early tap in samples
    float earlyPart_[kEarlyTaps] = {};
    float earlyGainL_[kEarlyTaps] = {};
    float earlyGainR_[kEarlyTaps] = {};
    fx::Smoother rt60_;
    fx::Smoother damping_;
    fx::Smoother width_;
    fx::Smoother mix_;
    fx::Smoother preDelaySamples_;
    bool wasBypassed_ = false;
};

} // namespace pluginrack
