#include "SpectrumWindow.h"

#include <cmath>

#include "Theme.h"

namespace {
constexpr float kTopDb = 0.0f;
constexpr float kBottomDb = -96.0f;
constexpr double kMinHz = 20.0;
constexpr double kMaxHz = 20000.0;
} // namespace

// The painted trace. It holds a copy of the smoothed dB bins so painting never
// touches the analyzer while it is being refilled.
class SpectrumWindow::Display final : public juce::Component {
public:
    void setBins(const std::vector<float>& newBins, double rate, std::size_t fftSize) {
        bins = newBins;
        sampleRate = rate;
        size = fftSize;
        repaint();
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(theme::bg());
        const auto area = getLocalBounds().toFloat().reduced(6.0f);
        if (area.isEmpty()) return;

        const auto xFor = [&](double hz) {
            const double t = std::log(hz / kMinHz) / std::log(kMaxHz / kMinHz);
            return area.getX() + static_cast<float>(juce::jlimit(0.0, 1.0, t)) * area.getWidth();
        };
        const auto yFor = [&](float db) {
            const float t = (juce::jlimit(kBottomDb, kTopDb, db) - kBottomDb)
                            / (kTopDb - kBottomDb);
            return area.getBottom() - t * area.getHeight();
        };

        g.setColour(theme::line().withAlpha(0.5f));
        for (const double hz : {100.0, 1000.0, 10000.0})
            g.drawVerticalLine(juce::roundToInt(xFor(hz)), area.getY(), area.getBottom());
        for (const float db : {-24.0f, -48.0f, -72.0f})
            g.drawHorizontalLine(juce::roundToInt(yFor(db)), area.getX(), area.getRight());

        if (bins.size() < 4 || size == 0 || sampleRate <= 0.0) return;
        juce::Path path;
        bool started = false;
        for (std::size_t k = 1; k < bins.size(); ++k) {
            const double hz = sampleRate * static_cast<double>(k) / static_cast<double>(size);
            if (hz < kMinHz || hz > kMaxHz) continue;
            const float x = xFor(hz);
            const float y = yFor(bins[k]);
            if (!started) {
                path.startNewSubPath(x, area.getBottom());
                path.lineTo(x, y);
                started = true;
            } else {
                path.lineTo(x, y);
            }
        }
        if (!started) return;
        path.lineTo(path.getCurrentPosition().x, area.getBottom());
        path.closeSubPath();
        g.setColour(theme::cyan().withAlpha(0.25f));
        g.fillPath(path);
        g.setColour(theme::cyan());
        g.strokePath(path, juce::PathStrokeType(1.0f));
    }

private:
    std::vector<float> bins;
    double sampleRate = 48000.0;
    std::size_t size = 0;
};

SpectrumWindow::SpectrumWindow(const juce::String& title, pluginrack::SpectrumTap& tapToRead,
                               std::function<double()> sampleRateProvider)
    : juce::DocumentWindow(title + " - spectrum", theme::bg(),
                           juce::DocumentWindow::closeButton),
      tap(tapToRead),
      sampleRate(std::move(sampleRateProvider)),
      samples(analyzer.fftSize(), 0.0f),
      smoothed(analyzer.binCount(), pluginrack::SpectrumAnalyzer::kFloorDb),
      display(std::make_unique<Display>()) {
    setUsingNativeTitleBar(true);
    setResizable(true, false);
    setContentNonOwned(display.get(), false);
    centreWithSize(520, 280);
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
    tap.snapshot(samples.data(), samples.size());
    analyzer.analyze(samples.data());
    const auto& fresh = analyzer.bins();
    // Fast attack, slow release, so the trace is readable rather than jittery.
    for (std::size_t k = 0; k < smoothed.size(); ++k) {
        const float weight = fresh[k] > smoothed[k] ? 0.6f : 0.12f;
        smoothed[k] += (fresh[k] - smoothed[k]) * weight;
    }
    const double rate = sampleRate ? sampleRate() : 48000.0;
    display->setBins(smoothed, rate > 0.0 ? rate : 48000.0, analyzer.fftSize());
}
