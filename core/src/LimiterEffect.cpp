#include "pluginrack/LimiterEffect.h"

#include "pluginrack/DspMath.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace pluginrack {

using dsp::Quad;

LimiterEffect makeDefaultLimiterEffect(std::uint32_t id) {
    LimiterEffect effect;
    effect.id = id;
    return effect;
}

std::vector<LimiterEffect> defaultLimiterEffects() { return {makeDefaultLimiterEffect(1)}; }

// Processing delay of the limiter's look-ahead line, shared by the processor
// and every latency-compensation caller (mixer strip latency, live engine taps)
// so the reported latency can never drift from the delay actually applied.
// A bypassed limiter reports 0: process() returns early and the line is bypassed.
// A non-positive or non-finite rate has no delay line yet, so it also reports 0.
int limiterLatencySamples(const LimiterEffect& effect, double sampleRate) noexcept {
    if (effect.bypassed || !(sampleRate > 0.0) || !std::isfinite(sampleRate)) {
        return 0;
    }
    const float ms = std::clamp(effect.lookaheadMs, 0.0f, 10.0f);
    return static_cast<int>(std::lround(static_cast<double>(ms) * 0.001 * sampleRate));
}

void LimiterProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    ensureDelay();
    designTruePeakKernel();
    input_.setTime(sampleRate_, 10.0f);
    reset();
}

void LimiterProcessor::setEffect(const LimiterEffect& effect) {
    const bool waking = effect_.bypassed && !effect.bypassed;
    effect_ = effect;
    ensureDelay();
    // The look-ahead line stands still while bypassed. Its content is as old
    // as the bypass, so drop it instead of playing it back.
    if (waking) reset();
}

void LimiterProcessor::reset() noexcept {
    input_.reset();
    gain_ = 1.0f; reductionDb_ = 0.0f;
    windowHead_ = 0;
    windowCount_ = 0;
    frameCounter_ = 0;
    delayWrite_ = 0;
    for (auto& v : delayL_) v = 0.0f;
    for (auto& v : delayR_) v = 0.0f;
    for (auto& v : historyL_) v = 0.0f;
    for (auto& v : historyR_) v = 0.0f;
}

int LimiterProcessor::lookaheadSamples() const noexcept {
    return limiterLatencySamples(effect_, sampleRate_);
}

// Builds a four-phase windowed-sinc interpolator. Each phase evaluates one
// sub-sample position inside the sample period that just closed, centred in
// the tap window so the estimate is symmetric. Because the evaluation is
// centred, the detector sees the peak about kTruePeakTaps/2 samples late; the
// look-ahead line still gives it that much notice before the peak leaves, so
// the audio path, its delay and the reported latency are untouched.
void LimiterProcessor::designTruePeakKernel() {
    truePeakReach_ = 1.0f;
    constexpr double taps = static_cast<double>(kTruePeakTaps);
    constexpr double centre = (kTruePeakTaps - 1) * 0.5;
    constexpr double twoPi = 2.0 * dsp::kPi;
    for (int phase = 0; phase < kTruePeakPhases; ++phase) {
        const double target = centre + (static_cast<double>(phase) - 1.5) * 0.25;
        double sum = 0.0;
        for (int tap = 0; tap < kTruePeakTaps; ++tap) {
            const double distance = static_cast<double>(tap) - target;
            const double sinc = std::abs(distance) < 1.0e-9
                ? 1.0
                : std::sin(dsp::kPi * distance) / (dsp::kPi * distance);
            // Blackman window over the tap span keeps the stop band clean
            // enough that ringing does not invent peaks on ordinary material.
            const double window = 0.42 -
                0.5 * std::cos(twoPi * static_cast<double>(tap) / (taps - 1.0)) +
                0.08 * std::cos(2.0 * twoPi * static_cast<double>(tap) / (taps - 1.0));
            truePeakKernel_[phase][tap] = static_cast<float>(sinc * window);
            sum += sinc * window;
        }
        // Unity DC gain: a steady level must read as itself.
        const float scale = static_cast<float>(1.0 / sum);
        float reach = 0.0f;
        for (int tap = 0; tap < kTruePeakTaps; ++tap) {
            truePeakKernel_[phase][tap] *= scale;
            reach += std::fabs(truePeakKernel_[phase][tap]);
        }
        truePeakReach_ = std::max(truePeakReach_, reach * 1.0001f); // with room for rounding
    }
}

