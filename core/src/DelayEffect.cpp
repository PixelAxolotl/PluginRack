#include "pluginrack/DelayEffect.h"

#include <algorithm>
#include <cmath>

namespace pluginrack {

DelayEffect makeDefaultDelayEffect(std::uint32_t id) {
    DelayEffect effect;
    effect.id = id;
    return effect;
}

std::vector<DelayEffect> defaultDelayEffects() { return {makeDefaultDelayEffect(1)}; }

int delayLatencySamples(const DelayEffect&, double) noexcept { return 0; }

void DelayProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 && std::isfinite(sampleRate) ? sampleRate : 48000.0;
    capacity_ = static_cast<int>(std::ceil(sampleRate_ * kDelayMaxTimeMs * 0.001)) + 4;
    ringL_.assign(static_cast<std::size_t>(capacity_), 0.0f);
    ringR_.assign(static_cast<std::size_t>(capacity_), 0.0f);
    time_.setTime(sampleRate_, 40.0f);
    mix_.setTime(sampleRate_, 10.0f);
    feedback_.setTime(sampleRate_, 10.0f);
    reset();
    designFilters();
}

void DelayProcessor::setEffect(const DelayEffect& effect) {
    effect_ = effect;
    // Coming back from bypass must not replay a stale tail.
    if (wasBypassed_ && !effect_.bypassed) {
        std::fill(ringL_.begin(), ringL_.end(), 0.0f);
        std::fill(ringR_.begin(), ringR_.end(), 0.0f);
        for (int c = 0; c < 2; ++c) hpS1_[c] = hpS2_[c] = lpS1_[c] = lpS2_[c] = 0.0f;
    }
    wasBypassed_ = effect_.bypassed;
    designFilters();
}

void DelayProcessor::reset() noexcept {
    std::fill(ringL_.begin(), ringL_.end(), 0.0f);
    std::fill(ringR_.begin(), ringR_.end(), 0.0f);
    write_ = 0;
    for (int c = 0; c < 2; ++c) hpS1_[c] = hpS2_[c] = lpS1_[c] = lpS2_[c] = 0.0f;
    time_.reset();
    mix_.reset();
    feedback_.reset();
}

void DelayProcessor::designFilters() {
    const float low = std::clamp(effect_.lowCutHz, kDelayMinLowCutHz, kDelayMaxLowCutHz);
    const float high = std::clamp(effect_.highCutHz, kDelayMinHighCutHz, kDelayMaxHighCutHz);
    // The ends of each range mean "off", so a default delay is not coloured.
    lowCutOn_ = low > kDelayMinLowCutHz + 0.5f;
    highCutOn_ = high < kDelayMaxHighCutHz - 0.5f;
    highPass_ = dsp::highPass(low, sampleRate_);
    lowPass_ = dsp::lowPass(high, sampleRate_);
}

void DelayProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed || capacity_ <= 0) return;
    const float timeSamples = std::clamp(effect_.timeMs, kDelayMinTimeMs, kDelayMaxTimeMs)
                              * 0.001f * static_cast<float>(sampleRate_);
    time_.setTarget(timeSamples);
    mix_.setTarget(std::clamp(fx::sanitize(effect_.mix), 0.0f, 1.0f));
    feedback_.setTarget(std::clamp(fx::sanitize(effect_.feedback), 0.0f, kDelayMaxFeedback));
    const bool pingPong = effect_.pingPong;
    const float maxRead = static_cast<float>(capacity_ - 2);
    for (int i = 0; i < frames; ++i) {
        const float inL = dsp::soundOrSilence(left[i]);
        const float inR = dsp::soundOrSilence(right[i]);
        const float t = std::min(time_.next(), maxRead);
        const float fb = feedback_.next();
        const float mix = mix_.next();
        // Linear-interpolated read, t samples behind the write head.
        float readPos = static_cast<float>(write_) - t;
        if (readPos < 0.0f) readPos += static_cast<float>(capacity_);
        int idx0 = static_cast<int>(readPos);
        const float frac = readPos - static_cast<float>(idx0);
        if (idx0 >= capacity_) idx0 -= capacity_;
        int idx1 = idx0 + 1;
        if (idx1 >= capacity_) idx1 = 0;
        const float wetL = ringL_[static_cast<std::size_t>(idx0)] * (1.0f - frac)
                           + ringL_[static_cast<std::size_t>(idx1)] * frac;
        const float wetR = ringR_[static_cast<std::size_t>(idx0)] * (1.0f - frac)
                           + ringR_[static_cast<std::size_t>(idx1)] * frac;
        float fbL = wetL;
        float fbR = wetR;
        if (lowCutOn_) {
            fbL = dsp::applyBiquadSample(fbL, highPass_, hpS1_[0], hpS2_[0]);
            fbR = dsp::applyBiquadSample(fbR, highPass_, hpS1_[1], hpS2_[1]);
        }
        if (highCutOn_) {
            fbL = dsp::applyBiquadSample(fbL, lowPass_, lpS1_[0], lpS2_[0]);
            fbR = dsp::applyBiquadSample(fbR, lowPass_, lpS1_[1], lpS2_[1]);
        }
        float writeL;
        float writeR;
        if (pingPong) {
            // Mono input enters the left line; each repeat hops to the other side.
            writeL = (inL + inR) * 0.5f + fbR * fb;
            writeR = fbL * fb;
        } else {
            writeL = inL + fbL * fb;
            writeR = inR + fbR * fb;
        }
        ringL_[static_cast<std::size_t>(write_)] = fx::flushDenormal(writeL);
        ringR_[static_cast<std::size_t>(write_)] = fx::flushDenormal(writeR);
        if (++write_ >= capacity_) write_ = 0;
        left[i] = inL * (1.0f - mix) + wetL * mix;
        right[i] = inR * (1.0f - mix) + wetR * mix;
    }
}

} // namespace pluginrack
