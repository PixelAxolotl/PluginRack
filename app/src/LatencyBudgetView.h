#pragma once

#include <JuceHeader.h>

#include "AudioEngine.h"
#include "DeviceBackend.h"
#include "Theme.h"

// The per-stage latency budget. The single round-trip figure answers "how
// slow", never "where": this splits it into the terms the app chooses (read
// delay, clock FIFO) and the ones the driver reports, then shows what the
// model cannot explain. Drawn as one component so the rows stay aligned and
// the Settings layout only has to reserve a block of height.
class LatencyBudgetView final : public juce::Component {
public:
    void setReport(const AudioEngine::LatencyReport& report) {
        if (sameDisplayedReport(report_, report)) return;
        report_ = report;
        repaint();
    }

    static int preferredHeight() { return kRowH * kRows; }

    void paint(juce::Graphics& g) override {
        if (!report_.valid) return;

        const double blockPeriodMs = report_.sampleRate > 0.0 && report_.outputBufferSize > 0
                                         ? report_.outputBufferSize / report_.sampleRate * 1000.0
                                         : 0.0;
        // Anything beyond one device block of prediction error means a stage is
        // hiding buffering the report cannot see, so it earns a warning colour
        // rather than being silently absorbed into the total.
        const bool unexpectedIsLarge =
            report_.measuredValid && blockPeriodMs > 0.0
            && std::abs(report_.unexpectedMs) > blockPeriodMs;

        int row = 0;
        // A stripe behind every other row, matching the alternating rhythm of
        // the table below: labels sit at the left edge and values at the right,
        // so without it the eye loses which number belongs to which stage.
        const auto shadeRow = [&](int index) {
            if (index % 2 == 0) return;
            g.setColour(theme::text().withAlpha(0.045f));
            g.fillRect(0, index * kRowH, getWidth(), kRowH);
        };
        const auto drawRow = [&](const juce::String& label, const juce::String& detail,
                                 const juce::String& value, juce::Colour valueColour,
                                 bool bold) {
            auto bounds = juce::Rectangle<int>(0, row * kRowH, getWidth(), kRowH);
            shadeRow(row);
            g.setColour(bold ? theme::text() : theme::dim());
            g.setFont(bold ? theme::ui::bodyBoldFont() : theme::ui::captionFont());
            g.drawText(label, bounds.reduced(kPadX, 0), juce::Justification::centredLeft, true);
            if (detail.isNotEmpty()) {
                const int labelWidth = juce::GlyphArrangement::getStringWidthInt(g.getCurrentFont(), label);
                g.setColour(theme::dim());
                g.drawText(detail, bounds.withTrimmedLeft(labelWidth + 8 + kPadX),
                           juce::Justification::centredLeft, true);
            }
            g.setColour(valueColour);
            g.setFont(bold ? theme::ui::numberBoldFont() : theme::ui::numberFont());
            g.drawText(value, bounds.reduced(kPadX, 0), juce::Justification::centredRight, false);
            ++row;
        };

        const auto ms = [](double value) {
            return juce::String(value, value < 10.0 ? 2 : 1) + " ms";
        };
        const auto frames = [](int value) { return juce::String(value) + " smp"; };

        // Whose number is the buffer? "Auto" means the driver picked it, so a
        // large size is a driver fact, not something the app chose.
        const juce::String bufferOrigin =
            report_.requestedOutputBufferSize > 0
                ? "asked " + frames(report_.requestedOutputBufferSize)
                : juce::String("driver default");
        const juce::String backend = deviceBackendTag(report_.clockDeviceType);
        const juce::String clockName = report_.clockDeviceType.isNotEmpty()
                                           ? backend
                                           : juce::String("Clock");

        // The clock line is a caption for the table, not a stage: it has no
        // timing of its own, so it stays outside the striped rows and the six
        // stage rows below it each pair with exactly one value.
        {
            auto bounds = juce::Rectangle<int>(0, row * kRowH, getWidth(), kRowH);
            g.setColour(deviceBackendIsAsio(report_.clockDeviceType) ? theme::green() : theme::dim());
            g.setFont(theme::ui::captionFont());
            g.drawText(clockName + "  buffer " + bufferOrigin + "  -  "
                           + juce::String(juce::roundToInt(report_.sampleRate)) + " Hz",
                       bounds.reduced(kPadX, 0), juce::Justification::centredLeft, true);
            g.setColour(theme::line());
            g.drawText("stage time", bounds.reduced(kPadX, 0),
                       juce::Justification::centredRight, true);
            ++row;
        }

        drawRow("Input device", "driver", ms(report_.inputDeviceLatencyMs), theme::text(), false);
        drawRow("Input buffer", frames(report_.inputReadDelayFrames) + " read delay",
                ms(report_.inputFifoDelayMs), theme::text(), false);
        drawRow(report_.maxInsertName.isNotEmpty() && report_.maxInsertMs > 0.0
                    ? "Plugin chain"
                    : "Plugins",
                report_.maxInsertMs > 0.0
                    ? "slowest: " + report_.maxInsertName + " " + ms(report_.maxInsertMs)
                    : juce::String(),
                ms(report_.pluginMs), report_.pluginMs > 20.0 ? theme::amber() : theme::text(), false);
        drawRow("Clock FIFO", report_.clockTargetFillFrames > 0
                                  ? frames(report_.clockFillFrames) + " of "
                                        + frames(report_.clockTargetFillFrames)
                                  : juce::String(),
                ms(report_.fifoMs), theme::text(), false);
        drawRow("Output device", "driver", ms(report_.outputDeviceLatencyMs), theme::text(), false);
        drawRow("Output buffer",
                report_.requestedOutputBufferSize > 0 ? "requested" : "driver default",
                frames(report_.outputBufferSize) + " / " + ms(report_.outputBufferMs),
                theme::text(), false);

        // A gap and a rule separate the stages from the summary, so the two
        // kinds of row never read as one continuous list.
        auto divider = juce::Rectangle<int>(kPadX, row * kRowH + kRowH / 2, getWidth() - kPadX * 2, 1);
        g.setColour(theme::border().withAlpha(0.5f));
        g.fillRect(divider);
        ++row;

        drawRow("Predicted", juce::String(), ms(report_.totalMs), theme::text(), true);
        drawRow("Measured", report_.measuredValid ? juce::String()
                                                  : (report_.measureFailed ? "no return" : "not run"),
                report_.measuredValid ? ms(report_.measuredMs) : juce::String("-"),
                report_.measuredValid ? theme::green() : theme::dim(), true);
        drawRow("Unexplained", "measured minus predicted",
                report_.measuredValid ? ms(report_.unexpectedMs) : juce::String("-"),
                unexpectedIsLarge ? theme::amber() : theme::dim(), false);

        // The read delay exists because capture and playback are bridged. Say
        // so where the number is, and say what removes it.
        if (report_.separateClocks && report_.inputReadDelayFrames > 0) {
            auto hint = juce::Rectangle<int>(0, row * kRowH, getWidth(), kRowH * 2)
                            .reduced(kPadX, 2);
            g.setColour(theme::amber().withAlpha(0.85f));
            g.setFont(theme::ui::captionFont());
            g.drawFittedText("Capture and playback are different devices, so the read delay "
                             "bridges two clocks. Put the clock on the input's interface "
                             "(Force ASIO) to remove it.",
                             hint, juce::Justification::topLeft, 2, 0.8f);
        }
    }

private:
    static bool nearMs(double a, double b) noexcept { return std::abs(a - b) < 0.005; }

