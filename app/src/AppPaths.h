#pragma once

#include <JuceHeader.h>

// Every file the app persists lives under one root. Spelling the product folder
// out at each call site meant a rename or a move split the app's state across
// two directories with no error to show for it.
namespace appPaths {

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
        : juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
              .getChildFile("PluginRack");
    return root;
}

// A path under the data root, e.g. file("plugins/faults.json").
inline juce::File file(const juce::String& relativePath) {
    return dataRoot().getChildFile(relativePath);
}

} // namespace appPaths
