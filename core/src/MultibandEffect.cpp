#include "pluginrack/MultibandEffect.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace {
// Sized when prepare() is called without a block size (tests). process() then
// splits any larger block into chunks of at most this many frames, so the
// audio thread never has to allocate.
constexpr int kDefaultScratchFrames = 4096;
// The meter multiplies the gains of this many frames, and takes one logarithm
// for so many of these products.
constexpr int kMeterStep = 8;
constexpr int kMeterSteps = 4;
// A switched band or solo fades over this long, in straight stretches this short.
constexpr double kSwitchSeconds = 0.008;
constexpr int kFadeRun = 8;

float smoothStep(float x) noexcept { return x * x * (3.0f - 2.0f * x); }
} // namespace

namespace pluginrack {

using dsp::Pair;
using dsp::Quad;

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
    fadeLength_ = std::max(1, static_cast<int>(std::lround(sampleRate_ * kSwitchSeconds)));
    rebuild();
    // Always leave the scratch sized: process() splits larger blocks into
    // chunks it can hold rather than allocating on the audio thread.
    reserveScratch(maxBlockFrames > 0 ? maxBlockFrames : kDefaultScratchFrames);
    for (auto* smoother : {&input_, &output_, &mix_}) smoother->setTime(sampleRate_, 10.0f);
    reset();
}

void MultibandProcessor::setEffect(const MultibandEffect& effect) {
    const bool waking = effect_.bypassed && !effect.bypassed;
    const auto on = [](const MultibandBand& band) { return band.enabled && !band.bypassed; };
    bool switched = false;
    for (std::size_t i = 0; i < std::min(effect.bands.size(), effect_.bands.size()); ++i)
        switched = switched || on(effect.bands[i]) != on(effect_.bands[i]);
    const int solo = activeSolo_;
    effect_ = effect;
    rebuild();
    // Bypass stops the look-ahead line and the filters. What they hold is as
    // old as the bypass, so start clean instead of playing it back.
    if (waking) reset();
    else if (!played_) whole_ = activeSolo_ < 0 ? 1.0f : 0.0f;
    else if (switched || activeSolo_ != solo) fadeLeft_ = fadeLength_;
}

void MultibandProcessor::Group::clear(std::size_t lane) noexcept {
    for (auto* filters : {&audio, &heard}) {
        for (auto* state : {&filters->s1, &filters->s2}) {
            auto& sides = (*state)[lane / 2];
            sides[lane % 2 * 2] = sides[lane % 2 * 2 + 1] = 0.0f;
        }
    }
    level[lane] = 0.0f;
    gain[lane] = 1.0f;
    holdRemaining[lane] = 0.0f;
    scale[lane] = scaleTarget[lane];
    offset[lane] = offsetTarget[lane];
}

void MultibandProcessor::reset() noexcept {
    for (auto* smoother : {&input_, &output_, &mix_}) smoother->reset();
    for (auto& group : groups_) {
        for (std::size_t lane = 0; lane < kLanes; ++lane) group.clear(lane);
    }
    std::fill(delayL_.begin(), delayL_.end(), 0.0f);
    std::fill(delayR_.begin(), delayR_.end(), 0.0f);
    delayPos_ = 0;
    fadeLeft_ = 0;
    whole_ = activeSolo_ < 0 ? 1.0f : 0.0f;
    played_ = false;
    autoMakeupDb_ = 0.0f;
    std::fill(reductions_.begin(), reductions_.end(), 0.0f);
}

