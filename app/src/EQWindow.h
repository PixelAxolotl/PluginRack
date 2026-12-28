#pragma once

#include "AnalyzerConfig.h"

#include <JuceHeader.h>

#include <juce_dsp/juce_dsp.h>

#include <array>
#include <functional>
#include <memory>
#include <vector>

#include <pluginrack/EqEngine.h>

#include "EQCurveComponent.h"
#include "MiniButton.h"
#include "Theme.h"
#include "PresetSelector.h"
#include "ValueEditSlider.h"

// Task-4 shell button: stock TextButton face with a flag-driven DESIGN.md 1px
// accent-cyan ring (MiniButton/DeviceControl convention). The ring paints on
// top of the face so an amber-active face keeps precedence while open.
class EqButton final : public juce::TextButton {
public:
    explicit EqButton(const juce::String& text) : juce::TextButton(text) {}

    // Right-click hook: strips use it to open the editor while left-click
    // toggles the EQ on/off. Right presses are swallowed here so they never
    // enter the button-press state (which would also fire onClick on release).
    std::function<void()> onRightClick;

    void mouseDown(const juce::MouseEvent& e) override {
        if (e.mods.isRightButtonDown() && onRightClick) {
            onRightClick();
            return;
        }
        juce::TextButton::mouseDown(e);
    }

    void setRingVisible(bool visible) {
        if (ringVisible == visible) return;
        ringVisible = visible;
        repaint();
    }

    void paint(juce::Graphics& g) override {
        juce::TextButton::paint(g);
        if (ringVisible) {
            g.setColour(theme::cyan());
            g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(1.5f), 3.0f, 1.0f);
        }
    }

private:
    bool ringVisible = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(EqButton)
};

// Floating Pro-Q-style EQ editor (Task 4 shell, Task 5 editor, Task 6
// analyzer). Single instance per strip: the owner strip creates it in
// openEqWindow() and destroys it in closeEqWindow(). Close-button handling
// mirrors PluginHost's PluginWindow: the delete is deferred through
// SafePointer + callAsync so the button can finish dispatching first, and the
// owner may be gone by the time it arrives.
//
// The window owns no engine reference: initialBands is a snapshot taken at
// open time (same semantics as the title), and every edit funnels through
// applyBands, which the owner wires to setChannelEq/setOutputEq.
// The Delay knob is per-EQ, not per-band: it routes through applyDelayMs to
// the owner's setChannelEqDelay/setOutputEqDelay (0..1000 ms).
// sampleRateHz is the owner's live device rate at open, injected into the
// curve's magnitude maths so the drawn response matches the engine's.
//
// The analyzer (Task 6) runs on a UI-thread timer: it pulls the newest
// kAnalyzerFftSize frames through the owner-wired pullAnalyzerTap (a copy of
// the engine's preallocated tap ring - no audio-thread math), Hann-weights
// the mono mixdown, runs the window's one FFT instance, and hands the bin
// magnitudes to the curve's grey fill. Off stops the timer and clears the
// fill. If sustained ticks outrun the 60 fps budget the timer drops to 30
// fps once (spec: overload slows the analyzer, never the audio).
class EQWindow final : public juce::DocumentWindow, private juce::Timer {
public:
    static constexpr int kWidth = theme::ui::kEffectWindowW;
    static constexpr int kHeight = theme::ui::kEffectWindowH;

    // Analyzer mode codes: the setAnalyzerTapMode callback forwards these to
    // AudioEngine::AnalyzerTap::setMode (kOff/kPost mirror).
    static constexpr int kAnalyzerOff = 0;
    static constexpr int kAnalyzerPost = 2;
    static constexpr int kAnalyzerFftSize = analyzer::kFftSize;

    EQWindow(const juce::String& title,
             const std::vector<pluginrack::EqBand>& initialBands,
             std::function<void(const std::vector<pluginrack::EqBand>&)> applyBands,
             double sampleRateHz,
             bool embedded = false,
             // Saved RTA display offset in dB; 0 means the default view.
             float initialRtaOffsetDb = 0.0f,
             // Saved analyzer weighting: 0 = Z, 1 = A, 2 = C.
             int initialWeighting = 0);
    ~EQWindow() override;

    // Owner wiring (assign after construction, same pattern as onCloseRequest):
    // pull copies the newest kAnalyzerFftSize frames of the tapped side
    // (postEq selects the ring render() wrote around the EQ call) into
    // destL/destR of that capacity; setAnalyzerTapMode gates the ring write.
    std::function<void(bool postEq, float* destL, float* destR)> pullAnalyzerTap;
    std::function<void(int mode)> setAnalyzerTapMode;

    // Delay knob wiring: the owner seeds the current value with setDelayMs()
    // and persists edits through applyDelayMs (0..EqEngine::kMaxDelayMs).
    std::function<void(float delayMs)> applyDelayMs;
    void setDelayMs(float delayMs);

    // Phase-flip wiring: the owner seeds with setPhaseFlip() and persists
    // edits through applyPhaseFlip, same contract as the delay knob.
    std::function<void(bool flipped)> applyPhaseFlip;
    void setPhaseFlip(bool flipped);

