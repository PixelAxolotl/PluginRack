#include "pluginrack/SpectralDenoiserEffect.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>

#include "pluginrack/DspMath.h"

namespace pluginrack {
namespace {

constexpr float kSilencePower = 1.0e-12f;
// More than any real signal has in one bin. A broken sample must not leave an
// infinite noise estimate behind.
constexpr float kLoudestPower = 1.0e12f;

float clampReduction(float db) noexcept {
    if (!std::isfinite(db)) {
        return kSpectralDenoiserDefaultReductionDb;
    }
    return std::clamp(db, kSpectralDenoiserMinReductionDb, kSpectralDenoiserMaxReductionDb);
}

int learnFrameTarget(double sampleRate, float seconds, int hopSize) noexcept {
    const double length = std::clamp(static_cast<double>(seconds),
                                     static_cast<double>(kSpectralDenoiserMinLearnSeconds),
                                     static_cast<double>(kSpectralDenoiserMaxLearnSeconds));
    const auto frames = static_cast<int>(
        std::lround(sampleRate * length / static_cast<double>(hopSize)));
    return std::max(frames, 1);
}

// Stereo-packed frame: one complex transform carries both channels, the left one
// in the real part and the right one in the imaginary part, so X[k] = L[k] + j R[k]
// for the two real spectra. For real L and R, conj(X[N-k]) = L[k] - j R[k], hence
//   L[k] = (X[k] + conj(X[N-k])) / 2
//   R[k] = (X[k] - conj(X[N-k])) / (2j),
// which expands to the assignments below, for bins k to k + 3. Nyquist (k = N/2)
// pairs with itself. So does DC, which the callers handle on their own:
// L = (Re X, 0), R = (Im X, 0).
struct Bins {
    dsp::Quad leftRe;
    dsp::Quad leftIm;
    dsp::Quad rightRe;
    dsp::Quad rightIm;
};

Bins unpackBins(const float* re, const float* im, int k, int size) noexcept {
    using dsp::Quad;
    const int mirror = size - k - (Quad::kSize - 1);
    const Quad xr = Quad::load(re + k);
    const Quad xi = Quad::load(im + k);
    const Quad yr = Quad::load(re + mirror).reversed();
    const Quad yi = Quad::load(im + mirror).reversed();
    const Quad half = Quad::all(0.5f);
    return {half * (xr + yr), half * (xi - yi), half * (xi + yi), half * (yr - xr)};
}

} // namespace

SpectralDenoiserEffect makeDefaultSpectralDenoiserEffect(std::uint32_t id) {
    SpectralDenoiserEffect effect;
    effect.id = id;
    return effect;
}

SpectralDenoiserProcessor::SpectralDenoiserProcessor(const SpectralDenoiserProcessor& other) {
    *this = other;
}

SpectralDenoiserProcessor& SpectralDenoiserProcessor::operator=(const SpectralDenoiserProcessor& other) {
    if (this == &other) {
        return *this;
    }
    sampleRate_ = other.sampleRate_;
    effect_ = other.effect_;
    prepared_ = other.prepared_;
    fftSize_ = other.fftSize_;
    binCount_ = other.binCount_;
    hopSize_ = other.hopSize_;
    overlapSize_ = other.overlapSize_;
    overlapMask_ = other.overlapMask_;
    fft_ = other.fft_;
    window_ = other.window_;
    synthesisWindow_ = other.synthesisWindow_;
    inputLeft_ = other.inputLeft_;
    inputRight_ = other.inputRight_;
    overlapLeft_ = other.overlapLeft_;
    overlapRight_ = other.overlapRight_;
    reLeft_ = other.reLeft_;
    imLeft_ = other.imLeft_;
    reRight_ = other.reRight_;
    imRight_ = other.imRight_;
    power_ = other.power_;
    powerLeft_ = other.powerLeft_;
    powerRight_ = other.powerRight_;
    noise_ = other.noise_;
    trimGain_ = other.trimGain_;
    trimPosition_ = other.trimPosition_;
    bandPosition_ = other.bandPosition_;
    rawGain_ = other.rawGain_;
    frequencyGain_ = other.frequencyGain_;
    smoothGain_ = other.smoothGain_;
    rawGainLeft_ = other.rawGainLeft_;
    rawGainRight_ = other.rawGainRight_;
    frequencyGainLeft_ = other.frequencyGainLeft_;
    frequencyGainRight_ = other.frequencyGainRight_;
    smoothGainLeft_ = other.smoothGainLeft_;
    smoothGainRight_ = other.smoothGainRight_;
    learnSum_ = other.learnSum_;
    pendingProfile_ = other.pendingProfile_;
    inputWrite_ = other.inputWrite_;
    inputSamples_ = other.inputSamples_;
    hopCounter_ = other.hopCounter_;
    noiseSeeded_ = other.noiseSeeded_;
    learnFrames_.store(other.learnFrames_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    learnTargetFrames_ = other.learnTargetFrames_;
    sidesInUse_ = other.sidesInUse_;
    masksOpen_ = other.masksOpen_;
    attackCoeff_ = other.attackCoeff_;
    releaseCoeff_ = other.releaseCoeff_;
    learnRequest_.store(other.learnRequest_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    learning_.store(other.learning_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    profileReady_.store(other.profileReady_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    currentReductionDb_.store(other.currentReductionDb_.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    for (std::size_t band = 0; band < bandReductionDb_.size(); ++band) {
        bandReductionDb_[band].store(
            other.bandReductionDb_[band].load(std::memory_order_relaxed),
            std::memory_order_relaxed);
    }
    return *this;
}

void SpectralDenoiserProcessor::prepare(double sampleRate) {
    sampleRate_ = std::max(sampleRate, static_cast<double>(kSpectralDenoiserMinSampleRate));
    // The effect carries the size; prepare() is what materialises it. An
    // unsupported value is clamped here so the transform always gets a power
    // of two.
    fftSize_ = spectralDenoiserFftSizeOrDefault(effect_.fftSize);
    binCount_ = spectralDenoiserBinCount(fftSize_);
    hopSize_ = spectralDenoiserHopSize(fftSize_);
    overlapSize_ = fftSize_ * 4;
    overlapMask_ = static_cast<std::size_t>(overlapSize_ - 1);
    const auto fftSize = static_cast<std::size_t>(fftSize_);
    const auto bins = static_cast<std::size_t>(binCount_);
    const auto padded = bins + static_cast<std::size_t>(dsp::Quad::kSize - 1);

    fft_.prepare(fftSize_);
    window_.assign(fftSize, 0.0f);
    double windowSumSquares = 0.0;
    for (std::size_t n = 0; n < fftSize; ++n) {
        const auto phase = 2.0 * dsp::kPi * static_cast<double>(n) / static_cast<double>(fftSize);
        const auto value = 0.5 - 0.5 * std::cos(phase);
        window_[n] = static_cast<float>(value);
        windowSumSquares += value * value;
    }
    // Four frames overlap everywhere, and the transform there and back
    // multiplies by its size.
    const double scale = static_cast<double>(hopSize_) / windowSumSquares / static_cast<double>(fftSize);
    synthesisWindow_.assign(fftSize, 0.0f);
    for (std::size_t n = 0; n < fftSize; ++n) {
        synthesisWindow_[n] = static_cast<float>(window_[n] * scale);
    }

    inputLeft_.assign(fftSize, 0.0f);
    inputRight_.assign(fftSize, 0.0f);
    overlapLeft_.assign(static_cast<std::size_t>(overlapSize_), 0.0f);
    overlapRight_.assign(static_cast<std::size_t>(overlapSize_), 0.0f);
    reLeft_.assign(fftSize, 0.0f);
    imLeft_.assign(fftSize, 0.0f);
    reRight_.assign(fftSize, 0.0f);
    imRight_.assign(fftSize, 0.0f);
    power_.assign(padded, 0.0f);
    powerLeft_.assign(padded, 0.0f);
    powerRight_.assign(padded, 0.0f);
    noise_.assign(padded, 0.0f);
    trimGain_.assign(padded, 1.0f);
    rawGain_.assign(padded, 1.0f);
    frequencyGain_.assign(padded, 1.0f);
    smoothGain_.assign(padded, 1.0f);
    rawGainLeft_.assign(padded, 1.0f);
    rawGainRight_.assign(padded, 1.0f);
    frequencyGainLeft_.assign(padded, 1.0f);
    frequencyGainRight_.assign(padded, 1.0f);
    smoothGainLeft_.assign(padded, 1.0f);
    smoothGainRight_.assign(padded, 1.0f);
    learnSum_.assign(bins, 0.0);
    pendingProfile_.assign(bins, 0.0f);

    const double binWidth = sampleRate_ / static_cast<double>(fftSize_);
    const double nyquist = sampleRate_ * 0.5;
    trimPosition_.resize(bins);
    for (std::size_t k = 0; k < bins; ++k) {
        trimPosition_[k] = spectralDenoiserTrimPosition(static_cast<double>(k) * binWidth, nyquist);
    }
    for (std::size_t band = 0; band < bandPosition_.size(); ++band) {
        const double centre = kSpectralDenoiserTrimLowHz
            * std::pow(nyquist / kSpectralDenoiserTrimLowHz,
                       (static_cast<double>(band) + 0.5) / kSpectralDenoiserTrimBandCount);
        bandPosition_[band] = std::clamp(centre / binWidth, 1.0, static_cast<double>(bins - 1));
    }

    learnTargetFrames_ = learnFrameTarget(sampleRate_, effect_.learnSeconds, hopSize_);
    updateSmoothing();

    prepared_ = true;
    rebuildNoiseFromProfile();
    rebuildTrimGains();
    reset();
}

void SpectralDenoiserProcessor::setEffect(const SpectralDenoiserEffect& effect) {
    const bool newProfile = effect.mode != effect_.mode || effect.profileSampleRate != effect_.profileSampleRate
        || effect.noiseProfile != effect_.noiseProfile;
    const bool newTrims = effect.profileTrimDb != effect_.profileTrimDb;
    effect_ = effect;
    if (!prepared_) {
        return;
    }
    // A new transform size invalidates every buffer below, including the
    // overlap tail. prepare() reallocates at the new size and ends with
    // reset(), so not one sample of the old frame layout survives.
    if (spectralDenoiserFftSizeOrDefault(effect_.fftSize) != fftSize_) {
        prepare(sampleRate_);
        return;
    }
    // Any other setting leaves the noise estimate alone. Starting it over takes
    // whatever plays at that moment for noise, a voice as well, and holds it
    // down for seconds.
    if (newProfile) {
        rebuildNoiseFromProfile();
    }
    if (newTrims) {
        rebuildTrimGains();
    }
    learnTargetFrames_ = learnFrameTarget(sampleRate_, effect_.learnSeconds, hopSize_);
    updateSmoothing();
}

void SpectralDenoiserProcessor::updateSmoothing() {
    // Frames arrive every hop; express the time constants in frames. Speed
    // scales both ends so one control can go from gentle to snappy.
    const auto frameRate = static_cast<double>(sampleRate_) / static_cast<double>(hopSize_);
    const float speed = std::clamp(effect_.speed, kSpectralDenoiserMinSpeed,
                                   kSpectralDenoiserMaxSpeed);
    attackCoeff_ = dsp::smoothingCoeff(frameRate, 10.0f / speed);
    releaseCoeff_ = dsp::smoothingCoeff(frameRate, 60.0f / speed);
}

void SpectralDenoiserProcessor::rebuildNoiseFromProfile() {
    std::fill(noise_.begin(), noise_.end(), 0.0f);
    noiseSeeded_ = false;
    if (!effect_.hasProfile()) {
        return;
    }

    const double sourceRate = effect_.profileSampleRate;
    const auto bins = static_cast<std::size_t>(binCount_);
    const auto sourceBins = effect_.noiseProfile.size();
    // The profile's own length names the transform size it was learned at, so
    // a later sample-rate or FFT-size change maps bin frequencies, not indices.
    const double sourceFftSize = static_cast<double>((sourceBins - 1) * 2);
    const double sourceBinWidth = sourceRate / sourceFftSize;
    const double binWidth = sampleRate_ / static_cast<double>(fftSize_);
    for (std::size_t k = 0; k < bins; ++k) {
        // Map this bin's frequency back to the bins captured at the profile rate.
        const double position = static_cast<double>(k) * binWidth / sourceBinWidth;
        if (position >= static_cast<double>(sourceBins - 1)) {
            noise_[k] = std::max(effect_.noiseProfile[sourceBins - 1], 0.0f);
            continue;
        }
        const auto index = static_cast<std::size_t>(position);
        const auto fraction = static_cast<float>(position - static_cast<double>(index));
        const float a = std::max(effect_.noiseProfile[index], 0.0f);
        const float b = std::max(effect_.noiseProfile[index + 1], 0.0f);
        noise_[k] = a + (b - a) * fraction;
    }
    noiseSeeded_ = true;
}

void SpectralDenoiserProcessor::rebuildTrimGains() {
    std::fill(trimGain_.begin(), trimGain_.end(), 1.0f);
    const auto& trims = effect_.profileTrimDb;
    if (trims.size() != static_cast<std::size_t>(kSpectralDenoiserTrimBandCount)) {
        return;
    }
    std::array<float, kSpectralDenoiserTrimBandCount> bandGain{};
    for (std::size_t band = 0; band < bandGain.size(); ++band) {
        bandGain[band] = dsp::dbToGain(trims[band]);
    }
    for (std::size_t k = 0; k < trimPosition_.size(); ++k) {
        const auto band = static_cast<std::size_t>(trimPosition_[k]);
        const auto next = std::min(band + 1, trims.size() - 1);
        const auto fraction = static_cast<float>(trimPosition_[k] - static_cast<double>(band));
        // Most of the curve is level: this runs while the mixer is locked.
        trimGain_[k] = trims[band] == trims[next]
            ? bandGain[band]
            : dsp::dbToGain(trims[band] + (trims[next] - trims[band]) * fraction);
    }
}

void SpectralDenoiserProcessor::reset() noexcept {
    std::fill(inputLeft_.begin(), inputLeft_.end(), 0.0f);
    std::fill(inputRight_.begin(), inputRight_.end(), 0.0f);
    std::fill(overlapLeft_.begin(), overlapLeft_.end(), 0.0f);
    std::fill(overlapRight_.begin(), overlapRight_.end(), 0.0f);
    std::fill(smoothGain_.begin(), smoothGain_.end(), 1.0f);
    std::fill(rawGain_.begin(), rawGain_.end(), 1.0f);
    std::fill(frequencyGain_.begin(), frequencyGain_.end(), 1.0f);
    std::fill(smoothGainLeft_.begin(), smoothGainLeft_.end(), 1.0f);
    std::fill(smoothGainRight_.begin(), smoothGainRight_.end(), 1.0f);
    std::fill(rawGainLeft_.begin(), rawGainLeft_.end(), 1.0f);
    std::fill(rawGainRight_.begin(), rawGainRight_.end(), 1.0f);
    std::fill(frequencyGainLeft_.begin(), frequencyGainLeft_.end(), 1.0f);
    std::fill(frequencyGainRight_.begin(), frequencyGainRight_.end(), 1.0f);
    std::fill(learnSum_.begin(), learnSum_.end(), 0.0);
    inputWrite_ = 0;
    inputSamples_ = 0;
    hopCounter_ = 0;
    learnFrames_ = 0;
    sidesInUse_ = false;
    masksOpen_ = true;
    learnRequest_.store(false, std::memory_order_relaxed);
    learning_.store(false, std::memory_order_relaxed);
    profileReady_.store(false, std::memory_order_relaxed);
    currentReductionDb_.store(0.0f, std::memory_order_relaxed);
    for (auto& band : bandReductionDb_) {
        band.store(0.0f, std::memory_order_relaxed);
    }
    if (!noise_.empty() && !effect_.hasProfile()) {
        std::fill(noise_.begin(), noise_.end(), 0.0f);
        noiseSeeded_ = false;
    }
}

void SpectralDenoiserProcessor::startLearning() noexcept {
    // A pass that finished while the window was closed (or after the profile
    // was cleared) still leaves the old result marked ready. Without this a
    // new Learn jumps straight to 100% and hands the stale profile back.
    profileReady_.store(false, std::memory_order_release);
    learnFrames_.store(0, std::memory_order_relaxed);
    learnRequest_.store(true, std::memory_order_release);
}

float SpectralDenoiserProcessor::learnProgress() const noexcept {
    if (profileReady_.load(std::memory_order_acquire)) {
        return 1.0f;
    }
    if (!learning_.load(std::memory_order_acquire)) {
        return 0.0f;
    }
    return std::clamp(static_cast<float>(learnFrames_)
                          / static_cast<float>(std::max(learnTargetFrames_, 1)),
                      0.0f, 1.0f);
}

bool SpectralDenoiserProcessor::takeLearnedProfile(std::vector<float>& profile, double& sampleRate) noexcept {
    if (!profileReady_.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    profile = pendingProfile_;
    sampleRate = sampleRate_;
    return true;
}

void SpectralDenoiserProcessor::process(float* left, float* right, int frames) noexcept {
    if (!prepared_ || left == nullptr || right == nullptr || frames <= 0) {
        return;
    }

    const auto fftSize = static_cast<std::size_t>(fftSize_);
    const float mix = std::clamp(effect_.mixPercent, kSpectralDenoiserMinMixPercent,
                                 kSpectralDenoiserMaxMixPercent)
        * 0.01f;
    const bool listen = effect_.listen && !effect_.bypassed;

    for (int i = 0; i < frames; ++i) {
        float l = left[i];
        float r = right[i];
        if (!std::isfinite(l)) {
            l = 0.0f;
        }
        if (!std::isfinite(r)) {
            r = 0.0f;
        }

        // The slot about to be overwritten still holds the input from one frame
        // ago, which is exactly the dry signal at the reported latency.
        const float dryLeft = inputLeft_[inputWrite_];
        const float dryRight = inputRight_[inputWrite_];

        inputLeft_[inputWrite_] = l;
        inputRight_[inputWrite_] = r;
        inputWrite_ = (inputWrite_ + 1) & (fftSize - 1);
        ++inputSamples_;

        if (++hopCounter_ >= hopSize_) {
            hopCounter_ = 0;
            if (inputSamples_ >= fftSize) {
                processFrame();
            }
        }

        if (inputSamples_ > fftSize) {
            const std::uint64_t position = inputSamples_ - fftSize - 1;
            const auto slot = static_cast<std::size_t>(position & overlapMask_);
            const float wetLeft = overlapLeft_[slot];
            const float wetRight = overlapRight_[slot];
            overlapLeft_[slot] = 0.0f;
            overlapRight_[slot] = 0.0f;
            if (listen) {
                left[i] = dryLeft - wetLeft;
                right[i] = dryRight - wetRight;
            } else if (mix >= 0.999f) {
                left[i] = wetLeft;
                right[i] = wetRight;
            } else {
                left[i] = dryLeft + (wetLeft - dryLeft) * mix;
                right[i] = dryRight + (wetRight - dryRight) * mix;
            }
        } else {
            left[i] = 0.0f;
            right[i] = 0.0f;
        }
    }
}

// Power of every bin, for the two sides and their mean.
void SpectralDenoiserProcessor::analyseBins(bool sides) noexcept {
    using dsp::Quad;
    const float* const re = reLeft_.data();
    const float* const im = imLeft_.data();
    const auto store = [this, sides](int k, Quad left, Quad right) {
        Quad::min(Quad::all(0.5f) * (left + right), Quad::all(kLoudestPower)).store(power_.data() + k);
        if (!sides) return;
        Quad::min(left, Quad::all(kLoudestPower)).store(powerLeft_.data() + k);
        Quad::min(right, Quad::all(kLoudestPower)).store(powerRight_.data() + k);
    };
    store(0, Quad::all(re[0] * re[0]), Quad::all(im[0] * im[0]));
    for (int k = 1; k < binCount_; k += Quad::kSize) {
        const Bins bin = unpackBins(re, im, k, fftSize_);
        store(k, bin.leftRe * bin.leftRe + bin.leftIm * bin.leftIm,
              bin.rightRe * bin.rightRe + bin.rightIm * bin.rightIm);
    }
}

// Smooths a mask across neighbouring bins, then in time, to avoid musical noise.
// Returns its smallest gain.
float SpectralDenoiserProcessor::smoothMask(const std::vector<float>& raw, std::vector<float>& frequency,
                                            std::vector<float>& smooth) const noexcept {
    using dsp::Quad;
    const Quad quarter = Quad::all(0.25f);
    const Quad half = Quad::all(0.5f);
    for (int k = 1; k < binCount_ - 1; k += Quad::kSize) {
        const float* const at = raw.data() + k;
        (quarter * Quad::load(at - 1) + half * Quad::load(at) + quarter * Quad::load(at + 1))
            .store(frequency.data() + k);
    }
    frequency[0] = raw[0];
    frequency[static_cast<std::size_t>(binCount_ - 1)] = raw[static_cast<std::size_t>(binCount_ - 1)];

    const Quad zero = Quad::all(0.0f);
    const Quad one = Quad::all(1.0f);
    const Quad attack = Quad::all(attackCoeff_);
    const Quad release = Quad::all(releaseCoeff_);
    Quad least = one;
    for (int k = 0; k < binCount_; k += Quad::kSize) {
        const Quad target = Quad::min(Quad::max(Quad::load(frequency.data() + k), zero), one);
        const Quad before = Quad::load(smooth.data() + k);
        const Quad now = before + Quad::whereLess(target, before, attack, release) * (target - before);
        now.store(smooth.data() + k);
        least = Quad::min(least, now);
    }
    float lanes[Quad::kSize];
    least.store(lanes);
    return *std::min_element(std::begin(lanes), std::end(lanes));
}

void SpectralDenoiserProcessor::processFrame() noexcept {
    using dsp::Quad;
    const auto fftSize = static_cast<std::size_t>(fftSize_);

    // The write position is where the oldest sample is.
    for (std::size_t done = 0, from = inputWrite_; done < fftSize; from = 0) {
        const std::size_t count = fftSize - std::max(done, from);
        const float* const window = window_.data() + done;
        const float* const left = inputLeft_.data() + from;
        const float* const right = inputRight_.data() + from;
        float* const re = reLeft_.data() + done;
        float* const im = imLeft_.data() + done;
        for (std::size_t n = 0; n < count; ++n) re[n] = left[n] * window[n];
        for (std::size_t n = 0; n < count; ++n) im[n] = right[n] * window[n];
        done += count;
    }

    if (learnRequest_.exchange(false, std::memory_order_acq_rel)) {
        std::fill(learnSum_.begin(), learnSum_.end(), 0.0);
        learnFrames_ = 0;
        profileReady_.store(false, std::memory_order_relaxed);
        learning_.store(true, std::memory_order_release);
    }

    const bool learning = learning_.load(std::memory_order_acquire);
    const bool learnMode = effect_.mode == SpectralDenoiserMode::Learn;
    const bool adaptive = !learnMode || !effect_.hasProfile();
    // Bypassed, or waiting for a profile: the masks open, and from then on the
    // frame goes out as it came in.
    const bool passing = effect_.bypassed || (learnMode && adaptive);
    if (passing && masksOpen_ && !learning) {
        overlapAdd(reLeft_.data(), imLeft_.data(), static_cast<float>(fftSize_));
        return;
    }
    fft_.forward(reLeft_.data(), imLeft_.data());

    const float linkAmount = std::clamp(effect_.stereoLinkPercent,
                                        kSpectralDenoiserMinStereoLinkPercent,
                                        kSpectralDenoiserMaxStereoLinkPercent)
        * 0.01f;
    const bool useSideMasks = linkAmount < 0.999f;
    analyseBins(useSideMasks);

    if (learning || passing) {
        std::fill(rawGain_.begin(), rawGain_.end(), 1.0f);
        std::fill(rawGainLeft_.begin(), rawGainLeft_.end(), 1.0f);
        std::fill(rawGainRight_.begin(), rawGainRight_.end(), 1.0f);
    } else {
        const Quad one = Quad::all(1.0f);
        const Quad silence = Quad::all(kSilencePower);
        const float floorGain = dsp::dbToGain(-clampReduction(effect_.reductionDb));
        const Quad floor = Quad::all(floorGain);
        const Quad range = Quad::all(1.0f - floorGain);
        const Quad threshold = Quad::all(dsp::dbToGain(
            std::clamp(effect_.thresholdOffsetDb, kSpectralDenoiserMinThresholdOffsetDb,
                       kSpectralDenoiserMaxThresholdOffsetDb)));
        const Quad link = Quad::all(linkAmount);
        const Quad unlinked = Quad::all(1.0f - linkAmount);
        const auto gainFor = [&](Quad binPower, Quad noisePower) {
            const Quad snr = Quad::max(binPower / noisePower - one, Quad::all(0.0f));
            return floor + range * (snr / (snr + one));
        };
        for (int k = 0; k < binCount_; k += Quad::kSize) {
            const Quad power = Quad::load(power_.data() + k);
            Quad noise = Quad::load(noise_.data() + k);
            if (adaptive) {
                // Track falling noise quickly, rising program material slowly.
                // The first frame is taken as it is, in every bin.
                noise = noiseSeeded_
                    ? noise + Quad::whereLess(power, noise, Quad::all(0.02f), Quad::all(0.0005f)) * (power - noise)
                    : power;
            }
            noise = Quad::max(noise, silence);
            if (adaptive) noise.store(noise_.data() + k);
            const Quad noisePower = noise * Quad::load(trimGain_.data() + k) * threshold;
            const Quad linked = gainFor(power, noisePower);
            Quad::whereLess(silence, power, linked, one).store(rawGain_.data() + k);
            if (!useSideMasks) continue;
            // The noise estimate stays shared; below 100% each side decides how
            // much of that estimate to act on using its own spectrum.
            const Quad left = link * linked + unlinked * gainFor(Quad::load(powerLeft_.data() + k), noisePower);
            const Quad right = link * linked + unlinked * gainFor(Quad::load(powerRight_.data() + k), noisePower);
            Quad::whereLess(silence, power, left, one).store(rawGainLeft_.data() + k);
            Quad::whereLess(silence, power, right, one).store(rawGainRight_.data() + k);
        }
        noiseSeeded_ = true;
    }

    if (learning) {
        for (std::size_t k = 0; k < learnSum_.size(); ++k) learnSum_[k] += static_cast<double>(power_[k]);
        learnFrames_ += 1;
        if (learnFrames_ >= std::max(learnTargetFrames_, 1)) {
            const float scale = 1.0f / static_cast<float>(learnFrames_);
            for (std::size_t k = 0; k < pendingProfile_.size(); ++k) {
                pendingProfile_[k] = static_cast<float>(learnSum_[k]) * scale;
            }
            learning_.store(false, std::memory_order_release);
            profileReady_.store(true, std::memory_order_release);
        }
    }

    // The masks per side go on from where the shared one is.
    if (useSideMasks && !sidesInUse_) {
        std::copy(smoothGain_.begin(), smoothGain_.end(), smoothGainLeft_.begin());
        std::copy(smoothGain_.begin(), smoothGain_.end(), smoothGainRight_.begin());
    }
    sidesInUse_ = useSideMasks;
    float minimumGain = smoothMask(rawGain_, frequencyGain_, smoothGain_);
    currentReductionDb_.store(-dsp::gainToDb(minimumGain), std::memory_order_relaxed);
    if (useSideMasks) {
        minimumGain = std::min({minimumGain, smoothMask(rawGainLeft_, frequencyGainLeft_, smoothGainLeft_),
                                smoothMask(rawGainRight_, frequencyGainRight_, smoothGainRight_)});
    }
    masksOpen_ = minimumGain > 0.99999f; // -0.0001 dB

    // Read the meter at each band centre. Log bands below the FFT resolution
    // contain no bin of their own; sampling the gain curve keeps every bar
    // populated instead of leaving holes.
    for (std::size_t band = 0; band < bandReductionDb_.size(); ++band) {
        const auto index = static_cast<std::size_t>(bandPosition_[band]);
        const auto next = std::min(index + 1, static_cast<std::size_t>(binCount_ - 1));
        const auto fraction = static_cast<float>(bandPosition_[band] - static_cast<double>(index));
        const float gain = smoothGain_[index]
            + (smoothGain_[next] - smoothGain_[index]) * fraction;
        const float reduction = std::clamp(-dsp::gainToDb(gain),
                                           kSpectralDenoiserMinReductionDb,
                                           kSpectralDenoiserMaxReductionDb);
        bandReductionDb_[band].store(reduction, std::memory_order_relaxed);
    }

    // Apply the masks in the split domain, then pack Z[k] = L'[k] + j R'[k]
    // for one inverse FFT. The negative bins follow from Hermitian symmetry:
    // Z[N-k] = conj(L'[k] - j R'[k]). Writing Z into reRight_/imRight_ keeps
    // the packed forward spectrum in reLeft_/imLeft_ readable for the unpack.
    const float* const maskLeft = useSideMasks ? smoothGainLeft_.data() : smoothGain_.data();
    const float* const maskRight = useSideMasks ? smoothGainRight_.data() : smoothGain_.data();
    float* const re = reRight_.data();
    float* const im = imRight_.data();
    for (int k = 1; k < binCount_; k += Quad::kSize) {
        const Bins bin = unpackBins(reLeft_.data(), imLeft_.data(), k, fftSize_);
        const Quad gainLeft = Quad::load(maskLeft + k);
        const Quad gainRight = Quad::load(maskRight + k);
        const Quad leftRe = bin.leftRe * gainLeft;
        const Quad leftIm = bin.leftIm * gainLeft;
        const Quad rightRe = bin.rightRe * gainRight;
        const Quad rightIm = bin.rightIm * gainRight;
        const int mirror = fftSize_ - k - (Quad::kSize - 1);
        (leftRe + rightIm).reversed().store(re + mirror);
        (rightRe - leftIm).reversed().store(im + mirror);
        (leftRe - rightIm).store(re + k);
        (leftIm + rightRe).store(im + k);
    }
    re[0] = reLeft_[0] * maskLeft[0];
    im[0] = imLeft_[0] * maskRight[0];
    // The inverse transform is Z[n] = L_out[n] + j R_out[n]: the two frames.
    fft_.inverse(re, im);
    overlapAdd(re, im, 1.0f);
}

// Adds a frame to the output, faded in and out against the ones it overlaps.
void SpectralDenoiserProcessor::overlapAdd(const float* left, const float* right, float scale) noexcept {
    const auto fftSize = static_cast<std::size_t>(fftSize_);
    for (std::size_t done = 0; done < fftSize;) {
        const auto slot = static_cast<std::size_t>((inputSamples_ - fftSize + done) & overlapMask_);
        const std::size_t count = std::min(fftSize - done, static_cast<std::size_t>(overlapSize_) - slot);
        const float* const window = synthesisWindow_.data() + done;
        float* const outLeft = overlapLeft_.data() + slot;
        float* const outRight = overlapRight_.data() + slot;
        for (std::size_t n = 0; n < count; ++n) outLeft[n] += left[done + n] * window[n] * scale;
        for (std::size_t n = 0; n < count; ++n) outRight[n] += right[done + n] * window[n] * scale;
        done += count;
    }
}

} // namespace pluginrack
