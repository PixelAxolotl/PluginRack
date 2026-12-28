#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace pluginrack {

// Fixed-delay read cursor for a single-producer broadcast ring.
//
// The writer publishes a monotonically increasing count of samples written.
// The reader keeps a cursor `targetDelay` samples behind that count and
// returns one window per render block. Reading the newest frames instead
// (the old approach) repeats or skips a whole block whenever the input and
// output device callbacks drift or jitter against each other, which is
// audible as a periodic click. This cursor advances at a slightly corrected
// rate (interpolation at the call site) so the delay converges without
// a block-sized jump.
class CaptureReadCursor {
public:
    struct Window {
        std::int64_t start = 0; // global index of the first sample to read
        int available = 0;      // consecutive samples present from `start`; 0
                                // while the delay is still being built up
        double fraction = 0.0;  // sub-sample offset at `start`, [0, 1)
        double ratio = 1.0;     // source samples consumed per output sample
        bool underrun = false;  // writer produced less than one full block
        bool overrun = false;   // writer lapped the cursor; window resynced
        bool jumped = false;    // does not continue the previous window
        bool fresh = false;     // false when replayed for another channel
    };

    void prepare(int capacitySamples, int targetDelaySamples,
                 double maxCorrection = 0.005) {
        capacity_ = std::max(0, capacitySamples);
        maxCorrection_ = std::clamp(maxCorrection, 0.0, 0.05);
        levelSwing_ = 0;
        setTargetDelay(targetDelaySamples);
        reset();
    }

    void reset() {
        cursor_ = 0.0;
        servedEpoch_ = 0;
        primed_ = false;
        resumeAt_ = 0;
        lateFrames_ = 0;
        correcting_ = 0;
        writer_ = {};
        current_ = Window{};
    }

    // `written` is the producer's published total. `epoch` identifies one
    // render pass; repeated calls with the same epoch return the same window
    // so several channels sharing one capture receive identical samples.
    Window nextBlock(std::uint64_t written, int frames, std::uint64_t epoch) {
        if (capacity_ <= 0 || frames <= 0) return Window{};

        const int framesClamped = std::min(frames, capacity_ - 1);
        if (framesClamped <= 0) return Window{};

        if (epoch == servedEpoch_) return current_;
        servedEpoch_ = epoch;

        const auto maxSamples = static_cast<std::uint64_t>(
            std::numeric_limits<std::int64_t>::max());
        const auto writtenClamped = static_cast<std::int64_t>(
            std::min<std::uint64_t>(written, maxSamples));

        // Leave room for the read look-ahead and at least two spare samples.
        const int room = std::max(0, capacity_ - framesClamped - 2);
        const int target = std::min(targetDelay_, room);
        const int startDelay = std::min(target + levelSwing_, room);

        Window window;
        window.fresh = true;
        double available = static_cast<double>(writtenClamped) - cursor_;

        // Reading starts once the writer is a whole delay ahead. Starting at the
        // writer position would leave every later block one look-ahead sample
        // short: the rate correction is far too slow to build a delay.
        const bool starting = !primed_ || available < 0.0;
        if (starting && writtenClamped < std::max<std::int64_t>(startDelay, resumeAt_)) {
            current_ = window;
            current_.fresh = false;
            return window;
        }

        // A reader that stood still (a plugin loading, a stopped clock) is late
        // by that whole time, and the rate correction would need minutes to
        // catch up. One that was only held up reads several blocks in a row, so
        // the backlog has to last before it is dropped.
        const bool late = !starting && available > startDelay + std::max(target, framesClamped);
        lateFrames_ = late ? lateFrames_ + framesClamped : 0;
        window.overrun = !starting && available > room;
        window.jumped = window.overrun || lateFrames_ > kMaxLateFrames;
        if (starting || window.jumped) {
            available = startDelay;
            cursor_ = static_cast<double>(writtenClamped - startDelay);
            primed_ = true;
            lateFrames_ = 0;
            correcting_ = 0;
            writer_.restart(available, target);
        } else if (!late) {
            writer_.update(available, target);
        }

        window.start = static_cast<std::int64_t>(std::floor(cursor_));
        window.fraction = cursor_ - std::floor(cursor_);
        // Reading output sample s uses indexes floor(cursor + s * ratio) and
        // that index + 1, so this is the fastest speed the samples last for.
        const double fastest = (available - 1.0) / std::max(1, framesClamped - 1);
        if (fastest < 1.0 - maxCorrection_) {
            // Writer fell behind: deliver what exists, let the owner fade the
            // rest, and start over with the full delay. A quarter block is all
            // that may be heard twice, so a writer that stopped stays silent.
            window.available = static_cast<int>(std::clamp(
                std::floor(available), 0.0,
                static_cast<double>(framesClamped)));
            window.underrun = true;
            primed_ = false;
            resumeAt_ = writtenClamped + startDelay - framesClamped / 4;
        } else {
            window.available = framesClamped;
            window.ratio = std::min(speed(target, framesClamped), fastest);
            cursor_ += framesClamped * window.ratio;
            writer_.advance(framesClamped, window.ratio);
        }

        current_ = window;
        current_.fresh = false;
        return window;
    }

