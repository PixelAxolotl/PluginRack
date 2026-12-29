#pragma once

#include <string>

// User-visible wording that depends on what the platform's audio stack can
// actually do. Linux runs through JACK and ALSA only, so its wording avoids
// Windows Audio, ASIO and WASAPI. Windows and macOS keep their existing text.
namespace platform_ui {

inline constexpr bool showsWindowsAudioControls() noexcept {
#if defined(__linux__)
    return false;
#else
    return true;
#endif
}

inline std::string followSystemThemeLabel() {
#if defined(__linux__)
    return "Follow system";
#else
    return "Follow Windows System";
#endif
}

inline std::string themeTooltip(const std::string& themesFolder) {
#if defined(__linux__)
    return "UI colour theme. Custom JSON themes live in " + themesFolder + ".";
#else
    (void) themesFolder;
    return "UI colour theme. Custom JSON themes live in %APPDATA%\\PluginRack\\themes.";
#endif
}

inline std::string themeComboTooltip() {
#if defined(__linux__)
    return "Switch between built-in Dark, Light, Follow system, or custom JSON themes.";
#else
    return "Switch between built-in Dark, Light, Follow Windows System, or custom JSON themes.";
#endif
}

inline std::string openThemesFolderTooltip() {
#if defined(__linux__)
    return "Open the custom themes folder in the file manager.";
#else
    return "Open the custom themes folder in File Explorer.";
#endif
}

inline const char* ioPageNote() {
#if defined(__linux__)
    return "\"App audio\" inputs capture one running app through PipeWire; the app "
           "still plays on its own output. System loopback capture and per-device "
           "latency tuning are Windows-only so far.";
#else
    return "System loopback (WASAPI) is capture-only and never owns the clock. It captures "
           "the Windows default multimedia output, so playback sent to another endpoint can "
           "read silence. \"App audio\" inputs capture one running app on any output (Windows 11, or "
           "Linux with PipeWire); "
           "the app still plays on its own output unless you mute it in Windows. Restoring a "
           "rewritten endpoint format is unit-tested only.";
#endif
}

inline std::string clockBridgeHint() {
#if defined(__linux__)
    return "Capture and playback are different devices, so the read delay bridges two "
           "clocks. Put the clock on the input's interface to remove it.";
#else
    return "Capture and playback are different devices, so the read delay bridges two "
           "clocks. Put the clock on the input's interface (Force ASIO) to remove it.";
#endif
}

} // namespace platform_ui
