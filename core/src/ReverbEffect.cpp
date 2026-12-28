#include "pluginrack/ReverbEffect.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace pluginrack {

namespace {

// Line lengths at 44.1 kHz (about 30..73 ms), mutually near-prime so the
// echoes never stack into a pitch. Scaled to the running rate in prepare().
constexpr int kLineTuning[ReverbProcessor::kLines] = {617, 733, 887, 1051, 1259, 1453, 1699, 1951};
// One allpass per line inside the loop multiplies the echo density on every
// pass, so the tail turns into noise instead of a train of separate echoes.
constexpr int kLoopAllpassTuning[ReverbProcessor::kLines] = {151, 197, 241, 283, 331, 389, 443, 499};
constexpr float kLoopAllpassFeedback = 0.5f;
constexpr int kDiffuserTuning[ReverbProcessor::kDiffusers] = {142, 107, 379, 277};
constexpr float kDiffuserFeedback = 0.6f;
// Early reflections: taps (ms after the pre-delayed input) with alternating
// sign and side. They fill the first 50 ms so the reverb starts as a dense
// wash at pre-delay 0 instead of a gap followed by a burst.
// The tap table and gain live in ReverbEffect.h so the editor draws the same
// reflections the DSP reads.
constexpr float kEarlyGain = kReverbEarlyGain;
constexpr float kEarlyMaxMs = 68.0f;
// Injection into the lines and tap gain out are chosen so a full-scale noise
// input gives a wet level close to the dry level at mix = 1.
constexpr float kInject = 0.35f;
constexpr float kTapScale = 1.45f;
constexpr float kInjectSign[ReverbProcessor::kLines] = {1, -1, 1, 1, -1, 1, -1, -1};
// Damping coefficient at damping = 1 for a 32 ms line; shorter lines get
// proportionally less, so the high-frequency decay per second does not depend
// on how long a line is (a fixed value per pass made short lines hiss away).
constexpr float kDampAt32ms = 0.5f;
constexpr float kEarlyDamp = 0.6f;
// Two one-pole low-passes (about 5 kHz each) on the diffused feed: walls and
// air absorb highs, so a transient must not enter the network as broadband
// noise (that was the hiss burst).
constexpr float kInputDamp = 0.55f;
constexpr float kTwoPi = 6.28318530717958647692f;
constexpr int kMinLength = 8;
// The length modulation and the loop gains are worked out once per interval.
// The LFOs are far too slow for the straight line in between to matter.
constexpr int kInterval = 32;

// 1, 2, 3 ... for those straight lines, with room for a last group of four.
constexpr auto kRamp = [] {
    std::array<float, kInterval + dsp::Quad::kSize> ramp{};
    for (std::size_t i = 0; i < ramp.size(); ++i) ramp[i] = static_cast<float>(i + 1);
    return ramp;
}();

int scaled(int samples441, double sampleRate) {
    return std::max(kMinLength, static_cast<int>(std::lround(static_cast<double>(samples441) * sampleRate / 44100.0)));
}

// Whole groups of four that hold `count` samples.
constexpr int padded(int count) { return (count + dsp::Quad::kSize - 1) / dsp::Quad::kSize * dsp::Quad::kSize; }

} // namespace

ReverbEffect makeDefaultReverbEffect(std::uint32_t id) {
    ReverbEffect effect;
    effect.id = id;
    return effect;
}

std::vector<ReverbEffect> defaultReverbEffects() { return {makeDefaultReverbEffect(1)}; }

float reverbRt60Seconds(float size) noexcept {
    const float s = std::clamp(fx::sanitize(size), 0.0f, 1.0f);
    return kReverbMinRt60 * std::pow(kReverbMaxRt60 / kReverbMinRt60, s);
}

int reverbLatencySamples(const ReverbEffect&, double) noexcept { return 0; }

// Writes `count` samples at the write position and moves it on.
void ReverbProcessor::Ring::put(const float* from, int count) noexcept {
    while (count > 0) {
        const int part = std::min(count, size() - write);
        std::copy_n(from, part, data.data() + write);
        from += part;
        count -= part;
        write += part;
        if (write == size()) write = 0;
    }
}

