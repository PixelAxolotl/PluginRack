#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <utility>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define PLUGINRACK_SSE2 1
#endif

namespace pluginrack::dsp {

// One home for the scalar maths every effect used to copy: dB conversion,
// one-pole smoothing, and the RBJ biquad set. Effects own their state; this
// header only produces coefficients and applies them.

inline constexpr double kPi = 3.14159265358979323846;
inline constexpr double kButterworthQ = 0.7071067811865476;
inline constexpr double kMinQ = 0.1;
inline constexpr double kMaxQ = 20.0;

// Lowest level gainToDb reports: below this every value reads as silence.
inline constexpr float kGainFloor = 1.0e-8f;
// Coefficients are recomputed per band on the message thread only, but state
// can still decay into denormals or be poisoned by a non-finite input sample.
inline constexpr float kDenormalFloor = 1.0e-30f;

// No sound is louder than this: it is +60 dBFS. A sample beyond it comes from a
// plugin whose filter has blown up, and effects take it for silence like one that
// is not a number. Let in, it rings on in filters, levels and echoes for seconds.
inline constexpr float kLoudestSample = 1000.0f;
inline float soundOrSilence(float x) noexcept { return std::fabs(x) <= kLoudestSample ? x : 0.0f; }

inline float dbToGain(float db) noexcept { return std::pow(10.0f, db / 20.0f); }

inline float gainToDb(float gain) noexcept {
    return 20.0f * std::log10(std::max(gain, kGainFloor));
}

// One-pole coefficient for a time constant in milliseconds. The floor keeps a
// zero or negative setting from freezing the follower.
inline float smoothingCoeff(double sampleRateHz, float ms) noexcept {
    return 1.0f - std::exp(-1.0f / (static_cast<float>(sampleRateHz) * std::max(ms, 0.1f) * 0.001f));
}

// `yes` where a < b, else `no`, without a jump: a processor cannot guess whether
// a level goes up or down next, and each wrong guess costs it a dozen steps.
inline float whereLess(float a, float b, float yes, float no) noexcept {
#ifdef PLUGINRACK_SSE2
    const __m128 less = _mm_cmplt_ss(_mm_set_ss(a), _mm_set_ss(b));
    return _mm_cvtss_f32(_mm_or_ps(_mm_and_ps(less, _mm_set_ss(yes)), _mm_andnot_ps(less, _mm_set_ss(no))));
#else
    return a < b ? yes : no;
#endif
}

// The left and the right value side by side: one operation works on both. Each
// lane computes what the same expression on a float would.
struct Pair {
#ifdef PLUGINRACK_SSE2
    __m128 v;

    static Pair of(float left, float right) noexcept {
        return {_mm_unpacklo_ps(_mm_set_ss(left), _mm_set_ss(right))};
    }
    float left() const noexcept { return _mm_cvtss_f32(v); }
    // The larger of the two magnitudes.
    float peak() const noexcept {
        const __m128 magnitude = _mm_andnot_ps(_mm_set1_ps(-0.0f), v);
        return _mm_cvtss_f32(_mm_max_ss(magnitude, _mm_shuffle_ps(magnitude, magnitude, 1)));
    }
    float right() const noexcept { return _mm_cvtss_f32(_mm_shuffle_ps(v, v, 1)); }
    friend Pair operator+(Pair a, Pair b) noexcept { return {_mm_add_ps(a.v, b.v)}; }
    friend Pair operator-(Pair a, Pair b) noexcept { return {_mm_sub_ps(a.v, b.v)}; }
    friend Pair operator*(Pair a, Pair b) noexcept { return {_mm_mul_ps(a.v, b.v)}; }
    // Zero where the magnitude is below `floor`.
    Pair orZeroBelow(float floor) const noexcept {
        const __m128 magnitude = _mm_andnot_ps(_mm_set1_ps(-0.0f), v);
        return {_mm_and_ps(v, _mm_cmpge_ps(magnitude, _mm_set1_ps(floor)))};
    }
#else
    float l;
    float r;

