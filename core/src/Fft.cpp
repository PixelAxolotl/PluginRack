#include "pluginrack/Fft.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

#include "pluginrack/DspMath.h"

namespace pluginrack {

namespace {

using dsp::Quad;

struct Complex {
    Quad re;
    Quad im;

    static Complex load(const float* re, const float* im) noexcept { return {Quad::load(re), Quad::load(im)}; }
    void store(float* toRe, float* toIm) const noexcept {
        re.store(toRe);
        im.store(toIm);
    }
    friend Complex operator+(Complex a, Complex b) noexcept { return {a.re + b.re, a.im + b.im}; }
    friend Complex operator-(Complex a, Complex b) noexcept { return {a.re - b.re, a.im - b.im}; }
    friend Complex operator*(Complex a, Complex b) noexcept {
        return {a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re};
    }
};

// Transform of four values, before the twiddle factors.
void butterfly(Complex (&v)[4]) noexcept {
    const Complex sum = v[0] + v[2];
    const Complex difference = v[0] - v[2];
    const Complex otherSum = v[1] + v[3];
    const Complex other = v[1] - v[3];
    const Complex turned{other.im, Quad::all(0.0f) - other.re}; // times -i
    v[0] = sum + otherSum;
    v[1] = difference + turned;
    v[2] = sum - otherSum;
    v[3] = difference - turned;
}

} // namespace

void Fft::prepare(int size) {
    size_ = size;
    const auto quarter = static_cast<std::size_t>(size / 4);
    twiddles_.resize(6 * quarter);
    scratch_.assign(2 * static_cast<std::size_t>(size), 0.0f);
    for (std::size_t power = 1; power <= 3; ++power) {
        float* const re = twiddles_.data() + (power - 1) * 2 * quarter;
        for (std::size_t j = 0; j < quarter; ++j) {
            const double angle = -2.0 * dsp::kPi * static_cast<double>(power * j) / static_cast<double>(size);
            re[j] = static_cast<float>(std::cos(angle));
            re[quarter + j] = static_cast<float>(std::sin(angle));
        }
    }
}

// Stockham's form with four branches: every pass sorts as it goes, from one
// buffer into the other, so there is no bit reversal and all runs are contiguous.
void Fft::forward(float* re, float* im) noexcept {
    const int quarter = size_ / 4;
    const float* const twiddle = twiddles_.data();
    const auto factor = [twiddle, quarter](int power, int j) {
        const float* const from = twiddle + (power - 1) * 2 * quarter + j;
        return std::pair{from, from + quarter};
    };
    float* fromRe = re;
    float* fromIm = im;
    float* toRe = scratch_.data();
    float* toIm = toRe + size_;

    // First pass: neighbours have different factors, and their results are
    // interleaved.
    for (int j = 0; j < quarter; j += Quad::kSize) {
        Complex v[4];
        for (int i = 0; i < 4; ++i) v[i] = Complex::load(fromRe + i * quarter + j, fromIm + i * quarter + j);
        butterfly(v);
        for (int i = 1; i < 4; ++i) {
            const auto [wRe, wIm] = factor(i, j);
            v[i] = v[i] * Complex::load(wRe, wIm);
        }
        Quad rowsRe[4] = {v[0].re, v[1].re, v[2].re, v[3].re};
        Quad rowsIm[4] = {v[0].im, v[1].im, v[2].im, v[3].im};
        Quad::transpose(rowsRe);
        Quad::transpose(rowsIm);
        for (int i = 0; i < 4; ++i) {
            rowsRe[i].store(toRe + 4 * j + i * Quad::kSize);
            rowsIm[i].store(toIm + 4 * j + i * Quad::kSize);
        }
    }

    // From here on `run` neighbours share their factors.
    int run = 4;
    for (int groups = quarter / 4; groups >= 1; groups /= 4, run *= 4) {
        std::swap(fromRe, toRe);
        std::swap(fromIm, toIm);
        for (int j = 0; j < groups; ++j) {
            Complex w[4];
            for (int i = 1; i < 4; ++i) {
                const auto [wRe, wIm] = factor(i, j * run);
                w[i] = {Quad::all(*wRe), Quad::all(*wIm)};
            }
            const int in = j * run;
            const int out = 4 * j * run;
            for (int k = 0; k < run; k += Quad::kSize) {
                Complex v[4];
                for (int i = 0; i < 4; ++i)
                    v[i] = Complex::load(fromRe + in + i * quarter + k, fromIm + in + i * quarter + k);
                butterfly(v);
                v[0].store(toRe + out + k, toIm + out + k);
                for (int i = 1; i < 4; ++i) (v[i] * w[i]).store(toRe + out + i * run + k, toIm + out + i * run + k);
            }
        }
    }

    // An odd power of two leaves one pass with two branches.
    if (run < size_) {
        std::swap(fromRe, toRe);
        std::swap(fromIm, toIm);
        for (int k = 0; k < run; k += Quad::kSize) {
            const Complex a = Complex::load(fromRe + k, fromIm + k);
            const Complex b = Complex::load(fromRe + run + k, fromIm + run + k);
            (a + b).store(toRe + k, toIm + k);
            (a - b).store(toRe + run + k, toIm + run + k);
        }
    }
    if (toRe != re) {
        std::copy_n(toRe, size_, re);
        std::copy_n(toIm, size_, im);
    }
}

} // namespace pluginrack
