#include "MultibandCurveComponent.h"

#include "AnalyzerConfig.h"

#include <algorithm>
#include <cmath>

#include <pluginrack/DspMath.h>

#include "Theme.h"

namespace {

constexpr float kMinDb = -60.0f;
constexpr float kMaxDb = 12.0f;
constexpr float kNodeRadius = 6.0f;
constexpr float kNodeHitRadius = 11.0f;
constexpr int kCurveSteps = 180;

// 1-2-5(ish) grid over 20 Hz - 20 kHz, the same list the EQ uses.
constexpr double kGridFreqs[] = {
    20, 30, 50, 70, 100, 200, 300, 500, 700, 1000, 2000, 3000, 5000, 7000, 10000, 20000
};
constexpr auto& kLabelFreqs = analyzer::kLabelFrequenciesHz;

juce::String freqLabel(int hz) {
    if (hz < 1000) return juce::String(hz);
    return juce::String(hz / 1000) + "k";
}

// Same active rule the render path applies: muted bands and non-solo bands when
// any band is soloed contribute nothing to the drawn curve.
bool bandActive(const pluginrack::MultibandBand& band, bool anySolo) {
    return band.enabled && !band.bypassed && (!anySolo || band.soloed);
}

} // namespace

MultibandCurveComponent::MultibandCurveComponent() {
    setOpaque(true);
    normaliseEffect(effect);
}

void MultibandCurveComponent::normaliseEffect(pluginrack::MultibandEffect& value) {
    if (value.bands.empty()) value = pluginrack::makeDefaultMultibandEffect(value.id);
    for (auto& band : value.bands) {
        band.freqHz = std::isfinite(band.freqHz)
            ? juce::jlimit(static_cast<float>(kMinFreqHz), static_cast<float>(kMaxFreqHz), band.freqHz)
            : 1000.0f;
        band.q = std::isfinite(band.q) ? juce::jlimit(0.1f, 18.0f, band.q) : 1.0f;
        band.rangeDb = std::isfinite(band.rangeDb)
            ? juce::jlimit(pluginrack::kMultibandMinRangeDb, pluginrack::kMultibandMaxRangeDb, band.rangeDb)
            : 0.0f;
    }
}

float MultibandCurveComponent::compressionGainDb(float inputDb,
                                                 const pluginrack::MultibandBand& band,
                                                 float inputGainDb) {
    // The meter's static curve mirrors multibandStaticGainDb: a band with
    // range == 0 passes unchanged, a negative range compresses (attenuates
    // above threshold) and a positive range expands upward (boosts below).
    if (band.bypassed || !band.enabled || band.rangeDb == 0.0f) return 0.0f;
    const float distance = (inputDb + inputGainDb) - band.thresholdDb;  // + over, - under
    const float range = band.rangeDb;
    if (range < 0.0f) {
        if (distance <= 0.0f) return 0.0f;
        return -std::min(-range, distance);   // <= 0, grows 1:1 up to range
    }
    if (distance >= 0.0f) return 0.0f;
    return std::min(range, -distance);        // >= 0, grows 1:1 up to range
}

void MultibandCurveComponent::estimateBandReductions(
        const pluginrack::MultibandEffect& effect, const float* left, const float* right,
        int numSamples, double sampleRateHz, std::vector<float>& out) {
    out.assign(effect.bands.size(), 0.0f);
    if (left == nullptr || right == nullptr || numSamples <= 0) return;
    for (std::size_t b = 0; b < effect.bands.size(); ++b) {
        const auto coeffs = pluginrack::multibandBandCoefficients(effect.bands[b], sampleRateHz);
        float s1L = 0.0f, s2L = 0.0f, s1R = 0.0f, s2R = 0.0f, peak = 0.0f;
        for (int i = 0; i < numSamples; ++i) {
            const float bl = pluginrack::dsp::applyBiquadSample(left[i], coeffs, s1L, s2L);
            const float br = pluginrack::dsp::applyBiquadSample(right[i], coeffs, s1R, s2R);
            peak = std::max(peak, std::max(std::abs(bl), std::abs(br)));
        }
        const float levelDb = 20.0f * std::log10(std::max(1.0e-5f, peak));
        out[b] = compressionGainDb(levelDb, effect.bands[b], effect.inputGainDb);
    }
}

void MultibandCurveComponent::setEffect(const pluginrack::MultibandEffect& newEffect) {
    effect = newEffect;
    normaliseEffect(effect);
    selectedBand = juce::jlimit(0, std::max(0, static_cast<int>(effect.bands.size()) - 1), selectedBand);
    repaint();
}

void MultibandCurveComponent::setSpectrum(const float* magnitudeDb, int numBins, double rateHz) {
    if (rateHz > 0.0) spectrumSampleRateHz = rateHz;
    if (magnitudeDb == nullptr || numBins <= 0) {
        spectrumDb.clear();
    } else {
        spectrumDb.assign(magnitudeDb, magnitudeDb + numBins);
    }
    repaint();
}

