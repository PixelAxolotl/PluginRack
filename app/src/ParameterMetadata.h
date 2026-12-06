#pragma once

#include <JuceHeader.h>

#include <vector>

namespace pluginrack {

// The largest parameter list the child will publish. The control channel is a
// fixed 1 MiB payload; refusing an implausible list keeps the reply inside it
// instead of failing after serialisation.
inline constexpr int kMaxParameterMetadataEntries = 2048;

// Parameter metadata as the rack's generic panel consumes it. Values are
// normalised 0..1 (the domain AudioProcessorParameter reports); the text
// fields are display strings.
struct ParameterMetadata {
    int index = 0;
    juce::String name;
    float defaultValue = 0.0f;
    int numSteps = 0;
    juce::String minText;
    juce::String maxText;
    juce::String unit;
};

// Parses the child's JSON array. Every field is required and type-checked:
// a malformed reply is an error, never a list of defaults. `out` is untouched
// on failure.
bool parseParameterMetadataJson(const juce::String& json,
                                std::vector<ParameterMetadata>& out,
                                juce::String& error);

} // namespace pluginrack
