#include "pluginrack/EffectVisuals.h"

#include <algorithm>
#include <cmath>

#include "pluginrack/DspMath.h"

namespace pluginrack {

ReverbDecayProfile reverbDecayProfile(const ReverbEffect& effect, int tailPoints) {
    ReverbDecayProfile profile;
    profile.preDelayMs = std::clamp(fx::sanitize(effect.preDelayMs), 0.0f, kReverbMaxPreDelayMs);
    profile.rt60Seconds = reverbRt60Seconds(effect.size);
    profile.brightness = 1.0f - std::clamp(fx::sanitize(effect.damping), 0.0f, 1.0f);
    profile.width = std::clamp(fx::sanitize(effect.width), 0.0f, 1.0f);
    // Same cross-feed as the processor's wet1 / wet2.
    profile.tailLeft = profile.width * 0.5f + 0.5f;
    profile.tailRight = (1.0f - profile.width) * 0.5f;

    profile.early.reserve(kReverbEarlyTapCount);
    for (int t = 0; t < kReverbEarlyTapCount; ++t) {
        ReverbEarlyBar bar;
        bar.timeMs = profile.preDelayMs + kReverbEarlyTapMs[t];
        bar.level = std::pow(kReverbEarlyTapDecay, static_cast<float>(t));
        reverbEarlyTapWeights(t, bar.left, bar.right);
        profile.early.push_back(bar);
    }
    profile.tailStartMs = profile.preDelayMs + kReverbEarlyTapMs[kReverbEarlyTapCount - 1];
    profile.totalMs = profile.tailStartMs + profile.rt60Seconds * 1000.0f;

    const int n = std::max(2, tailPoints);
    profile.tailDb.resize(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i)
        profile.tailDb[static_cast<std::size_t>(i)] =
            -60.0f * static_cast<float>(i) / static_cast<float>(n - 1);
    return profile;
}

std::vector<DelayRepeat> delayRepeatProfile(const DelayEffect& effect) {
    const float timeMs = std::clamp(fx::sanitize(effect.timeMs), kDelayMinTimeMs, kDelayMaxTimeMs);
    const float feedback = std::clamp(fx::sanitize(effect.feedback), 0.0f, kDelayMaxFeedback);
    const float low = std::clamp(fx::sanitize(effect.lowCutHz), kDelayMinLowCutHz, kDelayMaxLowCutHz);
    const float high = std::clamp(fx::sanitize(effect.highCutHz), kDelayMinHighCutHz, kDelayMaxHighCutHz);
    // Per-pass keep factors; the ends of each range mean "filter off" like in
    // the processor.
    const bool lowCutOn = low > kDelayMinLowCutHz + 0.5f;
    const bool highCutOn = high < kDelayMaxHighCutHz - 0.5f;
    const float keepHigh = highCutOn
        ? std::clamp(std::log(high / kDelayMinHighCutHz) / std::log(kDelayMaxHighCutHz / kDelayMinHighCutHz), 0.0f, 1.0f)
        : 1.0f;
    const float keepLow = lowCutOn
        ? 1.0f - std::clamp(std::log(low / kDelayMinLowCutHz) / std::log(kDelayMaxLowCutHz / kDelayMinLowCutHz), 0.0f, 1.0f)
        : 1.0f;

    std::vector<DelayRepeat> repeats;
    float level = 1.0f;
    for (int k = 1; k <= kDelayMaxRepeats; ++k) {
        const float levelDb = level > 0.0f ? 20.0f * std::log10(level) : -200.0f;
        if (k > 1 && levelDb < kDelayRepeatFloorDb) break;
        DelayRepeat r;
        r.index = k;
        r.timeMs = timeMs * static_cast<float>(k);
        r.level = level;
        r.levelDb = levelDb;
        // Ping-pong: the input enters the left line, every repeat hops sides.
        r.side = effect.pingPong ? ((k & 1) ? DelayRepeatSide::Left : DelayRepeatSide::Right)
                                 : DelayRepeatSide::Both;
        r.brightness = std::pow(keepHigh, static_cast<float>(k - 1));
        r.thinness = 1.0f - std::pow(keepLow, static_cast<float>(k - 1));
        repeats.push_back(r);
        level *= feedback;
    }
    return repeats;
}

float saturationTransfer(const SaturationEffect& effect, float x) noexcept {
    const float drive = dsp::dbToGain(std::clamp(fx::sanitize(effect.driveDb), kSaturationMinDriveDb, kSaturationMaxDriveDb));
    const float outGain = dsp::dbToGain(std::clamp(fx::sanitize(effect.outputDb), kSaturationMinOutputDb, kSaturationMaxOutputDb));
    const float mix = std::clamp(fx::sanitize(effect.mix), 0.0f, 1.0f);
    const float wet = saturationShape(effect.curve, x * drive) * outGain;
    return x * (1.0f - mix) + wet * mix;
}

std::vector<float> saturationCurve(const SaturationEffect& effect, int n) {
    const int count = std::max(2, n);
    std::vector<float> out(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const float x = -1.0f + 2.0f * static_cast<float>(i) / static_cast<float>(count - 1);
        out[static_cast<std::size_t>(i)] = saturationTransfer(effect, x);
    }
    return out;
}

} // namespace pluginrack
