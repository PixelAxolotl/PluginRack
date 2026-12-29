#include <catch2/catch_test_macros.hpp>

#include "pluginrack/LatencyTuningPolicy.h"

using pluginrack::LatencyTuningOption;

TEST_CASE("Linux hides the tuning switches with no effect on JACK or ALSA") {
    CHECK(pluginrack::latencyTuningOptionApplies(LatencyTuningOption::LowLatencyInput, false));
    CHECK(pluginrack::latencyTuningOptionApplies(LatencyTuningOption::LowLatencyOutputs, false));
    CHECK(pluginrack::latencyTuningOptionApplies(LatencyTuningOption::FullDuplexInput, false));
    CHECK_FALSE(pluginrack::latencyTuningOptionApplies(LatencyTuningOption::PreferExclusive, false));
    CHECK_FALSE(pluginrack::latencyTuningOptionApplies(LatencyTuningOption::MinimalClockFifo, false));
}

TEST_CASE("Windows keeps every tuning switch") {
    for (const auto option : {LatencyTuningOption::LowLatencyInput,
                              LatencyTuningOption::PreferExclusive,
                              LatencyTuningOption::LowLatencyOutputs,
                              LatencyTuningOption::MinimalClockFifo,
                              LatencyTuningOption::FullDuplexInput}) {
        CHECK(pluginrack::latencyTuningOptionApplies(option, true));
    }
}

TEST_CASE("a saved Windows exclusive-mode choice does not reopen outputs on Linux") {
    CHECK(pluginrack::latencyTuningOptionReopensOutputs(LatencyTuningOption::PreferExclusive, true));
    CHECK_FALSE(pluginrack::latencyTuningOptionReopensOutputs(LatencyTuningOption::PreferExclusive, false));
    for (const bool windows : {false, true}) {
        CHECK(pluginrack::latencyTuningOptionReopensOutputs(LatencyTuningOption::LowLatencyOutputs, windows));
        CHECK(pluginrack::latencyTuningOptionReopensOutputs(LatencyTuningOption::FullDuplexInput, windows));
        CHECK_FALSE(pluginrack::latencyTuningOptionReopensOutputs(LatencyTuningOption::LowLatencyInput, windows));
        CHECK_FALSE(pluginrack::latencyTuningOptionReopensOutputs(LatencyTuningOption::MinimalClockFifo, windows));
    }
}
