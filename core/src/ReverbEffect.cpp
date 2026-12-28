#include "pluginrack/ReverbEffect.h"

#include <algorithm>
#include <cmath>

namespace pluginrack {

namespace {

// Line lengths at 44.1 kHz (about 30..73 ms), mutually near-prime so the
// echoes never stack into a pitch. Scaled to the running rate in prepare().
constexpr int kLineTuning[ReverbProcessor::kLines] = {617, 733, 887, 1051, 1259, 1453, 1699, 1951};
// One allpass per line inside the loop multiplies the echo density on every
// pass, so the tail turns into noise instead of a train of separate echoes.
constexpr int kLoopAllpassTuning[ReverbProcessor::kLines] = {151, 197, 241, 283, 331, 389, 443, 499};
constexpr float kLoopAllpassFeedback = 0.5f;
constexpr int kDiffuserTuning[ReverbProcessor::kDiffusers] = {142, 107, 379, 277};
constexpr float kDiffuserFeedback = 0.6f;
// Early reflections: taps (ms after the pre-delayed input) with alternating
// sign and side. They fill the first 50 ms so the reverb starts as a dense
// wash at pre-delay 0 instead of a gap followed by a burst.
// The tap table and gain live in ReverbEffect.h so the editor draws the same
// reflections the DSP reads.
constexpr float kEarlyGain = kReverbEarlyGain;
constexpr float kEarlyMaxMs = 68.0f;
// Injection into the lines and tap gain out are chosen so a full-scale noise
// input gives a wet level close to the dry level at mix = 1.
constexpr float kInject = 0.35f;
constexpr float kTapScale = 1.45f;
constexpr float kInjectSign[ReverbProcessor::kLines] = {1, -1, 1, 1, -1, 1, -1, -1};
constexpr float kTapSignL[ReverbProcessor::kLines] = {1, 0, -1, 0, 1, 0, -1, 0};
constexpr float kTapSignR[ReverbProcessor::kLines] = {0, 1, 0, -1, 0, 1, 0, -1};
// Damping coefficient at damping = 1 for a 32 ms line; shorter lines get
// proportionally less, so the high-frequency decay per second does not depend
// on how long a line is (a fixed value per pass made short lines hiss away).
constexpr float kDampAt32ms = 0.5f;
constexpr float kEarlyDamp = 0.6f;
// Two one-pole low-passes (about 5 kHz each) on the diffused feed: walls and
// air absorb highs, so a transient must not enter the network as broadband
// noise (that was the hiss burst).
constexpr float kInputDamp = 0.55f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr int kMinLength = 8;

int scaled(int samples441, double sampleRate) {
    return std::max(kMinLength, static_cast<int>(std::lround(static_cast<double>(samples441) * sampleRate / 44100.0)));
}

} // namespace

ReverbEffect makeDefaultReverbEffect(std::uint32_t id) {
    ReverbEffect effect;
    effect.id = id;
    return effect;
}

std::vector<ReverbEffect> defaultReverbEffects() { return {makeDefaultReverbEffect(1)}; }

float reverbRt60Seconds(float size) noexcept {
    const float s = std::clamp(fx::sanitize(size), 0.0f, 1.0f);
    return kReverbMinRt60 * std::pow(kReverbMaxRt60 / kReverbMinRt60, s);
}

int reverbLatencySamples(const ReverbEffect&, double) noexcept { return 0; }

void ReverbProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 && std::isfinite(sampleRate) ? sampleRate : 48000.0;
    // About 0.4 ms of length modulation: enough to smear the ringing of the
    // loop, too little to be heard as chorus.
    modDepth_ = static_cast<float>(sampleRate_ * 0.0004);
    const int margin = static_cast<int>(std::ceil(modDepth_)) + 4;
    for (int i = 0; i < kLines; ++i) {
        Line& line = lines_[i];
        line.baseLength = scaled(kLineTuning[i], sampleRate_);
        line.buffer.assign(static_cast<std::size_t>(line.baseLength + margin), 0.0f);
        // Slow, unequal LFO rates (0.11..0.47 Hz) and spread starting phases.
        const double hz = 0.11 + 0.052 * static_cast<double>(i);
        line.phaseStep = static_cast<float>(kTwoPi * hz / sampleRate_);
        dampScale_[i] = std::min(0.9f, kDampAt32ms * static_cast<float>(line.baseLength)
                                           / static_cast<float>(0.032 * sampleRate_));
    }
    for (int i = 0; i < kLines; ++i) {
        loopAllpass_[i].buffer.assign(static_cast<std::size_t>(scaled(kLoopAllpassTuning[i], sampleRate_)), 0.0f);
    }
    for (int i = 0; i < kDiffusers; ++i) {
        diffusers_[i].buffer.assign(static_cast<std::size_t>(scaled(kDiffuserTuning[i], sampleRate_)), 0.0f);
    }
    preCapacity_ = static_cast<int>(std::ceil(sampleRate_ * (kReverbMaxPreDelayMs + kEarlyMaxMs) * 0.001)) + 4;
    preDelay_.assign(static_cast<std::size_t>(preCapacity_), 0.0f);
    rt60_.setTime(sampleRate_, 40.0f);
    damping_.setTime(sampleRate_, 30.0f);
    width_.setTime(sampleRate_, 30.0f);
    mix_.setTime(sampleRate_, 10.0f);
    preDelaySamples_.setTime(sampleRate_, 40.0f);
    reset();
}

