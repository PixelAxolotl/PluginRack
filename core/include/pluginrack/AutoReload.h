#pragma once

#include "pluginrack/AudioTelemetry.h"

#include <cstdint>

namespace pluginrack {

// Decides when a device that fails is opened again without being asked: three
// times at most, five seconds apart. One object per device. Times are in
// milliseconds and may wrap around.
class AutoReload {
public:
    static constexpr int kMaxRounds = 3;
    static constexpr std::uint32_t kPauseMs = 5000;
    // One dropout keeps a stream yellow for the minute the telemetry looks back,
    // and opening the device again costs far more sound than that. So yellow has
    // to outlast the minute. Red means many dropouts and may act sooner.
    static constexpr std::uint32_t kYellowMs = 65000;
    static constexpr std::uint32_t kRedMs = 5000;
    // A stream starts green after a reload, whether the reload helped or not.
    static constexpr std::uint32_t kHealedMs = 300000;

    // `health` is Green when only errors are to count.
    bool due(bool error, StreamHealth health, std::uint32_t now) noexcept {
        if (health != StreamHealth::Green && health_ == StreamHealth::Green) sickSince_ = now;
        if (health == StreamHealth::Green && health_ != StreamHealth::Green) greenSince_ = now;
        if (health == StreamHealth::Red && health_ != StreamHealth::Red) redSince_ = now;
        health_ = health;
        const bool starving = (health == StreamHealth::Red && now - redSince_ >= kRedMs)
                              || (health != StreamHealth::Green && now - sickSince_ >= kYellowMs);
        if (error && starvingBefore_) {
            // An error is news to a stream that was only starving before.
            starvingBefore_ = false;
            rounds_ = 0;
        }
        if (!error && !starving) {
            const bool healed = !starvingBefore_
                                || (health == StreamHealth::Green && now - greenSince_ >= kHealedMs);
            if (healed) rounds_ = 0;
            return false;
        }
        if (rounds_ >= kMaxRounds) return false;
        if (rounds_ > 0 && now - lastMs_ < kPauseMs) return false;
        starvingBefore_ = !error;
        return true;
    }

    void started(std::uint32_t now) noexcept {
        lastMs_ = now;
        ++rounds_;
    }

private:
    StreamHealth health_ = StreamHealth::Green;
    std::uint32_t sickSince_ = 0;
    std::uint32_t greenSince_ = 0;
    std::uint32_t redSince_ = 0;
    std::uint32_t lastMs_ = 0;
    int rounds_ = 0;
    bool starvingBefore_ = false; // why the last round was started
};

} // namespace pluginrack
