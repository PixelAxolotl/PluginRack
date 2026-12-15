#pragma once

#include <vector>

#include "pluginrack/DelayEffect.h"
#include "pluginrack/ReverbEffect.h"
#include "pluginrack/SaturationEffect.h"

// Pure settings -> picture data for the Reverb, Delay and Saturation editors
// and rack thumbnails. No audio, no JUCE: the UI only draws what these return.
namespace pluginrack {

// ---- Reverb ----------------------------------------------------------------

struct ReverbEarlyBar {
    float timeMs = 0.0f;  // pre-delay + the tap's own offset
    float level = 0.0f;   // 0..1 amplitude (0.88^t, sign dropped)
    float left = 0.0f;    // 0..1 weight on the left channel
    float right = 0.0f;   // 0..1 weight on the right channel
};

struct ReverbDecayProfile {
    float preDelayMs = 0.0f;
    float rt60Seconds = 0.0f;
    // Where the diffuse tail starts (after the last early reflection).
    float tailStartMs = 0.0f;
    // Time axis end: tail start + RT60.
    float totalMs = 0.0f;
    // 0 (dark, heavy damping) .. 1 (bright).
    float brightness = 1.0f;
    // 0 = mono wet .. 1 = full stereo; left/right level of the tail.
    float width = 1.0f;
    float tailLeft = 1.0f;
    float tailRight = 1.0f;
    std::vector<ReverbEarlyBar> early;  // kReverbEarlyTapCount bars, time ascending
    // Tail envelope in dB, tailPoints values from 0 dB at tailStartMs down to
    // -60 dB at tailStartMs + RT60, non-increasing.
    std::vector<float> tailDb;
};

ReverbDecayProfile reverbDecayProfile(const ReverbEffect& effect, int tailPoints = 64);

// ---- Delay -----------------------------------------------------------------

inline constexpr float kDelayRepeatFloorDb = -60.0f;
inline constexpr int kDelayMaxRepeats = 64;

enum class DelayRepeatSide { Both = 0, Left = 1, Right = 2 };

struct DelayRepeat {
    int index = 1;           // 1 = first echo
    float timeMs = 0.0f;     // index * time
    float level = 1.0f;      // linear, feedback^(index-1)
    float levelDb = 0.0f;
    DelayRepeatSide side = DelayRepeatSide::Both;
    float brightness = 1.0f; // 1 = untouched, falls with each pass through the low-pass
    float thinness = 0.0f;   // 0 = untouched, rises with each pass through the high-pass
};

// Echoes in time order, stopping once a repeat falls below -60 dB (the first
// is always present) or after kDelayMaxRepeats.
std::vector<DelayRepeat> delayRepeatProfile(const DelayEffect& effect);

// ---- Saturation ------------------------------------------------------------

// Output for one input sample of the static curve: drive, shape, output gain
// and the dry/wet mix. Tone, DC blocking and the tape low-pass are linear
// filters and are not part of a transfer curve.
float saturationTransfer(const SaturationEffect& effect, float x) noexcept;
// n >= 2 points, input evenly spaced from -1 to +1.
std::vector<float> saturationCurve(const SaturationEffect& effect, int n);

} // namespace pluginrack