void ReverbProcessor::setEffect(const ReverbEffect& effect) {
    effect_ = effect;
    // Coming back from bypass must not replay a stale tail.
    if (wasBypassed_ && !effect_.bypassed) {
        for (int i = 0; i < kLines; ++i) {
            std::fill(lines_[i].buffer.begin(), lines_[i].buffer.end(), 0.0f);
            lines_[i].lowpass = 0.0f;
        }
        for (int i = 0; i < kLines; ++i) {
            std::fill(loopAllpass_[i].buffer.begin(), loopAllpass_[i].buffer.end(), 0.0f);
        }
        for (int i = 0; i < kDiffusers; ++i) {
            std::fill(diffusers_[i].buffer.begin(), diffusers_[i].buffer.end(), 0.0f);
        }
        std::fill(preDelay_.begin(), preDelay_.end(), 0.0f);
        earlyLp_[0] = earlyLp_[1] = 0.0f;
        inputLp_[0] = inputLp_[1] = 0.0f;
    }
    wasBypassed_ = effect_.bypassed;
}

void ReverbProcessor::reset() noexcept {
    for (int i = 0; i < kLines; ++i) {
        std::fill(lines_[i].buffer.begin(), lines_[i].buffer.end(), 0.0f);
        lines_[i].write = 0;
        lines_[i].lowpass = 0.0f;
        lines_[i].phase = kTwoPi * static_cast<float>(i) / static_cast<float>(kLines);
    }
    for (int i = 0; i < kLines; ++i) {
        std::fill(loopAllpass_[i].buffer.begin(), loopAllpass_[i].buffer.end(), 0.0f);
        loopAllpass_[i].index = 0;
    }
    for (int i = 0; i < kDiffusers; ++i) {
        std::fill(diffusers_[i].buffer.begin(), diffusers_[i].buffer.end(), 0.0f);
        diffusers_[i].index = 0;
    }
    std::fill(preDelay_.begin(), preDelay_.end(), 0.0f);
    preWrite_ = 0;
    earlyLp_[0] = earlyLp_[1] = 0.0f;
    inputLp_[0] = inputLp_[1] = 0.0f;
    rt60_.reset();
    damping_.reset();
    width_.reset();
    mix_.reset();
    preDelaySamples_.reset();
}

void ReverbProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed || preCapacity_ <= 0
        || lines_[0].buffer.empty()) return;
    const float size = std::clamp(fx::sanitize(effect_.size), 0.0f, 1.0f);
    // Exponential size -> decay time: 0.25 s .. 6 s.
    rt60_.setTarget(reverbRt60Seconds(size));
    damping_.setTarget(std::clamp(fx::sanitize(effect_.damping), 0.0f, 1.0f));
    width_.setTarget(std::clamp(fx::sanitize(effect_.width), 0.0f, 1.0f));
    mix_.setTarget(std::clamp(fx::sanitize(effect_.mix), 0.0f, 1.0f));
    const float preMs = std::clamp(fx::sanitize(effect_.preDelayMs), 0.0f, kReverbMaxPreDelayMs);
    preDelaySamples_.setTarget(preMs * 0.001f * static_cast<float>(sampleRate_));
    const float maxRead = static_cast<float>(preCapacity_ - 2);
    const float invRate = 1.0f / static_cast<float>(sampleRate_);

    for (int n = 0; n < frames; ++n) {
        const float inL = fx::sanitize(left[n]);
        const float inR = fx::sanitize(right[n]);
        const float rt60 = rt60_.next();
        const float dampAmount = damping_.next();
        const float width = width_.next();
        const float mix = mix_.next();
        const float preSamples = std::min(preDelaySamples_.next(), maxRead);

        // Pre-delay on the mono sum, linearly interpolated.
        preDelay_[static_cast<std::size_t>(preWrite_)] = (inL + inR) * 0.5f;
        float readPos = static_cast<float>(preWrite_) - preSamples;
        if (readPos < 0.0f) readPos += static_cast<float>(preCapacity_);
        int i0 = static_cast<int>(readPos);
        // Before the wrap: a position just below zero rounds up to the capacity.
        const float frac = readPos - static_cast<float>(i0);
        if (i0 >= preCapacity_) i0 -= preCapacity_;
        int i1 = i0 + 1;
        if (i1 >= preCapacity_) i1 = 0;
        float x = preDelay_[static_cast<std::size_t>(i0)] * (1.0f - frac)
                  + preDelay_[static_cast<std::size_t>(i1)] * frac;
        if (++preWrite_ >= preCapacity_) preWrite_ = 0;

        // Early reflections tapped from the same mono ring, later than the
        // pre-delayed input by their own offsets.
        float earlyL = 0.0f;
        float earlyR = 0.0f;
        for (int t = 0; t < kEarlyTaps; ++t) {
            float pos = static_cast<float>(preWrite_ - 1) - preSamples
                        - kReverbEarlyTapMs[t] * 0.001f * static_cast<float>(sampleRate_);
            while (pos < 0.0f) pos += static_cast<float>(preCapacity_);
            int a = static_cast<int>(pos);
            const float f = pos - static_cast<float>(a);
            if (a >= preCapacity_) a -= preCapacity_;
            int b = a + 1;
            if (b >= preCapacity_) b = 0;
            const float v = preDelay_[static_cast<std::size_t>(a)] * (1.0f - f)
                            + preDelay_[static_cast<std::size_t>(b)] * f;
            const float amp = std::pow(kReverbEarlyTapDecay, static_cast<float>(t)) * ((t & 1) ? -1.0f : 1.0f);
            float weightL;
            float weightR;
            reverbEarlyTapWeights(t, weightL, weightR);
            earlyL += v * amp * weightL;
            earlyR += v * amp * weightR;
        }

        // Wet input low-pass, then input diffusion: smears each transient into a burst so the network
        // is fed a dense signal instead of single clicks.
        inputLp_[0] = fx::flushDenormal(x * (1.0f - kInputDamp) + inputLp_[0] * kInputDamp);
        inputLp_[1] = fx::flushDenormal(inputLp_[0] * (1.0f - kInputDamp) + inputLp_[1] * kInputDamp);
        x = inputLp_[1];
        for (int i = 0; i < kDiffusers; ++i) {
            Allpass& ap = diffusers_[i];
            const float b = ap.buffer[static_cast<std::size_t>(ap.index)];
            const float v = x - kDiffuserFeedback * b;
            ap.buffer[static_cast<std::size_t>(ap.index)] = fx::flushDenormal(v);
            x = b + kDiffuserFeedback * v;
            if (++ap.index >= static_cast<int>(ap.buffer.size())) ap.index = 0;
        }

        // Read every line at its modulated length, apply loop gain + damping.
        float taps[kLines];
        float sum = 0.0f;
        float outL = 0.0f;
        float outR = 0.0f;
        for (int i = 0; i < kLines; ++i) {
            Line& line = lines_[i];
            const int size_ = static_cast<int>(line.buffer.size());
            line.phase += line.phaseStep;
            if (line.phase > kTwoPi) line.phase -= kTwoPi;
            const float delay = static_cast<float>(line.baseLength) + modDepth_ * std::sin(line.phase);
            float pos = static_cast<float>(line.write) - delay;
            if (pos < 0.0f) pos += static_cast<float>(size_);
            int a = static_cast<int>(pos);
            const float f = pos - static_cast<float>(a);
            if (a >= size_) a -= size_;
            int c = a + 1;
            if (c >= size_) c = 0;
            float y = line.buffer[static_cast<std::size_t>(a)] * (1.0f - f)
                            + line.buffer[static_cast<std::size_t>(c)] * f;
            Allpass& lap = loopAllpass_[i];
            {
                const float bb = lap.buffer[static_cast<std::size_t>(lap.index)];
                const float vv = y - kLoopAllpassFeedback * bb;
                lap.buffer[static_cast<std::size_t>(lap.index)] = fx::flushDenormal(vv);
                y = bb + kLoopAllpassFeedback * vv;
                if (++lap.index >= static_cast<int>(lap.buffer.size())) lap.index = 0;
            }
            // Per-line gain for the requested RT60 at this line's own length.
            const float gain = std::pow(10.0f, -3.0f * static_cast<float>(line.baseLength) * invRate / rt60);
            const float damp = dampAmount * dampScale_[i];
            line.lowpass = fx::flushDenormal(y * (1.0f - damp) + line.lowpass * damp);
            const float t = line.lowpass * gain;
            taps[i] = t;
            sum += t;
            outL += t * kTapSignL[i];
            outR += t * kTapSignR[i];
        }
        // Householder feedback matrix (orthogonal, so the loop stays stable
        // for any gain below 1) plus the diffused input.
        const float mixTerm = sum * (2.0f / static_cast<float>(kLines));
        for (int i = 0; i < kLines; ++i) {
            Line& line = lines_[i];
            line.buffer[static_cast<std::size_t>(line.write)] =
                fx::flushDenormal(taps[i] - mixTerm + x * kInject * kInjectSign[i]);
            if (++line.write >= static_cast<int>(line.buffer.size())) line.write = 0;
        }
        // Soften the early taps: bare impulses are bright clicks that read as
        // a hiss burst at zero pre-delay.
        earlyLp_[0] = fx::flushDenormal(earlyL * (1.0f - kEarlyDamp) + earlyLp_[0] * kEarlyDamp);
        earlyLp_[1] = fx::flushDenormal(earlyR * (1.0f - kEarlyDamp) + earlyLp_[1] * kEarlyDamp);
        outL = outL * kTapScale + earlyLp_[0] * kEarlyGain;
        outR = outR * kTapScale + earlyLp_[1] * kEarlyGain;

        const float wet1 = width * 0.5f + 0.5f;
        const float wet2 = (1.0f - width) * 0.5f;
        const float wetL = outL * wet1 + outR * wet2;
        const float wetR = outR * wet1 + outL * wet2;
        left[n] = inL * (1.0f - mix) + wetL * mix;
        right[n] = inR * (1.0f - mix) + wetR * mix;
    }
}

} // namespace pluginrack
