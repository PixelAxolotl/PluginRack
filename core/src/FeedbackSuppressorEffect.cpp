#include "pluginrack/FeedbackSuppressorEffect.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

#include "pluginrack/DspMath.h"

namespace pluginrack {

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr double kTwoPi = 6.283185307179586476925286766559;

static_assert((kFeedbackSuppressorAnalysisSize & (kFeedbackSuppressorAnalysisSize - 1)) == 0,
              "high-band analysis size must be a power of two");
static_assert((kFeedbackSuppressorLowAnalysisSize & (kFeedbackSuppressorLowAnalysisSize - 1)) == 0,
              "low-band analysis size must be a power of two");

// Symmetric Hann, identical to the formula the per-pass code used:
// w[i] = 0.5 - 0.5*cos(2*pi*i/(n-1)). Computed in double and stored as float,
// which is well below the float resolution of the old inline expression.
void buildHannWindow(std::vector<float>& window, int n) {
    window.resize(static_cast<std::size_t>(n));
    const double denominator = static_cast<double>(n - 1);
    for (int i = 0; i < n; ++i) {
        const double angle = kTwoPi * static_cast<double>(i) / denominator;
        window[static_cast<std::size_t>(i)] =
            static_cast<float>(0.5 - 0.5 * std::cos(angle));
    }
}

// Loudest energy the gate takes at face value. A broken sample must not weigh so
// much that the running sum cannot get rid of it again.
constexpr float kLoudestEnergy = 1.0e4f;

// Rounded once, from double: the detector's filters go down to 5 Hz, where the
// last digits of the coefficients decide where the corner is.
dsp::Biquad filterSection(double b0, double b1, double b2, double a0, double a1, double a2) noexcept {
    return {static_cast<float>(b0 / a0), static_cast<float>(b1 / a0), static_cast<float>(b2 / a0),
            static_cast<float>(a1 / a0), static_cast<float>(a2 / a0)};
}

// Keep at least a small cut for real feedback, but let a strong ringing tone
// grow toward the Attenuation knob instead of always cutting at full depth.
float dynamicDepthDb(float maxDepthDb, float peakDbfs, float gateDb,
                     float multiplier) noexcept {
    const float depth = std::clamp(maxDepthDb, kFeedbackSuppressorMinAttenuationDb,
                                   kFeedbackSuppressorMaxAttenuationDb);
    if (depth <= 0.0f) return 0.0f;
    const float minDepth = std::min(depth, std::max(3.0f, depth * 0.25f));
    const float span = std::max(6.0f, -gateDb);
    const float t = std::clamp((peakDbfs - gateDb) / span, 0.0f, 1.0f);
    const float scaled = (minDepth + t * (depth - minDepth)) * multiplier;
    return std::clamp(scaled, 0.0f, depth);
}
} // namespace

FeedbackSuppressorProcessor::FeedbackSuppressorProcessor(
    const FeedbackSuppressorProcessor& other) {
    *this = other;
}

FeedbackSuppressorProcessor& FeedbackSuppressorProcessor::operator=(
    const FeedbackSuppressorProcessor& other) {
    if (this == &other) return *this;
    sampleRate_ = other.sampleRate_;
    effect_ = other.effect_;
    notches_ = other.notches_;
    candidates_ = other.candidates_;
    attackStep_ = other.attackStep_;
    releaseStep_ = other.releaseStep_;
    holdSamples_ = other.holdSamples_;
    detectorHighPass_ = other.detectorHighPass_;
    detectorLowPass_ = other.detectorLowPass_;
    for (std::size_t i = 0; i < publishedFreqs_.size(); ++i)
        publishedFreqs_[i].store(
            other.publishedFreqs_[i].load(std::memory_order_relaxed),
            std::memory_order_relaxed);
    for (std::size_t i = 0; i < publishedDepths_.size(); ++i)
        publishedDepths_[i].store(
            other.publishedDepths_[i].load(std::memory_order_relaxed),
            std::memory_order_relaxed);
    publishedCount_.store(other.publishedCount_.load(std::memory_order_relaxed),
                          std::memory_order_relaxed);
    analysisBuffer_ = other.analysisBuffer_;
    analysisWrite_ = other.analysisWrite_;
    analysisCount_ = other.analysisCount_;
    framesSinceAnalysis_ = other.framesSinceAnalysis_;
    fftReal_ = other.fftReal_;
    fftImag_ = other.fftImag_;
    mags_ = other.mags_;
    fftLowReal_ = other.fftLowReal_;
    fftLowImag_ = other.fftLowImag_;
    magsLow_ = other.magsLow_;
    highWindow_ = other.highWindow_;
    lowWindow_ = other.lowWindow_;
    highFft_ = other.highFft_;
    lowFft_ = other.lowFft_;
    peaks_ = other.peaks_;
    detections_ = other.detections_;
    analysisPass_ = other.analysisPass_;
    reductionDb_ = other.reductionDb_;
    resting_ = other.resting_;
    sensitivityLinear_ = other.sensitivityLinear_;
    gateOpen_ = other.gateOpen_;
    gateEnergy_ = other.gateEnergy_;
    gateWrite_ = other.gateWrite_;
    gateWindow_ = other.gateWindow_;
    gateEnergySum_ = other.gateEnergySum_;
    gateOpenEnergy_ = other.gateOpenEnergy_;
    gateCloseEnergy_ = other.gateCloseEnergy_;
    gateCloseDwell_ = other.gateCloseDwell_;
    gateResetDwell_ = other.gateResetDwell_;
    gateClosedSamples_ = other.gateClosedSamples_;
    gateFilled_ = other.gateFilled_;
    stats_ = other.stats_;
    return *this;
}

FeedbackSuppressorEffect makeDefaultFeedbackSuppressorEffect(std::uint32_t id) {
    FeedbackSuppressorEffect effect;
    effect.id = id;
    effect.bypassed = false;
    effect.strength = feedbackSuppressorStrengthForCuts(kFeedbackSuppressorDefaultCuts);
    effect.attenuationDb = kFeedbackSuppressorDefaultAttenuationDb;
    effect.gainReductionMultiplier = kFeedbackSuppressorDefaultGainReductionMultiplier;
    effect.attackMs = kFeedbackSuppressorDefaultAttackMs;
    effect.holdMs = kFeedbackSuppressorDefaultHoldMs;
    effect.releaseMs = kFeedbackSuppressorDefaultReleaseMs;
    effect.detectionDelayMs = kFeedbackSuppressorDefaultDetectionDelayMs;
    effect.inputSensitivityDb = kFeedbackSuppressorDefaultSensitivityDb;
    effect.detectorHighPassHz = kFeedbackSuppressorDefaultHighPassHz;
    effect.detectorLowPassHz = kFeedbackSuppressorDefaultLowPassHz;
    return effect;
}

std::vector<FeedbackSuppressorEffect> defaultFeedbackSuppressorEffects() {
    return {makeDefaultFeedbackSuppressorEffect(1)};
}