    static Pair of(float left, float right) noexcept { return {left, right}; }
    float left() const noexcept { return l; }
    float peak() const noexcept { return std::max(std::fabs(l), std::fabs(r)); }
    float right() const noexcept { return r; }
    friend Pair operator+(Pair a, Pair b) noexcept { return {a.l + b.l, a.r + b.r}; }
    friend Pair operator-(Pair a, Pair b) noexcept { return {a.l - b.l, a.r - b.r}; }
    friend Pair operator*(Pair a, Pair b) noexcept { return {a.l * b.l, a.r * b.r}; }
    Pair orZeroBelow(float floor) const noexcept {
        return {std::fabs(l) >= floor ? l : 0.0f, std::fabs(r) >= floor ? r : 0.0f};
    }
#endif
    static Pair both(float value) noexcept { return of(value, value); }
};

// Four values side by side: four samples of a run, or one sample of four delay
// lines. Each lane computes what the same expression on a float would.
struct Quad {
    static constexpr int kSize = 4;
#ifdef PLUGINRACK_SSE2
    __m128 v;

    static Quad load(const float* from) noexcept { return {_mm_loadu_ps(from)}; }
    static Quad all(float value) noexcept { return {_mm_set1_ps(value)}; }
    void store(float* to) const noexcept { _mm_storeu_ps(to, v); }
    friend Quad operator+(Quad a, Quad b) noexcept { return {_mm_add_ps(a.v, b.v)}; }
    friend Quad operator-(Quad a, Quad b) noexcept { return {_mm_sub_ps(a.v, b.v)}; }
    friend Quad operator*(Quad a, Quad b) noexcept { return {_mm_mul_ps(a.v, b.v)}; }
    friend Quad operator/(Quad a, Quad b) noexcept { return {_mm_div_ps(a.v, b.v)}; }
    // `yes` where a < b, else `no`.
    static Quad whereLess(Quad a, Quad b, Quad yes, Quad no) noexcept {
        const __m128 less = _mm_cmplt_ps(a.v, b.v);
        return {_mm_or_ps(_mm_and_ps(less, yes.v), _mm_andnot_ps(less, no.v))};
    }
    // Where one of the two is not a number the result is `b`.
    static Quad min(Quad a, Quad b) noexcept { return {_mm_min_ps(a.v, b.v)}; }
    static Quad max(Quad a, Quad b) noexcept { return {_mm_max_ps(a.v, b.v)}; }
    Quad sqrt() const noexcept { return {_mm_sqrt_ps(v)}; }
    Quad abs() const noexcept { return {_mm_andnot_ps(_mm_set1_ps(-0.0f), v)}; }
    Quad reversed() const noexcept { return {_mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 1, 2, 3))}; }
    // Two sides twice: left, right, left, right.
    static Quad twice(Pair p) noexcept { return {_mm_movelh_ps(p.v, p.v)}; }
    Pair low() const noexcept { return {v}; }
    Pair high() const noexcept { return {_mm_movehl_ps(v, v)}; }
    // a0 b0 a1 b1 and a2 b2 a3 b3, and the way back.
    static Quad zipLow(Quad a, Quad b) noexcept { return {_mm_unpacklo_ps(a.v, b.v)}; }
    static Quad zipHigh(Quad a, Quad b) noexcept { return {_mm_unpackhi_ps(a.v, b.v)}; }
    static Quad evens(Quad a, Quad b) noexcept { return {_mm_shuffle_ps(a.v, b.v, _MM_SHUFFLE(2, 0, 2, 0))}; }
    static Quad odds(Quad a, Quad b) noexcept { return {_mm_shuffle_ps(a.v, b.v, _MM_SHUFFLE(3, 1, 3, 1))}; }
    // Zero where the magnitude is below `floor`.
    Quad orZeroBelow(float floor) const noexcept {
        const __m128 magnitude = _mm_andnot_ps(_mm_set1_ps(-0.0f), v);
        return {_mm_and_ps(v, _mm_cmpge_ps(magnitude, _mm_set1_ps(floor)))};
    }
    Quad soundOrSilence() const noexcept {
        const __m128 magnitude = _mm_andnot_ps(_mm_set1_ps(-0.0f), v);
        return {_mm_and_ps(v, _mm_cmple_ps(magnitude, _mm_set1_ps(kLoudestSample)))};
    }
    // Swaps rows and columns.
    static void transpose(Quad (&rows)[4]) noexcept {
        _MM_TRANSPOSE4_PS(rows[0].v, rows[1].v, rows[2].v, rows[3].v);
    }
    // The nearest whole numbers, and 2 to the power of whole numbers (-126 to 127).
    Quad rounded() const noexcept { return {_mm_cvtepi32_ps(_mm_cvtps_epi32(v))}; }
    static Quad powerOfTwo(Quad whole) noexcept {
        return {_mm_castsi128_ps(_mm_slli_epi32(_mm_add_epi32(_mm_cvtps_epi32(whole.v), _mm_set1_epi32(127)), 23))};
    }
    // Takes positive values apart into mantissa * 2^exponent, the mantissa within
    // half an octave of 1.
    Quad mantissa(Quad& exponent) const noexcept {
        const __m128i bits = _mm_castps_si128(v);
        const __m128i e = _mm_srai_epi32(_mm_sub_epi32(bits, _mm_set1_epi32(kRootHalf)), 23);
        exponent = {_mm_cvtepi32_ps(e)};
        return {_mm_castsi128_ps(_mm_sub_epi32(bits, _mm_slli_epi32(e, 23)))};
    }
