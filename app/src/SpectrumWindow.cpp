#include "SpectrumWindow.h"

#include <algorithm>
#include <cmath>

#include "Theme.h"
#include "TraceGraphComponent.h"

namespace {
constexpr float kTopDb = 0.0f;
constexpr float kBottomDb = -96.0f;
constexpr double kMinHz = 20.0;
constexpr double kMaxHz = 20000.0;
constexpr float kFloorDb = pluginrack::SpectrumAnalyzer::kFloorDb;
constexpr float kToolbarH = 24.0f;
// Peak hold falls this much per 30 Hz frame (about 24 dB/s) once the trace
// drops below it, so transient peaks stay readable for a moment.
constexpr float kPeakFallDbPerFrame = 0.8f;

// Frequency ticks over 20 Hz - 20 kHz, the same 1-2-5 pattern as the EQ grid.
constexpr double kFreqTicks[] = {20.0, 50.0, 100.0, 200.0, 500.0,
                                 1000.0, 2000.0, 5000.0, 10000.0, 20000.0};

// One global setting block for every Spectrum window in the session: the FFT
// size, smoothing, peak-hold switch and weighting are display preferences, not
// per-strip state, so a change in one bus/output window applies to all of them
// (and to any opened later). Session-only, like the strip metering extras.
struct SpectrumSettings {
    int fftSize = 8192;   // 2048, 4096 or 8192 (the tap ring size)
    int smoothing = 2;    // 0 Off, 1 Fast, 2 Medium, 3 Slow
    bool peakHold = true; // amber peak-hold trace
    int weighting = 0;    // 0 Z (flat), 1 A, 2 C
};
SpectrumSettings gSpectrumSettings;

int fftIdForSize(int size) {
    return size == 2048 ? 1 : size == 4096 ? 2 : 3;
}

int fftSizeForId(int id) {
    return id == 1 ? 2048 : id == 2 ? 4096 : 8192;
}

juce::String hzAxisText(double hz) {
    if (hz >= 1000.0) return juce::String(hz / 1000.0, 0) + "k";
    return juce::String(hz, 0);
}

juce::String hzReadoutText(double hz) {
    if (hz >= 1000.0) return juce::String(hz / 1000.0, 2) + " kHz";
    return juce::String(hz, 1) + " Hz";
}

juce::String dbReadoutText(float db) {
    if (std::abs(db) < 0.05f) db = 0.0f;
    return juce::String(db, 1) + " dBFS";
}

juce::String freqTitleText(double hz) {
    return hz >= 1000.0 ? juce::String(hz / 1000.0, 2) + " kHz"
                        : juce::String(hz, 1) + " Hz";
}
} // namespace

// The painted trace plus its settings bar. It holds a copy of the smoothed dB
// bins and the peak-hold bins so painting never touches the analyzer while it
// is being refilled.
class SpectrumWindow::Display final : public juce::Component {
public:
    Display() {
        setOpaque(true);

        theme::ui::styleCombo(fftCombo);
        fftCombo.addItem("FFT 2048", 1);
        fftCombo.addItem("FFT 4096", 2);
        fftCombo.addItem("FFT 8192", 3);
        fftCombo.setSelectedId(fftIdForSize(gSpectrumSettings.fftSize),
                               juce::dontSendNotification);
        fftCombo.setTooltip("FFT size, shared by all bus/output Spectrum windows. "
                            "Larger gives finer frequency bins but slower response.");
        fftCombo.onChange = [this] {
            gSpectrumSettings.fftSize = fftSizeForId(fftCombo.getSelectedId());
        };
        addAndMakeVisible(fftCombo);

        binLabel.setFont(theme::ui::numberFont(9.5f));
        binLabel.setColour(juce::Label::textColourId, theme::dim());
        binLabel.setJustificationType(juce::Justification::centredLeft);
        binLabel.setInterceptsMouseClicks(false, false);
        addAndMakeVisible(binLabel);

        theme::ui::styleCombo(smoothCombo);
        smoothCombo.addItem("Off", 1);
        smoothCombo.addItem("Smooth Fast", 2);
        smoothCombo.addItem("Smooth Med", 3);
        smoothCombo.addItem("Smooth Slow", 4);
        smoothCombo.setSelectedId(gSpectrumSettings.smoothing + 1,
                                  juce::dontSendNotification);
        smoothCombo.setTooltip("Trace smoothing, shared by all bus/output Spectrum windows. "
                               "Slow integrates over more frames; Off follows every FFT.");
        smoothCombo.onChange = [this] {
            gSpectrumSettings.smoothing = smoothCombo.getSelectedId() - 1;
        };
        addAndMakeVisible(smoothCombo);

        holdButton.setFontSize(9.0f);
        holdButton.setTooltip("Show the amber peak-hold trace (global for bus/output Spectrum windows)");
        holdButton.setToggleState(gSpectrumSettings.peakHold);
        holdButton.setClickAction([this] {
            gSpectrumSettings.peakHold = !gSpectrumSettings.peakHold;
            holdButton.setToggleState(gSpectrumSettings.peakHold);
            repaint();
        });
        addAndMakeVisible(holdButton);

        weightZ.setFontSize(9.0f);
        weightA.setFontSize(9.0f);
        weightC.setFontSize(9.0f);
        weightZ.setTooltip("Z: flat response (no weighting)");
        weightA.setTooltip("A: A-weighting (IEC 61672)");
        weightC.setTooltip("C: C-weighting (IEC 61672)");
        weightZ.setClickAction([this] { setWeighting(0); });
        weightA.setClickAction([this] { setWeighting(1); });
        weightC.setClickAction([this] { setWeighting(2); });
        addAndMakeVisible(weightZ);
        addAndMakeVisible(weightA);
        addAndMakeVisible(weightC);
        syncWeightButtons();
    }

