#pragma once

// Shared memory layout between PluginRack and the restricted plugin host.
// One stereo block of floats, plus a header that carries the current block
// size and a sequence counter. The host runs the plugin on the copied audio
// and flips the sequence counter when the block is done, so the app can tell
// a live host from a stuck one.
//
// Wake-ups travel over two named auto-reset events derived from the channel
// name: the app signals "request" after publishing a block, and the host
// signals "response" after acking it. Events wake the waiter immediately, so
// the hand-off does not depend on the system timer resolution (Windows 11
// drops a background process's 1 ms request to the default 15.6 ms tick).
//
// Seamlessness rule: submitAudioBlock blocks until the host has acked the
// previous block, so the single shared block can never be overwritten
// while the host is still producing from it. If the host does not answer
// within the budget, the caller (PluginHost::processBlock) leaves the block
// DRY for that callback. It must not render the in-process instance instead:
// that instance has had no input all session, so switching to it would be a
// silent audible discontinuity with stale meters (see the fault containment
// spec, docs/superpowers/specs/2026-11-13-fault-containment-ipc.md §3.2).
// The caller must NOT have mutated its live buffer and must NOT have consumed
// the block, so it copies the range into a per-slot scratch first.

#include <JuceHeader.h>

#include <cstdint>

#include "PluginIpcLayout.h"

namespace pluginHostIpc {

inline juce::String sharedNameFor(const juce::String& pluginPath) {
    // A short base name: lower-case hex of a simple hash, no filesystem
    // characters, so it is safe as a Win32 shared-memory name. Callers must
    // append a per-instance discriminator: a scene can host the same plugin
    // file in more than one slot.
    juce::String hex = juce::String::toHexString(pluginPath.hashCode());
    return "PluginRackHost-" + hex;
}

// Both processes derive the event names from the channel name that is already
// passed on the host command line, so a name can never drift between them.
inline juce::String requestEventNameFor(const juce::String& channelName) {
    return channelName + "-req";
}

inline juce::String responseEventNameFor(const juce::String& channelName) {
    return channelName + "-rsp";
}

// Control channel wake-ups. Kept separate from the audio pair so a blocked
// state request can never delay an audio callback (and vice versa). Parameter
// traffic has no event of its own: the app flushes its ring before publishing
// a block, and the host flushes its ring before acking one.
inline juce::String controlRequestEventNameFor(const juce::String& channelName) {
    return channelName + "-ctl-req";
}

inline juce::String controlResponseEventNameFor(const juce::String& channelName) {
    return channelName + "-ctl-rsp";
}

// Shared-section names, derived the same way as the events: the app creates
// them, the host opens them, and a name can never drift between the two.
inline juce::String paramSectionNameFor(const juce::String& channelName) {
    return channelName + "-param";
}

inline juce::String controlSectionNameFor(const juce::String& channelName) {
    return channelName + "-ctl";
}

// Command-line protocol. The app builds these arguments (PluginProcessHost),
// the host process parses them (Main), and both need the same switches and
// positions, so the layout lives here rather than in either side's code.
inline constexpr const char* kHostSwitch = "--plugin-host";
inline constexpr const char* kScanSwitch = "--scan-plugin";
inline constexpr const char* kUiHostSwitch = "--plugin-ui-host";

struct HostLaunch {
    juce::File pluginFile;
    int uniqueId = 0;
    juce::String channelName;
    juce::String state; // empty: the app pushes it over the control channel
    double sampleRate = 48000.0;
    int blockSize = 256;

    // Order: file, unique id, channel name, state, sample rate, block size.
    // The channel name is never empty, so the host always finds its sections.
    // State travels as "-" because a megabyte of base64 does not fit on a
    // Windows command line (32767 characters).
    juce::StringArray toArguments(const juce::String& executablePath) const {
        return {executablePath,
                kHostSwitch,
                pluginFile.getFullPathName(),
                juce::String(uniqueId),
                channelName,
                state.isEmpty() ? juce::String("-") : state,
                juce::String(sampleRate, 3),
                juce::String(blockSize)};
    }

    static HostLaunch parse(const juce::StringArray& args) {
        HostLaunch launch;
        const int index = args.indexOf(kHostSwitch);
        if (index < 0) return launch;

        const auto at = [&args](int i) {
            return i < args.size() ? args[i].unquoted() : juce::String{};
        };
        launch.pluginFile = juce::File(at(index + 1));
        launch.uniqueId = at(index + 2).getIntValue();
        launch.channelName = at(index + 3);
        launch.state = at(index + 4);
        if (launch.state == "-") launch.state = {};
        const double rate = at(index + 5).getDoubleValue();
        if (rate > 0.0) launch.sampleRate = rate;
        const int block = at(index + 6).getIntValue();
        if (block > 0) launch.blockSize = block;
        return launch;
    }

    bool isValid() const { return pluginFile.getFullPathName().isNotEmpty(); }
};

// Launch arguments for the out-of-process editor host. Order: file, unique
// id, channel name, parent HWND. The channel name is never empty, so the UI
// host always finds its sections; the parent HWND travels as a decimal
// integer ("-" when null, mirroring the empty-string convention above).
struct UiLaunch {
    juce::File pluginFile;
    int uniqueId = 0;
    juce::String channelName;
    void* parentHwnd = nullptr;

    juce::StringArray toArguments(const juce::String& executablePath) const {
        const auto hwndText = parentHwnd == nullptr
                                  ? juce::String("-")
                                  : juce::String(static_cast<juce::int64>(
                                        reinterpret_cast<std::uintptr_t>(parentHwnd)));
        return {executablePath,
                kUiHostSwitch,
                pluginFile.getFullPathName(),
                juce::String(uniqueId),
                channelName.isEmpty() ? juce::String("-") : channelName,
                hwndText};
    }

    static UiLaunch parse(const juce::StringArray& args) {
        UiLaunch launch;
        const int index = args.indexOf(kUiHostSwitch);
        if (index < 0) return launch;

        const auto at = [&args](int i) {
            return i < args.size() ? args[i].unquoted() : juce::String{};
        };
        launch.pluginFile = juce::File(at(index + 1));
        launch.uniqueId = at(index + 2).getIntValue();
        launch.channelName = at(index + 3);
        if (launch.channelName == "-") launch.channelName = {};
        const juce::String hwndText = at(index + 4);
        if (hwndText.isNotEmpty() && hwndText != "-") {
            const auto bits =
                static_cast<std::uintptr_t>(static_cast<std::uint64_t>(hwndText.getLargeIntValue()));
            launch.parentHwnd = reinterpret_cast<void*>(bits);
        }
        return launch;
    }

    bool isValid() const { return pluginFile.getFullPathName().isNotEmpty(); }
};

} // namespace pluginHostIpc
