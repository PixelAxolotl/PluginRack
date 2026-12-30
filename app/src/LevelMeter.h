#pragma once

#include <JuceHeader.h>

#include <pluginrack/LoudnessStats.h>
#include <pluginrack/StripMetering.h>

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
               juce::Atomic<float>* loudnessSource = nullptr,
               pluginrack::StripMetering* extraMeters = nullptr,
               pluginrack::ProgramLoudness* programLoudness = nullptr);
    ~LevelMeter() override;

    // Called by MeterTicker on the message thread.
    void tick();
    // Moves the display on by one beat and returns the parts of it that look
    // different now. Drawing is by far the most a meter costs, and most beats
    // move a few pixels of a bar, or nothing at all.
    using Parts = std::array<juce::Rectangle<int>, 4>;
    Parts advance();
    // True while the latched clip marker is lit on this meter.
    bool isClipping() const noexcept { return clipShown; }

    void paint(juce::Graphics& g) override;
    void mouseDown(const juce::MouseEvent& e) override;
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
    // meters with neither a loudness source nor programme loudness.
    enum class Readout { Rms = 0, Lufs = 1 };
    static Readout readoutMode() { return static_cast<Readout>(readoutModeValue.load()); }
    static void setReadoutMode(Readout mode) { readoutModeValue.store(static_cast<int>(mode)); }

    // Peak row shows the sample peak or the 4x-oversampled true peak. Click the
    // peak readout to flip it; shared by every meter for the session.
    static bool showTruePeak() { return showTruePeakValue.load(); }
    static void setShowTruePeak(bool on) { showTruePeakValue.store(on); }

    // What the loudness row shows on meters that carry programme loudness
    // (outputs and buses): momentary, integrated or loudness range. Click the
    // row to step through them.
    enum class LoudnessView { Momentary = 0, Integrated = 1, Range = 2 };

private:
    // Where everything goes. Parts the meter does not have are empty.
    struct Layout {
        juce::Rectangle<int> scale, left, right, peakRow, levelRow, gauge;
        bool operator==(const Layout&) const = default;
    };
    Layout measure() const;

    enum class Label { Peak, TruePeak, Rms, Lufs, Integrated, Range };
    // Everything on the meter that moves, in pixels and in the tenths the
    // readouts print: two pictures that are equal look the same.
    struct Picture {
        struct Bar {
            int rms = 0, peak = 0; // where they begin; the bar's foot when there is none
            int hold = -1;         // the held line, -1 when there is none
            bool operator==(const Bar&) const = default;
        };
        struct Readouts {
            Label peakLabel = Label::Peak, levelLabel = Label::Rms;
            int peakTenths = 0, levelTenths = 0;
            bool operator==(const Readouts&) const = default;
        };
        std::array<Bar, 2> bars;
        Readouts readouts;
        int correlation = 0;
        bool outOfPhase = false;
        bool clipped = false;
        bool operator==(const Picture&) const = default;
    };
    Picture look(const Layout& at) const;
    // The peak the readout is about: true or sample peak, of the louder side.
    float peakNow() const;
    // Takes over the current values at once and draws everything again.
    void refresh();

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
    // Null on meters without the extra feeds: they then draw no clip marker,
    // correlation gauge or true-peak readout, exactly as before.
    pluginrack::StripMetering* extraMeters = nullptr;
    pluginrack::ProgramLoudness* programLoudness = nullptr;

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
    float displayedTruePeak = 0.0f;
    float displayedCorrelation = 0.0f;
    float displayedIntegrated = -70.0f;
    float displayedRange = 0.0f;
    bool clipShown = false;
    juce::uint32 clipSince = 0;
    // How long the clip marker stays lit before clearing itself.
    static constexpr juce::uint32 kClipHoldMs = 4000;
    LoudnessView loudnessView = LoudnessView::Momentary;
    Layout layout;
    Picture shown;
    // Numbers that change with every beat cannot be read, and printing them is
    // most of the work. So they follow every third beat, not all meters on the
    // same one, with the highest peak since the last time.
    static constexpr int kBeatsPerPrint = 3;
    int beatsSincePrint = 0;
    float highestSincePrint = 0.0f;

    inline static std::atomic<int> peakHoldMsValue{500};
    inline static std::atomic<int> readoutModeValue{0};
    inline static std::atomic<bool> showTruePeakValue{false};
    inline static int madeSoFar = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(LevelMeter)
};