#else
    float v[4];

    template <class Lane> static Quad each(Lane&& lane) noexcept {
        return {{lane(0), lane(1), lane(2), lane(3)}};
    }
    static Quad load(const float* from) noexcept { return each([&](int i) { return from[i]; }); }
    static Quad all(float value) noexcept { return {{value, value, value, value}}; }
    void store(float* to) const noexcept { std::copy_n(v, kSize, to); }
    friend Quad operator+(Quad a, Quad b) noexcept { return each([&](int i) { return a.v[i] + b.v[i]; }); }
    friend Quad operator-(Quad a, Quad b) noexcept { return each([&](int i) { return a.v[i] - b.v[i]; }); }
    friend Quad operator*(Quad a, Quad b) noexcept { return each([&](int i) { return a.v[i] * b.v[i]; }); }
    friend Quad operator/(Quad a, Quad b) noexcept { return each([&](int i) { return a.v[i] / b.v[i]; }); }
    static Quad whereLess(Quad a, Quad b, Quad yes, Quad no) noexcept {
        return each([&](int i) { return a.v[i] < b.v[i] ? yes.v[i] : no.v[i]; });
    }
    static Quad min(Quad a, Quad b) noexcept { return each([&](int i) { return a.v[i] < b.v[i] ? a.v[i] : b.v[i]; }); }
    static Quad max(Quad a, Quad b) noexcept { return each([&](int i) { return a.v[i] > b.v[i] ? a.v[i] : b.v[i]; }); }
    Quad sqrt() const noexcept { return each([&](int i) { return std::sqrt(v[i]); }); }
    Quad abs() const noexcept { return each([&](int i) { return std::fabs(v[i]); }); }
    Quad reversed() const noexcept { return {{v[3], v[2], v[1], v[0]}}; }
    static Quad twice(Pair p) noexcept { return {{p.l, p.r, p.l, p.r}}; }
    Pair low() const noexcept { return {v[0], v[1]}; }
    Pair high() const noexcept { return {v[2], v[3]}; }
    static Quad zipLow(Quad a, Quad b) noexcept { return {{a.v[0], b.v[0], a.v[1], b.v[1]}}; }
    static Quad zipHigh(Quad a, Quad b) noexcept { return {{a.v[2], b.v[2], a.v[3], b.v[3]}}; }
    static Quad evens(Quad a, Quad b) noexcept { return {{a.v[0], a.v[2], b.v[0], b.v[2]}}; }
    static Quad odds(Quad a, Quad b) noexcept { return {{a.v[1], a.v[3], b.v[1], b.v[3]}}; }
    Quad orZeroBelow(float floor) const noexcept {
        return each([&](int i) { return std::fabs(v[i]) >= floor ? v[i] : 0.0f; });
    }
    Quad soundOrSilence() const noexcept {
        return each([&](int i) { return dsp::soundOrSilence(v[i]); });
    }
    static void transpose(Quad (&rows)[4]) noexcept {
        for (int a = 0; a < kSize; ++a)
            for (int b = a + 1; b < kSize; ++b) std::swap(rows[a].v[b], rows[b].v[a]);
    }
    Quad rounded() const noexcept { return each([&](int i) { return std::nearbyint(v[i]); }); }
    static Quad powerOfTwo(Quad whole) noexcept {
        return each([&](int i) { return std::ldexp(1.0f, static_cast<int>(whole.v[i])); });
    }
    Quad mantissa(Quad& exponent) const noexcept {
        return each([&](int i) {
            const auto bits = std::bit_cast<std::int32_t>(v[i]);
            const std::int32_t e = (bits - kRootHalf) >> 23;
            exponent.v[i] = static_cast<float>(e);
            return std::bit_cast<float>(bits - e * (1 << 23));
        });
    }