    void setFrame(const std::vector<float>& newBins, const std::vector<float>& newPeak,
                  double rate, std::size_t fftSize) {
        bins = newBins;
        peak = newPeak;
        sampleRate = rate;
        size = fftSize;
        syncControls();
        refreshPeak();
        const double binHz = (sampleRate > 0.0 && size > 0)
                                 ? sampleRate / static_cast<double>(size)
                                 : 0.0;
        const juce::String binText =
            (binHz >= 100.0 ? juce::String(binHz, 0) : juce::String(binHz, 1)) + " Hz/bin";
        if (binLabel.getText() != binText) binLabel.setText(binText, juce::dontSendNotification);
        repaint();
    }

    void resized() override {
        auto bar = getLocalBounds().reduced(6).removeFromTop(static_cast<int>(kToolbarH));
        fftCombo.setBounds(bar.removeFromLeft(88).reduced(0, 1));
        bar.removeFromLeft(4);
        binLabel.setBounds(bar.removeFromLeft(70).reduced(0, 1));
        bar.removeFromLeft(6);
        smoothCombo.setBounds(bar.removeFromLeft(94).reduced(0, 1));
        bar.removeFromLeft(6);
        holdButton.setBounds(bar.removeFromLeft(44).reduced(0, 2));
        // Z/A/C weighting sits at the right edge, in the same order as the EQ.
        weightC.setBounds(bar.removeFromRight(24).reduced(0, 2));
        bar.removeFromRight(2);
        weightA.setBounds(bar.removeFromRight(24).reduced(0, 2));
        bar.removeFromRight(2);
        weightZ.setBounds(bar.removeFromRight(24).reduced(0, 2));
    }

