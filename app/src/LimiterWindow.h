#pragma once
#include <JuceHeader.h>
#include <pluginrack/LimiterEffect.h>
#include "PresetSelector.h"
#include "ValueEditSlider.h"
#include "Theme.h"
#include "TraceGraphComponent.h"
#include <pluginrack/TraceData.h>

class LimiterWindow final : public juce::DocumentWindow, private juce::Timer {
public:
    using ApplyCallback = std::function<void(const pluginrack::LimiterEffect&, bool bypassChanged)>;
    static constexpr int kWidth = theme::ui::kEffectWindowW;
    static constexpr int kHeight = theme::ui::kEffectWindowH;
    // 30 Hz capture over eight seconds: the graph draws this whole window from
    // the first frame and the trace fills it from the right.
    static constexpr std::size_t kHistorySamples = 240;
    static constexpr int kHistoryTickMs = 33;
    LimiterWindow(const juce::String& title, const pluginrack::LimiterEffect& initialEffect, ApplyCallback apply);
    ~LimiterWindow() override = default;
    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void timerCallback() override;
    void setBypassed(bool b);
    void closeButtonPressed() override { if (onClose) onClose(); }
    std::function<void()> onClose;
    std::function<void(bool postEq, float*, float*, int)> pullAnalyzerTap;
    void setAnalyzerMode(int m);
    const pluginrack::LimiterEffect& getEffect() const { return effect; }
    void setEffect(const pluginrack::LimiterEffect& newEffect); // see effectedit::follow
    float getGrDb() const { return grDb; } float getPeakDb() const { return peakDb; }
private:
    pluginrack::LimiterEffect effect;
    ApplyCallback apply;
    juce::Component content;
    TraceGraphComponent graph;
    juce::TextButton enableButton{"Enable"};
    juce::Label modeLabel{"LIMITER", "LIMITER"};
    PresetSelector presetSelector;
    ValueEditSlider inputGain, ceiling, lookahead, release;
    juce::Label inputGainLabel{"", "Input Gain"}, ceilingLabel{"", "Ceiling"},
               lookaheadLabel{"", "Lookahead"}, releaseLabel{"", "Release"};
    std::array<float, 2048> preTapL{};
    std::array<float, 2048> preTapR{};
    std::array<float, 2048> postTapL{};
    std::array<float, 2048> postTapR{};
    pluginrack::LevelHistory levelHistory{240};
    std::vector<float> historyInput;
    std::vector<float> historyReduction;
    std::vector<float> historyOutput;
    // Reused by timerCallback: the three trace vectors keep their capacity, so
    // a 30 Hz tick no longer builds a temporary TimeTraceData (three vectors).
    TimeTraceData timeTrace;
    void syncControls();
    float grDb = 0.0f, peakDb = -60.0f;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(LimiterWindow)
};
