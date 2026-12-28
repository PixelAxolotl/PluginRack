#include "pluginrack/DynamicsEffect.h"

#include <algorithm>
#include <cmath>

#include "pluginrack/DspMath.h"

namespace pluginrack {

using dsp::Quad;

namespace {
constexpr float kDbPerOctave = 6.0205999f;
// Far above anything real. It keeps the square of a level finite, and a broken
// sample does not hold the gain down for long.
constexpr float kLoudest = 1.0e6f;
} // namespace

std::vector<DynamicsEffect> defaultDynamicsEffects() {
    return {
        // Session default compressor: -12 dB threshold, 8:1, 40 ms attack,
        // 300 ms release, 8 dB knee, unity trim and output.
        DynamicsEffect{1, DynamicsEffectType::Compressor, true, -12.0f, 8.0f, 40.0f, 300.0f,
                       0.0f, 0.0f, 8.0f},
        // Range is the depth below threshold: 30 dB is an audible gate that
        // still lets a quiet tail through. 5 dB was inaudible on real material,
        // which made the gate look broken when it was only too gentle.
        DynamicsEffect{2, DynamicsEffectType::Gate, true, -48.0f, 30.0f, 1.0f, 100.0f}
    };
}

void DynamicsProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    rebuild();
    reset();
}

void DynamicsProcessor::setEffect(const DynamicsEffect& effect) {
    effect_ = effect;
    rebuild();
}

void DynamicsProcessor::rebuild() noexcept {
    const bool gate = effect_.type == DynamicsEffectType::Gate;
    law_.inputGain = dsp::dbToGain(effect_.inputGainDb);
    law_.makeup = dsp::dbToGain(effect_.makeupDb);
    // A non-finite setting falls back to fully processed so it cannot leak an
    // unsanitised dry sample past the input scrub.
    law_.mix = std::isfinite(effect_.mixPercent)
        ? std::clamp(effect_.mixPercent, kDynamicsMinMixPercent, kDynamicsMaxMixPercent) * 0.01f
        : 1.0f;
    law_.attack = dsp::smoothingCoeff(sampleRate_, effect_.attackMs);
    // Anything faster than 10 ms release zippers on musical material.
    law_.release = dsp::smoothingCoeff(sampleRate_, std::max(effect_.releaseMs, 10.0f));
    // RMS mode averages power over a fixed 10 ms window: an RMS detector's
    // time constant is the measurement window, not the gain attack/release,
    // which still shape the gain. A one-pole on power is the cheap but standard
    // estimator for this.
    law_.rmsAveraging = dsp::smoothingCoeff(sampleRate_, 10.0f);
    // Attack is the time to react: the compressor turning down, the gate
    // opening. A peak-detecting gate already falls at the release rate in its
    // envelope, so its gain only needs a click-free step; an RMS gate's envelope
    // is a fixed window and does not.
    law_.falling = gate && effect_.rmsDetector ? law_.release : law_.attack;
    law_.rising = gate ? law_.attack : law_.release;

    const float knee = std::max(0.0f, effect_.kneeDb);
    const float kneeStartDb = effect_.thresholdDb - knee * 0.5f;
    law_.kneeStart = kneeStartDb / kDbPerOctave;
    law_.knee = knee / kDbPerOctave;
    law_.slope = 1.0f / std::max(1.0f, effect_.ratio) - 1.0f;
    law_.untouchedBelow = dsp::dbToGain(kneeStartDb);
    if (effect_.rmsDetector) law_.untouchedBelow *= law_.untouchedBelow;

    // v14 gate depth. hold/hysteresis only engage when the user moves them off
    // their defaults, which keeps a stock gate as it was before v14.
    law_.depth = gate && (effect_.holdMs > kDynamicsMinHoldMs || effect_.hysteresisDb > kDynamicsMinHysteresisDb);
    law_.holdSamples = law_.depth
        ? static_cast<int>(std::lround(std::clamp(effect_.holdMs, kDynamicsMinHoldMs, kDynamicsMaxHoldMs) * 0.001 *
                                       sampleRate_))
        : 0;
    const auto cornerAt = [knee](float db) {
        return Corner{db, dsp::dbToGain(db - knee * 0.5f), dsp::dbToGain(db + knee * 0.5f)};
    };
    law_.opensAt = dsp::dbToGain(effect_.thresholdDb);
    law_.closed = cornerAt(effect_.thresholdDb);
    // Hysteresis is a one-sided threshold shift: the gate opens at the threshold,
    // and from then on its whole curve lies this much lower until it has closed.
    law_.open = cornerAt(effect_.thresholdDb - std::clamp(effect_.hysteresisDb, kDynamicsMinHysteresisDb,
                                                          kDynamicsMaxHysteresisDb));
    law_.closedGain = dsp::dbToGain(-std::max(0.0f, effect_.ratio));

    law_.sidechain = effect_.sidechainHz > kDynamicsMinSidechainHz;
    if (law_.sidechain) {
        law_.sidechainFilter = dsp::highPass(
            std::clamp(effect_.sidechainHz, kDynamicsMinSidechainHz, kDynamicsMaxSidechainHz), sampleRate_);
    }
}

