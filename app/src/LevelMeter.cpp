#include "LevelMeter.h"

#include <cmath>
#include <limits>

#include "MeterTicker.h"
#include "Theme.h"

namespace {

constexpr float kDbSpan = LevelMeter::kMaxDb - LevelMeter::kMinDb;

float proportionOf(float level) {
    if (level <= 0.0f) return 0.0f;
    const float db = 20.0f * std::log10(level);
    return juce::jlimit(0.0f, 1.0f, (db - LevelMeter::kMinDb) / kDbSpan);
}

// Printed as "-Inf": the readouts count in tenths, this is one of them.
constexpr int kSilentTenths = std::numeric_limits<int>::min();

int dbTenths(float level) {
    if (level <= 0.0f) return kSilentTenths;
    const float db = 20.0f * std::log10(level);
    if (db <= LevelMeter::kMinDb) return kSilentTenths;
    return juce::roundToInt(juce::jmin(db, LevelMeter::kMaxDb) * 10.0f);
}

juce::String intervalText(int ms) {
    return ms >= 1000 ? juce::String(ms / 1000) + " s" : juce::String(ms) + " ms";
}

// Loudness arrives in LUFS already (dB relative to full scale), so unlike the
// peak/RMS rows there is no linear-to-dB step.
int loudnessTenths(float lufs) {
    return lufs <= -69.5f ? kSilentTenths : juce::roundToInt(lufs * 10.0f);
}

// Below this the meter is silent: a decayed bar approaches zero but never
// reaches it, and a value this small is far under one pixel and under the
// 0.1 dB step of the readouts.
constexpr float kSilentLevel = 1.0e-5f;

// A laid-out label plus the natural bounds it was measured at.
struct TextArrangement {
    juce::GlyphArrangement glyphs;
    juce::Rectangle<float> bounds;
};

TextArrangement makeFontLabel(const juce::Font& font, const juce::String& text) {
    TextArrangement made;
    made.glyphs.addLineOfText(font, text, 0.0f, 0.0f);
    made.bounds = made.glyphs.getBoundingBox(0, -1, true);
    return made;
}

constexpr int kReadoutGap = 2; // between a value and its name

// All text is laid out once for the process: the labels never change, and a
// readout is put together from the digits below. Laying out a number takes
// thirty times as long, and the readouts change with nearly every beat.
struct Texts {
    std::array<TextArrangement, std::size(theme::metrics::kDbMarks)> marks;
    std::array<TextArrangement, 6> names; // in the order of LevelMeter::Label
    TextArrangement left, right, silentDb, silentLufs;
    juce::GlyphArrangement digits; // "0123456789.-"

    Texts() {
        const auto markFont = theme::ui::numberFont(8.0f);
        for (std::size_t i = 0; i < marks.size(); ++i)
            marks[i] = makeFontLabel(markFont, juce::String(theme::metrics::kDbMarks[i]));
        const juce::Font nameFont{juce::FontOptions(7.0f)};
        const char* const words[] = {"Peak", "TP", "RMS", "LUFS", "INT", "LRA"};
        for (std::size_t i = 0; i < names.size(); ++i) names[i] = makeFontLabel(nameFont, words[i]);
        const juce::Font channelFont{juce::FontOptions(8.0f)};
        left = makeFontLabel(channelFont, "L");
        right = makeFontLabel(channelFont, "R");
        // The digits of the readouts, narrow enough for the longest value to fit
        // beside the longest name. At its natural width "-23.4" does not: its
        // sign is cut off, and a level reads as positive.
        const auto natural = theme::ui::numberFont(9.0f);
        const float needed = makeFontLabel(natural, "-23.4").bounds.getWidth();
        float room = 0.0f;
        for (const auto& name : names) room = juce::jmax(room, name.bounds.getWidth());
        room = static_cast<float>(LevelMeter::kPreferredWidth - 6 - kReadoutGap) - room;
        const auto valueFont = natural.withHorizontalScale(juce::jlimit(0.5f, 1.0f, room / needed));
        silentDb = makeFontLabel(valueFont, "-Inf");
        silentLufs = makeFontLabel(valueFont, "-inf");
        digits.addLineOfText(valueFont, "0123456789.-", 0.0f, 0.0f);
    }