    // Drops everything written so far. Reading starts again once a whole delay of
    // new samples is there.
    void restart(std::uint64_t written) noexcept {
        primed_ = false;
        lateFrames_ = 0;
        resumeAt_ = static_cast<std::int64_t>(written) + targetDelay_ + levelSwing_;
    }

    int capacity() const { return capacity_; }
    int targetDelay() const { return targetDelay_; }

    // The owner may change the delay at any time. A running cursor moves there
    // through its read rate, without a block repeat or skip.
    void setTargetDelay(int targetDelaySamples) noexcept {
        targetDelay_ = std::clamp(targetDelaySamples, 0, std::max(0, capacity_ - 1));
    }

    // The delay is an average. When writer and reader use different block sizes
    // the level swings by this much to either side, and reading starts from the
    // top of the swing.
    void setLevelSwing(int samples) noexcept { levelSwing_ = std::max(0, samples); }

private:
    // How far the cursor is behind the writer and how fast the writer runs,
    // estimated from positions that only move in whole blocks: a Kalman filter
    // for a straight line. Block steps and callback jitter average out instead
    // of steering the read rate.
    struct WriterEstimate {
        double level = 0.0;
        double rate = 1.0; // writer samples per reader sample
        double levelVariance = 0.0;
        double covariance = 0.0;
        double rateVariance = 1.0e-6; // an unknown clock is within 1000 ppm or so

        static double noise(int target) {
            return static_cast<double>(target) * target / 12.0 + 1.0;
        }
        void restart(double measured, int target) {
            level = measured;
            levelVariance = noise(target);
            covariance = 0.0;
        }
        void advance(int frames, double ratio) {
            level += frames * (rate - ratio);
            levelVariance += frames * (2.0 * covariance + frames * rateVariance);
            covariance += frames * rateVariance;
            rateVariance += frames * 2.0e-17; // temperature moves a clock slowly
        }
        void update(double measured, int target) {
            const double total = levelVariance + noise(target);
            const double levelGain = levelVariance / total;
            const double rateGain = covariance / total;
            const double error = measured - level;
            level += levelGain * error;
            rate += rateGain * error;
            rateVariance -= rateGain * covariance;
            covariance *= 1.0 - levelGain;
            levelVariance *= 1.0 - levelGain;
        }
    };

    // Drift correction with a deadband. A ratio a few ppm off 1.0 would keep the
    // reader on the interpolating path forever, dulling the top end and costing
    // time. Small drift is left alone until the level is off by a few percent,
    // then taken back in one short burst; in between the read is whole-sample.
    double speed(int target, int frames) {
        if (target <= 0) return 1.0;
        const double error = writer_.level - target;
        const double drift = writer_.rate - 1.0;
        const bool steady = std::abs(drift) < kReleaseDrift;
        if (correcting_ == 0) {
            if (std::abs(error) >= std::max(4.0, target * 0.03) || std::abs(drift) >= kEngageDrift)
                correcting_ = error >= 0.0 ? 1 : -1;
        } else if (steady && error * correcting_ <= 0.0) {
            correcting_ = 0;
        }
        if (correcting_ != 0) {
            double pull = error / target * maxCorrection_;
            if (steady) pull = correcting_ * std::max(std::abs(pull), kBurstCorrection);
            // Following the writer's own speed bends no pitch, so it does not use
            // up what the correction may do.
            return 1.0 + std::clamp(drift, -maxCorrection_, maxCorrection_)
                   + std::clamp(pull, -maxCorrection_, maxCorrection_);
        }
        // Walk the cursor onto the sample grid, then read it exactly.
        const double offset = std::round(cursor_) - cursor_;
        if (std::abs(offset) < kGridEpsilon) {
            cursor_ = std::round(cursor_);
            return 1.0;
        }
        return 1.0 + std::clamp(offset / frames, -maxCorrection_, maxCorrection_);
    }

    static constexpr double kEngageDrift = 1.5e-4;
    static constexpr double kReleaseDrift = 1.0e-4;
    static constexpr double kBurstCorrection = 5.0e-4; // under one cent of pitch
    // Tolerance for "on the sample grid"; a double near 1e10 samples has ~1e-6 ulp.
    static constexpr double kGridEpsilon = 1.0e-4;
    static constexpr int kMaxLateFrames = 4800; // 0.1 s at 48 kHz

    int capacity_ = 0;
    int targetDelay_ = 0;
    int levelSwing_ = 0;
    double maxCorrection_ = 0.005;
    double cursor_ = 0.0;
    std::uint64_t servedEpoch_ = 0;
    std::int64_t resumeAt_ = 0; // writer position that ends a starvation
    int lateFrames_ = 0;
    int correcting_ = 0; // direction of the running correction, 0 when off
    bool primed_ = false;
    WriterEstimate writer_;
    Window current_{};
};

} // namespace pluginrack
