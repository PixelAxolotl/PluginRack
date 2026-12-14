#include "pluginrack/ReverbEffect.h"

#include <algorithm>
#include <cmath>

namespace pluginrack {

namespace {

// Freeverb tunings at 44.1 kHz, scaled to the running rate in prepare().
constexpr int kCombTuning[ReverbProcessor::kCombs] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
constexpr int kAllpassTuning[ReverbProcessor::kAllpasses] = {556, 441, 341, 225};
constexpr int kStereoSpread = 23;
constexpr float kInputGain = 0.015f;
constexpr float kWetScale = 3.0f;
constexpr float kAllpassFeedback = 0.5f;
constexpr float kRoomBase = 0.7f;
constexpr float kRoomRange = 0.28f;
constexpr float kDampScale = 0.4f;

int scaled(int samples441, double sampleRate) {
    return std::max(8, static_cast<int>(std::lround(static_cast<double>(samples441) * sampleRate / 44100.0)));
}

} // namespace

ReverbEffect makeDefaultReverbEffect(std::uint32_t id) {
    ReverbEffect effect;
    effect.id = id;
    return effect;
}

std::vector<ReverbEffect> defaultReverbEffects() { return {makeDefaultReverbEffect(1)}; }

int reverbLatencySamples(const ReverbEffect&, double) noexcept { return 0; }

void ReverbProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 && std::isfinite(sampleRate) ? sampleRate : 48000.0;
    for (int i = 0; i < kCombs; ++i) {
        combL_[i].buffer.assign(static_cast<std::size_t>(scaled(kCombTuning[i], sampleRate_)), 0.0f);
        combR_[i].buffer.assign(static_cast<std::size_t>(scaled(kCombTuning[i] + kStereoSpread, sampleRate_)), 0.0f);
    }
    for (int i = 0; i < kAllpasses; ++i) {
        allpassL_[i].buffer.assign(static_cast<std::size_t>(scaled(kAllpassTuning[i], sampleRate_)), 0.0f);
        allpassR_[i].buffer.assign(static_cast<std::size_t>(scaled(kAllpassTuning[i] + kStereoSpread, sampleRate_)), 0.0f);
    }
    preCapacity_ = static_cast<int>(std::ceil(sampleRate_ * kReverbMaxPreDelayMs * 0.001)) + 4;
    preDelay_.assign(static_cast<std::size_t>(preCapacity_), 0.0f);
    feedback_.setTime(sampleRate_, 30.0f);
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
        for (int i = 0; i < kCombs; ++i) {
            std::fill(combL_[i].buffer.begin(), combL_[i].buffer.end(), 0.0f);
            std::fill(combR_[i].buffer.begin(), combR_[i].buffer.end(), 0.0f);
            combL_[i].store = combR_[i].store = 0.0f;
        }
        for (int i = 0; i < kAllpasses; ++i) {
            std::fill(allpassL_[i].buffer.begin(), allpassL_[i].buffer.end(), 0.0f);
            std::fill(allpassR_[i].buffer.begin(), allpassR_[i].buffer.end(), 0.0f);
        }
        std::fill(preDelay_.begin(), preDelay_.end(), 0.0f);
    }
    wasBypassed_ = effect_.bypassed;
}

void ReverbProcessor::reset() noexcept {
    for (int i = 0; i < kCombs; ++i) {
        std::fill(combL_[i].buffer.begin(), combL_[i].buffer.end(), 0.0f);
        std::fill(combR_[i].buffer.begin(), combR_[i].buffer.end(), 0.0f);
        combL_[i].index = combR_[i].index = 0;
        combL_[i].store = combR_[i].store = 0.0f;
    }
    for (int i = 0; i < kAllpasses; ++i) {
        std::fill(allpassL_[i].buffer.begin(), allpassL_[i].buffer.end(), 0.0f);
        std::fill(allpassR_[i].buffer.begin(), allpassR_[i].buffer.end(), 0.0f);
        allpassL_[i].index = allpassR_[i].index = 0;
    }
    std::fill(preDelay_.begin(), preDelay_.end(), 0.0f);
    preWrite_ = 0;
    feedback_.reset();
    damping_.reset();
    width_.reset();
    mix_.reset();
    preDelaySamples_.reset();
}

void ReverbProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed || preCapacity_ <= 0) return;
    const float size = std::clamp(fx::sanitize(effect_.size), 0.0f, 1.0f);
    feedback_.setTarget(kRoomBase + size * kRoomRange);
    damping_.setTarget(std::clamp(fx::sanitize(effect_.damping), 0.0f, 1.0f) * kDampScale);
    width_.setTarget(std::clamp(fx::sanitize(effect_.width), 0.0f, 1.0f));
    mix_.setTarget(std::clamp(fx::sanitize(effect_.mix), 0.0f, 1.0f));
    const float preMs = std::clamp(fx::sanitize(effect_.preDelayMs), 0.0f, kReverbMaxPreDelayMs);
    preDelaySamples_.setTarget(preMs * 0.001f * static_cast<float>(sampleRate_));
    const float maxRead = static_cast<float>(preCapacity_ - 2);

    for (int n = 0; n < frames; ++n) {
        const float inL = fx::sanitize(left[n]);
        const float inR = fx::sanitize(right[n]);
        const float feedback = feedback_.next();
        const float damp1 = damping_.next();
        const float damp2 = 1.0f - damp1;
        const float width = width_.next();
        const float mix = mix_.next();
        const float preSamples = std::min(preDelaySamples_.next(), maxRead);

        // Pre-delay on the mono sum, linearly interpolated.
        preDelay_[static_cast<std::size_t>(preWrite_)] = (inL + inR) * 0.5f;
        float readPos = static_cast<float>(preWrite_) - preSamples;
        if (readPos < 0.0f) readPos += static_cast<float>(preCapacity_);
        int i0 = static_cast<int>(readPos);
        if (i0 >= preCapacity_) i0 -= preCapacity_;
        int i1 = i0 + 1;
        if (i1 >= preCapacity_) i1 = 0;
        const float frac = readPos - static_cast<float>(i0);
        const float delayed = preDelay_[static_cast<std::size_t>(i0)] * (1.0f - frac)
                              + preDelay_[static_cast<std::size_t>(i1)] * frac;
        if (++preWrite_ >= preCapacity_) preWrite_ = 0;

        const float x = delayed * kInputGain;
        float outL = 0.0f;
        float outR = 0.0f;
        for (int i = 0; i < kCombs; ++i) {
            Comb& cl = combL_[i];
            const float yl = cl.buffer[static_cast<std::size_t>(cl.index)];
            cl.store = fx::flushDenormal(yl * damp2 + cl.store * damp1);
            cl.buffer[static_cast<std::size_t>(cl.index)] = fx::flushDenormal(x + cl.store * feedback);
            if (++cl.index >= static_cast<int>(cl.buffer.size())) cl.index = 0;
            outL += yl;
            Comb& cr = combR_[i];
            const float yr = cr.buffer[static_cast<std::size_t>(cr.index)];
            cr.store = fx::flushDenormal(yr * damp2 + cr.store * damp1);
            cr.buffer[static_cast<std::size_t>(cr.index)] = fx::flushDenormal(x + cr.store * feedback);
            if (++cr.index >= static_cast<int>(cr.buffer.size())) cr.index = 0;
            outR += yr;
        }
        for (int i = 0; i < kAllpasses; ++i) {
            Allpass& al = allpassL_[i];
            const float bl = al.buffer[static_cast<std::size_t>(al.index)];
            const float ol = bl - outL;
            al.buffer[static_cast<std::size_t>(al.index)] = fx::flushDenormal(outL + bl * kAllpassFeedback);
            if (++al.index >= static_cast<int>(al.buffer.size())) al.index = 0;
            outL = ol;
            Allpass& ar = allpassR_[i];
            const float br = ar.buffer[static_cast<std::size_t>(ar.index)];
            const float orr = br - outR;
            ar.buffer[static_cast<std::size_t>(ar.index)] = fx::flushDenormal(outR + br * kAllpassFeedback);
            if (++ar.index >= static_cast<int>(ar.buffer.size())) ar.index = 0;
            outR = orr;
        }
        const float wet1 = width * 0.5f + 0.5f;
        const float wet2 = (1.0f - width) * 0.5f;
        const float wetL = (outL * wet1 + outR * wet2) * kWetScale;
        const float wetR = (outR * wet1 + outL * wet2) * kWetScale;
        left[n] = inL * (1.0f - mix) + wetL * mix;
        right[n] = inR * (1.0f - mix) + wetR * mix;
    }
}

} // namespace pluginrack
