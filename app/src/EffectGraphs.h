#pragma once

#include <JuceHeader.h>

#include <pluginrack/DelayEffect.h>
#include <pluginrack/EffectVisuals.h>
#include <pluginrack/ReverbEffect.h>
#include <pluginrack/SaturationEffect.h>
#include <pluginrack/SaturationMeter.h>

// Pictures of the built-in Reverb, Delay and Saturation drawn purely from
// their settings (the maths lives in core/EffectVisuals.h). The same draw
// functions serve the large editor graph and the small rack-card thumbnail;
// `compact` drops the text. UNCOMPILED: written on Linux without JUCE.
namespace effectgraphs {

// Early reflections as bars above (left) and below (right) a centre line,
// then the tail as a mirrored fading envelope. Bar and tail colour runs from
// amber (dark, heavy damping) to cyan (bright).
void drawReverb(juce::Graphics& g, juce::Rectangle<float> area,
                const pluginrack::ReverbEffect& effect, bool compact);
// One bar per echo: left up, right down, both sides for a plain delay; bar
// colour warms with the low-pass and shifts violet with the high-pass.
void drawDelay(juce::Graphics& g, juce::Rectangle<float> area,
               const pluginrack::DelayEffect& effect, bool compact);
// Input (x) against output (y) of the drive curve, with the unity line behind.
// A moving dot at (live input, live output) with a short fading tail, like the
// compressor's. `trail` is null or empty when there is no live level.
void drawSaturation(juce::Graphics& g, juce::Rectangle<float> area,
                    const pluginrack::SaturationEffect& effect, bool compact,
                    const pluginrack::SaturationTrail* trail);

// Large version for the editor windows; read-only.
class EffectGraphComponent final : public juce::Component {
public:
    EffectGraphComponent() { setInterceptsMouseClicks(false, false); }

    void showReverb(const pluginrack::ReverbEffect& e) { kind = Kind::Reverb; reverb = e; repaint(); }
    void showDelay(const pluginrack::DelayEffect& e) { kind = Kind::Delay; delay = e; repaint(); }
    void showSaturation(const pluginrack::SaturationEffect& e) { kind = Kind::Saturation; saturation = e; repaint(); }
    // Feed the newest input/output peaks (linear) at the repaint rate.
    void setLiveLevels(const pluginrack::SaturationLevels& levels) {
        const auto point = pluginrack::saturationLivePoint(levels);
        if (!point.valid && trail.size() == 0) return;
        trail.push(point);
        repaint();
    }

    void paint(juce::Graphics& g) override;

private:
    enum class Kind { None, Reverb, Delay, Saturation };
    Kind kind = Kind::None;
    pluginrack::ReverbEffect reverb;
    pluginrack::DelayEffect delay;
    pluginrack::SaturationEffect saturation;
    pluginrack::SaturationTrail trail;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(EffectGraphComponent)
};

} // namespace effectgraphs
