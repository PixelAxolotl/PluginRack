#pragma once

#include <string>

// Device-name rules for the WASAPI loopback capture type. Two kinds of device
// share the type: the whole-system tap and one tap per application. The
// application name carries the executable file name so a saved scene can find
// the same app again after a restart. JUCE- and Windows-free so the app tests
// pin it.
namespace wasapiloopback {

inline constexpr const char* kSystemName = "System loopback (WASAPI)";
inline constexpr const char* kAppPrefix = "App audio: ";
// The suffix names the audio system that serves the tap. A scene saved on one
// platform loads on the other with the app shown as a missing device.
inline constexpr const char* kAppSuffixWindows = " (WASAPI)";
inline constexpr const char* kAppSuffixLinux = " (PipeWire)";
#if defined(_WIN32)
inline constexpr const char* kAppSuffix = kAppSuffixWindows;
#else
inline constexpr const char* kAppSuffix = kAppSuffixLinux;
#endif

inline std::string appDeviceName(const std::string& exeName) {
    return std::string(kAppPrefix) + exeName + kAppSuffix;
}

// Returns the executable name inside an app device name, or an empty string
// when `name` is not one.
inline std::string appExeFromNameWithSuffix(const std::string& name, const std::string& suffix) {
    const std::string prefix(kAppPrefix);
    if (name.size() <= prefix.size() + suffix.size()) return {};
    if (name.compare(0, prefix.size(), prefix) != 0) return {};
    if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return {};
    return name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
}

// Accepts either platform's suffix, so a name saved elsewhere is still
// recognised as an app tap (and then reported missing, not as an unknown device).
inline std::string appExeFromName(const std::string& name) {
    auto exe = appExeFromNameWithSuffix(name, kAppSuffixWindows);
    if (exe.empty()) exe = appExeFromNameWithSuffix(name, kAppSuffixLinux);
    return exe;
}

inline bool isLoopbackDeviceName(const std::string& name) {
    return name == kSystemName || !appExeFromName(name).empty();
}

} // namespace wasapiloopback