    // "-12.3" for -123.
    TextArrangement number(int tenths) const {
        TextArrangement made;
        const auto add = [&](int digit) {
            auto glyph = digits.getGlyph(digit);
            glyph.moveBy(made.bounds.getRight() - glyph.getLeft(), 0.0f);
            made.glyphs.addGlyph(glyph);
            made.bounds = made.glyphs.getBoundingBox(0, -1, true);
        };
        const int size = std::abs(tenths);
        if (tenths < 0) add(11);
        if (size >= 1000) add(size / 1000 % 10);
        if (size >= 100) add(size / 100 % 10);
        add(size / 10 % 10);
        add(10);
        add(size % 10);
        return made;
    }
};

const Texts& texts() {
    static const Texts made;
    return made;
}

int yForLevel(juce::Rectangle<int> bar, float proportion) {
    return juce::jlimit(bar.getY(), bar.getBottom(),
                        juce::roundToInt(static_cast<float>(bar.getBottom())
                                         - static_cast<float>(bar.getHeight()) * proportion));
}

// Fast attack, slower fall: the RMS bar follows the ear rather than the block
// boundary, so a 32-sample block does not make it flicker.
float smoothedRms(float current, float target) {
    const float weight = target > current ? 0.5f : 0.12f;
    return current + (target - current) * weight;
}

constexpr int kClipMarkHeight = 4;

} // namespace

juce::Rectangle<int> LevelMeter::faderValueBounds(juce::Slider& fader) {
    return fader.getLookAndFeel().getSliderLayout(fader)
        .sliderBounds.translated(fader.getX(), fader.getY());
}

LevelMeter::LevelMeter(MeterTicker& meterTicker, juce::Slider& faderToFollow,
                       juce::Atomic<float>& leftPeak, juce::Atomic<float>& rightPeak,
                       juce::Atomic<float>& leftRms, juce::Atomic<float>& rightRms,
                       juce::Atomic<float>* loudness,
                       pluginrack::StripMetering* extras,
                       pluginrack::ProgramLoudness* program)
    : fader(faderToFollow),
      ticker(meterTicker),
      leftPeakSource(leftPeak),
      rightPeakSource(rightPeak),
      leftRmsSource(leftRms),
      rightRmsSource(rightRms),
      loudnessSource(loudness),
      extraMeters(extras),
      programLoudness(program) {
    setOpaque(true);
    // The strip may be built while audio is already running; start from the
    // live values instead of an empty bar.
    displayedPeakL = heldPeakL = leftPeakSource.get();
    displayedPeakR = heldPeakR = rightPeakSource.get();
    displayedRmsL = leftRmsSource.get();
    displayedRmsR = rightRmsSource.get();
    if (loudnessSource != nullptr) displayedLoudness = loudnessSource->get();
    else if (programLoudness != nullptr) displayedLoudness = programLoudness->momentaryLufs();
    if (extraMeters != nullptr) {
        displayedTruePeak = extraMeters->truePeak();
        clipShown = extraMeters->clipLatched();
    }
    setTooltip("Peak, RMS, momentary loudness (LUFS) and the held peak "
               "(interval is set in Settings). Click the peak readout for true "
               "peak, the clip marker to clear it (it also clears itself after a few seconds). "
               "The thin bar under the readouts is stereo phase correlation: right of "
               "centre is in phase, left of centre (red) is out of phase. Right-click for more.");
    beatsSincePrint = madeSoFar++ % kBeatsPerPrint;
    ticker.add(*this);
}

LevelMeter::~LevelMeter() {
    ticker.remove(*this);
}

int LevelMeter::peakHoldMs() {
    return peakHoldMsValue.load(std::memory_order_relaxed);
}