    void mouseMove(const juce::MouseEvent& e) override {
        cursor = e.position;
        repaint();
    }
    void mouseExit(const juce::MouseEvent&) override {
        cursor = {-1.0f, -1.0f};
        repaint();
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(theme::bg());
        auto full = getLocalBounds().toFloat().reduced(6.0f);
        full.removeFromTop(kToolbarH); // settings bar
        if (full.getWidth() < 80.0f || full.getHeight() < 60.0f) return;

        auto plot = full;
        plot.removeFromTop(16.0f);    // peak / cursor readout band
        plot.removeFromBottom(15.0f); // frequency labels
        plot.removeFromLeft(32.0f);   // dB labels
        if (plot.getWidth() < 20.0f || plot.getHeight() < 20.0f) return;

        const double rate = sampleRate > 0.0 ? sampleRate : 48000.0;
        const double maxHz = std::min(kMaxHz, 0.5 * rate);
        if (maxHz <= kMinHz * 2.0) return;
        const double spanRatio = maxHz / kMinHz;
        const double logSpan = std::log(spanRatio);
        const SpectrumWeighting weightMode = weightingFromIndex(gSpectrumSettings.weighting);

        const auto xForHz = [&](double hz) {
            const double t = std::log(hz / kMinHz) / logSpan;
            return plot.getX() + static_cast<float>(juce::jlimit(0.0, 1.0, t))
                                     * plot.getWidth();
        };
        const auto yForDb = [&](float db) {
            const float t = (juce::jlimit(kBottomDb, kTopDb, db) - kBottomDb)
                            / (kTopDb - kBottomDb);
            return plot.getBottom() - t * plot.getHeight();
        };

        // --- grid + labelled axes ------------------------------------------
        const juce::Font axisFont{juce::FontOptions(9.5f)};
        g.setFont(axisFont);
        for (const double hz : kFreqTicks) {
            if (hz > maxHz * 1.001) continue;
            const float x = xForHz(hz);
            const bool major = hz == 1000.0;
            g.setColour(theme::line().withAlpha(major ? 0.6f : 0.35f));
            g.drawVerticalLine(juce::roundToInt(x), plot.getY(), plot.getBottom());
            const auto label = hzAxisText(hz);
            const int textW = juce::GlyphArrangement::getStringWidthInt(axisFont, label) + 4;
            int labelX = juce::roundToInt(x) - textW / 2;
            labelX = juce::jlimit(juce::roundToInt(full.getX()),
                                  juce::jmax(juce::roundToInt(full.getX()),
                                             juce::roundToInt(full.getRight()) - textW),
                                  labelX);
            g.setColour(theme::dim());
            g.drawText(label, labelX, juce::roundToInt(plot.getBottom() + 2.0f), textW, 12,
                       juce::Justification::centred, false);
        }
        for (float db = 0.0f; db >= kBottomDb - 0.01f; db -= 12.0f) {
            const float y = yForDb(db);
            g.setColour(theme::line().withAlpha(db == 0.0f ? 0.6f : 0.32f));
            g.drawHorizontalLine(juce::roundToInt(y), plot.getX(), plot.getRight());
            g.setColour(theme::dim());
            g.drawText(juce::String(static_cast<int>(std::lround(db))),
                       juce::roundToInt(full.getX()),
                       juce::roundToInt(y) - 6, 28, 12,
                       juce::Justification::right, false);
        }

        const bool haveTrace = bins.size() >= 4 && size > 0 && sampleRate > 0.0;
        if (haveTrace) {
            // --- trace geometry: one sample per pixel, band-averaged ------
            // Pixel x sits at a log-spaced frequency; its level power-averages
            // the FFT bins the pixel spans (or interpolates when it spans less
            // than one bin), so the high end is smooth instead of comb-like.
            const int steps = juce::jmax(2, juce::roundToInt(plot.getWidth()));
            const double stepRatio = std::pow(spanRatio, 1.0 / static_cast<double>(steps));
            const auto bandLevel = [&](const std::vector<float>& values, double hz,
                                       double spanHz) {
                const double binHz = rate / static_cast<double>(size);
                const double last = static_cast<double>(values.size() - 1);
                const double lo = juce::jlimit(0.0, last, (hz - 0.5 * spanHz) / binHz);
                const double hi = juce::jlimit(0.0, last, (hz + 0.5 * spanHz) / binHz);
                if (hi - lo < 1.0) {
                    const double pos = juce::jlimit(0.0, last, hz / binHz);
                    const auto low = static_cast<std::size_t>(pos);
                    const auto high = std::min(low + 1, values.size() - 1);
                    const double frac = pos - static_cast<double>(low);
                    return static_cast<float>(values[low] * (1.0 - frac)
                                              + values[high] * frac);
                }
                const auto loBin = static_cast<std::size_t>(std::floor(lo));
                const auto hiBin = static_cast<std::size_t>(std::ceil(hi));
                double power = 0.0;
                std::size_t n = 0;
                for (auto b = loBin; b <= hiBin && b < values.size(); ++b) {
                    power += std::pow(10.0, static_cast<double>(values[b]) / 10.0);
                    ++n;
                }
                if (n == 0) return kFloorDb;
                return static_cast<float>(10.0 * std::log10(power / static_cast<double>(n)));
            };
            const auto buildPath = [&](const std::vector<float>& values) {
                juce::Path path;
                if (values.size() < 4) return path;
                for (int i = 0; i <= steps; ++i) {
                    const double hz = kMinHz
                        * std::pow(spanRatio, static_cast<double>(i) / steps);
                    const double spanHz = hz * (stepRatio - 1.0 / stepRatio);
                    const float x = plot.getX()
                        + static_cast<float>(i) / static_cast<float>(steps)
                              * plot.getWidth();
                    // Weighting (Z/A/C) is static per frequency, so it rides on
                    // the pixel level and applies to both the trace and its peak.
                    const float y = yForDb(bandLevel(values, hz, spanHz)
                                           + weightingDb(weightMode, hz));
                    if (i == 0) path.startNewSubPath(x, y);
                    else path.lineTo(x, y);
                }
                return path;
            };

            juce::Path current = buildPath(bins);
            juce::Path filled = current;
            filled.lineTo(plot.getRight(), plot.getBottom());
            filled.lineTo(plot.getX(), plot.getBottom());
            filled.closeSubPath();
            g.setColour(theme::cyan().withAlpha(0.18f));
            g.fillPath(filled);

            if (gSpectrumSettings.peakHold) {
                juce::Path held = buildPath(peak);
                if (!held.isEmpty()) {
                    g.setColour(theme::amber().withAlpha(0.65f));
                    g.strokePath(held, juce::PathStrokeType(1.0f));
                }
            }
            g.setColour(theme::cyan());
            g.strokePath(current, juce::PathStrokeType(1.6f));
        }

        // --- readout band ---------------------------------------------------
        const auto header = full.withHeight(14.0f);
        const juce::Font readoutFont = theme::ui::numberFont(10.0f);
        g.setFont(readoutFont);
        g.setColour(theme::text());
        const juce::String peakText =
            hasPeak ? "PEAK  " + freqTitleText(peakHz) + "   " + dbReadoutText(peakDb)
                    : juce::String("PEAK  --");
        g.drawText(peakText, header, juce::Justification::left, false);

        // --- hover crosshair + exact level under the mouse -----------------
        const bool overPlot = haveTrace && cursor.x >= plot.getX()
                              && cursor.x <= plot.getRight()
                              && cursor.y >= plot.getY()
                              && cursor.y <= plot.getBottom();
        if (overPlot) {
            const double t = juce::jlimit(0.0, 1.0,
                                          static_cast<double>(cursor.x - plot.getX())
                                              / plot.getWidth());
            const double hz = kMinHz * std::pow(spanRatio, t);
            const double binHz = rate / static_cast<double>(size);
            const double last = static_cast<double>(bins.size() - 1);
            const double pos = juce::jlimit(0.0, last, hz / binHz);
            const auto low = static_cast<std::size_t>(pos);
            const auto high = std::min(low + 1, bins.size() - 1);
            const double frac = pos - static_cast<double>(low);
            const float level = static_cast<float>(bins[low] * (1.0 - frac)
                                                   + bins[high] * frac)
                                + weightingDb(weightMode, hz);
            const float x = xForHz(hz);
            g.setColour(theme::line().withAlpha(0.7f));
            g.drawVerticalLine(juce::roundToInt(x), plot.getY(), plot.getBottom());
            g.setColour(theme::cyan());
            g.fillEllipse(x - 2.5f, yForDb(level) - 2.5f, 5.0f, 5.0f);
            g.setFont(readoutFont);
            g.drawText(hzReadoutText(hz) + "   " + dbReadoutText(level), header,
                       juce::Justification::right, false);
        }
    }

private:
    void setWeighting(int index) {
        gSpectrumSettings.weighting = index;
        syncWeightButtons();
        refreshPeak();
        repaint();
    }