// `count` samples, the first one `back` samples before the write position. They
// are in the ring itself, or in `scratch` where they run over its end.
const float* ReverbProcessor::Ring::get(int back, int count, float* scratch) const noexcept {
    int from = write - back;
    if (from < 0) from += size();
    if (from + count <= size()) return data.data() + from;
    for (int done = 0; done < count; from = 0) {
        const int part = std::min(count - done, size() - from);
        std::copy_n(data.data() + from, part, scratch + done);
        done += part;
    }
    return scratch;
}

void ReverbProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 && std::isfinite(sampleRate) ? sampleRate : 48000.0;
    // About 0.4 ms of length modulation: enough to smear the ringing of the
    // loop, too little to be heard as chorus.
    modDepth_ = static_cast<float>(sampleRate_ * 0.0004);
    modReach_ = static_cast<int>(std::ceil(modDepth_));
    runLimit_ = kRun;
    for (int i = 0; i < kLines; ++i) {
        Line& line = lines_[i];
        line.baseLength = scaled(kLineTuning[i], sampleRate_);
        line.ring.resize(line.baseLength + modReach_ + 4);
        runLimit_ = std::min(runLimit_, line.baseLength - modReach_);
        // Slow, unequal LFO rates (0.11..0.47 Hz) and spread starting phases.
        const double hz = 0.11 + 0.052 * static_cast<double>(i);
        line.phaseStep = 2.0 * dsp::kPi * hz * kInterval / sampleRate_;
        dampScale_[i] = std::min(0.9f, kDampAt32ms * static_cast<float>(line.baseLength)
                                           / static_cast<float>(0.032 * sampleRate_));
        loopAllpass_[i].resize(scaled(kLoopAllpassTuning[i], sampleRate_));
        runLimit_ = std::min(runLimit_, loopAllpass_[i].size());
    }
    for (int i = 0; i < kDiffusers; ++i) {
        diffusers_[i].resize(scaled(kDiffuserTuning[i], sampleRate_));
        runLimit_ = std::min(runLimit_, diffusers_[i].size());
    }
    for (int t = 0; t < kEarlyTaps; ++t) {
        const float offset = kReverbEarlyTapMs[t] * 0.001f * static_cast<float>(sampleRate_);
        earlyWhole_[t] = static_cast<int>(offset);
        earlyPart_[t] = offset - static_cast<float>(earlyWhole_[t]);
        const float amp = std::pow(kReverbEarlyTapDecay, static_cast<float>(t)) * ((t & 1) ? -1.0f : 1.0f);
        float weightL;
        float weightR;
        reverbEarlyTapWeights(t, weightL, weightR);
        earlyGainL_[t] = amp * weightL;
        earlyGainR_[t] = amp * weightR;
    }
    preDelay_.resize(static_cast<int>(std::ceil(sampleRate_ * (kReverbMaxPreDelayMs + kEarlyMaxMs) * 0.001)) + 4 + kRun);
    rt60_.setTime(sampleRate_, 40.0f);
    damping_.setTime(sampleRate_, 30.0f);
    width_.setTime(sampleRate_, 30.0f);
    mix_.setTime(sampleRate_, 10.0f);
    preDelaySamples_.setTime(sampleRate_, 40.0f);
    reset();
}

void ReverbProcessor::setEffect(const ReverbEffect& effect) {
    effect_ = effect;
    // Coming back from bypass must not replay a stale tail.
    if (wasBypassed_ && !effect_.bypassed) clearAudio();
    wasBypassed_ = effect_.bypassed;
}

void ReverbProcessor::clearAudio() noexcept {
    for (Line& line : lines_) line.ring.clear();
    for (Ring& ring : loopAllpass_) ring.clear();
    for (Ring& ring : diffusers_) ring.clear();
    preDelay_.clear();
    std::fill(std::begin(lowpass_), std::end(lowpass_), 0.0f);
    earlyLp_[0] = earlyLp_[1] = 0.0f;
    inputLp_[0] = inputLp_[1] = 0.0f;
}

