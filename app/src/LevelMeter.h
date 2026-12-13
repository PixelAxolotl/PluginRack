#pragma once

#include <JuceHeader.h>

#include <array>
#include <atomic>

class MeterTicker;

// Stereo level meter for a strip's fader column. The solid bar is RMS, the
// tinted block above it is peak, and the held peak is a thin line that resets
// every interval. Bars start and end on the fader's travel, so a height reads
// against the same dB on the fader beside it; the space above the travel holds
// the Peak/RMS readouts.
//
// The meter owns no clock of its own: it registers with the view's MeterTicker
// and is refreshed from that single 30 Hz beat.
class LevelMeter final : public juce::Component,
                         public juce::SettableTooltipClient {
public:
    LevelMeter(MeterTicker& ticker,
               juce::Slider& faderToFollow,
               juce::Atomic<float>& leftPeakSource,
               juce::Atomic<float>& rightPeakSource,
               juce::Atomic<float>& leftRmsSource,
               juce::Atomic<float>& rightRmsSource,
               juce::Atomic<float>* loudnessSource = nullptr);
    ~LevelMeter() override;

    // Called by MeterTicker on the message thread.
    void tick();

    void paint(juce::Graphics& g) override;
    void visibilityChanged() override;
    void setStereo(bool stereo);

    static constexpr float kMinDb = -60.0f;
    static constexpr float kMaxDb = 12.0f;

    // Width the strip layouts reserve for a meter: two bars, the dB scale and
    // the Peak/RMS readouts all fit in it.
    static constexpr int kPreferredWidth = 44;

    // Peak-hold intervals offered by the Settings page picker.
    inline static constexpr std::array<int, 5> kPeakHoldChoices{100, 250, 500, 750, 1000};

    // Shared by every meter; the Settings picker sets it for the session.
    static int peakHoldMs();
    static void setPeakHoldMs(int ms);
    // Text for one interval in the Settings picker ("250 ms", "1 s").
    static juce::String peakHoldLabel(int ms);

    // Which level the second readout row shows. Loudness falls back to RMS on
    // meters without a loudness source (output and bus strips).
    enum class Readout { Rms = 0, Lufs = 1 };
    static Readout readoutMode() { return static_cast<Readout>(readoutModeValue.load()); }
    static void setReadoutMode(Readout mode) { readoutModeValue.store(static_cast<int>(mode)); }

private:
    // Readouts print one decimal place, so a meter bounces through a handful
    // of strings: keep the last glyph run and its natural bounds, keyed by the
    // formatted text, instead of laying the text out on every frame.
    struct ValueGlyphs {
        juce::String text;
        juce::GlyphArrangement glyphs;
        juce::Rectangle<float> bounds;
    };

    static void refreshValueGlyphs(ValueGlyphs& cache, const juce::String& text);

    // The vertical extent a fader's value travels through, in the fader's
    // parent coordinates. A slider maps its value across this whole region;
    // the track it paints is inset from it, so the meter has to use the
    // region, not the painted track, to line up with the handle.
    static juce::Rectangle<int> faderValueBounds(juce::Slider& fader);

    juce::Slider& fader;
    MeterTicker& ticker;
    juce::Atomic<float>& leftPeakSource;
    juce::Atomic<float>& rightPeakSource;
    juce::Atomic<float>& leftRmsSource;
    juce::Atomic<float>& rightRmsSource;
    // Null on strips without a loudness feed: the LUFS row is then not drawn.
    juce::Atomic<float>* loudnessSource = nullptr;

    float displayedPeakL = 0.0f;
    float displayedPeakR = 0.0f;
    float displayedRmsL = 0.0f;
    float displayedRmsR = 0.0f;
    float displayedLoudness = -70.0f;
    float heldPeakL = 0.0f;
    float heldPeakR = 0.0f;
    juce::uint32 holdStartL = 0;
    juce::uint32 holdStartR = 0;
    bool stereo = true;

    // Paint cache for the numeric readouts (see ValueGlyphs above).
    ValueGlyphs peakGlyphs;
    ValueGlyphs rmsGlyphs;
    ValueGlyphs lufsGlyphs;

    inline static std::atomic<int> peakHoldMsValue{500};
    inline static std::atomic<int> readoutModeValue{0};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(LevelMeter)
};
