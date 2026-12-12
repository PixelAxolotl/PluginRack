#include "TraceGraphComponent.h"

#include "AnalyzerConfig.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace {
constexpr float kMinDb = analyzer::kMinDb;
constexpr float kMaxDb = analyzer::kMaxDb;
constexpr double kMinFrequency = analyzer::kMinFrequencyHz;
constexpr double kMaxFrequency = analyzer::kMaxFrequencyHz;

constexpr auto kGridFrequencies = [] {
    std::array<double, analyzer::kLabelFrequenciesHz.size()> marks{};
    for (std::size_t i = 0; i < marks.size(); ++i)
        marks[i] = static_cast<double>(analyzer::kLabelFrequenciesHz[i]);
    return marks;
}();

juce::String frequencyText(double hz) {
    if (hz >= 1000.0)
        return juce::String(hz / 1000.0, hz >= 10000.0 ? 0 : 1) + "k";
    return juce::String(hz, 0);
}

double weightingDbAt(SpectrumWeighting weighting, double hz) {
    if (weighting == SpectrumWeighting::Z || hz <= 0.0) return 0.0;
    const double f2 = hz * hz;
    constexpr double kF1 = 20.598997 * 20.598997;
    constexpr double kF2 = 107.65265 * 107.65265;
    constexpr double kF3 = 737.86223 * 737.86223;
    constexpr double kF4 = 12194.217 * 12194.217;
    if (weighting == SpectrumWeighting::A) {
        const double response = (kF4 * f2 * f2)
                                / ((f2 + kF1) * std::sqrt((f2 + kF2) * (f2 + kF3)) * (f2 + kF4));
        return 20.0 * std::log10(response) + 2.00;
    }
    const double response = (kF4 * f2) / ((f2 + kF1) * (f2 + kF4));
    return 20.0 * std::log10(response) + 0.06;
}

// --- RTA pixel table ---------------------------------------------------------
// drawSpectrum repaints at 30-60 Hz and used to evaluate pow() for the
// log-frequency mapping plus the weighting sqrt/log10 for every x-pixel, every
// frame. Both depend only on (widthPx, sampleRateHz, weighting), so they are
// tabulated once per key and looked up afterwards.
//
// Threading: every drawSpectrum caller paints on the JUCE message thread (the
// TraceGraphComponent / EQCurveComponent / Multiband / De-esser graphs), so a
// thread_local table needs no lock. The sample rate stays in the key by spec
// even though frequency and weight do not depend on it: a rate change is rare
// and re-tabulating then keeps the key honest for future per-rate terms.
constexpr int kSpectrumTableEntries = 4; // small LRU-ish window, round-robin

struct SpectrumPixel {
    float freqHz = 0.0f;  // log-mapped centre frequency of this x-pixel
    float weightDb = 0.0f; // IEC weighting at that frequency
};

struct SpectrumTable {
    float widthPx = 0.0f;
    double sampleRateHz = 0.0;
    SpectrumWeighting weighting = SpectrumWeighting::Z;
    std::vector<SpectrumPixel> pixels;
};

thread_local std::array<SpectrumTable, kSpectrumTableEntries> spectrumTables{};
// Clock hand: the next entry to overwrite when the key misses, so the four
// slots cycle instead of one entry evicting the rest on alternating widths.
thread_local int spectrumVictim = 0;

