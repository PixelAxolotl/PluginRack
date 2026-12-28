#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>

#include "pluginrack/DspMath.h"

using pluginrack::dsp::Quad;

namespace {

// The four lanes hold different values, so a lane that leaks into another shows.
template <class Function> float lane(Function&& function, float x, int which) {
    float values[4] = {1.0f, 2.0f, 0.5f, 3.0f};
    values[which] = x;
    function(Quad::load(values)).store(values);
    return values[which];
}

} // namespace

TEST_CASE("the fitted logarithm follows the library's") {
    double worst = 0.0;
    int which = 0;
    for (float x = 1.0e-30f; x < 1.0e30f; x *= 1.0137f) {
        const float y = lane([](Quad q) { return pluginrack::dsp::log2(q); }, x, which++ % 4);
        // Of the result, or absolute near 1, where the result is close to zero.
        const double expected = std::log2(static_cast<double>(x));
        worst = std::max(worst, std::fabs(y - expected) / std::max(1.0, std::fabs(expected)));
    }
    CHECK(worst < 3.0e-7);
    CHECK(lane([](Quad q) { return pluginrack::dsp::log2(q); }, 1.0f, 0) == 0.0f);
    // Silence is very low and not infinite: a curve can go on with it.
    CHECK(lane([](Quad q) { return pluginrack::dsp::log2(q); }, 0.0f, 2) < -120.0f);
    CHECK(std::isfinite(lane([](Quad q) { return pluginrack::dsp::log2(q); }, 0.0f, 2)));
}

TEST_CASE("the fitted power of two follows the library's") {
    double worst = 0.0;
    int which = 0;
    for (float x = -100.0f; x < 100.0f; x += 0.0173f) {
        const float y = lane([](Quad q) { return pluginrack::dsp::exp2(q); }, x, which++ % 4);
        worst = std::max(worst, std::fabs(y / std::exp2(static_cast<double>(x)) - 1.0));
    }
    CHECK(worst < 2.0e-7);
    for (const float whole : {-3.0f, 0.0f, 5.0f})
        CHECK(lane([](Quad q) { return pluginrack::dsp::exp2(q); }, whole, 1) == std::exp2(whole));
    CHECK(lane([](Quad q) { return pluginrack::dsp::exp2(q); }, -5000.0f, 3) < 1.0e-37f);
    CHECK(std::isfinite(lane([](Quad q) { return pluginrack::dsp::exp2(q); }, 5000.0f, 3)));
}
