#pragma once

#include <JuceHeader.h>

#include <functional>

namespace nativeChrome {

// Reads Windows AppsUseLightTheme registry preference (returns false on
// non-Windows or if the key is unavailable, defaulting to Dark).
bool isSystemLightMode();

// Applies DWMWA_USE_IMMERSIVE_DARK_MODE to a native-titlebar JUCE top-level
// window on Windows 10/11. Safe no-op if the peer is not yet created or on
// non-Windows platforms.
void applyWindowTitleBarTheme(juce::Component& window, bool isDark);

// Lightweight watcher that invokes `onSystemThemeChanged` on the JUCE message
// thread when Windows switches between Dark and Light app mode.
class SystemThemeWatcher final : private juce::Timer {
public:
    explicit SystemThemeWatcher(std::function<void(bool isLight)> onChange);
    ~SystemThemeWatcher() override;

    bool lastKnownLight() const { return lastLight_; }

private:
    void timerCallback() override;

    std::function<void(bool)> onChange_;
    bool lastLight_ = false;
};

} // namespace nativeChrome
