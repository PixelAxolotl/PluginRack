#pragma once

#include "LoudnessMeter.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace pluginrack {

// Integrated loudness (EBU R128 / BS.1770 gating) and loudness range
// (EBU Tech 3342) from a stream of K-weighted block powers.
//
// The stream is cut into 100 ms sub-blocks. Momentary loudness (400 ms, the
// mean of 4 sub-blocks, i.e. 75% overlap) feeds the integrated gate: absolute
// gate -70 LUFS, then a relative gate 10 LU under the mean of what passed.
// Short-term loudness (3 s, 30 sub-blocks) feeds LRA: absolute gate -70 LUFS,
// relative gate 20 LU under the mean, then the 10th-to-95th percentile spread.
//
// Both are kept as fixed 0.1 LU histograms, so nothing allocates and the
// memory is bounded however long the programme runs.
//
// The block power is whatever LoudnessMeter measures, so the scale is the one
// the strip's LUFS readout already uses.
class LoudnessStats {
public:
    static constexpr double kSubBlockSeconds = 0.1;
    static constexpr int kMomentarySubBlocks = 4;
    static constexpr int kShortTermSubBlocks = 30;
    static constexpr float kAbsoluteGateLufs = -70.0f;
    static constexpr float kMinLufs = -70.0f;
    static constexpr float kMaxLufs = 10.0f;
    static constexpr int kBinsPerLu = 10;
    static constexpr int kBins = static_cast<int>((kMaxLufs - kMinLufs)) * kBinsPerLu;

    void reset() noexcept {
        integrated_ = Histogram{};
        range_ = Histogram{};
        ring_.fill(0.0);
        ringPos_ = 0;
        ringFilled_ = 0;
        acc_ = 0.0;
        subFilled_ = 0;
    }

    // Feeds one render block's mean K-weighted power. Returns true when at
    // least one sub-block completed (the published numbers may have moved).
    bool addBlock(double meanPower, int frames, double sampleRate) noexcept {
        if (frames <= 0 || sampleRate <= 0.0) return false;
        const auto target = static_cast<std::int64_t>(
            std::max(1.0, std::round(sampleRate * kSubBlockSeconds)));
        if (target != subTarget_) {
            // Rate change: the partial sub-block is in the wrong units.
            subTarget_ = target;
            acc_ = 0.0;
            subFilled_ = 0;
        }
        if (!std::isfinite(meanPower) || meanPower < 0.0) meanPower = 0.0;

        bool completed = false;
        std::int64_t left = frames;
        while (left > 0) {
            const std::int64_t n = std::min(left, subTarget_ - subFilled_);
            acc_ += meanPower * static_cast<double>(n);
            subFilled_ += n;
            left -= n;
            if (subFilled_ >= subTarget_) {
                finishSubBlock(acc_ / static_cast<double>(subTarget_));
                acc_ = 0.0;
                subFilled_ = 0;
                completed = true;
            }
        }
        return completed;
    }

    // Gated programme loudness in LUFS; kMinLufs until a block passes the gate.
    float integratedLufs() const noexcept {
        if (integrated_.total == 0) return kMinLufs;
        const int absoluteBin = binFor(kAbsoluteGateLufs);
        const double meanPower = gatedMeanPower(integrated_, absoluteBin);
        if (!(meanPower > 0.0)) return kMinLufs;
        const float relative = lufsOf(meanPower) - 10.0f;
        const int bin = std::max(absoluteBin, binFor(relative));
        const double gated = gatedMeanPower(integrated_, bin);
        if (!(gated > 0.0)) return kMinLufs;
        return std::clamp(lufsOf(gated), kMinLufs, kMaxLufs);
    }

    // Loudness range in LU; 0 until enough short-term blocks pass the gate.
    float loudnessRange() const noexcept {
        if (range_.total == 0) return 0.0f;
        const int absoluteBin = binFor(kAbsoluteGateLufs);
        const double meanPower = gatedMeanPower(range_, absoluteBin);
        if (!(meanPower > 0.0)) return 0.0f;
        const int bin = std::max(absoluteBin, binFor(lufsOf(meanPower) - 20.0f));
        std::uint64_t count = 0;
        for (int i = bin; i < kBins; ++i) count += range_.counts[static_cast<std::size_t>(i)];
        if (count == 0) return 0.0f;
        const int low = percentileBin(range_, bin, count, 0.10);
        const int high = percentileBin(range_, bin, count, 0.95);
        return static_cast<float>(high - low) / static_cast<float>(kBinsPerLu);
    }

private:
    struct Histogram {
        std::array<std::uint32_t, kBins> counts{};
        std::array<double, kBins> power{};  // summed mean power per bin
        std::uint64_t total = 0;
    };