void LimiterProcessor::ensureDelay() {
    const int need = lookaheadSamples() + 2;
    if (need <= delayCapacity_) return;
    delayL_.assign(static_cast<std::size_t>(need), 0.0f);
    delayR_.assign(static_cast<std::size_t>(need), 0.0f);
    windowGain_.assign(static_cast<std::size_t>(need), 1.0f);
    windowAt_.assign(static_cast<std::size_t>(need), 0);
    windowHead_ = 0;
    windowCount_ = 0;
    delayCapacity_ = need;
    delayWrite_ = 0;
}

// Adds the gain the newest sample needs and returns the lowest gain any sample
// still in the look-ahead line needs. Every sample enters and leaves the ring
// once, so the cost per sample stays constant however long the look-ahead is.
float LimiterProcessor::pushNeededGain(float needed, int lookahead) noexcept {
    const int cap = delayCapacity_;
    const std::uint32_t now = frameCounter_++;
    const auto slot = [this, cap](int offset) {
        const int index = windowHead_ + offset;
        return static_cast<std::size_t>(index >= cap ? index - cap : index);
    };
    // Unsigned difference: correct across the counter's wrap.
    while (windowCount_ > 0
           && now - windowAt_[slot(0)] > static_cast<std::uint32_t>(lookahead)) {
        if (++windowHead_ >= cap) windowHead_ = 0;
        --windowCount_;
    }
    // Samples under the ceiling never bound the gain, so they are not stored:
    // an empty ring means nothing in the line needs reduction.
    if (needed >= 1.0f) return windowCount_ > 0 ? windowGain_[slot(0)] : 1.0f;
    // An older sample that needs less reduction can never be the minimum again.
    while (windowCount_ > 0 && windowGain_[slot(windowCount_ - 1)] >= needed) --windowCount_;
    windowGain_[slot(windowCount_)] = needed;
    windowAt_[slot(windowCount_)] = now;
    ++windowCount_;
    return windowGain_[slot(0)];
}

void LimiterProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed) return;
    if (delayCapacity_ <= 0) ensureDelay();
    if (truePeakReach_ <= 0.0f) designTruePeakKernel();
    input_.setTarget(dsp::dbToGain(std::clamp(fx::sanitize(effect_.inputGainDb), -48.0f, 48.0f)));
    const float ceilingGain = dsp::dbToGain(std::clamp(effect_.ceilingDb, -12.0f, 0.0f));
    const float release = dsp::smoothingCoeff(sampleRate_, std::clamp(effect_.releaseMs, 1.0f, 2000.0f));
    const int la = lookaheadSamples();
    for (int count = 0; frames > 0; frames -= count, left += count, right += count) {
        count = std::min(frames, kRun);
        // Sanitize before the delay ring: one NaN would otherwise circulate
        // through the look-ahead line long after the input is clean again.
        dsp::copySound(left, left, count);
        dsp::copySound(right, right, count);
        float inputGain[kRun];
        input_.next(inputGain, count);
        for (int i = 0; i < count; ++i) left[i] *= inputGain[i];
        for (int i = 0; i < count; ++i) right[i] *= inputGain[i];
        processRun(left, right, count, ceilingGain, release, la);
    }
    // The reduction meter is UI only: one log10 per block, not per sample.
    // gain_ after the loop is the gain the last emitted frame used, which is
    // exactly what the old per-sample write left in the meter.
    reductionDb_ = -dsp::gainToDb(gain_);
}

