#include "EffectGraphs.h"

#include <algorithm>
#include <cmath>

#include "Theme.h"

namespace effectgraphs {

namespace {

constexpr float kEarlyZoneFraction = 0.32f; // share of the width for pre-delay + early bars
constexpr float kDelayFloorDb = -60.0f;

juce::String msText(float ms) {
    return ms >= 1000.0f ? juce::String(ms / 1000.0f, 2) + " s" : juce::String(juce::roundToInt(ms)) + " ms";
}

void drawFrame(juce::Graphics& g, juce::Rectangle<float> area) {
    g.setColour(theme::bg());
    g.fillRoundedRectangle(area, 2.0f);
}

} // namespace

void drawReverb(juce::Graphics& g, juce::Rectangle<float> area,
                const pluginrack::ReverbEffect& effect, bool compact) {
    drawFrame(g, area);
    const auto profile = pluginrack::reverbDecayProfile(effect, compact ? 32 : 96);
    auto plot = area.reduced(compact ? 3.0f : 10.0f, compact ? 3.0f : 10.0f);
    if (!compact) plot.removeFromBottom(14.0f);
    if (plot.getWidth() < 8.0f || plot.getHeight() < 8.0f) return;

    const float midY = plot.getCentreY();
    const float halfH = plot.getHeight() * 0.5f;
    // Two zones: the first ~250 ms (pre-delay + reflections) get a third of
    // the width so the 12 bars stay readable next to a multi-second tail.
    const float earlyEndMs = std::max(60.0f, profile.tailStartMs + 10.0f);
    const float earlyW = plot.getWidth() * kEarlyZoneFraction;
    const auto xOfMs = [&](float ms) {
        if (ms <= earlyEndMs) return plot.getX() + earlyW * ms / earlyEndMs;
        const float tailSpan = std::max(1.0f, profile.totalMs - earlyEndMs);
        return plot.getX() + earlyW + (plot.getWidth() - earlyW) * (ms - earlyEndMs) / tailSpan;
    };
    // Dark tail = amber, bright tail = cyan.
    const auto colour = theme::amber().interpolatedWith(theme::cyan(), profile.brightness);

    g.setColour(theme::border());
    g.drawHorizontalLine(juce::roundToInt(midY), plot.getX(), plot.getRight());
    g.setColour(theme::border().withAlpha(0.6f));
    g.drawVerticalLine(juce::roundToInt(plot.getX() + earlyW), plot.getY(), plot.getBottom());

    // Pre-delay: dry hit at 0 ms, then the gap.
    g.setColour(theme::text().withAlpha(0.8f));
    g.fillRect(plot.getX(), midY - halfH * 0.9f, 2.0f, halfH * 1.8f);
    if (profile.preDelayMs > 0.5f) {
        g.setColour(theme::dim().withAlpha(0.4f));
        g.fillRect(plot.getX() + 2.0f, midY - 1.0f, xOfMs(profile.preDelayMs) - plot.getX() - 2.0f, 2.0f);
    }

    // Tail: mirrored envelope, linear in dB (0 dB at the start, -60 dB at RT60).
    const float tailX0 = xOfMs(profile.tailStartMs);
    const float tailX1 = plot.getRight();
    const int points = static_cast<int>(profile.tailDb.size());
    const auto tailX = [&](int i) {
        return tailX0 + (tailX1 - tailX0) * static_cast<float>(i) / static_cast<float>(points - 1);
    };
    const auto tailH = [&](int i) {
        return halfH * 0.7f * std::max(0.0f, 1.0f + profile.tailDb[static_cast<std::size_t>(i)] / 60.0f);
    };
    // sign +1 = left lane (up), -1 = right lane (down); scale 1 = full tail.
    const auto laneShape = [&](float sign, float scale) {
        juce::Path lane;
        lane.startNewSubPath(tailX(0), midY);
        for (int i = 0; i < points; ++i) lane.lineTo(tailX(i), midY - sign * tailH(i) * scale);
        lane.lineTo(tailX(points - 1), midY);
        lane.closeSubPath();
        return lane;
    };
    for (float sign : {1.0f, -1.0f}) {
        const auto lane = laneShape(sign, 1.0f);
        g.setColour(colour.withAlpha(0.28f));
        g.fillPath(lane);
        g.setColour(colour.withAlpha(0.8f));
        g.strokePath(lane, juce::PathStrokeType(1.0f));
        // Width: the share of each side that bleeds into the other lane.
        // Mono wet (width 0) overlaps completely, full stereo not at all.
        if (profile.tailRight > 0.001f) {
            g.setColour(theme::text().withAlpha(0.25f));
            g.fillPath(laneShape(-sign, profile.tailRight * 2.0f));
        }
    }

    // Early reflections: left weight up, right weight down.
    const float barW = compact ? 2.0f : 3.0f;
    for (const auto& bar : profile.early) {
        const float x = xOfMs(bar.timeMs);
        if (bar.left > 0.0f) {
            const float h = halfH * 0.9f * bar.level * bar.left;
            g.setColour(colour);
            g.fillRect(x - barW * 0.5f, midY - h, barW, h);
        }
        if (bar.right > 0.0f) {
            const float h = halfH * 0.9f * bar.level * bar.right;
            g.setColour(colour.withMultipliedAlpha(0.75f));
            g.fillRect(x - barW * 0.5f, midY, barW, h);
        }
    }

    if (!compact) {
        g.setColour(theme::dim());
        g.setFont(juce::Font(juce::FontOptions(11.0f)));
        const auto labels = area.reduced(10.0f, 2.0f).removeFromBottom(14.0f);
        g.drawText("pre-delay " + msText(profile.preDelayMs), labels, juce::Justification::centredLeft, false);
        g.drawText("RT60 " + juce::String(profile.rt60Seconds, 2) + " s", labels, juce::Justification::centred, false);
        g.drawText(profile.width < 0.05f ? "mono" : "stereo " + juce::String(juce::roundToInt(profile.width * 100.0f)) + " %",
                   labels, juce::Justification::centredRight, false);
    }
}

void drawDelay(juce::Graphics& g, juce::Rectangle<float> area,
               const pluginrack::DelayEffect& effect, bool compact) {
    drawFrame(g, area);
    const auto repeats = pluginrack::delayRepeatProfile(effect);
    auto plot = area.reduced(compact ? 3.0f : 10.0f, compact ? 3.0f : 10.0f);
    if (!compact) plot.removeFromBottom(14.0f);
    if (repeats.empty() || plot.getWidth() < 8.0f || plot.getHeight() < 8.0f) return;

    const float midY = plot.getCentreY();
    const float halfH = plot.getHeight() * 0.5f;
    const float spanMs = std::max(1.0f, repeats.back().timeMs * 1.04f);
    const auto xOfMs = [&](float ms) { return plot.getX() + 2.0f + (plot.getWidth() - 4.0f) * ms / spanMs; };

    g.setColour(theme::border());
    g.drawHorizontalLine(juce::roundToInt(midY), plot.getX(), plot.getRight());

    // The dry input at t = 0.
    g.setColour(theme::text().withAlpha(0.8f));
    g.fillRect(plot.getX(), midY - halfH * 0.9f, 2.0f, halfH * 1.8f);

    const float barW = compact ? 3.0f : 6.0f;
    for (const auto& r : repeats) {
        const float x = xOfMs(r.timeMs);
        // Cyan untouched; the low-pass warms it, the high-pass shifts it violet.
        auto colour = theme::cyan().interpolatedWith(theme::amber(), 1.0f - r.brightness);
        colour = colour.interpolatedWith(theme::violet(), r.thinness);
        const float h = halfH * 0.9f * r.level;
        if (r.side != pluginrack::DelayRepeatSide::Right) {
            g.setColour(colour);
            g.fillRect(x - barW * 0.5f, midY - h, barW, h);
        }
        if (r.side != pluginrack::DelayRepeatSide::Left) {
            g.setColour(colour.withMultipliedAlpha(0.85f));
            g.fillRect(x - barW * 0.5f, midY, barW, h);
        }
    }

    if (!compact) {
        g.setColour(theme::dim());
        g.setFont(juce::Font(juce::FontOptions(11.0f)));
        const auto labels = area.reduced(10.0f, 2.0f).removeFromBottom(14.0f);
        g.drawText(msText(effect.timeMs) + " per repeat", labels, juce::Justification::centredLeft, false);
        g.drawText(juce::String(static_cast<int>(repeats.size())) + " repeats above " + juce::String(juce::roundToInt(kDelayFloorDb)) + " dB",
                   labels, juce::Justification::centred, false);
        g.drawText(effect.pingPong ? "ping-pong: left up, right down" : "both sides", labels,
                   juce::Justification::centredRight, false);
    }
}

void drawSaturation(juce::Graphics& g, juce::Rectangle<float> area,
                    const pluginrack::SaturationEffect& effect, bool compact,
                    const pluginrack::SaturationTrail* trail) {
    drawFrame(g, area);
    auto plot = area.reduced(compact ? 3.0f : 10.0f, compact ? 3.0f : 10.0f);
    if (!compact) plot.removeFromBottom(14.0f);
    // Square plot, centred, so input and output share one scale.
    const float side = std::min(plot.getWidth(), plot.getHeight());
    if (side < 8.0f) return;
    plot = plot.withSizeKeepingCentre(side, side);

    const auto curve = pluginrack::saturationCurve(effect, compact ? 48 : 160);
    float peak = 1.0f;
    for (float v : curve) peak = std::max(peak, std::abs(v));
    const float yMax = std::min(4.0f, std::ceil(peak * 4.0f) / 4.0f);
    const auto toX = [&](float x) { return plot.getCentreX() + x * plot.getWidth() * 0.5f; };
    const auto toY = [&](float y) { return plot.getCentreY() - y / yMax * plot.getHeight() * 0.5f; };

    g.setColour(theme::border());
    g.drawRect(plot, 1.0f);
    g.drawHorizontalLine(juce::roundToInt(plot.getCentreY()), plot.getX(), plot.getRight());
    g.drawVerticalLine(juce::roundToInt(plot.getCentreX()), plot.getY(), plot.getBottom());
    // 0 dBFS in / out lines.
    g.setColour(theme::border().withAlpha(0.5f));
    for (float edge : {-1.0f, 1.0f}) {
        g.drawVerticalLine(juce::roundToInt(toX(edge)), plot.getY(), plot.getBottom());
        g.drawHorizontalLine(juce::roundToInt(toY(edge)), plot.getX(), plot.getRight());
    }
    // Unity (no processing) line.
    g.setColour(theme::dim().withAlpha(0.6f));
    g.drawLine(toX(-1.0f), toY(-1.0f), toX(1.0f), toY(1.0f), 1.0f);

    // Tone cannot be drawn on a static curve: tint the line (darker = amber,
    // brighter = cyan) so the setting is still visible.
    const auto colour = theme::amber().interpolatedWith(theme::cyan(), juce::jlimit(0.0f, 1.0f, effect.tone * 0.5f + 0.5f));
    juce::Path path;
    for (std::size_t i = 0; i < curve.size(); ++i) {
        const float x = -1.0f + 2.0f * static_cast<float>(i) / static_cast<float>(curve.size() - 1);
        const float y = juce::jlimit(-yMax, yMax, curve[i]);
        if (i == 0) path.startNewSubPath(toX(x), toY(y));
        else path.lineTo(toX(x), toY(y));
    }
    g.setColour(colour);
    g.strokePath(path, juce::PathStrokeType(compact ? 1.5f : 2.5f, juce::PathStrokeType::curved,
                                            juce::PathStrokeType::rounded));

    const bool hasLive = trail != nullptr && trail->size() > 0 && !effect.bypassed;
    if (hasLive) {
        const float r = compact ? 2.5f : 4.0f;
        const int newest = trail->size() - 1;
        for (int i = 0; i <= newest; ++i) {
            const auto& point = trail->at(i);
            const float y = juce::jlimit(-yMax, yMax, point.y);
            const bool head = i == newest;
            const float fade = head ? 1.0f : 0.5f * static_cast<float>(i + 1) / static_cast<float>(newest + 1);
            const float rr = head ? r : r * (0.5f + 0.3f * fade);
            g.setColour((head ? theme::text() : colour).withAlpha(fade));
            g.fillEllipse(toX(point.x) - rr, toY(y) - rr, rr * 2.0f, rr * 2.0f);
        }
    }

    if (!compact) {
        static const char* const kNames[] = {"Soft Clip", "Tube", "Tape"};
        const int ci = juce::jlimit(0, 2, static_cast<int>(effect.curve));
        g.setColour(theme::dim());
        g.setFont(juce::Font(juce::FontOptions(11.0f)));
        const auto labels = area.reduced(10.0f, 2.0f).removeFromBottom(14.0f);
        g.drawText(juce::String(kNames[ci]) + ", drive " + juce::String(effect.driveDb, 1) + " dB",
                   labels, juce::Justification::centredLeft, false);
        if (hasLive) {
            const auto& live = trail->at(trail->size() - 1);
            g.drawText("in " + juce::String(live.inputDb, 1) + " dB, out "
                           + (live.outputDb > -99.0f ? juce::String(live.outputDb, 1) + " dB" : juce::String("-inf")),
                       labels, juce::Justification::centred, false);
        } else {
            g.drawText("input (x) vs output (y)", labels, juce::Justification::centred, false);
        }
        g.drawText("tone " + juce::String(juce::roundToInt(effect.tone * 100.0f)) + " %, mix "
                       + juce::String(juce::roundToInt(effect.mix * 100.0f)) + " %",
                   labels, juce::Justification::centredRight, false);
    }
}

void EffectGraphComponent::paint(juce::Graphics& g) {
    const auto bounds = getLocalBounds().toFloat();
    g.setColour(theme::control());
    g.fillRoundedRectangle(bounds, 4.0f);
    g.setColour(theme::border());
    g.drawRoundedRectangle(bounds.reduced(0.5f), 4.0f, 1.0f);
    const auto inner = bounds.reduced(2.0f);
    switch (kind) {
        case Kind::Reverb: drawReverb(g, inner, reverb, false); break;
        case Kind::Delay: drawDelay(g, inner, delay, false); break;
        case Kind::Saturation: drawSaturation(g, inner, saturation, false, &trail); break;
        case Kind::None: break;
    }
}

} // namespace effectgraphs