    static bool sameDisplayedReport(const AudioEngine::LatencyReport& a,
                                    const AudioEngine::LatencyReport& b) {
        if (a.valid != b.valid) return false;
        if (!a.valid) return true;
        return a.outputBufferSize == b.outputBufferSize &&
               a.requestedOutputBufferSize == b.requestedOutputBufferSize &&
               a.inputReadDelayFrames == b.inputReadDelayFrames &&
               a.clockFillFrames == b.clockFillFrames &&
               a.clockTargetFillFrames == b.clockTargetFillFrames &&
               a.measuredValid == b.measuredValid &&
               a.measureFailed == b.measureFailed &&
               a.separateClocks == b.separateClocks &&
               a.clockDeviceType == b.clockDeviceType &&
               a.maxInsertName == b.maxInsertName &&
               nearMs(a.sampleRate, b.sampleRate) &&
               nearMs(a.inputDeviceLatencyMs, b.inputDeviceLatencyMs) &&
               nearMs(a.inputFifoDelayMs, b.inputFifoDelayMs) &&
               nearMs(a.maxInsertMs, b.maxInsertMs) &&
               nearMs(a.pluginMs, b.pluginMs) &&
               nearMs(a.fifoMs, b.fifoMs) &&
               nearMs(a.outputDeviceLatencyMs, b.outputDeviceLatencyMs) &&
               nearMs(a.outputBufferMs, b.outputBufferMs) &&
               nearMs(a.totalMs, b.totalMs) &&
               nearMs(a.measuredMs, b.measuredMs) &&
               nearMs(a.unexpectedMs, b.unexpectedMs);
    }

    static constexpr int kRowH = 15;
    // Text inset only; the stripe runs the full width so it reads as a band.
    static constexpr int kPadX = 2;
    // Clock caption + 6 stage rows + divider + 3 summary rows + the two-line
    // clock-bridge hint (drawn at row 11 spanning kRowH*2) = 13 rows = 195 px,
    // so both hint lines render unclipped.
    static constexpr int kRows = 13;
    AudioEngine::LatencyReport report_{};
};