    static int binFor(float lufs) noexcept {
        const int bin = static_cast<int>(std::floor((lufs - kMinLufs) * kBinsPerLu));
        return std::clamp(bin, 0, kBins - 1);
    }

    static float lufsOf(double meanPower) noexcept {
        return static_cast<float>(-0.691 + 10.0 * std::log10(meanPower));
    }

    static void add(Histogram& h, double meanPower) noexcept {
        if (!(meanPower > 1.0e-10)) return;
        const float lufs = lufsOf(meanPower);
        if (lufs <= kAbsoluteGateLufs) return;
        const auto bin = static_cast<std::size_t>(binFor(lufs));
        if (h.counts[bin] < UINT32_MAX) {
            ++h.counts[bin];
            ++h.total;
        }
        h.power[bin] += meanPower;
    }

    static double gatedMeanPower(const Histogram& h, int fromBin) noexcept {
        double sum = 0.0;
        std::uint64_t n = 0;
        for (int i = fromBin; i < kBins; ++i) {
            sum += h.power[static_cast<std::size_t>(i)];
            n += h.counts[static_cast<std::size_t>(i)];
        }
        return n == 0 ? 0.0 : sum / static_cast<double>(n);
    }

    static int percentileBin(const Histogram& h, int fromBin, std::uint64_t count,
                             double fraction) noexcept {
        const auto rank = static_cast<std::uint64_t>(
            std::ceil(fraction * static_cast<double>(count)));
        std::uint64_t seen = 0;
        for (int i = fromBin; i < kBins; ++i) {
            seen += h.counts[static_cast<std::size_t>(i)];
            if (seen >= std::max<std::uint64_t>(rank, 1)) return i;
        }
        return kBins - 1;
    }

    void finishSubBlock(double power) noexcept {
        ring_[static_cast<std::size_t>(ringPos_)] = power;
        ringPos_ = (ringPos_ + 1) % kShortTermSubBlocks;
        if (ringFilled_ < kShortTermSubBlocks) ++ringFilled_;
        if (ringFilled_ >= kMomentarySubBlocks) add(integrated_, meanOfLast(kMomentarySubBlocks));
        if (ringFilled_ >= kShortTermSubBlocks) add(range_, meanOfLast(kShortTermSubBlocks));
    }

    double meanOfLast(int count) const noexcept {
        double sum = 0.0;
        for (int i = 1; i <= count; ++i) {
            const int index = (ringPos_ - i + kShortTermSubBlocks) % kShortTermSubBlocks;
            sum += ring_[static_cast<std::size_t>(index)];
        }
        return sum / count;
    }

    Histogram integrated_{};
    Histogram range_{};
    std::array<double, kShortTermSubBlocks> ring_{};
    int ringPos_ = 0;
    int ringFilled_ = 0;
    double acc_ = 0.0;
    std::int64_t subFilled_ = 0;
    std::int64_t subTarget_ = 0;
};

// One output's programme loudness: momentary, integrated and range, published
// through atomics for the UI. The UI asks for a reset with requestReset(); the
// render thread performs it at the top of its next block, so the histograms
// are only ever touched by one thread.
class ProgramLoudness {
public:
    // Audio thread.
    void process(const float* left, const float* right, int frames,
                 double sampleRate) noexcept {
        if (resetRequested_.exchange(false, std::memory_order_relaxed)) {
            stats_.reset();
            integratedValue_.store(LoudnessStats::kMinLufs, std::memory_order_relaxed);
            rangeValue_.store(0.0f, std::memory_order_relaxed);
        }
        if (frames <= 0 || sampleRate <= 0.0) return;
        momentaryValue_.store(meter_.process(left, right, frames, sampleRate),
                              std::memory_order_relaxed);
        if (stats_.addBlock(meter_.lastBlockPower(), frames, sampleRate)) {
            integratedValue_.store(stats_.integratedLufs(), std::memory_order_relaxed);
            rangeValue_.store(stats_.loudnessRange(), std::memory_order_relaxed);
        }
    }

    // UI thread.
    void requestReset() noexcept { resetRequested_.store(true, std::memory_order_relaxed); }
    float momentaryLufs() const noexcept {
        return momentaryValue_.load(std::memory_order_relaxed);
    }
    float integratedLufs() const noexcept {
        return integratedValue_.load(std::memory_order_relaxed);
    }
    float loudnessRange() const noexcept { return rangeValue_.load(std::memory_order_relaxed); }

private:
    LoudnessMeter meter_;
    LoudnessStats stats_;
    std::atomic<bool> resetRequested_{false};
    std::atomic<float> momentaryValue_{LoudnessMeter::kSilenceLufs};
    std::atomic<float> integratedValue_{LoudnessStats::kMinLufs};
    std::atomic<float> rangeValue_{0.0f};
};

} // namespace pluginrack
