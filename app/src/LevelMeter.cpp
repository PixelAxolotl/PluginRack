#include "LevelMeter.h"

#include <cmath>

#include "MeterTicker.h"
#include "Theme.h"

namespace {

constexpr float kDbSpan = LevelMeter::kMaxDb - LevelMeter::kMinDb;

float proportionOf(float level) {
    if (level <= 0.0f) return 0.0f;
    const float db = 20.0f * std::log10(level);
    return juce::jlimit(0.0f, 1.0f, (db - LevelMeter::kMinDb) / kDbSpan);
}

juce::String dbText(float level) {
    if (level <= 0.0f) return "-Inf";
    const float db = 20.0f * std::log10(level);
    if (db <= LevelMeter::kMinDb) return juce::String("-Inf");
    return juce::String(juce::jmin(db, LevelMeter::kMaxDb), 1);
}

juce::String intervalText(int ms) {
    return ms >= 1000 ? juce::String(ms / 1000) + " s" : juce::String(ms) + " ms";
}

// Loudness arrives in LUFS already (dB relative to full scale), so unlike the
// peak/RMS rows there is no linear-to-dB step.
juce::String loudnessText(float lufs) {
    if (lufs <= -69.5f) return juce::String("-inf");
    return juce::String(lufs, 1);
}

// Below this the meter is silent: a decayed bar approaches zero but never
// reaches it, and a value this small is far under one pixel and under the
// 0.1 dB step of the readouts. Snapping it to 0 lets a quiet meter stop
// repainting, and the same number is the "did anything move" threshold.
constexpr float kRepaintEpsilon = 1.0e-5f;

// A laid-out label plus the natural bounds it was measured at.
struct TextArrangement {
    juce::GlyphArrangement glyphs;
    juce::Rectangle<float> bounds;
};

TextArrangement makeLabel(const juce::String& text) {
    TextArrangement made;
    made.glyphs.addLineOfText(juce::Font(juce::FontOptions(7.0f)), text, 0.0f, 0.0f);
    made.bounds = made.glyphs.getBoundingBox(0, -1, true);
    return made;
}

// "Peak" and "RMS" are constant text in one constant font, so their glyph runs
// are laid out once for the process rather than on every frame of every meter.
const TextArrangement& peakNameLabel() {
    static const TextArrangement label = makeLabel("Peak");
    return label;
}

const TextArrangement& rmsNameLabel() {
    static const TextArrangement label = makeLabel("RMS");
    return label;
}

const TextArrangement& truePeakNameLabel() {
    static const TextArrangement label = makeLabel("TP");
    return label;
}

const TextArrangement& integratedNameLabel() {
    static const TextArrangement label = makeLabel("INT");
    return label;
}

const TextArrangement& rangeNameLabel() {
    static const TextArrangement label = makeLabel("LRA");
    return label;
}

const TextArrangement& lufsNameLabel() {
    static const TextArrangement label = makeLabel("LUFS");
    return label;
}

TextArrangement makeFontLabel(const juce::Font& font, const juce::String& text) {
    TextArrangement made;
    made.glyphs.addLineOfText(font, text, 0.0f, 0.0f);
    made.bounds = made.glyphs.getBoundingBox(0, -1, true);
    return made;
}

const std::array<TextArrangement, std::size(theme::metrics::kDbMarks)>& dbMarkLabels() {
    static const auto labels = [] {
        std::array<TextArrangement, std::size(theme::metrics::kDbMarks)> arr;
        const auto font = theme::ui::numberFont(8.0f);
        for (std::size_t i = 0; i < arr.size(); ++i)
            arr[i] = makeFontLabel(font, juce::String(theme::metrics::kDbMarks[i]));
        return arr;
    }();
    return labels;
}

const TextArrangement& leftChannelLabel() {
    static const TextArrangement label = makeFontLabel(juce::Font(juce::FontOptions(8.0f)), "L");
    return label;
}

const TextArrangement& rightChannelLabel() {
    static const TextArrangement label = makeFontLabel(juce::Font(juce::FontOptions(8.0f)), "R");
    return label;
}

constexpr int kReadoutGap = 2; // between a value and its name

// The digits of the readouts, narrow enough for the longest value to fit beside
// the longest name. At its natural width "-23.4" does not: its sign is cut off,
// and a level reads as positive.
juce::Font readoutFont() {
    static const juce::Font font = [] {
        const auto natural = theme::ui::numberFont(9.0f);
        const float needed = makeFontLabel(natural, "-23.4").bounds.getWidth();
        const float room = static_cast<float>(LevelMeter::kPreferredWidth - 6 - kReadoutGap)
                           - lufsNameLabel().bounds.getWidth();
        return natural.withHorizontalScale(juce::jlimit(0.5f, 1.0f, room / needed));
    }();
    return font;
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
    // Which reading the row shows changed (max of both sides vs left), so the
    // cached numeric glyph runs are no longer valid.
    peakGlyphs.text.clear();
    rmsGlyphs.text.clear();
    repaint();
}

void LevelMeter::refreshValueGlyphs(ValueGlyphs& cache, const juce::String& text) {
    if (cache.text == text) return;
    cache.text = text;
    cache.glyphs.clear();
    cache.glyphs.addLineOfText(readoutFont(), text, 0.0f, 0.0f);
    cache.bounds = cache.glyphs.getBoundingBox(0, -1, true);
}

void LevelMeter::paint(juce::Graphics& g) {
    g.fillAll(theme::recessed(theme::bg(), 0.2f));

    const auto well = getLocalBounds().reduced(1);
    if (well.isEmpty()) return;
    g.setColour(theme::panel());
    g.fillRoundedRectangle(well.toFloat(), 2.0f);

    auto content = well.reduced(1);
    if (content.getWidth() < 12 || content.getHeight() < 12) {
        g.setColour(theme::line().withAlpha(0.65f));
        g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(0.5f), 2.0f, 1.0f);
        return;
    }