const std::vector<SpectrumPixel>& spectrumPixelTable(float widthPx,
                                                     double sampleRateHz,
                                                     SpectrumWeighting weighting) {
    for (const auto& table : spectrumTables) {
        if (table.widthPx == widthPx && table.sampleRateHz == sampleRateHz
            && table.weighting == weighting && !table.pixels.empty()) {
            return table.pixels;
        }
    }

    SpectrumTable& table = spectrumTables[static_cast<std::size_t>(spectrumVictim)];
    spectrumVictim = (spectrumVictim + 1) % kSpectrumTableEntries;
    table.widthPx = widthPx;
    table.sampleRateHz = sampleRateHz;
    table.weighting = weighting;

    // Same pixel walk drawSpectrum used: x = 0 .. floor(width), each pixel at
    // position x / width.
    const int points = static_cast<int>(widthPx) + 1;
    table.pixels.resize(static_cast<std::size_t>(points));
    for (int x = 0; x < points; ++x) {
        const double position = static_cast<double>(x) / static_cast<double>(widthPx);
        const double frequency = kMinFrequency
            * std::pow(kMaxFrequency / kMinFrequency, position);
        table.pixels[static_cast<std::size_t>(x)] = {static_cast<float>(frequency),
                                                     weightingDb(weighting, frequency)};
    }
    return table.pixels;
}

// displayRtaLevelDb with the weighting term supplied from the table instead of
// evaluated here: identical maths, one log10 per pixel saved.
float displayRtaLevelDbAtWeight(float measuredDb, float displayOffsetDb, float weightDb) {
    if (!std::isfinite(measuredDb)) return kMinDb;
    constexpr double kRtaKneeDb = -12.0;
    constexpr double kRtaCompSlope = 0.6;
    double db = static_cast<double>(measuredDb)
        + static_cast<double>(displayOffsetDb)
        + static_cast<double>(weightDb);
    if (db < kRtaKneeDb) db = kRtaKneeDb + (db - kRtaKneeDb) * kRtaCompSlope;
    // True digital silence (-inf / -100 dBFS FFT floor) eases to the bottom
    // instead of snapping to it, so quiet-but-real signal between -36 and
    // -70 dBFS no longer floors to -60. A hard threshold would hide real
    // low-level program content; the soft roll keeps silence at the floor
    // while letting -40..-60 dBFS traces land mid-graph.
    if (measuredDb <= kTraceRtaSilenceFloorDb + 30.0f) {
        const double t = std::clamp((static_cast<double>(measuredDb) - static_cast<double>(kTraceRtaSilenceFloorDb))
                                    / 30.0, 0.0, 1.0);
        db = kMinDb + (db - kMinDb) * t;
    }
    return static_cast<float>(db);
}

// Level for one log pixel: when the pixel spans several linear FFT bins (the
// high end), power-average them so the trace reads the band's energy instead
// of one sampled bin. That is what makes a log axis look smooth instead of
// jagged; below one bin per pixel it falls back to the linear interpolation.
float spectrumBandLevelAtDb(const std::vector<float>& values, double centreHz,
                            double spanHz, double sampleRateHz) {
    if (values.size() < 2 || sampleRateHz <= 0.0) return kMinDb;
    if (!(spanHz > 0.0)) return TraceGraphComponent::spectrumLevelAtDb(values, centreHz, sampleRateHz);
    const double nyquist = sampleRateHz * 0.5;
    const double last = static_cast<double>(values.size() - 1);
    const double lo = juce::jlimit(0.0, last, (centreHz - spanHz * 0.5) / nyquist * last);
    const double hi = juce::jlimit(0.0, last, (centreHz + spanHz * 0.5) / nyquist * last);
    if (hi - lo < 1.0) return TraceGraphComponent::spectrumLevelAtDb(values, centreHz, sampleRateHz);
    const std::size_t loBin = static_cast<std::size_t>(std::floor(lo));
    const std::size_t hiBin = juce::jmin(static_cast<std::size_t>(std::ceil(hi)), values.size() - 1);
    double power = 0.0;
    std::size_t n = 0;
    for (std::size_t b = loBin; b <= hiBin; ++b) {
        power += std::pow(10.0, static_cast<double>(values[b]) / 10.0);
        ++n;
    }
    if (n == 0) return kMinDb;
    return static_cast<float>(10.0 * std::log10(power / static_cast<double>(n)));
}

} // namespace

float weightingDb(SpectrumWeighting weighting, double hz) {
    return static_cast<float>(weightingDbAt(weighting, hz));
}