void ReverbProcessor::reset() noexcept {
    clearAudio();
    for (int i = 0; i < kLines; ++i) {
        Line& line = lines_[i];
        line.phase = 2.0 * dsp::kPi * i / kLines;
        line.modAim = static_cast<float>(modReach_ + modDepth_ * std::sin(line.phase));
    }
    decayTime_ = 0.0f;
    intervalLeft_ = 0;
    rt60_.reset();
    damping_.reset();
    width_.reset();
    mix_.reset();
    preDelaySamples_.reset();
}

void ReverbProcessor::startInterval() noexcept {
    float rt60[kInterval];
    rt60_.next(rt60, kInterval);
    const bool first = decayTime_ <= 0.0f;
    const bool moved = rt60[kInterval - 1] != decayTime_;
    decayTime_ = rt60[kInterval - 1];
    for (Line& line : lines_) {
        line.phase += line.phaseStep;
        if (line.phase > 2.0 * dsp::kPi) line.phase -= 2.0 * dsp::kPi;
        line.mod = line.modAim;
        line.modAim = static_cast<float>(modReach_ + modDepth_ * std::sin(line.phase));
        line.modStep = (line.modAim - line.mod) / static_cast<float>(kInterval);
        line.gain = line.gainAim;
        // Per-line gain for the requested RT60 at this line's own length.
        if (moved) {
            line.gainAim = std::pow(10.0f, -3.0f * static_cast<float>(line.baseLength)
                                               / static_cast<float>(sampleRate_) / decayTime_);
        }
        if (first) line.gain = line.gainAim;
        line.gainStep = (line.gainAim - line.gain) / static_cast<float>(kInterval);
    }
    intervalLeft_ = kInterval;
}

// The input `delay` samples ago and the early reflections, which are tapped from
// the same ring, later by their own offsets. The run starts `behind` samples
// before the write position.
void ReverbProcessor::readInput(int behind, int count, float delay, float* feed, float* earlyL,
                                float* earlyR) const noexcept {
    using dsp::Quad;
    const int delayWhole = static_cast<int>(delay);
    const float delayPart = delay - static_cast<float>(delayWhole);
    float scratch[kPadded + 1];
    const auto tap = [&](int whole, float part, auto&& use) {
        const float* const older = preDelay_.get(behind + whole + 1, padded(count) + 1, scratch);
        const Quad a = Quad::all(part);
        const Quad b = Quad::all(1.0f - part);
        for (int n = 0; n < count; n += Quad::kSize) use(n, Quad::load(older + n) * a + Quad::load(older + n + 1) * b);
    };
    tap(delayWhole, delayPart, [&](int n, Quad v) {
        v.store(feed + n);
        Quad::all(0.0f).store(earlyL + n);
        Quad::all(0.0f).store(earlyR + n);
    });
    for (int t = 0; t < kEarlyTaps; ++t) {
        const float part = delayPart + earlyPart_[t];
        const bool carry = part >= 1.0f;
        const Quad gainL = Quad::all(earlyGainL_[t]);
        const Quad gainR = Quad::all(earlyGainR_[t]);
        tap(delayWhole + earlyWhole_[t] + (carry ? 1 : 0), carry ? part - 1.0f : part, [&](int n, Quad v) {
            (Quad::load(earlyL + n) + v * gainL).store(earlyL + n);
            (Quad::load(earlyR + n) + v * gainR).store(earlyR + n);
        });
    }
}

// Reads a line at its modulated length.
void ReverbProcessor::readLine(const Line& line, const float* ramp, int count, float* out) const noexcept {
    using dsp::Quad;
    float mod[kPadded];
    for (int n = 0; n < count; n += Quad::kSize)
        (Quad::all(line.mod) + Quad::all(line.modStep) * Quad::load(ramp + n)).store(mod + n);
    float scratch[kPadded + 1];
    for (int from = 0, to = count; from < count; from = to, to = count) {
        // The whole part changes at most once per run, and rarely.
        const int whole = static_cast<int>(mod[from]);
        while (static_cast<int>(mod[to - 1]) != whole) --to;
        const int length = line.baseLength - modReach_ + whole;
        const float* const older = line.ring.get(length + 1 - from, padded(to - from) + 1, scratch);
        for (int n = 0; n < to - from; n += Quad::kSize) {
            const Quad part = Quad::load(mod + from + n) - Quad::all(static_cast<float>(whole));
            (Quad::load(older + n) * part + Quad::load(older + n + 1) * (Quad::all(1.0f) - part)).store(out + from + n);
        }
    }
}

