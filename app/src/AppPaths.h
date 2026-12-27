#pragma once

#include <JuceHeader.h>

// Every file the app persists lives under one root. Spelling the product folder
// out at each call site meant a rename or a move split the app's state across
// two directories with no error to show for it.
namespace appPaths {

inline bool validSoakProfile(const juce::String& name) {
    const juce::String prefix("PluginRack-soak-");
    return name.length() == prefix.length() + 32 && name.startsWith(prefix)
        && name.substring(prefix.length()).containsOnly("0123456789abcdef");
}

// Name of the soak harness's temporary profile, or empty in a normal run.
inline const juce::String& soakProfile() {
    static const juce::String profile = [] {
        const auto name =
            juce::SystemStats::getEnvironmentVariable("PLUGINRACK_SOAK_PROFILE", {});
        const bool enabled = juce::SystemStats::getEnvironmentVariable(
                                 "PLUGINRACK_ENABLE_DIAGNOSTICS", {}) == "1";
        return enabled && validSoakProfile(name) ? name : juce::String();
    }();
    return profile;
}

inline juce::File dataRoot() {
#if defined(PLUGINRACK_ISOLATED_TESTS)
    constexpr bool isolated = true;
#else
    static const bool isolated =
        juce::SystemStats::getEnvironmentVariable("PLUGINRACK_ENABLE_DIAGNOSTICS", {}) == "1" &&
        juce::SystemStats::getEnvironmentVariable("PLUGINRACK_ISOLATED_TESTS", {}) == "1";
#endif
    static const auto root = isolated
        ? juce::File::getSpecialLocation(juce::File::tempDirectory)
              .getChildFile("PluginRack-tests-" + juce::Uuid().toString())
        : soakProfile().isNotEmpty()
        ? juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile(soakProfile())
        : juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
              .getChildFile("PluginRack");
    return root;
}

// A path under the data root, e.g. file("plugins/faults.json").
inline juce::File file(const juce::String& relativePath) {
    return dataRoot().getChildFile(relativePath);
}

} // namespace appPaths