#endif

private:
    static constexpr std::int32_t kRootHalf = 0x3f3504f3; // the bits of sqrt(0.5)
};

// Fitted, so that four values take the time of one from the library.
// The logarithm to base 2 of positive values, to 1.1e-6.
inline Quad log2(Quad x) noexcept {
    const Quad one = Quad::all(1.0f);
    Quad exponent = one;
    const Quad m = x.mantissa(exponent);
    const Quad t = (m - one) / (m + one);
    const Quad z = t * t;
    Quad p = Quad::all(0.431735724f);
    for (const float c : {0.576714396f, 0.961798847f, 2.88539004f}) p = p * z + Quad::all(c);
    return exponent + t * p;
}
// 2 to the power of x, to 1e-7 of the result. Works from -126 to 126.
inline Quad exp2(Quad x) noexcept {
    x = Quad::min(Quad::max(x, Quad::all(-126.0f)), Quad::all(126.0f));
    const Quad whole = x.rounded();
    const Quad f = x - whole;
    Quad p = Quad::all(0.00015345811f);
    for (const float c : {0.00133999309f, 0.00961848907f, 0.0555032864f, 0.240226462f, 0.693147182f, 1.0f})
        p = p * f + Quad::all(c);
    return p * Quad::powerOfTwo(whole);
}

// Copies `count` samples, with silence in place of those that are broken. Every
// effect lets its input in this way.
inline void copySound(const float* from, float* to, int count) noexcept {
    int n = 0;
    for (; n + Quad::kSize <= count; n += Quad::kSize) Quad::load(from + n).soundOrSilence().store(to + n);
    for (; n < count; ++n) to[n] = soundOrSilence(from[n]);
}

// Transposed direct form II coefficients (a0 normalised to 1).
struct Biquad {
    float b0 = 1.0f;
    float b1 = 0.0f;
    float b2 = 0.0f;
    float a1 = 0.0f;
    float a2 = 0.0f;
    bool operator==(const Biquad&) const = default;
};

// Complex value of the biquad's frequency response at `freqHz`. Reads
// coefficients only, so a trace or a test evaluates exactly what the render
// path runs. The probe is held 1 Hz inside Nyquist, where a low-pass's
// numerator and denominator both reach 0/0.
struct Response {
    float re = 0.0f;
    float im = 0.0f;
};

inline Response biquadResponse(const Biquad& c, double freqHz, double sampleRateHz) noexcept {
    if (!(sampleRateHz > 0.0) || !std::isfinite(freqHz)) return {};
    const double f = std::clamp(freqHz, 0.0, std::max(0.0, sampleRateHz * 0.5 - 1.0));
    const double w = 2.0 * kPi * f / sampleRateHz;
    const double cos1 = std::cos(w);
    const double sin1 = std::sin(w);
    const double cos2 = std::cos(2.0 * w);
    const double sin2 = std::sin(2.0 * w);
    const double numRe = static_cast<double>(c.b0) + c.b1 * cos1 + c.b2 * cos2;
    const double numIm = -(static_cast<double>(c.b1) * sin1 + c.b2 * sin2);
    const double denRe = 1.0 + static_cast<double>(c.a1) * cos1 + c.a2 * cos2;
    const double denIm = -(static_cast<double>(c.a1) * sin1 + c.a2 * sin2);
    const double numSq = numRe * numRe + numIm * numIm;
    const double denSq = denRe * denRe + denIm * denIm;
    if (!std::isfinite(numSq) || !std::isfinite(denSq) || denSq < 1.0e-30) return {};
    // (numRe + j numIm) / (denRe + j denIm)
    const double inv = 1.0 / denSq;
    return {static_cast<float>((numRe * denRe + numIm * denIm) * inv),
            static_cast<float>((numIm * denRe - numRe * denIm) * inv)};
}