void ReverbProcessor::diffuse(Ring& ring, float* x, int count, float feedback) noexcept {
    using dsp::Quad;
    float scratch[kPadded];
    float in[kPadded];
    const float* const old = ring.get(ring.size(), padded(count), scratch);
    const Quad gain = Quad::all(feedback);
    for (int n = 0; n < count; n += Quad::kSize) {
        const Quad b = Quad::load(old + n);
        const Quad v = Quad::load(x + n) - gain * b;
        fx::flushDenormal(v).store(in + n);
        (b + gain * v).store(x + n);
    }
    ring.put(in, count);
}

void ReverbProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0 || effect_.bypassed || preDelay_.size() == 0) return;
    const float size = std::clamp(fx::sanitize(effect_.size), 0.0f, 1.0f);
    // Exponential size -> decay time: 0.25 s .. 6 s.
    rt60_.setTarget(reverbRt60Seconds(size));
    damping_.setTarget(std::clamp(fx::sanitize(effect_.damping), 0.0f, 1.0f));
    width_.setTarget(std::clamp(fx::sanitize(effect_.width), 0.0f, 1.0f));
    mix_.setTarget(std::clamp(fx::sanitize(effect_.mix), 0.0f, 1.0f));
    const float preMs = std::clamp(fx::sanitize(effect_.preDelayMs), 0.0f, kReverbMaxPreDelayMs);
    preDelaySamples_.setTarget(preMs * 0.001f * static_cast<float>(sampleRate_));
    while (frames > 0) {
        // Intervals follow the audio, not the caller's blocks, so the output
        // does not depend on the block size.
        if (intervalLeft_ == 0) startInterval();
        const int count = std::min({frames, intervalLeft_, runLimit_});
        processRun(left, right, count);
        intervalLeft_ -= count;
        left += count;
        right += count;
        frames -= count;
    }
}

