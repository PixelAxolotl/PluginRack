#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "pluginrack/FxCommon.h"

namespace pluginrack {

enum class SaturationCurve { SoftClip = 0, Tube = 1, Tape = 2 };

inline constexpr float kSaturationMinDriveDb = 0.0f;
inline constexpr float kSaturationMaxDriveDb = 36.0f;
inline constexpr float kSaturationMinOutputDb = -24.0f;
inline constexpr float kSaturationMaxOutputDb = 12.0f;
// Group delay of one half-band stage's FIR, in samples at that stage's
// (higher) rate. The 2x path costs this many base-rate samples; 4x costs 1.5x.
inline constexpr int kSaturationHalfbandDelay = 32;

// Drive stage with three waveshaping curves, run oversampled to keep the
// harmonics it creates from folding back as aliasing. Scene fields are
// additive: a missing key loads as the default below.
struct SaturationEffect {
    std::uint32_t id = 0;
    bool bypassed = false;
    float driveDb = 6.0f;      // 0..36 dB of gain into the curve
    SaturationCurve curve = SaturationCurve::SoftClip;
    float tone = 0.0f;         // -1 darker .. +1 brighter (+/-6 dB tilt around 1 kHz)
    float mix = 1.0f;          // 0 = dry, 1 = wet only
    float outputDb = 0.0f;     // -24..+12 dB after the curve
    int oversampling = 2;      // 1 (off), 2 or 4
    bool operator==(const SaturationEffect&) const = default;
};

// The waveshaper itself (no drive, tone or mix), shared by the DSP and the
// editor's transfer-curve view so the two cannot drift apart.
float saturationShape(SaturationCurve curve, float x) noexcept;
SaturationEffect makeDefaultSaturationEffect(std::uint32_t id = 1);
std::vector<SaturationEffect> defaultSaturationEffects();
// An unsupported value falls back to 2x; 1, 2 and 4 pass through.
int saturationOversamplingOrDefault(int oversampling) noexcept;
// Latency in base-rate samples the oversampling filters add to a strip:
// 0 when bypassed or oversampling is off, 32 at 2x, 48 at 4x. Independent of
// the sample rate. The dry path of the mix is delayed by the same amount so
// the blend stays phase-coherent.
int saturationLatencySamples(const SaturationEffect& effect, double sampleRate) noexcept;

class SaturationProcessor {
public:
    // No allocation is needed (every buffer is fixed size); kept for symmetry
    // with the other processors and to cache rate-dependent coefficients.
    void prepare(double sampleRate);
    void setEffect(const SaturationEffect& effect);
    // In place; a bypassed saturator returns without touching its state.
    void process(float* left, float* right, int frames) noexcept;
    void reset() noexcept;

private:
    // The longest look back: the dry signal waits this long at 4x.
    static constexpr int kMemory = kSaturationHalfbandDelay * 3 / 2;
    // The last samples of a signal, for the filter that reads it next.
    using Memory = std::array<float, kMemory>;
    struct Channel {
        Memory input{};
        Memory doubled{};            // 4x: at twice the rate, before it doubles again
        Memory evenA{}, oddA{};      // on the way back from 2x, every other sample each
        Memory evenB{}, oddB{};      // on the way back from 4x
        float dcX = 0.0f;
        float dcY = 0.0f;
        float toneLow = 0.0f;
        float tapeLow = 0.0f;
    };

    void drive(Channel& channel, const float* in, const float* gain, float* out, int frames) const noexcept;
    template <bool tape>
    void finish(float* left, float* right, const float* dryLeft, const float* dryRight,
                int frames) noexcept;

    double sampleRate_ = 48000.0;
    SaturationEffect effect_;
    Channel channels_[2];
    float dcCoeff_ = 0.999f;
    float toneCoeff_ = 0.1f;
    float tapeCoeff_ = 0.9f;
    fx::Smoother drive_;
    fx::Smoother tone_;
    fx::Smoother mix_;
    fx::Smoother output_;
    bool wasBypassed_ = false;
};

} // namespace pluginrack
