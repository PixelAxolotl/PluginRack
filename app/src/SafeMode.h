#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <string_view>

// One-session safe mode: process-local and never persisted. Enabled by the
// --safe-mode startup switch or by the failed-recovery offer; guards read it
// at the point of plugin scanning/loading/editing and session writes.
namespace safeMode {

inline constexpr const char* kSwitch = "--safe-mode";

inline std::atomic<bool>& flag() {
    static std::atomic<bool> enabled{false};
    return enabled;
}

inline bool isEnabled() noexcept {
    return flag().load(std::memory_order_acquire);
}

inline void setEnabledForSession(bool enabled) noexcept {
    flag().store(enabled, std::memory_order_release);
}

inline bool isStartupSwitchToken(std::string_view token) noexcept {
    return token == kSwitch;
}

// Parses a raw command line (quotes and whitespace handled the way Windows
// passes argument tokens). Used at the real startup boundary in Main.cpp.
inline bool commandLineRequestsSafeMode(std::string_view commandLine) {
    std::string token;
    bool inQuotes = false;
    const auto flush = [&token]() noexcept {
        const bool hit = isStartupSwitchToken(token);
        token.clear();
        return hit;
    };
    for (std::size_t i = 0; i < commandLine.size(); ++i) {
        const char c = commandLine[i];
        if (c == '\\' && i + 1 < commandLine.size() && commandLine[i + 1] == '"') {
            token.push_back('"');
            ++i;
            continue;
        }
        if (c == '"') {
            inQuotes = !inQuotes;
            continue;
        }
        if (!inQuotes && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
            if (!token.empty() && flush()) return true;
            continue;
        }
        token.push_back(c);
    }
    return !token.empty() && flush();
}

template <typename Args>
inline bool isRequested(const Args& args) {
    for (const auto& arg : args)
        if (arg == kSwitch) return true;
    return false;
}

inline constexpr const char* kStatusText =
    "Safe mode (this session only): plugins and session saving are disabled.";
inline constexpr const char* kWindowTitle = "PluginRack - Safe Mode (this session)";
inline constexpr const char* kScanBlockedMessage =
    "Safe mode: plugin scanning is disabled for this session.";
inline constexpr const char* kPluginBlockedMessage =
    "Safe mode: plugins are disabled for this session.";
inline constexpr const char* kEditorBlockedMessage =
    "Safe mode: plugin editors are disabled for this session.";
inline constexpr const char* kWriteBlockedMessage =
    "Safe mode: this session is read-only, so saving is disabled.";

inline bool allowsPluginScan() noexcept { return !isEnabled(); }
inline bool allowsPluginLoad() noexcept { return !isEnabled(); }
inline bool allowsPluginEditor() noexcept { return !isEnabled(); }
inline bool allowsSessionWrites() noexcept { return !isEnabled(); }
inline bool allowsRecoveryWrites() noexcept { return !isEnabled(); }

// Startup/recovery coordination shared as standalone helpers so the
// recovery-marker work can call the same decisions without duplicating state.
enum class RecoveryPhase {
    StartupPending,     // window painted, startup decision not made yet
    Normal,             // normal startup
    Recovering,         // crash autosave restore in progress
    DecisionPending,    // failed recovery; safe-mode offer awaits an answer
    SafeMode,           // one-session safe mode active
    NormalAfterRecovery // recovery finished or declined normally
};

inline constexpr RecoveryPhase initialRecoveryPhase(bool safeModeEnabled) noexcept {
    return safeModeEnabled ? RecoveryPhase::SafeMode : RecoveryPhase::StartupPending;
}

inline constexpr RecoveryPhase resolveStartup(RecoveryPhase phase) noexcept {
    return phase == RecoveryPhase::StartupPending ? RecoveryPhase::Normal : phase;
}

inline constexpr RecoveryPhase beginRecovery(RecoveryPhase phase) noexcept {
    return phase == RecoveryPhase::StartupPending || phase == RecoveryPhase::Normal
               ? RecoveryPhase::Recovering
               : phase;
}

inline constexpr RecoveryPhase recoverySucceeded(RecoveryPhase phase) noexcept {
    return phase == RecoveryPhase::Recovering ? RecoveryPhase::NormalAfterRecovery : phase;
}

inline constexpr RecoveryPhase recoveryFailed(RecoveryPhase phase) noexcept {
    return phase == RecoveryPhase::StartupPending || phase == RecoveryPhase::Recovering
                   || phase == RecoveryPhase::Normal
               ? RecoveryPhase::DecisionPending
               : phase;
}

inline constexpr RecoveryPhase chooseSafeMode(RecoveryPhase /*phase*/) noexcept {
    return RecoveryPhase::SafeMode;
}

inline constexpr RecoveryPhase chooseNormalAfterDecision(RecoveryPhase phase) noexcept {
    return phase == RecoveryPhase::DecisionPending ? RecoveryPhase::NormalAfterRecovery : phase;
}

inline constexpr bool recoveryDecisionPending(RecoveryPhase phase) noexcept {
    return phase == RecoveryPhase::DecisionPending;
}

inline constexpr bool defersPluginScan(RecoveryPhase phase, bool safeModeEnabled) noexcept {
    return safeModeEnabled || phase == RecoveryPhase::StartupPending
           || phase == RecoveryPhase::Recovering || phase == RecoveryPhase::DecisionPending
           || phase == RecoveryPhase::SafeMode;
}

inline constexpr bool allowsPluginScan(RecoveryPhase phase, bool safeModeEnabled) noexcept {
    return !defersPluginScan(phase, safeModeEnabled);
}

// Autosave/exit must not write while startup recovery or its safe-mode
// decision is pending, nor in safe mode.
inline constexpr bool blocksSessionWrites(RecoveryPhase phase, bool safeModeEnabled) noexcept {
    return defersPluginScan(phase, safeModeEnabled);
}

// Recovery markers, quarantine and notes are left untouched in safe mode, before
// startup has looked at them, and while the safe-mode decision is pending.
inline constexpr bool blocksRecoveryWrites(RecoveryPhase phase, bool safeModeEnabled) noexcept {
    return safeModeEnabled || phase == RecoveryPhase::SafeMode
           || phase == RecoveryPhase::StartupPending
           || phase == RecoveryPhase::DecisionPending;
}

inline constexpr bool allowsRecoveryWrites(RecoveryPhase phase, bool safeModeEnabled) noexcept {
    return !blocksRecoveryWrites(phase, safeModeEnabled);
}

// Quitting before a crash restore lands skips the exit autosave, so calling that
// exit clean would make the next launch forget the crashed session.
inline constexpr bool exitCountsAsClean(RecoveryPhase phase, bool safeModeEnabled) noexcept {
    return !blocksSessionWrites(phase, safeModeEnabled);
}

inline const char* sessionWriteBlockedMessage(bool safeModeEnabled) noexcept {
    return safeModeEnabled
               ? kWriteBlockedMessage
               : "Recovery is still in progress. Saving is disabled until it finishes.";
}

// Explicit pending-scan bookkeeping: paint re-entry during startup cannot
// start the scan until startup has resolved that recovery is not pending.
struct PendingPluginScan {
    bool pending = false;

    bool request(RecoveryPhase phase, bool safeModeEnabled) noexcept {
        if (allowsPluginScan(phase, safeModeEnabled)) {
            pending = false;
            return true;
        }
        pending = !safeModeEnabled && phase != RecoveryPhase::SafeMode;
        return false;
    }

    bool advance(RecoveryPhase phase, bool safeModeEnabled) noexcept {
        if (!pending) return false;
        if (allowsPluginScan(phase, safeModeEnabled)) {
            pending = false;
            return true;
        }
        if (safeModeEnabled || phase == RecoveryPhase::SafeMode) pending = false;
        return false;
    }

    bool isPending() const noexcept { return pending; }
    void cancel() noexcept { pending = false; }
};

} // namespace safeMode