inline float biquadMagnitude(const Biquad& c, double freqHz, double sampleRateHz) noexcept {
    const auto r = biquadResponse(c, freqHz, sampleRateHz);
    return std::sqrt(r.re * r.re + r.im * r.im);
}

inline bool isFinite(const Biquad& c) noexcept {
    return std::isfinite(c.b0) && std::isfinite(c.b1) && std::isfinite(c.b2) &&
           std::isfinite(c.a1) && std::isfinite(c.a2);
}

inline void flushState(float& s) noexcept {
    if (!std::isfinite(s) || (s < kDenormalFloor && s > -kDenormalFloor)) {
        s = 0.0f;
    }
}

inline float applyBiquadSample(float x, const Biquad& c, float& s1, float& s2) noexcept {
    const float y = c.b0 * x + s1;
    s1 = c.b1 * x - c.a1 * y + s2;
    s2 = c.b2 * x - c.a2 * y;
    flushState(s1);
    flushState(s2);
    return y;
}

// What a block filter does with its state after the loop. If the state went
// non-finite during the block, everything it produced from then on is
// unusable: scrub the non-finite samples instead of letting them spread.
inline void settleBlock(float* buf, int frames, float& s1, float& s2) noexcept {
    const bool poisoned = !std::isfinite(s1) || !std::isfinite(s2);
    flushState(s1);
    flushState(s2);
    if (poisoned) {
        for (int i = 0; i < frames; ++i) {
            if (!std::isfinite(buf[i])) buf[i] = 0.0f;
        }
    }
}

// Block form: the same recurrence and the same flushing contract, without an
// isfinite/denormal branch per sample. On a long block two predictable branches
// per state cost more than the filter itself, so the state is checked once after
// the loop. State and coefficients are local copies: a write to `buf` could
// change them as far as the compiler knows, and it would go through memory for
// every sample.
inline void applyBiquad(float* buf, int frames, const Biquad& coeffs, float& s1, float& s2) noexcept {
    const Biquad c = coeffs;
    float z1 = s1;
    float z2 = s2;
    for (int i = 0; i < frames; ++i) {
        const float x = buf[i];
        const float y = c.b0 * x + z1;
        z1 = c.b1 * x - c.a1 * y + z2;
        z2 = c.b2 * x - c.a2 * y;
        buf[i] = y;
    }
    s1 = z1;
    s2 = z2;
    settleBlock(buf, frames, s1, s2);
}

// Both channels in one go, sample for sample what two mono calls produce. Each
// step of the recurrence waits for the one before, so the second channel is
// almost free.
inline void applyBiquad(float* left, float* right, int frames, const Biquad& c,
                        float& s1L, float& s2L, float& s1R, float& s2R) noexcept {
    const Pair b0 = Pair::both(c.b0);
    const Pair b1 = Pair::both(c.b1);
    const Pair b2 = Pair::both(c.b2);
    const Pair a1 = Pair::both(c.a1);
    const Pair a2 = Pair::both(c.a2);
    Pair z1 = Pair::of(s1L, s1R);
    Pair z2 = Pair::of(s2L, s2R);
    for (int i = 0; i < frames; ++i) {
        const Pair x = Pair::of(left[i], right[i]);
        const Pair y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        left[i] = y.left();
        right[i] = y.right();
    }
    s1L = z1.left();
    s1R = z1.right();
    s2L = z2.left();
    s2R = z2.right();
    settleBlock(left, frames, s1L, s2L);
    settleBlock(right, frames, s1R, s2R);
}

// Frequency a filter may use at this rate: inside the caller's domain and
// below Nyquist. Every derivative clamps here instead of at its call site.
inline double clampFrequency(double freqHz, double sampleRateHz, double minHz = 10.0,
                             double maxHz = 20000.0) noexcept {
    const double nyquistLimit = sampleRateHz * 0.5 - 1.0;
    const double ceiling = std::min(maxHz, nyquistLimit);
    return std::clamp(freqHz, minHz, std::max(ceiling, minHz));
}

