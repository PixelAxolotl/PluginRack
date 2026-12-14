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
    pluginrack::SpectrumAnalyzer analyzer{4096};
    std::vector<float> samples;
    std::vector<float> smoothed;
    std::unique_ptr<Display> display;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SpectrumWindow)
};
