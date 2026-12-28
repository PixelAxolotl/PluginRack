#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "pluginrack/DspMath.h"
#include "pluginrack/FxCommon.h"

namespace pluginrack {

// Editor/validator ranges for the multiband's Pro-MB controls. One home so the
// window, the validator and the tests cannot drift apart.
inline constexpr float kMultibandMinRangeDb = -36.0f;
inline constexpr float kMultibandMaxRangeDb = 36.0f;
inline constexpr float kMultibandMinLookaheadMs = 0.0f;
inline constexpr float kMultibandMaxLookaheadMs = 5.0f;
inline constexpr float kMultibandMinFreqHz = 20.0f;
inline constexpr float kMultibandMaxFreqHz = 20000.0f;
inline constexpr float kMultibandMinQ = 0.1f;
inline constexpr float kMultibandMaxQ = 18.0f;
inline constexpr float kMultibandMinHoldMs = 0.0f;
inline constexpr float kMultibandMaxHoldMs = 1000.0f;

// Each band is a dynamic-EQ band: a band-pass at `freqHz` / `q` whose gain the
// Range law moves only when the band's own level passes `thresholdDb`. There is
// no static EQ gain; the grey curve is the maximum change at `rangeDb` and the
// amber curve is the change actually applied right now.
//   rangeDb < 0 -> compress (attenuate above threshold, floor = rangeDb)
//   rangeDb > 0 -> expand   (boost below threshold, ceiling = rangeDb)
// This mirrors the de-esser, generalised to many bands.
struct MultibandBand {
    bool bypassed = false;
    bool soloed = false;
    bool enabled = true;
    float freqHz = 1000.0f;
    float q = 1.0f;
    float rangeDb = 0.0f;
    float thresholdDb = -18.0f;
    float attackMs = 10.0f;
    float releaseMs = 100.0f;
    float holdMs = 0.0f;
    float makeupDb = 0.0f;
    float kneeDb = 0.0f;
    bool operator==(const MultibandBand&) const = default;
};

struct MultibandEffect {
    std::uint32_t id = 0;
    bool bypassed = false;
    bool autoMakeup = false;
    // Global trims: input gain runs before the bands, output gain after the band
    // sum (before dry/wet), mixPercent blends the untouched input back in.
    float inputGainDb = 0.0f;
    float outputGainDb = 0.0f;
    float mixPercent = 100.0f;
    // Global lookahead in ms: the detector reads ahead of the delayed audio so
    // transients are caught. Adds exactly this much latency.
    float lookaheadMs = 0.0f;
    std::vector<MultibandBand> bands;
    bool operator==(const MultibandEffect&) const = default;
};

MultibandEffect makeDefaultMultibandEffect(std::uint32_t id = 1);
std::vector<MultibandEffect> defaultMultibandEffects();

// Reference curve (UI, tests, and the editor's graph): the gain change in dB as
// a function of the input level. The render path in MultibandProcessor::process()
// evaluates the same law in the gain domain so a sample needs at most one pow;
// any change here must be mirrored there.
float multibandStaticGainDb(float levelDb, const MultibandBand& band);

// The one filter the processor, the level meter and the drawn curve all run: a
// constant-0-dB band-pass at the band's frequency and Q. A non-finite
// frequency or Q returns the identity biquad.
dsp::Biquad multibandBandCoefficients(const MultibandBand& band, double sampleRateHz) noexcept;

// Linear magnitude of the band-pass at `freqHz`: the shape the render path
// scales by the band's current gain.
float multibandBandMagnitude(const MultibandBand& band, float freqHz, double sampleRateHz) noexcept;

// Algorithmic delay the processor adds: the lookahead, or 0 while bypassed (the
// processor skips its delay line then). Mirrors limiterLatencySamples gating.
int multibandLatencySamples(const MultibandEffect& effect, double sampleRateHz) noexcept;

class MultibandProcessor {
public:
    // Reserve every buffer the render path needs; call from the message thread.
    void prepare(double sampleRate, int maxBlockFrames = 0);
    void setEffect(const MultibandEffect& effect);
    void process(float* left, float* right, int frames) noexcept;
    void reset() noexcept;
    const std::vector<float>& gainReductionDb() const noexcept { return reductions_; }
    float autoMakeupDb() const noexcept { return autoMakeupDb_; }

private:
    // Samples handled in one go.
    static constexpr int kRun = 256;
    static constexpr int kLanes = dsp::Quad::kSize;
    struct Stereo { float left[kRun]; float right[kRun]; };
    // One value per band, or both sides of two bands: left, right, left, right.
    using Lanes = std::array<float, kLanes>;
    using Sides = std::array<Lanes, 2>;
    struct Filters { Sides s1{}, s2{}; };
    // Four bands side by side: every step is the same for all of them, so one
    // operation does it. A lane without a band, or with one that is switched
    // off, is all zeros and changes nothing.
    struct Group {
        // From the settings, see rebuild(). Levels and ranges are gains, not dB.
        Sides b0{}, b1{}, b2{}, a1{}, a2{};
        Lanes threshold{}, lowest{}, highest{}, attack{}, release{};
        Lanes direction{};       // 1: it compresses, -1: it expands
        Lanes hold{};            // in samples
        // The gain times `scale` plus `offset` is how much of the band is added.
        // They get to where the settings want them within a run.
        Lanes scale{}, offset{};
        Lanes scaleTarget{}, offsetTarget{};
        // On the audio the bands change, and the same filters on what the
        // detectors hear. That is not the same thing with look-ahead only.
        Filters audio;
        Filters heard;
        Lanes level{};
        Lanes gain{1.0f, 1.0f, 1.0f, 1.0f};
        // After the level leaves the active region the gain stays put for this
        // many samples before the release can move it.
        Lanes holdRemaining{};
        Lanes reductionSum{};

        void clear(std::size_t lane) noexcept;
    };

    double sampleRate_ = 48000.0;
    MultibandEffect effect_;
    fx::Smoother input_;
    fx::Smoother output_;
    fx::Smoother mix_;
    std::vector<Group> groups_;
    std::vector<float> reductions_;
    // One shared stereo input delay for the lookahead; read-before-write gives
    // exactly lookaheadSamples_ of latency. Holds the raw (pre input-gain)
    // input so the dry/wet blend can delay the dry path by the same amount.
    std::vector<float> delayL_;
    std::vector<float> delayR_;
    int delayPos_ = 0;
    int lookaheadSamples_ = 0;
    std::vector<float> dryL_;
    std::vector<float> dryR_;
    float autoMakeupDb_ = 0.0f;
    int activeSolo_ = -1;
    // Switching a band or the solo fades over to the new settings. Where the
    // way there stands: what is left of it, and how much of the whole signal is
    // still in, which solo takes away.
    int fadeLength_ = 1;
    int fadeLeft_ = 0;
    float whole_ = 1.0f;
    bool played_ = false;
    bool prepared_ = false;
    void rebuild();
    void reserveScratch(int frames);
    void processChunk(float* left, float* right, int frames) noexcept;
    template <bool lookahead, bool holding>
    static void run(Group& group, const Stereo& audio, const Stereo& heard, float* left, float* right,
                    int frames, float way) noexcept;
};

} // namespace pluginrack
