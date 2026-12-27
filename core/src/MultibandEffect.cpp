#include "pluginrack/MultibandEffect.h"

#include <algorithm>
#include <cmath>

namespace {
// Sized when prepare() is called without a block size (tests). process() then
// splits any larger block into chunks of at most this many frames, so the
// audio thread never has to allocate.
constexpr int kDefaultScratchFrames = 4096;
// Gains multiplied together before the meter takes one logarithm. A band gain
// stays within the +-36 dB range, so 32 of them stay far inside a double.
constexpr int kMeterGroupFrames = 32;
} // namespace

namespace pluginrack {

MultibandEffect makeDefaultMultibandEffect(std::uint32_t id) {
    MultibandEffect effect;
    effect.id = id;
    effect.bands.resize(4);
    const float centers[4] = {100.0f, 500.0f, 2000.0f, 8000.0f};
    for (std::size_t i = 0; i < effect.bands.size(); ++i) {
        effect.bands[i].freqHz = centers[i];
        effect.bands[i].q = 1.0f;
    }
    return effect;
}

std::vector<MultibandEffect> defaultMultibandEffects() { return {makeDefaultMultibandEffect(1)}; }

// Reference curve (UI, tests, and the editor's graph). The render path in
// MultibandProcessor::process() evaluates the same law in the gain domain so
// a sample needs at most one pow; any change here must be mirrored there.
//
// Continuous like the de-esser: the reduction grows 1:1 with how far the band
// is past the threshold, capped at |rangeDb|. A knee of 0 is NOT an on/off
// switch — crossing the threshold by 2 dB reduces 2 dB, not the whole range.
float multibandStaticGainDb(float levelDb, const MultibandBand& band) {
    if (band.bypassed || !band.enabled || band.rangeDb == 0.0f) return 0.0f;
    const float range = std::clamp(band.rangeDb, kMultibandMinRangeDb, kMultibandMaxRangeDb);
    const float distance = levelDb - band.thresholdDb;
    if (range < 0.0f) {
        // Compression: track the excess above the threshold, capped at range.
        if (distance <= 0.0f) return 0.0f;
        return -std::min(-range, distance);
    }
    // Upward expansion: track the deficit below the threshold, capped at range.
    if (distance >= 0.0f) return 0.0f;
    return std::min(range, -distance);
}

dsp::Biquad multibandBandCoefficients(const MultibandBand& band, double sampleRateHz) noexcept {
    if (!std::isfinite(band.freqHz) || !std::isfinite(band.q)) return dsp::Biquad{};
    return dsp::bandPass(band.freqHz, sampleRateHz > 0.0 ? sampleRateHz : 48000.0,
                         band.q, kMultibandMinFreqHz, kMultibandMaxFreqHz);
}

float multibandBandMagnitude(const MultibandBand& band, float freqHz, double sampleRateHz) noexcept {
    const auto coeff = multibandBandCoefficients(band, sampleRateHz);
    return dsp::biquadMagnitude(coeff, freqHz, sampleRateHz > 0.0 ? sampleRateHz : 48000.0);
}

int multibandLatencySamples(const MultibandEffect& effect, double sampleRateHz) noexcept {
    if (effect.bypassed || !(effect.lookaheadMs > 0.0f) || !std::isfinite(effect.lookaheadMs)
        || !(sampleRateHz > 0.0)) {
        return 0;
    }
    const float bounded = std::clamp(effect.lookaheadMs, kMultibandMinLookaheadMs,
                                     kMultibandMaxLookaheadMs);
    return static_cast<int>(std::lround(static_cast<double>(bounded) * 0.001 * sampleRateHz));
}

void MultibandProcessor::prepare(double sampleRate, int maxBlockFrames) {
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    rebuild();
    // Always leave the scratch sized: process() splits larger blocks into
    // chunks it can hold rather than allocating on the audio thread.
    reserveScratch(maxBlockFrames > 0 ? maxBlockFrames : kDefaultScratchFrames);
    reset();
}

void MultibandProcessor::setEffect(const MultibandEffect& effect) {
    const bool waking = effect_.bypassed && !effect.bypassed;
    effect_ = effect;
    rebuild();
    // Bypass stops the look-ahead line and the filters. What they hold is as
    // old as the bypass, so start clean instead of playing it back.
    if (waking) reset();
}

void MultibandProcessor::reset() noexcept {
    for (auto& st : bandStates_) st = {};
    for (auto& st : detectStates_) st = {};
    for (auto& env : envelopes_) env = {};
    for (auto& hold : holdRemaining_) hold = 0;
    std::fill(delayL_.begin(), delayL_.end(), 0.0f);
    std::fill(delayR_.begin(), delayR_.end(), 0.0f);
    delayPos_ = 0;
    autoMakeupDb_ = 0.0f;
    reductions_.assign(envelopes_.size(), 0.0f);
}

void MultibandProcessor::rebuild() {
    const int bands = static_cast<int>(effect_.bands.size());
    if (bands <= 0) { prepared_ = false; return; }
    activeSolo_ = -1;
    for (int i = 0; i < bands; ++i) {
        const auto& b = effect_.bands[static_cast<std::size_t>(i)];
        if (b.soloed && b.enabled && !b.bypassed && activeSolo_ < 0) activeSolo_ = i;
    }
    // Parameter edits (range, threshold, attack, release, makeup) call
    // setEffect on every tick. Rebuild the coefficients in place but keep the
    // filter/envelope state while the band count is unchanged, so moving a
    // knob does not zero the filters and click the audio.
    const std::size_t count = static_cast<std::size_t>(bands);
    bandCoeffs_.resize(count, {});
    for (int i = 0; i < bands; ++i) {
        bandCoeffs_[static_cast<std::size_t>(i)] =
            multibandBandCoefficients(effect_.bands[static_cast<std::size_t>(i)], sampleRate_);
    }
    if (bandStates_.size() != count) bandStates_.resize(count, {});
    if (detectStates_.size() != count) detectStates_.resize(count, {});
    if (envelopes_.size() != count) envelopes_.resize(count, {});
    if (holdRemaining_.size() != count) holdRemaining_.assign(count, 0);
    if (reductions_.size() != count) reductions_.assign(count, 0.0f);
    thresholdGain_.resize(count, 0.0f);
    attackCoef_.resize(count, 0.0f);
    releaseCoef_.resize(count, 0.0f);
    makeupGain_.resize(count, 0.0f);
    rangeClamped_.resize(count, 0.0f);
    rangeGain_.resize(count, 0.0f);
    grSum_.resize(count, 0.0f);
    grProduct_.resize(count, 1.0);
    holdSamples_.resize(count, 0);

    const int lookahead = (std::isfinite(effect_.lookaheadMs) && effect_.lookaheadMs > 0.0f)
        ? static_cast<int>(std::lround(static_cast<double>(std::clamp(
              effect_.lookaheadMs, kMultibandMinLookaheadMs, kMultibandMaxLookaheadMs))
            * 0.001 * sampleRate_))
        : 0;
    if (lookahead != lookaheadSamples_) {
        lookaheadSamples_ = lookahead;
        delayL_.assign(static_cast<std::size_t>(lookaheadSamples_), 0.0f);
        delayR_.assign(static_cast<std::size_t>(lookaheadSamples_), 0.0f);
        delayPos_ = 0;
    }
    prepared_ = true;
}

void MultibandProcessor::reserveScratch(int frames) {
    if (frames <= 0) return;
    const std::size_t n = std::max(static_cast<std::size_t>(frames), dryL_.size());
    if (dryL_.size() >= n) return;
    dryL_.assign(n, 0.0f); dryR_.assign(n, 0.0f);
}

void MultibandProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed) return;
    // Never allocate on the audio thread: split a block larger than the
    // prepared scratch into chunks it can already hold.
    const int chunkFrames = static_cast<int>(dryL_.size());
    if (chunkFrames <= 0) return;
    for (int offset = 0; offset < frames; offset += chunkFrames) {
        processChunk(left + offset, right + offset, std::min(frames - offset, chunkFrames));
    }
}