void LevelMeter::setPeakHoldMs(int ms) {
    peakHoldMsValue.store(juce::jlimit(100, 1000, ms), std::memory_order_relaxed);
}

juce::String LevelMeter::peakHoldLabel(int ms) {
    return intervalText(ms);
}

void LevelMeter::visibilityChanged() {
    if (isShowing()) tick();
}

void LevelMeter::setStereo(bool shouldBeStereo) {
    if (stereo == shouldBeStereo) return;
    stereo = shouldBeStereo;
    refresh();
}

void LevelMeter::refresh() {
    highestSincePrint = 0.0f;
    layout = measure();
    shown = look(layout);
    repaint();
}

LevelMeter::Layout LevelMeter::measure() const {
    Layout at;
    const auto well = getLocalBounds().reduced(1);
    auto content = well.reduced(1);
    if (content.getWidth() < 12 || content.getHeight() < 12) return at;

    at.scale = content.removeFromRight(juce::jmin(16, content.getWidth() / 2));
    content.removeFromRight(2);

    // Bars live on the fader's travel so a level lines up with the same dB on
    // the fader beside it. Everything above that travel holds the readouts.
    int barTop = content.getY();
    int barBottom = content.getBottom();
    const auto travel = faderValueBounds(fader).translated(-getX(), -getY());
    if (!travel.isEmpty()) {
        barTop = juce::jlimit(content.getY(), content.getBottom() - 1, travel.getY());
        barBottom = juce::jlimit(barTop + 1, content.getBottom(), travel.getBottom());
    }
    at.scale = at.scale.withTop(barTop).withBottom(barBottom);
    constexpr int gap = 2;
    const auto bars = content.withTop(barTop).withBottom(barBottom);
    const int barWidth = stereo ? juce::jmax(1, (bars.getWidth() - gap) / 2) : bars.getWidth();
    at.left = bars.withWidth(barWidth);
    if (stereo) at.right = bars.withLeft(bars.getRight() - barWidth);

    const int readoutHeight = juce::jmin(33, barTop - well.getY() - 1);
    if (readoutHeight >= 16) {
        auto readouts = juce::Rectangle<int>(well.getX() + 2, barTop - readoutHeight - 1,
                                             well.getWidth() - 4, readoutHeight);
        // Phase correlation gauge: a thin strip under the two text rows, only
        // on stereo strips that carry the extra feeds and have the height. It
        // spans exactly the bars' own width (not the scale column) so the
        // centre tick sits between the left and right bar.
        if (extraMeters != nullptr && stereo && readoutHeight >= 24)
            at.gauge = readouts.removeFromBottom(3).withX(content.getX()).withWidth(content.getWidth());
        // Two rows in both modes: peak on top, then RMS or loudness. Allocating
        // three rows left a blank gap in LUFS mode.
        const int rowHeight = readoutHeight / 2;
        at.peakRow = readouts.removeFromTop(rowHeight);
        at.levelRow = readouts.removeFromTop(rowHeight);
    }
    return at;
}

float LevelMeter::peakNow() const {
    if (extraMeters != nullptr && showTruePeak()) return displayedTruePeak;
    return stereo ? juce::jmax(displayedPeakL, displayedPeakR) : displayedPeakL;
}

