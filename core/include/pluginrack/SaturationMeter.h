#pragma once

#include <array>
#include <atomic>

#include "pluginrack/SaturationEffect.h"

// Live input/output level of one saturation instance, for the editor's and the
// rack card's moving dot. The audio thread publishes two linear peaks with a
// short fall time; the UI thread reads them. Lock-free, no allocation: a single
// writer (the thread that renders the strip) and any number of readers.
namespace pluginrack {

// Peaks fall by this time constant (rise is instant), so a 30 Hz repaint still
// catches short transients.
inline constexpr float kSaturationMeterFallSeconds = 0.15f;

struct SaturationLevels {
    float inputPeak = 0.0f;   // linear, before the saturator
    float outputPeak = 0.0f;  // linear, after drive, shaper, mix and output gain
};

class SaturationMeter {
public:
    SaturationMeter() = default;
    SaturationMeter(const SaturationMeter& other) noexcept { copyFrom(other); }
    SaturationMeter& operator=(const SaturationMeter& other) noexcept {
        if (this != &other) copyFrom(other);
        return *this;
    }

    // Audio thread. Folds one block's peaks in: a larger peak replaces the held
    // value, otherwise the held value falls by the block's decay.
    void publish(float blockInputPeak, float blockOutputPeak, int frames, double sampleRate) noexcept;
    // Any thread.
    SaturationLevels read() const noexcept;
    void reset() noexcept;

private:
    void copyFrom(const SaturationMeter& other) noexcept {
        input_.store(other.input_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        output_.store(other.output_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    std::atomic<float> input_{0.0f};
    std::atomic<float> output_{0.0f};
};

// Runs `processor` on the block exactly like SaturationProcessor::process and
// publishes the block's input and output peaks to `meter`. Allocation-free.
void processSaturationMetered(SaturationProcessor& processor, SaturationMeter& meter,
                              float* left, float* right, int frames, double sampleRate) noexcept;

// Where the dot sits on the transfer-curve plot. x and y are the linear input
// and output peaks (the plot's positive half); the dB values are for readouts.
struct SaturationLivePoint {
    bool valid = false;   // false when the input is silent: nothing is drawn
    float x = 0.0f;       // 0..1 (clamped to the plot's 0 dBFS line)
    float y = 0.0f;       // 0..kSaturationLiveMaxOutput
    float inputDb = -100.0f;
    float outputDb = -100.0f;
};

inline constexpr float kSaturationLiveSilenceDb = -80.0f;
inline constexpr float kSaturationLiveMaxOutput = 4.0f;  // the plot's tallest axis

SaturationLivePoint saturationLivePoint(const SaturationLevels& levels) noexcept;

// The last few dots, oldest first, so the display can draw a fading tail.
class SaturationTrail {
public:
    static constexpr int kCapacity = 6;
    // A silent point (valid == false) clears the trail.
    void push(const SaturationLivePoint& point) noexcept;
    int size() const noexcept { return count_; }
    // 0 = oldest .. size() - 1 = newest.
    const SaturationLivePoint& at(int index) const noexcept;
    void clear() noexcept { count_ = 0; head_ = 0; }

private:
    std::array<SaturationLivePoint, kCapacity> points_{};
    int count_ = 0;
    int head_ = 0;  // next write slot
};

} // namespace pluginrack
