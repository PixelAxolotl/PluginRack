#pragma once

#include <cstddef>
#include <cstdint>

namespace pluginrack {

// Largest scene file the loader accepts. One constant so the GUI, the
// headless renderer and the tests cannot drift apart.
inline constexpr std::int64_t kMaxSceneFileBytes = 8 * 1024 * 1024;
// A document holds one base plus up to 32 scenes, so its cap is larger. The
// writer checks this before touching disk; otherwise a save could succeed and
// the next load refuse it.
inline constexpr std::int64_t kMaxSceneDocumentBytes = 64 * 1024 * 1024;
// One insert's plugin state is a base64 string carried through the child-DSP
// control section. The validator uses the same cap the host refuses to load,
// so a save can never succeed and then fail on the next open.
inline constexpr int kMaxPluginStateBase64Chars = 1024 * 1024;

// Bus caps shared by the validator and both engines, so the engine refuses to
// create what the validator would reject on the next load.
inline constexpr std::size_t kMaxBuses = 16;
// Strip caps, same rule: "+ Out" and "+ Ch" used to exceed them, and the
// scene then failed validation so every autosave was refused.
inline constexpr std::size_t kMaxOutputs = 32;
inline constexpr std::size_t kMaxChannels = 64;
inline constexpr std::size_t kMaxBusSends = 1024;
inline constexpr std::size_t kMaxBusRoutes = 512;
inline constexpr std::size_t kMaxBusBusSends = 512;
// Channel -> output routes; lent to the live engine so connectSend cannot
// exceed what the validator accepts.
inline constexpr std::size_t kMaxRoutes = 1024;

} // namespace pluginrack