void MultibandCurveComponent::setSpectrumOffsetDb(float offsetDb) {
    if (spectrumOffsetDb == offsetDb) return;
    spectrumOffsetDb = offsetDb;
    repaint();
}

void MultibandCurveComponent::setSpectrumWeighting(SpectrumWeighting newWeighting) {
    if (spectrumWeighting == newWeighting) return;
    spectrumWeighting = newWeighting;
    repaint();
}

void MultibandCurveComponent::setGainReduction(const std::vector<float>& reductions) {
    // Less than can be seen is not worth a repaint: a release runs on towards
    // 0 dB for a long time.
    constexpr float kVisibleDb = 0.05f;
    bool changed = reductions.size() != reductionsDb.size();
    for (std::size_t i = 0; !changed && i < reductions.size(); ++i)
        changed = std::abs(reductions[i] - reductionsDb[i]) >= kVisibleDb;
    if (!changed) return;
    reductionsDb = reductions;
    repaint();
}

void MultibandCurveComponent::setSelectedBand(int index) {
    if (index < 0 || index >= static_cast<int>(effect.bands.size()) || index == selectedBand) return;
    selectedBand = index;
    repaint();
}

juce::Colour MultibandCurveComponent::bandColour(std::size_t index) {
    static const juce::Colour colours[] = {
        theme::cyan(), theme::green(), theme::amber(), theme::violet(),
        theme::blue(), theme::pink()
    };
    return colours[index % std::size(colours)];
}

float MultibandCurveComponent::hzToX(double hz, juce::Rectangle<float> graph) const {
    return graph.getX() + analyzer::frequencyToFraction(hz) * graph.getWidth();
}

double MultibandCurveComponent::xToHz(float x, juce::Rectangle<float> graph) const {
    const float t = juce::jlimit(0.0f, 1.0f, (x - graph.getX()) / graph.getWidth());
    return analyzer::fractionToFrequency(t);
}

float MultibandCurveComponent::yToDb(float y, juce::Rectangle<float> graph) const {
    const float t = juce::jlimit(0.0f, 1.0f, (graph.getBottom() - y) / graph.getHeight());
    return kMinDb + t * (kMaxDb - kMinDb);
}

float MultibandCurveComponent::dbToY(float db, juce::Rectangle<float> graph) const {
    const float t = (juce::jlimit(kMinDb, kMaxDb, db) - kMinDb) / (kMaxDb - kMinDb);
    return graph.getBottom() - t * graph.getHeight();
}

int MultibandCurveComponent::bandAtX(float x, juce::Rectangle<float> graph) const {
    int best = 0;
    float bestDistance = std::numeric_limits<float>::max();
    for (std::size_t i = 0; i < effect.bands.size(); ++i) {
        const float nodeX = hzToX(effect.bands[i].freqHz, graph);
        const float distance = std::abs(nodeX - x);
        if (distance < bestDistance) { bestDistance = distance; best = static_cast<int>(i); }
    }
    return best;
}

int MultibandCurveComponent::nodeAt(juce::Point<float> position, juce::Rectangle<float> graph) const {
    int best = -1;
    float bestDistance = kNodeHitRadius;
    for (std::size_t i = 0; i < effect.bands.size(); ++i) {
        const auto& band = effect.bands[i];
        const float x = hzToX(band.freqHz, graph);
        const float y = dbToY(band.rangeDb, graph);
        const float distance = position.getDistanceFrom(juce::Point<float>(x, y));
        if (distance < bestDistance) { bestDistance = distance; best = static_cast<int>(i); }
    }
    return best;
}

void MultibandCurveComponent::selectBandForDrag(int index) {
    if (index == selectedBand) return;
    selectedBand = index;
    if (onBandSelected) onBandSelected();
    repaint();
}

void MultibandCurveComponent::notifyEffectChanged() {
    normaliseEffect(effect);
    if (onEffectChanged) onEffectChanged(effect);
    repaint();
}

void MultibandCurveComponent::mouseDown(const juce::MouseEvent& e) {
    const auto graph = TraceGraphComponent::graphBounds(getLocalBounds());
    dragMode = DragMode::None;
    dragIndex = -1;
    const int node = nodeAt(e.position, graph);
    if (node >= 0) {
        selectBandForDrag(node);
        dragMode = DragMode::Node;
        dragIndex = node;
        setMouseCursor(juce::MouseCursor::DraggingHandCursor);
        return;
    }
    selectBandForDrag(bandAtX(e.position.x, graph));
}

