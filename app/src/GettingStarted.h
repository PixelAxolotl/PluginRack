#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "pluginrack/Scene.h"

// In-app getting-started guide: the copy, the shortcut and compatibility
// references, the safe example rigs and the policies around them. No JUCE, so
// the core test suite pins what the guide claims while MainComponent.cpp only
// renders it.
namespace guide {

// Marker file under the app data root: first-run guide dismissed. Help can
// still reopen the guide afterwards.
inline constexpr const char* kFirstRunMarker = "guide/first-run-seen";

enum class Topic { GettingStarted, Shortcuts, Compatibility, Examples };

inline std::vector<Topic> topics() {
    return {Topic::GettingStarted, Topic::Shortcuts, Topic::Compatibility,
            Topic::Examples};
}

inline const char* topicTitle(Topic topic) noexcept {
    switch (topic) {
        case Topic::GettingStarted: return "Getting started";
        case Topic::Shortcuts: return "Keyboard shortcuts";
        case Topic::Compatibility: return "Plugin compatibility";
        case Topic::Examples: return "Example rigs";
    }
    return "";
}

// What a first-run check should do. The guide is skippable, and closing or
// skipping it writes the marker so it never nags again; Help reopens it
// without touching the marker.
enum class FirstRunDecision {
    Show,                    // open the guide
    AlreadySeen,             // marker exists: nothing to do
    SuppressExistingSession, // returning user: write the marker, never greet
    SuppressThisRun,         // diagnostic run or safe mode: no marker, no retry
    WaitForRecovery          // startup recovery/decision pending: retry later
};

inline FirstRunDecision firstRunDecision(bool markerSeen, bool hasSession,
                                         bool diagnosticRun, bool safeMode,
                                         bool sessionWritesBlocked) {
    if (markerSeen) return FirstRunDecision::AlreadySeen;
    if (diagnosticRun || safeMode) return FirstRunDecision::SuppressThisRun;
    if (sessionWritesBlocked) return FirstRunDecision::WaitForRecovery;
    if (hasSession) return FirstRunDecision::SuppressExistingSession;
    return FirstRunDecision::Show;
}

// Helper and test modes have no user to read a guide, and their output would
// capture it. `--test-` covers every gated test switch; the rest are the
// helper processes and list/screenshot modes from Main.cpp.
inline bool isDiagnosticRun(const std::vector<std::string>& args) {
    for (const auto& arg : args) {
        if (arg.rfind("--test-", 0) == 0) return true;
        if (arg == "--screenshot" || arg == "--recall-probe"
            || arg == "--list-devices" || arg == "--list-plugins"
            || arg == "--scan-plugin" || arg == "--plugin-host"
            || arg == "--plugin-ui-host" || arg == "--clear-blocked-plugins")
            return true;
    }
    return false;
}

inline const char* firstRunIntro() noexcept {
    return "First run: this is the short version. Skip it now and reopen it "
           "any time from Menu > Help.";
}

struct Section {
    std::string heading;
    std::vector<std::string> lines;
};

inline std::vector<Section> gettingStartedSections() {
#if defined(__linux__)
    const char* firstAudioAdvice =
        "Start with the default device. PluginRack tries JACK first (including "
        "PipeWire's JACK layer), then ALSA. System loopback capture and "
        "per-device latency tuning are Windows-only so far.";
    const char* virtualCableAdvice =
        "Virtual cables and routing from JACK or PipeWire appear as normal devices.";
#else
    const char* firstAudioAdvice =
        "Start with the default shared WASAPI. Try Prefer exclusive mode or "
        "Force ASIO only when the default glitches and your driver supports it.";
    const char* virtualCableAdvice =
        "Virtual cables (for example VB-Audio) appear as normal devices.";
#endif
    return {
        {"1. Check the audio first",
         {"The toolbar clock line names the output that owns the clock. Wait until "
          "it shows a running clock, not \"Starting audio...\", before playing "
          "anything.",
          "Settings shows the buffer size, the latency estimate and any device "
          "errors. The latency number is an estimate until you run the round-trip "
          "measurement.",
          firstAudioAdvice}},
        {"2. Pick your devices",
         {"Click a strip's device button in Racks, Mixer or I/O to choose its input "
          "device.",
          "Outputs choose their device in I/O. One output owns the clock: keep "
          "that one on the device you trust.",
          "A strip with no device is silent, not broken.",
          virtualCableAdvice}},
        {"3. Stay quiet while you wire",
         {"Mute every output before you connect or re-route anything. The M button "
          "on an output strip is the safe switch.",
          "Unmute one output at a time and raise its fader slowly.",
          "A microphone routed to speakers you can hear is the shortest path to "
          "feedback. Use headphones while setting up."}},
        {"4. Build the mix",
         {"Each channel has trim, gain, pan, mute, solo and a chain of built-in "
          "effects and VST3 inserts.",
          "Route a channel with the send chips in Racks, or wire it on the Patches "
          "canvas.",
          "Double-click a strip to jump to its Racks page."}},
        {"5. Examples and saves",
         {"Example rigs load muted: nothing is heard until you unmute an output.",
          "Loading an example asks first and keeps your previous rig as one-level "
          "undo (Scene > Restore Scene Before Last Load).",
          "Save names your session; the autosave keeps the last one for crash "
          "recovery."}},
    };
}

struct Shortcut {
    std::string keys;
    std::string action;
};

inline std::vector<Shortcut> shortcuts() {
    return {
        {"Tab / Shift+Tab", "Move focus between controls."},
        {"Arrow keys", "Move in lists and menus; adjust a focused slider or combo box."},
        {"Enter", "Press the focused button, confirm a dialog, load the selected save, or activate the focused row."},
        {"Escape", "Cancel a dialog or close a menu."},
        {"Space", "Activate the selected snapshot on the Saves page."},
        {"F2", "Rename the selected save on the Saves page."},
        {"Delete / Backspace", "Delete the selected save on the Saves page (asks first)."},
        {"Double-click a strip", "Jump to that strip's Racks page."},
        {"Double-click a knob", "Reset it to its default value when it has one."},
        {"Right-click a strip's device button", "Rename the strip or change its colour."},
        {"Right-click a dial without a value box", "Type an exact value."},
        {"Click a plugin card", "Open its editor."},
        {"Double-click a Mixer plugin card", "Open the editor in the Racks bay."},
        {"Drag a card's six-dot grip", "Reorder the insert chain."},
        {"A card's bypass / remove buttons", "Bypass or remove that plugin."},
    };
}

inline const char* shortcutsNote() noexcept {
    return "There are no global hotkeys: keys act on the focused control.";
}

enum class Support { Verified, Unknown };

inline const char* supportLabel(Support support) noexcept {
    return support == Support::Verified ? "Verified" : "Unknown";
}

struct CompatibilityItem {
    std::string item;
    Support support = Support::Unknown;
    std::string note;
};

inline std::vector<CompatibilityItem> compatibility() {
    return {
#if defined(__linux__)
        {"Linux x64 (experimental)", Support::Unknown,
         "Runs through JACK (including PipeWire's JACK layer) or ALSA, preferring "
         "JACK; plugin DSP and editors run in crash-isolated child processes."},
#else
        {"Windows 10 and 11, x64", Support::Verified,
         "The only tested desktop target."},
#endif
        {"VST3 plugins", Support::Verified,
         "Hosted in isolated child processes by default; VST2 hosting is disabled."},
        {"Plugin crash or hang", Support::Verified,
         "The slot falls back to dry audio and reports the error while the session "
         "keeps playing."},
        {"Saves and scenes", Support::Verified,
         "Scene versions 1-20 migrate on load; files written by newer builds are "
         "rejected instead of guessed."},
#if defined(__linux__)
        {"JACK and ALSA", Support::Unknown,
         "The Linux audio paths: JACK (including PipeWire's JACK layer) is "
         "preferred, then ALSA. System loopback capture and per-device latency "
         "tuning are Windows-only so far."},
        {"Virtual cables", Support::Unknown,
         "Routing through JACK or PipeWire appears as normal devices."},
        {"Bluetooth and USB headsets", Support::Unknown,
         "Depends on the driver and sound server; test the device before relying "
         "on it."},
#else
        {"WASAPI shared mode", Support::Verified,
         "The default path for inputs, outputs and system loopback."},
        {"Virtual cables (VB-Audio and similar)", Support::Verified,
         "They are ordinary Windows devices to the app. PluginRack's own virtual "
         "endpoints are reserved, not implemented."},
        {"ASIO", Support::Unknown,
         "Available only when the build found the ASIO headers; behaviour depends "
         "on the driver."},
        {"Bluetooth and USB headsets", Support::Unknown,
         "Depends on the driver: shared mode usually works, exclusive mode often "
         "does not."},
#endif
        {"Third-party plugins", Support::Unknown,
         "Every VST3 is different. A fault is contained, but a plugin can still "
         "fail to load or sound wrong."},
#if defined(__linux__)
        {"Windows and macOS", Support::Unknown,
         "The Windows build is the supported desktop target; the macOS desktop "
         "app is untested."},
#else
        {"macOS and Linux", Support::Unknown,
         "The core builds there; the desktop app is untested."},
#endif
        {"Network drives for saves or recordings", Support::Unknown,
         "Not tested. Record to a fast local disk."},
        {"Unusual sample rates and buffer sizes", Support::Unknown,
         "Negotiated with the device; extreme combinations cost CPU and are not "
         "soak-tested."},
    };
}

struct ExampleRig {
    std::string name;
    std::string summary;
    pluginrack::Scene scene;
};

namespace detail {

inline pluginrack::Channel exampleChannel(std::uint32_t id, const char* name,
                                          pluginrack::ChannelLayout layout) {
    pluginrack::Channel channel;
    channel.id = id;
    channel.name = name;
    channel.layout = layout;
    channel.inputChannels = layout == pluginrack::ChannelLayout::Mono
                                ? std::vector<int>{0}
                                : std::vector<int>{0, 1};
    for (auto& effect : channel.effects) effect.bypassed = true;
    return channel;
}

inline pluginrack::Output exampleOutput(std::uint32_t id, const char* name) {
    pluginrack::Output output;
    output.id = id;
    output.name = name;
    output.layout = pluginrack::ChannelLayout::Stereo;
    output.muted = true; // the point of an example: silent until the user unmutes
    return output;
}

inline void routeEverything(const std::vector<pluginrack::Channel>& channels,
                            const std::vector<pluginrack::Output>& outputs,
                            std::vector<pluginrack::Route>& routes) {
    for (const auto& channel : channels) {
        for (const auto& output : outputs) {
            pluginrack::Route route;
            route.channelId = channel.id;
            route.outputId = output.id;
            route.sendGainDb = 0.0f;
            routes.push_back(route);
        }
    }
}

} // namespace detail

// Streaming: voice, game and music on separate channels, monitoring on
// headphones and a separate stream output. Everything starts muted.
inline pluginrack::Scene streamingExample() {
    pluginrack::Scene scene;
    scene.name = "Streaming example";
    scene.channels = {
        detail::exampleChannel(1, "Mic", pluginrack::ChannelLayout::Mono),
        detail::exampleChannel(2, "Game", pluginrack::ChannelLayout::Stereo),
        detail::exampleChannel(3, "Music", pluginrack::ChannelLayout::Stereo),
    };
    scene.outputs = {
        detail::exampleOutput(1, "Headphones"),
        detail::exampleOutput(2, "Stream Out"),
    };
    detail::routeEverything(scene.channels, scene.outputs, scene.routes);
    return scene;
}

// Podcast: host and guest on their own mics plus a music bed, recorded and
// monitored separately. Everything starts muted.
inline pluginrack::Scene podcastExample() {
    pluginrack::Scene scene;
    scene.name = "Podcast example";
    scene.channels = {
        detail::exampleChannel(1, "Host Mic", pluginrack::ChannelLayout::Mono),
        detail::exampleChannel(2, "Guest Mic", pluginrack::ChannelLayout::Mono),
        detail::exampleChannel(3, "Music Bed", pluginrack::ChannelLayout::Stereo),
    };
    scene.outputs = {
        detail::exampleOutput(1, "Headphones"),
        detail::exampleOutput(2, "Recording Out"),
    };
    detail::routeEverything(scene.channels, scene.outputs, scene.routes);
    return scene;
}

inline std::vector<ExampleRig> exampleRigs() {
    return {
        {"Streaming",
         "Mic, game and music feed headphones and a stream output. Every output "
         "starts muted: unmute headphones first.",
         streamingExample()},
        {"Podcast",
         "Host mic, guest mic and a music bed feed headphones and a recording "
         "output. Every output starts muted: unmute headphones first.",
         podcastExample()},
    };
}

// What a request to open an example may do. There is deliberately no
// "load now" answer: replacing the rig always asks first, and never overlaps a
// scene restore. The restore keeps the replaced rig as one-level undo.
// An example replaces the session and clears its save identity, so it is
// refused while session writes are blocked (safe mode, recovery pending);
// outside those it stays allowed.
enum class ExampleRequest { Confirm, RefuseController, RefuseLoading, RefuseWriteBlocked };

inline ExampleRequest exampleRequest(bool isController, bool sessionWritesBlocked,
                                     bool sceneLoading) noexcept {
    if (isController) return ExampleRequest::RefuseController;
    if (sessionWritesBlocked) return ExampleRequest::RefuseWriteBlocked;
    if (sceneLoading) return ExampleRequest::RefuseLoading;
    return ExampleRequest::Confirm;
}

} // namespace guide
