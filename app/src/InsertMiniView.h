#pragma once

#include "AnalyzerConfig.h"

#include <JuceHeader.h>

#include <juce_dsp/juce_dsp.h>

#include <memory>
#include <vector>

#include <pluginrack/DeEsserEffect.h>
#include <pluginrack/DelayEffect.h>
#include <pluginrack/DynamicsEffect.h>
#include <pluginrack/EqEngine.h>
#include <pluginrack/LimiterEffect.h>
#include <pluginrack/SaturationMeter.h>
#include <pluginrack/MultibandEffect.h>
#include <pluginrack/ReverbEffect.h>
#include <pluginrack/SaturationEffect.h>
#include <pluginrack/TraceData.h>

#include "EQCurveComponent.h"
#include "Theme.h"
#include "TraceGraphComponent.h"

// Read-only thumbnail of one rack insert, drawn inside its card: the built-in
// EQ shows its curve plus the live spectrum, Compressor and Gate show their
// transfer curve plus a gain-reduction bar, a VST shows a snapshot of its live
// editor. Nothing here takes input - the center bay stays the only surface
// that edits a plugin.
class InsertMiniView final : public juce::Component {
public:
    static constexpr int kHeight = 120;

    enum class Kind { None, Eq, Dynamics, Multiband, DeEsser, Limiter, Reverb, Delay, Saturation, Vst };

    InsertMiniView();

    void showEq(const std::vector<pluginrack::EqBand>& bands, double sampleRateHz);
    void showDynamics(const pluginrack::DynamicsEffect& effect);
    // The Dynamics card carries both effects of the pair on one graph: the
    // compressor's transfer curve and the gate's.
    void showDynamicsPair(const pluginrack::DynamicsEffect& compressor,
                          const pluginrack::DynamicsEffect& gate);
    void showMultiband(const pluginrack::MultibandEffect& effect, double sampleRateHz);
    void showDeEsser(const pluginrack::DeEsserEffect& effect, double sampleRateHz);
    void showLimiter(const pluginrack::LimiterEffect& effect);
    // Reverb / Delay / Saturation: pictures drawn from the settings alone.
    void showReverb(const pluginrack::ReverbEffect& effect);
    void showDelay(const pluginrack::DelayEffect& effect);
    void showSaturation(const pluginrack::SaturationEffect& effect);
    void showVst();

    Kind getKind() const { return kind; }
    void setMultiband(const pluginrack::MultibandEffect& effect, double sampleRateHz);
    void setDeEsser(const pluginrack::DeEsserEffect& effect, double sampleRateHz);
    void setGainReduction(const std::vector<float>& reductionsDb);
    void setDeEsserGainReduction(float reductionDb);
    // What an empty VST card says: a preview is on its way, or it takes a click.
    void setVstPreviewPending(bool pending);
    void setVstSnapshot(const juce::Image& snapshot);
    void setSpectrum(const float* magnitudesDb, int numBins);
    // Live state, pushed every tick: the panel edits the engine while the card
    // stays on screen, so a thumbnail set once at build time goes stale.
    void setEqBands(const std::vector<pluginrack::EqBand>& bands, double sampleRateHz);
    // Saved RTA display offset (0 == the default view), added to the curve's
    // base offset so the card's analyzer matches the editor's exactly.
    void setSpectrumOffsetDb(float storedDb);
    // Saved analyzer weighting index (0 = Z, 1 = A, 2 = C), the same value the
    // editor uses.
    void setWeighting(int index);
    void setDynamics(const pluginrack::DynamicsEffect& effect);
    void setDynamicsPair(const pluginrack::DynamicsEffect& compressor,
                         const pluginrack::DynamicsEffect& gate);
    // gainDb is the detector's gain (<= 0 dB); the dot and the bar both follow
    // it, so the card reads like the panel it stands for.
    void setLiveGain(float inputDb, float gainDb);
    // Limiter live state: ceiling line plus the GR bar.
    void setLimiter(const pluginrack::LimiterEffect& effect);
    void setLimiterGain(float inputDb, float gainDb);
    void setReverb(const pluginrack::ReverbEffect& effect);
    void setDelay(const pluginrack::DelayEffect& effect);
    // Live dot on the transfer curve; pass <= -90 dB to hide it.
    void setSaturation(const pluginrack::SaturationEffect& effect, const pluginrack::SaturationLevels& levels);

    void resized() override;
    void paint(juce::Graphics& g) override;

private:
    void paintVst(juce::Graphics& g);
    void paintDynamics(juce::Graphics& g);
    void paintMultiband(juce::Graphics& g);
    void paintDeEsser(juce::Graphics& g);
    void paintLimiter(juce::Graphics& g);
    void updateTraceVectors();

    Kind kind = Kind::None;
    std::unique_ptr<EQCurveComponent> eqCurve;
    pluginrack::DynamicsEffect dynamics;
    pluginrack::DynamicsEffect gateEffect;
    pluginrack::MultibandEffect multiband;
    pluginrack::DeEsserEffect deEsser;
    pluginrack::LimiterEffect limiter;
    pluginrack::ReverbEffect reverb;
    pluginrack::DelayEffect delay;
    pluginrack::SaturationEffect saturation;
    pluginrack::SaturationTrail saturationTrail;
    bool hasGate = false;
    juce::Image vstSnapshot;
    bool vstPreviewPending = false;
    float inputDb = -60.0f;
    float gainDb = 0.0f;
    bool hasLive = false;
    float spectrumOffsetDb = 0.0f;
    int weightingIndex = 0;
    std::vector<float> spectrum;
    std::vector<float> reductionsDb;
    std::vector<float> multibandTarget;
    std::vector<float> multibandGainChange;
    std::vector<float> deEsserGainChange;
    float deEsserGainReductionDb = 0.0f;
    double sampleRateHz = 48000.0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(InsertMiniView)
};

// RTA feed for the mini EQ: the same Hann window, normalisation and
// attack/release ballistics as EQWindow's timer, which keeps the canonical
// implementation. Separate so the working EQ editor is not refactored for a
// thumbnail.
class MiniSpectrum {
public:
    static constexpr int kFftSize = analyzer::kFftSize;

    MiniSpectrum();

    // left/right hold kFftSize frames, oldest first.
    void refresh(const float* left, const float* right);
    const float* magnitudes() const { return smoothed.data(); }
    int numBins() const { return static_cast<int>(smoothed.size()); }

private:
    std::unique_ptr<juce::dsp::FFT> fft;
    std::vector<float> hann;
    std::vector<float> scratch;
    std::vector<float> fresh;
    std::vector<float> smoothed;
};

// UI-rate stand-in for a real gain-reduction tap: derives the detector gain
// from the analysed peak with the ballistics DynamicsWindow uses.
struct DynamicsMeterSim {
    float inputDb = -60.0f;
    float gainDb = 0.0f; // <= 0 dB

    void update(const float* left, const float* right, int frames,
                const pluginrack::DynamicsEffect& effect, double timerHz);
};
