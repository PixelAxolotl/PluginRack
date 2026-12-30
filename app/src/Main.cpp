#include <JuceHeader.h>

#include "AppLogos.h"
#include "AppPaths.h"
#include "ConsoleLookAndFeel.h"
#include "CrashContext.h"
#include "DeviceStream.h"
#include "MainComponent.h"
#include "NamedEvent.h"
#include "NamedSection.h"
#include "NativeChrome.h"
#include "NativeThumbnail.h"
#include "PluginHost.h"
#include "PluginHostIpc.h"
#include "PluginLibrary.h"
#include "PluginUiHost.h"
#include "PluginUiHostClient.h"
#include "RestrictedHost.h"
#include "SafeMode.h"
#ifndef _WIN32
#include "UiWindowX11.h"
#include <csignal>
#include <unistd.h>
#endif
#include "SceneBridge.h"
#include "WasapiLoopbackCapture.h"
#include "SliderTouch.h"
#include "Theme.h"

#include <cmath>
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iostream>

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
 #include <dwmapi.h>
#endif

namespace {

// Run log and crash reports. A Windows crash record only gives the module and
// a code offset, so the report also carries the fault address and a backtrace;
// with the PDB this build ships next to the exe, llvm-symbolizer turns those
// into function names and source lines.
juce::File pluginRackLogDirectory() {
    return appPaths::file("logs");
}

// Every line carries the milliseconds since the run started, so a stall shows
// up as a jump between two lines without needing a profiler.
class TimestampedLogger final : public juce::Logger {
public:
    TimestampedLogger(const juce::File& file, const juce::String& startMessage)
        : sink(file, startMessage), startMs(juce::Time::getMillisecondCounterHiRes()) {}

    void logMessage(const juce::String& message) override {
        const auto elapsed = juce::Time::getMillisecondCounterHiRes() - startMs;
        sink.logMessage(juce::String(elapsed, 1).paddedLeft(' ', 9) + " ms  " + message);
    }

private:
    juce::FileLogger sink;
    double startMs = 0.0;
};

#if JUCE_WINDOWS
// The crash handler runs while the heap may already be corrupt, so it must not
// allocate before the report is on disk. The directory is resolved once at
// startup and the report is built in a fixed buffer on the stack.
wchar_t gCrashDirectory[32768] = {};

struct CrashText {
    char data[16384] = {};
    size_t used = 0;

    void add(const char* format, ...) {
        if (used >= sizeof(data) - 1) return;
        va_list args;
        va_start(args, format);
        const int written = _vsnprintf_s(data + used, sizeof(data) - used, _TRUNCATE,
                                         format, args);
        va_end(args);
        if (written > 0) used += static_cast<size_t>(written);
        else used = sizeof(data) - 1;
    }
};

void writeAll(HANDLE file, const char* text, size_t size) {
    while (size > 0) {
        DWORD written = 0;
        if (!::WriteFile(file, text, static_cast<DWORD>(size), &written, nullptr)
            || written == 0) {
            return;
        }
        text += written;
        size -= written;
    }
}

void writeAll(HANDLE file, const char* text) {
    writeAll(file, text, std::strlen(text));
}

void writeCrashReport(void* exceptionInfo) {
    SYSTEMTIME now{};
    ::GetLocalTime(&now);

    // Cheap and allocation-free facts go first, straight to the file. The
    // backtrace and the plugin path can allocate, so they are appended only
    // after the header is already durable.
    wchar_t path[MAX_PATH * 2] = {};
    bool usedCrashDirectory = false;
    if (gCrashDirectory[0] != L'\0') {
        ::CreateDirectoryW(gCrashDirectory, nullptr);
        // _snwprintf_s with _TRUNCATE (like the wcsncpy_s copy that fills
        // gCrashDirectory at startup) never runs the CRT invalid-parameter
        // handler on overflow - a plain swprintf_s would, which inside this
        // unhandled-exception filter means a second crash instead of a
        // report. A negative return means the directory did not fit: fall
        // back to the temp path below.
        usedCrashDirectory = _snwprintf_s(path, _countof(path), _TRUNCATE,
                                          L"%s\\crash-%04u%02u%02u-%02u%02u%02u.txt",
                                          gCrashDirectory, now.wYear, now.wMonth, now.wDay,
                                          now.wHour, now.wMinute, now.wSecond)
                             >= 0;
    }
    if (!usedCrashDirectory) {
        // _TRUNCATE wrote a partial name above; start the fallback clean.
        path[0] = L'\0';
        wchar_t temp[MAX_PATH] = {};
        const DWORD length = ::GetTempPathW(MAX_PATH, temp);
        if (length > 0 && length < MAX_PATH) {
            // A short temp path plus the fixed file name always fits 2*MAX_PATH.
            _snwprintf_s(path, _countof(path), _TRUNCATE,
                         L"%scrash-%04u%02u%02u-%02u%02u%02u.txt", temp, now.wYear, now.wMonth,
                         now.wDay, now.wHour, now.wMinute, now.wSecond);
        }
    }
    if (path[0] == L'\0') return;

    HANDLE file = ::CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;

    CrashText text;
    text.add("PluginRack crash\nwhen: %04u-%02u-%02u %02u:%02u:%02u\nbuild: %s %s\n",
             now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
             __DATE__, __TIME__);

    if (auto* info = static_cast<EXCEPTION_POINTERS*>(exceptionInfo)) {
        if (auto* record = info->ExceptionRecord) {
            text.add("exception: 0x%08lX\nfault address: 0x%p\n",
                     static_cast<unsigned long>(record->ExceptionCode),
                     record->ExceptionAddress);
        }
    }
    writeAll(file, text.data, text.used);

    // Which insert was rendering on the faulting thread. Without this a crash
    // inside a plugin names a module and an offset and nothing else, which is
    // how a fault gets blamed on the wrong plugin.
    if (const char* rendering = crash_context::currentRenderLabel()) {
        writeAll(file, "rendering: ");
        writeAll(file, rendering);
        writeAll(file, "\n");
    }

    // A plugin that faults in its own code can only be identified after the
    // fact: record which file was in flight and refuse to load it next time.
    const auto loadingPlugin = PluginLoadGuard::currentLoadingPlugin();
    if (loadingPlugin.isNotEmpty()) {
        writeAll(file, "plugin: ");
        writeAll(file, loadingPlugin.toRawUTF8());
        writeAll(file, "\n");
    }

    const auto backtrace = juce::SystemStats::getStackBacktrace();
    writeAll(file, "stack:\n");
    writeAll(file, backtrace.toRawUTF8());
    writeAll(file, "\n");
    ::CloseHandle(file);

    // Blocking the plugin rewrites a text file, so it runs last: a second fault
    // there cannot cost us the report that is already on disk.
    if (loadingPlugin.isNotEmpty()) PluginLoadGuard::block(juce::File(loadingPlugin));
}

#endif // JUCE_WINDOWS (crash report writer)

} // namespace

class TrayIcon final : public juce::SystemTrayIconComponent {
public:
    TrayIcon(std::function<void()> onShowWindow, std::function<void()> onQuit)
        : onShowWindow_(std::move(onShowWindow)), onQuit_(std::move(onQuit)) {
        refreshLogo();
        setIconTooltip("PluginRack");
    }

    void refreshLogo() {
        const void* data = theme::isLight() ? static_cast<const void*>(AppLogos::logo_light_png)
                                            : static_cast<const void*>(AppLogos::logo_dark_png);
        const size_t size = theme::isLight() ? static_cast<size_t>(AppLogos::logo_light_pngSize)
                                             : static_cast<size_t>(AppLogos::logo_dark_pngSize);
        auto logo = juce::ImageFileFormat::loadFrom(data, size);
        if (logo.isValid())
            logo = logo.rescaled(32, 32, juce::Graphics::highResamplingQuality);
        else {
            logo = juce::Image(juce::Image::ARGB, 32, 32, true);
            juce::Graphics g(logo);
            g.fillAll(juce::Colours::transparentBlack);
            g.setColour(theme::green());
            g.fillEllipse(4.0f, 4.0f, 24.0f, 24.0f);
        }
        setIconImage(logo, logo);
    }

    void mouseDown(const juce::MouseEvent& e) override {
        // Right click (or ctrl-click) opens the menu. While the window is
        // hidden in the tray that menu is the only way to quit, so it must not
        // share the left-click path that only restores the window.
        if (e.mods.isPopupMenu()) {
            showMenu();
            return;
        }
        if (onShowWindow_) onShowWindow_();
    }

private:
    void showMenu() {
        juce::PopupMenu menu;
        menu.addItem(1, "Open PluginRack");
        menu.addSeparator();
        menu.addItem(2, "Quit PluginRack");
        juce::Component::SafePointer<TrayIcon> safe(this);
        menu.showMenuAsync(juce::PopupMenu::Options().withMousePosition(),
                           [safe](int result) {
                               if (safe == nullptr) return;
                               if (result == 1 && safe->onShowWindow_) safe->onShowWindow_();
                               else if (result == 2 && safe->onQuit_) safe->onQuit_();
                           });
    }

    std::function<void()> onShowWindow_;
    std::function<void()> onQuit_;
};

class MainWindow final : public juce::DocumentWindow {
public:
    MainWindow(bool closeToTray, bool liveWarmEditors,
               const juce::String& initialThemeId,
               const juce::String& initialThemeWarning,
               bool initialThemeIsWarning,
               std::function<void(bool)> onCloseToTrayChanged,
               std::function<void(bool)> onLiveWarmChanged,
               std::function<void(const juce::String&)> onThemeChanged)
        : juce::DocumentWindow("PluginRack", theme::bg(), allButtons)
        , closeToTray_(closeToTray) {
        PluginUiHostClient::setKeepWarmAudioEnabled(liveWarmEditors);
        if (safeMode::isEnabled())
            setName(safeMode::kWindowTitle);
        setUsingNativeTitleBar(true);
        refreshWindowIcon();
        auto* content = new MainComponent();
        content->settings().onCloseToTrayChanged = [this, onCloseToTrayChanged](bool enabled) {
            closeToTray_ = enabled;
            if (onCloseToTrayChanged) onCloseToTrayChanged(enabled);
        };
        content->settings().setCloseToTrayEnabled(closeToTray_);
        content->settings().onLiveWarmEditorsChanged = [this, onLiveWarmChanged](bool enabled) {
            PluginUiHostClient::setKeepWarmAudioEnabled(enabled);
            if (onLiveWarmChanged) onLiveWarmChanged(enabled);
        };
        content->settings().setLiveWarmEditorsEnabled(liveWarmEditors);
        content->settings().onThemeChanged = std::move(onThemeChanged);
        content->settings().setActiveTheme(initialThemeId, initialThemeWarning, initialThemeIsWarning);
        setContentOwned(content, true);
        if (safeMode::isEnabled())
            setName(safeMode::kWindowTitle);
        trayIcon_ = std::make_unique<TrayIcon>(
            [this] { recoverAndShow(); },
            [] { juce::JUCEApplication::getInstance()->systemRequestedQuit(); });
        const auto minSize = theme::ui::fitSizeToDisplay(1180, 700, theme::ui::appDisplayArea());
        setResizeLimits(minSize.x, minSize.y, 10000, 10000);
        theme::ui::placeWindowOverApp(*this, 1600, 900);
        setVisible(true);
        // The dock hide-sweeps must never mistake this window for a parked
        // plugin editor (fatal once a second top-level window exists).
        if (auto* peer = getPeer())
            nativedisplay::addAppWindow(peer->getNativeHandle());
        nativeChrome::applyWindowTitleBarTheme(*this, !theme::isLight());
        // Anchor floating editors and dialogs to this window's screen, so they
        // open on the monitor the app was moved to instead of the primary one.
        theme::ui::setAppWindowAnchor(this);
    }

    ~MainWindow() override {
        theme::ui::setAppWindowAnchor(nullptr);
        if (auto* peer = getPeer())
            nativedisplay::removeAppWindow(peer->getNativeHandle());
    }

    void refreshWindowIcon() {
        const void* data = theme::isLight() ? static_cast<const void*>(AppLogos::logo_light_png)
                                            : static_cast<const void*>(AppLogos::logo_dark_png);
        const size_t size = theme::isLight() ? static_cast<size_t>(AppLogos::logo_light_pngSize)
                                             : static_cast<size_t>(AppLogos::logo_dark_pngSize);
        if (const auto icon = juce::ImageFileFormat::loadFrom(data, size); icon.isValid())
            setIcon(icon);
    }

    // Unminimise before constraining, or minimised bounds are not real.
    void recoverAndShow() {
        if (isMinimised()) setMinimised(false);
        setBounds(theme::ui::constrainToVisibleDisplay(getBounds()));
        setVisible(true);
        toFront(true);
    }

    void applyThemeVisuals() {
        setBackgroundColour(theme::bg());
        refreshWindowIcon();
        if (trayIcon_ != nullptr) trayIcon_->refreshLogo();
        nativeChrome::applyWindowTitleBarTheme(*this, !theme::isLight());
    }

    void closeButtonPressed() override {
        if (closeToTray_) {
            setVisible(false);
            return;
        }
        juce::JUCEApplication::getInstance()->systemRequestedQuit();
    }

private:
    bool closeToTray_ = true;
    std::unique_ptr<TrayIcon> trayIcon_;
};

// Optional tablet-style controller window. Shares the main window's engine:
// it never opens devices and never writes saves (see MainComponent's
// controller mode). Closing it only hides it; closing the main window quits.
class SecondWindow final : public juce::DocumentWindow {
public:
    SecondWindow(AudioEngine& engine, std::function<void()> onHidden)
        : juce::DocumentWindow("PluginRack — Controller (not-main, no audio)",
                               theme::bg(), DocumentWindow::closeButton)
        , onHidden_(std::move(onHidden)) {
        setUsingNativeTitleBar(true);
        setContentOwned(new MainComponent(&engine, true), true);
        const auto minSize = theme::ui::fitSizeToDisplay(1180, 700, theme::ui::appDisplayArea());
        setResizeLimits(minSize.x, minSize.y, 10000, 10000);
        theme::ui::placeWindowOverApp(*this, 1600, 900);
        nativeChrome::applyWindowTitleBarTheme(*this, !theme::isLight());
        setVisible(true);
        if (auto* peer = getPeer())
            nativedisplay::addAppWindow(peer->getNativeHandle());
    }

    ~SecondWindow() override {
        if (auto* peer = getPeer())
            nativedisplay::removeAppWindow(peer->getNativeHandle());
    }

    MainComponent* controller() {
        return dynamic_cast<MainComponent*>(getContentComponent());
    }

