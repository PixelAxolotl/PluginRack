#pragma once

#include <JuceHeader.h>

#include <functional>
#include <vector>

#include <pluginrack/SpectrumTap.h>

// Floating spectrum analyzer for one bus or output. It reads the strip's
// lock-free SpectrumTap (see pluginrack/SpectrumTap.h): the render thread only
// writes a ring while this window has the tap enabled, and the FFT runs here on
// the message thread at 30 Hz. Closing the window turns the tap off again.
class SpectrumWindow final : public juce::DocumentWindow, private juce::Timer {
public:
    SpectrumWindow(const juce::String& title, pluginrack::SpectrumTap& tapToRead,
                   std::function<double()> sampleRateProvider);
    ~SpectrumWindow() override;

    void closeButtonPressed() override;
    std::function<void()> onClose;

private:
    class Display;

    void timerCallback() override;

    pluginrack::SpectrumTap& tap;
    std::function<double()> sampleRate;
    // Default FFT takes the whole 8192-frame tap ring; the window's global
    // FFT control can switch between 2048, 4096 and 8192 (max = ring size).
    pluginrack::SpectrumAnalyzer analyzer{pluginrack::SpectrumTap::kSize};
    std::vector<float> samples;
    std::vector<float> smoothed;
    std::vector<float> peakHold;
    std::unique_ptr<Display> display;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SpectrumWindow)
};