    auto scaleArea = content.removeFromRight(juce::jmin(16, content.getWidth() / 2));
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
    const int barHeight = barBottom - barTop;

    peakRowBounds = {};
    loudnessRowBounds = {};
    const int readoutHeight = juce::jmin(33, barTop - well.getY() - 1);
    if (readoutHeight >= 16) {
        auto readouts = juce::Rectangle<int>(well.getX() + 2, barTop - readoutHeight - 1,
                                             well.getWidth() - 4, readoutHeight);
        // Phase correlation gauge: a thin strip under the two text rows, only
        // on stereo strips that carry the extra feeds and have the height.
        if (extraMeters != nullptr && stereo && readoutHeight >= 24) {
            const auto gauge = readouts.removeFromBottom(3);
            // Span exactly the bars' own width (not the scale column) so the
            // centre tick sits between the left and right bar.
            const auto track = juce::Rectangle<float>((float)content.getX(), (float)gauge.getY(),
                                                      (float)content.getWidth(),
                                                      (float)gauge.getHeight());
            g.setColour(theme::bg());
            g.fillRect(track);
            const float centreX = track.getCentreX();
            const float halfWidth = track.getWidth() * 0.5f;
            const float x = centreX + displayedCorrelation * halfWidth;
            g.setColour(displayedCorrelation < 0.0f ? theme::red() : theme::green());
            g.fillRect(juce::Rectangle<float>(juce::jmin(centreX, x), track.getY(),
                                              juce::jmax(1.0f, std::abs(x - centreX)),
                                              track.getHeight()));
            g.setColour(theme::dim());
            g.fillRect(centreX - 0.5f, track.getY(), 1.0f, track.getHeight());
        }
        const bool loudnessMode = (loudnessSource != nullptr || programLoudness != nullptr)
                                  && readoutMode() == Readout::Lufs;
        // Two rows in both modes: peak on top, then RMS or momentary loudness.
        // Allocating three rows left a blank gap in LUFS mode.
        const int rowHeight = readoutHeight / 2;
        auto peakRow = readouts.removeFromTop(rowHeight);
        // Glyphs are drawn at their natural size and placed by their own
        // bounds: a fixed rect either squeezes a wide value or clips its last
        // digit on this narrow meter. Both arrangements are cached — the label
        // is constant, the value only changes with its 0.1 dB text.
        const auto drawReadout = [&g](juce::Rectangle<int> row, const ValueGlyphs& value,
                                      const TextArrangement& name) {
            const int nameRight = row.getRight();
            const int valueRight = nameRight - juce::roundToInt(name.bounds.getWidth()) - kReadoutGap;
            const auto place = [&row](const juce::Rectangle<float>& bounds, int right) {
                return juce::AffineTransform::translation(
                    (float)right - bounds.getRight(),
                    (float)row.getY()
                        + ((float)row.getHeight() - bounds.getHeight()) * 0.5f - bounds.getY());
            };

            g.setColour(theme::text());
            value.glyphs.draw(g, place(value.bounds, valueRight));
            g.setColour(theme::dim());
            name.glyphs.draw(g, place(name.bounds, nameRight));
        };
        const float loudestPeak = stereo ? juce::jmax(displayedPeakL, displayedPeakR) : displayedPeakL;
        const float loudestRms = stereo ? juce::jmax(displayedRmsL, displayedRmsR) : displayedRmsL;
        refreshValueGlyphs(peakGlyphs, dbText(loudestPeak));
        refreshValueGlyphs(rmsGlyphs, dbText(loudestRms));
        peakRowBounds = peakRow;
        if (extraMeters != nullptr && showTruePeak()) {
            refreshValueGlyphs(truePeakGlyphs, dbText(displayedTruePeak));
            drawReadout(peakRow, truePeakGlyphs, truePeakNameLabel());
        } else {
            drawReadout(peakRow, peakGlyphs, peakNameLabel());
        }
        auto rmsRow = readouts.removeFromTop(rowHeight);
        loudnessRowBounds = rmsRow;
        if (loudnessMode) {
            if (programLoudness != nullptr && loudnessView == LoudnessView::Integrated) {
                refreshValueGlyphs(lufsGlyphs, loudnessText(displayedIntegrated));
                drawReadout(rmsRow, lufsGlyphs, integratedNameLabel());
            } else if (programLoudness != nullptr && loudnessView == LoudnessView::Range) {
                refreshValueGlyphs(lufsGlyphs, juce::String(displayedRange, 1));
                drawReadout(rmsRow, lufsGlyphs, rangeNameLabel());
            } else {
                refreshValueGlyphs(lufsGlyphs, loudnessText(displayedLoudness));
                drawReadout(rmsRow, lufsGlyphs, lufsNameLabel());
            }
        } else {
            drawReadout(rmsRow, rmsGlyphs, rmsNameLabel());
        }
    }