    void syncWeightButtons() {
        weightZ.setToggleState(gSpectrumSettings.weighting == 0);
        weightA.setToggleState(gSpectrumSettings.weighting == 1);
        weightC.setToggleState(gSpectrumSettings.weighting == 2);
    }

    // Another Spectrum window may have changed a global setting: keep the
    // controls in step without echoing a change notification.
    void syncControls() {
        const int fftId = fftIdForSize(gSpectrumSettings.fftSize);
        if (fftCombo.getSelectedId() != fftId)
            fftCombo.setSelectedId(fftId, juce::dontSendNotification);
        const int smoothId = gSpectrumSettings.smoothing + 1;
        if (smoothCombo.getSelectedId() != smoothId)
            smoothCombo.setSelectedId(smoothId, juce::dontSendNotification);
        if (holdButton.getToggleState() != gSpectrumSettings.peakHold)
            holdButton.setToggleState(gSpectrumSettings.peakHold);
        syncWeightButtons();
    }

    // Loudest weighted bin inside the visible 20 Hz - 20 kHz span.
    void refreshPeak() {
        hasPeak = false;
        peakHz = 0.0;
        peakDb = kFloorDb;
        if (bins.size() < 4 || size == 0 || sampleRate <= 0.0) return;
        const double maxHz = std::min(kMaxHz, 0.5 * sampleRate);
        const SpectrumWeighting weightMode = weightingFromIndex(gSpectrumSettings.weighting);
        float best = -200.0f;
        std::size_t bestBin = 0;
        for (std::size_t k = 1; k < bins.size(); ++k) {
            const double hz = sampleRate * static_cast<double>(k)
                              / static_cast<double>(size);
            if (hz < kMinHz || hz > maxHz) continue;
            const float db = bins[k] + weightingDb(weightMode, hz);
            if (db > best) {
                best = db;
                bestBin = k;
            }
        }
        hasPeak = best > -110.0f;
        peakHz = sampleRate * static_cast<double>(bestBin) / static_cast<double>(size);
        peakDb = hasPeak ? best : kFloorDb;
    }