void FeedbackSuppressorProcessor::prepare(double sampleRate) {
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    for (auto& buffer : analysisBuffer_) buffer.assign(kLowAnalysisSize, 0.0f);
    fftReal_.assign(kHighAnalysisSize, 0.0f);
    fftImag_.assign(kHighAnalysisSize, 0.0f);
    mags_.assign(kHighAnalysisSize / 2, 0.0f);
    fftLowReal_.assign(kLowAnalysisSize, 0.0f);
    fftLowImag_.assign(kLowAnalysisSize, 0.0f);
    magsLow_.assign(kLowAnalysisSize / 2 + dsp::Quad::kSize, 0.0f); // room for a last group
    // Fixed-size analysis tables: built here, read-only on the render path.
    buildHannWindow(highWindow_, kHighAnalysisSize);
    buildHannWindow(lowWindow_, kLowAnalysisSize);
    highFft_.prepare(kHighAnalysisSize);
    lowFft_.prepare(kLowAnalysisSize);
    peaks_.clear();
    peaks_.reserve(kLowAnalysisSize / 2);
    detections_.clear();
    detections_.reserve(2 * kMaxNotches);
    clearAnalysisHistory();
    framesSinceAnalysis_ = 0;
    resting_ = false;
    gateOpen_ = false;
    gateWindow_ = std::clamp(
        static_cast<int>(std::lround(
            sampleRate_ * static_cast<double>(kFeedbackSuppressorGateWindowSeconds))),
        1, kFeedbackSuppressorMaxGateWindowSamples);
    gateEnergy_.assign(static_cast<std::size_t>(gateWindow_), 0.0f);
    resetGate();
    stats_ = Stats{};
    refreshEnvelopeSteps();
    for (auto& n : notches_) n = Notch{};
    for (auto& f : publishedFreqs_) f.store(0.0f, std::memory_order_relaxed);
    for (auto& d : publishedDepths_) d.store(0.0f, std::memory_order_relaxed);
    publishedCount_.store(0, std::memory_order_relaxed);
    setEffect(effect_);
}

int FeedbackSuppressorProcessor::copyActiveNotches(float* freqs, float* depthsDb,
                                                  int max) const noexcept {
    if (max <= 0) return 0;
    const int count = std::min(max, publishedCount_.load(std::memory_order_relaxed));
    for (int i = 0; i < count; ++i) {
        const auto index = static_cast<std::size_t>(i);
        if (freqs != nullptr)
            freqs[i] = publishedFreqs_[index].load(std::memory_order_relaxed);
        if (depthsDb != nullptr)
            depthsDb[i] = publishedDepths_[index].load(std::memory_order_relaxed);
    }
    return count;
}

int FeedbackSuppressorProcessor::copyActiveNotches(float* dest, int max) const noexcept {
    if (dest == nullptr) return 0;
    return copyActiveNotches(dest, nullptr, max);
}

void FeedbackSuppressorProcessor::setEffect(const FeedbackSuppressorEffect& effect) {
    effect_ = effect;
    effect_.strength = std::clamp(effect_.strength, 0.0f, 1.0f);
    effect_.attenuationDb = std::clamp(effect_.attenuationDb,
                                       kFeedbackSuppressorMinAttenuationDb,
                                       kFeedbackSuppressorMaxAttenuationDb);
    effect_.gainReductionMultiplier = std::clamp(
        effect_.gainReductionMultiplier,
        kFeedbackSuppressorMinGainReductionMultiplier,
        kFeedbackSuppressorMaxGainReductionMultiplier);
    effect_.attackMs = std::clamp(effect_.attackMs,
                                  kFeedbackSuppressorMinAttackMs,
                                  kFeedbackSuppressorMaxAttackMs);
    effect_.holdMs = std::clamp(effect_.holdMs,
                                kFeedbackSuppressorMinHoldMs,
                                kFeedbackSuppressorMaxHoldMs);
    effect_.releaseMs = std::clamp(effect_.releaseMs,
                                   kFeedbackSuppressorMinReleaseMs,
                                   kFeedbackSuppressorMaxReleaseMs);
    effect_.detectionDelayMs = std::clamp(effect_.detectionDelayMs,
                                          kFeedbackSuppressorMinDetectionDelayMs,
                                          kFeedbackSuppressorMaxDetectionDelayMs);
    effect_.inputSensitivityDb = std::clamp(effect_.inputSensitivityDb,
                                            kFeedbackSuppressorMinSensitivityDb,
                                            kFeedbackSuppressorMaxSensitivityDb);
    const float highPass = std::clamp(effect_.detectorHighPassHz,
                                      kFeedbackSuppressorMinDetectorHz,
                                      kFeedbackSuppressorMaxHighPassHz);
    effect_.detectorHighPassHz = highPass;
    effect_.detectorLowPassHz = std::clamp(effect_.detectorLowPassHz,
                                           std::max(kFeedbackSuppressorMinLowPassHz,
                                                    highPass + kFeedbackSuppressorDetectorGapHz),
                                           kFeedbackSuppressorMaxDetectorHz);
    sensitivityLinear_ = std::pow(10.0f, effect_.inputSensitivityDb / 20.0f);
    updateAnalysisFilters();
    refreshEnvelopeSteps();
    refreshGateThresholds();
    // Attenuation changes the peaking-filter coefficients. Refresh any cut
    // that is currently alive so the knob responds without waiting for the
    // next detector pass.
    for (auto& notch : notches_) {
        if (notch.active) updateNotchCoefficients(notch);
    }
}

void FeedbackSuppressorProcessor::refreshEnvelopeSteps() noexcept {
    const float sampleRate = static_cast<float>(std::max(1.0, sampleRate_));
    attackStep_ = effect_.attackMs <= 0.0f
        ? 1.0f
        : 1.0f / std::max(1.0f, effect_.attackMs * 0.001f * sampleRate);
    releaseStep_ = 1.0f / std::max(1.0f, effect_.releaseMs * 0.001f * sampleRate);
    holdSamples_ = std::max(0, static_cast<int>(std::lround(effect_.holdMs * 0.001f * sampleRate)));
}

void FeedbackSuppressorProcessor::refreshGateThresholds() noexcept {
    const double open = static_cast<double>(sensitivityLinear_) * sensitivityLinear_;
    // Both channels contribute, and the running sum spans the whole window.
    gateOpenEnergy_ = open * 2.0 * static_cast<double>(gateWindow_);
    gateCloseEnergy_ = gateOpenEnergy_
        * static_cast<double>(kFeedbackSuppressorGateCloseRatio)
        * static_cast<double>(kFeedbackSuppressorGateCloseRatio);
    gateCloseDwell_ = std::max(1, static_cast<int>(std::lround(
        sampleRate_ * static_cast<double>(kFeedbackSuppressorGateCloseSeconds))));
    gateResetDwell_ = std::max(1, static_cast<int>(std::lround(
        sampleRate_ * static_cast<double>(kFeedbackSuppressorGateResetSeconds))));
}

void FeedbackSuppressorProcessor::resetGate() noexcept {
    std::fill(gateEnergy_.begin(), gateEnergy_.end(), 0.0f);
    gateEnergySum_ = 0.0;
    gateWrite_ = 0;
    gateClosedSamples_ = 0;
    gateFilled_ = 0;
    gateOpen_ = false;
}

void FeedbackSuppressorProcessor::updateNotchCoefficients(Notch& notch) const noexcept {
    const float attenuation = std::clamp(notch.depthDb,
                                         kFeedbackSuppressorMinAttenuationDb,
                                         kFeedbackSuppressorMaxAttenuationDb);
    const float a = std::pow(10.0f, -attenuation / 40.0f);
    const float binWidth = notch.binWidthHz > 0.0f
        ? notch.binWidthHz
        : static_cast<float>(sampleRate_) / static_cast<float>(kHighAnalysisSize);
    const float q = feedbackSuppressorNotchQ(attenuation, notch.freq, binWidth);
    const float w0 = 2.0f * kPi * notch.freq / static_cast<float>(sampleRate_);
    const float alpha = std::sin(w0) / (2.0f * q);
    const float cosw = std::cos(w0);
    const float a0 = 1.0f + alpha / a;
    notch.b0 = (1.0f + alpha * a) / a0;
    notch.b1 = (-2.0f * cosw) / a0;
    notch.b2 = (1.0f - alpha * a) / a0;
    notch.a1 = (-2.0f * cosw) / a0;
    notch.a2 = (1.0f - alpha / a) / a0;
}

