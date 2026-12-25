#pragma once

#include <atomic>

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

template <typename Args>
inline bool isRequested(const Args& args) {
    for (const auto& arg : args)
        if (arg == kSwitch) return true;
    return false;
}

inline constexpr const char* kStatusText =
    "Safe mode (this session only): plugins and session saving are disabled.";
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

} // namespace safeMode
