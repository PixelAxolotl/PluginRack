#pragma once

#include <vector>

#include "pluginrack/Scene.h"
#include "pluginrack/SceneAvailability.h"

#include "pluginrack/PluginHost.h"

namespace pluginrack {

// Renders a mono sine (amplitude * sin(2*pi*toneHz*t)) through the engine
// block by block and returns one interleaved stereo buffer per output,
// each holding numFrames frames. Stopped channels and disabled outputs
// from availability render as silence. Throws std::runtime_error when the
// scene cannot be prepared.
//
// Inserts run through `factory` when it is not null. Without a factory, a
// scene with any non-bypassed insert throws instead of rendering dry; when
// the factory fails to create an insert, the render throws instead of
// quietly dropping it.
std::vector<std::vector<float>> renderSine(const Scene& scene,
                                           const SceneAvailability& availability,
                                           float toneHz, float amplitude,
                                           int numFrames,
                                           IPluginFactory* factory = nullptr);

} // namespace pluginrack