void DynamicsProcessor::reset() noexcept {
    envelope_ = 0.0f;
    envelopeSquared_ = 0.0f;
    gain_ = 1.0f;
    gateOpen_ = false;
    gateHoldRemaining_ = 0;
    sidechainL1_ = 0.0f;
    sidechainL2_ = 0.0f;
    sidechainR1_ = 0.0f;
    sidechainR2_ = 0.0f;
}

void DynamicsProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed) return;
    for (int from = 0; from < frames; from += kRun)
        processRun(left + from, right + from, std::min(kRun, frames - from));
}

void DynamicsProcessor::processRun(float* left, float* right, int frames) noexcept {
    // A single non-finite sample (or non-finite trim) must not poison the
    // envelope for the rest of the session: silence it at the door.
    dsp::copyFinite(left, left, frames);
    dsp::copyFinite(right, right, frames);
    float inL[kRun];
    float inR[kRun];
    for (int i = 0; i < frames; ++i) inL[i] = left[i] * law_.inputGain;
    for (int i = 0; i < frames; ++i) inR[i] = right[i] * law_.inputGain;
    dsp::copyFinite(inL, inL, frames);
    dsp::copyFinite(inR, inR, frames);

    // The detector hears the louder side. The high-pass shapes what it hears
    // only: the audio path is untouched.
    float heardL[kRun] = {};
    float heardR[kRun] = {};
    std::copy_n(inL, frames, heardL);
    std::copy_n(inR, frames, heardR);
    if (law_.sidechain)
        dsp::applyBiquad(heardL, heardR, frames, law_.sidechainFilter, sidechainL1_, sidechainL2_, sidechainR1_,
                         sidechainR2_);
    float level[kRun];
    for (int i = 0; i < frames; i += Quad::kSize) {
        const Quad louder = Quad::max(Quad::load(heardL + i).abs(), Quad::load(heardR + i).abs());
        Quad::min(louder, Quad::all(kLoudest)).store(level + i);
    }

    float gain[kRun];
    if (effect_.type == DynamicsEffectType::Gate) gateGain(level, gain, frames);
    else compressorGain(level, gain, frames);

    const float mix = law_.mix;
    if (mix >= 1.0f) {
        for (int i = 0; i < frames; ++i) left[i] = inL[i] * gain[i];
        for (int i = 0; i < frames; ++i) right[i] = inR[i] * gain[i];
    } else if (mix > 0.0f) {
        for (int i = 0; i < frames; ++i) left[i] += (inL[i] * gain[i] - left[i]) * mix;
        for (int i = 0; i < frames; ++i) right[i] += (inR[i] * gain[i] - right[i]) * mix;
    }
}

