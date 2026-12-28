#include "pluginrack/DeEsserEffect.h"

#include <algorithm>
#include <cmath>
#include <type_traits>

namespace pluginrack {

using dsp::Pair;

namespace {

// The sibilance band lives inside the de-esser's own domain so a sweep cannot
// push the filter onto the vocal body or past Nyquist.
constexpr double kMinBandHz = 100.0;
constexpr double kMaxBandHz = 16000.0;

// A non-finite setting would reach clampQ() (which passes NaN straight
// through) and make the band coefficients NaN, latching s1/s2 for good.
bool paramsFinite(const DeEsserEffect& effect) noexcept {
    return std::isfinite(effect.freqHz) && std::isfinite(effect.q)
        && std::isfinite(effect.thresholdDb) && std::isfinite(effect.rangeDb)
        && std::isfinite(effect.attackMs) && std::isfinite(effect.releaseMs);
}

} // namespace

DeEsserEffect makeDefaultDeEsserEffect(std::uint32_t id) {
    DeEsserEffect effect;
    effect.id = id;
    return effect;
}

std::vector<DeEsserEffect> defaultDeEsserEffects() { return {makeDefaultDeEsserEffect(1)}; }

// Reference curve (UI, tests, and the editor's graph). DeEsserProcessor::
// process() evaluates the same law in the gain domain so a sample needs no
// transcendental; any change here must be mirrored there.
float deEsserStaticGainDb(float levelDb, const DeEsserEffect& effect) {
    if (effect.bypassed) return 0.0f;
    const float over = levelDb - effect.thresholdDb;
    if (over <= 0.0f) return 0.0f;
    return -std::min(effect.rangeDb, over);
}

float deEsserBandLevelDb(const float* left, const float* right, int frames,
                         const DeEsserEffect& effect, double sampleRateHz,
                         float& stateS1L, float& stateS2L, float& stateS1R, float& stateS2R) {
    if (left == nullptr || right == nullptr || frames <= 0) return -100.0f;
    if (effect.mode == DeEsserMode::Wideband) {
        float peak = 0.0f;
        for (int i = 0; i < frames; ++i)
            peak = std::max({peak, std::fabs(left[i]), std::fabs(right[i])});
        return dsp::gainToDb(peak);
    }
    const auto band = deEsserBandCoefficients(effect, sampleRateHz);
    float peak = 0.0f;
    for (int i = 0; i < frames; ++i) {
        const float bandL = dsp::applyBiquadSample(left[i], band, stateS1L, stateS2L);
        const float bandR = dsp::applyBiquadSample(right[i], band, stateS1R, stateS2R);
        peak = std::max({peak, std::fabs(bandL), std::fabs(bandR)});
    }
    return dsp::gainToDb(peak);
}

dsp::Biquad deEsserBandCoefficients(const DeEsserEffect& effect, double sampleRateHz) noexcept {
    if (!std::isfinite(effect.freqHz) || !std::isfinite(effect.q)) return dsp::Biquad{};
    return dsp::bandPass(effect.freqHz, sampleRateHz > 0.0 ? sampleRateHz : 48000.0,
                         effect.q, kMinBandHz, kMaxBandHz);
}

void DeEsserProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    rebuild();
    reset();
}

void DeEsserProcessor::setEffect(const DeEsserEffect& effect) {
    effect_ = effect;
    rebuild();
}

void DeEsserProcessor::reset() noexcept {
    envelope_ = 0.0f; gain_ = 1.0f; reductionDb_ = 0.0f;
    s1L_ = s2L_ = s1R_ = s2R_ = 0.0f;
}

void DeEsserProcessor::rebuild() {
    // True band-pass, NOT a bell boost: the band contains only the sibilance
    // region, so (in - band) + band*gain leaves out-of-band bit-identical.
    // Non-finite settings never reach here in process() either, so leave the
    // previous coefficients in place instead of inventing a 6 kHz band.
    if (!paramsFinite(effect_)) return;
    band_ = deEsserBandCoefficients(effect_, sampleRate_);
}

void DeEsserProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed) return;
    // Non-finite settings pass audio through untouched instead of latching
    // the envelope/gain (matches how EqEngine::rebuild skips a bad band).
    if (!paramsFinite(effect_)) return;
    const float attack = dsp::smoothingCoeff(sampleRate_, effect_.attackMs);
    const float release = dsp::smoothingCoeff(sampleRate_, effect_.releaseMs);
    const bool split = effect_.mode == DeEsserMode::Split;
    // Same curve as deEsserStaticGainDb, evaluated in the gain domain:
    // that helper returns -min(rangeDb, levelDb - thresholdDb) above the
    // threshold, and dbToGain(-x) is 10^(-x/20), so the reduction is
    //   max(10^(-rangeDb/20), 10^((thresholdDb - levelDb)/20))
    // = max(minGain, thresholdGain / envelope) with levelDb from gainToDb.
    // No log10/pow per sample; rangeDb is used unclamped exactly like the
    // helper (the validator allows up to 36 dB, and negative values must
    // still boost the way the old formula did).
    const float thresholdGain = dsp::dbToGain(effect_.thresholdDb);
    const float minGain = dsp::dbToGain(-effect_.rangeDb);
    // Everything that changes per sample is in locals, and nothing below jumps:
    // the band, the level and the gain each wait for their own last value only.
    const Pair b0 = Pair::both(band_.b0);
    const Pair b1 = Pair::both(band_.b1);
    const Pair b2 = Pair::both(band_.b2);
    const Pair a1 = Pair::both(band_.a1);
    const Pair a2 = Pair::both(band_.a2);
    Pair s1 = Pair::of(s1L_, s1R_);
    Pair s2 = Pair::of(s2L_, s2R_);
    float envelope = envelope_;
    float gain = gain_;
    // Sanitize at the door: one non-finite sample used to poison the envelope
    // and gain forever (and stay in the split forever).
    dsp::copyFinite(left, left, frames);
    dsp::copyFinite(right, right, frames);
    const auto run = [&](auto isSplit) {
        for (int i = 0; i < frames; ++i) {
            const Pair in = Pair::of(left[i], right[i]);
            // The detector reads the band it reduces; both splits read the
            // untouched input so the two branches stay comparable.
            Pair band = in;
            if constexpr (isSplit) {
                band = b0 * in + s1;
                s1 = b1 * in - a1 * band + s2;
                s2 = b2 * in - a2 * band;
            }
            const float level = band.peak();
            envelope += (level - envelope) * dsp::whereLess(envelope, level, attack, release);
            const float reduced = dsp::whereLess(minGain, thresholdGain / envelope, thresholdGain / envelope, minGain);
            const float target = dsp::whereLess(thresholdGain, envelope, reduced, 1.0f);
            gain += (target - gain) * dsp::whereLess(target, gain, attack, release);
            Pair out = band * Pair::both(gain);
            if constexpr (isSplit) out = in - band + out;
            left[i] = out.left();
            right[i] = out.right();
        }
    };
    if (split) run(std::true_type{});
    else run(std::false_type{});
    s1L_ = s1.left();
    s1R_ = s1.right();
    s2L_ = s2.left();
    s2R_ = s2.right();
    envelope_ = envelope;
    gain_ = gain;
    for (float* state : {&s1L_, &s1R_, &s2L_, &s2R_, &envelope_, &gain_}) dsp::flushState(*state);
    // Meter only: the per-sample write could only ever leave the value of the
    // last frame, so evaluate it once here with the original dB-domain helper.
    reductionDb_ = -deEsserStaticGainDb(dsp::gainToDb(envelope_), effect_);
    if (!std::isfinite(reductionDb_)) reductionDb_ = 0.0f;
}

} // namespace pluginrack