float displayRtaLevelDb(float measuredDb, float displayOffsetDb, SpectrumWeighting weighting, double hz) {
    return displayRtaLevelDbAtWeight(measuredDb, displayOffsetDb,
                                     static_cast<float>(weightingDbAt(weighting, hz)));
}

float clampDb(float db) {
    return std::clamp(std::isfinite(db) ? db : kMinDb, kMinDb, kMaxDb);
}

float dbToY(float db, juce::Rectangle<float> graph) {
    const float t = (clampDb(db) - kMinDb) / (kMaxDb - kMinDb);
    return graph.getBottom() - t * graph.getHeight();
}

// X for a history sample. With a window, samples are right-aligned: the
// newest lands on the right edge and the not-yet-captured slots on the left
// stay empty, so the trace widens as the history fills. Without one the
// samples stretch to the full width, as the mini previews expect.
float historyX(std::size_t index, std::size_t count, std::size_t window,
               juce::Rectangle<float> graph) {
    if (window < 2) {
        const auto denominator = std::max<std::size_t>(1, count - 1);
        return graph.getX() + graph.getWidth() * static_cast<float>(index)
            / static_cast<float>(denominator);
    }
    return graph.getRight()
        - static_cast<float>(count - 1 - index) * graph.getWidth()
            / static_cast<float>(window - 1);
}

float frequencyToX(double hz, juce::Rectangle<float> graph) {
    return graph.getX() + analyzer::frequencyToFraction(hz) * graph.getWidth();
}

void drawFrame(juce::Graphics& g, juce::Rectangle<float> bounds, juce::Rectangle<float> graph,
               bool frequencyScale, std::size_t historySamples = 0,
               double historyIntervalSeconds = 0.0) {
    g.fillAll(theme::bg());
    g.setColour(theme::control());
    g.fillRoundedRectangle(bounds.reduced(1.0f), 4.0f);
    g.setColour(theme::border());
    g.drawRoundedRectangle(bounds.reduced(1.0f), 4.0f, 1.0f);

    static const juce::Font gridFont{juce::FontOptions(9.0f)};
    g.setFont(gridFont);
    if (frequencyScale) {
        for (const auto frequency : kGridFrequencies) {
            const auto x = frequencyToX(frequency, graph);
            g.setColour(theme::line().withAlpha(frequency == 1000.0 ? 0.65f : 0.32f));
            g.drawVerticalLine(juce::roundToInt(x), graph.getY(), graph.getBottom());
            g.setColour(theme::dim());
            g.drawText(frequencyText(frequency), juce::roundToInt(x - 20.0f),
                       juce::roundToInt(graph.getBottom() + 4.0f), 40, 12,
                       juce::Justification::centred);
        }
    } else {
        for (int division = 0; division <= 4; ++division) {
            const auto x = graph.getX() + graph.getWidth() * static_cast<float>(division) / 4.0f;
            g.setColour(theme::line().withAlpha(division == 0 ? 0.65f : 0.3f));
            g.drawVerticalLine(juce::roundToInt(x), graph.getY(), graph.getBottom());
        }
        g.setColour(theme::dim());
        if (historySamples > 1 && historyIntervalSeconds > 0.0) {
            // The axis covers the whole window from the first paint, -8s to
            // now for the limiter, so the trace grows into it instead of the
            // window growing around the trace.
            const auto spanSeconds =
                static_cast<double>(historySamples - 1) * historyIntervalSeconds;
            for (int division = 0; division <= 4; ++division) {
                const auto secondsAgo = spanSeconds * (1.0 - division / 4.0);
                const auto x = graph.getX() + graph.getWidth() * division / 4.0f;
                const auto text = division == 4
                    ? juce::String("NOW")
                    : juce::String("-") + juce::String(juce::roundToInt(secondsAgo)) + "s";
                g.drawText(text, juce::roundToInt(x) - 22,
                           juce::roundToInt(graph.getBottom() + 4.0f), 44, 12,
                           division == 4 ? juce::Justification::centredRight
                                         : juce::Justification::centred);
            }
        } else {
            g.drawText("HISTORY", juce::roundToInt(graph.getRight() - 54.0f),
                       juce::roundToInt(graph.getBottom() + 4.0f), 54, 12,
                       juce::Justification::right);
        }
    }

    for (int db = static_cast<int>(analyzer::kMinDb); db <= static_cast<int>(analyzer::kMaxDb); db += analyzer::kDbGridStep) {
        const auto y = dbToY(static_cast<float>(db), graph);
        g.setColour(theme::line().withAlpha(db == 0 ? 0.65f : 0.3f));
        g.drawHorizontalLine(juce::roundToInt(y), graph.getX(), graph.getRight());
        g.setColour(theme::dim());
        g.drawText(juce::String(db), 2, juce::roundToInt(y - 6.0f), 28, 12,
                   juce::Justification::right);
    }
}

