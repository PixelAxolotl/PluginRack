#pragma once

#include <atomic>

namespace pluginrack {

// Sticky clip indicator. The audio thread latches it when a block reaches
// 0 dBFS true peak or a sample exceeds 1.0; it stays set until the UI clears
// it (a click on the meter). Both sides are single relaxed atomic operations,
// so neither blocks or allocates. Session-only state: never saved in a scene.
class ClipLatch {
public:
    static bool isClip(float samplePeak, float truePeak) noexcept {
        return samplePeak > 1.0f || truePeak >= 1.0f;
    }

    // Audio thread.
    void observe(float samplePeak, float truePeak) noexcept {
        if (isClip(samplePeak, truePeak)) {
            latched_.store(true, std::memory_order_relaxed);
        }
    }

    // UI thread.
    bool latched() const noexcept { return latched_.load(std::memory_order_relaxed); }
    void clear() noexcept { latched_.store(false, std::memory_order_relaxed); }

private:
    std::atomic<bool> latched_{false};
};

} // namespace pluginrack
