#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <complex>
#include <vector>

#include "pluginrack/Fft.h"
#include "support/AllocCounter.h"
#include "support/FxTestHelpers.h"

using pluginrack::Fft;

TEST_CASE("fft matches the definition of the transform") {
    for (const int size : {16, 32, 64, 128, 256, 512, 1024}) {
        Fft fft;
        fft.prepare(size);
        REQUIRE(fft.size() == size);
        auto re = fxtest::noise(size, 1.0f, 3u);
        auto im = fxtest::noise(size, 1.0f, 4u);
        std::vector<std::complex<double>> expected(static_cast<std::size_t>(size));
        for (int k = 0; k < size; ++k) {
            std::complex<double> sum;
            for (int n = 0; n < size; ++n) {
                const auto i = static_cast<std::size_t>(n);
                const double angle = -6.283185307179586 * ((static_cast<long long>(n) * k) % size) / size;
                sum += std::complex<double>(re[i], im[i]) * std::polar(1.0, angle);
            }
            expected[static_cast<std::size_t>(k)] = sum;
        }
        fft.forward(re.data(), im.data());
        double error = 0.0;
        for (std::size_t k = 0; k < expected.size(); ++k)
            error = std::max(error, std::abs(std::complex<double>(re[k], im[k]) - expected[k]));
        INFO("size " << size);
        REQUIRE(error < 1.0e-6 * size);
    }
}

TEST_CASE("fft forward and inverse give the signal back") {
    for (const int size : {512, 1024, 2048, 4096, 8192}) {
        Fft fft;
        fft.prepare(size);
        const auto left = fxtest::noise(size, 1.0f, 5u);
        const auto right = fxtest::noise(size, 1.0f, 6u);
        auto re = left;
        auto im = right;
        AllocCounter::reset();
        fft.forward(re.data(), im.data());
        fft.inverse(re.data(), im.data());
        REQUIRE(AllocCounter::allocations() == 0);
        float error = 0.0f;
        for (std::size_t i = 0; i < re.size(); ++i) {
            error = std::max(error, std::fabs(re[i] / static_cast<float>(size) - left[i]));
            error = std::max(error, std::fabs(im[i] / static_cast<float>(size) - right[i]));
        }
        INFO("size " << size);
        REQUIRE(error < 2.0e-6f);
    }
}

TEST_CASE("fft puts a tone into its bin") {
    constexpr int kSize = 8192;
    Fft fft;
    fft.prepare(kSize);
    std::vector<float> re(kSize), im(kSize);
    for (int n = 0; n < kSize; ++n) {
        const double angle = 6.283185307179586 * ((37LL * n) % kSize) / kSize;
        re[static_cast<std::size_t>(n)] = static_cast<float>(std::cos(angle));
        im[static_cast<std::size_t>(n)] = static_cast<float>(std::sin(angle));
    }
    fft.forward(re.data(), im.data());
    for (std::size_t k = 0; k < re.size(); ++k) {
        INFO("bin " << k);
        REQUIRE(re[k] == Catch::Approx(k == 37 ? kSize : 0).margin(0.01));
        REQUIRE(im[k] == Catch::Approx(0).margin(0.01));
    }
}
