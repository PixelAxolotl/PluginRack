// The only test that executes app code. The core suite can compare app sources
// as text, but nothing there runs a JUCE component, so the meter's tick logic
// and its painting had no behavioural coverage at all.
//
// The meter draws from its own state, so the assertions compare painted images:
// a signal must change the picture, and the same meter must return to the
// silent picture once the input stops.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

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

// Pixels with a colour that is more than `shades` of 255 apart.
int differingPixels(const juce::Image& left, const juce::Image& right, int shades = 0) {
    if (left.getWidth() != right.getWidth() || left.getHeight() != right.getHeight()) {
        return -1;
    }
    const juce::Image::BitmapData a(left, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData b(right, juce::Image::BitmapData::readOnly);
    int differing = 0;
    for (int y = 0; y < left.getHeight(); ++y) {
        for (int x = 0; x < left.getWidth(); ++x) {
            const auto p = a.getPixelColour(x, y);
            const auto q = b.getPixelColour(x, y);
            if (std::max({std::abs(p.getRed() - q.getRed()), std::abs(p.getGreen() - q.getGreen()),
                          std::abs(p.getBlue() - q.getBlue()), std::abs(p.getAlpha() - q.getAlpha())}) > shades) {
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

TEST_CASE("a meter's numbers can be read, and show every peak") {
    juce::ScopedJuceInitialiser_GUI gui;
    juce::Slider fader;
    fader.setSliderStyle(juce::Slider::LinearVertical);
    fader.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 64, 40); // room for the readouts
    fader.setBounds(50, 0, 60, 400);
    MeterTicker ticker;
    juce::Atomic<float> peak{0.0f}, rms{0.0f};
    LevelMeter meter(ticker, fader, peak, peak, rms, rms);
    meter.setBounds(0, 0, LevelMeter::kPreferredWidth, 400);
    meter.setStereo(false);
    const auto number = [&meter] { return paint(meter).getClippedImage({0, 0, 44, 40}).createCopy(); };
    const auto beatUntilPrint = [&] {
        const auto before = number();
        for (int beats = 1; beats <= 10; ++beats) {
            meter.advance();
            if (differingPixels(number(), before) > 0) return beats;
        }
        return 0;
    };

    // It changes with every third beat, however much the level moves.
    peak = 0.9f;
    REQUIRE(beatUntilPrint() > 0);
    peak = 0.0f; // falls from here on, a different number at every beat
    for (int i = 0; i < 5; ++i) CHECK(beatUntilPrint() == 3);

    // A single loud beat between two prints is not missed: the number is that
    // of the peak, not of what is left of it a beat or two later.
    for (int i = 0; i < 100; ++i) meter.advance();
    const auto silent = number();
    for (int offset = 0; offset < 3; ++offset) {
        for (int i = 0; i < 100; ++i) meter.advance();
        REQUIRE(differingPixels(number(), silent) == 0);
        for (int i = 0; i < offset; ++i) meter.advance();
        peak = 0.5f;
        meter.advance();
        peak = 0.0f;
        int beats = 0;
        while (differingPixels(number(), silent) == 0 && ++beats < 4) meter.advance();
        const auto seen = number();
        peak = 0.5f;
        for (int i = 0; i < 3; ++i) meter.advance();
        CAPTURE(offset, beats);
        CHECK(differingPixels(number(), seen) == 0);
        peak = 0.0f;
    }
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

TEST_CASE("drawing only what a beat changed gives the same picture as drawing everything") {
    juce::ScopedJuceInitialiser_GUI gui;
    const int previousHoldMs = LevelMeter::peakHoldMs();
    const auto previousReadout = LevelMeter::readoutMode();
    LevelMeter::setPeakHoldMs(100);
    juce::Slider fader;
    fader.setSliderStyle(juce::Slider::LinearVertical);
    fader.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 64, 40); // room for the readouts
    fader.setBounds(50, 0, 60, 400);
    MeterTicker ticker;
    juce::Atomic<float> peakL{0.0f}, peakR{0.0f}, rmsL{0.0f}, rmsR{0.0f}, loudness{-70.0f};
    juce::Random random(7);
    int beats = 0;
    double drawn = 0.0;
    // Display scales with whole and with broken pixels, in both renderers.
    struct Case { LevelMeter::Readout readout; bool stereo; float scale; bool native; };
    for (const auto& [readout, stereo, scale, native] : {
             Case{LevelMeter::Readout::Rms, true, 1.0f, true}, Case{LevelMeter::Readout::Lufs, true, 1.25f, true},
             Case{LevelMeter::Readout::Rms, false, 1.5f, true}, Case{LevelMeter::Readout::Lufs, true, 1.75f, true},
             Case{LevelMeter::Readout::Lufs, true, 1.0f, false}, Case{LevelMeter::Readout::Rms, true, 1.25f, false},
             Case{LevelMeter::Readout::Lufs, false, 1.5f, false}}) {
        LevelMeter::setReadoutMode(readout);
        // As a window does it: the parts grow to whole pixels of the display.
        const auto drawOn = [scale = scale](juce::Image& image, LevelMeter& meter, const juce::RectangleList<int>& parts) {
            juce::RectangleList<int> pixels;
            for (const auto& part : parts) pixels.add((part.toFloat() * scale).getSmallestIntegerContainer());
            juce::Graphics graphics(image);
            if (!graphics.reduceClipRegion(pixels)) return;
            graphics.addTransform(juce::AffineTransform::scale(scale));
            meter.paint(graphics);
        };
        const auto blank = [scale = scale, native = native] {
            const int width = juce::roundToInt(std::ceil(LevelMeter::kPreferredWidth * scale));
            const int height = juce::roundToInt(std::ceil(400.0f * scale));
            if (native) return juce::Image(juce::Image::ARGB, width, height, true, juce::NativeImageType());
            return juce::Image(juce::Image::ARGB, width, height, true, juce::SoftwareImageType());
        };
        pluginrack::StripMetering extras;
        LevelMeter meter(ticker, fader, peakL, peakR, rmsL, rmsR, &loudness, &extras);
        meter.setBounds(0, 0, LevelMeter::kPreferredWidth, 400);
        meter.setStereo(stereo);
        juce::Image picture = blank();
        drawOn(picture, meter, meter.getLocalBounds());
        for (int beat = 0; beat < 100; ++beat) {
            // Noise of an idle input, music, clipping, a fade and silence.
            const bool idle = beat < 20;
            const float level = idle ? 0.0003f : beat < 50 ? 0.3f : beat < 60 ? 1.4f : beat < 75 ? 0.05f : 0.0f;
            const auto next = [&] { return level * (0.7f + 0.3f * random.nextFloat()); };
            rmsL = next() * 0.4f;
            rmsR = next() * 0.3f;
            peakL = next();
            peakR = next();
            loudness = level > 0.0f ? 20.0f * std::log10(level) - 6.0f + random.nextFloat() : -70.0f;
            std::vector<float> left(256), right(256);
            for (std::size_t i = 0; i < left.size(); ++i) {
                left[i] = level * std::sin(0.13f * static_cast<float>(i));
                right[i] = left[i] * (idle ? 0.7f : beat % 3 == 0 ? -1.0f : random.nextFloat());
            }
            extras.process(left.data(), right.data(), 256, 48000.0);
            if (beat % 25 == 0) juce::Thread::sleep(110); // lets the held line go

            juce::RectangleList<int> parts;
            for (const auto& part : meter.advance()) parts.add(part);
            CAPTURE(beat, stereo, scale, native, static_cast<int>(readout), parts.getBounds().toString().toStdString());
            // Noise below the scale changes nothing one could see.
            if (idle && beat > 0) REQUIRE(parts.isEmpty());
            ++beats;
            for (const auto& part : parts) drawn += part.getWidth() * part.getHeight();
            if (!parts.isEmpty()) drawOn(picture, meter, parts);
            juce::Image whole = blank();
            drawOn(whole, meter, meter.getLocalBounds());
            // Broken pixels at a bar's sides may be a shade off (2 of 255).
            const bool wholePixels = juce::approximatelyEqual(scale, 1.0f);
            REQUIRE(differingPixels(picture, whole, wholePixels ? 0 : 2) == 0);
        }
    }
    // And that is the point of it: only a small part is drawn.
    CHECK(drawn / beats < 0.35 * LevelMeter::kPreferredWidth * 400);
    LevelMeter::setPeakHoldMs(previousHoldMs);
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