inline double clampQ(double q) noexcept { return std::clamp(q, kMinQ, kMaxQ); }

// RBJ shelf slope S derived from the user's Q. S = 1 is the steepest slope the
// RBJ design can take at ordinary shelf gains: S above 1 drives the radicand
// (A + 1/A)(1/S - 1) + 2 negative (Q 3 and +12 dB is a normal user setting),
// which is the NaN the old clamp existed to hide. So the slope folds back past
// Q = 1: min(q, 1/q) keeps the Q <= 1 behaviour exactly as it was (S = q),
// equals 1 at Q = 1, and stays inside (0.05, 1], where the radicand is >= 2
// and the coefficients stay finite at every rate.
inline double shelfSlope(double q) noexcept {
    const double clamped = clampQ(q);
    return std::min(clamped, 1.0 / clamped);
}

// Shared RBJ denominators: b/a normalised by a0.
inline Biquad normalise(double b0, double b1, double b2, double a0, double a1, double a2) noexcept {
    const float inv = static_cast<float>(1.0 / a0);
    Biquad c;
    c.b0 = static_cast<float>(b0) * inv;
    c.b1 = static_cast<float>(b1) * inv;
    c.b2 = static_cast<float>(b2) * inv;
    c.a1 = static_cast<float>(a1) * inv;
    c.a2 = static_cast<float>(a2) * inv;
    return c;
}

inline Biquad lowPass(double freqHz, double sampleRateHz, double q = kButterworthQ,
                      double minHz = 10.0, double maxHz = 20000.0) noexcept {
    const double f = clampFrequency(freqHz, sampleRateHz, minHz, maxHz);
    const double w = 2.0 * kPi * f / sampleRateHz;
    const double alpha = std::sin(w) / (2.0 * clampQ(q));
    const double cosW = std::cos(w);
    return normalise((1.0 - cosW) * 0.5, 1.0 - cosW, (1.0 - cosW) * 0.5,
                     1.0 + alpha, -2.0 * cosW, 1.0 - alpha);
}

inline Biquad highPass(double freqHz, double sampleRateHz, double q = kButterworthQ,
                       double minHz = 10.0, double maxHz = 20000.0) noexcept {
    const double f = clampFrequency(freqHz, sampleRateHz, minHz, maxHz);
    const double w = 2.0 * kPi * f / sampleRateHz;
    const double alpha = std::sin(w) / (2.0 * clampQ(q));
    const double cosW = std::cos(w);
    return normalise((1.0 + cosW) * 0.5, -(1.0 + cosW), (1.0 + cosW) * 0.5,
                     1.0 + alpha, -2.0 * cosW, 1.0 - alpha);
}

// First-order (6 dB/oct) Butterworth sections, used for the multiband's 6 dB
// crossover. A bilinear single pole; the pair is complementary, so
// lowPassFirstOrder + highPassFirstOrder sums to exactly unity (a zero-phase
// allpass), which is what makes a first-order crossover flat by construction.
inline Biquad lowPassFirstOrder(double freqHz, double sampleRateHz,
                                double minHz = 10.0, double maxHz = 20000.0) noexcept {
    const double f = clampFrequency(freqHz, sampleRateHz, minHz, maxHz);
    const double k = std::tan(kPi * f / sampleRateHz);
    return normalise(k, k, 0.0, k + 1.0, k - 1.0, 0.0);
}

inline Biquad highPassFirstOrder(double freqHz, double sampleRateHz,
                                 double minHz = 10.0, double maxHz = 20000.0) noexcept {
    const double f = clampFrequency(freqHz, sampleRateHz, minHz, maxHz);
    const double k = std::tan(kPi * f / sampleRateHz);
    return normalise(1.0, -1.0, 0.0, k + 1.0, k - 1.0, 0.0);
}

