#pragma once

#include <JuceHeader.h>

#include <functional>
#include <vector>

#include <pluginrack/DspMath.h>
#include <pluginrack/EqEngine.h>

#include "TraceGraphComponent.h"

// Pro-Q-style curve editor (Task 5) for the fixed seven-band EQ. Paints a
// log-frequency grid (20 Hz - 20 kHz, +/-15 dB), one draggable node per band
// in its band colour, and the combined magnitude response in yellow computed
// through core's pluginrack::dsp biquad builders — the exact maths EqEngine
// applies, so the curve can never diverge from the audio (the active-band
// rule mirrors EqEngine::rebuild).
// The component owns the band state; EQWindow pushes edits through setBands
// and persists them through onBandsChanged.
class EQCurveComponent final : public juce::Component {
public:
    static constexpr double kMinFreqHz = 20.0;      // X axis range (UI binding)
    static constexpr double kMaxFreqHz = 20000.0;
    static constexpr float kMinDisplayDb = -60.0f;
    static constexpr float kMaxDisplayDb = 12.0f;
    static constexpr double kMaxGainDb = 12.0;
    static constexpr double kMinQ = 0.1;            // matches SceneValidator
    static constexpr double kMaxQ = 20.0;

    EQCurveComponent();

    // Shared with the Multiband/De-esser RTA (kTraceRtaDefaultOffsetDb):
    // a single default so all three frequency graphs lift identically.
    static constexpr float kDefaultSpectrumOffsetDb = kTraceRtaDefaultOffsetDb;

    // Analyzer weighting (IEC 61672), display only: it shapes the spectrum the
    // way a sound level meter would, and never touches the EQ response.
    using Weighting = SpectrumWeighting;
    void setWeighting(Weighting newWeighting);
    Weighting getWeighting() const { return weighting; }
    // Index order matches the RTA menu and the saved scene value.
    static Weighting weightingFromIndex(int index) {
        return ::weightingFromIndex(index);
    }

    void setBands(const std::vector<pluginrack::EqBand>& newBands);
    const std::vector<pluginrack::EqBand>& getBands() const { return bands; }

    // Reference rate for the biquad magnitude maths. EQWindow injects the
    // engine's live device rate at open; 48000 is only the pre-injection
    // fallback. Non-positive rates are ignored.
    void setSampleRateHz(double rateHz);
    double getSampleRateHz() const { return sampleRateHz; }

    int getSelectedBand() const { return selectedBand; }
    void setSelectedBand(int index);

    // Combined magnitude in dB that the yellow curve would show at hz, given
    // the current bands and the reference rate: exactly the maths paint()
    // draws, exposed for verification (sine-vs-curve checks).
    double magnitudeDbAt(double hz) const;

    // Live analyzer spectrum behind the curve (Task 6). magnitudeDb holds one
    // FFT-bin magnitude in dBFS, bin i covering i * nyquist / (numBins - 1)
    // Hz at the reference rate; nullptr/0 clears it (analyzer off). UI thread
    // only, like the rest of the component.
    void setSpectrum(const float* magnitudeDb, int numBins);

    // RTA display offset in dB, added to every analyzer bin before it is
    // mapped to Y (UI thread only). Lets the user lift quiet program
    // material into the +/-15 dB view or push hot signals down; the EQ
    // curves themselves are unaffected.
    void setSpectrumOffsetDb(float offsetDb);
    float getSpectrumOffsetDb() const { return spectrumOffsetDb; }

    // Fires after any user edit (node drag) so EQWindow can push the bands
    // to the audio engine and refresh the owning strip's EQ button.
    std::function<void()> onBandsChanged;
    // Fires when a click picks a different node: selection alone is not a
    // band change, but the window must re-sync its knobs to the new band.
    std::function<void()> onBandSelected;

    void paint(juce::Graphics& g) override;
    void resized() override;
    void mouseDown(const juce::MouseEvent& e) override;
    // Double-clicking a node restores that point to its factory setting (type,
    // frequency, gain, Q and enabled/solo state) and pushes it to the engine.
    void mouseDoubleClick(const juce::MouseEvent& e) override;
    void mouseDrag(const juce::MouseEvent& e) override;
    // Wheel over a node: Q for bells/shelves, slope for the high/low cuts.
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& wheel) override;
    void mouseUp(const juce::MouseEvent&) override { dragBand = -1; }

private:
    // Node colour by filter kind: shelves blue, bells green. The two filter
    // points keep their own hues so a low/high cut still reads as a cut.
    static juce::Colour bandColour(const pluginrack::EqBand& band);
    // Index of the node under position, or -1 when the click misses them all.
    int bandIndexAt(juce::Point<float> position) const;
    static juce::Point<float> nodePosition(const pluginrack::EqBand& band,
                                           int width, int height);
    // Normalised biquad magnitude in dB at hz, mirroring core's coefficient
    // maths. sampleRateHz is the UI's reference rate (device rate at build).
    static double bandShapeDb(const pluginrack::EqBand& band,
                              double sampleRateHz, double hz);

    // Cached curve geometry (Task: 30-60 Hz repaints must not re-run the biquad
    // maths per x-pixel). The paths are rebuilt only when a setter that can
    // move them ran: setBands, setSelectedBand, setSampleRateHz, resized, and
    // any direct band edit in mouseDrag/mouseDoubleClick.
    struct CachedBandShape {
        pluginrack::dsp::Biquad coeffs{};
        int stages = 1;           // cascade depth: the response is coeffs^stages
        bool contributes = false; // active band with finite coefficients
    };
    void invalidateCurvePaths() noexcept { curvePathsDirty = true; }
    void rebuildCurvePaths();

    double xToFreq(float x) const;
    float freqToX(double hz) const;
    double yToGain(float y) const;
    float gainToY(double gainDb) const;
    // Y of the analyzer fill at hz: linear interpolation between FFT-bin
    // magnitudes, clamped to the +/-15 dB view (0 when no spectrum is set).
    float spectrumY(double hz) const;

    std::vector<pluginrack::EqBand> bands{pluginrack::defaultEqBands()};
    int selectedBand = 2; // first peak band: a meaningful default selection
    int dragBand = -1;    // band being dragged this gesture, -1 when idle
    // Analyzer magnitudes in dBFS per FFT bin (empty = off). UI thread only,
    // written by EQWindow's timer through setSpectrum, read by paint().
    std::vector<float> spectrumDb;
    // Curve reference rate: the live device rate injected by EQWindow at
    // open (setSampleRateHz). 48000 is the pre-injection fallback matching
    // the engine default; non-positive rates never land here. UI-thread only.
    double sampleRateHz = 48000.0;
    // Added to each analyzer bin in spectrumY before the view clamp, so the
    // RTA fill can be shifted up/down without touching the EQ response.
    // A per-surface value: EQWindow seeds it from the offset saved on the
    // strip and writes changes back through the engine, so every EQ view of
    // that strip draws the same analyzer height.
    float spectrumOffsetDb = 0.0f;
    Weighting weighting = Weighting::Z;

    // Prebuilt curve geometry (see rebuildCurvePaths). Rebuilt lazily in
    // paint() while curvePathsDirty is set, and never touched by the RTA
    // setters (spectrum/offset/weighting), so a 30-60 Hz analyzer repaint
    // costs no biquad maths.
    juce::Path cachedCombinedPath;
    juce::Path cachedCombinedFill;
    juce::Path cachedSelectedPath;
    // One coefficient set per band, refreshed with the paths (not per x-pixel).
    std::vector<CachedBandShape> cachedBandShapes;
    bool curvePathsDirty = true;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(EQCurveComponent)
};