void FeedbackSuppressorProcessor::reset() noexcept {
    closeGate();
    resetGate();
}

void FeedbackSuppressorProcessor::clearAnalysisHistory() noexcept {
    analysisWrite_ = 0;
    analysisCount_ = 0;
    for (auto& buffer : analysisBuffer_) std::fill(buffer.begin(), buffer.end(), 0.0f);
    reductionDb_ = 0.0f;
    clearCandidates();
    detectorHighPass_.clear();
    detectorLowPass_.clear();
}

void FeedbackSuppressorProcessor::clearCandidates() noexcept {
    for (auto& candidate : candidates_) candidate = Candidate{};
}

void FeedbackSuppressorProcessor::DetectorFilter::design(const std::array<dsp::Biquad, 4>& coeffs,
                                                         int count) noexcept {
    // Settings that leave the filter alone leave the audio in it alone too.
    bool same = used == count;
    for (std::size_t i = 0; i < sections.size(); ++i) same = same && sections[i].coeffs == coeffs[i];
    if (same) return;
    for (std::size_t i = 0; i < sections.size(); ++i) sections[i].coeffs = coeffs[i];
    used = count;
    clear();
}

void FeedbackSuppressorProcessor::DetectorFilter::clear() noexcept {
    for (Section& section : sections) section.z1L = section.z2L = section.z1R = section.z2R = 0.0f;
}

void FeedbackSuppressorProcessor::DetectorFilter::process(float* left, float* right, int frames) noexcept {
    for (int i = 0; i < used; ++i) {
        Section& section = sections[static_cast<std::size_t>(i)];
        dsp::applyBiquad(left, right, frames, section.coeffs, section.z1L, section.z2L, section.z1R, section.z2R);
    }
}

void FeedbackSuppressorProcessor::updateAnalysisFilters() noexcept {
    // Four cascaded RBJ sections form an 8th-order (48 dB/oct) Butterworth
    // filter at either end of the analysis signal. This keeps DC, sub-bass
    // rumble and loud out-of-band content out of the detector without touching
    // the audio output. The FFT search already ignores bins outside the band,
    // but a loud tone there still leaks into in-band bins through the window.
    constexpr std::array<double, 4> kButterworthQ{
        0.5097955791041592, 0.6013448869350453,
        0.8999762231364156, 2.5629154477415055};
    const double fs = std::max(1.0, sampleRate_);
    std::array<dsp::Biquad, 4> sections;

    // At the minimum knob position there is no low cutoff at all: an 8th-order
    // filter tuned to 20 Hz still colours the first two octaves, and a bass
    // note or a resonance at 89 Hz must not lose level before it reaches the
    // peak picker. That position runs a single 5 Hz DC-blocking section instead.
    const bool bypassed = effect_.detectorHighPassHz <= kFeedbackSuppressorHighPassBypassHz + 0.5f;
    const double low = std::clamp(
        bypassed ? static_cast<double>(kFeedbackSuppressorDcBlockerHz)
                 : static_cast<double>(effect_.detectorHighPassHz),
        1.0, std::min(20000.0, fs * 0.45));
    double w0 = 2.0 * dsp::kPi * low / fs;
    double cosw = std::cos(w0);
    for (std::size_t i = 0; i < sections.size(); ++i) {
        const double alpha = std::sin(w0) / (2.0 * (bypassed ? 0.7071067811865476 : kButterworthQ[i]));
        sections[i] = filterSection((1.0 + cosw) * 0.5, -(1.0 + cosw), (1.0 + cosw) * 0.5,
                                    1.0 + alpha, -2.0 * cosw, 1.0 - alpha);
    }
    detectorHighPass_.design(sections, bypassed ? 1 : 4);

    const double high = std::clamp(static_cast<double>(effect_.detectorLowPassHz), 40.0,
                                   std::min(20000.0, fs * 0.5 * 0.95));
    w0 = 2.0 * dsp::kPi * high / fs;
    cosw = std::cos(w0);
    for (std::size_t i = 0; i < sections.size(); ++i) {
        const double alpha = std::sin(w0) / (2.0 * kButterworthQ[i]);
        sections[i] = filterSection((1.0 - cosw) * 0.5, 1.0 - cosw, (1.0 - cosw) * 0.5,
                                    1.0 + alpha, -2.0 * cosw, 1.0 - alpha);
    }
    detectorLowPass_.design(sections, 4);
}

// Calls use(from, at, count) for the newest samples of the history, the oldest of
// them first: `count` samples from position `from` of the ring are number `at`
// and following. Two calls at most.
template <class Use>
void FeedbackSuppressorProcessor::eachNewest(int samples, Use&& use) const noexcept {
    // The size is a power of two, so the ring wrap is a mask.
    int from = (analysisWrite_ - samples) & (kLowAnalysisSize - 1);
    for (int done = 0; done < samples; from = 0) {
        const int count = std::min(samples - done, kLowAnalysisSize - from);
        use(from, done, count);
        done += count;
    }
}

void FeedbackSuppressorProcessor::closeGate() noexcept {
    // Drop every cut and every sample the detector has seen. When the gate
    // reopens the processor starts from silence instead of applying a stale
    // notch to the first transient.
    for (auto& notch : notches_) notch = Notch{};
    for (auto& freq : publishedFreqs_) freq.store(0.0f, std::memory_order_relaxed);
    for (auto& depth : publishedDepths_) depth.store(0.0f, std::memory_order_relaxed);
    publishedCount_.store(0, std::memory_order_relaxed);
    clearAnalysisHistory();
    framesSinceAnalysis_ = 0;
    gateOpen_ = false;
    gateClosedSamples_ = 0;
}