void MultibandProcessor::processChunk(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed) return;
    const int bands = static_cast<int>(effect_.bands.size());
    if (bands <= 0) return;
    // setEffect()/prepare() rebuild off the audio thread; a mismatch here is a
    // programming error, so fail closed rather than allocating.
    if (!prepared_ || static_cast<int>(bandCoeffs_.size()) != bands) return;

    // Sanitize at the door. The dry copy is written from the delay line inside
    // the sample loop so lookahead delays the dry path by the same amount as
    // the wet path (otherwise the blend comb-filters).
    for (int i = 0; i < frames; ++i) {
        if (!std::isfinite(left[i])) left[i] = 0.0f;
        if (!std::isfinite(right[i])) right[i] = 0.0f;
    }

    const float inputGain = dsp::dbToGain(effect_.inputGainDb);
    const bool useLookahead = lookaheadSamples_ > 0;
    const bool anySolo = activeSolo_ >= 0;

    // Per-band constants live in members sized by rebuild(): nothing here
    // allocates on the audio thread.
    std::fill(grSum_.begin(), grSum_.end(), 0.0f);
    std::fill(grProduct_.begin(), grProduct_.end(), 1.0);
    // The meter averages the reduction in dB. A sum of logarithms is the
    // logarithm of the product, so one log10 covers a whole group.
    const auto flushMeter = [this, bands]() noexcept {
        for (int b = 0; b < bands; ++b) {
            const std::size_t ub = static_cast<std::size_t>(b);
            grSum_[ub] += static_cast<float>(-20.0 * std::log10(grProduct_[ub]));
            grProduct_[ub] = 1.0;
        }
    };
    for (int b = 0; b < bands; ++b) {
        const auto& band = effect_.bands[static_cast<std::size_t>(b)];
        const std::size_t ub = static_cast<std::size_t>(b);
        const float range = std::isfinite(band.rangeDb)
            ? std::clamp(band.rangeDb, kMultibandMinRangeDb, kMultibandMaxRangeDb) : 0.0f;
        rangeClamped_[ub] = range;
        // The detector works in linear gain, so the range belongs there too:
        // threshold/level is exactly 10^(over/20) and the dB clamp below is a
        // clamp between this bound and unity.
        rangeGain_[ub] = dsp::dbToGain(range);
        thresholdGain_[ub] = dsp::dbToGain(band.thresholdDb);
        attackCoef_[ub] = dsp::smoothingCoeff(sampleRate_, band.attackMs);
        releaseCoef_[ub] = dsp::smoothingCoeff(sampleRate_, std::max(band.releaseMs, 10.0f));
        holdSamples_[ub] = std::isfinite(band.holdMs)
            ? static_cast<int>(std::lround(static_cast<double>(std::clamp(
                  band.holdMs, kMultibandMinHoldMs, kMultibandMaxHoldMs)) * 0.001 * sampleRate_))
            : 0;
        makeupGain_[ub] = dsp::dbToGain(band.makeupDb);
    }

    for (int i = 0; i < frames; ++i) {
        // The current input (post trim) drives the detector; the wet and dry
        // paths both come off the delay line so lookahead keeps them aligned.
        const float inL = left[i] * inputGain;
        const float inR = right[i] * inputGain;
        float xL, xR, dryL, dryR;
        if (useLookahead) {
            const std::size_t pos = static_cast<std::size_t>(delayPos_);
            dryL = delayL_[pos];
            dryR = delayR_[pos];
            delayL_[pos] = left[i];
            delayR_[pos] = right[i];
            xL = dryL * inputGain;
            xR = dryR * inputGain;
            if (++delayPos_ >= lookaheadSamples_) delayPos_ = 0;
        } else {
            xL = inL; xR = inR;
            dryL = left[i]; dryR = right[i];
        }
        dryL_[static_cast<std::size_t>(i)] = dryL;
        dryR_[static_cast<std::size_t>(i)] = dryR;
        // out = x + sum over bands of band*(gain-1). Neutral bands add exactly 0.
        float outL = xL, outR = xR;
        float soloL = 0.0f, soloR = 0.0f;
        for (int b = 0; b < bands; ++b) {
            const std::size_t ub = static_cast<std::size_t>(b);
            const auto& band = effect_.bands[ub];
            float outBandL, outBandR, detL, detR;
            if (useLookahead) {
                auto& ds = detectStates_[ub];
                detL = dsp::applyBiquadSample(inL, bandCoeffs_[ub], ds.s1L, ds.s2L);
                detR = dsp::applyBiquadSample(inR, bandCoeffs_[ub], ds.s1R, ds.s2R);
                auto& bs = bandStates_[ub];
                outBandL = dsp::applyBiquadSample(xL, bandCoeffs_[ub], bs.s1L, bs.s2L);
                outBandR = dsp::applyBiquadSample(xR, bandCoeffs_[ub], bs.s1R, bs.s2R);
            } else {
                auto& bs = bandStates_[ub];
                outBandL = dsp::applyBiquadSample(xL, bandCoeffs_[ub], bs.s1L, bs.s2L);
                outBandR = dsp::applyBiquadSample(xR, bandCoeffs_[ub], bs.s1R, bs.s2R);
                detL = outBandL; detR = outBandR;
            }
            const bool active = band.enabled && !band.bypassed;
            float gain = 1.0f;
            float dynGain = 1.0f; // dynamic gain alone, without makeup
            if (active) {
                const float level = std::max(std::fabs(detL), std::fabs(detR));
                auto& env = envelopes_[ub];
                env.env += (level - env.env) * (level > env.env ? attackCoef_[ub] : releaseCoef_[ub]);
                dsp::flushState(env.env);
                const float range = rangeClamped_[ub];
                float target = 1.0f;
                bool engaged = false;
                // threshold/level is exactly 10^((thresholdDb - levelDb)/20).
                // Clamping that ratio to [10^(range/20), 1] draws the same curve
                // as clamping the excess to the range in dB, without a log10 and
                // a pow per sample. The floor stands in for gainToDb's silence
                // clamp and keeps a silent block from dividing by zero.
                if (range < 0.0f) {
                    engaged = env.env > thresholdGain_[ub];
                    if (engaged) {
                        // Track the excess, capped at the range (continuous).
                        const float ratio = thresholdGain_[ub]
                            / std::max(env.env, dsp::kDenormalFloor);
                        target = std::clamp(ratio, rangeGain_[ub], 1.0f);
                    }
                } else if (range > 0.0f) {
                    engaged = env.env < thresholdGain_[ub];
                    if (engaged) {
                        const float ratio = thresholdGain_[ub]
                            / std::max(env.env, dsp::kDenormalFloor);
                        target = std::clamp(ratio, 1.0f, rangeGain_[ub]);
                    }
                }
                // Hold: once the level leaves the active region, keep the gain
                // where it is for holdMs before the release is allowed to move.
                if (engaged) {
                    holdRemaining_[ub] = holdSamples_[ub];
                } else if (holdRemaining_[ub] > 0) {
                    --holdRemaining_[ub];
                    if (range != 0.0f) target = env.gain;
                }
                // "Attack" moves the gain away from unity (compress harder or
                // expand more); "release" returns it toward unity. Expansion
                // inverts the direction, so choose by movement, not by sign.
                const bool returning = range < 0.0f ? target > env.gain : target < env.gain;
                const float rate = returning ? releaseCoef_[ub] : attackCoef_[ub];
                env.gain += (target - env.gain) * rate;
                dsp::flushState(env.gain);
                dynGain = env.gain;
                gain = dynGain * makeupGain_[ub];
                // Meter: the dynamic gain alone, positive for a reduction.
                grProduct_[ub] *= std::max(env.gain, dsp::kGainFloor);
            }
            if (anySolo) {
                // Solo auditions the reduction delta: what the compressor is
                // removing (input - output), silent while the band is neutral.
                if (b == activeSolo_) {
                    const float delta = 1.0f - dynGain;
                    soloL += outBandL * delta;
                    soloR += outBandR * delta;
                }
            } else if (active) {
                outL += outBandL * (gain - 1.0f);
                outR += outBandR * (gain - 1.0f);
            }
        }
        left[i] = anySolo ? soloL : outL;
        right[i] = anySolo ? soloR : outR;
        if ((i + 1) % kMeterGroupFrames == 0) flushMeter();
    }
    flushMeter();

    float totalGr = 0.0f;
    int activeCount = 0;
    for (int b = 0; b < bands; ++b) {
        const std::size_t ub = static_cast<std::size_t>(b);
        const bool active = effect_.bands[ub].enabled && !effect_.bands[ub].bypassed;
        reductions_[ub] = active ? grSum_[ub] / static_cast<float>(frames) : 0.0f;
        if (active) { totalGr += reductions_[ub]; ++activeCount; }
    }
    if (effect_.autoMakeup && activeCount > 0) {
        const float avgGr = totalGr / static_cast<float>(activeCount);
        // One-pole over the whole block. smoothingCoeff() is a per-sample
        // coefficient; applying it once per block would settle blocksize times
        // too slowly (tens of seconds), which is why auto-makeup looked dead.
        const float blockCoef = 1.0f - std::exp(-static_cast<float>(frames)
            / (static_cast<float>(sampleRate_) * 0.2f));
        autoMakeupDb_ += (avgGr - autoMakeupDb_) * blockCoef;
        dsp::flushState(autoMakeupDb_);
    }

    // Output trim + auto-makeup, then dry/wet blend against the untouched input.
    const float outputGain = dsp::dbToGain(effect_.outputGainDb)
        * (effect_.autoMakeup ? dsp::dbToGain(autoMakeupDb_) : 1.0f);
    const float mix = anySolo ? 1.0f
        : (std::isfinite(effect_.mixPercent)
               ? std::clamp(effect_.mixPercent, 0.0f, 100.0f) * 0.01f
               : 1.0f);
    for (int i = 0; i < frames; ++i) {
        const std::size_t idx = static_cast<std::size_t>(i);
        const float wetL = left[i] * outputGain;
        const float wetR = right[i] * outputGain;
        if (mix >= 1.0f) {
            left[i] = wetL;
            right[i] = wetR;
        } else if (mix > 0.0f) {
            left[i] = dryL_[idx] + (wetL - dryL_[idx]) * mix;
            right[i] = dryR_[idx] + (wetR - dryR_[idx]) * mix;
        } else {
            left[i] = dryL_[idx];
            right[i] = dryR_[idx];
        }
    }
}

} // namespace pluginrack