void drawSeriesTrace(juce::Graphics& g,
                     const std::vector<float>& values,
                     juce::Rectangle<float> graph,
                     juce::Colour colour,
                     bool fill,
                     std::size_t windowSamples = 0) {
    if (values.empty()) return;
    juce::Path path;
    float firstX = graph.getX();
    float lastX = graph.getRight();
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto x = historyX(i, values.size(), windowSamples, graph);
        const auto y = dbToY(values[i], graph);
        if (i == 0) {
            firstX = x;
            path.startNewSubPath(x, y);
        } else {
            lastX = x;
            path.lineTo(x, y);
        }
    }
    // One captured sample has no segment to stroke: mark the newest slot with
    // a dot so the graph shows the first reading at the right edge.
    if (values.size() == 1) {
        g.setColour(colour.withAlpha(0.9f));
        g.fillEllipse(firstX - 1.5f, dbToY(values.front(), graph) - 1.5f, 3.0f, 3.0f);
        return;
    }
    if (fill) {
        path.lineTo(lastX, graph.getBottom());
        path.lineTo(firstX, graph.getBottom());
        path.closeSubPath();
        g.setColour(colour.withAlpha(0.10f));
        g.fillPath(path);
    }
    g.setColour(colour.withAlpha(0.9f));
    g.strokePath(path, juce::PathStrokeType(1.8f));
}

void TraceGraphComponent::drawSpectrum(juce::Graphics& g,
                                       juce::Rectangle<float> graph,
                                       const std::vector<float>& values,
                                       double sampleRateHz,
                                       float displayOffsetDb,
                                       SpectrumWeighting weighting) {
    if (values.empty()) return;
    const float widthPx = graph.getWidth();
    if (!(widthPx > 0.0f)) return; // no pixels to map
    const auto& pixels = spectrumPixelTable(widthPx, sampleRateHz, weighting);
    juce::Path path;
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        const auto& pixel = pixels[i];
        const double spanHz = (i + 1 < pixels.size())
            ? static_cast<double>(pixels[i + 1].freqHz - pixel.freqHz)
            : (i > 0 ? static_cast<double>(pixel.freqHz - pixels[i - 1].freqHz) : 0.0);
        // Table hit: frequency and IEC weight are precomputed, only the bin
        // interpolation and the display knee remain per pixel.
        const auto level = spectrumBandLevelAtDb(
            values, static_cast<double>(pixel.freqHz), spanHz, sampleRateHz);
        const auto y = dbToY(displayRtaLevelDbAtWeight(level, displayOffsetDb, pixel.weightDb), graph);
        const auto px = graph.getX() + static_cast<float>(i);
        if (i == 0) path.startNewSubPath(px, y);
        else path.lineTo(px, y);
    }
    path.lineTo(graph.getRight(), graph.getBottom());
    path.lineTo(graph.getX(), graph.getBottom());
    path.closeSubPath();
    g.setColour(theme::text().withAlpha(0.10f));
    g.fillPath(path);
    g.setColour(theme::text().withAlpha(0.9f));
    g.strokePath(path, juce::PathStrokeType(1.8f));
}