void FeedbackSuppressorProcessor::analyze() {
    using dsp::Quad;
    if (sampleRate_ <= 0.0) return;
    // Windows and butterflies exist only after prepare(); without them there is
    // no detector to run (a default-constructed processor is never rendered).
    if (highWindow_.size() != static_cast<std::size_t>(kHighAnalysisSize)
        || lowWindow_.size() != static_cast<std::size_t>(kLowAnalysisSize)
        || highFft_.size() != kHighAnalysisSize || lowFft_.size() != kLowAnalysisSize) {
        return;
    }
    detections_.clear();
    const int maxCuts = std::min(kMaxNotches,
                                 feedbackSuppressorCutCount(effect_.strength));

    // High band: the fast 2048-point FFT still reacts every 10.7 ms. Its
    // lowest bin is ~23.4 Hz at 48 kHz, which is fine above the split. It keeps
    // the mono sum: above the split a cancelled stereo component is rare and
    // the single view is less noisy.
    if (analysisCount_ >= kHighAnalysisSize) {
        const int n = kHighAnalysisSize;
        eachNewest(n, [this](int from, int at, int count) {
            const float* const left = analysisBuffer_[0].data() + from;
            const float* const right = analysisBuffer_[1].data() + from;
            const float* const window = highWindow_.data() + at;
            float* const out = fftReal_.data() + at;
            for (int i = 0; i < count; ++i) out[i] = 0.5f * (left[i] + right[i]) * window[i];
        });
        std::fill(fftImag_.begin(), fftImag_.end(), 0.0f);
        highFft_.forward(fftReal_.data(), fftImag_.data());
        for (int i = 0; i < n / 2; i += Quad::kSize) {
            const Quad re = Quad::load(fftReal_.data() + i);
            const Quad im = Quad::load(fftImag_.data() + i);
            (re * re + im * im).sqrt().store(mags_.data() + i);
        }
        mags_[0] = 0.0f; // DC is not a tone
        analyzeSpectrum(n, mags_,
                        std::max(effect_.detectorHighPassHz, kAnalysisSplitHz),
                        effect_.detectorLowPassHz, maxCuts);
    }

    // Low band: 8192 samples gives ~5.9 Hz bins at 48 kHz. That is enough
    // resolution to put a bass cut on the resonance instead of on a neighbour
    // 20+ Hz away. It needs 170 ms of history, so it starts later than the
    // high band and does not slow the high-band response.
    //
    // This transform stays on every analysis hop rather than every second one.
    // Candidate confirmation counts passes, not time: a skipped low-band pass
    // would register as a miss, and updateNotches() rejects a candidate whose
    // hitRatio drops below 0.8 (allowedMisses is 2 only for confirmPasses >= 4),
    // so a low peak reported on alternate hops could never reach a cut. The
    // 240 ms first-cut probes in the detector tests also assume ~10.7 ms hops.
    //
    // Both channels go through one complex transform: left in the real part,
    // right in the imaginary part, then split with the Hermitian pair. Taking
    // the larger per-channel magnitude means feedback that arrives in opposite
    // polarity on L and R cannot cancel out of the detector.
    if (analysisCount_ >= kLowAnalysisSize) {
        const int n = kLowAnalysisSize;
        eachNewest(n, [this](int from, int at, int count) {
            const float* const left = analysisBuffer_[0].data() + from;
            const float* const right = analysisBuffer_[1].data() + from;
            const float* const window = lowWindow_.data() + at;
            float* const outRe = fftLowReal_.data() + at;
            float* const outIm = fftLowImag_.data() + at;
            for (int i = 0; i < count; ++i) outRe[i] = left[i] * window[i];
            for (int i = 0; i < count; ++i) outIm[i] = right[i] * window[i];
        });
        lowFft_.forward(fftLowReal_.data(), fftLowImag_.data());
        const float* const re = fftLowReal_.data();
        const float* const im = fftLowImag_.data();
        const Quad half = Quad::all(0.5f);
        for (int i = 1; i < n / 2; i += Quad::kSize) {
            // Bins i and following with their mirror images n - i and before.
            const int mirror = n - i - (Quad::kSize - 1);
            const Quad xr = Quad::load(re + i);
            const Quad xi = Quad::load(im + i);
            const Quad yr = Quad::load(re + mirror).reversed();
            const Quad yi = Quad::load(im + mirror).reversed();
            const Quad leftRe = half * (xr + yr);
            const Quad leftIm = half * (xi - yi);
            const Quad rightRe = half * (xi + yi);
            const Quad rightIm = half * (yr - xr);
            Quad::max(leftRe * leftRe + leftIm * leftIm, rightRe * rightRe + rightIm * rightIm)
                .sqrt()
                .store(magsLow_.data() + i);
        }
        analyzeSpectrum(n, magsLow_,
                        effect_.detectorHighPassHz,
                        std::min(effect_.detectorLowPassHz, kAnalysisSplitHz), maxCuts);
    }

    // Rank the two bands against each other before the user's cut budget is
    // spent. levelDb is already normalized per window, so a 68 Hz resonance and
    // a 1 kHz howl compare fairly. A detection that straddles the split is
    // merged into the stronger of the pair.
    std::sort(detections_.begin(), detections_.end(),
              [](const Detection& a, const Detection& b) {
                  return a.levelDb > b.levelDb;
              });
    int kept = 0;
    for (int i = 0; i < static_cast<int>(detections_.size()) && kept < maxCuts; ++i) {
        const auto& candidate = detections_[static_cast<std::size_t>(i)];
        bool duplicate = false;
        for (int j = 0; j < kept; ++j) {
            const auto& keptDetection = detections_[static_cast<std::size_t>(j)];
            const float bin = std::max(candidate.binWidthHz, keptDetection.binWidthHz);
            if (std::fabs(candidate.freq - keptDetection.freq) <= bin * 1.25f) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) detections_[static_cast<std::size_t>(kept++)] = candidate;
    }
    detections_.resize(static_cast<std::size_t>(kept));
    updateNotches(detections_);
}

