#pragma once

#include "pluginrack/Scene.h"

namespace pluginrack {

// What a recall has to do to turn the live mix into a target mix. A structural
// change needs new plugin instances or a different strip graph; a value-only
// change can be applied to the live instances without rebuilding anything.
struct SceneDiff {
    bool structural = false;
    bool valuesChanged = false;
};

// Compares two scenes that share the same session base. Device fields, names,
// colour and identity are ignored; inserts are compared by identity for the
// structural decision and by state for the value decision.
SceneDiff diffSceneMix(const Scene& live, const Scene& target);

} // namespace pluginrack
