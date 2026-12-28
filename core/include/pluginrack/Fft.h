#pragma once

#include <vector>

namespace pluginrack {

// Complex Fourier transform of a power-of-two size (16 or more), in place, with
// the real and the imaginary parts in arrays of their own. prepare() allocates,
// the transforms do not. Not thread-safe: they share the scratch memory.
class Fft {
public:
    void prepare(int size);
    int size() const noexcept { return size_; }

    // Neither direction scales: one after the other multiplies by size().
    void forward(float* re, float* im) noexcept;
    // Trading the two parts turns one direction into the other.
    void inverse(float* re, float* im) noexcept { forward(im, re); }

private:
    int size_ = 0;
    // exp(-2 pi i j / size) for the first quarter, then its square and its
    // cube: real parts, imaginary parts, a quarter of `size` values each.
    std::vector<float> twiddles_;
    std::vector<float> scratch_;
};

} // namespace pluginrack
