#pragma once

#include <cstddef>
#include <vector>

#include "pluginrack/LoudnessMeter.h"

namespace pluginrack {

struct AutoTrimSettings {
    float targetLufs = -18.0f;
    float peakCeilingDbfs = -3.0f;
    float durationSeconds = 10.0f;
    float minTrimDb = -12.0f;
    float maxTrimDb = 12.0f;
};

struct AutoTrimResult {
    // False when the capture held too little signal to measure (silence, or
    // the learn window was cut short). Every other field is then meaningless.
    bool valid = false;
    // Loudness of the capture (gated, see AutoTrimLearner) and its sample peak,
    // both measured at the trim that was in effect while learning.
    float measuredLufs = 0.0f;
    float peakDbfs = 0.0f;
    // Trim that would hit the target exactly, before the peak cap and range.
    float idealTrimDb = 0.0f;
    // Trim to apply: idealTrimDb capped by the peak ceiling, then clamped to
    // [minTrimDb, maxTrimDb].
    float trimDb = 0.0f;
    // The peak ceiling, not the loudness target, set the trim.
    bool limitedByPeak = false;
    // The needed correction (after the peak cap) lies outside the trim range
    // and trimDb was clamped to the nearest end.
    bool outOfRange = false;
    // How far past the range the needed correction is, in dB (signed).
    float shortfallDb = 0.0f;
    // Even at the applied trim the peak sits above the ceiling (the range
    // floor was reached while the source was too hot).
    bool peakAboveCeiling = false;
};

// Learns a mic trim from live audio. Feed the signal as it reaches the strip
// chain (after the current trim) together with that trim; ask for the result
// once progress() reaches 1. Loudness is the K-weighted level from
// LoudnessMeter (its unsmoothed per-block power), averaged over 100 ms bins and gated like BS.1770 integrated
// loudness (absolute -60 LUFS, relative -10 LU) so pauses between phrases do
// not drag the estimate down. Peak is the sample peak. Not thread-safe.
class AutoTrimLearner {
public:
    static constexpr double kBinSeconds = 0.1;
    // Bins that end before this are ignored while the meter's window fills.
    static constexpr double kWarmupSeconds = 0.5;
    static constexpr int kMinGatedBins = 10;
    // Longest supported learn window; the bin buffer is sized for it up front
    // so start()/feed() never allocate (safe to run on the audio thread).
    static constexpr double kMaxDurationSeconds = 60.0;

    AutoTrimLearner() { bins_.reserve(static_cast<std::size_t>(kMaxDurationSeconds / kBinSeconds) + 4); }

    void start(double sampleRate, float currentTrimDb, const AutoTrimSettings& settings = {});
    void feed(const float* left, const float* right, int frames) noexcept;
    bool active() const noexcept { return active_; }
    bool complete() const noexcept { return active_ && elapsedFrames_ >= targetFrames_; }
    float progress() const noexcept;
    AutoTrimResult result() const;
    void cancel() noexcept { active_ = false; }

private:
    AutoTrimSettings settings_;
    LoudnessMeter meter_;
    double sampleRate_ = 48000.0;
    float startTrimDb_ = 0.0f;
    bool active_ = false;
    std::size_t elapsedFrames_ = 0;
    std::size_t targetFrames_ = 0;
    std::size_t binFrames_ = 1;
    std::size_t binFill_ = 0;
    std::size_t warmupFrames_ = 0;
    double binPower_ = 0.0;
    float peak_ = 0.0f;
    std::vector<double> bins_;  // mean power per finished bin
};

} // namespace pluginrack