void DynamicsProcessor::compressorGain(const float* level, float* gain, int frames) noexcept {
    const bool rms = effect_.rmsDetector;
    float envelope[kRun] = {};
    float loudest = 0.0f;
    if (rms) {
        // The power: its logarithm is twice that of the level.
        const float averaging = law_.rmsAveraging;
        float now = envelopeSquared_;
        for (int i = 0; i < frames; ++i) {
            now += (level[i] * level[i] - now) * averaging;
            envelope[i] = now;
            loudest = now > loudest ? now : loudest;
        }
        dsp::flushState(now);
        envelopeSquared_ = now;
    } else {
        const float attack = law_.attack;
        const float release = law_.release;
        float now = envelope_;
        for (int i = 0; i < frames; ++i) {
            now += (level[i] - now) * dsp::whereLess(now, level[i], attack, release);
            envelope[i] = now;
            loudest = now > loudest ? now : loudest;
        }
        dsp::flushState(now);
        envelope_ = now;
    }

    const float makeup = law_.makeup;
    if (loudest <= law_.untouchedBelow) {
        std::fill_n(gain, frames, makeup);
    } else {
        const Quad octaves = Quad::all(rms ? 0.5f : 1.0f);
        const Quad kneeStart = Quad::all(law_.kneeStart);
        const Quad knee = Quad::all(law_.knee);
        const Quad bend = Quad::all(law_.knee > 0.0f ? 0.5f / law_.knee : 0.0f);
        const Quad slope = Quad::all(law_.slope);
        for (int i = 0; i < frames; i += Quad::kSize) {
            const Quad over =
                Quad::max(dsp::log2(Quad::load(envelope + i)) * octaves - kneeStart, Quad::all(0.0f));
            // A parabola through the knee, and a straight line from there.
            const Quad inKnee = Quad::min(over, knee);
            (dsp::exp2(slope * (inKnee * inKnee * bend + (over - inKnee))) * Quad::all(makeup)).store(gain + i);
        }
    }
    if (!rms) {
        // The peak detector's envelope already carries attack and release;
        // smoothing the gain with the same times again made the effective times
        // roughly twice the knob values.
        gain_ = gain[frames - 1];
        return;
    }
    const float rising = law_.rising;
    const float falling = law_.falling;
    float now = gain_;
    for (int i = 0; i < frames; ++i) {
        now += (gain[i] - now) * dsp::whereLess(gain[i], now, falling, rising);
        gain[i] = now;
    }
    dsp::flushState(now);
    gain_ = now;
}

void DynamicsProcessor::gateGain(const float* level, float* gain, int frames) noexcept {
    const Law law = law_;
    const bool rms = effect_.rmsDetector;
    const float range = std::max(0.0f, effect_.ratio);
    const float knee = std::max(0.0f, effect_.kneeDb);
    float envelope = envelope_;
    float squared = envelopeSquared_;
    float now = gain_;
    bool open = gateOpen_;
    int holdRemaining = gateHoldRemaining_;
    for (int i = 0; i < frames; ++i) {
        if (rms) {
            squared += (level[i] * level[i] - squared) * law.rmsAveraging;
            envelope = std::sqrt(squared);
        } else {
            envelope += (level[i] - envelope) * dsp::whereLess(envelope, level[i], law.attack, law.release);
        }
        // Hold keeps the gate fully open for holdMs after the last sample over
        // the threshold. Whether it has closed is up to the envelope: a single
        // sample says nothing, every wave passes through zero.
        bool held = false;
        if (law.depth) {
            if (level[i] >= law.opensAt) {
                open = held = true;
                holdRemaining = law.holdSamples;
            } else if (holdRemaining > 0) {
                --holdRemaining;
                held = true;
            } else if (envelope <= law.open.low) {
                open = false;
            }
        }
        float target = law.makeup;
        if (!held) {
            // Downward expander: below the threshold the output drops by Range dB
            // (stored in ratio), and the knee spreads that corner.
            const Corner& corner = law.depth && open ? law.open : law.closed;
            if (envelope <= corner.low) {
                target *= law.closedGain;
            } else if (envelope < corner.high) {
                const float distance = dsp::gainToDb(envelope) - corner.db;
                target *= dsp::dbToGain(-range * (knee * 0.5f - distance) / knee);
            }
        }
        now += (target - now) * dsp::whereLess(target, now, law.falling, law.rising);
        gain[i] = now;
    }
    for (float* state : {&envelope, &squared, &now}) dsp::flushState(*state);
    envelope_ = envelope;
    envelopeSquared_ = squared;
    gain_ = now;
    gateOpen_ = open;
    gateHoldRemaining_ = holdRemaining;
}
} // namespace pluginrack
