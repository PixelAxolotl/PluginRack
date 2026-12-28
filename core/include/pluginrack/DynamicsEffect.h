#pragma once

#include <cstdint>
#include <vector>

#include "pluginrack/DspMath.h"

namespace pluginrack {

enum class DynamicsEffectType { Compressor, Gate };

// Editor and validator ranges for the gate/compressor depth controls. One
// home so the window, the validator and the tests cannot drift apart.
inline constexpr float kDynamicsMinHoldMs = 0.0f;
inline constexpr float kDynamicsMaxHoldMs = 2000.0f;
inline constexpr float kDynamicsMinHysteresisDb = 0.0f;
inline constexpr float kDynamicsMaxHysteresisDb = 24.0f;
inline constexpr float kDynamicsMinSidechainHz = 0.0f;
inline constexpr float kDynamicsMaxSidechainHz = 1000.0f;
inline constexpr float kDynamicsMinMixPercent = 0.0f;
inline constexpr float kDynamicsMaxMixPercent = 100.0f;

struct DynamicsEffect {
    std::uint32_t id = 0;
    DynamicsEffectType type = DynamicsEffectType::Compressor;
    bool bypassed = false;
    float thresholdDb = -18.0f;
    float ratio = 4.0f;
    float attackMs = 10.0f;
    float releaseMs = 100.0f;
    float makeupDb = 0.0f;
    float inputGainDb = 0.0f;
    float kneeDb = 0.0f;
    // Gate depth (schema 14). holdMs keeps the gate open after the detector
    // falls below the open threshold, hysteresisDb lowers the level at which
    // it closes again, and sidechainHz high-passes the detector only
    // (0 disables the filter). All defaults reproduce the pre-v14 gate.
    float holdMs = 0.0f;
    float hysteresisDb = 0.0f;
    float sidechainHz = 0.0f;
    // Compressor detector and blend (schema 14). rmsDetector false keeps the
    // linked peak detector; mixPercent 100 is the fully processed signal and
    // 0 the untouched dry input.
    bool rmsDetector = false;
    float mixPercent = 100.0f;

    bool operator==(const DynamicsEffect&) const = default;
};

std::vector<DynamicsEffect> defaultDynamicsEffects();

class DynamicsProcessor {
public:
    void prepare(double sampleRate);
    void setEffect(const DynamicsEffect& effect);
    void process(float* left, float* right, int frames) noexcept;
    void reset() noexcept;

private:
    // Samples handled in one go.
    static constexpr int kRun = 64;
    // The gate's threshold with its knee.
    struct Corner {
        float db = 0.0f;
        float low = 0.0f; // where the knee starts and ends, as gains
        float high = 0.0f;
    };
    // What the settings come down to, see rebuild().
    struct Law {
        float inputGain = 1.0f;
        float makeup = 1.0f;
        float wet = 1.0f; // times the gain, plus this much of the input
        float dry = 0.0f;
        float fade = 0.0f; // per sample, see leadOver()
        float attack = 1.0f; // of the detector
        float release = 1.0f;
        float rmsAveraging = 1.0f;
        float rising = 1.0f; // of the gain
        float falling = 1.0f;
        // Compressor, levels in octaves: one is 6.02 dB, and the logarithm to
        // base 2 is the cheap one.
        float kneeStart = 0.0f;
        float knee = 0.0f;
        float slope = 0.0f; // octaves of gain per octave over the threshold
        float untouchedBelow = 0.0f; // the detector's value where the knee starts
        // Gate.
        float opensAt = 0.0f;
        float closedGain = 1.0f;
        Corner closed;
        Corner open; // lower than `closed` by the hysteresis
        int holdSamples = 0;
        bool depth = false; // hold or hysteresis are in use
        bool sidechain = false;
        dsp::Biquad sidechainFilter;
    };
    double sampleRate_ = 48000.0;
    DynamicsEffect effect_;
    Law law_;
    bool changed_ = false;
    float total_ = 1.0f;  // what the last sample was multiplied with
    float before_ = 1.0f; // the same, at the last change of a setting
    float offset_ = 0.0f; // what is left of the difference to it
    float envelope_ = 0.0f;
    // Detector power for the RMS mode; unused (and untouched) by the peak path.
    float envelopeSquared_ = 0.0f;
    float gain_ = 1.0f;
    // Gate hold/hysteresis state. Both stay inert unless the effect asks for
    // them, so a default gate runs the pre-v14 gain law unchanged.
    bool gateOpen_ = false;
    int gateHoldRemaining_ = 0;
    // Detector-only high-pass for sidechainHz (audio is never filtered).
    float sidechainL1_ = 0.0f;
    float sidechainL2_ = 0.0f;
    float sidechainR1_ = 0.0f;
    float sidechainR2_ = 0.0f;

    void rebuild() noexcept;
    void processRun(float* left, float* right, int frames) noexcept;
    void work(const float* left, const float* right, float* gain, int frames) noexcept;
    void leadOver(float* gain, int frames) noexcept;
    void compressorGain(const float* level, float* gain, int frames) noexcept;
    void gateGain(const float* level, float* gain, int frames) noexcept;
};

} // namespace pluginrack
