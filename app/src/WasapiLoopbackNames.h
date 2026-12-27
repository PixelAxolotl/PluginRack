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
inline constexpr const char* kAppSuffix = " (WASAPI)";

inline std::string appDeviceName(const std::string& exeName) {
    return std::string(kAppPrefix) + exeName + kAppSuffix;
}

// Returns the executable name inside an app device name, or an empty string
// when `name` is not one.
inline std::string appExeFromName(const std::string& name) {
    const std::string prefix(kAppPrefix);
    const std::string suffix(kAppSuffix);
    if (name.size() <= prefix.size() + suffix.size()) return {};
    if (name.compare(0, prefix.size(), prefix) != 0) return {};
    if (name.compare(name.size() - suffix.size(), suffix.size(), suffix) != 0) return {};
    return name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
}

inline bool isLoopbackDeviceName(const std::string& name) {
    return name == kSystemName || !appExeFromName(name).empty();
}

} // namespace wasapiloopback
