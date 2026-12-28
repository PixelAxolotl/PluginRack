// The only test that executes app code. The core suite can compare app sources
// as text, but nothing there runs a JUCE component, so the meter's tick logic
// and its painting had no behavioural coverage at all.
//
// The meter draws from its own state, so the assertions compare painted images:
// a signal must change the picture, and the same meter must return to the
// silent picture once the input stops.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "LevelMeter.h"
#include "MeterTicker.h"

namespace {

juce::Image paint(LevelMeter& meter) {
    juce::Image image(juce::Image::ARGB, meter.getWidth(), meter.getHeight(), true);
    juce::Graphics graphics(image);
    meter.paintEntireComponent(graphics, true);
    return image;
}

int differingPixels(const juce::Image& left, const juce::Image& right) {
    if (left.getWidth() != right.getWidth() || left.getHeight() != right.getHeight()) {
        return -1;
    }
    const juce::Image::BitmapData a(left, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData b(right, juce::Image::BitmapData::readOnly);
    int differing = 0;
    for (int y = 0; y < left.getHeight(); ++y) {
        for (int x = 0; x < left.getWidth(); ++x) {
            if (a.getPixelColour(x, y) != b.getPixelColour(x, y)) {
                ++differing;
            }
        }
    }
    return differing;
}

struct MeterRig {
    juce::Slider fader;
    juce::Atomic<float> peakL{0.0f};
    juce::Atomic<float> peakR{0.0f};
    juce::Atomic<float> rmsL{0.0f};
    juce::Atomic<float> rmsR{0.0f};
    MeterTicker ticker;

    MeterRig() {
        fader.setBounds(0, 0, 24, 400);
    }

    std::unique_ptr<LevelMeter> makeMeter() {
        auto meter = std::make_unique<LevelMeter>(ticker, fader, peakL, peakR, rmsL, rmsR);
        meter->setBounds(0, 0, LevelMeter::kPreferredWidth, 400);
        return meter;
    }

    void setSignal(float peak, float rms) {
        peakL = peak;
        peakR = peak;
        rmsL = rms;
        rmsR = rms;
    }
};

} // namespace

TEST_CASE("level meter draws signal and returns to silence when it stops") {
    // Declared first so it outlives every component in this case: JUCE's GUI
    // initialiser is reference counted and must not be alive across a static
    // teardown, which is why it is not a process-wide static.
    juce::ScopedJuceInitialiser_GUI gui;
    const int previousHoldMs = LevelMeter::peakHoldMs();
    // The hold is clamped to 100..1000 ms and it is real time, so the shortest
    // setting keeps this test short without faking the clock.
    LevelMeter::setPeakHoldMs(100);

    MeterRig rig;
    auto silent = rig.makeMeter();
    const auto silentPicture = paint(*silent);

    rig.setSignal(1.0f, 0.5f);
    auto loud = rig.makeMeter();
    loud->tick();
    const auto loudPicture = paint(*loud);
    // A bar, a peak line and non-silent readouts: this is not a small delta.
    REQUIRE(differingPixels(loudPicture, silentPicture) > 100);

    // A quieter block redraws shorter: the tick moved the display rather than
    // reusing the previous frame.
    rig.setSignal(0.25f, 0.1f);
    loud->tick();
    const auto quieterPicture = paint(*loud);
    REQUIRE(differingPixels(quieterPicture, loudPicture) > 0);

    // Input stops. The envelope decays to the snap threshold, the held line is
    // released by the short hold window, and the meter paints exactly the
    // silent picture again instead of repainting forever.
    rig.setSignal(0.0f, 0.0f);
    juce::Thread::sleep(120);
    for (int i = 0; i < 200; ++i) {
        loud->tick();
    }
    // The hold re-arms on the tick that releases it, so release it a second
    // time once the envelope has already reached silence.
    juce::Thread::sleep(120);
    loud->tick();
    const auto decayedPicture = paint(*loud);
    REQUIRE(differingPixels(decayedPicture, silentPicture) == 0);

    LevelMeter::setPeakHoldMs(previousHoldMs);
}

TEST_CASE("the sign of a level is not cut off") {
    juce::ScopedJuceInitialiser_GUI gui;
    const auto previousReadout = LevelMeter::readoutMode();
    juce::Slider fader;
    fader.setSliderStyle(juce::Slider::LinearVertical);
    fader.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 64, 40); // room for the readouts
    fader.setBounds(50, 0, 60, 400);
    MeterTicker ticker;
    // What is drawn left of the first digit's place, above the bars. The frame
    // is the same in both pictures.
    juce::Atomic<float> level{0.0f}, off{0.0f}, loudness{-70.0f};
    for (const auto readout : {LevelMeter::Readout::Rms, LevelMeter::Readout::Lufs}) {
        LevelMeter::setReadoutMode(readout);
        const auto edgeOf = [&](float gain, float lufs) {
            level = gain;
            loudness = lufs;
            LevelMeter meter(ticker, fader, level, off, level, off, &loudness);
            meter.setBounds(0, 0, LevelMeter::kPreferredWidth, 400);
            const auto picture = paint(meter);
            return picture.getClippedImage({0, 0, 3, 40}).createCopy();
        };
        CAPTURE(static_cast<int>(readout));
        // "-Inf" is short and never reached the edge.
        CHECK(differingPixels(edgeOf(0.0676f, -23.4f), edgeOf(0.0f, -70.0f)) == 0);
        CHECK(differingPixels(edgeOf(0.0022f, -58.8f), edgeOf(0.0f, -70.0f)) == 0);
    }
    LevelMeter::setReadoutMode(previousReadout);
}

TEST_CASE("level meter registers with the ticker it is given") {
    juce::ScopedJuceInitialiser_GUI gui;
    MeterRig first;
    MeterRig second;

    // Two meters on two tickers, destroyed in either order: the ticker must not
    // hold a dangling pointer, which is what the register/unregister pair in
    // the constructor and destructor is for.
    auto a = first.makeMeter();
    auto b = second.makeMeter();
    a->tick();
    b->tick();
    a.reset();
    b->tick();
    b.reset();

    // A meter built after the tickers already exist still works.
    auto c = first.makeMeter();
    c->tick();
    REQUIRE(c->getWidth() == LevelMeter::kPreferredWidth);
}

TEST_CASE("level meter is opaque and ticker skips non-showing meters") {
    juce::ScopedJuceInitialiser_GUI gui;
    MeterRig rig;
    auto meter = rig.makeMeter();
    REQUIRE(meter->isOpaque());
    REQUIRE_FALSE(meter->isShowing());

    const auto silentPicture = paint(*meter);
    rig.setSignal(1.0f, 0.5f);
    // Ticking the shared clock while the meter is hidden must not advance it.
    rig.ticker.tickShowing();
    REQUIRE(differingPixels(paint(*meter), silentPicture) == 0);

    // Direct tick() still updates the meter regardless of showing state.
    meter->tick();
    REQUIRE(differingPixels(paint(*meter), silentPicture) > 100);
}