LevelMeter::Picture LevelMeter::look(const Layout& at) const {
    Picture picture;
    const auto barAt = [](juce::Rectangle<int> bar, float rms, float peak, float held) {
        const float rmsProportion = proportionOf(rms);
        const float holdProportion = proportionOf(held);
        Picture::Bar look;
        look.rms = yForLevel(bar, rmsProportion);
        // RMS can crest over a peak that is already releasing; keep the peak
        // block on top of the RMS bar instead of inverting them.
        look.peak = yForLevel(bar, juce::jmax(proportionOf(peak), rmsProportion));
        if (holdProportion > 0.0f)
            look.hold = juce::jlimit(bar.getY(), juce::jmax(bar.getY(), bar.getBottom() - 2),
                                     yForLevel(bar, holdProportion));
        return look;
    };
    if (!at.left.isEmpty()) picture.bars[0] = barAt(at.left, displayedRmsL, displayedPeakL, heldPeakL);
    if (!at.right.isEmpty()) picture.bars[1] = barAt(at.right, displayedRmsR, displayedPeakR, heldPeakR);

    if (!at.peakRow.isEmpty()) {
        auto& print = picture.readouts;
        if (extraMeters != nullptr && showTruePeak()) print.peakLabel = Label::TruePeak;
        print.peakTenths = dbTenths(juce::jmax(peakNow(), highestSincePrint));
        if ((loudnessSource == nullptr && programLoudness == nullptr) || readoutMode() != Readout::Lufs) {
            print.levelTenths = dbTenths(stereo ? juce::jmax(displayedRmsL, displayedRmsR) : displayedRmsL);
        } else if (programLoudness != nullptr && loudnessView == LoudnessView::Integrated) {
            print.levelLabel = Label::Integrated;
            print.levelTenths = loudnessTenths(displayedIntegrated);
        } else if (programLoudness != nullptr && loudnessView == LoudnessView::Range) {
            print.levelLabel = Label::Range;
            print.levelTenths = juce::roundToInt(displayedRange * 10.0f);
        } else {
            print.levelLabel = Label::Lufs;
            print.levelTenths = loudnessTenths(displayedLoudness);
        }
    }
    if (!at.gauge.isEmpty()) {
        const auto track = at.gauge.toFloat();
        picture.correlation = juce::roundToInt(track.getCentreX() + displayedCorrelation * track.getWidth() * 0.5f);
        picture.outOfPhase = displayedCorrelation < 0.0f;
    }
    picture.clipped = clipShown;
    return picture;
}