    void closeButtonPressed() override {
        setVisible(false);
        if (onHidden_) onHidden_();
    }

private:
    std::function<void()> onHidden_;
};

class PluginRackApplication final : public juce::JUCEApplication {
public:
    const juce::String getApplicationName() override { return "PluginRack"; }
    const juce::String getApplicationVersion() override
    {
        static constexpr char versionMarker[] = "PLUGINRACK_DISPLAY_VERSION=" PLUGINRACK_DISPLAY_VERSION;
        constexpr auto prefixLength = sizeof("PLUGINRACK_DISPLAY_VERSION=") - 1;
        return juce::String::fromUTF8(versionMarker + prefixLength);
    }

    // One GUI session per machine. Only the short-lived helper modes (plugin
    // scanner, restricted plugin host, reporting/list switches) stay outside
    // the lock, because the running GUI launches them as child processes.
    // A GUI launch is identified by the absence of a helper switch: unknown
    // flags no longer become a second session that opens the same devices and
    // rewrites the same scene files.
    bool moreThanOneInstanceAllowed() override {
        static constexpr const char* headlessSwitches[] = {
            pluginHostIpc::kHostSwitch,
            pluginHostIpc::kScanSwitch,
            pluginHostIpc::kUiHostSwitch,
            "--clear-blocked-plugins",
            "--list-plugins",
            "--list-devices",
            "--screenshot",
            "--test-add",
            "--test-load-save",
            "--test-crash-report",
            "--test-ui-host-linux",
            "--test-child-null",
            "--test-child-host",
            "--test-child-fault",
            "--test-child-sidechain",
            "--test-child-latency",
            "--test-child-parameters",
            "--test-child-parameters-many",
            "--test-ui-host-embed",
            "--test-ui-host-param",
            "--test-ui-host-fault",
            "--test-ui-host-audio",
            "--test-ui-host-lifecycle",
            "--test-plugin",
            "--test-app-capture",
            "--recall-probe",
        };
        const auto args = juce::JUCEApplicationBase::getCommandLineParameterArray();
        for (const auto* flag : headlessSwitches) {
            if (args.contains(flag)) return true;
        }
        return false;
    }

    // Called in the running instance when the user launches the app again.
    void anotherInstanceStarted(const juce::String& commandLine) override {
        juce::ignoreUnused(commandLine);
        if (mainWindow == nullptr) return;
        // Show the session that already exists instead of doing nothing: the
        // window may be minimised, or hidden in the tray.
        mainWindow->recoverAndShow();
        juce::Logger::writeToLog("second launch: focused the running window");
    }

