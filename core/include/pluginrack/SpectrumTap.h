#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace pluginrack {

// Lock-free sample tap for a bus or output spectrum display, the same idea as
// the Multiband RTA feed but without a lock at all: the render thread writes
// the mono sum of the block into a fixed power-of-two ring through relaxed
// atomics and publishes the cursor with release; the UI snapshots the newest
// samples. A snapshot taken while the writer laps it may mix two moments of
// signal, which a spectrum display does not care about. The write is gated by
// an enable flag, so a strip nobody is looking at costs one relaxed load.
class SpectrumTap {
public:
    static constexpr std::size_t kSize = 8192;  // power of two

    void setEnabled(bool on) noexcept { enabled_.store(on, std::memory_order_relaxed); }
    bool enabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }

    // Audio thread. Null sides count as silence.
    void write(const float* left, const float* right, int frames) noexcept {
        if (frames <= 0 || !enabled_.load(std::memory_order_relaxed)) return;
        std::uint32_t cursor = cursor_.load(std::memory_order_relaxed);
        for (int i = 0; i < frames; ++i) {
            const float l = left != nullptr ? left[i] : 0.0f;
            const float r = right != nullptr ? right[i] : 0.0f;
            ring_[cursor & (kSize - 1)].store(0.5f * (l + r), std::memory_order_relaxed);
            ++cursor;
        }
        cursor_.store(cursor, std::memory_order_release);
    }

    // UI thread. Copies the newest `count` samples (oldest first) into dest;
    // count is clamped to kSize. Returns how many samples were written.
    std::size_t snapshot(float* dest, std::size_t count) const noexcept {
        count = std::min(count, kSize);
        const std::uint32_t end = cursor_.load(std::memory_order_acquire);
        const std::uint32_t start = end - static_cast<std::uint32_t>(count);
        for (std::size_t i = 0; i < count; ++i) {
            dest[i] = ring_[(start + static_cast<std::uint32_t>(i)) & (kSize - 1)].load(
                std::memory_order_relaxed);
        }
        return count;
    }

private:
    std::atomic<bool> enabled_{false};
    std::atomic<std::uint32_t> cursor_{0};
    std::atomic<float> ring_[kSize]{};
};

// UI-thread spectrum: Hann window, radix-2 FFT, magnitude in dBFS per bin (a
// full-scale bin-centred sine reads about 0 dB). Allocates once, in the
// constructor; analyze() never allocates.
class SpectrumAnalyzer {
public:
    static constexpr float kFloorDb = -120.0f;

    explicit SpectrumAnalyzer(std::size_t fftSize = 4096)
        : size_(roundUpPow2(std::max<std::size_t>(fftSize, 16))),
          window_(size_), re_(size_), im_(size_), dB_(size_ / 2, kFloorDb) {
        constexpr double kPi = 3.14159265358979323846;
        double sum = 0.0;
        for (std::size_t i = 0; i < size_; ++i) {
            const double w = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i)
                                                   / static_cast<double>(size_)));
            window_[i] = static_cast<float>(w);
            sum += w;
        }
        // A sine of amplitude A gives |X| = A * sum / 2 at its bin.
        scale_ = static_cast<float>(2.0 / sum);
    }

    std::size_t fftSize() const noexcept { return size_; }
    std::size_t binCount() const noexcept { return size_ / 2; }

    // samples holds fftSize() values. Non-finite input reads as silence.
    void analyze(const float* samples) noexcept {
        for (std::size_t i = 0; i < size_; ++i) {
            const float x = std::isfinite(samples[i]) ? samples[i] : 0.0f;
            re_[i] = x * window_[i];
            im_[i] = 0.0f;
        }
        transform();
        for (std::size_t k = 0; k < size_ / 2; ++k) {
            const float mag = std::sqrt(re_[k] * re_[k] + im_[k] * im_[k]) * scale_;
            dB_[k] = mag > 1.0e-6f ? std::max(kFloorDb, 20.0f * std::log10(mag)) : kFloorDb;
        }
    }

    // dBFS per bin after the last analyze().
    const std::vector<float>& bins() const noexcept { return dB_; }

    double binFrequency(std::size_t bin, double sampleRate) const noexcept {
        return sampleRate * static_cast<double>(bin) / static_cast<double>(size_);
    }

private:
    static std::size_t roundUpPow2(std::size_t n) noexcept {
        std::size_t p = 1;
        while (p < n) p <<= 1;
        return p;
    }

    void transform() noexcept {
        const std::size_t n = size_;
        for (std::size_t i = 1, j = 0; i < n; ++i) {
            std::size_t bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) {
                std::swap(re_[i], re_[j]);
                std::swap(im_[i], im_[j]);
            }
        }
        constexpr double kPi = 3.14159265358979323846;
        for (std::size_t len = 2; len <= n; len <<= 1) {
            const double angle = -2.0 * kPi / static_cast<double>(len);
            const float wr = static_cast<float>(std::cos(angle));
            const float wi = static_cast<float>(std::sin(angle));
            for (std::size_t i = 0; i < n; i += len) {
                float cr = 1.0f;
                float ci = 0.0f;
                for (std::size_t k = 0; k < len / 2; ++k) {
                    const std::size_t a = i + k;
                    const std::size_t b = a + len / 2;
                    const float tr = re_[b] * cr - im_[b] * ci;
                    const float ti = re_[b] * ci + im_[b] * cr;
                    re_[b] = re_[a] - tr;
                    im_[b] = im_[a] - ti;
                    re_[a] += tr;
                    im_[a] += ti;
                    const float nr = cr * wr - ci * wi;
                    ci = cr * wi + ci * wr;
                    cr = nr;
                }
            }
        }
    }

    std::size_t size_;
    std::vector<float> window_;
    std::vector<float> re_;
    std::vector<float> im_;
    std::vector<float> dB_;
    float scale_ = 1.0f;
};

} // namespace pluginrack