void LevelMeter::paint(juce::Graphics& g) {
    // The fader beside the meter may have moved since the last beat.
    if (const auto at = measure(); !(at == layout)) {
        layout = at;
        shown = look(at);
        if (!g.getClipBounds().contains(getLocalBounds())) repaint();
    }
    const auto clip = g.getClipBounds();
    const auto touched = [&g](const juce::Rectangle<int>& area) {
        return !area.isEmpty() && g.clipRegionIntersects(area);
    };

    // The frame never changes, so most redraws stay inside of it and its
    // rounded corners.
    const bool framed = !getLocalBounds().reduced(1, 3).contains(clip);
    if (framed) {
        g.fillAll(theme::recessed(theme::bg(), 0.2f));
        g.setColour(theme::panel());
        g.fillRoundedRectangle(getLocalBounds().reduced(1).toFloat(), 2.0f);
    } else {
        g.setColour(theme::panel());
        g.fillRect(clip);
    }

    if (touched(layout.gauge)) {
        const auto& track = layout.gauge;
        g.setColour(theme::bg());
        g.fillRect(track);
        const float centreX = track.toFloat().getCentreX();
        const auto x = static_cast<float>(shown.correlation);
        g.setColour(shown.outOfPhase ? theme::red() : theme::green());
        g.fillRect(juce::Rectangle<float>(juce::jmin(centreX, x), (float)track.getY(),
                                          juce::jmax(1.0f, std::abs(x - centreX)), (float)track.getHeight()));
        g.setColour(theme::dim());
        g.fillRect(centreX - 0.5f, (float)track.getY(), 1.0f, (float)track.getHeight());
    }

    // Glyphs are drawn at their natural size and placed by their own bounds: a
    // fixed rect either squeezes a wide value or clips its last digit on this
    // narrow meter.
    const auto drawReadout = [&](const juce::Rectangle<int>& row, Label label, int tenths) {
        if (!touched(row)) return;
        const auto& name = texts().names[static_cast<std::size_t>(label)];
        const auto place = [&row](const juce::Rectangle<float>& bounds, int right) {
            return juce::AffineTransform::translation(
                (float)right - bounds.getRight(),
                (float)row.getY() + ((float)row.getHeight() - bounds.getHeight()) * 0.5f - bounds.getY());
        };
        const bool loudness = label == Label::Lufs || label == Label::Integrated;
        const auto value = tenths != kSilentTenths ? texts().number(tenths)
                           : loudness              ? texts().silentLufs
                                                   : texts().silentDb;
        g.setColour(theme::text());
        value.glyphs.draw(g, place(value.bounds, row.getRight() - juce::roundToInt(name.bounds.getWidth()) - kReadoutGap));
        g.setColour(theme::dim());
        name.glyphs.draw(g, place(name.bounds, row.getRight()));
    };
    drawReadout(layout.peakRow, shown.readouts.peakLabel, shown.readouts.peakTenths);
    drawReadout(layout.levelRow, shown.readouts.levelLabel, shown.readouts.levelTenths);

    // Each side gets its own dark track in stereo; mono uses the full meter
    // width and renders only the left/source bar.
    for (std::size_t side = 0; side < 2; ++side) {
        const auto& bar = side == 0 ? layout.left : layout.right;
        const auto& level = shown.bars[side];
        if (!touched(bar)) continue;
        g.setColour(theme::bg());
        // The rounding is at the ends only, and costs ten times a plain area.
        if (clip.getY() >= bar.getY() + 2 && clip.getBottom() <= bar.getBottom() - 2) g.fillRect(bar.toFloat());
        else g.fillRoundedRectangle(bar.toFloat(), 1.5f);

        const auto peakBlock = bar.withTop(level.peak).withBottom(level.rms);
        if (touched(peakBlock)) {
            g.setColour(theme::line().withAlpha(0.75f));
            g.fillRect(peakBlock);
        }
        const auto rmsBlock = bar.withTop(level.rms);
        if (touched(rmsBlock)) {
            g.setGradientFill(juce::ColourGradient(theme::green(), (float)bar.getX(), (float)bar.getBottom(),
                                                   theme::amber(), (float)bar.getX(), (float)bar.getY(), false));
            g.fillRect(rmsBlock);
        }
        if (level.hold >= 0) {
            g.setColour(theme::text());
            g.fillRect(bar.getX(), level.hold, bar.getWidth(), 2);
        }
    }

    // Latched clip marker: a red cap across the top of the bars. It stays lit
    // until the user clicks the meter, even after the peak line has fallen.
    if (shown.clipped && touched(layout.left)) {
        const auto bars = layout.left.getUnion(layout.right);
        g.setColour(theme::red());
        g.fillRect(bars.withHeight(juce::jmin(kClipMarkHeight, bars.getHeight())));
    }

    // dB scale, thinned so the marks never collide on a short meter. The
    // topmost mark is pushed below the bar's top edge so it cannot run into the
    // readouts above.
    if (touched(layout.scale)) {
        g.setColour(theme::dim());
        int lastLabelBottom = -10000;
        for (std::size_t i = 0; i < texts().marks.size(); ++i) {
            const int db = theme::metrics::kDbMarks[i];
            const float proportion = (static_cast<float>(db) - kMinDb) / kDbSpan;
            const int top = layout.scale.getY();
            const int labelTop = juce::jlimit(top, juce::jmax(top, layout.scale.getBottom() - 10),
                                              yForLevel(layout.left, proportion) - 5);
            if (labelTop < lastLabelBottom + 2) continue;
            const auto& mark = texts().marks[i];
            mark.glyphs.draw(
                g, juce::AffineTransform::translation(
                       (float)layout.scale.getX() - mark.bounds.getX(),
                       (float)labelTop + (10.0f - mark.bounds.getHeight()) * 0.5f - mark.bounds.getY()));
            lastLabelBottom = labelTop + 10;
        }
    }

    // Each bar is named at its foot, straight over the bar and with no plate
    // behind it: any backing turns the letters into a small level display of
    // their own, and any band or frame there reads as one.
    const int labelHeight = juce::jmin(10, layout.left.getHeight());
    if (stereo && labelHeight >= 8) {
        g.setColour(theme::text());
        for (const bool right : {false, true}) {
            const auto row = (right ? layout.right : layout.left).withTrimmedTop(layout.left.getHeight() - labelHeight);
            if (!touched(row)) continue;
            const auto& label = right ? texts().right : texts().left;
            label.glyphs.draw(
                g, juce::AffineTransform::translation(
                       (float)row.getX() + ((float)row.getWidth() - label.bounds.getWidth()) * 0.5f
                           - label.bounds.getX(),
                       (float)row.getY() + ((float)row.getHeight() - label.bounds.getHeight()) * 0.5f
                           - label.bounds.getY()));
        }
    }

    if (framed) {
        g.setColour(theme::line().withAlpha(0.65f));
        g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(0.5f), 2.0f, 1.0f);
    }
}

