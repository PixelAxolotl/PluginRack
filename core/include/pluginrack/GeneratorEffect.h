#pragma once

#include <cstdint>
#include <vector>

namespace pluginrack {

enum class GeneratorWaveform { Sine, PinkNoise, WhiteNoise, LogSweep };

// Test-tone generator chain item. Level is in dBFS: the peak amplitude of a
// sine or sweep, the RMS of white or pink noise. Both channels carry the same
// signal. The output is a pure function of (effect, sample index since
// reset), so live and offline renders match for any block size.
struct GeneratorEffect {
    std::uint32_t id = 0;
    // Bypassed: the item is transparent and the generator is not running.
    bool bypassed = false;
    // Muted: the generator is silent but still advances. Combined with
    // addToSignal == false this silences the strip at the item's position.
    bool muted = false;
    GeneratorWaveform waveform = GeneratorWaveform::Sine;
    float levelDb = -20.0f;
    float frequencyHz = 1000.0f;
    // Log sweep range and period; the sweep loops.
    float sweepStartHz = 20.0f;
    float sweepEndHz = 20000.0f;
    float sweepSeconds = 10.0f;
    // false: the generator replaces the signal; true: it is added to it.
    bool addToSignal = false;
    // Noise seed; the same seed always yields the same noise.
    std::uint32_t seed = 1;
    bool operator==(const GeneratorEffect&) const = default;
};

inline constexpr float kGeneratorMinLevelDb = -96.0f;
inline constexpr float kGeneratorMaxLevelDb = 0.0f;
inline constexpr float kGeneratorMinHz = 20.0f;
inline constexpr float kGeneratorMaxHz = 20000.0f;
inline constexpr float kGeneratorMinSweepSeconds = 1.0f;
inline constexpr float kGeneratorMaxSweepSeconds = 60.0f;

GeneratorEffect makeDefaultGeneratorEffect(std::uint32_t id = 1);
// True when every field is finite and inside its documented range and the
// sweep start is below its end.
bool isGeneratorEffectValid(const GeneratorEffect& effect) noexcept;

class GeneratorProcessor {
public:
    void prepare(double sampleRate);
    // Parameter changes keep the running phase/noise state; the waveform,
    // seed or sweep range changing restarts the generator.
    void setEffect(const GeneratorEffect& effect);
    void process(float* left, float* right, int frames) noexcept;
    void reset() noexcept;

private:
    double sampleRate_ = 48000.0;
    GeneratorEffect effect_;
    bool configured_ = false;
    double phase_ = 0.0;      // cycles, [0,1)
    double sweepHz_ = 20.0;
    double sweepRatio_ = 1.0; // per-sample frequency multiplier
    double sweepEndHz_ = 20000.0;
    std::uint32_t rng_ = 1;
    double pink_[7] = {};
    float gain_ = 0.0f;       // smoothed linear gain
    bool gainValid_ = false;
    void applyConfig();
    float targetGain() const noexcept;
    float nextSample(float gain) noexcept;
};

} // namespace pluginrack
