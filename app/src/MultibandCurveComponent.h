#pragma once

#include <JuceHeader.h>

#include <functional>
#include <vector>

#include <pluginrack/MultibandEffect.h>
#include <pluginrack/TraceData.h>

#include "TraceGraphComponent.h"

class MultibandCurveComponent final : public juce::Component {
public:
    static constexpr double kMinFreqHz = 20.0;
    static constexpr double kMaxFreqHz = 20000.0;

    MultibandCurveComponent();

    void setEffect(const pluginrack::MultibandEffect& newEffect);
    const pluginrack::MultibandEffect& getEffect() const { return effect; }

    void setSpectrum(const float* magnitudeDb, int numBins, double sampleRateHz = 48000.0);
    void setSpectrumOffsetDb(float offsetDb);
    float getSpectrumOffsetDb() const { return spectrumOffsetDb; }
    void setSpectrumWeighting(SpectrumWeighting newWeighting);
    void setGainReduction(const std::vector<float>& reductionsDb);
    void setSelectedBand(int index);
    int getSelectedBand() const { return selectedBand; }

    std::function<void(const pluginrack::MultibandEffect&)> onEffectChanged;
    std::function<void()> onBandSelected;

    void paint(juce::Graphics& g) override;
    void mouseDown(const juce::MouseEvent& e) override;
    void mouseDrag(const juce::MouseEvent& e) override;
    void mouseUp(const juce::MouseEvent& e) override;
    void mouseMove(const juce::MouseEvent& e) override;
    // Wheel over a node changes the band's Q (narrower/wider bell).
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override;
    // Double-clicking a node resets that band to its defaults, keeping the
    // frequency so the node does not jump under the pointer.
    void mouseDoubleClick(const juce::MouseEvent& e) override;

    static void normaliseEffect(pluginrack::MultibandEffect& value);
    static float compressionGainDb(float inputDb, const pluginrack::MultibandBand& band,
                                   float inputGainDb = 0.0f);
    // The per-band node colour; the mini preview uses it so its dots match.
    static juce::Colour bandColour(std::size_t index);
    // Per-band reduction estimate from a stereo tap, mirroring the render
    // path's band-pass peak detector (the same maths the editor's timer runs).
    // Writes one signed dB change per band into out; the mini preview uses it
    // so it cannot disagree with the editor over which bands are engaged.
    static void estimateBandReductions(const pluginrack::MultibandEffect& effect,
                                       const float* left, const float* right, int numSamples,
                                       double sampleRateHz, std::vector<float>& out);

private:
    enum class DragMode { None, Node };

    float hzToX(double hz, juce::Rectangle<float> graph) const;
    double xToHz(float x, juce::Rectangle<float> graph) const;
    float yToDb(float y, juce::Rectangle<float> graph) const;
    float dbToY(float db, juce::Rectangle<float> graph) const;
    int bandAtX(float x, juce::Rectangle<float> graph) const;
    int nodeAt(juce::Point<float> position, juce::Rectangle<float> graph) const;
    void selectBandForDrag(int index);
    void notifyEffectChanged();

    pluginrack::MultibandEffect effect = pluginrack::makeDefaultMultibandEffect();
    std::vector<float> spectrumDb;
    float spectrumOffsetDb = kTraceRtaDefaultOffsetDb;
    SpectrumWeighting spectrumWeighting = SpectrumWeighting::Z;
    double spectrumSampleRateHz = 48000.0;
    std::vector<float> reductionsDb;
    int selectedBand = 0;
    DragMode dragMode = DragMode::None;
    int dragIndex = -1;
    DragMode hoverMode = DragMode::None;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MultibandCurveComponent)
};