void LevelMeter::mouseDown(const juce::MouseEvent& e) {
    const auto pos = e.getPosition();
    if (e.mods.isPopupMenu()) {
        juce::PopupMenu menu;
        menu.addItem(1, "Clear clip indicator", extraMeters != nullptr && clipShown);
        menu.addItem(2, "Reset integrated loudness and LRA", programLoudness != nullptr);
        menu.addItem(3, "Show true peak", extraMeters != nullptr, showTruePeak());
        menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(this),
                           [safe = juce::Component::SafePointer<LevelMeter>(this)](int result) {
                               if (safe == nullptr) return;
                               if (result == 1 && safe->extraMeters != nullptr) {
                                   safe->extraMeters->clearClip();
                                   safe->tick();
                               } else if (result == 2 && safe->programLoudness != nullptr) {
                                   safe->programLoudness->requestReset();
                               } else if (result == 3) {
                                   setShowTruePeak(!showTruePeak());
                                   safe->refresh();
                               }
                           });
        return;
    }
    if (extraMeters != nullptr && layout.peakRow.contains(pos)) {
        setShowTruePeak(!showTruePeak());
        refresh();
    } else if (programLoudness != nullptr && layout.levelRow.contains(pos)
               && readoutMode() == Readout::Lufs) {
        loudnessView = static_cast<LoudnessView>((static_cast<int>(loudnessView) + 1) % 3);
        refresh();
    } else if (extraMeters != nullptr) {
        // Anywhere else, including the red marker itself, clears the latch.
        extraMeters->clearClip();
        tick();
    }
}

void LevelMeter::tick() {
    const auto changed = advance();
    if (!isShowing()) return;
    for (const auto& part : changed) {
        if (!part.isEmpty()) repaint(part);
    }
}