void MultibandCurveComponent::mouseDrag(const juce::MouseEvent& e) {
    const auto graph = TraceGraphComponent::graphBounds(getLocalBounds());
    if (dragIndex < 0 || dragIndex >= static_cast<int>(effect.bands.size())) return;
    auto& band = effect.bands[static_cast<std::size_t>(dragIndex)];
    if (dragMode == DragMode::Node) {
        band.freqHz = static_cast<float>(juce::jlimit(kMinFreqHz, kMaxFreqHz, xToHz(e.position.x, graph)));
        band.rangeDb = juce::jlimit(pluginrack::kMultibandMinRangeDb, pluginrack::kMultibandMaxRangeDb,
                                    std::round(yToDb(e.position.y, graph) * 10.0f) / 10.0f);
        notifyEffectChanged();
    }
}

void MultibandCurveComponent::mouseUp(const juce::MouseEvent&) {
    dragMode = DragMode::None;
    dragIndex = -1;
    setMouseCursor(juce::MouseCursor::NormalCursor);
}

void MultibandCurveComponent::mouseMove(const juce::MouseEvent& e) {
    const auto graph = TraceGraphComponent::graphBounds(getLocalBounds());
    DragMode next = nodeAt(e.position, graph) >= 0 ? DragMode::Node : DragMode::None;
    if (next == hoverMode) return;
    hoverMode = next;
    setMouseCursor(next == DragMode::Node ? juce::MouseCursor::DraggingHandCursor
                                          : juce::MouseCursor::NormalCursor);
}

void MultibandCurveComponent::mouseWheelMove(const juce::MouseEvent& e,
                                             const juce::MouseWheelDetails& wheel) {
    const auto graph = TraceGraphComponent::graphBounds(getLocalBounds());
    const int index = nodeAt(e.position, graph);
    if (index < 0 || wheel.deltaY == 0.0f) {
        juce::Component::mouseWheelMove(e, wheel);
        return;
    }
    auto& band = effect.bands[static_cast<std::size_t>(index)];
    const double factor = std::pow(1.3, static_cast<double>(wheel.deltaY) * 2.0);
    band.q = juce::jlimit(pluginrack::kMultibandMinQ, pluginrack::kMultibandMaxQ,
                          band.q * static_cast<float>(factor));
    if (index != selectedBand) {
        selectedBand = index;
        if (onBandSelected) onBandSelected();
    }
    notifyEffectChanged();
}

void MultibandCurveComponent::mouseDoubleClick(const juce::MouseEvent& e) {
    const auto graph = TraceGraphComponent::graphBounds(getLocalBounds());
    const int index = nodeAt(e.position, graph);
    if (index < 0) return;
    auto& band = effect.bands[static_cast<std::size_t>(index)];
    pluginrack::MultibandBand fresh{};
    fresh.freqHz = band.freqHz; // reset settings, keep the node where it is
    if (band == fresh) return;
    band = fresh;
    selectedBand = index;
    if (onBandSelected) onBandSelected();
    notifyEffectChanged();
}