    juce::ComboBox fftCombo;
    juce::ComboBox smoothCombo;
    juce::Label binLabel;
    MiniButton holdButton{"Peak"};
    MiniButton weightZ{"Z"};
    MiniButton weightA{"A"};
    MiniButton weightC{"C"};

    std::vector<float> bins;
    std::vector<float> peak;
    double sampleRate = 48000.0;
    std::size_t size = 0;
    bool hasPeak = false;
    double peakHz = 0.0;
    float peakDb = kFloorDb;
    juce::Point<float> cursor{-1.0f, -1.0f};
};

SpectrumWindow::SpectrumWindow(const juce::String& title, pluginrack::SpectrumTap& tapToRead,
                               std::function<double()> sampleRateProvider)
    : juce::DocumentWindow(title + " - spectrum", theme::bg(),
                           juce::DocumentWindow::closeButton),
      tap(tapToRead),
      sampleRate(std::move(sampleRateProvider)),
      samples(analyzer.fftSize(), 0.0f),
      smoothed(analyzer.binCount(), pluginrack::SpectrumAnalyzer::kFloorDb),
      peakHold(analyzer.binCount(), pluginrack::SpectrumAnalyzer::kFloorDb),
      display(std::make_unique<Display>()) {
    setUsingNativeTitleBar(true);
    setResizable(true, false);
    setResizeLimits(420, 240, 1600, 1000);
    setContentNonOwned(display.get(), false);
    centreWithSize(560, 300);
    tap.setEnabled(true);
    startTimerHz(30);
}

SpectrumWindow::~SpectrumWindow() {
    stopTimer();
    tap.setEnabled(false);
    clearContentComponent();
}

void SpectrumWindow::closeButtonPressed() {
    if (onClose) onClose();
}

void SpectrumWindow::timerCallback() {
    if (!isShowing()) return;

    // Follow the global FFT size: rebuild the analyzer only when it changes.
    const std::size_t wantedFft = static_cast<std::size_t>(gSpectrumSettings.fftSize);
    if (analyzer.fftSize() != wantedFft) {
        analyzer = pluginrack::SpectrumAnalyzer(wantedFft);
        samples.assign(analyzer.fftSize(), 0.0f);
        smoothed.assign(analyzer.binCount(), pluginrack::SpectrumAnalyzer::kFloorDb);
        peakHold.assign(analyzer.binCount(), pluginrack::SpectrumAnalyzer::kFloorDb);
    }

    tap.snapshot(samples.data(), samples.size());
    analyzer.analyze(samples.data());
    const auto& fresh = analyzer.bins();

    // Smoothing presets: attack/release weight per 30 Hz frame. Off follows
    // every FFT; Slow integrates over more frames for a steady trace.
    float attack = 0.6f;
    float release = 0.12f;
    switch (gSpectrumSettings.smoothing) {
        case 0: attack = 1.0f; release = 1.0f; break;
        case 1: attack = 0.75f; release = 0.35f; break;
        case 2: attack = 0.6f; release = 0.12f; break;
        default: attack = 0.35f; release = 0.04f; break;
    }
    for (std::size_t k = 0; k < smoothed.size(); ++k) {
        const float weight = fresh[k] > smoothed[k] ? attack : release;
        smoothed[k] += (fresh[k] - smoothed[k]) * weight;
        peakHold[k] = smoothed[k] > peakHold[k]
                          ? smoothed[k]
                          : juce::jmax(smoothed[k], peakHold[k] - kPeakFallDbPerFrame);
    }

    const double rate = sampleRate ? sampleRate() : 48000.0;
    const double safeRate = rate > 0.0 ? rate : 48000.0;
    display->setFrame(smoothed, peakHold, safeRate, analyzer.fftSize());
}
