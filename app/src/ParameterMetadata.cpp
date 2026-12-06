#include "ParameterMetadata.h"

#include <cmath>
#include <limits>
#include <unordered_set>

namespace pluginrack {

namespace {

bool fail(juce::String& error, int entry, const juce::String& what) {
    error = "parameter metadata entry " + juce::String(entry) + ": " + what;
    return false;
}

bool readInteger(const juce::var& value, int& out) {
    if (!value.isInt() && !value.isInt64()) return false;
    const auto wide = static_cast<juce::int64>(value);
    if (wide < 0 || wide > std::numeric_limits<int>::max()) return false;
    out = static_cast<int>(wide);
    return true;
}

} // namespace

bool parseParameterMetadataJson(const juce::String& json,
                                std::vector<ParameterMetadata>& out,
                                juce::String& error) {
    error.clear();
    const auto parsed = juce::JSON::parse(json);
    if (!parsed.isArray()) {
        error = "parameter metadata is not an array";
        return false;
    }

    const auto* array = parsed.getArray();
    if (array->size() > kMaxParameterMetadataEntries) {
        error = "parameter metadata has too many entries";
        return false;
    }

    std::vector<ParameterMetadata> result;
    result.reserve(static_cast<std::size_t>(array->size()));
    std::unordered_set<int> seen;

    for (int i = 0; i < array->size(); ++i) {
        const auto* object = (*array)[i].getDynamicObject();
        if (object == nullptr) return fail(error, i, "not an object");

        const auto indexValue = object->getProperty("index");
        int index = 0;
        if (!readInteger(indexValue, index)) {
            return fail(error, i, "index is not a non-negative integer");
        }
        if (!seen.insert(index).second) {
            return fail(error, i, "duplicate index " + juce::String(index));
        }
        if (index >= kMaxParameterMetadataEntries) {
            return fail(error, i, "index is outside the parameter cap");
        }

        const auto name = object->getProperty("name");
        const auto minText = object->getProperty("min");
        const auto maxText = object->getProperty("max");
        const auto unit = object->getProperty("unit");
        if (!name.isString() || !minText.isString()
            || !maxText.isString() || !unit.isString()) {
            return fail(error, i, "name/min/max/unit must be strings");
        }

        int numSteps = 0;
        if (!readInteger(object->getProperty("steps"), numSteps)) {
            return fail(error, i, "steps is not a non-negative integer");
        }

        const auto defaultValue = object->getProperty("default");
        if (!defaultValue.isInt() && !defaultValue.isDouble()) {
            return fail(error, i, "default is not a number");
        }
        const auto normalised = static_cast<double>(defaultValue);
        if (!std::isfinite(normalised) || normalised < 0.0 || normalised > 1.0) {
            return fail(error, i, "default is outside 0..1");
        }

        ParameterMetadata entry;
        entry.index = index;
        entry.name = name.toString();
        entry.minText = minText.toString();
        entry.maxText = maxText.toString();
        entry.unit = unit.toString();
        entry.numSteps = numSteps;
        entry.defaultValue = static_cast<float>(normalised);
        result.push_back(std::move(entry));
    }

    out = std::move(result);
    return true;
}

} // namespace pluginrack