// Constant 0 dB peak gain band-pass (b0 = alpha normalises the centre to
// unity). Unity 0 dB in the pass band, so a de-esser can subtract it from
// the input and leave the rest untouched.
inline Biquad bandPass(double freqHz, double sampleRateHz, double q = kButterworthQ,
                       double minHz = 10.0, double maxHz = 20000.0) noexcept {
    const double f = clampFrequency(freqHz, sampleRateHz, minHz, maxHz);
    const double w = 2.0 * kPi * f / sampleRateHz;
    const double alpha = std::sin(w) / (2.0 * clampQ(q));
    const double cosW = std::cos(w);
    return normalise(alpha, 0.0, -alpha, 1.0 + alpha, -2.0 * cosW, 1.0 - alpha);
}

// RBJ bell. Centre gain is 10^(gainDb/20), which needs the a0 denominator
// 1 +/- alpha/A (using 1 +/- alpha halves the boost).
inline Biquad bell(double freqHz, double q, double gainDb, double sampleRateHz,
                   double minHz = 10.0, double maxHz = 20000.0) noexcept {
    const double f = clampFrequency(freqHz, sampleRateHz, minHz, maxHz);
    const double w = 2.0 * kPi * f / sampleRateHz;
    const double alpha = std::sin(w) / (2.0 * clampQ(q));
    const double a = std::pow(10.0, gainDb / 40.0);
    const double cosW = std::cos(w);
    return normalise(1.0 + alpha * a, -2.0 * cosW, 1.0 - alpha * a,
                     1.0 + alpha / a, -2.0 * cosW, 1.0 - alpha / a);
}

inline Biquad lowShelf(double freqHz, double q, double gainDb, double sampleRateHz,
                       double minHz = 10.0, double maxHz = 20000.0) noexcept {
    const double f = clampFrequency(freqHz, sampleRateHz, minHz, maxHz);
    const double w = 2.0 * kPi * f / sampleRateHz;
    const double cosW = std::cos(w);
    const double a = std::pow(10.0, gainDb / 40.0);
    // RBJ shelf slope S, not a bell Q: S is folded to (0.05, 1] by shelfSlope
    // so the radicand can never go negative and a NaN never reaches a sample.
    const double slope = shelfSlope(q);
    const double alpha = std::sin(w) * 0.5 *
        std::sqrt(std::max(0.0, (a + 1.0 / a) * (1.0 / slope - 1.0) + 2.0));
    const double twoSqrtAAlpha = 2.0 * std::sqrt(a) * alpha;
    return normalise(a * ((a + 1.0) - (a - 1.0) * cosW + twoSqrtAAlpha),
                     2.0 * a * ((a - 1.0) - (a + 1.0) * cosW),
                     a * ((a + 1.0) - (a - 1.0) * cosW - twoSqrtAAlpha),
                     (a + 1.0) + (a - 1.0) * cosW + twoSqrtAAlpha,
                     -2.0 * ((a - 1.0) + (a + 1.0) * cosW),
                     (a + 1.0) + (a - 1.0) * cosW - twoSqrtAAlpha);
}

inline Biquad highShelf(double freqHz, double q, double gainDb, double sampleRateHz,
                        double minHz = 10.0, double maxHz = 20000.0) noexcept {
    const double f = clampFrequency(freqHz, sampleRateHz, minHz, maxHz);
    const double w = 2.0 * kPi * f / sampleRateHz;
    const double cosW = std::cos(w);
    const double a = std::pow(10.0, gainDb / 40.0);
    // Same shelf-slope rule as lowShelf.
    const double slope = shelfSlope(q);
    const double alpha = std::sin(w) * 0.5 *
        std::sqrt(std::max(0.0, (a + 1.0 / a) * (1.0 / slope - 1.0) + 2.0));
    const double twoSqrtAAlpha = 2.0 * std::sqrt(a) * alpha;
    return normalise(a * ((a + 1.0) + (a - 1.0) * cosW + twoSqrtAAlpha),
                     -2.0 * a * ((a - 1.0) + (a + 1.0) * cosW),
                     a * ((a + 1.0) + (a - 1.0) * cosW - twoSqrtAAlpha),
                     (a + 1.0) - (a - 1.0) * cosW + twoSqrtAAlpha,
                     2.0 * ((a - 1.0) - (a + 1.0) * cosW),
                     (a + 1.0) - (a - 1.0) * cosW - twoSqrtAAlpha);
}

} // namespace pluginrack::dsp