void FeedbackSuppressorProcessor::analyzeSpectrum(
    int fftSize, const std::vector<float>& mags,
    float bandLowHz, float bandHighHz, int budget) {
    if (fftSize < 16 || mags.empty() || sampleRate_ <= 0.0) return;
    const int half = fftSize / 2;
    const float binWidth = static_cast<float>(sampleRate_) / static_cast<float>(fftSize);
    const int lowBin = std::max(1, static_cast<int>(std::ceil(bandLowHz / binWidth)));
    const int highBin = std::min(half - 1, static_cast<int>(std::floor(bandHighHz / binWidth)));
    if (highBin < lowBin) return;

    float sumMag = 0.0f;
    float bandMax = 0.0f;
    int bandMaxBin = lowBin;
    for (int i = lowBin; i <= highBin; ++i) {
        const float mag = mags[static_cast<std::size_t>(i)];
        sumMag += mag;
        if (mag > bandMax) {
            bandMax = mag;
            bandMaxBin = i;
        }
    }
    // Only the high band is held against the loudest bin of all.
    float globalMax = 0.0f;
    int globalMaxBin = 0;
    for (int i = 1; fftSize != kLowAnalysisSize && i < half; ++i) {
        const float mag = mags[static_cast<std::size_t>(i)];
        if (mag > globalMax) {
            globalMax = mag;
            globalMaxBin = i;
        }
    }
    const float avg = sumMag / static_cast<float>(highBin - lowBin + 1);
    bandMax = std::max(bandMax, 1e-12f);
    const float referenceMax = fftSize == kLowAnalysisSize ? bandMax : globalMax;
    const float gateAmplitude = std::pow(10.0f, effect_.inputSensitivityDb / 20.0f);
    const float absoluteFloor = 0.25f * static_cast<float>(fftSize) * gateAmplitude * 0.5f;
    const float peakFloor = std::max({avg * 1.5f, bandMax * 0.02f, referenceMax * 0.05f, absoluteFloor});

    const int firstPeakBin = std::max(1, lowBin);
    const int lastPeakBin = std::min(half - 2, highBin);
    // The 8192-point low band resolves much narrower peaks, so a 4-bin
    // neighbourhood would include a neighbouring bass resonance and mask the
    // odd one out. Keep the high-band radius for noise rejection, but use a
    // tighter local baseline for the low band.
    const int prominenceRadius = fftSize == kLowAnalysisSize ? 2 : 4;
    constexpr int kGuardBins = 1;
    peaks_.clear();
    for (int i = firstPeakBin; i <= lastPeakBin; ++i) {
        const float center = mags[static_cast<std::size_t>(i)];
        if (center <= peakFloor) continue;
        if (center < mags[static_cast<std::size_t>(i - 1)]
            || center <= mags[static_cast<std::size_t>(i + 1)]) {
            continue;
        }

        std::array<float, 8> neighbours{};
        int neighbourCount = 0;
        for (int j = i - prominenceRadius; j <= i + prominenceRadius; ++j) {
            if (j < 1 || j >= half) continue;
            if (std::abs(j - i) <= kGuardBins) continue;
            neighbours[static_cast<std::size_t>(neighbourCount++)] =
                mags[static_cast<std::size_t>(j)];
        }
        float tonalityDb = 0.0f;
        const int minNeighbours = fftSize == kLowAnalysisSize ? 2 : 3;
        if (neighbourCount >= minNeighbours) {
            std::sort(neighbours.begin(), neighbours.begin() + neighbourCount);
            const float localMedian =
                neighbours[static_cast<std::size_t>(neighbourCount / 2)];
            tonalityDb = 20.0f * std::log10(
                std::max(1e-12f, center) / std::max(1e-12f, localMedian));
            // Always keep the strongest in-band peak: it is the one a relative
            // test must never discard, even when the spectrum around it is
            // dense or the peak is clipped. Noise is not a peak, though: if the
            // strongest bin is only a few dB above its neighbours, let the
            // ordinary tonality test reject it.
            if (i == bandMaxBin) {
                if (fftSize != kLowAnalysisSize && i != globalMaxBin && tonalityDb < 6.0f) continue;
                tonalityDb = std::max(tonalityDb, 6.0f);
            } else if (tonalityDb < 6.0f) {
                continue;
            }
        }

        const float regionThreshold = center * 0.5011872336f;
        int leftBin = i;
        while (leftBin > 1 && mags[static_cast<std::size_t>(leftBin - 1)] >= regionThreshold) {
            --leftBin;
        }
        int rightBin = i;
        while (rightBin < half - 1
               && mags[static_cast<std::size_t>(rightBin + 1)] >= regionThreshold) {
            ++rightBin;
        }

        const float left = std::log(std::max(1e-12f, mags[static_cast<std::size_t>(i - 1)]));
        const float middle = std::log(std::max(1e-12f, center));
        const float right = std::log(std::max(1e-12f, mags[static_cast<std::size_t>(i + 1)]));
        const float denom = left - 2.0f * middle + right;
        const bool plateau = mags[static_cast<std::size_t>(i - 1)] > center * 0.95f
                          || mags[static_cast<std::size_t>(i + 1)] > center * 0.95f;
        float offset = 0.0f;
        bool fitted = false;
        // A half-bin tone puts equal energy in two bins. The picker keeps the
        // upper one, so a 3-point parabola reports a full 0.5-bin error and the
        // side it picks flips from pass to pass as the window moves. A
        // five-point least-squares vertex is symmetric across that plateau and
        // finds the centre between the bins. Only trust it when the peak is
        // isolated: a clipped or broad peak leaves energy in the outer bins and
        // falls back to the conservative 3-point path.
        if (plateau && fftSize == kLowAnalysisSize && i >= 2 && i + 2 < half
            && mags[static_cast<std::size_t>(i - 2)] < center * 0.5f
            && mags[static_cast<std::size_t>(i + 2)] < center * 0.5f) {
            const float y0 = std::log(std::max(1e-12f, mags[static_cast<std::size_t>(i - 2)]));
            const float y1 = left;
            const float y2 = middle;
            const float y3 = right;
            const float y4 = std::log(std::max(1e-12f, mags[static_cast<std::size_t>(i + 2)]));
            const float b = (-2.0f * y0 - y1 + y3 + 2.0f * y4) / 10.0f;
            const float a = ((4.0f * y0 + y1 + y3 + 4.0f * y4)
                             - 2.0f * (y0 + y1 + y2 + y3 + y4)) / 14.0f;
            if (a < -1e-4f) {
                offset = std::clamp(-b / (2.0f * a), -1.0f, 1.0f);
                fitted = std::isfinite(offset);
            }
        }
        if (!fitted && !plateau && denom < -1e-6f) {
            offset = 0.5f * (left - right) / denom;
            offset = std::clamp(offset, -0.5f, 0.5f);
            if (!std::isfinite(offset)) offset = 0.0f;
        }
        const float peakDbfs = 20.0f * std::log10(
            std::max(1e-12f, center) / (static_cast<float>(fftSize) * 0.25f));
        peaks_.push_back({center,
                          static_cast<float>(i) + offset,
                          static_cast<float>(leftBin),
                          static_cast<float>(rightBin),
                          tonalityDb,
                          peakDbfs});
    }
    std::sort(peaks_.begin(), peaks_.end(), [](const Peak& a, const Peak& b) {
        return a.magnitude > b.magnitude;
    });

    const bool lowResolution = fftSize == kLowAnalysisSize;
    const float mergeHz = lowResolution
        ? binWidth * 1.25f
        : binWidth * 2.0f;
    // Each band contributes its own shortlist; the caller ranks the merged
    // pool against the user's cut budget afterwards. Filling the budget here
    // would let whichever transform runs first starve the other band.
    int added = 0;
    for (const auto& peak : peaks_) {
        if (added >= budget) break;
        const float f = peak.bin * static_cast<float>(sampleRate_) / static_cast<float>(fftSize);
        if (f < bandLowHz || f > bandHighHz) continue;

        bool duplicate = false;
        for (const auto& existing : detections_) {
            const bool sameScale =
                std::fabs(existing.binWidthHz - binWidth) < 0.01f;
            const bool regionsOverlap = sameScale
                                     && peak.leftBin <= existing.rightBin
                                     && peak.rightBin >= existing.leftBin;
            const bool closeByHz = std::fabs(existing.freq - f) < mergeHz;
            // At low frequencies a wider FFT makes it possible to resolve two
            // genuinely separate resonances whose -6 dB regions still touch.
            // Keep them only when there is a real valley between the peaks;
            // otherwise they are two samples of the same broad resonance.
            bool distinctValley = false;
            if (lowResolution && sameScale && regionsOverlap
                && std::fabs(existing.freq - f) >= binWidth * 0.9f) {
                int a = static_cast<int>(std::lround(existing.freq / binWidth));
                int b = static_cast<int>(std::lround(f / binWidth));
                a = std::clamp(a, 1, half - 2);
                b = std::clamp(b, 1, half - 2);
                if (a > b) std::swap(a, b);
                float valley = std::numeric_limits<float>::max();
                for (int k = a + 1; k < b; ++k) {
                    valley = std::min(valley, mags[static_cast<std::size_t>(k)]);
                }
                if (valley < std::numeric_limits<float>::max()) {
                    const float valleyDb = 20.0f * std::log10(
                        std::max(1e-12f, valley) / (static_cast<float>(fftSize) * 0.25f));
                    const float weakerDb = std::min(existing.levelDb, peak.levelDb);
                    distinctValley = valleyDb < weakerDb - 4.0f;
                }
            }
            if (closeByHz || (regionsOverlap && !distinctValley)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;

        detections_.push_back({f,
                               dynamicDepthDb(effect_.attenuationDb,
                                              peak.levelDb,
                                              effect_.inputSensitivityDb,
                                              effect_.gainReductionMultiplier),
                               peak.tonalityDb,
                               peak.levelDb,
                               peak.leftBin,
                               peak.rightBin,
                               binWidth});
        ++added;
    }
}

void FeedbackSuppressorProcessor::updateNotches(
    const std::vector<Detection>& detections, bool ageCandidates) {
    ++analysisPass_;
    std::array<Notch, kMaxNotches> next{};
    std::array<bool, kMaxNotches> used{};
    int count = 0;
    const int maxCuts = std::min(kMaxNotches, feedbackSuppressorCutCount(effect_.strength));

    const float analysisBinWidth = sampleRate_ > 0.0
        ? static_cast<float>(sampleRate_ / static_cast<double>(kHighAnalysisSize))
        : 23.4f;

    // Match tolerances follow frequency instead of using one fixed Hz radius.
    // At 60 Hz a 2.5-bin radius is ~59 Hz and can merge two separate low
    // resonances; at 1 kHz the same radius is unnecessarily tight. One to two
    // bins keeps bin-to-bin movement of a single peak together while still
    // allowing close but distinct low tones to separate.
    const auto matchTolerance = [analysisBinWidth](float frequencyHz, float bandwidthHz) {
        const float bin = bandwidthHz > 0.0f ? bandwidthHz : analysisBinWidth;
        return std::clamp(frequencyHz * 0.03f, bin * 1.1f, bin * 1.5f);
    };

    const int detectionCount = std::min(static_cast<int>(detections.size()), kMaxNotches);
    std::array<bool, kMaxNotches> protectedPartials{};
    for (int fundamentalIndex = 0; fundamentalIndex < detectionCount; ++fundamentalIndex) {
        const auto& fundamental = detections[static_cast<std::size_t>(fundamentalIndex)];
        if (fundamental.freq < 70.0f || fundamental.freq > 500.0f) continue;

        std::array<bool, kMaxNotches> matchingPartials{};
        int matchedHarmonics = 0;
        for (int harmonic = 2; harmonic <= 8; ++harmonic) {
            const float expectedHz = fundamental.freq * static_cast<float>(harmonic);
            int closestIndex = -1;
            float closestDistance = 1.0e9f;
            for (int partialIndex = 0; partialIndex < detectionCount; ++partialIndex) {
                if (partialIndex == fundamentalIndex) continue;
                const auto& partial = detections[static_cast<std::size_t>(partialIndex)];
                const float distance = std::fabs(partial.freq - expectedHz);
                if (distance > matchTolerance(expectedHz, partial.binWidthHz)
                    || distance >= closestDistance) continue;
                closestIndex = partialIndex;
                closestDistance = distance;
            }
            if (closestIndex >= 0) {
                matchingPartials[static_cast<std::size_t>(closestIndex)] = true;
                ++matchedHarmonics;
            }
        }

        if (matchedHarmonics < 2) continue;
        for (int partialIndex = 0; partialIndex < detectionCount; ++partialIndex) {
            if (matchingPartials[static_cast<std::size_t>(partialIndex)]) {
                protectedPartials[static_cast<std::size_t>(partialIndex)] = true;
            }
        }
    }

    // A new frequency must survive several detector passes before it earns a
    // cut. This is the main defence against short voice peaks and musical
    // transients. One or two missed hops are tolerated so a single noisy FFT
    // frame does not restart the whole confirmation window.
    const float intervalMs = 1000.0f * static_cast<float>(kAnalysisInterval)
        / static_cast<float>(std::max(1.0, sampleRate_));
    const int confirmPasses = std::max(
        1, static_cast<int>(std::ceil(effect_.detectionDelayMs / intervalMs)));
    const int allowedMisses = confirmPasses >= 4 ? 2 : (confirmPasses >= 2 ? 1 : 0);

    // Louder peaks are already well clear of the input gate, so they need less
    // confirmation than a quiet peak hovering just above it. Scaling by the
    // gate-to-peak amplitude ratio makes strong feedback engage immediately
    // while still protecting against quiet voice/music peaks.
    const float gateAmplitude = std::pow(10.0f, effect_.inputSensitivityDb / 20.0f);
    const auto confirmPassesForLevel = [confirmPasses, gateAmplitude](float levelDb) {
        const float peakAmplitude = std::pow(10.0f, levelDb / 20.0f);
        const float scale = std::clamp(gateAmplitude / std::max(1.0e-9f, peakAmplitude),
                                       0.35f, 1.5f);
        return std::max(1, static_cast<int>(std::ceil(
            static_cast<float>(confirmPasses) * scale)));
    };
    const int maxCandidateHits = std::max(confirmPasses * 2 + 2, confirmPasses + 4);

    // Keep existing cuts first. A detection that lands on an active cut only
    // refreshes its Hold and depth; its frequency glides toward the detection
    // instead of hard-locking to the first estimate.
    for (int p = 0; p < detectionCount && count < maxCuts; ++p) {
        if (protectedPartials[static_cast<std::size_t>(p)]) continue;
        const auto& detection = detections[static_cast<std::size_t>(p)];
        const float tolerance = matchTolerance(detection.freq, detection.binWidthHz);
        bool matched = false;
        for (int i = 0; i < kMaxNotches; ++i) {
            if (used[static_cast<std::size_t>(i)]) continue;
            const auto& old = notches_[static_cast<std::size_t>(i)];
            if (!old.active || std::fabs(old.freq - detection.freq) > tolerance) continue;

            Notch notch = old;
            notch.targetDepthDb = detection.depthDb;
            notch.depthDb += 0.25f * (detection.depthDb - notch.depthDb);
            if (detection.binWidthHz > 0.0f) notch.binWidthHz = detection.binWidthHz;
            // Follow a moving resonance in small steps. The cap is half a bin
            // per analysis pass, which converges quickly without jumping to a
            // neighboring harmonic or chasing noise.
            const float maxStepHz = notch.binWidthHz * 0.5f;
            const float correction = std::clamp(0.45f * (detection.freq - notch.freq),
                                                -maxStepHz, maxStepHz);
            notch.freq = std::clamp(notch.freq + correction,
                                    effect_.detectorHighPassHz,
                                    effect_.detectorLowPassHz);
            notch.target = 1.0f;
            notch.holdSamples = holdSamples_;
            notch.levelDb = detection.levelDb;
            used[static_cast<std::size_t>(i)] = true;
            updateNotchCoefficients(notch);
            next[static_cast<std::size_t>(count++)] = notch;
            matched = true;
            break;
        }
        if (matched) continue;

        // Not an existing cut: track it as a candidate. Candidate frequency
        // and tonality are smoothed over hits, which keeps a bin-boundary peak
        // from wobbling on every FFT pass.
        int candidateIndex = -1;
        for (int i = 0; i < kMaxNotches; ++i) {
            auto& candidate = candidates_[static_cast<std::size_t>(i)];
            if (candidate.hits <= 0) continue;
            if (candidate.lastSeenPass == analysisPass_) continue;
            const float candidateTolerance =
                matchTolerance(candidate.freq, candidate.binWidthHz);
            if (std::fabs(candidate.freq - detection.freq) <= candidateTolerance) {
                candidateIndex = i;
                break;
            }
        }
        if (candidateIndex < 0) {
            for (int i = 0; i < kMaxNotches; ++i) {
                if (candidates_[static_cast<std::size_t>(i)].hits <= 0) {
                    candidateIndex = i;
                    break;
                }
            }
        }
        if (candidateIndex >= 0) {
            auto& candidate = candidates_[static_cast<std::size_t>(candidateIndex)];
            if (candidate.hits <= 0) {
                candidate = Candidate{};
                candidate.freq = detection.freq;
                candidate.firstLevelDb = detection.levelDb;
                candidate.binWidthHz = detection.binWidthHz;
            } else {
                candidate.freq = 0.7f * candidate.freq + 0.3f * detection.freq;
                if (detection.binWidthHz > 0.0f) candidate.binWidthHz = detection.binWidthHz;
            }
            candidate.depthDb = detection.depthDb;
            candidate.tonalityDb = candidate.hits <= 0
                ? detection.tonalityDb
                : 0.7f * candidate.tonalityDb + 0.3f * detection.tonalityDb;
            candidate.lastLevelDb = detection.levelDb;
            candidate.hits = std::min(maxCandidateHits, candidate.hits + 1);
            candidate.misses = 0;
            candidate.lastSeenPass = analysisPass_;
        }
    }

    // Preserve unmatched cuts through Hold, then Release. They keep their
    // established frequency; a nearby new detection does not make them jump.
    for (int i = 0; i < kMaxNotches && count < maxCuts; ++i) {
        if (used[static_cast<std::size_t>(i)]) continue;
        const auto& old = notches_[static_cast<std::size_t>(i)];
        if (!old.active) continue;
        Notch notch = old;
        if (notch.holdSamples > 0) {
            notch.holdSamples = std::max(0, notch.holdSamples - kAnalysisInterval);
            notch.target = 1.0f;
        } else {
            notch.target = 0.0f;
        }
        if (notch.target <= 0.0f && notch.envelope <= 0.0001f) continue;
        updateNotchCoefficients(notch);
        next[static_cast<std::size_t>(count++)] = notch;
    }

    // Age candidates that were not seen in this pass. A couple of misses are
    // allowed; more than that means the peak is gone, not merely noisy. While
    // the gate is closed the detector is frozen: the kept samples are still
    // valid, so confirmation progress must survive a brief level dip.
    if (ageCandidates) {
        for (int i = 0; i < kMaxNotches; ++i) {
            auto& candidate = candidates_[static_cast<std::size_t>(i)];
            if (candidate.hits <= 0 || candidate.lastSeenPass == analysisPass_) continue;
            ++candidate.misses;
            if (candidate.misses > allowedMisses) candidate = Candidate{};
        }
    }

    const auto candidateIsEligible = [&](const Candidate& candidate) {
        if (candidate.hits <= 0) return false;
        const float growthDb = candidate.lastLevelDb - candidate.firstLevelDb;
        const int candidateConfirmPasses = confirmPassesForLevel(candidate.lastLevelDb);
        const int requiredHits = std::max(
            1, candidateConfirmPasses - (growthDb >= 3.0f ? 1 : 0));
        const int totalPasses = candidate.hits + candidate.misses;
        const float hitRatio = totalPasses > 0
            ? static_cast<float>(candidate.hits) / static_cast<float>(totalPasses)
            : 0.0f;
        return totalPasses >= candidateConfirmPasses
            && candidate.hits >= requiredHits
            && hitRatio >= 0.8f
            && candidate.tonalityDb >= 5.0f;
    };

    const auto makeNotchFromCandidate = [](const Candidate& candidate) {
        Notch notch;
        notch.active = true;
        notch.freq = candidate.freq;
        notch.depthDb = candidate.depthDb;
        notch.targetDepthDb = candidate.depthDb;
        notch.target = 1.0f;
        notch.levelDb = candidate.lastLevelDb;
        notch.binWidthHz = candidate.binWidthHz > 0.0f
            ? candidate.binWidthHz
            : 23.4f;
        return notch;
    };

    // Promote confirmed new candidates after active and held cuts have their
    // slots. If the rack is full, a clearly stronger candidate may replace a
    // held cut that is already halfway through its hold; otherwise Hold stays
    // authoritative.
    for (int i = 0; i < kMaxNotches; ++i) {
        auto& candidate = candidates_[static_cast<std::size_t>(i)];
        bool isProtectedPartial = false;
        for (int p = 0; p < detectionCount; ++p) {
            if (!protectedPartials[static_cast<std::size_t>(p)]) continue;
            const auto& partial = detections[static_cast<std::size_t>(p)];
            if (std::fabs(candidate.freq - partial.freq)
                <= matchTolerance(candidate.freq, candidate.binWidthHz)) {
                isProtectedPartial = true;
                break;
            }
        }
        if (isProtectedPartial) continue;
        if (!candidateIsEligible(candidate)) {
            if (candidate.hits > 0 && candidate.lastSeenPass == analysisPass_) {
                ++stats_.candidateRejections;
            }
            continue;
        }

        // A confirmed candidate may be a bin-boundary sibling of a cut that
        // was just promoted in this pass. Merge it into that cut instead of
        // opening a second notch beside the same resonance.
        bool mergedIntoExisting = false;
        for (int j = 0; j < count; ++j) {
            auto& existing = next[static_cast<std::size_t>(j)];
            if (existing.target < 1.0f) continue;
            if (std::fabs(existing.freq - candidate.freq)
                    > matchTolerance(candidate.freq, candidate.binWidthHz)) continue;
            existing.targetDepthDb = candidate.depthDb;
            existing.depthDb = 0.25f * existing.depthDb + 0.75f * candidate.depthDb;
            existing.target = 1.0f;
            existing.holdSamples = holdSamples_;
            existing.levelDb = std::max(existing.levelDb, candidate.lastLevelDb);
            updateNotchCoefficients(existing);
            candidate = Candidate{};
            mergedIntoExisting = true;
            break;
        }
        if (mergedIntoExisting) continue;

        if (count < maxCuts) {
            Notch notch = makeNotchFromCandidate(candidate);
            notch.holdSamples = holdSamples_;
            updateNotchCoefficients(notch);
            next[static_cast<std::size_t>(count++)] = notch;
            ++stats_.promotions;
            candidate = Candidate{};
            continue;
        }

        // The rack is full. Cross-band ranking decided which cuts were worth
        // opening, but a loud high-band howl can still own the bank when a
        // stronger bass resonance confirms one hop later. Replace the weakest
        // cut when the confirmed candidate is clearly louder; keep a wide
        // margin so two similar peaks do not trade places on every pass.
        if (effect_.holdMs <= 0.0f) continue;
        if (candidate.tonalityDb < 8.0f) continue;
        int replaceIndex = -1;
        float weakestLevel = 1.0e9f;
        for (int j = 0; j < count; ++j) {
            const auto& held = next[static_cast<std::size_t>(j)];
            if (held.levelDb < weakestLevel) {
                weakestLevel = held.levelDb;
                replaceIndex = j;
            }
        }
        if (replaceIndex < 0 || candidate.lastLevelDb < weakestLevel + 6.0f) continue;

        Notch notch = makeNotchFromCandidate(candidate);
        notch.holdSamples = holdSamples_;
        updateNotchCoefficients(notch);
        next[static_cast<std::size_t>(replaceIndex)] = notch;
        ++stats_.preemptions;
        candidate = Candidate{};
    }

    // Final separation pass: a bin-boundary sibling can still reach this point
    // as a separate candidate. Keep one cut per resonance region so the UI
    // never shows two notches on either side of the same peak.
    for (int i = 0; i < count; ++i) {
        for (int j = i + 1; j < count; ) {
            const float bin = next[static_cast<std::size_t>(i)].binWidthHz > 0.0f
                ? next[static_cast<std::size_t>(i)].binWidthHz
                : analysisBinWidth;
            const float separation = bin * (bin < 12.0f ? 1.25f : 2.0f);
            if (std::fabs(next[static_cast<std::size_t>(i)].freq
                          - next[static_cast<std::size_t>(j)].freq)
                    <= separation) {
                if (next[static_cast<std::size_t>(j)].depthDb
                        > next[static_cast<std::size_t>(i)].depthDb) {
                    next[static_cast<std::size_t>(i)] = next[static_cast<std::size_t>(j)];
                }
                next[static_cast<std::size_t>(j)] = next[static_cast<std::size_t>(count - 1)];
                --count;
                continue;
            }
            ++j;
        }
    }

    notches_ = next;
    for (int i = 0; i < kMaxNotches; ++i) {
        publishedFreqs_[static_cast<std::size_t>(i)].store(
            i < count ? next[static_cast<std::size_t>(i)].freq : 0.0f,
            std::memory_order_relaxed);
        publishedDepths_[static_cast<std::size_t>(i)].store(
            i < count ? next[static_cast<std::size_t>(i)].depthDb
                            * next[static_cast<std::size_t>(i)].envelope
                      : 0.0f,
            std::memory_order_relaxed);
    }
    publishedCount_.store(count, std::memory_order_relaxed);
}

// Bypassed: forgets the audio it holds, the detector's and that inside the cuts,
// so none of it comes out later. The cuts themselves are there again right away.
void FeedbackSuppressorProcessor::rest() noexcept {
    clearAnalysisHistory();
    resetGate();
    for (auto& notch : notches_) notch.z1L = notch.z2L = notch.z1R = notch.z2R = 0.0f;
    publishedCount_.store(0, std::memory_order_relaxed);
    resting_ = true;
}

void FeedbackSuppressorProcessor::process(float* left, float* right, int frames) noexcept {
    if (left == nullptr || right == nullptr || frames <= 0) return;
    if (effect_.bypassed) {
        if (!resting_) rest();
        return;
    }
    resting_ = false;

    float inputEnergy = 0.0f;
    float outputEnergy = 0.0f;
    for (int done = 0; done < frames;) {
        float inL[kRun];
        float inR[kRun];
        const int most = std::min(kRun, frames - done);
        // Sanitize at the read: a single non-finite sample used to enter
        // the notch biquads and the analysis history and never leave.
        dsp::copyFinite(left + done, inL, most);
        dsp::copyFinite(right + done, inR, most);
        // Stops where the next pass is due, so the passes keep their distance
        // whatever the block size is. Confirmation and Hold count passes.
        const int count = runGate(inL, inR, most);
        for (int i = 0; i < count; ++i) inputEnergy += inL[i] * inL[i] + inR[i] * inR[i];
        for (auto& notch : notches_) {
            if (notch.active) cut(notch, inL, inR, count);
        }
        for (int i = 0; i < count; ++i) outputEnergy += inL[i] * inL[i] + inR[i] * inR[i];
        std::copy_n(inL, count, left + done);
        std::copy_n(inR, count, right + done);
        done += count;

        if (framesSinceAnalysis_ < kAnalysisInterval) continue;
        framesSinceAnalysis_ = 0;
        if (!gateOpen_) {
            // No new detections: advance hold/release on the surviving cuts.
            // Candidates are frozen, not aged, because the kept history is
            // still valid and only the level dipped.
            detections_.clear();
            updateNotches(detections_, false);
        } else if (analysisCount_ >= kHighAnalysisSize) {
            analyze();
        }
    }

    const float samples = static_cast<float>(frames) * 2.0f;
    const float inRms = std::sqrt(inputEnergy / samples);
    const float outRms = std::sqrt(outputEnergy / samples);
    reductionDb_ = outRms > 1e-12f && inRms > outRms ? 20.0f * std::log10(inRms / outRms) : 0.0f;
}

// The detector's gate, sample by sample. A block-level RMS test lets a single
// quiet 64-frame callback near a bass zero crossing look like silence and throw
// away the 8192-sample window; the rolling 50 ms energy sum cannot be fooled that
// way. What the gate lets through goes to the detector. Returns how many samples
// it took: all of them, or those up to the next pass.
int FeedbackSuppressorProcessor::runGate(const float* left, const float* right, int frames) noexcept {
    float* const window = gateEnergy_.data();
    double sum = gateEnergySum_;
    int write = gateWrite_;
    int openFrom = 0;
    const int count = std::min(frames, kAnalysisInterval - framesSinceAnalysis_);
    for (int i = 0; i < count; ++i) {
        const float energy = std::min(left[i] * left[i] + right[i] * right[i], kLoudestEnergy);
        sum += static_cast<double>(energy) - static_cast<double>(window[write]);
        window[write] = energy;
        if (++write >= gateWindow_) write = 0;
        if (gateFilled_ < gateWindow_) ++gateFilled_;

        if (gateOpen_) {
            if (sum >= gateCloseEnergy_) {
                gateClosedSamples_ = 0;
            } else if (++gateClosedSamples_ >= gateCloseDwell_) {
                gateOpen_ = false;
                ++stats_.gateCloses;
                record(left + openFrom, right + openFrom, i - openFrom);
            }
        } else if (sum >= gateOpenEnergy_ * static_cast<double>(gateFilled_)
                              / static_cast<double>(gateWindow_)) {
            gateOpen_ = true;
            gateClosedSamples_ = 0;
            openFrom = i;
        } else if (++gateClosedSamples_ >= gateResetDwell_) {
            // A long enough silence means the kept window no longer
            // describes the room; start clean on the next phrase.
            clearAnalysisHistory();
            gateClosedSamples_ = 0;
            ++stats_.gateResets;
        }
    }
    if (gateOpen_) record(left + openFrom, right + openFrom, count - openFrom);
    gateEnergySum_ = sum;
    gateWrite_ = write;
    framesSinceAnalysis_ += count;
    return count;
}

// Adds audio to the detector's history. Each channel keeps its own: the low band
// compares per-channel power, so feedback that is inverted between L and R still
// shows up. The high band derives its mono view from the same two rings.
void FeedbackSuppressorProcessor::record(const float* left, const float* right, int frames) noexcept {
    float l[kRun];
    float r[kRun];
    std::copy_n(left, frames, l);
    std::copy_n(right, frames, r);
    detectorHighPass_.process(l, r, frames);
    detectorLowPass_.process(l, r, frames);
    for (int done = 0; done < frames;) {
        const int count = std::min(frames - done, kLowAnalysisSize - analysisWrite_);
        std::copy_n(l + done, count, analysisBuffer_[0].data() + analysisWrite_);
        std::copy_n(r + done, count, analysisBuffer_[1].data() + analysisWrite_);
        analysisWrite_ = (analysisWrite_ + count) & (kLowAnalysisSize - 1);
        done += count;
    }
    analysisCount_ = std::min(kLowAnalysisSize, analysisCount_ + frames);
}

// The peaking biquad is designed for the requested depth. The envelope blends dry
// into that filtered signal over Attack, then back to dry after Hold expires.
void FeedbackSuppressorProcessor::cut(Notch& notch, float* left, float* right, int frames) const noexcept {
    using dsp::Pair;
    const Pair b0 = Pair::both(notch.b0);
    const Pair b1 = Pair::both(notch.b1);
    const Pair b2 = Pair::both(notch.b2);
    const Pair a1 = Pair::both(notch.a1);
    const Pair a2 = Pair::both(notch.a2);
    Pair z1 = Pair::of(notch.z1L, notch.z1R);
    Pair z2 = Pair::of(notch.z2L, notch.z2R);
    const float target = notch.target;
    const float attackStep = attackStep_;
    const float releaseStep = releaseStep_;
    float envelope = notch.envelope;
    for (int i = 0; i < frames; ++i) {
        const Pair dry = Pair::of(left[i], right[i]);
        const Pair filtered = b0 * dry + z1;
        z1 = b1 * dry - a1 * filtered + z2;
        z2 = b2 * dry - a2 * filtered;
        const Pair out = dry + Pair::both(envelope) * (filtered - dry);
        left[i] = out.left();
        right[i] = out.right();
        if (envelope < target) envelope = std::min(target, envelope + attackStep);
        else if (envelope > target) envelope = std::max(target, envelope - releaseStep);
    }
    notch.envelope = envelope;
    notch.z1L = z1.left();
    notch.z1R = z1.right();
    notch.z2L = z2.left();
    notch.z2R = z2.right();
    dsp::settleBlock(left, frames, notch.z1L, notch.z2L);
    dsp::settleBlock(right, frames, notch.z1R, notch.z2R);
}

} // namespace pluginrack