    constexpr int gap = 2;
    const int barWidth = stereo ? juce::jmax(1, (content.getWidth() - gap) / 2)
                                : content.getWidth();
    const juce::Rectangle<int> leftBar{content.getX(), barTop, barWidth, barHeight};
    const juce::Rectangle<int> rightBar{content.getRight() - barWidth, barTop, barWidth,
                                        barHeight};

    // Each side gets its own dark track in stereo; mono uses the full meter
    // width and renders only the left/source bar.
    g.setColour(theme::bg());
    g.fillRoundedRectangle(leftBar.toFloat(), 1.5f);
    if (stereo) g.fillRoundedRectangle(rightBar.toFloat(), 1.5f);

    const auto drawSide = [&g](juce::Rectangle<int> bar, float rmsProportion,
                               float peakProportion, float holdProportion) {
        const int rmsTop = yForLevel(bar, rmsProportion);
        // RMS can crest over a peak that is already releasing; keep the peak
        // block on top of the RMS bar instead of inverting them.
        const int peakTop = yForLevel(bar, juce::jmax(peakProportion, rmsProportion));
        if (peakTop < rmsTop) {
            g.setColour(theme::line().withAlpha(0.75f));
            g.fillRect(bar.getX(), peakTop, bar.getWidth(), rmsTop - peakTop);
        }
        if (rmsTop < bar.getBottom()) {
            juce::ColourGradient grad(theme::green(), (float)bar.getX(), (float)bar.getBottom(),
                                     theme::amber(), (float)bar.getX(), (float)bar.getY(), false);
            g.setGradientFill(grad);
            g.fillRect(bar.getX(), rmsTop, bar.getWidth(), bar.getBottom() - rmsTop);
        }
        if (holdProportion > 0.0f) {
            const int holdY = juce::jlimit(bar.getY(), bar.getBottom() - 2,
                                           yForLevel(bar, holdProportion));
            g.setColour(theme::text());
            g.fillRect(bar.getX(), holdY, bar.getWidth(), 2);
        }
    };

    drawSide(leftBar, proportionOf(displayedRmsL), proportionOf(displayedPeakL),
             proportionOf(heldPeakL));
    if (stereo)
        drawSide(rightBar, proportionOf(displayedRmsR), proportionOf(displayedPeakR),
                 proportionOf(heldPeakR));

    // Latched clip marker: a red cap across the top of the bars. It stays lit
    // until the user clicks the meter, even after the peak line has fallen.
    if (clipShown) {
        const auto cap = juce::Rectangle<int>(content.getX(), barTop, content.getWidth(),
                                              juce::jmin(4, barHeight));
        g.setColour(theme::red());
        g.fillRect(cap);
    }