juce::Rectangle<float> TraceGraphComponent::miniGraphBounds(juce::Rectangle<int> bounds) {
    // Full-width previews with guaranteed-cleared labels: the graph spans
    // the card edge to edge horizontally (only the 2px card border), with
    // 12px reserved at the bottom for the frequency labels. Callers draw
    // those labels *inside* that strip (graph bottom + 1px), never below
    // the card, so they can't be half-clipped by the border.
    auto graph = bounds.toFloat().reduced(2.0f, 2.0f);
    graph.removeFromBottom(12.0f);
    return graph;
}

float TraceGraphComponent::miniTraceDb(float db, juce::Rectangle<float> graph) {
    return dbToY(db, graph);
}

void TraceGraphComponent::drawMiniTrace(juce::Graphics& g,
                                          juce::Rectangle<float> graph,
                                          const std::vector<float>& values,
                                          juce::Colour colour,
                                          bool fill) {
    drawSeriesTrace(g, values, graph, colour, fill);
}

// Legend band above the time graph: the dots, then the labels, laid out in
// equal cells across the plot width so three entries never bunch up at one
// end. Below this pitch a swatch would push the label out of its cell, so the
// swatch is dropped and only the text is centred.
constexpr float kLegendBandHeight = 20.0f;
constexpr float kLegendSwatch = 7.0f;
constexpr float kLegendSwatchGap = 6.0f;

void drawLegend(juce::Graphics& g,
                juce::Rectangle<float> bounds,
                const std::vector<std::pair<const char*, juce::Colour>>& entries) {
    if (entries.empty() || !(bounds.getWidth() > 0.0f)) return;
    static const juce::Font legendFont{juce::FontOptions(10.0f, juce::Font::bold)};
    g.setFont(legendFont);
    const auto pitch = bounds.getWidth() / static_cast<float>(entries.size());
    const auto centreY = bounds.getCentreY();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& [label, colour] = entries[i];
        const juce::String text(label);
        const auto textWidth = static_cast<float>(
            juce::GlyphArrangement::getStringWidthInt(legendFont, text));
        const auto contentWidth = textWidth + kLegendSwatch + kLegendSwatchGap;
        const auto cellX = bounds.getX() + pitch * static_cast<float>(i);
        g.setColour(colour);
        if (contentWidth <= pitch) {
            auto x = cellX + (pitch - contentWidth) * 0.5f;
            g.fillEllipse(x, centreY - kLegendSwatch * 0.5f, kLegendSwatch, kLegendSwatch);
            x += kLegendSwatch + kLegendSwatchGap;
            g.drawText(text, juce::roundToInt(x), juce::roundToInt(centreY - 7.0f),
                       juce::roundToInt(textWidth) + 2, 14, juce::Justification::left);
        } else {
            g.drawText(text, juce::roundToInt(cellX), juce::roundToInt(centreY - 7.0f),
                       juce::roundToInt(pitch), 14, juce::Justification::centred);
        }
    }
}

double TraceGraphComponent::spectrumHzAtBin(std::size_t bin, std::size_t binCount, double sampleRateHz) {
    if (binCount <= 1 || sampleRateHz <= 0.0) return 0.0;
    return static_cast<double>(bin)
        * (sampleRateHz * 0.5)
        / static_cast<double>(binCount - 1);
}

float TraceGraphComponent::spectrumLevelAtDb(const std::vector<float>& values,
                                             double frequencyHz,
                                             double sampleRateHz) {
    if (values.size() < 2 || sampleRateHz <= 0.0) return kMinDb;
    const double nyquist = sampleRateHz * 0.5;
    const double last = static_cast<double>(values.size() - 1);
    const double pos = juce::jlimit(0.0, last, frequencyHz / nyquist * last);
    const std::size_t low = static_cast<std::size_t>(pos);
    const std::size_t high = juce::jmin(low + 1, values.size() - 1);
    const double frac = pos - static_cast<double>(low);
    return static_cast<float>(static_cast<double>(values[low]) * (1.0 - frac)
                              + static_cast<double>(values[high]) * frac);
}