void ReverbProcessor::processRun(float* left, float* right, int count) noexcept {
    using dsp::Quad;
    float preSamples[kRun];
    float damping[kRun];
    float width[kRun];
    float mix[kRun];
    preDelaySamples_.next(preSamples, count);
    damping_.next(damping, count);
    width_.next(width, count);
    mix_.next(mix, count);

    // Pre-delay on the mono sum, and the early reflections.
    float inL[kRun];
    float inR[kRun];
    float mono[kRun];
    for (int n = 0; n < count; ++n) {
        inL[n] = fx::sanitize(left[n]);
        inR[n] = fx::sanitize(right[n]);
        mono[n] = (inL[n] + inR[n]) * 0.5f;
    }
    preDelay_.put(mono, count);
    float feed[kPadded];
    float earlyL[kPadded];
    float earlyR[kPadded];
    for (int from = 0, to = 0; from < count; from = to) {
        // While the pre-delay moves, every sample has its own.
        do ++to;
        while (to < count && preSamples[to] == preSamples[from]);
        readInput(count - from, to - from, preSamples[from], feed + from, earlyL + from, earlyR + from);
    }

    // Wet input low-pass, then input diffusion: smears each transient into a burst so the network
    // is fed a dense signal instead of single clicks.
    float inputLow = inputLp_[0];
    float inputLower = inputLp_[1];
    for (int n = 0; n < count; ++n) {
        inputLow = fx::flushDenormal(feed[n] * (1.0f - kInputDamp) + inputLow * kInputDamp);
        inputLower = fx::flushDenormal(inputLow * (1.0f - kInputDamp) + inputLower * kInputDamp);
        feed[n] = inputLower;
    }
    inputLp_[0] = inputLow;
    inputLp_[1] = inputLower;
    for (Ring& ring : diffusers_) diffuse(ring, feed, count, kDiffuserFeedback);

    const float* const ramp = kRamp.data() + (kInterval - intervalLeft_);
    float taps[kLines][kPadded];
    for (int i = 0; i < kLines; ++i) {
        readLine(lines_[i], ramp, count, taps[i]);
        diffuse(loopAllpass_[i], taps[i], count, kLoopAllpassFeedback);
    }

    // Damping. Each step needs the one before, so this goes sample by sample
    // and takes the lines side by side instead.
    const Quad one = Quad::all(1.0f);
    const Quad scaleA = Quad::load(dampScale_);
    const Quad scaleB = Quad::load(dampScale_ + 4);
    Quad lowA = Quad::load(lowpass_);
    Quad lowB = Quad::load(lowpass_ + 4);
    static_assert(kLines == 2 * Quad::kSize);
    for (int n = 0; n < count; n += Quad::kSize) {
        Quad a[4] = {Quad::load(taps[0] + n), Quad::load(taps[1] + n), Quad::load(taps[2] + n), Quad::load(taps[3] + n)};
        Quad b[4] = {Quad::load(taps[4] + n), Quad::load(taps[5] + n), Quad::load(taps[6] + n), Quad::load(taps[7] + n)};
        Quad::transpose(a);
        Quad::transpose(b);
        for (int k = 0; k < Quad::kSize && n + k < count; ++k) {
            const Quad amount = Quad::all(damping[n + k]);
            const Quad dampA = amount * scaleA;
            const Quad dampB = amount * scaleB;
            a[k] = lowA = fx::flushDenormal(a[k] * (one - dampA) + lowA * dampA);
            b[k] = lowB = fx::flushDenormal(b[k] * (one - dampB) + lowB * dampB);
        }
        Quad::transpose(a);
        Quad::transpose(b);
        for (int i = 0; i < Quad::kSize; ++i) {
            a[i].store(taps[i] + n);
            b[i].store(taps[i + 4] + n);
        }
    }
    lowA.store(lowpass_);
    lowB.store(lowpass_ + 4);

    // Loop gain, then the Householder feedback matrix (orthogonal, so the loop
    // stays stable for any gain below 1) plus the diffused input. Even lines go
    // out on the left, odd ones on the right, with alternating signs.
    float outL[kPadded];
    float outR[kPadded];
    for (int n = 0; n < count; n += Quad::kSize) {
        const Quad at = Quad::load(ramp + n);
        Quad t[kLines];
        for (int i = 0; i < kLines; ++i)
            t[i] = Quad::load(taps[i] + n) * (Quad::all(lines_[i].gain) + Quad::all(lines_[i].gainStep) * at);
        const Quad a = t[0] + t[4];
        const Quad b = t[1] + t[5];
        const Quad c = t[2] + t[6];
        const Quad d = t[3] + t[7];
        (a - c).store(outL + n);
        (b - d).store(outR + n);
        const Quad shared = ((a + c) + (b + d)) * Quad::all(2.0f / static_cast<float>(kLines));
        const Quad in = Quad::load(feed + n) * Quad::all(kInject);
        for (int i = 0; i < kLines; ++i)
            fx::flushDenormal(t[i] - shared + in * Quad::all(kInjectSign[i])).store(taps[i] + n);
    }
    for (int i = 0; i < kLines; ++i) lines_[i].ring.put(taps[i], count);

    float earlyLowL = earlyLp_[0];
    float earlyLowR = earlyLp_[1];
    for (int n = 0; n < count; ++n) {
        // Soften the early taps: bare impulses are bright clicks that read as
        // a hiss burst at zero pre-delay.
        earlyLowL = fx::flushDenormal(earlyL[n] * (1.0f - kEarlyDamp) + earlyLowL * kEarlyDamp);
        earlyLowR = fx::flushDenormal(earlyR[n] * (1.0f - kEarlyDamp) + earlyLowR * kEarlyDamp);
        const float roomL = outL[n] * kTapScale + earlyLowL * kEarlyGain;
        const float roomR = outR[n] * kTapScale + earlyLowR * kEarlyGain;
        const float wet1 = width[n] * 0.5f + 0.5f;
        const float wet2 = (1.0f - width[n]) * 0.5f;
        const float wetL = roomL * wet1 + roomR * wet2;
        const float wetR = roomR * wet1 + roomL * wet2;
        left[n] = inL[n] * (1.0f - mix[n]) + wetL * mix[n];
        right[n] = inR[n] * (1.0f - mix[n]) + wetR * mix[n];
    }
    earlyLp_[0] = earlyLowL;
    earlyLp_[1] = earlyLowR;
}

} // namespace pluginrack
