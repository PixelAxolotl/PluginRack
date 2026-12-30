#pragma once

namespace pluginrack {

enum class LatencyTuningOption {
    LowLatencyInput,
    PreferExclusive,
    LowLatencyOutputs,
    MinimalClockFifo,
    FullDuplexInput,
};

// Options that can change how this platform opens its streams. Exclusive WASAPI
// exists only on Windows and the minimal clock FIFO has no reader, so neither
// is offered on the POSIX backends.
inline bool latencyTuningOptionApplies(LatencyTuningOption option, bool windows) {
    if (windows) return true;
    return option != LatencyTuningOption::PreferExclusive
        && option != LatencyTuningOption::MinimalClockFifo;
}

// Options that change how an already-running output is opened or sized, so a
// settings apply has to reopen the outputs when one of them changes.
inline bool latencyTuningOptionReopensOutputs(LatencyTuningOption option, bool windows) {
    switch (option) {
        case LatencyTuningOption::PreferExclusive:
            return windows;
        case LatencyTuningOption::LowLatencyOutputs:
        case LatencyTuningOption::FullDuplexInput:
            return true;
        case LatencyTuningOption::LowLatencyInput:
        case LatencyTuningOption::MinimalClockFifo:
            return false;
    }
    return false;
}

} // namespace pluginrack