    // dB scale, thinned so the marks never collide on a short meter. The
    // topmost mark is pushed below the bar's top edge so it cannot run into the
    // readouts above. Glyphs are cached once for the process.
    const auto& markGlyphs = dbMarkLabels();
    g.setColour(theme::dim());
    int lastLabelBottom = -10000;
    for (std::size_t i = 0; i < markGlyphs.size(); ++i) {
        const int db = theme::metrics::kDbMarks[i];
        const float proportion = (static_cast<float>(db) - kMinDb) / kDbSpan;
        const int y = yForLevel(leftBar, proportion);
        const int labelTop = juce::jlimit(barTop, juce::jmax(barTop, barBottom - 10), y - 5);
        if (labelTop < lastLabelBottom + 2) continue;
        const auto& mark = markGlyphs[i];
        mark.glyphs.draw(
            g, juce::AffineTransform::translation(
                   (float)scaleArea.getX() - mark.bounds.getX(),
                   (float)labelTop + (10.0f - mark.bounds.getHeight()) * 0.5f - mark.bounds.getY()));
        lastLabelBottom = labelTop + 10;
    }

    // Each bar is named at its foot, straight over the bar and with no plate
    // behind it: any backing turns the letters into a small level display of
    // their own, and any band or frame there reads as one.
    const int labelHeight = juce::jmin(10, barHeight);
    if (stereo && labelHeight >= 8) {
        g.setColour(theme::text());
        for (int side = 0; side < 2; ++side) {
            const auto bar = side == 0 ? leftBar : rightBar;
            const auto& lbl = side == 1 ? rightChannelLabel() : leftChannelLabel();
            const auto row = bar.withY(bar.getBottom() - labelHeight).withHeight(labelHeight);
            lbl.glyphs.draw(
                g, juce::AffineTransform::translation(
                       (float)row.getX() + ((float)row.getWidth() - lbl.bounds.getWidth()) * 0.5f
                           - lbl.bounds.getX(),
                       (float)row.getY() + ((float)row.getHeight() - lbl.bounds.getHeight()) * 0.5f
                           - lbl.bounds.getY()));
        }
    }

    g.setColour(theme::line().withAlpha(0.65f));
    g.drawRoundedRectangle(getLocalBounds().toFloat().reduced(0.5f), 2.0f, 1.0f);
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
                                   safe->repaint();
                               }
                           });
        return;
    }
    if (extraMeters != nullptr && peakRowBounds.contains(pos)) {
        setShowTruePeak(!showTruePeak());
        repaint();
    } else if (programLoudness != nullptr && loudnessRowBounds.contains(pos)
               && readoutMode() == Readout::Lufs) {
        loudnessView = static_cast<LoudnessView>((static_cast<int>(loudnessView) + 1) % 3);
        lufsGlyphs.text.clear();
        repaint();
    } else if (extraMeters != nullptr) {
        // Anywhere else, including the red marker itself, clears the latch.
        extraMeters->clearClip();
        tick();
    }
}

void LevelMeter::tick() {
    const auto now = juce::Time::getMillisecondCounter();
    const int holdMs = peakHoldMs();

    const float previousPeakL = displayedPeakL;
    const float previousPeakR = displayedPeakR;
    const float previousRmsL = displayedRmsL;
    const float previousRmsR = displayedRmsR;
    const float previousHeldL = heldPeakL;
    const float previousHeldR = heldPeakR;
    const float previousLoudness = displayedLoudness;

    // A decayed bar approaches zero asymptotically; snap it to true silence so
    // a meter with no signal stops repainting instead of redrawing forever.
    const auto snapSilent = [](float value) {
        return value < kRepaintEpsilon ? 0.0f : value;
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

    float previousTruePeak = displayedTruePeak;
    float previousCorrelation = displayedCorrelation;
    float previousIntegrated = displayedIntegrated;
    float previousRange = displayedRange;
    const bool previousClip = clipShown;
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

    // A hidden meter needs no redraw, and a still one neither: compare in
    // linear amplitude, where kRepaintEpsilon is far below one drawn pixel and
    // below the 0.1 dB step of the readouts.
    if (!isShowing()) return;
    const auto moved = [](float after, float before) {
        return !(std::abs(after - before) < kRepaintEpsilon);
    };
    if (moved(displayedPeakL, previousPeakL) || moved(displayedPeakR, previousPeakR)
        || moved(displayedRmsL, previousRmsL) || moved(displayedRmsR, previousRmsR)
        || moved(heldPeakL, previousHeldL) || moved(heldPeakR, previousHeldR)
        || std::abs(displayedLoudness - previousLoudness) >= 0.05f
        || moved(displayedTruePeak, previousTruePeak)
        || std::abs(displayedCorrelation - previousCorrelation) >= 0.01f
        || std::abs(displayedIntegrated - previousIntegrated) >= 0.05f
        || std::abs(displayedRange - previousRange) >= 0.05f
        || clipShown != previousClip)
        repaint();
}