LevelMeter::Parts LevelMeter::advance() {
    const auto now = juce::Time::getMillisecondCounter();
    const int holdMs = peakHoldMs();
    const bool previousClip = clipShown;

    // A decayed bar approaches zero asymptotically; snap it to true silence so
    // a meter with no signal stops repainting instead of redrawing forever.
    const auto snapSilent = [](float value) {
        return value < kSilentLevel ? 0.0f : value;
    };

    // Keep the full amplitude range (up to kMaxDb) so hot signals are not
    // clamped to 0 dB; proportionOf()/dbText() handle the display range.
    const float peakL = juce::jmax(0.0f, leftPeakSource.get());
    const float peakR = juce::jmax(0.0f, rightPeakSource.get());
    displayedPeakL = snapSilent(juce::jmax(peakL, displayedPeakL * 0.85f));
    displayedPeakR = snapSilent(juce::jmax(peakR, displayedPeakR * 0.85f));

    displayedRmsL = snapSilent(smoothedRms(displayedRmsL, juce::jmax(0.0f, leftRmsSource.get())));
    displayedRmsR = snapSilent(smoothedRms(displayedRmsR, juce::jmax(0.0f, rightRmsSource.get())));
    // The engine already averages loudness over 400 ms, so the readout takes
    // the published value as it is.
    if (loudnessSource != nullptr)
        displayedLoudness = juce::jlimit(-70.0f, 6.0f, loudnessSource->get());
    else if (programLoudness != nullptr)
        displayedLoudness = juce::jlimit(-70.0f, 6.0f, programLoudness->momentaryLufs());

    if (extraMeters != nullptr) {
        displayedTruePeak = snapSilent(juce::jmax(juce::jmax(0.0f, extraMeters->truePeak()),
                                                  displayedTruePeak * 0.85f));
        displayedCorrelation = extraMeters->correlation();
        clipShown = extraMeters->clipLatched();
        // The marker clears itself a few seconds after the last clip (a
        // click clears it sooner); if the signal is still clipping it simply
        // relights on the next block.
        if (!clipShown) {
            clipSince = 0;
        } else if (clipSince == 0) {
            clipSince = now;
        } else if (now - clipSince >= kClipHoldMs) {
            extraMeters->clearClip();
            clipShown = extraMeters->clipLatched();
            clipSince = 0;
        }
    }
    if (programLoudness != nullptr) {
        displayedIntegrated = juce::jlimit(-70.0f, 10.0f, programLoudness->integratedLufs());
        displayedRange = juce::jlimit(0.0f, 60.0f, programLoudness->loudnessRange());
    }

    // The held peak tracks the loudest value and, once its interval is up,
    // drops back to whatever the live peak is now and holds that for the next
    // interval.
    const auto updateHold = [now, holdMs](float& held, juce::uint32& heldAt, float peak) {
        if (peak >= held || now - heldAt >= static_cast<juce::uint32>(holdMs)) {
            held = peak;
            heldAt = now;
        }
    };
    updateHold(heldPeakL, holdStartL, displayedPeakL);
    updateHold(heldPeakR, holdStartR, displayedPeakR);

    const auto at = measure();
    if (!(at == layout)) {
        layout = at;
        shown = look(at);
        // The strip paints its clip ember from isClipping(), so a clip state
        // change has to repaint the face around this meter too.
        if (clipShown != previousClip && getParentComponent() != nullptr)
            getParentComponent()->repaint();
        return {getLocalBounds()};
    }
    auto next = look(at);
    if (++beatsSincePrint < kBeatsPerPrint) {
        next.readouts = shown.readouts;
        highestSincePrint = juce::jmax(highestSincePrint, peakNow());
    } else {
        beatsSincePrint = 0;
        highestSincePrint = 0.0f;
    }
    if (next == shown) return {};

    // The bars: from the highest edge that moved to the lowest.
    int top = std::numeric_limits<int>::max();
    int bottom = std::numeric_limits<int>::min();
    const auto moved = [&](int before, int after, int height) {
        if (before == after) return;
        for (const int y : {before, after}) {
            if (y < 0) continue; // it was not there, or is gone
            top = juce::jmin(top, y);
            bottom = juce::jmax(bottom, y + height);
        }
    };
    for (std::size_t side = 0; side < 2; ++side) {
        moved(shown.bars[side].rms, next.bars[side].rms, 0);
        moved(shown.bars[side].peak, next.bars[side].peak, 0);
        moved(shown.bars[side].hold, next.bars[side].hold, 2);
    }
    if (shown.clipped != next.clipped) moved(at.left.getY(), at.left.getY() + kClipMarkHeight, 0);
    Parts parts;
    if (top < bottom)
        parts[0] = at.left.getUnion(at.right).withTop(top).withBottom(bottom);
    const auto& before = shown.readouts;
    const auto& after = next.readouts;
    if (before.peakLabel != after.peakLabel || before.peakTenths != after.peakTenths) parts[1] = at.peakRow;
    if (before.levelLabel != after.levelLabel || before.levelTenths != after.levelTenths) parts[2] = at.levelRow;
    if (shown.correlation != next.correlation || shown.outOfPhase != next.outOfPhase) parts[3] = at.gauge;
    shown = next;
    if (clipShown != previousClip && getParentComponent() != nullptr)
        getParentComponent()->repaint();
    return parts;
}
