#pragma once

#include <JuceHeader.h>

#include <functional>
#include <map>
#include <utility>
#include <vector>

#include "AudioEngine.h"
#include "LatencyBudgetView.h"
#include "PageHeader.h"
#include "Theme.h"
#include "WrappedLabel.h"

class SettingsView final : public juce::Component, private juce::Timer {
public:
    explicit SettingsView(AudioEngine& engine);

    void resized() override;
    void visibilityChanged() override;
    void lookAndFeelChanged() override;
    void refresh();

    std::function<void(bool)> onCloseToTrayChanged;
    void setCloseToTrayEnabled(bool enabled);
    std::function<void(bool)> onLiveWarmEditorsChanged;
    void setLiveWarmEditorsEnabled(bool enabled);
    // Fired after the user changes folder, format or tap point; Main saves them.
    std::function<void()> onRecordSettingsChanged;
    void refreshRecordSettings();
    std::function<void(const juce::String& themeId)> onThemeChanged;
    void setActiveTheme(const juce::String& themeId, const juce::String& statusMessage = {},
                        bool isWarning = false);
    void refreshThemeChoices();

private:
    void timerCallback() override;
    void applyPending();
    void revertPending();
    void updatePendingState();
    void refreshReloadDevices();
    void pollAutoReload();
    void pushWatchedDevices();
    void followUnstagedSettings(const AudioEngine::DeviceSettings& live);
    void syncWatchedFromEngine();
    void refreshListenChoices();
    void updateMeasurement(const AudioEngine::LatencyReport& report);
    juce::String listenTarget() const;
    // Returns true when the text actually changed, so refresh() can re-run the
    // layout only when a wrapped line grew or shrank.
    bool setWrappedText(WrappedLabel& label, const juce::String& text, juce::Colour colour);
    void layoutBodyToFit();
    int layoutBody(int width);
    AudioEngine& audioEngine;

    // The page body scrolls under a pinned header: the six sections do not fit
    // a 700 px tall window, and the device list at the bottom has to stay
    // reachable. Panels are painted here so the controls above them stay plain
    // JUCE widgets.
    class Body final : public juce::Component {
    public:
        void setPanels(std::vector<juce::Rectangle<int>> panels) {
            panels_ = std::move(panels);
            repaint();
        }

        void paint(juce::Graphics& g) override {
            for (const auto& panel : panels_)
                theme::ui::drawPanel(g, panel);
        }

    private:
        std::vector<juce::Rectangle<int>> panels_;
    };

    PageHeader header{ "Settings" };
    Body body;
    juce::Viewport viewport;

    juce::Label statusCaption{ "", "AUDIO STATUS" };
    juce::Label clockStatCaption{ "", "CLOCK" };
    juce::Label clockStatValue;
    juce::Label latencyStatCaption{ "", "LATENCY (EST.)" };
    juce::Label latencyStatValue;
    juce::Label bufferStatCaption{ "", "BUFFER" };
    juce::Label bufferStatValue;
    WrappedLabel issuesText;

    juce::Label bufferCaption{ "", "BUFFER SIZE" };
    juce::Label inputBufferSizeLabel;
    juce::ComboBox inputBufferSizeCombo;
    juce::Label outputBufferSizeLabel;
    juce::ComboBox outputBufferSizeCombo;

    juce::Label pendingLabel;
    juce::TextButton applyButton { "Apply" };
    juce::TextButton revertButton { "Revert" };

    // Round-trip measurement needs a physical cable from the clock output back
    // into an input, so the control names both ends of that cable.
    juce::Label roundTripLabel;
    juce::Label roundTripBeta { "", "BETA" };
    juce::Label measuredLabel;
    juce::Label measuredDetailLabel;
    LatencyBudgetView budgetView;
    juce::Label renderLoadLabel;
    juce::Label listenLabel { "", "Listen on" };
    juce::ComboBox listenCombo;
    juce::TextButton measureButton { "Measure Round-Trip" };
    juce::String listenSelection_;
    juce::StringArray listenNames_;
    bool listenChoicesBuilt_ = false;

