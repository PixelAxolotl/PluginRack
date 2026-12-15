#pragma once

namespace pluginrack {

// Recording plays a recorded WAV (Channel::playbackFile) instead of a device.
enum class SourceKind { Hardware, SystemLoopback, VirtualInput, Recording };
enum class OutputKind { Physical, VirtualOutput };
enum class ChannelLayout { Mono, Stereo };

} // namespace pluginrack