void MultibandProcessor::rebuild() {
    // Parameter edits (range, threshold, attack, release, makeup) call
    // setEffect on every tick. Only the settings change here: the filters and
    // envelopes go on, so moving a knob does not click the audio.
    const std::size_t bands = effect_.bands.size();
    groups_.resize((bands + kLanes - 1) / kLanes);
    reductions_.resize(bands, 0.0f);
    if (bands == 0) { prepared_ = false; return; }
    activeSolo_ = -1;
    for (std::size_t i = 0; i < bands; ++i) {
        const auto& band = effect_.bands[i];
        if (band.soloed && band.enabled && !band.bypassed && activeSolo_ < 0) activeSolo_ = static_cast<int>(i);
    }
    for (std::size_t i = 0; i < groups_.size() * kLanes; ++i) {
        auto& group = groups_[i / kLanes];
        const std::size_t lane = i % kLanes;
        const auto setFilter = [&group, lane](const dsp::Biquad& c) {
            const auto set = [lane](Sides& sides, float value) {
                sides[lane / 2][lane % 2 * 2] = sides[lane / 2][lane % 2 * 2 + 1] = value;
            };
            set(group.b0, c.b0);
            set(group.b1, c.b1);
            set(group.b2, c.b2);
            set(group.a1, c.a1);
            set(group.a2, c.a2);
        };
        // Switched off, or not there: the level and the gain stay as they are
        // and nothing is added.
        group.attack[lane] = group.release[lane] = 0.0f;
        group.scaleTarget[lane] = group.offsetTarget[lane] = 0.0f;
        if (i >= bands) {
            setFilter({0.0f, 0.0f, 0.0f, 0.0f, 0.0f});
            group.clear(lane);
            continue;
        }
        const auto& band = effect_.bands[i];
        setFilter(multibandBandCoefficients(band, sampleRate_));
        const float range = std::isfinite(band.rangeDb)
            ? std::clamp(band.rangeDb, kMultibandMinRangeDb, kMultibandMaxRangeDb) : 0.0f;
        // The detector works in linear gain, so the range belongs there too:
        // threshold/level is exactly 10^(over/20) and the dB clamp is a clamp
        // between this bound and unity.
        const float bound = dsp::dbToGain(range);
        group.lowest[lane] = std::min(bound, 1.0f);
        group.highest[lane] = std::max(bound, 1.0f);
        group.direction[lane] = range < 0.0f ? 1.0f : -1.0f;
        group.threshold[lane] = dsp::dbToGain(band.thresholdDb);
        group.hold[lane] = std::isfinite(band.holdMs) && range != 0.0f
            ? std::round(std::clamp(band.holdMs, kMultibandMinHoldMs, kMultibandMaxHoldMs) * 0.001f
                         * static_cast<float>(sampleRate_))
            : 0.0f;
        if (range == 0.0f) group.holdRemaining[lane] = 0.0f;
        if (!band.enabled || band.bypassed) continue;
        group.attack[lane] = dsp::smoothingCoeff(sampleRate_, band.attackMs);
        group.release[lane] = dsp::smoothingCoeff(sampleRate_, std::max(band.releaseMs, 10.0f));
        // Solo auditions the reduction: what the compressor is removing (input -
        // output), silent while the band is neutral.
        if (activeSolo_ < 0) {
            group.scaleTarget[lane] = dsp::dbToGain(band.makeupDb);
            group.offsetTarget[lane] = -1.0f;
        } else if (activeSolo_ == static_cast<int>(i)) {
            group.scaleTarget[lane] = -1.0f;
            group.offsetTarget[lane] = 1.0f;
        }
    }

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

// Four bands over a stretch of audio: filters each out of `audio`, follows the
// level of what its detector hears and adds what the gain that asks for changes.
template <bool lookahead, bool holding>
void MultibandProcessor::run(Group& group, const Stereo& audio, const Stereo& heard, float* left, float* right,
                             int frames, float way) noexcept {
    const auto load = [](const Lanes& lanes) { return Quad::load(lanes.data()); };
    // Two bands each. All that changes per sample is in plain locals: written
    // through a struct it would go through memory for every sample.
    const Quad b0[2] = {load(group.b0[0]), load(group.b0[1])};
    const Quad b1[2] = {load(group.b1[0]), load(group.b1[1])};
    const Quad b2[2] = {load(group.b2[0]), load(group.b2[1])};
    const Quad a1[2] = {load(group.a1[0]), load(group.a1[1])};
    const Quad a2[2] = {load(group.a2[0]), load(group.a2[1])};
    Quad s1a = load(group.audio.s1[0]);
    Quad s1b = load(group.audio.s1[1]);
    Quad s2a = load(group.audio.s2[0]);
    Quad s2b = load(group.audio.s2[1]);
    Quad heard1a = load(group.heard.s1[0]);
    Quad heard1b = load(group.heard.s1[1]);
    Quad heard2a = load(group.heard.s2[0]);
    Quad heard2b = load(group.heard.s2[1]);
    // From here on one value per band.
    const Quad threshold = load(group.threshold);
    const Quad lowest = load(group.lowest);
    const Quad highest = load(group.highest);
    const Quad direction = load(group.direction);
    const Quad attack = load(group.attack);
    const Quad release = load(group.release);
    Quad scale = load(group.scale);
    Quad offset = load(group.offset);
    // `way` is how much of the way to the targets this stretch covers.
    const Quad perFrame = Quad::all(way / static_cast<float>(frames));
    const Quad scaleStep = (load(group.scaleTarget) - scale) * perFrame;
    const Quad offsetStep = (load(group.offsetTarget) - offset) * perFrame;
    const Quad hold = load(group.hold);
    const Quad quiet = Quad::all(dsp::kDenormalFloor);
    Quad level = load(group.level);
    Quad gain = load(group.gain);
    Quad holdRemaining = load(group.holdRemaining);

    // The meter averages the reduction in dB. A sum of logarithms is the
    // logarithm of the product, so one log10 covers a whole group of frames. A
    // band gain stays within +-36 dB, so eight of them fit into a float.
    double products[kLanes] = {1.0, 1.0, 1.0, 1.0};
    for (int from = 0; from < frames; from += kMeterStep) {
        Quad product = Quad::all(1.0f);
        for (int i = from; i < std::min(from + kMeterStep, frames); ++i) {
            const Quad in = Quad::twice(Pair::of(audio.left[i], audio.right[i]));
            const Quad a = b0[0] * in + s1a;
            const Quad b = b0[1] * in + s1b;
            s1a = b1[0] * in - a1[0] * a + s2a;
            s1b = b1[1] * in - a1[1] * b + s2b;
            s2a = b2[0] * in - a2[0] * a;
            s2b = b2[1] * in - a2[1] * b;
            Quad sizeA = a.abs();
            Quad sizeB = b.abs();
            if constexpr (lookahead) {
                const Quad now = Quad::twice(Pair::of(heard.left[i], heard.right[i]));
                const Quad c = b0[0] * now + heard1a;
                const Quad d = b0[1] * now + heard1b;
                heard1a = b1[0] * now - a1[0] * c + heard2a;
                heard1b = b1[1] * now - a1[1] * d + heard2b;
                heard2a = b2[0] * now - a2[0] * c;
                heard2b = b2[1] * now - a2[1] * d;
                sizeA = c.abs();
                sizeB = d.abs();
            }
            const Quad peak = Quad::max(Quad::evens(sizeA, sizeB), Quad::odds(sizeA, sizeB));
            level = level + (peak - level) * Quad::whereLess(level, peak, attack, release);
            // threshold/level is exactly 10^((thresholdDb - levelDb)/20).
            // Clamping that ratio to [10^(range/20), 1], or the other way round
            // for an expanding band, draws the same curve as clamping the excess
            // to the range in dB, without a log10 and a pow per sample. The floor
            // stands in for gainToDb's silence clamp and keeps a silent block
            // from dividing by zero.
            Quad target = Quad::min(Quad::max(threshold / Quad::max(level, quiet), lowest), highest);
            if constexpr (holding) {
                // Hold: once the level leaves the active region, keep the gain
                // where it is for holdMs before the release is allowed to move.
                const Quad zero = Quad::all(0.0f);
                const Quad limit = direction * threshold;
                const Quad now = direction * level;
                const Quad waiting = Quad::whereLess(zero, holdRemaining, gain, target);
                target = Quad::whereLess(limit, now, target, waiting);
                holdRemaining = Quad::whereLess(limit, now, hold, Quad::max(holdRemaining - Quad::all(1.0f), zero));
            }
            // "Attack" moves the gain away from unity (compress harder or expand
            // more); "release" returns it toward unity. Expansion inverts the
            // direction, so choose by movement, not by sign.
            gain = gain + (target - gain) * Quad::whereLess(direction * gain, direction * target, release, attack);
            product = product * gain;
            scale = scale + scaleStep;
            offset = offset + offsetStep;
            const Quad share = gain * scale + offset;
            const Quad addA = a * Quad::zipLow(share, share);
            const Quad addB = b * Quad::zipHigh(share, share);
            const Pair out = Pair::of(left[i], right[i]) + addA.low() + addA.high() + addB.low() + addB.high();
            left[i] = out.left();
            right[i] = out.right();
        }
        float step[kLanes];
        product.store(step);
        const bool last = from + kMeterStep >= frames;
        const bool full = (from / kMeterStep + 1) % kMeterSteps == 0;
        for (int lane = 0; lane < kLanes; ++lane) {
            products[lane] *= std::max(step[lane], 1.0e-30f);
            if (!last && !full) continue;
            group.reductionSum[static_cast<std::size_t>(lane)] += static_cast<float>(-20.0 * std::log10(products[lane]));
            products[lane] = 1.0;
        }
    }

    const auto store = [](Quad value, Lanes& lanes) {
        value.store(lanes.data());
        for (auto& lane : lanes) dsp::flushState(lane);
    };
    store(s1a, group.audio.s1[0]);
    store(s1b, group.audio.s1[1]);
    store(s2a, group.audio.s2[0]);
    store(s2b, group.audio.s2[1]);
    store(heard1a, group.heard.s1[0]);
    store(heard1b, group.heard.s1[1]);
    store(heard2a, group.heard.s2[0]);
    store(heard2b, group.heard.s2[1]);
    store(level, group.level);
    store(gain, group.gain);
    store(holdRemaining, group.holdRemaining);
    if (way < 1.0f) {
        scale.store(group.scale.data());
        offset.store(group.offset.data());
    } else {
        group.scale = group.scaleTarget;
        group.offset = group.offsetTarget;
    }
}

void MultibandProcessor::processChunk(float* left, float* right, int frames) noexcept {
    // setEffect()/prepare() rebuild off the audio thread; a mismatch here is a
    // programming error, so fail closed rather than allocating.
    if (!prepared_ || groups_.empty()) return;

    input_.setTarget(dsp::dbToGain(effect_.inputGainDb));
    const bool useLookahead = lookaheadSamples_ > 0;
    const bool anySolo = activeSolo_ >= 0;
    for (auto& group : groups_) group.reductionSum = {};
    played_ = true;

    for (int from = 0, count = 0; from < frames; from += count) {
        count = std::min(kRun, frames - from);
        float way = 1.0f;
        if (fadeLeft_ > 0) {
            count = std::min({count, fadeLeft_, kFadeRun});
            const float length = static_cast<float>(fadeLength_);
            const float before = smoothStep(static_cast<float>(fadeLength_ - fadeLeft_) / length);
            fadeLeft_ -= count;
            if (fadeLeft_ > 0)
                way = (smoothStep(static_cast<float>(fadeLength_ - fadeLeft_) / length) - before) / (1.0f - before);
        }
        float* const l = left + from;
        float* const r = right + from;
        float* const dryL = dryL_.data() + from;
        float* const dryR = dryR_.data() + from;
        dsp::copySound(l, l, count);
        dsp::copySound(r, r, count);

        // The current input (post trim) drives the detectors; the wet and dry
        // paths both come off the delay line so lookahead keeps them aligned
        // (otherwise the blend comb-filters).
        float inputGain[kRun];
        input_.next(inputGain, count);
        Stereo heard;
        for (int i = 0; i < count; ++i) {
            heard.left[i] = l[i] * inputGain[i];
            heard.right[i] = r[i] * inputGain[i];
        }
        Stereo delayed;
        if (useLookahead) {
            for (int i = 0; i < count; ++i) {
                const auto pos = static_cast<std::size_t>(delayPos_);
                dryL[i] = std::exchange(delayL_[pos], l[i]);
                dryR[i] = std::exchange(delayR_[pos], r[i]);
                delayed.left[i] = dryL[i] * inputGain[i];
                delayed.right[i] = dryR[i] * inputGain[i];
                if (++delayPos_ >= lookaheadSamples_) delayPos_ = 0;
            }
        } else {
            std::copy_n(l, count, dryL);
            std::copy_n(r, count, dryR);
        }
        const Stereo& audio = useLookahead ? delayed : heard;
        // out = audio + sum over bands of band*(gain-1). Neutral bands add
        // exactly 0. In solo only what the soloed band adds is heard.
        const float aim = anySolo ? 0.0f : 1.0f;
        if (whole_ != aim) {
            const float step = (aim - whole_) * (way / static_cast<float>(count));
            for (int i = 0; i < count; ++i) {
                const float share = whole_ + step * static_cast<float>(i + 1);
                l[i] = audio.left[i] * share;
                r[i] = audio.right[i] * share;
            }
            whole_ = way < 1.0f ? whole_ + (aim - whole_) * way : aim;
        } else if (anySolo) {
            std::fill_n(l, count, 0.0f);
            std::fill_n(r, count, 0.0f);
        } else {
            std::copy_n(audio.left, count, l);
            std::copy_n(audio.right, count, r);
        }
        for (auto& group : groups_) {
            const auto positive = [](float value) { return value > 0.0f; };
            const bool holding = std::any_of(group.hold.begin(), group.hold.end(), positive)
                || std::any_of(group.holdRemaining.begin(), group.holdRemaining.end(), positive);
            if (useLookahead) (holding ? run<true, true> : run<true, false>)(group, audio, heard, l, r, count, way);
            else (holding ? run<false, true> : run<false, false>)(group, audio, heard, l, r, count, way);
        }
    }

    float totalGr = 0.0f;
    int activeCount = 0;
    for (std::size_t i = 0; i < reductions_.size(); ++i) {
        const auto& band = effect_.bands[i];
        const bool active = band.enabled && !band.bypassed;
        reductions_[i] = active ? groups_[i / kLanes].reductionSum[i % kLanes] / static_cast<float>(frames) : 0.0f;
        if (active) { totalGr += reductions_[i]; ++activeCount; }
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
    output_.setTarget(dsp::dbToGain(effect_.outputGainDb)
                      * (effect_.autoMakeup ? dsp::dbToGain(autoMakeupDb_) : 1.0f));
    mix_.setTarget(anySolo || !std::isfinite(effect_.mixPercent)
                       ? 1.0f : std::clamp(effect_.mixPercent, 0.0f, 100.0f) * 0.01f);
    for (int from = 0, count = 0; from < frames; from += count) {
        count = std::min(kRun, frames - from);
        float gain[kRun];
        float mix[kRun];
        output_.next(gain, count);
        mix_.next(mix, count);
        const auto blend = [&](float* wet, const float* dry) {
            for (int i = 0; i < count; ++i) wet[i] = wet[i] * gain[i] * mix[i] + dry[i] * (1.0f - mix[i]);
        };
        blend(left + from, dryL_.data() + from);
        blend(right + from, dryR_.data() + from);
    }
}

} // namespace pluginrack