    juce::Label tuningLabel;
    juce::Label tuningBeta { "", "BETA" };
    juce::ToggleButton lowLatencyInputToggle { "Low-latency input (1-block read delay)" };
    juce::ToggleButton exclusiveToggle { "Prefer exclusive mode" };
    juce::ToggleButton lowLatencyOutputsToggle { "Low-latency outputs (2-block FIFO) - reopens outputs" };
    juce::ToggleButton minimalClockFifoToggle { "Minimal clock FIFO - reopens devices" };
    juce::ToggleButton fullDuplexToggle { "Same-device input (one-block start)" };
    juce::ToggleButton probeCapToggle { "Cap WASAPI channel probe" };
    juce::Label probeCapLabel { "", "Max channels" };
    juce::Slider probeCapChannels;
    // Scene-v6 hardening. Off by default so a pre-v6 save behaves exactly as
    // before; the switches save with the session once they are turned on.
    juce::ToggleButton slicedRenderToggle { "Deadline-aware sliced rendering" };
    juce::ToggleButton scrubToggle { "Scrub non-finite samples at inserts" };
    juce::ToggleButton healthReloadToggle { "Reload streams that stay yellow/red" };
    // Preset rows for the health thresholds; the exact values travel with the
    // scene, so a session restores the sensitivity it was left with.
    juce::Label healthSensitivityLabel { "", "Health sensitivity" };
    juce::ComboBox healthSensitivityCombo;
    juce::TextButton profileButton { "Find low-latency setting" };
    WrappedLabel profileStatusLabel;
    juce::TextButton forceAsioButton { "Force ASIO" };
    WrappedLabel asioStatusLabel;
    juce::String forceAsioStatus_;

    juce::Label appCaption{ "", "APP" };

    // Rack view cost control: the thumbnail timer's rate. Applied straight to
    // the engine (no Apply step) because it is not a stream option.
    juce::Label rackThumbnailsLabel { "", "Rack thumbnails" };
    juce::ComboBox rackThumbnailFpsCombo;
    // How long a meter holds its peak line. Session-wide, applied at once.
    juce::Label peakHoldLabel { "", "Peak hold" };
    juce::ComboBox peakHoldCombo;
    juce::TextButton meterReadoutButton{ "RMS" };
    juce::ToggleButton closeToTrayToggle { "Minimize to system tray when closed" };
    // Opt-in: a hidden editor host keeps processing the strip's audio, so its
    // meters and elapsed-clock state are live before the next click. Each warm
    // plugin pays its prepared DSP buffers while hidden (~90 MB in testing).
    juce::ToggleButton liveWarmEditorsToggle { "Keep hidden plugin editors running" };
    // Aligns every tap path at the outputs: shorter paths wait for the longest
    // one, including the dry route. Applied straight to the engine.
    juce::ToggleButton latencyCompensationToggle { "Latency compensation" };
    // Live recording: where takes go and how they are written. Armed state is
    // session-only; only folder, format and tap point persist (Main.cpp).
    juce::TextButton recordFolderButton { "Record folder..." };
    juce::Label recordFolderLabel;
    juce::ComboBox recordFormatCombo;
    juce::ComboBox recordTapCombo;
    std::unique_ptr<juce::FileChooser> recordFolderChooser;
    juce::TextButton clearFaultsButton { "Clear Fault Quarantine" };
    juce::Label faultsLabel;

    juce::Label themeLabel { "", "Theme" };
    juce::ComboBox themeCombo;
    juce::TextButton openThemesFolderButton { "Open Folder" };
    juce::TextButton reloadThemesButton { "Reload" };
    juce::TextButton exportThemeButton { "Export Template" };
    WrappedLabel themeStatusLabel;
    std::vector<theme::ThemeInfo> discoveredThemes_;
    juce::String activeThemeId_ { theme::kDarkId };
    bool themeStatusIsWarning_ = false;

    juce::Label devicesLabel;
    juce::TextButton reloadAllButton { "Reload All Audio Devices" };
    juce::Viewport reloadDevicesViewport;
    juce::Component reloadDevicesHolder;
    juce::OwnedArray<juce::ToggleButton> reloadDeviceToggles;
    juce::StringArray selectedReloadDevices_;
    // Replaces the old manual "reload selected" button: when a watched device
    // reports an error it is reopened on its own, up to a few rounds apart.
    juce::ToggleButton autoReloadToggle { "Auto-reload checked devices on error" };
    // Last pass's per-endpoint result: opened, failed, or timed out.
    WrappedLabel lastOpenLabel;
    // Per watched strip: last automatic attempt (ms) and how many rounds it
    // has had, so a permanently broken device cannot spin forever.
    std::map<std::pair<bool, std::uint32_t>, std::pair<std::uint32_t, int>> autoReloadState_;

    // Staged settings: nothing reaches the engine until Apply.
    AudioEngine::DeviceSettings staged_;
    bool dirty_ = false;
    // The engine resets its render-stage hold on every Settings read, so a
    // quiet window would blink the stage line out. Keep the last slow sample
    // here (input/child/dsp/mix/other nanos) plus the engine's steady-clock
    // millisecond, and always show its age until a newer one replaces it.
    std::uint64_t lastSlowStagesNs_[5]{};
    std::uint64_t lastSlowStagesAtMs_ = 0;
    // The latency budget stays collapsed until a clock is open. Once it has
    // been shown, keep the last good readout in place rather than collapsing
    // again when a fresh report has not arrived yet.
    bool hasBudget_ = false;
    std::vector<AudioEngine::ReloadableDevice> reloadDevices_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(SettingsView)
};
