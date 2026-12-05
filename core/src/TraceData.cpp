#include "pluginrack/TraceData.h"

#include <algorithm>
#include <cmath>

namespace pluginrack {
namespace {

constexpr float kGraphFloorDb = -60.0f;
constexpr float kGraphCeilingDb = 12.0f;

float finiteOr(float value, float fallback) {
    return std::isfinite(value) ? value : fallback;
}

float clampGraphDb(float value) {
    return std::clamp(finiteOr(value, kGraphFloorDb), kGraphFloorDb, kGraphCeilingDb);
}

float logFrequency(float position, float minHz, float maxHz) {
    const auto safeMin = std::max(1.0e-3f, finiteOr(minHz, 20.0f));
    const auto safeMax = std::max(safeMin, finiteOr(maxHz, 20000.0f));
    return safeMin * std::pow(safeMax / safeMin, std::clamp(position, 0.0f, 1.0f));
}

} // namespace

std::vector<float> makeMultibandTargetTrace(const MultibandEffect& effect,
                                            std::size_t binCount,
                                            float minHz,
                                            float maxHz,
                                            double sampleRateHz) {
    std::vector<float> trace(binCount, 0.0f);
    if (binCount == 0 || effect.bands.empty()) return trace;
    // Mirror the editor's curve: skip bands that are off, bypassed, or muted
    // by another band's solo. Input/output trims are flat and stay out of the
    // shape so both views draw the same response.
    bool anySolo = false;
    for (const auto& band : effect.bands)
        if (band.soloed && band.enabled && !band.bypassed) { anySolo = true; break; }
    for (std::size_t bin = 0; bin < binCount; ++bin) {
        const float position = binCount > 1
            ? static_cast<float>(bin) / static_cast<float>(binCount - 1)
            : 0.5f;
        const float frequency = logFrequency(position, minHz, maxHz);
        // The band set's maximum change: each active band's Range weighted by
        // its |H|, summed. The live reduction is drawn by the editor on top.
        float maxDb = 0.0f;
        for (const auto& band : effect.bands) {
            if (!band.enabled || band.bypassed || (anySolo && !band.soloed)) continue;
            const float magnitude = multibandBandMagnitude(band, frequency, sampleRateHz);
            maxDb += finiteOr(band.rangeDb, 0.0f) * magnitude;
        }
        trace[bin] = clampGraphDb(maxDb);
    }
    return trace;
}

void fillMultibandGainChangeTrace(const MultibandEffect& effect,
                                  const std::vector<float>& reductionsDb,
                                  std::size_t binCount,
                                  std::vector<float>& out,
                                  float minHz,
                                  float maxHz,
                                  double sampleRateHz) {
    out.assign(binCount, 0.0f);
    if (binCount == 0 || effect.bands.empty()) return;

    for (std::size_t bin = 0; bin < binCount; ++bin) {
        const float position = binCount > 1
            ? static_cast<float>(bin) / static_cast<float>(binCount - 1)
            : 0.5f;
        const float frequency = logFrequency(position, minHz, maxHz);
        float gainDb = 0.0f;
        for (std::size_t b = 0; b < effect.bands.size(); ++b) {
            const float change = b < reductionsDb.size()
                ? finiteOr(reductionsDb[b], 0.0f)
                : 0.0f;
            // Signed, weighted by the band's magnitude, exactly like the
            // editor: a compression reduction dips, an expansion boost rises.
            const float weight = std::clamp(
                multibandBandMagnitude(effect.bands[b], frequency, sampleRateHz), 0.0f, 1.0f);
            gainDb += change * weight;
        }
        out[bin] = clampGraphDb(gainDb);
    }
}

std::vector<float> makeMultibandGainChangeTrace(const MultibandEffect& effect,
                                                const std::vector<float>& reductionsDb,
                                                std::size_t binCount,
                                                float minHz,
                                                float maxHz,
                                                double sampleRateHz) {
    std::vector<float> trace;
    fillMultibandGainChangeTrace(effect, reductionsDb, binCount, trace, minHz, maxHz, sampleRateHz);
    return trace;
}

void fillDeEsserGainReductionTrace(const DeEsserEffect& effect,
                                   float reductionDb,
                                   std::size_t binCount,
                                   std::vector<float>& out,
                                   float minHz,
                                   float maxHz,
                                   double sampleRateHz) {
    out.assign(binCount, 0.0f);
    const float reduction = std::abs(finiteOr(reductionDb, 0.0f));
    const auto band = deEsserBandCoefficients(effect, sampleRateHz);
    // Split mode leaves everything outside the band alone and scales the band
    // by g: y = in + band*(g - 1), so the steady-state gain at a bin is
    // 1 + (g - 1)*H, H the band-pass response. Wideband mode scales the whole
    // signal, i.e. flat.
    const bool split = effect.mode == DeEsserMode::Split;
    const float gain = std::pow(10.0f, -reduction / 20.0f);
    for (std::size_t bin = 0; bin < binCount; ++bin) {
        const float position = binCount > 1
            ? static_cast<float>(bin) / static_cast<float>(binCount - 1)
            : 0.5f;
        const float frequency = logFrequency(position, minHz, maxHz);
        float binDb = -reduction;
        if (split) {
            const auto bandResponse = dsp::biquadResponse(band, frequency, sampleRateHz);
            const float re = 1.0f + (gain - 1.0f) * bandResponse.re;
            const float im = (gain - 1.0f) * bandResponse.im;
            binDb = dsp::gainToDb(std::sqrt(re * re + im * im));
        }
        out[bin] = clampGraphDb(binDb);
    }
}

std::vector<float> makeDeEsserGainReductionTrace(const DeEsserEffect& effect,
                                                 float reductionDb,
                                                 std::size_t binCount,
                                                 float minHz,
                                                 float maxHz,
                                                 double sampleRateHz) {
    std::vector<float> trace;
    fillDeEsserGainReductionTrace(effect, reductionDb, binCount, trace, minHz, maxHz, sampleRateHz);
    return trace;
}

LevelHistory::LevelHistory(std::size_t capacity)
    : inputDb_(capacity, kGraphFloorDb),
      reductionDb_(capacity, 0.0f),
      outputDb_(capacity, kGraphFloorDb) {}

void LevelHistory::push(float inputDb, float reductionDb, float outputDb) noexcept {
    if (inputDb_.empty()) return;
    inputDb_[next_] = clampGraphDb(inputDb);
    reductionDb_[next_] = clampGraphDb(-std::abs(finiteOr(reductionDb, 0.0f)));
    outputDb_[next_] = clampGraphDb(outputDb);
    next_ = (next_ + 1) % inputDb_.size();
    size_ = std::min(size_ + 1, inputDb_.size());
}

void LevelHistory::copyOrderedTo(std::span<float> inputDb,
                                 std::span<float> reductionDb,
                                 std::span<float> outputDb) const noexcept {
    const auto count = std::min({size_, inputDb.size(), reductionDb.size(), outputDb.size()});
    const auto start = size_ == inputDb_.size() ? next_ : 0;
    for (std::size_t i = 0; i < count; ++i) {
        const auto source = (start + i) % inputDb_.size();
        inputDb[i] = inputDb_[source];
        reductionDb[i] = reductionDb_[source];
        outputDb[i] = outputDb_[source];
    }
}

} // namespace pluginrack