void LimiterProcessor::processRun(float* left, float* right, int frames, float ceiling, float release,
                                  int lookahead) noexcept {
    // The stretch with the samples before it in front, and zeros behind it: the
    // detector takes four samples at a time.
    struct Line {
        float samples[kTruePeakTaps + kRun + Quad::kSize];
        float* now() noexcept { return samples + kTruePeakTaps; }
        Line(const float* before, const float* in, int count) noexcept {
            std::copy_n(before, kTruePeakTaps, samples);
            std::copy_n(in, count, now());
            std::fill_n(now() + count, Quad::kSize, 0.0f);
        }
    };
    Line inL(historyL_, left, frames);
    Line inR(historyR_, right, frames);
    std::copy_n(inL.samples + frames, kTruePeakTaps, historyL_);
    std::copy_n(inR.samples + frames, kTruePeakTaps, historyR_);

    Quad highest = Quad::all(0.0f);
    for (int i = 0; i < kTruePeakTaps + frames; i += Quad::kSize)
        highest = Quad::max(highest, Quad::max(Quad::load(inL.samples + i).abs(), Quad::load(inR.samples + i).abs()));
    float lanes[Quad::kSize];
    highest.store(lanes);
    const float loudest = *std::max_element(std::begin(lanes), std::end(lanes));

    // Most of the time nothing comes near the ceiling, not even between two
    // samples, and nothing in the line needs reduction any more.
    const bool harmless = loudest * truePeakReach_ <= ceiling;
    float level[kRun + Quad::kSize];
    if (!harmless) {
        // The detector reads the 4x interpolated peak, not just the sample peak,
        // so a peak that only exists between two samples still opens the gain.
        for (int i = 0; i < frames; i += Quad::kSize) {
            const float* const l = inL.now() + i;
            const float* const r = inR.now() + i;
            Quad peak = Quad::max(Quad::load(l).abs(), Quad::load(r).abs());
            for (const auto& kernel : truePeakKernel_) {
                Quad sumL = Quad::all(kernel[0]) * Quad::load(l);
                Quad sumR = Quad::all(kernel[0]) * Quad::load(r);
                for (int tap = 1; tap < kTruePeakTaps; ++tap) {
                    sumL = sumL + Quad::all(kernel[tap]) * Quad::load(l - tap);
                    sumR = sumR + Quad::all(kernel[tap]) * Quad::load(r - tap);
                }
                peak = Quad::max(peak, Quad::max(sumL.abs(), sumR.abs()));
            }
            peak.store(level + i);
        }
    }

    // The detector reads the newest sample while the output leaves through the
    // delay line, so a gain change lands exactly `lookahead` samples early.
    const int cap = delayCapacity_;
    float* const ringL = delayL_.data();
    float* const ringR = delayR_.data();
    int write = delayWrite_;
    float gain = gain_;
    const bool idle = harmless && windowCount_ == 0;
    if (idle) frameCounter_ += static_cast<std::uint32_t>(frames);
    for (int i = 0; i < frames; ++i) {
        ringL[write] = inL.now()[i];
        ringR[write] = inR.now()[i];
        int read = write - lookahead;
        if (read < 0) read += cap;
        if (++write >= cap) write = 0;
        // Attack instantly (lookahead gives the warning). A peak seen now
        // leaves the delay line `lookahead` samples later, so the gain may only
        // rise as far as every peak still in the line allows. That holds it down
        // for one peak and for a smaller one following it.
        float targetGain = 1.0f;
        if (!idle) {
            const bool over = !harmless && level[i] > ceiling && level[i] > 1.0e-8f;
            targetGain = pushNeededGain(over ? std::min(1.0f, ceiling / level[i]) : 1.0f, lookahead);
        }
        gain = targetGain <= gain ? targetGain : gain + (targetGain - gain) * release;
        left[i] = ringL[read] * gain;
        right[i] = ringR[read] * gain;
    }
    dsp::flushState(gain);
    gain_ = gain;
    delayWrite_ = write;
}

} // namespace pluginrack