TraceGraphComponent::TraceGraphComponent() {
    setOpaque(true);
}

void TraceGraphComponent::setFrequencyData(const FrequencyTraceData& data) {
    frequencyData_ = data;
    repaint();
}

void TraceGraphComponent::setTimeData(const TimeTraceData& data) {
    timeData_ = data;
    repaint();
}

void TraceGraphComponent::setTimeWindow(std::size_t samples, double intervalSeconds) {
    if (timeWindowSamples_ == samples && timeWindowIntervalSeconds_ == intervalSeconds) return;
    timeWindowSamples_ = samples;
    timeWindowIntervalSeconds_ = intervalSeconds;
    repaint();
}

void TraceGraphComponent::setMode(TraceGraphMode newMode) {
    if (mode_ == newMode) return;
    mode_ = newMode;
    repaint();
}

void TraceGraphComponent::setOverlayPainter(
    std::function<void(juce::Graphics&, juce::Rectangle<float>)> painter) {
    overlayPainter_ = std::move(painter);
    repaint();
}

juce::Rectangle<float> TraceGraphComponent::graphBounds(juce::Rectangle<int> bounds) {
    auto graph = bounds.toFloat().reduced(36.0f, 18.0f);
    graph.removeFromBottom(20.0f);
    graph.removeFromLeft(30.0f);
    graph.removeFromRight(18.0f);
    return graph;
}

void TraceGraphComponent::drawFrequency(
    juce::Graphics& g,
    juce::Rectangle<float> bounds,
    const FrequencyTraceData& data,
    const std::function<void(juce::Graphics&, juce::Rectangle<float>)>& overlay) {
    const auto graph = graphBounds(bounds.toNearestInt());
    drawFrame(g, bounds, graph, true);
    drawSeriesTrace(g, data.targetDb, graph, theme::cyan(), true);
    drawSpectrum(g, graph, data.activityDb, data.spectrumSampleRateHz,
                 data.spectrumDisplayOffsetDb, data.spectrumWeighting);
    drawSeriesTrace(g, data.reductionDb, graph, theme::green(), false);
    if (overlay) overlay(g, graph);
}

void TraceGraphComponent::drawTime(
    juce::Graphics& g,
    juce::Rectangle<float> bounds,
    const TimeTraceData& data,
    const std::function<void(juce::Graphics&, juce::Rectangle<float>)>& overlay,
    std::size_t windowSamples,
    double intervalSeconds) {
    // The legend gets its own band above the plot instead of sharing the top
    // margin with the loudest dB label, so neither can sit on the other.
    auto plot = bounds;
    const auto legendBand = plot.removeFromTop(kLegendBandHeight);
    const auto graph = graphBounds(plot.toNearestInt());
    drawFrame(g, bounds, graph, false, windowSamples, intervalSeconds);
    drawSeriesTrace(g, data.inputDb, graph, theme::amber(), true, windowSamples);
    drawSeriesTrace(g, data.outputDb, graph, theme::blue(), false, windowSamples);
    drawSeriesTrace(g, data.reductionDb, graph, theme::red(), false, windowSamples);
    if (overlay) overlay(g, graph);
    drawLegend(g, {graph.getX(), legendBand.getY(), graph.getWidth(), kLegendBandHeight},
               {{"INPUT", theme::amber()}, {"GAIN REDUCTION", theme::red()}, {"OUTPUT", theme::blue()}});
}

void TraceGraphComponent::paint(juce::Graphics& g) {
    if (mode_ == TraceGraphMode::Frequency)
        drawFrequency(g, getLocalBounds().toFloat(), frequencyData_, overlayPainter_);
    else
        drawTime(g, getLocalBounds().toFloat(), timeData_, overlayPainter_,
                 timeWindowSamples_, timeWindowIntervalSeconds_);
}
