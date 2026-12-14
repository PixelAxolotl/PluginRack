#include "pluginrack/AutoTrim.h"

#include <algorithm>
#include <cmath>

namespace pluginrack {

namespace {
constexpr double kAbsoluteGateLufs = -60.0;
constexpr double kRelativeGateLu = 10.0;
constexpr double kLufsOffset = -0.691;

double powerToLufs(double power) { return kLufsOffset + 10.0 * std::log10(power); }
double lufsToPower(double lufs) { return std::pow(10.0, (lufs - kLufsOffset) / 10.0); }
} // namespace

void AutoTrimLearner::start(double sampleRate, float currentTrimDb, const AutoTrimSettings& settings) {
    settings_ = settings;
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    startTrimDb_ = std::isfinite(currentTrimDb) ? currentTrimDb : 0.0f;
    meter_.reset();
    elapsedFrames_ = 0;
    const double seconds = std::clamp<double>(settings_.durationSeconds, 1.0, 60.0);
    targetFrames_ = static_cast<std::size_t>(seconds * sampleRate_);
    binFrames_ = std::max<std::size_t>(1, static_cast<std::size_t>(kBinSeconds * sampleRate_));
    warmupFrames_ = static_cast<std::size_t>(kWarmupSeconds * sampleRate_);
    binFill_ = 0;
    binPower_ = 0.0;
    peak_ = 0.0f;
    bins_.clear();
    bins_.reserve(static_cast<std::size_t>(seconds / kBinSeconds) + 2);
    active_ = true;
}

float AutoTrimLearner::progress() const noexcept {
    if (!active_ || targetFrames_ == 0) return 0.0f;
    return std::min(1.0f, static_cast<float>(static_cast<double>(elapsedFrames_)
                                             / static_cast<double>(targetFrames_)));
}

void AutoTrimLearner::feed(const float* left, const float* right, int frames) noexcept {
    if (!active_ || frames <= 0 || elapsedFrames_ >= targetFrames_) return;
    // Slice at bin boundaries so every bin averages exactly binFrames_ samples.
    int offset = 0;
    while (offset < frames && elapsedFrames_ < targetFrames_) {
        const std::size_t room = binFrames_ - binFill_;
        const int n = static_cast<int>(std::min<std::size_t>(room, static_cast<std::size_t>(frames - offset)));
        const float* l = left != nullptr ? left + offset : nullptr;
        const float* r = right != nullptr ? right + offset : nullptr;
        meter_.process(l, r, n, sampleRate_);
        for (int i = 0; i < n; ++i) {
            if (l != nullptr && std::isfinite(l[i])) peak_ = std::max(peak_, std::fabs(l[i]));
            if (r != nullptr && std::isfinite(r[i])) peak_ = std::max(peak_, std::fabs(r[i]));
        }
        binPower_ += meter_.lastBlockPower() * n;
        binFill_ += static_cast<std::size_t>(n);
        elapsedFrames_ += static_cast<std::size_t>(n);
        offset += n;
        if (binFill_ >= binFrames_) {
            if (elapsedFrames_ > warmupFrames_) bins_.push_back(binPower_ / static_cast<double>(binFill_));
            binFill_ = 0;
            binPower_ = 0.0;
        }
    }
}

AutoTrimResult AutoTrimLearner::result() const {
    AutoTrimResult out;
    if (!complete()) return out;

    const double absGate = lufsToPower(kAbsoluteGateLufs);
    double sum = 0.0;
    std::size_t count = 0;
    for (const double p : bins_) {
        if (p > absGate) { sum += p; ++count; }
    }
    if (count < static_cast<std::size_t>(kMinGatedBins)) return out;
    const double relGate = (sum / static_cast<double>(count)) * std::pow(10.0, -kRelativeGateLu / 10.0);
    sum = 0.0;
    count = 0;
    for (const double p : bins_) {
        if (p > absGate && p > relGate) { sum += p; ++count; }
    }
    if (count < static_cast<std::size_t>(kMinGatedBins) || !(peak_ > 0.0f)) return out;

    out.valid = true;
    out.measuredLufs = static_cast<float>(powerToLufs(sum / static_cast<double>(count)));
    out.peakDbfs = 20.0f * std::log10(peak_);
    out.idealTrimDb = startTrimDb_ + (settings_.targetLufs - out.measuredLufs);

    float wanted = out.idealTrimDb;
    const float peakLimitedTrim = startTrimDb_ + (settings_.peakCeilingDbfs - out.peakDbfs);
    if (wanted > peakLimitedTrim) {
        wanted = peakLimitedTrim;
        out.limitedByPeak = true;
    }
    out.trimDb = std::clamp(wanted, settings_.minTrimDb, settings_.maxTrimDb);
    if (wanted < settings_.minTrimDb) {
        out.outOfRange = true;
        out.shortfallDb = wanted - settings_.minTrimDb;
    } else if (wanted > settings_.maxTrimDb) {
        out.outOfRange = true;
        out.shortfallDb = wanted - settings_.maxTrimDb;
    }
    out.peakAboveCeiling = out.peakDbfs + (out.trimDb - startTrimDb_) > settings_.peakCeilingDbfs + 0.05f;
    return out;
}

} // namespace pluginrack