    void initialise(const juce::String& commandLine) override {
#if JUCE_WINDOWS
        juce::SystemStats::setApplicationCrashHandler(&writeCrashReport);
#endif

        // A previous run can have changed a Windows endpoint's default format
        // and died before shutdown. The restore itself opens no device, but it
        // is machine-wide state: only the primary GUI process may run it (see
        // the move below), never a scanner or plugin-host child.

        // Resolve the crash-report directory before any plugin or device code
        // runs, so the handler never has to build a path after a fault.
        const auto logDirectory = pluginRackLogDirectory();
        logDirectory.createDirectory();
#if JUCE_WINDOWS
        wcsncpy_s(gCrashDirectory, logDirectory.getFullPathName().toWideCharPointer(),
                  _TRUNCATE);
#endif

        juce::StringArray args;
        args.addTokens(commandLine, true);
        const bool safeModeRequested = safeMode::commandLineRequestsSafeMode(commandLine.toRawUTF8());
        safeMode::setEnabledForSession(safeModeRequested);
        // Plugin helper processes must never run as part of a safe-mode session.
        if (safeModeRequested
            && (args.contains(pluginHostIpc::kHostSwitch)
                || args.contains(pluginHostIpc::kScanSwitch)
                || args.contains(pluginHostIpc::kUiHostSwitch))) {
            std::cerr << "Safe mode disables plugin host and scanner processes.\n";
            std::cerr.flush();
            setApplicationReturnValue(3);
            quit();
            return;
        }

        // Restricted plugin host (fault containment): a VST3 runs here with
        // reduced rights, never in the main app. Launched only by
        // PluginProcessHost, which owns the argument layout (HostLaunch).
        const auto launch = pluginHostIpc::HostLaunch::parse(args);
        if (launch.isValid()) {
            const int code = RestrictedHost::runHost(
                launch.pluginFile, launch.uniqueId, launch.state, launch.channelName,
                launch.sampleRate, launch.blockSize);
            ::exit(code);
            return;
        }

        // Out-of-process editor host: the plugin's editor runs here, embedded
        // in the app's window. Launched only by the UI client, which owns the
        // argument layout (UiLaunch).
        const auto uiLaunch = pluginHostIpc::UiLaunch::parse(args);
        if (uiLaunch.isValid()) {
            ::exit(PluginUiHost::run(uiLaunch));
            return;
        }

        // Child-process scan: reads the plugin's descriptions in a throwaway
        // process so the main window never loads a plugin binary while it is
        // starting up (see PluginHost::scanFile). No window, no audio, and no
        // run log: a crash here is recorded by the handler above.
        const int scanIndex = args.indexOf(pluginHostIpc::kScanSwitch);
        if (scanIndex >= 0) {
            juce::String scanError;
            const auto descriptions =
                scanIndex + 1 < args.size()
                    ? PluginHost::scanFileInProcess(juce::File(args[scanIndex + 1].unquoted()),
                                                    scanError)
                    : juce::Array<juce::PluginDescription>{};
            for (const auto& description : descriptions) {
                std::cout << "PLUGINDESC " << PluginHost::describeAsJson(description).toStdString()
                          << "\n";
            }
            if (descriptions.isEmpty() && scanError.isNotEmpty()) {
                std::cout << "PLUGINSCANERROR " << scanError.toStdString() << "\n";
            }
            std::cout.flush();
            quit();
            return;
        }

        fileLogger = std::make_unique<TimestampedLogger>(
            pluginRackLogDirectory().getChildFile("PluginRack.log"), "PluginRack started");
        juce::Logger::setCurrentLogger(fileLogger.get());
        juce::Logger::writeToLog("initialise: " + commandLine);
        if (safeMode::isEnabled())
            juce::Logger::writeToLog(juce::String("safe mode: ") + safeMode::kStatusText);
        // PR-01 trust boundary: plugins run with the user's rights.
        juce::Logger::writeToLog("warning: VST3 plugins run with your user rights; "
                                 "only load plugins from publishers you trust");

        // Fault-injection and plugin-loading diagnostics are development tools.
        // Keep them in the binary for field triage, but require an explicit
        // opt-in so a mistyped or copied switch cannot fault the process or
        // load a plugin in a release session.
        const bool diagnostics = juce::SystemStats::getEnvironmentVariable(
                                     "PLUGINRACK_ENABLE_DIAGNOSTICS", {}) == "1";
        if (!diagnostics) {
            static constexpr const char* gated[] = {
                "--test-add",        "--test-load-save", "--test-crash-report",
                "--test-child-null", "--test-child-host", "--test-child-fault",
                "--test-child-sidechain",
                "--test-child-latency",
                "--test-child-parameters",
                "--test-child-parameters-many",
                "--test-ui-host-embed", "--test-ui-host-param",
                "--test-ui-host-fault", "--test-ui-host-audio",
                "--test-ui-host-lifecycle",
                "--test-plugin",
            };
            for (const auto* flag : gated) {
                if (!args.contains(flag)) continue;
                std::cerr << flag << " requires PLUGINRACK_ENABLE_DIAGNOSTICS=1\n";
                std::cerr.flush();
                setApplicationReturnValue(2);
                quit();
                return;
            }
        }

        if (args.contains("--clear-blocked-plugins")) {
            const auto cleared = PluginLoadGuard::clearBlocked();
            std::cout << "Cleared " << cleared << " blocked plugin(s) from "
                      << PluginLoadGuard::blockedListFile().getFullPathName().toStdString()
                      << "\n";
            quit();
            return;
        }

        if (args.contains("--list-plugins")) {
            auto& library = PluginLibrary::getInstance();
            library.scanBlocking();
            const auto plugins = library.getPlugins();
            std::cout << plugins.size() << " plugin(s) found:\n";
            juce::String currentVendor;
            for (const auto& description : plugins) {
                const auto vendor = PluginLibrary::vendorNameFor(description);
                if (vendor != currentVendor) {
                    currentVendor = vendor;
                    std::cout << "  " << vendor.toStdString() << "\n";
                }
                std::cout << "    " << PluginLibrary::displayNameFor(description).toStdString()
                          << " (" << description.pluginFormatName.toStdString() << ") ["
                          << description.fileOrIdentifier.toStdString() << "]\n";
            }
            if (plugins.isEmpty()) std::cout << "  (none)\n";
            std::cout.flush();
            quit();
            return;
        }

        if (args.contains("--list-devices")) {
            const auto inNames = DeviceEnumeration::inputs();
            const auto outNames = DeviceEnumeration::outputs();
            std::cout << "Input devices:\n";
            for (const auto& n : inNames) std::cout << "  " << n.toStdString() << "\n";
            if (inNames.isEmpty()) std::cout << "  (none)\n";

            std::cout << "Output devices:\n";
            for (const auto& n : outNames) std::cout << "  " << n.toStdString() << "\n";
            if (outNames.isEmpty()) std::cout << "  (none)\n";
            // The process ends through TerminateProcess, which never flushes
            // stdio, so a redirected list would otherwise arrive empty.
            std::cout.flush();

            quit();
            return;
        }

        int idx = args.indexOf("--screenshot");
        if (idx >= 0 && idx + 1 < args.size()) {
            const juce::File outPath(args[idx + 1]);
            outPath.getParentDirectory().createDirectory();
            // Positional size args stay backward compatible; any known view
            // name among the trailing args selects the captured view.
            int shotW = 1600;
            int shotH = 900;
            bool haveW = false;
            AppView shotView = AppView::Rack;
            juce::String shotEffect;
            juce::String shotTheme = theme::kDarkId;
            for (int a = idx + 2; a < args.size(); ++a) {
                const auto tok = args[a].toLowerCase();
                if (tok.isEmpty()) continue;
                if (tok == "--theme" && a + 1 < args.size()) {
                    shotTheme = args[++a].unquoted();
                } else if (tok == "mixer") shotView = AppView::Mixer;
                else if (tok == "rack" || tok == "racks") shotView = AppView::Rack;
                else if (tok == "io" || tok == "i/o") shotView = AppView::IO;
                else if (tok == "saves") shotView = AppView::Saves;
                else if (tok == "record") shotView = AppView::Record;
                else if (tok == "settings") shotView = AppView::Settings;
                else if (tok == "patches" || tok == "patch") shotView = AppView::Patches;
                else if (tok == "multiband" || tok == "deesser" || tok == "limiter"
                         || tok == "spectral" || tok == "feedback") shotEffect = tok;
                else if (tok.containsOnly("0123456789")) {
                    if (!haveW) { shotW = juce::jmax(1, tok.getIntValue()); haveW = true; }
                    else shotH = juce::jmax(1, tok.getIntValue());
                }
            }
            theme::loadAndApplyTheme(shotTheme, nativeChrome::isSystemLightMode());
            lookAndFeel = std::make_unique<ConsoleLookAndFeel>();
            juce::LookAndFeel::setDefaultLookAndFeel(lookAndFeel.get());
            auto* comp = new MainComponent();
            comp->selectView(shotView);
            comp->setSize(shotW, shotH);
            // Visual diagnostics: build one built-in on the first channel,
            // focus it in the rack editor bay, and paint one timer frame so
            // the screenshot shows its traces instead of an empty pane.
            juce::Component* focusedEffect = nullptr;
            if (shotEffect.isNotEmpty() && shotView == AppView::Rack) {
                if (!comp->getChannelsForDiagnostics().empty()) {
                    const auto afterInsert = [&focusedEffect, shotEffect] {
                        if (focusedEffect != nullptr) {
                            if (shotEffect == "multiband")
                                static_cast<MultibandWindow*>(focusedEffect)->timerCallback();
                            else if (shotEffect == "deesser")
                                static_cast<DeEsserWindow*>(focusedEffect)->timerCallback();
                            else if (shotEffect == "spectral")
                                static_cast<SpectralDenoiserWindow*>(focusedEffect)->timerCallback();
                            else if (shotEffect == "feedback")
                                static_cast<FeedbackSuppressorWindow*>(focusedEffect)->timerCallback();
                            else
                                static_cast<LimiterWindow*>(focusedEffect)->timerCallback();
                            focusedEffect->repaint();
                        }
                    };
                    if (shotEffect == "multiband") {
                        focusedEffect = comp->focusDiagnosticsEffect(pluginrack::ChainItemType::Multiband);
                        afterInsert();
                    } else if (shotEffect == "deesser") {
                        focusedEffect = comp->focusDiagnosticsEffect(pluginrack::ChainItemType::DeEsser);
                        afterInsert();
                    } else if (shotEffect == "limiter") {
                        focusedEffect = comp->focusDiagnosticsEffect(pluginrack::ChainItemType::Limiter);
                        afterInsert();
                    } else if (shotEffect == "spectral") {
                        focusedEffect = comp->focusDiagnosticsEffect(pluginrack::ChainItemType::SpectralDenoiser);
                        afterInsert();
                    } else if (shotEffect == "feedback") {
                        focusedEffect = comp->focusDiagnosticsEffect(pluginrack::ChainItemType::FeedbackSuppressor);
                        afterInsert();
                    }
                }
            }
            juce::Image snapshot = comp->createComponentSnapshot(comp->getLocalBounds(), false, 1.0f);
            juce::PNGImageFormat png;
            if (auto stream = outPath.createOutputStream()) {
                png.writeImageToStream(snapshot, *stream);
            }
            delete comp;
            juce::LookAndFeel::setDefaultLookAndFeel(nullptr);
            lookAndFeel.reset();
            quit();
            return;
        }

        // The diagnostics below that render through the child host, the UI host
        // or an in-process plugin need no window and no audio. Building the
        // window for them would open every endpoint a second time beside the
        // running GUI (which is what can wake a driver bug) and would let the
        // test exit path rewrite the shared scene. Only the Add-VST and
        // load-save probes exercise the real app and need the GUI.
        const bool headlessDiagnostic =
            args.contains("--test-crash-report") || args.contains("--test-child-null")
            || args.contains("--test-child-host") || args.contains("--test-child-fault")
            || args.contains("--test-child-sidechain")
            || args.contains("--test-child-latency")
            || args.contains("--test-child-parameters")
            || args.contains("--test-child-parameters-many")
            || args.contains("--test-ui-host-embed") || args.contains("--test-ui-host-param")
            || args.contains("--test-ui-host-fault") || args.contains("--test-ui-host-audio")
            || args.contains("--test-ui-host-lifecycle")
            || args.contains("--test-ui-host-linux")
            || args.contains("--test-app-capture")
            || args.contains("--test-plugin");
        if (!headlessDiagnostic) {
            juce::PropertiesFile::Options storageOptions;
            storageOptions.applicationName = "PluginRack";
            storageOptions.filenameSuffix = ".settings";
            storageOptions.folderName = appPaths::dataRoot().getFullPathName();
            storageOptions.osxLibrarySubFolder = "Application Support";
            properties.setStorageParameters(storageOptions);
            // The soak harness closes the window and waits for a real shutdown.
            const bool closeToTray = appPaths::soakProfile().isEmpty() &&
                properties.getUserSettings()->getBoolValue("closeToTray", true);
            const bool liveWarmEditors =
                properties.getUserSettings()->getBoolValue("liveWarmEditors", false);
            activeThemeId =
                properties.getUserSettings()->getValue("theme", theme::kDarkId);
            const auto initialTheme =
                theme::loadAndApplyTheme(activeThemeId, nativeChrome::isSystemLightMode());
            activeThemeId = initialTheme.requestedId;

            lookAndFeel = std::make_unique<ConsoleLookAndFeel>();
            juce::LookAndFeel::setDefaultLookAndFeel(lookAndFeel.get());
            tooltipWindow = std::make_unique<juce::TooltipWindow>(nullptr, 100);
            // Right-click value entry for dials that have no value box of their own,
            // and last-touched tracking for the rack's touch-and-slide strip.
            slider_touch::installRightClickEditor();
            // A previous run can have changed a Windows endpoint's default format
            // and died before shutdown. Restore it only here, in the process that is
            // about to open the devices and owns them: child hosts and scanners run
            // this executable too and must not rewrite machine-wide endpoint state.
            DeviceStream::restoreOriginalEndpointFormats();

            mainWindow = std::make_unique<MainWindow>(
                closeToTray, liveWarmEditors,
                initialTheme.requestedId, initialTheme.warning,
                initialTheme.fellBackToDark || initialTheme.warning.isNotEmpty(),
                [this](bool enabled) {
                    properties.getUserSettings()->setValue("closeToTray", enabled);
                    properties.getUserSettings()->saveIfNeeded();
                },
                [this](bool enabled) {
                    properties.getUserSettings()->setValue("liveWarmEditors", enabled);
                    properties.getUserSettings()->saveIfNeeded();
                },
                [this](const juce::String& themeId) {
                    applyThemeLive(themeId, true);
                });

            systemThemeWatcher = std::make_unique<nativeChrome::SystemThemeWatcher>(
                [this](bool) {
                    if (activeThemeId == theme::kSystemId)
                        applyThemeLive(theme::kSystemId, false);
                });

            if (auto* main = dynamic_cast<MainComponent*>(mainWindow->getContentComponent())) {
                main->onOpenSecondWindow = [this] { openSecondWindow(); };
                // Live recording: only folder, sample format and tap point
                // persist; armed tracks are session state.
                auto* user = properties.getUserSettings();
                auto& engine = main->engine();
                engine.setRecordFolder(user->getValue("recordFolder", {}));
                pluginrack::RecordFormat format;
                format.sample = user->getIntValue("recordFloat32", 0) != 0
                                    ? pluginrack::WavSampleFormat::Float32
                                    : pluginrack::WavSampleFormat::Pcm24;
                format.tap = user->getIntValue("recordPostFader", 0) != 0
                                 ? pluginrack::RecordTapPoint::PostFader
                                 : pluginrack::RecordTapPoint::PreFader;
                engine.setRecordFormat(format);
                main->settings().refreshRecordSettings();
                main->recordTab().refreshSettings();
                // Shared by Settings and the Record tab: one persistence path.
                const auto persistRecordSettings = [this, main] {
                    auto* settings = properties.getUserSettings();
                    const auto current = main->engine().getRecordFormat();
                    settings->setValue("recordFolder", main->engine().getRecordFolder());
                    settings->setValue("recordFloat32",
                                       current.sample == pluginrack::WavSampleFormat::Float32 ? 1 : 0);
                    settings->setValue("recordPostFader",
                                       current.tap == pluginrack::RecordTapPoint::PostFader ? 1 : 0);
                    settings->saveIfNeeded();
                };
                main->settings().onRecordSettingsChanged = persistRecordSettings;
                main->recordTab().onRecordSettingsChanged = persistRecordSettings;
            }
        }

        // Diagnostic: drives the real Add-VST path (the same call the rack's
        // picker makes) once the window and audio are up, then reports whether
        // the message thread came back.
        const int addStart = args.indexOf("--test-add");
        if (mainWindow != nullptr && addStart >= 0 && addStart + 1 < args.size()) {
            const juce::File addFile(args[addStart + 1].unquoted());
            juce::Timer::callAfterDelay(8000, [this, addFile] {
                juce::Logger::writeToLog("test-add: inserting " + addFile.getFileName());
                if (auto* component =
                        dynamic_cast<MainComponent*>(mainWindow->getContentComponent())) {
                    component->rack().insertPlugin(addFile);
                }
                // Probe for load stalls: compare this line's timestamp with the
                // insertion line. A multi-second gap means creation held the
                // message thread, which JUCE's synchronous VST3 creation does.
                juce::Timer::callAfterDelay(5000, [] {
                    juce::Logger::writeToLog("test-add: message-thread probe");
                });
                juce::Timer::callAfterDelay(15000, [] {
                    juce::Logger::writeToLog("test-add: still alive after 15 s, quitting");
                    if (auto* app = juce::JUCEApplication::getInstance()) app->quit();
                });
            });
        }

        // Lifecycle diagnostic: loads a named save after the first scene and
        // audio are up, then reports whether the message thread survives the
        // swap. Reproduces the editor-after-processor crash without the UI.
        const int loadStart = args.indexOf("--test-load-save");
        if (mainWindow != nullptr && loadStart >= 0 && loadStart + 1 < args.size()) {
            const auto saveName = args[loadStart + 1].unquoted();
            juce::Timer::callAfterDelay(8000, [this, saveName] {
                juce::Logger::writeToLog("test-load-save: loading " + saveName);
                if (auto* component =
                        dynamic_cast<MainComponent*>(mainWindow->getContentComponent())) {
                    const auto error = component->loadSaveForDiagnostics(saveName);
                    juce::Logger::writeToLog(error.isEmpty()
                                                 ? "test-load-save: loaded, still alive"
                                                 : "test-load-save: " + error);
                }
                juce::Timer::callAfterDelay(15000, [] {
                    juce::Logger::writeToLog("test-load-save: still alive after 15 s, quitting");
                    if (auto* app = juce::JUCEApplication::getInstance()) app->quit();
                });
            });
        }

#if JUCE_WINDOWS // raises a Win32 structured exception on purpose
        // Crash-report diagnostic: faults on purpose while an insert label is
        // published, so the report's plugin attribution can be verified end to
        // end. The crash is the test; there is no other effect.
        const int crashReportIndex = args.indexOf("--test-crash-report");
        if (crashReportIndex >= 0) {
            const auto labelFile = crashReportIndex + 1 < args.size()
                                       ? args[crashReportIndex + 1].unquoted()
                                       : juce::String("Test.vst3");
            const auto label = std::string("Vox insert 1 \"Test\" [")
                               + juce::File(labelFile).getFileName().toStdString() + "]";
            crash_context::setCurrentRender(crash_context::registerLabel(label));
            std::cout << "test-crash-report: faulting while rendering '" << label << "'\n";
            std::cout.flush();
            ::RaiseException(0xC0000005u, 0, 0, nullptr);
            return; // not reached
        }

#endif // JUCE_WINDOWS (crash-report diagnostic)

        // Child-host null test (phase 1 gate): renders the same deterministic
        // input through an in-process instance and through the child host, then
        // compares them sample by sample. Passing proves the child path is not
        // just "non-silent" but the same DSP.
        const int nullTestIndex = args.indexOf("--test-child-null");
        if (nullTestIndex >= 0 && nullTestIndex + 1 < args.size()) {
            const juce::File nullTestFile(args[nullTestIndex + 1].unquoted());
            // With --param-edit the diagnostic also proves parameter transport:
            // the same normalised edit is made on the in-process reference and
            // pushed to the child, and both must still render the same audio.
            const bool paramEdit = args.contains("--param-edit");
            // Message thread: the in-process instance must be created there
            // (JUCE loads the plugin DLL on the creating thread), and so must
            // the comparison, since it renders through that instance.
            juce::MessageManager::callAsync([nullTestFile, paramEdit] {
                constexpr double rate = 48000.0;
                constexpr int blockSize = 256;
                constexpr int blocks = 200;

                const auto fail = [](const juce::String& result) {
                    juce::Logger::writeToLog("test-child-null: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    // Skip plugin teardown for the same reason the app's
                    // shutdown does: some VST3s block forever in their dtor.
                    ::exit(1);
                };

                // Deterministic input: a sine whose amplitude and frequency
                // drift slowly, plus an impulse every 32 samples, so both
                // linear and time-domain behaviour is exercised.
                const auto makeBlock = [rate, blockSize](int index, double& phase) {
                    juce::AudioBuffer<float> block(2, blockSize);
                    const double step = 2.0 * juce::MathConstants<double>::pi
                                        * (220.0 + 40.0 * std::sin(index * 0.01)) / rate;
                    for (int i = 0; i < blockSize; ++i) {
                        const auto gain = 0.2 + 0.1 * std::sin(index * 0.02);
                        auto sample = static_cast<float>(gain * std::sin(phase));
                        const int absolute = index * blockSize + i;
                        if (absolute % 32 == 0) sample += 0.35f;
                        block.setSample(0, i, sample);
                        block.setSample(1, i, sample * -1.0f); // channel identity
                        phase += step;
                    }
                    return block;
                };

                // In-process reference.
                auto reference = PluginHost::loadFromFile(nullTestFile, rate, blockSize);
                if (reference.error.isNotEmpty() || reference.instance == nullptr) {
                    fail("failed - in-process load: "
                         + (reference.error.isNotEmpty() ? reference.error
                                                         : juce::String("no instance")));
                }
                PluginHost inProcess;
                inProcess.prepareToPlay(rate, blockSize);
                inProcess.adopt(reference);

                // Second in-process instance, same input. This is the control:
                // a plugin that randomises per instance (analog-modelled
                // components, per-instance seeds) differs against itself too,
                // and then a child difference is not a transport fault.
                auto referenceTwo = PluginHost::loadFromFile(nullTestFile, rate, blockSize);
                if (referenceTwo.error.isNotEmpty() || referenceTwo.instance == nullptr) {
                    fail("failed - second in-process load: "
                         + (referenceTwo.error.isNotEmpty() ? referenceTwo.error
                                                            : juce::String("no instance")));
                }
                PluginHost inProcessTwo;
                inProcessTwo.prepareToPlay(rate, blockSize);
                inProcessTwo.adopt(referenceTwo);

                // Child host.
                PluginHost child;
                child.prepareToPlay(rate, blockSize);
                juce::String childError;
                if (!child.loadChildHost(nullTestFile, 0, {}, rate, blockSize, 20000, childError)) {
                    fail("failed - child load: " + childError);
                }

                juce::AudioBuffer<float> referenceOutput(2, blockSize * blocks);
                juce::AudioBuffer<float> referenceTwoOutput(2, blockSize * blocks);
                juce::AudioBuffer<float> childOutput(2, blockSize * blocks);
                double phase = 0.0;
                const auto input = [&makeBlock, &phase, blocks, blockSize] {
                    juce::AudioBuffer<float> all(2, blockSize * blocks);
                    for (int i = 0; i < blocks; ++i) {
                        auto block = makeBlock(i, phase);
                        for (int channel = 0; channel < 2; ++channel) {
                            all.copyFrom(channel, i * blockSize, block, channel, 0, blockSize);
                        }
                    }
                    return all;
                }();

                const auto renderThrough = [&input, blocks, blockSize](PluginHost& host,
                                                            juce::AudioBuffer<float>& output) {
                    for (int i = 0; i < blocks; ++i) {
                        juce::AudioBuffer<float> block(2, blockSize);
                        for (int channel = 0; channel < 2; ++channel) {
                            block.copyFrom(channel, 0, input, channel, i * blockSize, blockSize);
                        }
                        host.processBlock(block);
                        for (int channel = 0; channel < 2; ++channel) {
                            output.copyFrom(channel, i * blockSize, block, channel, 0, blockSize);
                        }
                    }
                };

                renderThrough(inProcess, referenceOutput);
                renderThrough(inProcessTwo, referenceTwoOutput);
                renderThrough(child, childOutput);

                const auto compare = [blocks, blockSize](const juce::AudioBuffer<float>& a,
                                              const juce::AudioBuffer<float>& b) {
                    auto result = std::make_pair(0.0f, 0);
                    for (int channel = 0; channel < 2; ++channel) {
                        const auto* left = a.getReadPointer(channel);
                        const auto* right = b.getReadPointer(channel);
                        for (int i = 0; i < blocks * blockSize; ++i) {
                            if (left[i] != right[i]) ++result.second;
                            result.first = juce::jmax(result.first, std::abs(left[i] - right[i]));
                        }
                    }
                    return result;
                };

                const auto [baselineDiff, baselineCount] =
                    compare(referenceOutput, referenceTwoOutput);
                const auto [maxDifference, differingSamples] =
                    compare(referenceOutput, childOutput);

                const auto summary = juce::String("in-process peak ")
                                     + juce::String(referenceOutput.getMagnitude(0, 0,
                                                                                 blocks * blockSize),
                                                    6)
                                     + ", child peak "
                                     + juce::String(childOutput.getMagnitude(0, 0, blocks * blockSize),
                                                    6)
                                     + ", max diff " + juce::String(maxDifference, 8) + ", "
                                     + juce::String(differingSamples) + " differing samples"
                                     + "; baseline (in-process vs in-process) max diff "
                                     + juce::String(baselineDiff, 8) + ", "
                                     + juce::String(baselineCount) + " differing samples";

                // The plugin sets its own floor: compare the child against the
                // in-process instance, but only call it a transport fault when
                // it differs by more than the plugin differs from itself.
                const bool identical = differingSamples == 0;
                const bool withinTolerance = maxDifference <= juce::jmax(1.0e-6f, baselineDiff);
                const auto result = identical ? juce::String("identical - ") + summary
                                    : withinTolerance
                                        ? juce::String("within tolerance - ") + summary
                                        : juce::String("FAILED - ") + summary;

                // Parameter transport leg: push real edits to the child, make
                // the same edits on the reference, then require the two to
                // still agree. This is what proves the ring actually reaches
                // the child's instance rather than only being written.
                //
                // Every parameter is moved to a deterministic pattern: one
                // hand-picked parameter may be inaudible (a mode selector, a
                // bypass), which would make an agreement prove nothing. Both
                // instances get the same values, so the comparison stays valid
                // whatever the plugin does with them.
                if (paramEdit) {
                    const auto tolerance = juce::jmax(1.0e-6f, baselineDiff);
                    auto& parameters = reference.instance->getParameters();
                    juce::AudioBuffer<float> preEditReference(referenceOutput);
                    int pushed = 0;
                    int refused = 0;
                    for (int i = 0; i < parameters.size(); ++i) {
                        if (parameters[i] == nullptr) continue;
                        const auto value = (i % 2 == 0) ? 0.3f : 0.7f;
                        parameters[i]->setValueNotifyingHost(value);
                        if (child.setChildParameter(i, value)) ++pushed;
                        else ++refused;
                    }
                    // The child drains its parameter ring on its own service
                    // loop; give it a few iterations before rendering.
                    juce::Thread::sleep(80);
                    renderThrough(inProcess, referenceOutput);
                    renderThrough(child, childOutput);
                    const auto [editedDiff, editedCount] = compare(referenceOutput, childOutput);
                    const auto [editDelta, editDeltaCount] = compare(referenceOutput, preEditReference);

                    auto paramResult = juce::String("param edit: ")
                                       + juce::String(pushed) + " pushed, "
                                       + juce::String(refused) + " refused; reference move "
                                       + juce::String(editDelta, 8) + " ("
                                       + juce::String(editDeltaCount) + " samples), "
                                       + "child-vs-reference max diff "
                                       + juce::String(editedDiff, 8) + ", "
                                       + juce::String(editedCount) + " differing samples ("
                                       + juce::String(tolerance, 8) + " allowed)";
                    bool paramOk = refused == 0 && editedDiff <= tolerance;
                    if (editDelta <= tolerance) {
                        // Nothing to compare against: report it as such rather
                        // than claiming the transport was proven.
                        paramResult << " - inconclusive (the edits did not alter output)";
                        paramOk = true;
                    }
                    if (!paramOk) paramResult << " - FAILED";
                    juce::Logger::writeToLog("test-child-null: " + paramResult);
                    std::cout << paramResult.toStdString() << "\n";
                    std::cout.flush();
                    if (!paramOk) ::exit(1);
                }

                juce::Logger::writeToLog("test-child-null: " + result);
                std::cout << result.toStdString() << "\n";
                std::cout.flush();
                ::exit(identical || withinTolerance ? 0 : 1);
            });
            return;
        }

        // Child-host side-chain key test: renders a silent main block with a
        // constant key through the child and requires the key on the output.
        // The fault plugin's "sidechain" mode copies inputs 2/3 to outputs 0/1,
        // proving the key crossed the shared mapping into the child's DSP.
        // No window, no devices: like the fault test above, this diagnostic
        // only exercises the child through PluginProcessHost.
        const int sidechainTestIndex = args.indexOf("--test-child-sidechain");
        if (sidechainTestIndex >= 0 && sidechainTestIndex + 1 < args.size()) {
            const juce::File sidechainTestFile(args[sidechainTestIndex + 1].unquoted());
            juce::Thread::launch([sidechainTestFile] {
                const auto finish = [](bool passed, const juce::String& result) {
                    juce::Logger::writeToLog("test-child-sidechain: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };

                PluginHost host;
                host.prepareToPlay(48000.0, 256);

                juce::String error;
                if (!host.loadChildHost(sidechainTestFile, 0, {}, 48000.0, 256, 20000, error)) {
                    finish(false, juce::String("SIDECHAIN child load failed: ") + error);
                    return;
                }

                juce::AudioBuffer<float> block(2, 256);
                block.clear();
                float keyL[256], keyR[256];
                std::fill(std::begin(keyL), std::end(keyL), 0.75f);
                std::fill(std::begin(keyR), std::end(keyR), -0.25f);
                host.processBlock(block, false, keyL, keyR, 256);
                const float left = block.getSample(0, 0);
                const float right = block.getSample(1, 0);
                const auto line = juce::String("SIDECHAIN left=") + juce::String(left)
                    + " right=" + juce::String(right);
                finish(std::abs(left - 0.75f) < 0.01f && std::abs(right + 0.25f) < 0.01f, line);
            });
            return;
        }

        // Per-app capture diagnostic: opens the named "App audio: ..." device
        // for two seconds and passes when the app's audio reached the callback.
        // Needs a running audio server with that app playing, so it is for a
        // person or a prepared machine, not for CI.
        const int appCaptureIndex = args.indexOf("--test-app-capture");
        if (appCaptureIndex >= 0 && appCaptureIndex + 1 < args.size()) {
            const juce::String deviceName(args[appCaptureIndex + 1].unquoted());
            juce::Thread::launch([deviceName] {
                struct MeterCallback final : juce::AudioIODeviceCallback {
                    void audioDeviceAboutToStart(juce::AudioIODevice*) override {}
                    void audioDeviceStopped() override {}
                    void audioDeviceIOCallbackWithContext(
                        const float* const* inputs, int numInputs, float* const*, int,
                        int numSamples, const juce::AudioIODeviceCallbackContext&) override {
                        for (int ch = 0; ch < numInputs; ++ch)
                            for (int i = 0; i < numSamples; ++i) {
                                sumSquares += static_cast<double>(inputs[ch][i]) * inputs[ch][i];
                                ++samples;
                            }
                        ++blocks;
                    }
                    std::atomic<double> sumSquares{0.0};
                    std::atomic<std::int64_t> samples{0};
                    std::atomic<int> blocks{0};
                };
                const auto finish = [](bool passed, const juce::String& result) {
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };
                WasapiLoopbackDevice device(deviceName);
                juce::BigInteger channels;
                channels.setRange(0, 2, true);
                const auto error = device.open(channels, {}, 48000.0, 480);
                if (error.isNotEmpty()) {
                    finish(false, "APPCAPTURE open failed: " + error);
                    return;
                }
                MeterCallback meter;
                device.start(&meter);
                juce::Thread::sleep(2000);
                device.stop();
                device.close();
                const auto count = meter.samples.load();
                const double rms = count > 0 ? std::sqrt(meter.sumSquares.load() / static_cast<double>(count)) : 0.0;
                finish(rms > 0.001, "APPCAPTURE blocks=" + juce::String(meter.blocks.load())
                                        + " rms=" + juce::String(rms, 4));
            });
            return;
        }

        // Child live-latency diagnostic: the fault plugin's "latency" mode
        // passes audio and raises its reported latency at the trigger block.
        // The app must notice through the per-block header and hand up the new
        // value, without a reload or a control poll of its own.
        const int latencyTestIndex = args.indexOf("--test-child-latency");
        if (latencyTestIndex >= 0 && latencyTestIndex + 1 < args.size()) {
            const juce::File latencyTestFile(args[latencyTestIndex + 1].unquoted());
            juce::Thread::launch([latencyTestFile] {
                const auto finish = [](bool passed, const juce::String& result) {
                    juce::Logger::writeToLog("test-child-latency: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };

                PluginHost host;
                host.prepareToPlay(48000.0, 256);
                juce::String error;
                if (!host.loadChildHost(latencyTestFile, 0, {}, 48000.0, 256, 20000, error)) {
                    finish(false, juce::String("LATENCY child load failed: ") + error);
                    return;
                }

                juce::AudioBuffer<float> block(2, 256);
                // The trigger is block 20 (FaultPlugin default). Render well
                // past it, then a few extra blocks for the VST3 wrapper to hand
                // the updated latency back to this process.
                constexpr int blocks = 40;
                bool earlyOk = true;
                for (int i = 0; i < blocks; ++i) {
                    for (int channel = 0; channel < 2; ++channel)
                        juce::FloatVectorOperations::fill(block.getWritePointer(channel), 0.5f, 256);
                    host.processBlock(block, false);
                    if (i < 10
                        && (host.getLatencyRevision() != 0 || host.getLatencySamples() != 0))
                        earlyOk = false;
                    // Pace the loop like a real audio callback (256 frames at
                    // 48 kHz is 5.3 ms): the child learns of a latency change
                    // through its message thread, which cannot run if the
                    // blocks are submitted back to back.
                    juce::Thread::sleep(5);
                }

                const auto revision = host.getLatencyRevision();
                const bool refreshed = host.refreshLatencyCache();
                const int latency = host.getLatencySamples();
                host.stopChildHost();

                const bool passed = earlyOk && revision > 0 && refreshed && latency == 64;
                finish(passed, juce::String(passed ? "PASS - " : "FAIL - ")
                                   + "revision=" + juce::String(static_cast<juce::int64>(revision))
                                   + " latency=" + juce::String(latency)
                                   + " early=" + (earlyOk ? "clean" : "changed-too-early"));
            });
            return;
        }

        // Bulk metadata diagnostic: the fault plugin adds 2,047 long-named
        // parameters when PLUGINRACK_TEST_MANY_PARAMS=1. The reply cannot fit
        // one control payload, so the parent must assemble it from chunks.
        const int manyParamTestIndex = args.indexOf("--test-child-parameters-many");
        if (manyParamTestIndex >= 0 && manyParamTestIndex + 1 < args.size()) {
            const juce::File paramTestFile(args[manyParamTestIndex + 1].unquoted());
            juce::Thread::launch([paramTestFile] {
                PluginHost host;
                const auto finish = [&host](bool passed, const juce::String& result) {
                    host.stopChildHost();
                    juce::Logger::writeToLog("test-child-parameters-many: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };

                host.prepareToPlay(48000.0, 256);
                juce::String error;
                if (!host.loadChildHost(paramTestFile, 0, {}, 48000.0, 256, 20000, error)) {
                    finish(false, juce::String("PARAMETERS-MANY child load failed: ") + error);
                    return;
                }
                if (!host.requestParameterInfo(20000, error)) {
                    finish(false, juce::String("PARAMETERS-MANY request failed: ") + error);
                    return;
                }
                const auto info = host.parameterInfo();
                // 2,040 explicit parameters plus the VST3 wrapper's bypass.
                bool ok = info.size() == 2041;
                if (ok) {
                    for (int i = 0; i < static_cast<int>(info.size()); ++i) {
                        if (info[static_cast<std::size_t>(i)].index != i
                            || info[static_cast<std::size_t>(i)].name.isEmpty()) {
                            ok = false;
                            break;
                        }
                    }
                }
                finish(ok, (ok ? juce::String("PASS - ")
                               : juce::String("FAIL - "))
                                + juce::String(static_cast<int>(info.size()))
                                + " parameter(s)");
            });
            return;
        }

        // Child parameter-metadata diagnostic: loads one bundle in the child
        // process only, asks it for its parameter list, and requires at least
        // one parameter with a non-empty name and a normalised default. No
        // window, no devices: only the child control channel is exercised.
        const int paramTestIndex = args.indexOf("--test-child-parameters");
        if (paramTestIndex >= 0 && paramTestIndex + 1 < args.size()) {
            const juce::File paramTestFile(args[paramTestIndex + 1].unquoted());
            juce::Thread::launch([paramTestFile] {
                PluginHost host;
                const auto finish = [&host](bool passed, const juce::String& result) {
                    // Reap the child before leaving; ::exit alone would skip
                    // PluginHost's destructor and leave the child to its
                    // parent watcher.
                    host.stopChildHost();
                    juce::Logger::writeToLog("test-child-parameters: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };

                host.prepareToPlay(48000.0, 256);

                juce::String error;
                if (!host.loadChildHost(paramTestFile, 0, {}, 48000.0, 256, 20000, error)) {
                    finish(false, juce::String("PARAMETERS child load failed: ") + error);
                    return;
                }
                if (!host.requestParameterInfo(5000, error)) {
                    finish(false, juce::String("PARAMETERS request failed: ") + error);
                    return;
                }
                const auto info = host.parameterInfo();
                bool ok = false;
                juce::String detail = juce::String(static_cast<int>(info.size())) + " parameter(s)";
                for (const auto& entry : info) {
                    detail += "; [" + juce::String(entry.index) + "] '" + entry.name
                              + "' default=" + juce::String(entry.defaultValue, 4);
                    if (entry.name.isNotEmpty() && entry.defaultValue >= 0.0f
                        && entry.defaultValue <= 1.0f) {
                        ok = true;
                    }
                }
                finish(ok, (ok ? juce::String("PASS - ") : juce::String("FAIL - ")) + detail);
            });
            // No window, no devices: this diagnostic only exercises the child
            // through PluginHost, so it must not open the audio rig.
            return;
        }

#if JUCE_WINDOWS // the out-of-process editor host is Windows-only for now
        // UI host embed diagnostic: launches --plugin-ui-host for one bundle,
        // checks the editor stays hidden until the first show command, then
        // checks it is parented to a hidden test window. Also round-trips
        // UiLaunch through its argument form (path with spaces, null and
        // non-null parent) and rejects malformed fields. No devices or audio.
        const int uiEmbedTestIndex = args.indexOf("--test-ui-host-embed");
        if (uiEmbedTestIndex >= 0 && uiEmbedTestIndex + 1 < args.size()) {
            const juce::File uiEmbedTestFile(args[uiEmbedTestIndex + 1].unquoted());
            juce::Thread::launch([uiEmbedTestFile] {
                juce::ChildProcess child;
                HWND parent = nullptr;
                // Owns both handles: a failed assertion anywhere below must not
                // leak a running host or its test window, so every path kills
                // and waits for the child and destroys the window before exit.
                const auto finish = [&](bool passed, const juce::String& result) {
                    juce::Logger::writeToLog("test-ui-host-embed: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    if (child.isRunning()) {
                        child.kill();
                        child.waitForProcessToFinish(3000);
                    }
                    if (parent != nullptr) {
                        ::DestroyWindow(parent);
                        parent = nullptr;
                    }
                    ::exit(passed ? 0 : 1);
                };
                const auto check = [&](bool ok, const juce::String& what) {
                    if (!ok) finish(false, juce::String("FAIL - ") + what);
                };

                // UiLaunch argument round trip, including a path with spaces
                // and a null parent; the parser must reject a missing field,
                // an extra field and non-numeric id/HWND text.
                {
                    const pluginHostIpc::UiLaunch probe{
                        juce::File("C:\\plug dir\\probe.vst3"), 4242, "probe-channel", nullptr
                    };
                    const auto roundTripped =
                        pluginHostIpc::UiLaunch::parse(probe.toArguments("PluginRack.exe"));
                    check(roundTripped.isValid(), "UiLaunch round trip is not valid");
                    check(roundTripped.pluginFile.getFullPathName()
                              == probe.pluginFile.getFullPathName(),
                          "UiLaunch round trip lost the file path");
                    check(roundTripped.uniqueId == 4242,
                          "UiLaunch round trip lost the unique id");
                    check(roundTripped.channelName == "probe-channel",
                          "UiLaunch round trip lost the channel name");
                    check(roundTripped.parentHwnd == nullptr,
                          "UiLaunch round trip lost the null parent");

                    void* const fakeParent = reinterpret_cast<void*>(
                        static_cast<std::uintptr_t>(0x00012340));
                    const pluginHostIpc::UiLaunch withParent{ probe.pluginFile, 4242,
                                                              "probe-channel", fakeParent };
                    const auto parentTripped = pluginHostIpc::UiLaunch::parse(
                        withParent.toArguments("PluginRack.exe"));
                    check(parentTripped.parentHwnd == fakeParent,
                          "UiLaunch round trip lost the parent HWND");

                    const auto full = withParent.toArguments("PluginRack.exe");
                    juce::StringArray missing = full;
                    missing.remove(missing.size() - 1);
                    check(!pluginHostIpc::UiLaunch::parse(missing).isValid(),
                          "UiLaunch parse accepted a missing field");
                    juce::StringArray extra = full;
                    extra.add("junk");
                    check(!pluginHostIpc::UiLaunch::parse(extra).isValid(),
                          "UiLaunch parse accepted an extra field");
                    // [exe, switch, file, id, channel, hwnd]: the id is at 3.
                    juce::StringArray badId = full;
                    badId.set(3, "12ab");
                    check(!pluginHostIpc::UiLaunch::parse(badId).isValid(),
                          "UiLaunch parse accepted a non-numeric id");
                    juce::StringArray badHwnd = full;
                    badHwnd.set(5, "12ab");
                    check(!pluginHostIpc::UiLaunch::parse(badHwnd).isValid(),
                          "UiLaunch parse accepted a non-numeric HWND");
                }

                // Live embed: the diagnostic owns the channel (creates the UI
                // section, the UI parameter section and both events), then the
                // UI host opens them. The PID suffix keeps this run off stale
                // mappings orphaned by an earlier killed run.
                const auto channel =
                    pluginHostIpc::sharedNameFor(uiEmbedTestFile.getFullPathName()) + "-ui-test-"
                    + juce::String(static_cast<int>(::GetCurrentProcessId()));
                pluginHostIpc::NamedSection uiSection;
                const auto uiName = pluginHostIpc::uiSectionNameFor(channel);
                check(uiSection.create(uiName.toWideCharPointer(),
                                       sizeof(pluginHostIpc::UiSection)),
                      "could not create the UI section");
                pluginHostIpc::NamedSection uiParamSection;
                const auto uiParamName = pluginHostIpc::uiParamSectionNameFor(channel);
                check(uiParamSection.create(uiParamName.toWideCharPointer(),
                                            sizeof(pluginHostIpc::UiParamSection)),
                      "could not create the UI parameter section");
                pluginHostIpc::NamedEvent uiRequestEvent;
                pluginHostIpc::NamedEvent uiResponseEvent;
                const auto uiReqName = pluginHostIpc::uiRequestEventNameFor(channel);
                const auto uiRspName = pluginHostIpc::uiResponseEventNameFor(channel);
                check(uiRequestEvent.create(uiReqName.toWideCharPointer())
                          && uiResponseEvent.create(uiRspName.toWideCharPointer()),
                      "could not create the UI events");
                auto* ui = static_cast<pluginHostIpc::UiSection*>(uiSection.data());

                parent = ::CreateWindowExW(
                    0, L"STATIC", L"ui-embed-test", WS_POPUP, 0, 0, 64, 64, nullptr,
                    nullptr, ::GetModuleHandleW(nullptr), nullptr);
                check(parent != nullptr, "could not create the parent window");

                const pluginHostIpc::UiLaunch launch{ uiEmbedTestFile, 0, channel, parent };
                const auto executable = juce::File::getSpecialLocation(
                                            juce::File::currentExecutableFile)
                                            .getFullPathName();
                check(child.start(launch.toArguments(executable),
                                  juce::ChildProcess::wantStdOut),
                      "the UI host process could not start");

                const auto childOutput = [&child] {
                    if (child.isRunning()) {
                        child.kill();
                        child.waitForProcessToFinish(3000);
                    }
                    return child.readAllProcessOutput().trim();
                };

                const auto readyDeadline =
                    juce::Time::getMillisecondCounterHiRes() + 20000.0;
                bool loaded = false;
                bool failed = false;
                for (;;) {
                    const auto state = ui->hostReady.load(std::memory_order_acquire);
                    if (state == pluginHostIpc::kUiReadyLoaded) {
                        loaded = true;
                        break;
                    }
                    if (state == pluginHostIpc::kUiReadyFailed) {
                        failed = true;
                        break;
                    }
                    if (!child.isRunning()) break;
                    if (juce::Time::getMillisecondCounterHiRes() >= readyDeadline) break;
                    juce::Thread::sleep(20);
                }
                if (!loaded) {
                    const juce::String why =
                        failed ? "the UI host reported failure"
                               : (!child.isRunning()
                                      ? "the UI host exited before it was ready"
                                      : "the UI host did not load within 20 s");
                    const juce::String sectionNote = juce::String::fromUTF8(ui->error);
                    finish(false, "FAIL - " + why + ": " + childOutput() + " [section: '"
                                     + sectionNote + "']");
                    return;
                }

                const auto editorHwnd = ui->editorHwnd.load(std::memory_order_acquire);
                check(editorHwnd != 0, "the UI host published no editor window");
                const HWND editorNative = static_cast<HWND>(
                    reinterpret_cast<void*>(static_cast<std::uintptr_t>(editorHwnd)));
                check(::GetParent(editorNative) == parent
                          && (::GetWindowLongPtrW(editorNative, GWL_STYLE) & WS_VISIBLE) == 0,
                      "the editor was not parented hidden before show");

                ui->parentHwnd.store(static_cast<std::uint64_t>(
                                         reinterpret_cast<std::uintptr_t>(parent)),
                                     std::memory_order_release);
                constexpr int bayX = 7;
                constexpr int bayY = 11;
                constexpr int bayWidth = 160;
                constexpr int bayHeight = 120;
                ui->x.store(bayX, std::memory_order_release);
                ui->y.store(bayY, std::memory_order_release);
                ui->width.store(bayWidth, std::memory_order_release);
                ui->height.store(bayHeight, std::memory_order_release);
                ui->op.store(static_cast<std::uint32_t>(pluginHostIpc::UiOp::show),
                             std::memory_order_release);
                const auto showRequest =
                    ui->responseSeq.load(std::memory_order_acquire) + 1;
                ui->requestSeq.store(showRequest, std::memory_order_release);
                uiRequestEvent.signal();
                const auto showDeadline =
                    juce::Time::getMillisecondCounterHiRes() + 5000.0;
                while (ui->responseSeq.load(std::memory_order_acquire) != showRequest
                       && child.isRunning()
                       && juce::Time::getMillisecondCounterHiRes() < showDeadline) {
                    juce::Thread::sleep(10);
                }
                check(ui->responseSeq.load(std::memory_order_acquire) == showRequest,
                      "the UI host did not answer show");
                check(static_cast<pluginHostIpc::ControlStatus>(
                          ui->status.load(std::memory_order_acquire))
                          == pluginHostIpc::ControlStatus::ok,
                      "the UI host rejected show");
                // Visible alone is not enough: the editor draws itself in a
                // window off screen before it moves into this one.
                const auto revealDeadline =
                    juce::Time::getMillisecondCounterHiRes() + 5000.0;
                while (ui->placedSeq.load(std::memory_order_acquire) != showRequest
                       && child.isRunning()
                       && juce::Time::getMillisecondCounterHiRes() < revealDeadline)
                    juce::Thread::sleep(10);

                // Three views of the same question: GetParent is the direct
                // slot, GetAncestor(GA_PARENT) walks it, IsChild tests it.
                // Cross-process parenting disagreements show up as splits here.
                const HWND actualParent = ::GetParent(editorNative);
                const HWND actualAncestor = ::GetAncestor(editorNative, GA_PARENT);
                const BOOL childFlag = ::IsChild(parent, editorNative);
                RECT embeddedRect{};
                const bool gotRect = ::GetWindowRect(editorNative, &embeddedRect) != FALSE;
                if (gotRect)
                    ::MapWindowPoints(HWND_DESKTOP, parent,
                                      reinterpret_cast<LPPOINT>(&embeddedRect), 2);
                const bool visible =
                    (::GetWindowLongPtrW(editorNative, GWL_STYLE) & WS_VISIBLE) != 0;
                const juce::String hostNote = juce::String::fromUTF8(ui->error);
                const auto values = " (editor "
                    + juce::String(static_cast<juce::int64>(editorHwnd)) + ", parent "
                    + juce::String(static_cast<juce::int64>(
                        reinterpret_cast<std::uintptr_t>(parent)))
                    + ", GetParent "
                    + juce::String(static_cast<juce::int64>(
                        reinterpret_cast<std::uintptr_t>(actualParent)))
                    + ", GetAncestor "
                    + juce::String(static_cast<juce::int64>(
                        reinterpret_cast<std::uintptr_t>(actualAncestor)))
                    + ", IsChild " + juce::String(static_cast<int>(childFlag))
                    + ", visible " + juce::String(visible ? 1 : 0)
                    + ", rect " + juce::String(static_cast<int>(embeddedRect.left)) + ","
                    + juce::String(static_cast<int>(embeddedRect.top)) + "-"
                    + juce::String(static_cast<int>(embeddedRect.right)) + ","
                    + juce::String(static_cast<int>(embeddedRect.bottom)) + ", host note '"
                    + hostNote + "')";
                if (actualAncestor != parent || childFlag == FALSE || !visible || !gotRect
                    || embeddedRect.right <= embeddedRect.left
                    || embeddedRect.bottom <= embeddedRect.top
                    || embeddedRect.left < bayX || embeddedRect.top < bayY
                    || embeddedRect.right > bayX + bayWidth
                    || embeddedRect.bottom > bayY + bayHeight)
                    finish(false, "FAIL - the editor was not shown in the test window"
                                     + values);
                const juce::String parentVerdict =
                    actualParent == parent ? "GetParent ok" : "GetParent disagrees";

                ui->op.store(static_cast<std::uint32_t>(pluginHostIpc::UiOp::close),
                             std::memory_order_release);
                const auto want = ui->responseSeq.load(std::memory_order_acquire) + 1;
                ui->requestSeq.store(want, std::memory_order_release);
                uiRequestEvent.signal();
                const auto responseDeadline =
                    juce::Time::getMillisecondCounterHiRes() + 5000.0;
                bool answered = false;
                while (juce::Time::getMillisecondCounterHiRes() < responseDeadline) {
                    if (ui->responseSeq.load(std::memory_order_acquire) == want) {
                        answered = true;
                        break;
                    }
                    if (!child.isRunning()) break;
                    juce::Thread::sleep(10);
                }
                if (!answered)
                    finish(false, "FAIL - the UI host did not answer close: " + childOutput());
                if (!child.waitForProcessToFinish(5000))
                    finish(false,
                            "FAIL - the UI host did not exit after close: " + childOutput());
                check(child.getExitCode() == 0,
                      "the UI host exited with code "
                          + juce::String(child.getExitCode()));
                finish(true, "PASS - editor parented to the test window (" + parentVerdict
                                 + ", host note '" + hostNote + "'), close ok");
            });
            // No window, no devices: this diagnostic only exercises the UI host
            // through its shared channel, so it must not open the audio rig.
            return;
        }

        // UI host parameter relay diagnostic: pushes parameter 0 = 0.25 through
        // pushParameterToHost, then requires drainParameterEdits to report it
        // back within 500 ms (the UI host applies it to its instance and its
        // parameter listener echoes it over the toApp ring). Reaps the host
        // before exit. No window, no devices.
        const int uiParamTestIndex = args.indexOf("--test-ui-host-param");
        if (uiParamTestIndex >= 0 && uiParamTestIndex + 1 < args.size()) {
            const juce::File uiParamTestFile(args[uiParamTestIndex + 1].unquoted());
            juce::Thread::launch([uiParamTestFile] {
                PluginUiHostClient client;
                const auto finish = [&client](bool passed, const juce::String& result) {
                    // Reap the UI host before exit; ::exit alone would skip the
                    // client's destructor and orphan it.
                    client.close();
                    juce::Logger::writeToLog("test-ui-host-param: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };

                juce::String error;
                if (!client.start(uiParamTestFile, 0, {}, {}, nullptr, 20000, error)) {
                    finish(false, juce::String("FAIL - start: ") + error);
                    return;
                }
                if (juce::SystemStats::getEnvironmentVariable("PLUGINRACK_TEST_FAULT", {}) == "slow_state") {
                    // Exercise both the initial timeout and a second read while the first is pending.
                    for (int limit : { 500, 50 }) {
                        if (client.stateAsBase64(limit, error).isNotEmpty() || error.isEmpty()
                            || !client.isAlive() || !client.stateReplyPending()) {
                            finish(false, "FAIL - slow state read should leave editor alive: " + error);
                            return;
                        }
                    }
                    const auto until = juce::Time::getMillisecondCounterHiRes() + 3000.0;
                    while (!client.stateReplyReady() && juce::Time::getMillisecondCounterHiRes() < until)
                        juce::Thread::sleep(10);
                    if (!client.stateReplyReady() || client.stateAsBase64(50, error).isEmpty()
                        || client.stateReplyPending()) {
                        finish(false, "FAIL - state channel did not recover: " + error);
                        return;
                    }
                }
                if (!client.pushParameterToHost(0, 0.25f)) {
                    finish(false, "FAIL - pushParameterToHost refused");
                    return;
                }
                const auto deadline = juce::Time::getMillisecondCounterHiRes() + 500.0;
                bool matched = false;
                juce::String relayedText;
                while (juce::Time::getMillisecondCounterHiRes() < deadline && !matched) {
                    client.drainParameterEdits(
                        [&matched, &relayedText](int index, float value, bool, bool,
                                                 const juce::String& text) {
                            if (index == 0 && std::abs(value - 0.25f) < 0.01f) {
                                matched = true;
                                relayedText = text;
                            }
                        });
                    if (!matched) juce::Thread::sleep(10);
                }
                finish(matched,
                       matched ? "PASS - parameter 0 echoed 0.25 (plugin text: "
                                     + (relayedText.isEmpty() ? juce::String("<none>")
                                                              : relayedText)
                                     + ")"
                               : "FAIL - no echo of parameter 0 = 0.25 within 500 ms");
            });
            // No window, no devices: this diagnostic only exercises the UI host
            // through its shared channel, so it must not open the audio rig.
            return;
        }

        // UI host audio visualisation diagnostic: publishes pre-insert stereo
        // blocks through the real PluginUiHostClient and requires the
        // isolated editor to process them. Drives the production path: nothing
        // is published before show (audioOpen is false), ten 48 kHz sine
        // blocks flow after show and the worker renders them, then hiding
        // stops the feed while the host drains. Uses a hidden STATIC parent
        // like the embed diagnostic. No devices.
        const int uiAudioTestIndex = args.indexOf("--test-ui-host-audio");
        if (uiAudioTestIndex >= 0 && uiAudioTestIndex + 1 < args.size()) {
            const juce::File uiAudioTestFile(args[uiAudioTestIndex + 1].unquoted());
            juce::Thread::launch([uiAudioTestFile] {
                PluginUiHostClient client;
                HWND parent = nullptr;
                const auto finish = [&client, &parent](bool passed,
                                                      const juce::String& result) {
                    // Reap the UI host before exit; ::exit alone would skip the
                    // client's destructor and orphan it.
                    client.close();
                    if (parent != nullptr) {
                        ::DestroyWindow(parent);
                        parent = nullptr;
                    }
                    juce::Logger::writeToLog("test-ui-host-audio: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };

                parent = ::CreateWindowExW(
                    0, L"STATIC", L"ui-audio-test", WS_POPUP, 0, 0, 64, 64, nullptr,
                    nullptr, ::GetModuleHandleW(nullptr), nullptr);
                if (parent == nullptr) {
                    finish(false, "FAIL - could not create the parent window");
                    return;
                }

                juce::String error;
                if (!client.start(uiAudioTestFile, 0, {}, {}, nullptr, 20000, error)) {
                    finish(false, juce::String("FAIL - start: ") + error);
                    return;
                }

                constexpr double rate = 48000.0;
                // Matches the host preparation (48000 Hz, 480 frames, the
                // --test-plugin probe format): the host plays blocks larger
                // than prepared dry, so a bigger block would never render.
                constexpr int frames = 480;
                juce::AudioBuffer<float> block(2, frames);
                double phase = 0.0;
                const double step = 2.0 * juce::MathConstants<double>::pi * 440.0 / rate;
                const auto fillSine = [&] {
                    for (int i = 0; i < frames; ++i) {
                        const auto sample = static_cast<float>(0.25 * std::sin(phase));
                        block.setSample(0, i, sample);
                        block.setSample(1, i, sample);
                        phase += step;
                    }
                };
                fillSine();

                // Before show the feed is closed: every publish is a no-op and
                // the worker must stay at zero.
                for (int i = 0; i < 10; ++i) client.publishAudio(block, frames, rate, frames);
                juce::Thread::sleep(100);
                if (client.audioBlocksProcessed() != 0) {
                    finish(false, "FAIL - the hidden editor processed audio before show");
                    return;
                }

                if (!client.show(parent, 0, 0, 64, 64, error)) {
                    finish(false, juce::String("FAIL - show: ") + error);
                    return;
                }
                for (int i = 0; i < 10; ++i) {
                    fillSine();
                    client.publishAudio(block, frames, rate, frames);
                }
                const auto renderDeadline =
                    juce::Time::getMillisecondCounterHiRes() + 5000.0;
                while (client.audioBlocksProcessed() == 0
                       && juce::Time::getMillisecondCounterHiRes() < renderDeadline)
                    juce::Thread::sleep(10);
                if (client.audioBlocksProcessed() == 0) {
                    finish(false, "FAIL - the isolated editor processed no audio within 5 s");
                    return;
                }

                error.clear();
                if (!client.hide(error)) {
                    finish(false, juce::String("FAIL - hide: ") + error);
                    return;
                }
                juce::Thread::sleep(100);
                const auto settled = client.audioBlocksProcessed();
                for (int i = 0; i < 10; ++i) {
                    fillSine();
                    client.publishAudio(block, frames, rate, frames);
                }
                juce::Thread::sleep(100);
                if (client.audioBlocksProcessed() != settled) {
                    finish(false, "FAIL - the hidden editor processed audio after hide");
                    return;
                }
                // A second show must restart the worker: this catches a hide
                // path that stops the feed without stopping the renderer.
                error.clear();
                if (!client.show(parent, 0, 0, 64, 64, error)) {
                    finish(false, juce::String("FAIL - second show: ") + error);
                    return;
                }
                for (int i = 0; i < 10; ++i) {
                    fillSine();
                    client.publishAudio(block, frames, rate, frames);
                }
                const auto restartDeadline =
                    juce::Time::getMillisecondCounterHiRes() + 5000.0;
                while (client.audioBlocksProcessed() == settled
                       && juce::Time::getMillisecondCounterHiRes() < restartDeadline)
                    juce::Thread::sleep(10);
                if (client.audioBlocksProcessed() == settled) {
                    finish(false, "FAIL - the render worker did not restart after show");
                    return;
                }
                error.clear();
                if (!client.hide(error)) {
                    finish(false, juce::String("FAIL - second hide: ") + error);
                    return;
                }
                finish(true, "PASS - the isolated editor rendered 48 kHz audio while shown");
            });
            // No window, no devices: this diagnostic only exercises the UI host
            // through its shared channel, so it must not open the audio rig.
            return;
        }

        // UI host fault containment diagnostic: starts the UI host with the
        // fault plugin (editor_crash/editor_hang via PLUGINRACK_TEST_FAULT),
        // waits for the start to fail or the host to die (up to 10 s total),
        // then requires this process to still be alive with no UI host left.
        // Reaps the host before exit. No window, no devices.
        const int uiFaultTestIndex = args.indexOf("--test-ui-host-fault");
        if (uiFaultTestIndex >= 0 && uiFaultTestIndex + 1 < args.size()) {
            const juce::File uiFaultTestFile(args[uiFaultTestIndex + 1].unquoted());
            juce::Thread::launch([uiFaultTestFile] {
                PluginUiHostClient client;
                const auto finish = [&client](bool passed, const juce::String& result) {
                    // Reap the UI host before exit; ::exit alone would skip the
                    // client's destructor and orphan it.
                    client.close();
                    juce::Logger::writeToLog("test-ui-host-fault: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };

                juce::String error;
                // The 5000 ms start deadline is the design's: editor_hang
                // faults the start into a timeout, editor_crash into an early
                // exit. Either way start must fail and leave no child behind.
                const bool started =
                    client.start(uiFaultTestFile, 0, {}, {}, nullptr, 5000, error);
                const int hostPid = client.processId();
                // A crash may already be gone; a hang dies to the timeout's
                // kill inside start. Wait for death up to 10 s total.
                const auto deadline = juce::Time::getMillisecondCounterHiRes() + 10000.0;
                while (client.isAlive()
                       && juce::Time::getMillisecondCounterHiRes() < deadline)
                    juce::Thread::sleep(50);
                const bool hostDead = !client.isAlive();
                client.close(); // reap before the orphan check and exit
                // No-orphan evidence: the host PID captured from the channel
                // must be gone from the system after the reap. A crashed host
                // can linger seconds in OS crash reporting after the kill, so
                // allow a grace period before calling it orphaned.
                bool orphan = false;
                if (hostPid != 0) {
                    const auto goneDeadline =
                        juce::Time::getMillisecondCounterHiRes() + 5000.0;
                    for (;;) {
                        HANDLE probe = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                                     FALSE,
                                                     static_cast<DWORD>(hostPid));
                        if (probe == nullptr) break;
                        ::CloseHandle(probe);
                        if (juce::Time::getMillisecondCounterHiRes() >= goneDeadline) {
                            orphan = true;
                            break;
                        }
                        juce::Thread::sleep(100);
                    }
                }
                const bool passed = hostDead && !orphan;
                finish(passed,
                       juce::String(passed ? "PASS" : "FAIL")
                           + " - start=" + juce::String(started ? "unexpected-ok" : "failed")
                           + " hostDead=" + juce::String(hostDead ? "yes" : "no") + " orphan="
                           + juce::String(orphan ? "yes" : "no") + " hostPid="
                           + juce::String(hostPid) + " err=" + error);
            });
            // No window, no devices: this diagnostic only exercises the UI host
            // through its shared channel, so it must not open the audio rig.
            return;
        }

        // UI host lifecycle diagnostic: what the rack does to an editor from
        // the start of its load to its close. Run with
        // PLUGINRACK_TEST_FAULT=slow_editor. Every call here is one the rack
        // makes on the message thread, so each has to return at once, and none
        // may cost the user the editor or its settings.
        // Uses a hidden STATIC parent like the embed diagnostic. No devices.
        const int uiLifecycleTestIndex = args.indexOf("--test-ui-host-lifecycle");
        if (uiLifecycleTestIndex >= 0 && uiLifecycleTestIndex + 1 < args.size()) {
            const juce::File uiLifecycleTestFile(args[uiLifecycleTestIndex + 1].unquoted());
            if (args.contains("abandon")) {
                // Step 4 of the test below: an app that dies while an editor
                // loads. The exit code tells which process it left behind.
                static PluginUiHostClient abandoned;
                juce::String ignored;
                abandoned.beginStart(uiLifecycleTestFile, 0, {}, {}, nullptr, 20000, ignored);
                for (int i = 0; i < 500 && abandoned.processId() <= 0; ++i)
                    juce::Thread::sleep(10);
                ::TerminateProcess(::GetCurrentProcess(),
                                   static_cast<UINT>(juce::jmax(0, abandoned.processId())));
            }
            juce::Thread::launch([uiLifecycleTestFile] {
                PluginUiHostClient client;
                juce::StringArray failures;
                const auto expect = [&failures](bool ok, const juce::String& what) {
                    if (!ok) failures.add(what);
                };
                const auto nowMs = [] { return juce::Time::getMillisecondCounterHiRes(); };
                // Longest a message-thread call may take. Generous for a loaded
                // CI machine, far below the 800 ms and 2 s waits it guards.
                constexpr double kMaxCallMs = 300.0;
                // A VST3 state travels in JUCE's own container, and anything
                // else is dropped before it reaches the plugin.
                const auto stateHolding = [](const juce::String& text) {
                    juce::XmlElement container("VST3PluginState");
                    container.createNewChildElement("IComponent")->addTextElement(
                        juce::MemoryBlock(text.toRawUTF8(), text.getNumBytesAsUTF8())
                            .toBase64Encoding());
                    juce::MemoryBlock binary;
                    juce::AudioProcessor::copyXmlToBinary(container, binary);
                    return binary.toBase64Encoding();
                };
                const auto textIn = [](const juce::String& base64) {
                    juce::MemoryBlock binary, component;
                    if (!binary.fromBase64Encoding(base64)) return juce::String("not base64");
                    const auto xml = juce::AudioProcessor::getXmlFromBinary(
                        binary.getData(), static_cast<int>(binary.getSize()));
                    if (xml == nullptr) return juce::String("no container");
                    component.fromBase64Encoding(
                        xml->getChildElementAllSubText("IComponent", {}));
                    return juce::String::fromUTF8(static_cast<const char*>(component.getData()),
                                                  static_cast<int>(component.getSize()));
                };
                const auto state = stateHolding("state");
                const auto undone = stateHolding("undone");
                const auto recalled = stateHolding("recalled");
                juce::String error;
                const auto timed = [&](const juce::String& what, const std::function<void()>& call) {
                    const double callBegin = nowMs();
                    call();
                    const double ms = nowMs() - callBegin;
                    expect(ms < kMaxCallMs, what + " blocked for " + juce::String(ms, 0) + " ms");
                };
                // Runs the client like the app's timer does, with this thread
                // answering window messages, until `done` or the time is up.
                const auto pumpUntil = [&](double limitMs, const std::function<bool()>& done) {
                    const double end = nowMs() + limitMs;
                    for (;;) {
                        client.pump();
                        MSG message;
                        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                            ::TranslateMessage(&message);
                            ::DispatchMessageW(&message);
                        }
                        if (done()) return true;
                        if (nowMs() >= end) return false;
                        juce::Thread::sleep(10);
                    }
                };
                const auto idle = [&client] { return !client.isBusy(); };

                // 1. The user picks another plugin or tab during the load.
                expect(client.beginStart(uiLifecycleTestFile, 0, {}, state, nullptr, 1000, error),
                       "start: " + error);
                double begin = nowMs();
                client.hide(error);
                double took = nowMs() - begin;
                expect(took < kMaxCallMs,
                       "hide during the load blocked for " + juce::String(took, 0) + " ms");
                timed("undo during the load", [&] { client.queueState(undone); });
                const bool survivedHide = client.isAlive() && client.isStarting();
                expect(survivedHide, "hide during the load killed the editor");
                if (!survivedHide) {
                    client.close();
                    client.beginStart(uiLifecycleTestFile, 0, {}, state, nullptr, 1000, error);
                }

                // 2. Nobody polls until the load is over and the deadline has
                // passed (the rack timer stops while its tab is hidden). The
                // published width is the last thing the host sets before ready.
                const double loadDeadline = nowMs() + 20000.0;
                while (client.isAlive() && client.editorWidth() <= 0 && nowMs() < loadDeadline)
                    juce::Thread::sleep(20);
                juce::Thread::sleep(200);
                int polled = 0;
                double slowestPoll = 0.0;
                const double readyDeadline = nowMs() + 10000.0;
                while (polled == 0 && nowMs() < readyDeadline) {
                    begin = nowMs();
                    polled = client.pollStart(error);
                    slowestPoll = juce::jmax(slowestPoll, nowMs() - begin);
                    if (polled == 0) juce::Thread::sleep(15);
                }
                expect(polled > 0, "a loaded editor was thrown away: " + error);
                expect(slowestPoll < kMaxCallMs,
                       "polling the start blocked for " + juce::String(slowestPoll, 0) + " ms");
                auto held = textIn(client.stateAsBase64(3000, error));
                expect(held.startsWith("undone"),
                       "an undo during the load never reached the editor, it holds '" + held + "'");

                // 2b. Preloaded for another window (the controller has its own
                // bay), then shown, hidden and closed. The style bit is read
                // because IsWindowVisible also asks the hidden parent.
                const HWND bay = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC",
                                                   L"bay bay bay bay", WS_OVERLAPPEDWINDOW, 0, 0,
                                                   400, 300, nullptr, nullptr, nullptr, nullptr);
                // Open but cloaked: a real parent that never appears on screen.
                const BOOL cloakBay = TRUE;
                ::DwmSetWindowAttribute(bay, DWMWA_CLOAK, &cloakBay, sizeof(cloakBay));
                ::ShowWindow(bay, SW_SHOWNOACTIVATE);
                const auto editorWindow = static_cast<HWND>(client.editorHwnd());
                const auto revealed = [editorWindow] {
                    return (::GetWindowLongPtrW(editorWindow, GWL_STYLE) & WS_VISIBLE) != 0;
                };
                timed("prepare", [&] {
                    expect(client.prepare(bay, 5, 5, 64, 64, error), "prepare: " + error);
                });
                pumpUntil(5000.0, idle);
                expect(revealed(), "a preloaded editor was not drawn off screen");
                DWORD cloaked = 0;
                ::DwmGetWindowAttribute(::GetAncestor(editorWindow, GA_ROOT), DWMWA_CLOAKED,
                                        &cloaked, sizeof(cloaked));
                expect(cloaked != 0 && ::GetAncestor(editorWindow, GA_PARENT) != bay,
                       "a preloaded editor revealed itself");
                // JUCE plugins repaint on their monitor's vblank only: without
                // one the preview keeps the first, unscaled drawing.
                expect(::MonitorFromWindow(editorWindow, MONITOR_DEFAULTTONULL) != nullptr,
                       "a preloaded editor is on no monitor and cannot repaint");
                expect(pumpUntil(3000.0, [editorWindow] {
                           return !nativedisplay::captureWindow(editorWindow, 0).isNull();
                       }),
                       "a preloaded editor gave no preview");
                expect(!client.isShown(), "a preloaded editor counts as shown");
                timed("show", [&] {
                    expect(client.beginShow(bay, 5, 5, 64, 64, error), "show: " + error);
                });
                expect(client.isShown(), "a shown editor does not count as shown");
                expect(pumpUntil(5000.0, idle) && revealed()
                           && ::GetAncestor(editorWindow, GA_PARENT) == bay,
                       "show never revealed the editor " + client.showError());
                const int shownWidth = client.editorWidth();
                timed("recall", [&] { client.queueState(recalled); });
                timed("hide during a recall", [&] { client.beginHide(); });
                expect(!client.isShown(), "a hidden editor counts as shown");
                expect(pumpUntil(5000.0, [&] {
                           RECT rect{};
                           ::GetWindowRect(editorWindow, &rect);
                           return idle() && rect.left < -10000;
                       }),
                       "hide left the editor on screen");
                // A late capture must not put a picture of the bay on the card.
                expect(nativedisplay::captureWindow(editorWindow, 0).isNull(),
                       "a hidden editor gave a preview of its parent");
                expect(client.editorWidth() == shownWidth,
                       "hiding changed the editor's natural size");
                held = textIn(client.stateAsBase64(3000, error));
                expect(held.startsWith("recalled"),
                       "a recall never reached the open editor, it holds '" + held + "'");
                const HANDLE hostProcess = ::OpenProcess(
                    SYNCHRONIZE, FALSE, static_cast<DWORD>(client.processId()));
                timed("close", [&] { client.closeAsync(); });
                expect(!client.isAlive() && !client.isReady(), "close left the client running");
                expect(hostProcess != nullptr
                           && pumpUntil(6000.0, [hostProcess] {
                                  return ::WaitForSingleObject(hostProcess, 0) == WAIT_OBJECT_0;
                              }),
                       "close left the editor process running");
                if (hostProcess != nullptr) ::CloseHandle(hostProcess);
                ::DestroyWindow(bay);

                // 3. The strip is removed or a scene loads during the load.
                expect(client.beginStart(uiLifecycleTestFile, 0, {}, state, nullptr, 20000, error),
                       "second start: " + error);
                juce::Thread::sleep(300);
                begin = nowMs();
                client.close();
                took = nowMs() - begin;
                expect(took < kMaxCallMs,
                       "close during the load blocked for " + juce::String(took, 0) + " ms");
                expect(!client.isAlive() && !client.isStarting(),
                       "close during the load left the editor running");

                // 4. The app itself goes away during a load. The app leaves by
                // TerminateProcess, so this is every quit during a start-up.
                juce::ChildProcess abandoner;
                juce::uint32 orphanPid = 0;
                if (abandoner.start(juce::StringArray(
                        juce::File::getSpecialLocation(juce::File::currentExecutableFile)
                            .getFullPathName(),
                        "--test-ui-host-lifecycle", uiLifecycleTestFile.getFullPathName(),
                        "abandon"))
                    && abandoner.waitForProcessToFinish(10000))
                    orphanPid = abandoner.getExitCode();
                expect(orphanPid != 0, "the abandoned editor never started");
                const HANDLE orphan = ::OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, orphanPid);
                if (orphan != nullptr) { // null: gone already
                    const bool left = ::WaitForSingleObject(orphan, 6000) == WAIT_OBJECT_0;
                    expect(left, "an editor that was loading outlived the app");
                    if (!left) ::TerminateProcess(orphan, 1);
                    ::CloseHandle(orphan);
                }

                const auto result = failures.isEmpty()
                    ? juce::String("PASS - no editor command blocks, and no load or state is lost")
                    : "FAIL - " + failures.joinIntoString("; ");
                client.close();
                juce::Logger::writeToLog("test-ui-host-lifecycle: " + result);
                std::cout << result.toStdString() << "\n";
                std::cout.flush();
                ::exit(failures.isEmpty() ? 0 : 1);
            });
            return;
        }

#endif // JUCE_WINDOWS (UI host diagnostics)

#if !JUCE_WINDOWS
        // Editor-host diagnostic for Linux: starts the out-of-process editor host
        // for one bundle under a plain X11 test window, checks the editor is
        // parented hidden, shown at the requested bay, hidden again, and that
        // the host process is gone after close. No devices or audio.
        const int uiLinuxTestIndex = args.indexOf("--test-ui-host-linux");
        if (uiLinuxTestIndex >= 0 && uiLinuxTestIndex + 1 < args.size()) {
            const juce::File uiLinuxTestFile(args[uiLinuxTestIndex + 1].unquoted());
            juce::Thread::launch([uiLinuxTestFile] {
                const auto parent = uix11::createTestWindow(400, 300);
                PluginUiHostClient client;
                const auto finish = [&](bool passed, const juce::String& result) {
                    client.close();
                    uix11::destroyTestWindow(parent);
                    juce::Logger::writeToLog("test-ui-host-linux: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };
                if (parent == 0) {
                    finish(false, "FAIL - no X server to host the test window");
                    return;
                }
                juce::String error;
                const auto channel = juce::String("ui-linux-test-") + juce::String(static_cast<int>(::getpid()));
                if (!client.start(uiLinuxTestFile, 0, channel, {},
                                  reinterpret_cast<void*>(static_cast<std::uintptr_t>(parent)),
                                  20000, error)) {
                    finish(false, "FAIL - the editor host did not start: " + error);
                    return;
                }
                const int hostPid = client.processId();
                const auto editor = static_cast<unsigned long>(
                    reinterpret_cast<std::uintptr_t>(client.editorHwnd()));
                if (editor == 0 || client.editorWidth() <= 0 || client.editorHeight() <= 0) {
                    finish(false, "FAIL - the host published no editor window or size");
                    return;
                }
                if (uix11::parentOf(editor) != parent) {
                    finish(false, "FAIL - the editor was not parented to the test window");
                    return;
                }
                void* const parentHandle = reinterpret_cast<void*>(static_cast<std::uintptr_t>(parent));
                if (!client.show(parentHandle, 7, 11, 160, 120, error)) {
                    finish(false, "FAIL - show was refused: " + error);
                    return;
                }
                // The reveal lands on the host's next timer tick.
                juce::Thread::sleep(400);
                int left = 0, top = 0, right = 0, bottom = 0;
                if (!uix11::rectInParent(editor, left, top, right, bottom)
                    || right - left <= 0 || bottom - top <= 0 || left < 0 || top < 0
                    || right > 400 || bottom > 300) {
                    finish(false, "FAIL - the editor is not inside the bay after show: "
                                      + juce::String(left) + "," + juce::String(top) + " "
                                      + juce::String(right) + "x" + juce::String(bottom));
                    return;
                }
                if (!client.hide(error)) {
                    finish(false, "FAIL - hide was refused: " + error);
                    return;
                }
                const auto state = client.stateAsBase64(5000, error);
                client.close();
                bool gone = false;
                for (int i = 0; i < 100 && hostPid > 0; ++i) {
                    if (::kill(hostPid, 0) != 0) {
                        gone = true;
                        break;
                    }
                    juce::Thread::sleep(50);
                }
                finish(gone, juce::String(gone ? "PASS" : "FAIL - host process still alive")
                                 + " - bay " + juce::String(left) + "," + juce::String(top) + " "
                                 + juce::String(right - left) + "x" + juce::String(bottom - top)
                                 + ", state " + juce::String(state.length()) + " chars");
            });
            return;
        }
#endif // !JUCE_WINDOWS


        // Child-host smoke test (fault containment phase 1): loads one VST3 in
        // the child process only, renders through the shared audio channel and
        // reports whether output is non-silent. With --kill-after-ms N it then
        // kills the child mid-render and checks the insert plays DRY (the block
        // comes back bit-identical to its input) while this process stays alive.
        const int childTestIndex = args.indexOf("--test-child-host");
        if (childTestIndex >= 0 && childTestIndex + 1 < args.size()) {
            const juce::File childTestFile(args[childTestIndex + 1].unquoted());
            const int killIndex = args.indexOf("--kill-after-ms");
            const int killAfterMs = (killIndex >= 0 && killIndex + 1 < args.size())
                                        ? args[killIndex + 1].unquoted().getIntValue()
                                        : 0;
            juce::Thread::launch([childTestFile, killAfterMs] {
                const auto finish = [](const juce::String& result) {
                    juce::Logger::writeToLog("test-child-host: " + result);
                    std::cout << result.toStdString() << "\n";
                    std::cout.flush();
                    juce::MessageManager::callAsync([] {
                        if (auto* app = juce::JUCEApplication::getInstance()) app->quit();
                    });
                };

                constexpr double rate = 48000.0;
                constexpr int blockSize = 256;
                PluginHost host;
                host.prepareToPlay(rate, blockSize);

                juce::String error;
                if (!host.loadChildHost(childTestFile, 0, {}, rate, blockSize, 20000, error)) {
                    finish("failed - " + error);
                    return;
                }

                // Render a sine and remember what went in, so a killed child can
                // be checked against true dry audio rather than "not silent".
                const auto renderBlock = [&host](double phaseStep, double& phase) {
                    juce::AudioBuffer<float> block(2, blockSize);
                    for (int i = 0; i < blockSize; ++i) {
                        const auto sample =
                            static_cast<float>(0.25 * std::sin(phase));
                        block.setSample(0, i, sample);
                        block.setSample(1, i, sample);
                        phase += phaseStep;
                    }
                    return block;
                };

                double phase = 0.0;
                const double step = 2.0 * juce::MathConstants<double>::pi * 220.0 / rate;
                float peak = 0.0f;
                for (int i = 0; i < 200; ++i) {
                    auto block = renderBlock(step, phase);
                    host.processBlock(block);
                    peak = juce::jmax(peak, block.getMagnitude(0, 0, blockSize));
                }
                if (peak <= 0.0f) {
                    finish("failed - the child rendered silence");
                    return;
                }

                if (killAfterMs <= 0) {
                    finish("rendered " + juce::String(200) + " blocks through the child, peak "
                           + juce::String(peak, 4) + ", status "
                           + (host.childHostStatus().failed ? "failed" : "ok"));
                    return;
                }

                juce::Thread::sleep(killAfterMs);
                const int pid = host.childProcessId();
                if (pid == 0) {
                    finish("failed - no child process to kill");
                    return;
                }
#if JUCE_WINDOWS
                const HANDLE victim = ::OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
                if (victim != nullptr) {
                    ::TerminateProcess(victim, 0xC0000005);
                    ::CloseHandle(victim);
                }
#else
                juce::ignoreUnused(pid);
#endif
                juce::Thread::sleep(500);

                // The slot must now be dry: processBlock leaves the buffer alone.
                auto block = renderBlock(step, phase);
                const auto before = block;
                host.processBlock(block);
                bool dry = true;
                for (int channel = 0; channel < 2 && dry; ++channel) {
                    dry = std::memcmp(before.getReadPointer(channel),
                                      block.getReadPointer(channel),
                                      sizeof(float) * static_cast<std::size_t>(blockSize)) == 0;
                }
                const auto status = host.childHostStatus();
                finish((dry ? "killed child: insert is dry, app alive, exit 0x"
                            : "killed child: insert is NOT dry, exit 0x")
                       + juce::String::toHexString(status.exitCode).toUpperCase()
                       + ", status " + (status.failed ? "failed" : "not failed"));
            });
            // No window, no devices: this diagnostic only exercises the child
            // through PluginProcessHost, so it must not open the audio rig.
            return;
        }

        // Child fault injection: the plugin in PLUGINRACK_TEST_FAULT mode
        // ("crash" or "hang") destroys its audio callback at block
        // PLUGINRACK_TEST_FAULT_AT. The insert must turn dry, stay dry, and the
        // parent must return every block inside the IPC deadline. This runs the
        // real child path headlessly; no devices, no window.
        const int faultTestIndex = args.indexOf("--test-child-fault");
        if (faultTestIndex >= 0 && faultTestIndex + 1 < args.size()) {
            const juce::File faultTestFile(args[faultTestIndex + 1].unquoted());
            juce::Thread::launch([faultTestFile] {
                const auto finish = [](bool passed, const juce::String& result) {
                    juce::Logger::writeToLog("test-child-fault: " + result);
                    std::cout << "test-child-fault: " << result.toStdString() << "\n";
                    std::cout.flush();
                    ::exit(passed ? 0 : 1);
                };

                constexpr double rate = 48000.0;
                constexpr int blockSize = 256;
                constexpr int blocksToRender = 120;
                PluginHost host;
                host.prepareToPlay(rate, blockSize);

                juce::String error;
                if (!host.loadChildHost(faultTestFile, 0, {}, rate, blockSize, 20000, error)) {
                    finish(false, "failed - " + error);
                    return;
                }

                const double step = 2.0 * juce::MathConstants<double>::pi * 220.0 / rate;
                double phase = 0.0;
                int wetBlocks = 0;
                int dryRun = 0;
                int longestDryRun = 0;
                bool nonFinite = false;
                double maxBlockMs = 0.0;

                for (int i = 0; i < blocksToRender; ++i) {
                    juce::AudioBuffer<float> block(2, blockSize);
                    for (int s = 0; s < blockSize; ++s) {
                        const auto sample = static_cast<float>(0.25 * std::sin(phase));
                        block.setSample(0, s, sample);
                        block.setSample(1, s, sample);
                        phase += step;
                    }
                    const juce::AudioBuffer<float> input(block);

                    const auto started = juce::Time::getMillisecondCounterHiRes();
                    host.processBlock(block);
                    maxBlockMs = juce::jmax(maxBlockMs,
                                            juce::Time::getMillisecondCounterHiRes() - started);

                    bool wet = true;
                    bool dry = true;
                    for (int channel = 0; channel < 2; ++channel) {
                        for (int s = 0; s < blockSize; ++s) {
                            const float want = input.getSample(channel, s);
                            const float got = block.getSample(channel, s);
                            if (!std::isfinite(got)) nonFinite = true;
                            if (std::abs(got - want * 0.5f) > 1e-4f) wet = false;
                            if (std::abs(got - want) > 1e-6f) dry = false;
                        }
                    }
                    if (wet) ++wetBlocks;
                    if (dry) {
                        longestDryRun = juce::jmax(longestDryRun, ++dryRun);
                    } else {
                        dryRun = 0;
                    }
                }

                // A healthy half-gain plugin proves the wet path ran; a long dry
                // run after a wet one proves the fault was contained. The time
                // bound proves a wedged callback returns control to the parent
                // instead of stalling the block.
                const bool passed = !nonFinite && wetBlocks >= 5 && longestDryRun >= 10
                                    && maxBlockMs < 100.0;
                const auto status = host.childHostStatus();
                finish(passed,
                       juce::String(passed ? "PASS" : "FAIL") + " - wet="
                           + juce::String(wetBlocks) + " longestDry="
                           + juce::String(longestDryRun) + " maxBlock="
                           + juce::String(maxBlockMs, 2) + "ms status="
                           + (status.failed ? "failed" : "ok") + " exit=0x"
                           + juce::String::toHexString(status.exitCode).toUpperCase());
            });
            return;
        }

        // Plugin smoke test: loads one VST3 the way the Add-VST path does
        // (message thread, audio already running), reports the result and quits.
        // Useful when a plugin is suspected of crashing the host or of stalling
        // the window; the timings land in the run log. The probe follows the
        // Add-VST path exactly: scan in a child process on a worker, create on
        // the message thread.
        const int testStart = args.indexOf("--test-plugin");
        const bool probeWithAudio = args.contains("--test-plugin-audio");
        if (testStart >= 0 && testStart + 1 < args.size()) {
            const juce::File testFile(args[testStart + 1].unquoted());
            juce::Timer::callAfterDelay(5000, [testFile, probeWithAudio] {
                juce::Logger::writeToLog("plugin: test load " + testFile.getFileName());
                juce::Thread::launch([testFile, probeWithAudio] {
                    juce::String scanError;
                    const auto descriptions = PluginHost::scanFile(testFile, scanError);
                    juce::MessageManager::callAsync([testFile, descriptions, scanError,
                                                     probeWithAudio] {
                        const auto blockedStart = juce::Time::getMillisecondCounterHiRes();
                        juce::String result;
                        if (descriptions.isEmpty()) {
                            result = "failed - "
                                   + (scanError.isNotEmpty()
                                          ? scanError
                                          : juce::String("No VST3 plugin was found in the selected file."));
                        } else {
                            PluginHost probe;
                            const auto loaded = PluginHost::instantiate(
                                descriptions.getReference(0), testFile, 48000.0, 480);
                            if (loaded.error.isNotEmpty()) {
                                result = "failed - " + loaded.error;
                            } else {
                                probe.prepareToPlay(48000.0, 480);
                                probe.adopt(loaded);
                                // Optional: run blocks through the plugin while
                                // its editor is created, which is what happens
                                // when a plugin is added mid-session.
                                std::atomic<bool> pumping{probeWithAudio};
                                std::thread audioThread;
                                if (probeWithAudio) {
                                    juce::Logger::writeToLog("plugin: test audio pumping");
                                    audioThread = std::thread([&probe, &pumping] {
                                        juce::AudioBuffer<float> block(2, 480);
                                        while (pumping.load(std::memory_order_relaxed)) {
                                            block.clear();
                                            probe.processBlock(block);
                                        }
                                    });
                                    juce::Thread::sleep(300);
                                }
                                // The rack docks an editor right after a plugin is
                                // added, so the probe measures that too. Building
                                // it is the last thing the add path does; tearing
                                // it down is slow for some plugins and is not part
                                // of adding, so it happens after the timing.
                                auto* editor = probe.createEditorForDock();
                                const auto blocked =
                                    juce::Time::getMillisecondCounterHiRes() - blockedStart;
                                result = "loaded " + testFile.getFileName()
                                       + ", message thread blocked for "
                                       + juce::String(blocked, 1) + " ms";
                                juce::Logger::writeToLog("plugin: test " + result);
                                // Dock and paint it the way the rack does: a
                                // plugin whose editor paints on the message thread
                                // stalls there, which a create-only probe misses.
                                if (editor != nullptr) {
                                    // The rack scales a docked editor to fit its
                                    // bay, which only works for plugins that
                                    // honour host content scaling: report both
                                    // sizes so a plugin that ignores it is easy
                                    // to spot.
                                    const auto naturalWidth = editor->getWidth();
                                    const auto naturalHeight = editor->getHeight();
                                    editor->setScaleFactor(0.8f);
                                    const auto scaledWidth = editor->getWidth();
                                    const auto scaledHeight = editor->getHeight();
                                    editor->setScaleFactor(1.0f);
                                    juce::Logger::writeToLog(
                                        "plugin: test editor "
                                        + juce::String(naturalWidth) + "x"
                                        + juce::String(naturalHeight)
                                        + ", at host scale 0.8 "
                                        + juce::String(scaledWidth) + "x"
                                        + juce::String(scaledHeight));
                                    juce::Component holder;
                                    holder.setSize(juce::jmax(320, naturalWidth),
                                                   juce::jmax(240, naturalHeight));
                                    holder.addAndMakeVisible(editor);
                                    editor->setBounds(holder.getLocalBounds());
                                    juce::Logger::writeToLog("plugin: test editor docked");
                                    juce::Image snapshot = holder.createComponentSnapshot(
                                        holder.getLocalBounds(), true, 1.0f);
                                    juce::Logger::writeToLog(
                                        "plugin: test editor painted "
                                        + juce::String(snapshot.getWidth()) + "x"
                                        + juce::String(snapshot.getHeight()));
                                    holder.removeChildComponent(editor);
                                }
                                pumping.store(false, std::memory_order_relaxed);
                                if (audioThread.joinable()) audioThread.join();
                                juce::Logger::writeToLog("plugin: test audio stopped");
                                if (editor != nullptr) probe.destroyDockEditor(editor);
                                std::cout << result.toStdString() << "\n";
                                if (auto* app = juce::JUCEApplication::getInstance()) app->quit();
                                return;
                            }
                        }
                        juce::Logger::writeToLog("plugin: test " + result);
                        std::cout << result.toStdString() << "\n";
                        if (auto* app = juce::JUCEApplication::getInstance()) app->quit();
                    });
                });
            });
        }
    }

    void openSecondWindow() {
        auto* main = mainWindow != nullptr
            ? dynamic_cast<MainComponent*>(mainWindow->getContentComponent())
            : nullptr;
        if (main == nullptr) return;
        // Single controller: opening twice focuses the existing window.
        if (!second_window::canOpenSecond(secondWindow != nullptr)) {
            // The display it was on may have been unplugged while hidden.
            if (secondWindow->isMinimised()) secondWindow->setMinimised(false);
            secondWindow->setBounds(
                theme::ui::constrainToVisibleDisplay(secondWindow->getBounds()));
            secondWindow->setVisible(true);
            secondWindow->toFront(true);
            return;
        }
        secondWindow =
            std::make_unique<SecondWindow>(main->engine(), [this] {
                saveControllerBounds();
                // Closing the controller hands Racks back: a hidden racks-only
                // controller would leave the main window locked out of its own
                // view with no visible way back in.
                if (mainWindow != nullptr) {
                    if (auto* m = dynamic_cast<MainComponent*>(
                            mainWindow->getContentComponent()))
                        m->setControllerRacksOnly(false);
                }
            });
        auto* controller = secondWindow->controller();
        // Peer fan-out both directions; selection and current view stay local
        // because every view object belongs to exactly one window.
        main->setPeer(controller);
        controller->setPeer(main);
        main->onSceneListChanged = [this] { syncControllerScenes(); };
        controller->syncScenesFrom(*main);
        restoreControllerBounds();
        // View exclusivity from the first frame: the controller opens on
        // Rack, moving off only if Racks is shared (selectView bumps it).
        controller->selectView(AppView::Rack);
        secondWindow->toFront(true);
    }

    void syncControllerScenes() {
        auto* main = mainWindow != nullptr
            ? dynamic_cast<MainComponent*>(mainWindow->getContentComponent())
            : nullptr;
        if (main == nullptr || secondWindow == nullptr) return;
        if (auto* controller = secondWindow->controller())
            controller->syncScenesFrom(*main);
    }

    void saveControllerBounds() {
        auto* settings = properties.getUserSettings();
        if (settings == nullptr || secondWindow == nullptr) return;
        const auto bounds = secondWindow->getBounds();
        settings->setValue("controllerX", bounds.getX());
        settings->setValue("controllerY", bounds.getY());
        settings->setValue("controllerW", bounds.getWidth());
        settings->setValue("controllerH", bounds.getHeight());
        settings->saveIfNeeded();
    }

    void restoreControllerBounds() {
        auto* settings = properties.getUserSettings();
        if (settings == nullptr || secondWindow == nullptr) return;
        if (!settings->containsKey("controllerW")) return;
        const juce::Rectangle<int> bounds(settings->getIntValue("controllerX", 100),
                                          settings->getIntValue("controllerY", 100),
                                          settings->getIntValue("controllerW", 1600),
                                          settings->getIntValue("controllerH", 900));
        if (bounds.getWidth() >= 400 && bounds.getHeight() >= 300)
            secondWindow->setBounds(theme::ui::constrainToVisibleDisplay(bounds));
    }

    void shutdown() override {
        juce::Logger::writeToLog("shutdown");
        saveControllerBounds();
        MainComponent* mainComponent = mainWindow != nullptr
                                           ? dynamic_cast<MainComponent*>(
                                                 mainWindow->getContentComponent())
                                           : nullptr;
        if (mainComponent != nullptr)
            mainComponent->engine().stopRecording(); // finalize take files on clean quit
        if (mainComponent != nullptr) {
            if (!mainComponent->blocksSessionWrites()) mainComponent->saveSceneOnExit();
            else juce::Logger::writeToLog("exit autosave skipped: session is read-only or recovery is pending");
        }
        // Without a main window (--list-devices, headless diagnostics) this run
        // never looked at the previous session, so it must not vouch for it.
        const bool writeRecoveryMarkers =
            mainComponent != nullptr && !mainComponent->blocksRecoveryWrites();
        const bool cleanExit = mainComponent != nullptr && mainComponent->exitCountsAsClean();
        if (auto* settings = properties.getUserSettings())
            settings->saveIfNeeded();
        // Destroying a plugin is plugin code, and some VST3s (Native
        // Instruments' Raum and Supercharger among them) block forever when
        // their editor or processor is torn down; letting Windows unload their
        // DLLs faults in the same place. The scene is saved and the log is
        // written line by line, so the reliable way to close is to end the
        // process without running any of that.
        // The endpoint default format is a machine-wide setting this process
        // rewrote to open the device; put it back before the process ends.
        // TerminateProcess below skips every destructor, so this is the only
        // point the restore can run.
        DeviceStream::restoreOriginalEndpointFormats();
        juce::Logger::writeToLog("shutdown: exiting without tearing plugins down");
        // Crash-recovery marker, written after the exit autosave and the
        // endpoint restore, immediately before the process ends. A crash or a
        // kill skips it by definition, so a newer last-scene file on the next
        // launch means the exit was unclean. The restore-attempted marker is
        // cleared here too: a restore that survived to a clean exit is no
        // longer a suspect. Safe mode and a pending recovery decision leave
        // every marker untouched.
        if (writeRecoveryMarkers) {
            if (cleanExit) SceneBridge::writeCleanExitMarker();
            SceneBridge::clearRestoreAttemptMarker();
        } else {
            juce::Logger::writeToLog(
                "recovery markers left untouched: safe mode or no recovery decision made");
        }
#if JUCE_WINDOWS
        ::TerminateProcess(::GetCurrentProcess(), 0);
#else
        std::_Exit(0);
#endif
    }

private:
    void applyThemeLive(const juce::String& themeId, bool persist) {
        const auto result = theme::loadAndApplyTheme(themeId, nativeChrome::isSystemLightMode());
        activeThemeId = result.requestedId;
        if (persist) {
            if (auto* settings = properties.getUserSettings()) {
                settings->setValue("theme", activeThemeId);
                settings->saveIfNeeded();
            }
        }
        if (lookAndFeel != nullptr) lookAndFeel->refreshColours();

        auto& desktop = juce::Desktop::getInstance();
        for (int i = 0; i < desktop.getNumComponents(); ++i) {
            if (auto* top = desktop.getComponent(i)) {
                nativeChrome::applyWindowTitleBarTheme(*top, !theme::isLight());
                top->sendLookAndFeelChange();
                top->repaint();
            }
        }
        if (mainWindow != nullptr) {
            mainWindow->applyThemeVisuals();
            if (auto* mainComp = dynamic_cast<MainComponent*>(mainWindow->getContentComponent())) {
                mainComp->settings().setActiveTheme(
                    result.requestedId, result.warning,
                    result.fellBackToDark || result.warning.isNotEmpty());
            }
        }
    }

    std::unique_ptr<juce::Logger> fileLogger;
    juce::ApplicationProperties properties;
    std::unique_ptr<ConsoleLookAndFeel> lookAndFeel;
    std::unique_ptr<juce::TooltipWindow> tooltipWindow;
    std::unique_ptr<nativeChrome::SystemThemeWatcher> systemThemeWatcher;
    juce::String activeThemeId { theme::kDarkId };
    std::unique_ptr<MainWindow> mainWindow;
    std::unique_ptr<SecondWindow> secondWindow;
};

START_JUCE_APPLICATION(PluginRackApplication)
