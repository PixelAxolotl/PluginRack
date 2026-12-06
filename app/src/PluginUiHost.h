#pragma once

#include <JuceHeader.h>

#include "PluginHostIpc.h"

// Child-process entry point for an out-of-process plugin editor (stability
// isolation, UI side).
//
// This is the whole UI-host side: main() calls run() for --plugin-ui-host,
// the plugin instance and its editor are created here on the message thread,
// the editor window is embedded into the app's window with SetParent, and a
// message-thread timer services the commands the app publishes in the shared
// UiSection. No audio device is ever opened here: all DSP stays in the audio
// host (RestrictedHost) or in-process, so this process never contends for
// ASIO and never renders a block.
//
// The app-side half will live in the UI client (Task 7); the shared payload
// layouts are in PluginIpcLayout.h and PluginHostIpc.h. Keeping this file
// separate is deliberate: only this process runs editor code, so only this
// process dies when an editor faults.
class PluginUiHost {
public:
    // Creates the editor for the whole process lifetime, embeds it when the
    // launch names a parent, services commands until close, then returns the
    // process exit code. Message thread only: JUCE creates editors there, and
    // every Win32 window call below must run there too.
    static int run(const pluginHostIpc::UiLaunch& launch);

private:
    PluginUiHost() = delete;
};
