#include "pluginrack/SaturationMeter.h"

#include <algorithm>
#include <cmath>

#include "pluginrack/FxCommon.h"

namespace pluginrack {

namespace {

float blockPeak(const float* left, const float* right, int frames) noexcept {
    float peak = 0.0f;
    for (int i = 0; i < frames; ++i) {
        peak = std::max(peak, std::fabs(left[i]));
        peak = std::max(peak, std::fabs(right[i]));
    }
    return peak;
}

float sanePeak(float value) noexcept {
    return std::isfinite(value) ? std::max(0.0f, value) : 0.0f;
}

} // namespace

void SaturationMeter::publish(float blockInputPeak, float blockOutputPeak, int frames,
                              double sampleRate) noexcept {
    const double seconds = sampleRate > 1.0 ? static_cast<double>(frames) / sampleRate : 0.0;
    const float decay = static_cast<float>(std::exp(-seconds / static_cast<double>(kSaturationMeterFallSeconds)));
    const float heldIn = input_.load(std::memory_order_relaxed) * decay;
    const float heldOut = output_.load(std::memory_order_relaxed) * decay;
    input_.store(std::max(heldIn, sanePeak(blockInputPeak)), std::memory_order_relaxed);
    output_.store(std::max(heldOut, sanePeak(blockOutputPeak)), std::memory_order_relaxed);
}

SaturationLevels SaturationMeter::read() const noexcept {
    return {input_.load(std::memory_order_relaxed), output_.load(std::memory_order_relaxed)};
}

void SaturationMeter::reset() noexcept {
    input_.store(0.0f, std::memory_order_relaxed);
    output_.store(0.0f, std::memory_order_relaxed);
}

void processSaturationMetered(SaturationProcessor& processor, SaturationMeter& meter,
                              float* left, float* right, int frames, double sampleRate) noexcept {
    if (frames <= 0) return;
    const float inputPeak = blockPeak(left, right, frames);
    processor.process(left, right, frames);
    meter.publish(inputPeak, blockPeak(left, right, frames), frames, sampleRate);
}

SaturationLivePoint saturationLivePoint(const SaturationLevels& levels) noexcept {
    SaturationLivePoint point;
    const float in = sanePeak(levels.inputPeak);
    const float out = sanePeak(levels.outputPeak);
    const float floorLinear = std::pow(10.0f, kSaturationLiveSilenceDb / 20.0f);
    if (in < floorLinear) return point;
    point.valid = true;
    point.x = std::min(1.0f, in);
    point.y = std::min(kSaturationLiveMaxOutput, out);
    point.inputDb = 20.0f * std::log10(in);
    point.outputDb = out < floorLinear ? -100.0f : 20.0f * std::log10(out);
    return point;
}

void SaturationTrail::push(const SaturationLivePoint& point) noexcept {
    if (!point.valid) {
        clear();
        return;
    }
    points_[static_cast<std::size_t>(head_)] = point;
    head_ = (head_ + 1) % kCapacity;
    count_ = std::min(count_ + 1, kCapacity);
}

const SaturationLivePoint& SaturationTrail::at(int index) const noexcept {
    const int clamped = std::clamp(index, 0, std::max(0, count_ - 1));
    const int slot = ((head_ - count_ + clamped) % kCapacity + kCapacity) % kCapacity;
    return points_[static_cast<std::size_t>(slot)];
}

} // namespace pluginrack