void MultibandCurveComponent::paint(juce::Graphics& g) {
    g.fillAll(theme::ui::displayColour());

    const auto graph = TraceGraphComponent::graphBounds(getLocalBounds());
    if (graph.getWidth() < 40.0f || graph.getHeight() < 40.0f || effect.bands.empty()) return;

    static const juce::Font labelFont{juce::FontOptions(9.0f)};
    static const juce::Font dbFont{juce::FontOptions(8.0f)};
    static const juce::PathStrokeType combinedStroke{2.0f};
    static const juce::PathStrokeType bandStroke{1.0f};

    // --- grid: 20 Hz - 20 kHz log X, -60..+12 dB linear Y.
    for (const double f : kGridFreqs) {
        const float x = hzToX(f, graph);
        const bool edge = (f <= kMinFreqHz || f >= kMaxFreqHz);
        g.setColour(edge ? theme::border() : theme::border().withAlpha(0.35f));
        g.drawLine(x, graph.getY(), x, graph.getBottom(), edge ? 1.0f : 0.5f);
    }
    g.setFont(labelFont);
    for (const int f : kLabelFreqs) {
        const float x = hzToX(static_cast<double>(f), graph);
        g.setColour(theme::quietText(0.8f));
        const int labelX = juce::jlimit(0, std::max(0, getWidth() - 40), static_cast<int>(x) - 20);
        g.drawText(freqLabel(f), juce::Rectangle<int>(labelX, static_cast<int>(graph.getBottom()) + 2, 40, 12),
                   juce::Justification::centred, false);
    }
    for (int db = static_cast<int>(kMinDb); db <= static_cast<int>(kMaxDb); db += 12) {
        const float y = dbToY(static_cast<float>(db), graph);
        g.setColour(db == 0 ? theme::line().withAlpha(0.8f) : theme::border().withAlpha(0.4f));
        g.drawLine(graph.getX(), y, graph.getRight(), y, db == 0 ? 1.0f : 0.5f);
        g.setFont(dbFont);
        g.setColour(theme::quietText(0.9f));
        g.drawText((db > 0 ? "+" : "") + juce::String(db) + " dB",
                   juce::Rectangle<int>(2, static_cast<int>(y) - 6, 30, 12),
                   juce::Justification::left, false);
    }

    // --- RTA spectrum behind the curve.
    if (!spectrumDb.empty()) {
        TraceGraphComponent::drawSpectrum(g, graph, spectrumDb, spectrumSampleRateHz,
                                          spectrumOffsetDb, spectrumWeighting);
    }

    // --- one bell per band like the EQ: sum the complex band responses.
    bool anySolo = false;
    for (const auto& band : effect.bands)
        if (band.soloed && band.enabled && !band.bypassed) { anySolo = true; break; }

    const std::size_t count = effect.bands.size();
    std::vector<pluginrack::dsp::Biquad> coeffs(count);
    for (std::size_t i = 0; i < count; ++i)
        coeffs[i] = pluginrack::multibandBandCoefficients(effect.bands[i], spectrumSampleRateHz);

    juce::Path maxPath;   // grey: the most this band can change (Range)
    juce::Path livePath;  // amber: the change applied right now
    // Sample at least once per pixel: the deep tip of a band needs the extra
    // points or the polyline undersamples it into a spike.
    const int steps = juce::jmax(kCurveSteps, juce::roundToInt(graph.getWidth()));
    for (int s = 0; s <= steps; ++s) {
        const float t = static_cast<float>(s) / static_cast<float>(steps);
        const float x = graph.getX() + t * graph.getWidth();
        const double hz = analyzer::fractionToFrequency(t);
        // Sum each band's dB change weighted by |H|: a smooth, band-wide bell.
        // Max comes from Range, live from the reduction actually applied.
        float maxDb = 0.0f;
        float liveDb = 0.0f;
        for (std::size_t i = 0; i < count; ++i) {
            if (!bandActive(effect.bands[i], anySolo)) continue;
            const float weight = juce::jlimit(
                0.0f, 1.0f, pluginrack::dsp::biquadMagnitude(coeffs[i], hz, spectrumSampleRateHz));
            maxDb += effect.bands[i].rangeDb * weight;
            const float changeDb = i < reductionsDb.size() ? reductionsDb[i] : 0.0f;
            liveDb += changeDb * weight;
        }
        const float yMax = dbToY(maxDb, graph);
        const float yLive = dbToY(liveDb, graph);
        if (s == 0) { maxPath.startNewSubPath(x, yMax); livePath.startNewSubPath(x, yLive); }
        else { maxPath.lineTo(x, yMax); livePath.lineTo(x, yLive); }
    }

    // Grey = max possible change (Range); amber = change applied now. Amber is
    // always drawn, flat at 0 dB when nothing is reducing.
    bool anyReduction = false;
    for (const float change : reductionsDb)
        if (change != 0.0f) { anyReduction = true; break; }

    g.setColour(theme::quietText(0.6f));
    g.strokePath(maxPath, bandStroke);
    if (anyReduction) {
        juce::Path liveFill = livePath;
        liveFill.lineTo(graph.getRight(), dbToY(0.0f, graph));
        liveFill.lineTo(graph.getX(), dbToY(0.0f, graph));
        liveFill.closeSubPath();
        g.setColour(theme::amber().withAlpha(0.12f));
        g.fillPath(liveFill);
    }
    g.setColour(theme::amber());
    g.strokePath(livePath, combinedStroke);

    // --- nodes at (frequency, Range), like the EQ.
    for (std::size_t i = 0; i < count; ++i) {
        const auto& band = effect.bands[i];
        const auto colour = bandColour(i);
        const bool selected = i == static_cast<std::size_t>(selectedBand);
        const float x = hzToX(band.freqHz, graph);
        const float y = dbToY(band.rangeDb, graph);
        g.setColour(colour.withAlpha(bandActive(band, anySolo) ? 1.0f : 0.35f));
        g.fillEllipse(x - kNodeRadius, y - kNodeRadius, kNodeRadius * 2.0f, kNodeRadius * 2.0f);
        if (selected) {
            g.setColour(theme::text());
            g.drawEllipse(x - kNodeRadius - 2.5f, y - kNodeRadius - 2.5f,
                          (kNodeRadius + 2.5f) * 2.0f, (kNodeRadius + 2.5f) * 2.0f, 1.0f);
        }
        if (band.soloed) {
            g.setColour(theme::amber());
            g.drawEllipse(x - kNodeRadius - 1.5f, y - kNodeRadius - 1.5f,
                          (kNodeRadius + 1.5f) * 2.0f, (kNodeRadius + 1.5f) * 2.0f, 1.5f);
        }
    }
}
