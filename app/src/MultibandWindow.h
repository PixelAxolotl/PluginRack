#pragma once

#include "AnalyzerConfig.h"

#include <JuceHeader.h>
#include <pluginrack/MultibandEffect.h>
#include "ValueEditSlider.h"
#include "MultibandCurveComponent.h"
#include "MiniButton.h"
#include "PresetSelector.h"
#include "Theme.h"
#include "TraceGraphComponent.h"

class MultibandWindow final : public juce::DocumentWindow, private juce::Timer {
public:
    using ApplyCallback = std::function<void(const pluginrack::MultibandEffect&, bool bypassChanged)>;
    static constexpr int kWidth = theme::ui::kEffectWindowW;
    static constexpr int kHeight = theme::ui::kEffectWindowH;
    MultibandWindow(const juce::String& title,
                    const pluginrack::MultibandEffect& initialEffect,
                    ApplyCallback apply,
                    float initialRtaOffsetDb = 0.0f,
                    int initialWeighting = 0,
                    double sampleRateHz = 48000.0);
    ~MultibandWindow() override = default;
    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void timerCallback() override;
    void setBypassed(bool bypassed);
    void closeButtonPressed() override { if (onClose) onClose(); }
    std::function<void()> onClose;
    // post picks the engine ring: false is the pre-effect ring (the effect's
    // own input), true the post-effect ring (its output). The tap runs in a
    // non-off mode whenever this window is open, which keeps both rings
    // current, so either value can be requested on any tick.
    std::function<void(bool post, float*, float*, int)> pullAnalyzerTap;
    std::function<void(float offsetDb)> applySpectrumOffset;
    std::function<void(int weighting)> applyWeighting;
    void setAnalyzerMode(int mode);
    const pluginrack::MultibandEffect& getEffect() const { return effect; }
    void setEffect(const pluginrack::MultibandEffect& newEffect); // see effectedit::follow
    const std::vector<float>& getTapL() const { return tapL; }
    const std::vector<float>& getTapR() const { return tapR; }

private:
    void syncControls();
    void setRtaOffsetDb(float offsetDb);
    void setWeightingIndex(int index);
    pluginrack::MultibandEffect effect;
    ApplyCallback apply;
    juce::Component content;
    MultibandCurveComponent curve;
    juce::TextButton enableButton{"Enable"};
    juce::Label modeLabel{"MULTIBAND", "MULTIBAND"};
    PresetSelector presetSelector;
    juce::Label bandLabel{"", "Band"};
    ValueEditSlider freq, q, threshold, range, attack, release, hold;
    ValueEditSlider inputGain, outputGain, mix, lookahead;
    juce::Label freqLabel{"", "Freq"}, qLabel{"", "Q"},
               thresholdLabel{"", "Threshold"}, rangeLabel{"", "Range"},
               attackLabel{"", "Attack"}, releaseLabel{"", "Release"}, holdLabel{"", "Hold"};
    juce::Label inputGainLabel{"", "Input"}, outputGainLabel{"", "Output"},
               mixLabel{"", "Dry/Wet"}, lookaheadLabel{"", "Lookahead"};
    juce::TextButton soloButton{"Solo"};
    juce::TextButton muteButton{"Mute"};
    juce::TextButton addBandButton{"+ Band"};
    juce::TextButton removeBandButton{"- Band"};
    juce::TextButton autoMakeupButton{"Auto Makeup"};
    juce::Label analyzerLabel{"", "Analyzer"};
    juce::Label rtaOffsetLabel{"", "0"};
    MiniButton rtaMinusButton{"-"};
    MiniButton rtaPlusButton{"+"};
    MiniButton weightingZ{"Z"};
    MiniButton weightingA{"A"};
    MiniButton weightingC{"C"};
    std::array<MiniButton*, 3> weightingButtons{&weightingZ, &weightingA, &weightingC};
    int weightingIndex = -1;
    SpectrumWeighting weighting = SpectrumWeighting::Z;
    float rtaOffsetDb = 0.0f;
    float spectrumOffsetDb = kTraceRtaDefaultOffsetDb;
    double sampleRateHz = 48000.0;
    int selectedBand = 0;
    static constexpr int kAnalyzerFftSize = analyzer::kFftSize;
    std::vector<float> tapL;
    std::vector<float> tapR;
    std::unique_ptr<juce::dsp::FFT> analyzerFft;
    std::vector<float> hannCoeffs;
    std::vector<float> fftScratch;
    std::vector<float> spectrumDb;
    std::vector<float> spectrumAvg;
    std::vector<float> gainReductionDb;
    // Smoothed per-band hold countdown (ms) so the amber curve follows the
    // same attack/release/hold the audio does.
    std::vector<float> displayHoldMs;
    double lastTimerSeconds = 0.0;
    void selectBand(int i);
    void syncPresetLabel();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MultibandWindow)
};