    // Whole-EQ enable wiring: the owner seeds the current state with
    // setEqEnabled() (from the strip's eqBypassed) and persists clicks
    // through applyEnabled, same contract as the delay knob.
    std::function<void(bool enabled)> applyEnabled;
    void setEqEnabled(bool enabled);
    // All of the above and the bands, as the strip holds them now; see
    // effectedit::follow.
    void showStrip(const std::vector<pluginrack::EqBand>& bands, float delayMs, bool flipped, bool enabled);

    // RTA display offset wiring: each +/- step calls this with the new offset,
    // in the same units the label shows (0 == the default view). The owner
    // stores it, so the analyzer looks the same in every EQ surface.
    std::function<void(float offsetDb)> applySpectrumOffset;
    // Analyzer weighting picker (Z/A/C), same persistence contract: the index
    // is the saved scene value.
    std::function<void(int weighting)> applyWeighting;

    // Switches between kAnalyzerOff and kAnalyzerPost; button clicks route through it.
    void setAnalyzerMode(int mode);

    void closeButtonPressed() override;
    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;

    std::function<void()> onCloseRequest;

private:
    void timerCallback() override;
    void applyFromControls();
    void applyDelayFromControl();
    void markPresetCustom();
    void syncControls();

    EQCurveComponent curve;
    juce::Label titleLabel{"EQ", "EQ"};
    juce::TextButton enableButton{"Enable"};
    PresetSelector presetSelector; // Factory and user presets; same header slot as other windows
    std::function<void(const std::vector<pluginrack::EqBand>&)> applyBands;
    bool embedded = false;

    MiniButton bypassButton{"Bypass"};
    MiniButton soloButton{"Solo"};
    MiniButton flipButton{"FLIP"};        // whole-EQ polarity flip
    // Selected point's mode: bell ("BAND") or shelf ("SHELF"). The two filter
    // points are driven by the HPF/LPF switches instead, so this one disables
    // itself while either of them is selected.
    MiniButton bandTypeButton{"BAND"};
    MiniButton hpfButton{"HPF"};
    MiniButton lpfButton{"LPF"};
    // Highest band index: the fixed point the LPF switch drives (index 0 is
    // the HPF point).
    static constexpr int kLowPassBandIndex = 6;
    void toggleBandType();
    void toggleFilterBand(int index);
    void commitBands(std::vector<pluginrack::EqBand> bands);
    juce::Label stereoTag{"", "Stereo"};  // visual only in v1 (plan, Task 5)
    juce::Label freqLabel{"", "Freq"};
    juce::Label gainLabel{"", "Gain"};
    juce::Label qLabel{"", "Q"};
    juce::Label delayLabel{"", "Delay"};
    // HP/LP steepness for the selected point: 12, 24 or 48 dB/oct. Bells and
    // shelves ignore it, like the gain/Q knobs a filter point ignores.
    juce::Label slopeLabel{"", "Slope"};
    juce::ComboBox slopeCombo;
    ValueEditSlider freqKnob;
    ValueEditSlider gainKnob;
    ValueEditSlider qKnob;
    ValueEditSlider delayKnob;

    // Analyzer state, all sized once at construction (message thread): one
    // FFT instance per open window (spec), reused every tick.
    MiniButton rtaMinusButton{"-"};
    MiniButton rtaPlusButton{"+"};
    juce::Label analyzerLabel{"", "Analyzer"};
    juce::Label rtaOffsetLabel{"", "+12"};
    // Three toggle buttons acting as a radio group: one weighting at a time,
    // Z (flat) by default.
    MiniButton weightingZ{"Z"};
    MiniButton weightingA{"A"};
    MiniButton weightingC{"C"};
    std::array<MiniButton*, 3> weightingButtons{&weightingZ, &weightingA, &weightingC};
    // -1 until the constructor seeds it, so the first call always applies.
    int weightingIndex = -1;
    void setWeightingIndex(int index);
    static constexpr float kRtaOffsetMinDb = -60.0f;
    static constexpr float kRtaOffsetMaxDb = 60.0f;
    static constexpr float kRtaOffsetStepDb = 3.0f;
    // Saved offset (0 == default view); the curve is drawn with this plus
    // EQCurveComponent::kDefaultSpectrumOffsetDb.
    float rtaOffsetDb = 0.0f;
    void setRtaOffsetDb(float offsetDb);
    int analyzerMode = kAnalyzerOff;
    bool reducedToFps30 = false;
    int slowTicks = 0;
    std::unique_ptr<juce::dsp::FFT> analyzerFft;
    std::vector<float> hannCoeffs;  // cyclic Hann over the ring window
    std::vector<float> fftScratch;  // 2N floats: N real inputs + engine workspace
    std::vector<float> tapL;
    std::vector<float> tapR;
    std::vector<float> spectrumDb;  // FFT bins 0..N/2, dBFS
    // Smoothed copy of spectrumDb (fast attack, slow release per bin) so
    // music/noise reads as a steady Pro-Q-style trace instead of flicker.
    // Same size as spectrumDb, UI thread only, allocated at construction.
    std::vector<float> spectrumAvg;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(EQWindow)
};
