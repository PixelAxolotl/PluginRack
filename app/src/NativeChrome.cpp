#include "NativeChrome.h"

#if JUCE_WINDOWS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#endif

namespace nativeChrome {

bool isSystemLightMode() {
#if JUCE_WINDOWS
    DWORD value = 0;
    DWORD size = sizeof(value);
    const LSTATUS status = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size);
    if (status == ERROR_SUCCESS)
        return value != 0;
#endif
    return false;
}

void applyWindowTitleBarTheme(juce::Component& window, bool isDark) {
#if JUCE_WINDOWS
    auto* peer = window.getPeer();
    if (peer == nullptr) return;

    auto* hwnd = static_cast<HWND>(peer->getNativeHandle());
    if (hwnd == nullptr) return;

    const BOOL useDark = isDark ? TRUE : FALSE;
    // Attribute 20 is DWMWA_USE_IMMERSIVE_DARK_MODE on Windows 10 20H1+ and
    // Windows 11; attribute 19 covers earlier Windows 10 1809/1903 builds.
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
    constexpr DWORD kDwmwaUseImmersiveDarkModeLegacy = 19;
    if (FAILED(DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &useDark, sizeof(useDark)))) {
        (void)DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkModeLegacy, &useDark, sizeof(useDark));
    }

    // Force a non-client repaint so the titlebar flips immediately even while
    // the window is unfocused.
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
#else
    juce::ignoreUnused(window, isDark);
#endif
}

SystemThemeWatcher::SystemThemeWatcher(std::function<void(bool isLight)> onChange)
    : onChange_(std::move(onChange)), lastLight_(isSystemLightMode()) {
    // Polling one cached registry DWORD on the UI thread every 2 s is
    // negligible (<0.01 ms) and avoids managing a hidden Win32 HWND.
    startTimer(2000);
}

SystemThemeWatcher::~SystemThemeWatcher() {
    stopTimer();
}

void SystemThemeWatcher::timerCallback() {
    const bool current = isSystemLightMode();
    if (current == lastLight_) return;
    lastLight_ = current;
    if (onChange_) onChange_(current);
}

} // namespace nativeChrome
