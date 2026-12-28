#include "SettingsView.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <utility>

#include "LevelMeter.h"
#include "DeviceNames.h"

namespace {
constexpr int kBufferSizes[] = { 32, 64, 128, 256, 480, 512, 1024, 2048, 4096 };
constexpr int kAutoBufferItemId = 1; // ComboBox ids must be non-zero.

// Auto-reload pacing: a broken device gets three rounds five seconds apart,
// then it stays down until the user reloads it or the error clears.
constexpr std::uint32_t kAutoReloadCooldownMs = 5000;
constexpr int kMaxAutoReloadRounds = 3;

// Shared-mode default-format disclosure shown under the device reload
// controls. A free function (not a member) because the view's header is
// frozen for this change; the label itself is parented to the body in the
// constructor, which owns and destroys it.
juce::String sharedModeNoteText() {
    return juce::String("Changing sample rate or bit depth can update this Windows "
                        "device's shared-mode format; PluginRack restores it when it exits.");
}

// The driver chooses the actual buffer size (often 480). Make sure the combo
// contains it so the current value is visible, not just the presets.
void showDeviceBuffer(juce::ComboBox& combo, int current) {
    if (current <= 0) {
        combo.setSelectedId(kAutoBufferItemId, juce::dontSendNotification);
        return;
    }
    const int wantedId = current + 1;
    if (combo.indexOfItemId(wantedId) < 0) {
        combo.clear(juce::dontSendNotification);
        combo.addItem("Auto (driver default)", kAutoBufferItemId);
        for (int size : kBufferSizes) {
            combo.addItem(juce::String(size) + " samples", size + 1);
        }
        if (combo.indexOfItemId(wantedId) < 0) {
            combo.addItem(juce::String(current) + " samples (device)", wantedId);
        }
    }
    combo.setSelectedId(wantedId, juce::dontSendNotification);
}
}

SettingsView::SettingsView(AudioEngine& engine)
    : audioEngine(engine) {
    staged_ = audioEngine.getDeviceSettings();

    addAndMakeVisible(header);
    addAndMakeVisible(pendingLabel);
    addAndMakeVisible(applyButton);
    addAndMakeVisible(revertButton);
    viewport.setViewedComponent(&body, false);
    viewport.setScrollBarsShown(true, false);
    addAndMakeVisible(viewport);

    const auto add = [this](juce::Component& component) { body.addAndMakeVisible(component); };
    const auto styleCaption = [this, add](juce::Label& label) {
        label.setFont(theme::ui::sectionFont());
        label.setColour(juce::Label::textColourId, theme::dim());
        add(label);
    };
    const auto styleStatCaption = [this](juce::Label& label) {
        label.setFont(theme::ui::sectionFont());
        label.setColour(juce::Label::textColourId, theme::dim());
        label.setJustificationType(juce::Justification::centredLeft);
        body.addAndMakeVisible(label);
    };
    const auto styleStatValue = [this](juce::Label& label) {
        label.setFont(theme::ui::numberBoldFont());
        label.setColour(juce::Label::textColourId, theme::text());
        label.setJustificationType(juce::Justification::centredLeft);
        label.setMinimumHorizontalScale(0.7f);
        body.addAndMakeVisible(label);
    };

    // AUDIO STATUS: the numbers that describe the running engine, then the
    // sentence that explains what is wrong with it.
    styleCaption(statusCaption);
    styleStatCaption(clockStatCaption);
    styleStatValue(clockStatValue);
    styleStatCaption(latencyStatCaption);
    styleStatValue(latencyStatValue);
    styleStatCaption(bufferStatCaption);
    styleStatValue(bufferStatValue);
    issuesText.setText("Waiting for audio", theme::dim());
    add(issuesText);

    styleCaption(bufferCaption);
    // Every field label in this page shares one grammar: dim body text,
    // right-aligned against the fixed control column.
    for (auto* label : { &inputBufferSizeLabel, &outputBufferSizeLabel }) {
        label->setFont(theme::ui::bodyFont());
        label->setColour(juce::Label::textColourId, theme::dim());
        label->setJustificationType(juce::Justification::centredRight);
        add(*label);
    }
    inputBufferSizeLabel.setText("Input buffer", juce::dontSendNotification);
    outputBufferSizeLabel.setText("Output buffer", juce::dontSendNotification);

    for (auto* combo : { &inputBufferSizeCombo, &outputBufferSizeCombo }) {
        combo->addItem("Auto (driver default)", kAutoBufferItemId);
        for (int s : kBufferSizes) {
            combo->addItem(juce::String(s) + " samples", s + 1);
        }
        theme::ui::styleCombo(*combo);
        // The wheel is the page's scroll gesture here; it must not change a
        // setting when the pointer happens to rest over a field.
        combo->setScrollWheelEnabled(false);
    }
    inputBufferSizeCombo.onChange = [this] {
        const int id = inputBufferSizeCombo.getSelectedId();
        staged_.inputBuffer = id <= kAutoBufferItemId ? 0 : id - 1;
        updatePendingState();
    };
    outputBufferSizeCombo.onChange = [this] {
        const int id = outputBufferSizeCombo.getSelectedId();
        staged_.outputBuffer = id <= kAutoBufferItemId ? 0 : id - 1;
        updatePendingState();
    };
    add(inputBufferSizeCombo);
    add(outputBufferSizeCombo);

    // Staged-changes bar: pinned in the page header so it stays visible
    // while the Buffer Size and Latency Tuning sections scroll. The combos
    // above and the toggles below share this one Apply step.
    pendingLabel.setFont(theme::ui::captionFont());
    pendingLabel.setColour(juce::Label::textColourId, theme::dim());
    pendingLabel.setJustificationType(juce::Justification::centredRight);

    for (auto* button : { &applyButton, &revertButton }) {
        theme::ui::styleButton(*button);
    }
    applyButton.onClick = [this] { applyPending(); };
    revertButton.onClick = [this] { revertPending(); };

    roundTripLabel.setText("ROUND-TRIP LATENCY", juce::dontSendNotification);
    styleCaption(roundTripLabel);
    theme::ui::styleBetaLabel(roundTripBeta);
    add(roundTripBeta);

    measuredLabel.setFont(theme::ui::numberBoldFont(20.0f));
    measuredLabel.setColour(juce::Label::textColourId, theme::text());
    add(measuredLabel);

    measuredDetailLabel.setFont(theme::ui::captionFont());
    measuredDetailLabel.setColour(juce::Label::textColourId, theme::dim());
    measuredDetailLabel.setMinimumHorizontalScale(0.7f);
    add(measuredDetailLabel);
    add(budgetView);
    renderLoadLabel.setFont(theme::ui::captionFont());
    renderLoadLabel.setColour(juce::Label::textColourId, theme::dim());
    add(renderLoadLabel);

    listenLabel.setFont(theme::ui::bodyFont());
    listenLabel.setColour(juce::Label::textColourId, theme::dim());
    listenLabel.setJustificationType(juce::Justification::centredRight);
    add(listenLabel);

    theme::ui::styleCombo(listenCombo);
    listenCombo.setTooltip("Which open input listens for the click coming back");
    listenCombo.onChange = [this] {
        listenSelection_ = listenCombo.getSelectedId() <= 1 ? juce::String()
                                                            : listenCombo.getText();
        refresh();
    };
    add(listenCombo);

    theme::ui::styleButton(measureButton);
    measureButton.setTooltip(
        "Sends one click out of the clock output and measures how long it takes "
        "to come back on the selected input. This needs a cable from that output "
        "to that input.");
    measureButton.onClick = [this] {
        if (audioEngine.isLatencyMeasuring()) audioEngine.cancelLatencyMeasurement();
        else audioEngine.startLatencyMeasurement(listenSelection_);
        refresh();
    };
    add(measureButton);

    tuningLabel.setText("LATENCY TUNING (OPT-IN)", juce::dontSendNotification);
    styleCaption(tuningLabel);
    theme::ui::styleBetaLabel(tuningBeta);
    add(tuningBeta);

    const std::array<std::pair<juce::ToggleButton*, AudioEngine::LatencyOption>, 5> tuningToggles {{
        { &lowLatencyInputToggle, AudioEngine::LatencyOption::LowLatencyInput },
        { &exclusiveToggle, AudioEngine::LatencyOption::PreferExclusive },
        { &lowLatencyOutputsToggle, AudioEngine::LatencyOption::LowLatencyOutputs },
        { &minimalClockFifoToggle, AudioEngine::LatencyOption::MinimalClockFifo },
        { &fullDuplexToggle, AudioEngine::LatencyOption::FullDuplexInput },
    }};
    for (const auto& [toggle, option] : tuningToggles) {
        theme::ui::styleToggle(*toggle);
        toggle->onClick = [this, toggle, option] {
            switch (option) {
                case AudioEngine::LatencyOption::LowLatencyInput:
                    staged_.lowLatencyInput = toggle->getToggleState(); break;
                case AudioEngine::LatencyOption::PreferExclusive:
                    staged_.preferExclusive = toggle->getToggleState(); break;
                case AudioEngine::LatencyOption::LowLatencyOutputs:
                    staged_.lowLatencyOutputs = toggle->getToggleState(); break;
                case AudioEngine::LatencyOption::MinimalClockFifo:
                    staged_.minimalClockFifo = toggle->getToggleState(); break;
                case AudioEngine::LatencyOption::FullDuplexInput:
                    staged_.fullDuplexInput = toggle->getToggleState(); break;
            }
            staged_.latencyTuningOptIn = staged_.lowLatencyInput
                                      || staged_.preferExclusive
                                      || staged_.lowLatencyOutputs
                                      || staged_.minimalClockFifo
                                      || staged_.fullDuplexInput;
            updatePendingState();
        };
        add(*toggle);
    }
    lowLatencyInputToggle.setTooltip(
        "Input capture keeps one render block of read delay instead of two. "
        "Saves ~10 ms while stable; it adds a block automatically after a real "
        "starvation on a jittery driver.");
    exclusiveToggle.setTooltip(
        "Try exclusive WASAPI for the standalone clock output. Shared WASAPI "
        "remains first for other streams and for same-device input, because "
        "exclusive clients cannot share an endpoint reliably.");
    lowLatencyOutputsToggle.setTooltip(
        "Non-clock outputs keep two device buffers instead of four. Saves "
        "~20 ms on those outputs; more sensitive to clock drift. Switching "
        "reopens the outputs (the UI stays responsive).");
    minimalClockFifoToggle.setTooltip(
        "The clock output starts with no primed FIFO. Saves ~10 ms; a missed "
        "render is covered by one block of silence. Switching reopens the "
        "devices.");
    fullDuplexToggle.setTooltip(
        "When the input and the clock output use the same endpoint, capture and "
        "render share one driver callback: no capture ring, no clock FIFO. If the "
        "endpoint refuses to open both directions, the app falls back to a "
        "separate capture automatically.");

    theme::ui::styleToggle(probeCapToggle);
    add(probeCapToggle);
    probeCapToggle.setTooltip(
        "Caps JUCE's WASAPI channel-count probe at the value below. Cuts a "
        "slow endpoint's startup to about a third; the rest is the sample-rate "
        "probe. It never reports fewer channels than the Windows default, so "
        "it trims probing above that default, not below it.");
    probeCapToggle.onClick = [this] {
        staged_.wasapiProbeCapEnabled = probeCapToggle.getToggleState();
        probeCapChannels.setEnabled(staged_.wasapiProbeCapEnabled);
        updatePendingState();
    };

    // Threshold rows share one label style: body text, dimmed, right-aligned
    // against the fixed control column. Health sensitivity already used it;
    // Max channels used a section caption, so the two read differently.
    probeCapLabel.setFont(theme::ui::bodyFont());
    probeCapLabel.setColour(juce::Label::textColourId, theme::dim());
    probeCapLabel.setJustificationType(juce::Justification::centredRight);
    add(probeCapLabel);
    probeCapChannels.setSliderStyle(juce::Slider::IncDecButtons);
    probeCapChannels.setTextBoxStyle(juce::Slider::TextBoxLeft, false, 64,
                                     theme::ui::kControlH);
    probeCapChannels.setRange(2.0, 64.0, 1.0);
    probeCapChannels.setValue(8.0, juce::dontSendNotification);
    probeCapChannels.setTextValueSuffix(" ch");
    probeCapChannels.setScrollWheelEnabled(false); // like the boxes above
    probeCapChannels.setColour(juce::Slider::textBoxTextColourId, theme::text());
    probeCapChannels.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    probeCapChannels.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    probeCapChannels.onValueChange = [this] {
        staged_.wasapiProbeCapChannels = (int) probeCapChannels.getValue();
        updatePendingState();
    };
    add(probeCapChannels);

    const std::array<juce::ToggleButton*, 3> hardeningToggles {
        &slicedRenderToggle, &scrubToggle, &healthReloadToggle,
    };
    for (auto* toggle : hardeningToggles) {
        theme::ui::styleToggle(*toggle);
        add(*toggle);
    }
    slicedRenderToggle.setTooltip(
        "Splits each clock callback into quarter-block slices with a deadline. "
        "A stalling plugin loses at most one slice instead of the whole block; "
        "the silenced tail is flagged in telemetry.");
    slicedRenderToggle.onClick = [this] {
        staged_.slicedRender = slicedRenderToggle.getToggleState();
        updatePendingState();
    };
    scrubToggle.setTooltip(
        "Replaces NaN/Inf with silence after every insert and at the mix bus, "
        "so one bad plugin cannot ring through the downstream EQ and every "
        "routed output. The cleaned count appears in telemetry.");
    scrubToggle.onClick = [this] {
        staged_.nonFiniteScrub = scrubToggle.getToggleState();
        updatePendingState();
    };
    healthReloadToggle.setTooltip(
        "Reopens a stream that stays yellow or red in the telemetry window, "
        "using the same three attempts five seconds apart as a hard error.");
    healthReloadToggle.onClick = [this] {
        staged_.healthReload = healthReloadToggle.getToggleState();
        updatePendingState();
    };

    healthSensitivityLabel.setFont(theme::ui::bodyFont());
    healthSensitivityLabel.setColour(juce::Label::textColourId, theme::dim());
    healthSensitivityLabel.setJustificationType(juce::Justification::centredRight);
    add(healthSensitivityLabel);
    theme::ui::styleCombo(healthSensitivityCombo);
    healthSensitivityCombo.addItem("Relaxed", 1);
    healthSensitivityCombo.addItem("Default", 2);
    healthSensitivityCombo.addItem("Aggressive", 3);
    healthSensitivityCombo.onChange = [this] {
        switch (healthSensitivityCombo.getSelectedId()) {
            case 1:
                staged_.healthYellowUnderrunsPerMinute = 2.0;
                staged_.healthRedUnderrunsPerMinute = 20.0;
                staged_.healthPinnedToEdgeMs = 10000.0;
                break;
            case 3:
                staged_.healthYellowUnderrunsPerMinute = 1.0;
                staged_.healthRedUnderrunsPerMinute = 5.0;
                staged_.healthPinnedToEdgeMs = 2500.0;
                break;
            default:
                staged_.healthYellowUnderrunsPerMinute = 1.0;
                staged_.healthRedUnderrunsPerMinute = 10.0;
                staged_.healthPinnedToEdgeMs = 5000.0;
                break;
        }
        updatePendingState();
    };
    add(healthSensitivityCombo);

    theme::ui::styleButton(profileButton);
    profileButton.setTooltip(
        "Steps the buffer down one size at a time, watches for real glitches, "
        "and goes back to the size you started from on the first failure. "
        "Takes about a minute per step.");
    profileButton.onClick = [this] {
        if (audioEngine.isLatencyProfileActive()) {
            audioEngine.cancelLatencyProfile();
        } else {
            audioEngine.startLatencyProfile();
        }
        refresh();
    };
    add(profileButton);
    add(profileStatusLabel);

    theme::ui::styleButton(forceAsioButton);
    forceAsioButton.setTooltip(
        "Moves the clock output onto the ASIO driver for the same interface. "
        "ASIO bypasses the Windows audio engine, so it reaches smaller buffers "
        "and reports its real latency.");
    forceAsioButton.onClick = [this] {
        forceAsioStatus_ = audioEngine.forceAsio();
        refresh();
    };
    add(forceAsioButton);
    add(asioStatusLabel);

    // APP
    styleCaption(appCaption);

    rackThumbnailsLabel.setFont(theme::ui::bodyFont());
    rackThumbnailsLabel.setColour(juce::Label::textColourId, theme::dim());
    rackThumbnailsLabel.setJustificationType(juce::Justification::centredRight);
    rackThumbnailsLabel.setTooltip(
        "How often the Rack view redraws the snapshot of the plugin editor it "
        "shows in each insert card.");
    add(rackThumbnailsLabel);

    theme::ui::styleCombo(rackThumbnailFpsCombo);
    for (const int fps : { 5, 10, 15, 20, 30 })
        rackThumbnailFpsCombo.addItem(juce::String(fps) + " fps", fps);
    rackThumbnailFpsCombo.setTooltip(
        "Thumbnail refresh rate. Lower costs less CPU when a heavy plugin "
        "editor is open.");
    rackThumbnailFpsCombo.setScrollWheelEnabled(false);
    rackThumbnailFpsCombo.onChange = [this] {
        audioEngine.setRackThumbnailFps(rackThumbnailFpsCombo.getSelectedId());
    };
    add(rackThumbnailFpsCombo);

    peakHoldLabel.setFont(theme::ui::bodyFont());
    peakHoldLabel.setColour(juce::Label::textColourId, theme::dim());
    peakHoldLabel.setJustificationType(juce::Justification::centredRight);
    peakHoldLabel.setTooltip("How long every level meter keeps its peak line before it falls back.");
    add(peakHoldLabel);

    theme::ui::styleCombo(peakHoldCombo);
    for (const int ms : LevelMeter::kPeakHoldChoices)
        peakHoldCombo.addItem(LevelMeter::peakHoldLabel(ms), ms);
    peakHoldCombo.setTooltip("Peak-hold interval for the channel, output and mixer meters.");
    peakHoldCombo.setScrollWheelEnabled(false);
    peakHoldCombo.onChange = [this] {
        const int ms = peakHoldCombo.getSelectedId();
        if (ms > 0) LevelMeter::setPeakHoldMs(ms);
    };
    add(peakHoldCombo);

    // The second readout row shows RMS or momentary loudness. Loudness is
    // K-weighted and averaged over 400 ms, so it reads lower than RMS.
    theme::ui::styleButton(meterReadoutButton);
    meterReadoutButton.setClickingTogglesState(true);
    meterReadoutButton.setTooltip("Second meter row: RMS level or momentary loudness (LUFS)");
    meterReadoutButton.onClick = [this] {
        LevelMeter::setReadoutMode(meterReadoutButton.getToggleState()
                                       ? LevelMeter::Readout::Lufs
                                       : LevelMeter::Readout::Rms);
        // The engine only runs the K-weighting while a LUFS readout is shown.
        audioEngine.setLoudnessMeterEnabled(LevelMeter::readoutMode() == LevelMeter::Readout::Lufs);
        meterReadoutButton.setButtonText(LevelMeter::readoutMode() == LevelMeter::Readout::Lufs
                                             ? "LUFS" : "RMS");
    };
    add(meterReadoutButton);

    theme::ui::styleButton(recordFolderButton);
    recordFolderButton.setTooltip("Choose the folder that receives one timestamped folder per take.");
    recordFolderButton.onClick = [this] {
        recordFolderChooser = std::make_unique<juce::FileChooser>(
            "Choose record folder", juce::File(audioEngine.getRecordFolder()));
        recordFolderChooser->launchAsync(
            juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
            [this](const juce::FileChooser& chooser) {
                const auto result = chooser.getResult();
                if (result == juce::File()) return;
                audioEngine.setRecordFolder(result.getFullPathName());
                refreshRecordSettings();
                if (onRecordSettingsChanged) onRecordSettingsChanged();
            });
    };
    add(recordFolderButton);
    recordFolderLabel.setFont(theme::ui::bodyFont());
    recordFolderLabel.setColour(juce::Label::textColourId, theme::dim());
    add(recordFolderLabel);
    theme::ui::styleCombo(recordFormatCombo);
    recordFormatCombo.addItem("24-bit WAV", 1);
    recordFormatCombo.addItem("32-bit float WAV", 2);
    recordFormatCombo.setTooltip("Sample format for recorded tracks (24-bit is about 518 MB per hour per 48 kHz mono track).");
    recordFormatCombo.setScrollWheelEnabled(false);
    recordFormatCombo.onChange = [this] {
        auto format = audioEngine.getRecordFormat();
        format.sample = recordFormatCombo.getSelectedId() == 2 ? pluginrack::WavSampleFormat::Float32
                                                              : pluginrack::WavSampleFormat::Pcm24;
        audioEngine.setRecordFormat(format);
        if (onRecordSettingsChanged) onRecordSettingsChanged();
    };
    add(recordFormatCombo);
    theme::ui::styleCombo(recordTapCombo);
    recordTapCombo.addItem("Pre-fader", 1);
    recordTapCombo.addItem("Post-fader", 2);
    recordTapCombo.setTooltip("Where channel tracks are tapped. Outputs always record post-fader; buses cannot be recorded.");
    recordTapCombo.setScrollWheelEnabled(false);
    recordTapCombo.onChange = [this] {
        auto format = audioEngine.getRecordFormat();
        format.tap = recordTapCombo.getSelectedId() == 2 ? pluginrack::RecordTapPoint::PostFader
                                                         : pluginrack::RecordTapPoint::PreFader;
        audioEngine.setRecordFormat(format);
        if (onRecordSettingsChanged) onRecordSettingsChanged();
    };
    add(recordTapCombo);
    refreshRecordSettings();

    theme::ui::styleToggle(closeToTrayToggle);
    closeToTrayToggle.setTooltip("Keep PluginRack running in the system tray when the window is closed.");
    closeToTrayToggle.onClick = [this] {
        if (onCloseToTrayChanged) onCloseToTrayChanged(closeToTrayToggle.getToggleState());
    };
    add(closeToTrayToggle);

    theme::ui::styleToggle(liveWarmEditorsToggle);
    liveWarmEditorsToggle.setTooltip(
        "Keep warm plugin editors processing audio while another editor is docked, "
        "so meters and elapsed clocks are live the moment you switch. "
        "Each hidden plugin holds its prepared buffers: about 90 MB per plugin in testing.");
    liveWarmEditorsToggle.onClick = [this] {
        if (onLiveWarmEditorsChanged)
            onLiveWarmEditorsChanged(liveWarmEditorsToggle.getToggleState());
    };
    add(liveWarmEditorsToggle);

    theme::ui::styleToggle(latencyCompensationToggle);
    latencyCompensationToggle.setTooltip(
        "Waits for the longest tap path at each output, so a mid-chain tap "
        "lines up with the dry route. Adds the difference as output latency.");
    latencyCompensationToggle.setToggleState(audioEngine.isLatencyCompensationEnabled(),
                                             juce::dontSendNotification);
    latencyCompensationToggle.onClick = [this] {
        audioEngine.setLatencyCompensationEnabled(latencyCompensationToggle.getToggleState());
    };
    add(latencyCompensationToggle);

    clearFaultsButton.onClick = [this] {
        const int n = PluginFaultGuard::clear();
        faultsLabel.setText("Cleared " + juce::String(n) + " fault record(s).", juce::dontSendNotification);
    };
    theme::ui::styleButton(clearFaultsButton);
    add(clearFaultsButton);
    faultsLabel.setFont(theme::ui::captionFont());
    faultsLabel.setColour(juce::Label::textColourId, theme::dim());
    add(faultsLabel);

    themeLabel.setFont(theme::ui::bodyFont());
    themeLabel.setColour(juce::Label::textColourId, theme::dim());
    themeLabel.setJustificationType(juce::Justification::centredRight);
    themeLabel.setTooltip("UI colour theme. Custom JSON themes live in %APPDATA%\\PluginRack\\themes.");
    add(themeLabel);

    theme::ui::styleCombo(themeCombo);
    themeCombo.setTooltip("Switch between built-in Dark, Light, Follow Windows System, or custom JSON themes.");
    themeCombo.setScrollWheelEnabled(false);
    themeCombo.onChange = [this] {
        const int idx = themeCombo.getSelectedId() - 1;
        if (idx >= 0 && idx < static_cast<int>(discoveredThemes_.size())) {
            const auto selectedId = discoveredThemes_[static_cast<size_t>(idx)].id;
            activeThemeId_ = selectedId;
            if (onThemeChanged) onThemeChanged(selectedId);
        }
    };
    add(themeCombo);

    theme::ui::styleButton(openThemesFolderButton);
    openThemesFolderButton.setTooltip("Open the custom themes folder in File Explorer.");
    openThemesFolderButton.onClick = [this] {
        auto dir = theme::themesDirectory();
        dir.createDirectory();
        dir.revealToUser();
    };
    add(openThemesFolderButton);

    theme::ui::styleButton(reloadThemesButton);
    reloadThemesButton.setTooltip("Rescan the themes folder and reload the active theme.");
    reloadThemesButton.onClick = [this] {
        refreshThemeChoices();
        if (onThemeChanged) onThemeChanged(activeThemeId_);
    };
    add(reloadThemesButton);

    theme::ui::styleButton(exportThemeButton);
    exportThemeButton.setTooltip("Save the current palette as a starter JSON file in the themes folder.");
    exportThemeButton.onClick = [this] {
        auto dir = theme::themesDirectory();
        if (!dir.createDirectory()) {
            setActiveTheme(activeThemeId_, "Could not create themes folder: " + dir.getFullPathName(), true);
            return;
        }
        const auto baseName = theme::isLight() ? "custom-light-template" : "custom-dark-template";
        juce::File target = dir.getChildFile(juce::String(baseName) + ".json");
        for (int suffix = 2; target.existsAsFile() && suffix < 100; ++suffix)
            target = dir.getChildFile(juce::String(baseName) + "-" + juce::String(suffix) + ".json");

        const auto json = theme::serializeThemeJson(theme::active(), target.getFileNameWithoutExtension());
        if (target.replaceWithText(json)) {
            refreshThemeChoices();
            setActiveTheme(activeThemeId_, "Exported template: " + target.getFileName(), false);
        } else {
            setActiveTheme(activeThemeId_, "Could not write " + target.getFileName(), true);
        }
    };
    add(exportThemeButton);

    add(themeStatusLabel);
    refreshThemeChoices();

    // AUDIO DEVICES
    devicesLabel.setText("AUDIO DEVICES", juce::dontSendNotification);
    styleCaption(devicesLabel);

    theme::ui::styleButton(reloadAllButton);
    add(reloadAllButton);
    reloadAllButton.onClick = [this] {
        audioEngine.reloadAllDevicesAsync();
        refresh();
    };

    reloadDevicesViewport.setViewedComponent(&reloadDevicesHolder, false);
    reloadDevicesViewport.setScrollBarsShown(true, false);
    add(reloadDevicesViewport);
    theme::ui::styleToggle(autoReloadToggle);
    autoReloadToggle.setTooltip(
        "Reopens a checked device by itself when it reports an error. Three "
        "rounds, five seconds apart, then it stays off until you reload it.");
    autoReloadToggle.onClick = [this] {
        audioEngine.setAutoReloadDevices(autoReloadToggle.getToggleState());
        if (autoReloadToggle.getToggleState()) pushWatchedDevices();
        refresh();
    };
    add(autoReloadToggle);
    body.addAndMakeVisible(lastOpenLabel);
    lastOpenLabel.setColour(juce::Label::textColourId, theme::dim());

    // The engine rewrites a shared-mode endpoint's Windows default format to
    // reach the engine rate; layoutBody() places it under the reload toggle.
    auto* sharedModeNote = new WrappedLabel();
    sharedModeNote->setComponentID("sharedModeNote");
    sharedModeNote->setText(sharedModeNoteText(), theme::dim());
    body.addAndMakeVisible(sharedModeNote);

    startTimer(250);
    refresh();
}

void SettingsView::setCloseToTrayEnabled(bool enabled) {
    closeToTrayToggle.setToggleState(enabled, juce::dontSendNotification);
}

void SettingsView::refreshRecordSettings() {
    const auto folder = audioEngine.getRecordFolder();
    recordFolderLabel.setText(folder.isEmpty() ? juce::String("No folder chosen") : folder,
                              juce::dontSendNotification);
    const auto format = audioEngine.getRecordFormat();
    recordFormatCombo.setSelectedId(format.sample == pluginrack::WavSampleFormat::Float32 ? 2 : 1,
                                    juce::dontSendNotification);
    recordTapCombo.setSelectedId(format.tap == pluginrack::RecordTapPoint::PostFader ? 2 : 1,
                                 juce::dontSendNotification);
}

void SettingsView::setLiveWarmEditorsEnabled(bool enabled) {
    liveWarmEditorsToggle.setToggleState(enabled, juce::dontSendNotification);
}

void SettingsView::refreshThemeChoices() {
    discoveredThemes_ = theme::discoverThemes();
    themeCombo.clear(juce::dontSendNotification);

    bool addedCustomSep = false;
    int selectedItemId = 1;
    for (size_t i = 0; i < discoveredThemes_.size(); ++i) {
        const auto& info = discoveredThemes_[i];
        if (!info.isBuiltIn && !addedCustomSep) {
            themeCombo.addSeparator();
            addedCustomSep = true;
        }
        const int itemId = static_cast<int>(i) + 1;
        themeCombo.addItem(info.name, itemId);
        if (info.id == activeThemeId_) selectedItemId = itemId;
    }
    themeCombo.setSelectedId(selectedItemId, juce::dontSendNotification);
}

void SettingsView::setActiveTheme(const juce::String& themeId, const juce::String& statusMessage,
                                  bool isWarning) {
    activeThemeId_ = themeId.isNotEmpty() ? themeId : juce::String(theme::kDarkId);
    themeStatusIsWarning_ = isWarning;
    refreshThemeChoices();
    if (setWrappedText(themeStatusLabel, statusMessage,
                       isWarning ? theme::amber() : theme::dim())) {
        layoutBodyToFit();
    }
}

void SettingsView::lookAndFeelChanged() {
    auto restyleCaption = [](juce::Label& l) {
        l.setColour(juce::Label::textColourId, theme::quietText(0.85f));
    };
    restyleCaption(statusCaption);
    restyleCaption(clockStatCaption);
    restyleCaption(latencyStatCaption);
    restyleCaption(bufferStatCaption);
    restyleCaption(bufferCaption);
    restyleCaption(roundTripLabel);
    restyleCaption(tuningLabel);
    restyleCaption(appCaption);
    restyleCaption(devicesLabel);

    clockStatValue.setColour(juce::Label::textColourId, theme::text());
    latencyStatValue.setColour(juce::Label::textColourId, theme::text());
    bufferStatValue.setColour(juce::Label::textColourId, theme::text());
    theme::ui::styleBetaLabel(roundTripBeta);
    theme::ui::styleBetaLabel(tuningBeta);

    for (auto* lbl : { &inputBufferSizeLabel, &outputBufferSizeLabel, &listenLabel,
                       &probeCapLabel, &healthSensitivityLabel, &rackThumbnailsLabel,
                       &peakHoldLabel, &recordFolderLabel, &faultsLabel, &themeLabel, &measuredDetailLabel,
                       &renderLoadLabel }) {
        lbl->setColour(juce::Label::textColourId, theme::dim());
    }
    measuredLabel.setColour(juce::Label::textColourId, theme::text());
    pendingLabel.setColour(juce::Label::textColourId, theme::amber());
    themeStatusLabel.setText(themeStatusLabel.getText(),
                             themeStatusIsWarning_ ? theme::amber() : theme::dim(),
                             themeStatusLabel.getFont());
    if (auto* note = dynamic_cast<WrappedLabel*>(body.findChildWithID("sharedModeNote")))
        note->setText(note->getText(), theme::dim(), note->getFont());

    for (auto* combo : { &inputBufferSizeCombo, &outputBufferSizeCombo, &listenCombo,
                         &healthSensitivityCombo, &rackThumbnailFpsCombo, &peakHoldCombo,
                         &themeCombo, &recordFormatCombo, &recordTapCombo }) {
        theme::ui::styleCombo(*combo);
    }
    for (auto* btn : { &applyButton, &revertButton, &measureButton, &profileButton,
                       &forceAsioButton, &meterReadoutButton, &clearFaultsButton,
                       &openThemesFolderButton, &reloadThemesButton, &exportThemeButton,
                       &reloadAllButton, &recordFolderButton }) {
        theme::ui::styleButton(*btn);
    }
    for (auto* toggle : { &lowLatencyInputToggle, &exclusiveToggle, &lowLatencyOutputsToggle,
                          &minimalClockFifoToggle, &fullDuplexToggle, &probeCapToggle,
                          &slicedRenderToggle, &scrubToggle, &healthReloadToggle,
                          &closeToTrayToggle, &liveWarmEditorsToggle, &latencyCompensationToggle,
                          &autoReloadToggle }) {
        theme::ui::styleToggle(*toggle);
    }
    for (auto* toggle : reloadDeviceToggles)
        theme::ui::styleToggle(*toggle);

    probeCapChannels.setColour(juce::Slider::textBoxTextColourId, theme::text());
    probeCapChannels.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    probeCapChannels.setColour(juce::Slider::textBoxOutlineColourId, theme::border());
    probeCapChannels.setColour(juce::Slider::thumbColourId, theme::cyan());
    probeCapChannels.setColour(juce::Slider::trackColourId, theme::cyan());
    probeCapChannels.setColour(juce::Slider::backgroundColourId, theme::control());

    body.repaint();
    repaint();
}

void SettingsView::refresh() {
    audioEngine.pollLatencyMeasurement();
    if (!dirty_) staged_ = audioEngine.getDeviceSettings();
    latencyCompensationToggle.setToggleState(audioEngine.isLatencyCompensationEnabled(),
                                             juce::dontSendNotification);
    // F02: surface a capped plan instead of silently claiming full alignment.
    latencyCompensationToggle.setTooltip(
        audioEngine.isLatencyCompensationIncomplete()
            ? "Compensation is capped at " + juce::String(pluginrack::kMaxTapDelaySamples)
                  + " samples; the longest path needs "
                  + juce::String(audioEngine.getLatencyCompensationRequiredSamples())
                  + " samples, so the deepest path cannot align fully."
            : "Waits for the longest tap path at each output, so a mid-chain tap "
              "lines up with the dry route. Adds the difference as output latency.");
    bool relayout = false;

    const auto report = audioEngine.getLatencyReport();
    // Keep the latency budget (and its last good readout) in place instead of
    // collapsing it whenever a fresh report has not arrived yet.
    if (!hasBudget_ && report.valid) {
        hasBudget_ = true;
        relayout = true;
    }
    const auto clockDescription = audioEngine.getClockDescription();
    clockStatValue.setText(clockDescription, juce::dontSendNotification);
    clockStatValue.setTooltip(clockDescription);
    latencyStatValue.setText(report.valid
                                 ? juce::String((int) std::round(report.totalMs)) + " ms"
                                 : juce::String("n/a"),
                             juce::dontSendNotification);
    if (report.valid) {
        // Say who chose the buffer: "Auto" means the driver's own period, so a
        // large figure is a driver fact the user can only change by picking an
        // explicit size or a different device type.
        bufferStatCaption.setText(report.requestedOutputBufferSize > 0
                                      ? juce::String("BUFFER - REQUESTED")
                                      : juce::String("BUFFER - DRIVER DEFAULT"),
                                  juce::dontSendNotification);
        bufferStatValue.setText((report.inputBufferSize > 0
                                     ? juce::String(report.inputBufferSize) + " in / "
                                     : juce::String())
                                    + juce::String(report.outputBufferSize) + " out",
                                juce::dontSendNotification);
    } else {
        bufferStatCaption.setText("BUFFER", juce::dontSendNotification);
        bufferStatValue.setText("n/a", juce::dontSendNotification);
    }

    // The staged choice is shown whether or not a device is open, so the page
    // never presents an empty field as if nothing were configured.
    if (!inputBufferSizeCombo.isPopupActive()) {
        if (staged_.inputBuffer > 0) showDeviceBuffer(inputBufferSizeCombo, staged_.inputBuffer);
        else inputBufferSizeCombo.setSelectedId(kAutoBufferItemId, juce::dontSendNotification);
    }
    if (!outputBufferSizeCombo.isPopupActive()) {
        if (staged_.outputBuffer > 0) showDeviceBuffer(outputBufferSizeCombo, staged_.outputBuffer);
        else outputBufferSizeCombo.setSelectedId(kAutoBufferItemId, juce::dontSendNotification);
    }

    // Device errors and counted glitches are different kinds of bad news: a
    // device error means audio is not flowing, a counter means it stuttered.
    juce::String deviceIssues;
    for (const auto& [stripName, stripError] : audioEngine.getDeviceErrors())
        deviceIssues += stripName + ": " + stripError + "\n";
    deviceIssues = deviceIssues.trim();

    // Counters are live telemetry refreshed four times a second. Keep them on
    // one stable line so a changing digit cannot change the card's line count.
    juce::StringArray counterParts;
    if (report.underruns + report.overruns > 0)
        counterParts.add("Glitches (over/under) " + juce::String((juce::int64)report.overruns)
                         + "/" + juce::String((juce::int64)report.underruns));
    const auto fifo = audioEngine.getFifoDiagnostics();
    if (fifo.inputUnderruns > 0 || fifo.inputOverruns > 0)
        counterParts.add("Input (under/over) " + juce::String((juce::int64)fifo.inputUnderruns)
                         + "/" + juce::String((juce::int64)fifo.inputOverruns));
    if (fifo.outputLowWatermarks > 0 || fifo.renderMisses > 0)
        counterParts.add("Output (low/render) " + juce::String((juce::int64)fifo.outputLowWatermarks)
                         + "/" + juce::String((juce::int64)fifo.renderMisses));
    // Stage timings of the latest render, refreshed four times a second. The
    // age always comes from the engine's own timestamp: a sample captured
    // while this page was hidden must not pass for current on the first
    // visible tick. Before the first render there is no sample to show, so
    // the row stays absent rather than presenting zeros that were never
    // measured.
    const auto stages = audioEngine.consumeRenderStageDiagnostics();
    const std::uint64_t stageNow[5] = { stages.inputNs, stages.childNs,
                                        stages.dspNs, stages.mixNs,
                                        stages.otherNs };
    const bool stageSlow = stageNow[0] != 0 || stageNow[1] != 0 || stageNow[2] != 0
                           || stageNow[3] != 0 || stageNow[4] != 0;
    if (stageSlow) {
        std::copy_n(stageNow, 5, lastSlowStagesNs_);
        lastSlowStagesAtMs_ = stages.sampleMs;
    }
    juce::String stageLine;
    if (lastSlowStagesAtMs_ > 0) {
        const auto stageMs = [](std::uint64_t ns) { return juce::String(ns / 1.0e6, 2); };
        stageLine = "Stages ms (in/child/dsp/mix/other) "
                    + stageMs(lastSlowStagesNs_[0]) + "/" + stageMs(lastSlowStagesNs_[1])
                    + "/" + stageMs(lastSlowStagesNs_[2]) + "/"
                    + stageMs(lastSlowStagesNs_[3]) + "/" + stageMs(lastSlowStagesNs_[4]);
        const auto nowMs = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        const auto ageS = (int) ((nowMs - lastSlowStagesAtMs_) / 1000);
        stageLine += "  (" + juce::String(juce::jmax(0, ageS)) + " s ago)";
    }
    // Real glitches decide the severity; the stage line is diagnostics and must
    // not turn a healthy header amber just by being on screen.
    const juce::String countedIssues = counterParts.joinIntoString("   -   ");
    // Each kind gets its own row, so every line starts on the card's one left
    // inset instead of trailing the counters text where it ended.
    juce::StringArray issueLines;
    if (deviceIssues.isNotEmpty()) issueLines.add(deviceIssues);
    if (countedIssues.isNotEmpty()) issueLines.add(countedIssues);
    if (stageLine.isNotEmpty()) issueLines.add(stageLine);
    const juce::String issues = issueLines.joinIntoString("\n");

    juce::Colour issuesColour = theme::green();
    if (deviceIssues.isNotEmpty()) issuesColour = theme::red();
    else if (countedIssues.isNotEmpty()) issuesColour = theme::amber();
    else if (stageLine.isNotEmpty()) issuesColour = theme::dim();
    // Say "clean" once, in the header. The status card only carries bad news,
    // so its green line does not duplicate the header on a healthy rig.
    // Its height is a fixed three-line slot (device, counters, stages), so live
    // numbers never move the sections below; unabridged detail stays in the !
    // dialog on the toolbar.
    setWrappedText(issuesText, issues, issuesColour);

    // The header keeps the answer visible when the body is scrolled down to the
    // tuning or device sections.
    if (audioEngine.isOpeningDevices())
        header.setStatus("Starting audio...", theme::amber());
    else if (deviceIssues.isNotEmpty())
        header.setStatus("Device error", theme::red());
    else if (countedIssues.isNotEmpty())
        header.setStatus("Audio glitches", theme::amber());
    else
        header.setStatus("No audio errors", theme::green());

    // Render load says how much of each block the engine is spending. High p99
    // is the honest reason a smaller buffer glitches, so it belongs next to
    // the latency budget rather than in a log.
    const auto render = audioEngine.getRenderTelemetry();
    if (render.count > 0) {
        renderLoadLabel.setText("Render p99: " + juce::String(render.renderP99Ms, 2) + " ms  -  "
                                    + juce::String(render.renderWorstOverBlockPercent, 0)
                                    + "% of a block  -  " + juce::String(render.renderMaxMs, 1)
                                    + " ms max",
                                juce::dontSendNotification);
        renderLoadLabel.setColour(juce::Label::textColourId,
                                  render.renderWorstOverBlockPercent > 70.0 ? theme::amber()
                                                                            : theme::dim());
    } else {
        renderLoadLabel.setText("Render load: waiting for audio", juce::dontSendNotification);
        renderLoadLabel.setColour(juce::Label::textColourId, theme::dim());
    }

    const bool busy = audioEngine.isOpeningDevices();
    if (!dirty_) {
        lowLatencyInputToggle.setToggleState(staged_.lowLatencyInput, juce::dontSendNotification);
        exclusiveToggle.setToggleState(staged_.preferExclusive, juce::dontSendNotification);
        lowLatencyOutputsToggle.setToggleState(staged_.lowLatencyOutputs, juce::dontSendNotification);
        minimalClockFifoToggle.setToggleState(staged_.minimalClockFifo, juce::dontSendNotification);
        fullDuplexToggle.setToggleState(staged_.fullDuplexInput, juce::dontSendNotification);
        probeCapToggle.setToggleState(staged_.wasapiProbeCapEnabled, juce::dontSendNotification);
        probeCapChannels.setValue(staged_.wasapiProbeCapChannels, juce::dontSendNotification);
        slicedRenderToggle.setToggleState(staged_.slicedRender, juce::dontSendNotification);
        scrubToggle.setToggleState(staged_.nonFiniteScrub, juce::dontSendNotification);
        healthReloadToggle.setToggleState(staged_.healthReload, juce::dontSendNotification);
        const int healthId = staged_.healthYellowUnderrunsPerMinute >= 2.0
                                 ? 1
                                 : (staged_.healthRedUnderrunsPerMinute <= 5.0 ? 3 : 2);
        healthSensitivityCombo.setSelectedId(healthId, juce::dontSendNotification);
    }
    for (auto* toggle : { &lowLatencyInputToggle, &exclusiveToggle, &lowLatencyOutputsToggle,
                           &minimalClockFifoToggle, &fullDuplexToggle, &slicedRenderToggle,
                           &scrubToggle, &healthReloadToggle }) {
        toggle->setEnabled(!busy);
    }
    probeCapToggle.setEnabled(!busy);
    probeCapChannels.setEnabled(!busy && staged_.wasapiProbeCapEnabled);
    healthSensitivityCombo.setEnabled(!busy);

    const auto profile = audioEngine.getLatencyProfileState();
    profileButton.setButtonText(profile.active ? "Cancel search" : "Find low-latency setting");
    profileButton.setEnabled(!busy);

    const auto asioDrivers = audioEngine.getAsioDeviceNames();
    forceAsioButton.setEnabled(!busy && !asioDrivers.isEmpty());
    if (forceAsioStatus_.isNotEmpty()) {
        relayout |= setWrappedText(asioStatusLabel, forceAsioStatus_,
                                   forceAsioStatus_.startsWith("Clock is now") ? theme::green()
                                                                              : theme::amber());
    } else if (asioDrivers.isEmpty()) {
        relayout |= setWrappedText(asioStatusLabel,
                                   "No ASIO driver installed - using Windows Audio.",
                                   theme::dim());
    } else {
        relayout |= setWrappedText(asioStatusLabel,
                                   "ASIO available: " + asioDrivers.joinIntoString(", "),
                                   theme::dim());
    }
    if (profile.active) {
        relayout |= setWrappedText(profileStatusLabel,
                                   "Step " + juce::String(profile.stepIndex) + " of "
                                       + juce::String(profile.totalSteps) + " - "
                                       + juce::String(profile.currentBuffer) + " samples - "
                                       + juce::String(juce::jmax(0, profile.remainingMs) / 1000)
                                       + " s left",
                                   theme::amber());
    } else if (profile.failed) {
        relayout |= setWrappedText(profileStatusLabel,
                                   "Glitched - back at " + juce::String(profile.currentBuffer)
                                       + " samples",
                                   theme::red());
    } else if (profile.finished) {
        relayout |= setWrappedText(profileStatusLabel,
                                   "Stable at " + juce::String(profile.currentBuffer) + " samples",
                                   theme::green());
    } else {
        relayout |= setWrappedText(profileStatusLabel,
                                   "Finds the smallest buffer this device survives.",
                                   theme::dim());
    }
    inputBufferSizeCombo.setEnabled(!busy);
    outputBufferSizeCombo.setEnabled(!busy);
    const int thumbFps = audioEngine.getRackThumbnailFps();
    if (!rackThumbnailFpsCombo.isPopupActive()) {
        // A scene can carry a rate that is not one of the presets; show it
        // rather than an empty field.
        if (rackThumbnailFpsCombo.indexOfItemId(thumbFps) < 0)
            rackThumbnailFpsCombo.addItem(juce::String(thumbFps) + " fps", thumbFps);
        rackThumbnailFpsCombo.setSelectedId(thumbFps, juce::dontSendNotification);
    }
    if (!peakHoldCombo.isPopupActive())
        peakHoldCombo.setSelectedId(LevelMeter::peakHoldMs(), juce::dontSendNotification);
    {
        const bool lufs = LevelMeter::readoutMode() == LevelMeter::Readout::Lufs;
        meterReadoutButton.setToggleState(lufs, juce::dontSendNotification);
        meterReadoutButton.setButtonText(lufs ? "LUFS" : "RMS");
    }
    reloadAllButton.setEnabled(!busy);
    reloadDevicesViewport.setEnabled(!busy);
    updatePendingState();
    refreshReloadDevices();
    refreshListenChoices();
    updateMeasurement(report);
    {
        // Say what the last pass did with each endpoint: opened, refused, or
        // timed out. The toolbar only shows the pass while it runs.
        const auto lastOpen = audioEngine.getLastDeviceOpenResults();
        juce::StringArray summary;
        for (const auto& result : lastOpen) {
            summary.add(result.label + " (" + result.endpoint + "): "
                        + (result.outcome.isNotEmpty() ? result.outcome
                                                       : juce::String("opened"))
                        + " - " + juce::String(result.elapsedMs / 1000.0, 1) + " s");
        }
        relayout |= setWrappedText(lastOpenLabel,
                                   summary.isEmpty()
                                       ? juce::String()
                                       : "Last open: " + summary.joinIntoString("; "),
                                   theme::dim());
    }
    // pollAutoReload() is not called here: timerCallback() drives it on every
    // tick whether or not this page is on screen, so a refresh would only run
    // it a second time on the same tick.

    // Wrapped lines decide the section heights, so only a change in one of them
    // is worth re-running the layout.
    if (relayout) layoutBodyToFit();
}

bool SettingsView::setWrappedText(WrappedLabel& label, const juce::String& text,
                                  juce::Colour colour) {
    if (label.getText() == text && label.getTextColour() == colour) return false;
    label.setText(text, colour);
    return true;
}

// These act at once and never wait for Apply. A staged copy of them would put
// the old value back.
void SettingsView::followUnstagedSettings(const AudioEngine::DeviceSettings& live) {
    staged_.autoReloadDevices = live.autoReloadDevices;
    staged_.watchedDevices = live.watchedDevices;
    staged_.rackThumbnailFps = live.rackThumbnailFps;
    staged_.latencyCompensation = live.latencyCompensation;
}

void SettingsView::updatePendingState() {
    const auto applied = audioEngine.getDeviceSettings();
    followUnstagedSettings(applied);
    // One comparison over one struct: every field the page can stage is part
    // of it, so a new setting cannot be forgotten here (the previous
    // hand-written list had already lost three).
    dirty_ = !(staged_ == applied);
    pendingLabel.setText(dirty_ ? "Settings pending - Apply to activate (Save stores the scene)" : "",
                         juce::dontSendNotification);
    const bool busy = audioEngine.isOpeningDevices();
    applyButton.setEnabled(dirty_ && !busy);
    revertButton.setEnabled(dirty_ && !busy);
}

void SettingsView::applyPending() {
    followUnstagedSettings(audioEngine.getDeviceSettings());
    audioEngine.applyDeviceSettings(staged_);
    dirty_ = false;
    refresh();
}

void SettingsView::revertPending() {
    dirty_ = false;
    refresh();
}

void SettingsView::refreshListenChoices() {
    juce::StringArray names;
    for (const auto& name : audioEngine.getAssignedInputDeviceNames())
        names.addIfNotAlreadyThere(name);
    if (listenChoicesBuilt_ && names == listenNames_) return;
    listenChoicesBuilt_ = true;
    listenNames_ = names;

    listenCombo.clear(juce::dontSendNotification);
    listenCombo.addItem("Any open input", 1);
    int selectedId = 1;
    for (int i = 0; i < names.size(); ++i) {
        listenCombo.addItem(names[i], i + 2);
        if (names[i] == listenSelection_) selectedId = i + 2;
    }
    listenCombo.setSelectedId(selectedId, juce::dontSendNotification);
    if (selectedId == 1) listenSelection_.clear();
}

juce::String SettingsView::listenTarget() const {
    return listenSelection_.isEmpty() ? juce::String("an open input") : listenSelection_;
}

void SettingsView::updateMeasurement(const AudioEngine::LatencyReport& report) {
    const bool measuring = audioEngine.isLatencyMeasuring();
    const bool busy = audioEngine.isOpeningDevices();
    const auto clockDevice = audioEngine.getClockOutputDeviceName();
    bool hasCapture = false;
    for (const auto& channel : audioEngine.getChannels()) {
        if (channel->input != nullptr) {
            hasCapture = true;
            break;
        }
    }
    const bool ready = clockDevice.isNotEmpty() && hasCapture;
    const auto estimate = report.valid
                              ? juce::String((int)std::round(report.totalMs)) + " ms"
                              : juce::String();
    const auto target = listenTarget();

    measureButton.setButtonText(measuring ? "Cancel Measurement" : "Measure Round-Trip");
    measureButton.setEnabled(!busy && (measuring || ready));
    if (report.valid) budgetView.setReport(report);

    const auto setDetail = [this](const juce::String& text, juce::Colour colour) {
        measuredDetailLabel.setText(text, juce::dontSendNotification);
        measuredDetailLabel.setColour(juce::Label::textColourId, colour);
    };

    if (busy) {
        measuredLabel.setText("Starting", juce::dontSendNotification);
        measuredLabel.setColour(juce::Label::textColourId, theme::dim());
        setDetail("Audio devices are starting up.", theme::dim());
    } else if (measuring) {
        measuredLabel.setText("Measuring", juce::dontSendNotification);
        measuredLabel.setColour(juce::Label::textColourId, theme::amber());
        setDetail("Click sent out of " + clockDevice + ". Waiting for it on " + target + ".",
                  theme::dim());
    } else if (report.measuredValid) {
        // measuredMs is input to output (click loop + read delay + plugins).
        const auto loopText = juce::String((int)std::round(report.measuredLoopMs)) + " ms";
        measuredLabel.setText(juce::String((int)std::round(report.measuredMs)) + " ms",
                              juce::dontSendNotification);
        measuredLabel.setColour(juce::Label::textColourId, theme::green());
        setDetail(estimate.isEmpty()
                      ? "Click loop through " + target + ": " + loopText
                      : "Click loop through " + target + ": " + loopText
                            + "  -  input to output, estimated " + estimate,
                  theme::dim());
    } else if (report.measureFailed) {
        measuredLabel.setText("No return", juce::dontSendNotification);
        measuredLabel.setColour(juce::Label::textColourId, theme::red());
        setDetail("No click came back on " + target + ". Check the cable from " + clockDevice + ".",
                  theme::red());
    } else if (!ready) {
        measuredLabel.setText("Not measured", juce::dontSendNotification);
        measuredLabel.setColour(juce::Label::textColourId, theme::text());
        setDetail(clockDevice.isEmpty()
                      ? "Assign an output device first - the click leaves through the clock output."
                      : "Assign an input device first - the click has to come back through it.",
                  theme::amber());
    } else {
        measuredLabel.setText("Not measured", juce::dontSendNotification);
        measuredLabel.setColour(juce::Label::textColourId, theme::text());
        setDetail("Cable " + clockDevice + " into " + target
                      + ", then measure: the click leaves that output and comes back through that input.",
                  theme::dim());
    }
}

void SettingsView::refreshReloadDevices() {
    const auto devices = audioEngine.getReloadableDevices();
    bool changed = devices.size() != reloadDevices_.size();
    if (!changed) {
        for (std::size_t i = 0; i < devices.size(); ++i) {
            if (devices[i].label != reloadDevices_[i].label) {
                changed = true;
                break;
            }
        }
    }

    if (changed) {
        reloadDevices_ = devices;
        reloadDeviceToggles.clear();
        constexpr int rowHeight = 24;
        for (std::size_t i = 0; i < devices.size(); ++i) {
            auto* toggle = reloadDeviceToggles.add(new juce::ToggleButton(devices[i].label));
            theme::ui::styleToggle(*toggle);
            toggle->onClick = [this, toggle] {
                selectedReloadDevices_.removeString(toggle->getButtonText());
                if (toggle->getToggleState()) {
                    selectedReloadDevices_.add(toggle->getButtonText());
                }
                pushWatchedDevices();
                refreshReloadDevices();
            };
            reloadDevicesHolder.addAndMakeVisible(toggle);
            toggle->setBounds(0, (int) i * rowHeight, 420, rowHeight);
        }
        reloadDevicesHolder.setSize(420, juce::jmax(rowHeight, (int) devices.size() * rowHeight));
    }

    syncWatchedFromEngine();
    // The list may have appeared or gone away; its bounds depend on that.
    if (changed) resized();
}

void SettingsView::pushWatchedDevices() {
    std::vector<pluginrack::WatchedDevice> watched;
    for (const auto& device : reloadDevices_) {
        if (selectedReloadDevices_.contains(device.label))
            watched.push_back({device.isInput, device.stripId});
    }
    audioEngine.setWatchedDevices(watched);
}

void SettingsView::syncWatchedFromEngine() {
    // The engine owns the selection: a scene load replaces it, and the checks
    // here follow. Strip ids (not labels) are the identity, so a rename does
    // not drop a device from the watch list.
    const auto watched = audioEngine.getWatchedDevices();
    juce::StringArray labels;
    for (const auto& device : reloadDevices_) {
        for (const auto& entry : watched) {
            if (entry.isInput == device.isInput && entry.stripId == device.stripId) {
                labels.add(device.label);
                break;
            }
        }
    }

    if (labels != selectedReloadDevices_) {
        selectedReloadDevices_ = labels;
        for (auto* toggle : reloadDeviceToggles)
            toggle->setToggleState(selectedReloadDevices_.contains(toggle->getButtonText()),
                                   juce::dontSendNotification);
    }

    autoReloadToggle.setToggleState(audioEngine.getAutoReloadDevices(),
                                    juce::dontSendNotification);
    autoReloadToggle.setEnabled(!audioEngine.isOpeningDevices());
}

void SettingsView::pollAutoReload() {
    if (!audioEngine.getAutoReloadDevices() || audioEngine.isOpeningDevices()) return;

    const auto watched = audioEngine.getWatchedDevices();
    if (watched.empty()) return;
    const auto now = juce::Time::getMillisecondCounter();
    // Asked from the engine: the list on this page is only kept up to date
    // while the page is on screen.
    for (const auto& device : audioEngine.getReloadableDevices()) {
        const std::pair<bool, std::uint32_t> key{device.isInput, device.stripId};
        const bool isWatched = std::any_of(watched.begin(), watched.end(),
                                           [&device](const pluginrack::WatchedDevice& entry) {
                                               return entry.isInput == device.isInput
                                                      && entry.stripId == device.stripId;
                                           });
        if (!isWatched) continue;

        // Health-driven recovery: a starving stream is yellow/red before it
        // raises a hard error, so the same bounded 3 x 5 s reload backoff now
        // starts on the telemetry classification, not only on a driver error.
        const auto health = device.isInput
            ? audioEngine.getChannelHealth(device.stripId)
            : audioEngine.getOutputHealth(device.stripId);
        const bool healthFailing = audioEngine.getHealthReloadDevices()
            && health != pluginrack::StreamHealth::Green;
        const bool failing =
            healthFailing
            || (device.isInput
                    ? audioEngine.getChannelDeviceState(device.stripId).error.isNotEmpty()
                    : audioEngine.getOutputDeviceState(device.stripId).error.isNotEmpty());

        auto& state = autoReloadState_[key];
        if (!failing) {
            state = {0, 0}; // healthy again: the next error starts over
            continue;
        }

        // A device that is not installed cannot be reopened. Skip it without
        // spending one of the bounded rounds, so re-plugging it retries at once.
        const auto present = device.isInput ? audioEngine.getAvailableInputDevices()
                                            : audioEngine.getAvailableOutputDevices();
        if (!present.isEmpty() && present.indexOf(device.deviceName, true) < 0
            && !isSystemDefaultName(device.deviceName)
            && !isSilentDeviceName(device.deviceName))
            continue;

        if (state.second >= kMaxAutoReloadRounds) continue;
        if (state.first != 0 && now - state.first < kAutoReloadCooldownMs) continue;
        // One reopen at a time: the rest wait for the next tick instead of
        // spending an attempt on a job the engine would refuse.
        if (audioEngine.isOpeningDevices()) break;

        state.first = now;
        ++state.second;
        audioEngine.reloadDevicesAsync({device});
    }
}

void SettingsView::timerCallback() {
    // Background duties stay on while the page is hidden: the latency profile
    // has to finish measuring and a broken watched device has to be reopened
    // whether or not Settings is on screen.
    if (audioEngine.isLatencyProfileActive()) (void) audioEngine.tickLatencyProfile();
    pollAutoReload();
    // The full readout/layout refresh only matters on screen; becoming visible
    // runs it once (see visibilityChanged), so a hidden page costs one tick.
    if (!isShowing()) return;
    refresh();
}

void SettingsView::visibilityChanged() {
    // refresh() is skipped while hidden, so the page must catch up the moment
    // it returns to screen instead of waiting for the next timer tick.
    if (!isShowing()) return;
    refresh();
}

void SettingsView::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kPagePad);
    auto headerRow = area.removeFromTop(theme::ui::kHeaderH);
    // Staged bar lives in the header: pending text takes the middle, Apply
    // and Revert pin to the right, so they stay on screen while the body
    // scrolls through Buffer Size and Latency Tuning.
    applyButton.setBounds(headerRow.removeFromRight(90));
    headerRow.removeFromRight(theme::ui::kRowGap);
    revertButton.setBounds(headerRow.removeFromRight(90));
    headerRow.removeFromRight(theme::ui::kSectionGap);
    pendingLabel.setBounds(headerRow.removeFromRight(juce::jmax(0, headerRow.getWidth() / 2)));
    header.setBounds(headerRow);
    area.removeFromTop(theme::ui::kHeaderGap);
    viewport.setBounds(area);
    layoutBodyToFit();
}

void SettingsView::layoutBodyToFit() {
    const int available = viewport.getWidth();
    if (available <= 0) return;

    const int height = layoutBody(available);
    // A scrollbar steals width, which can push a wrapped line onto another
    // line. Lay out once more at the narrower width so the two agree.
    if (height > viewport.getHeight())
        layoutBody(juce::jmax(1, available - viewport.getScrollBarThickness()));
}

int SettingsView::layoutBody(int width) {
    constexpr int pad = theme::ui::kPanelPad;
    constexpr int kRowGap = theme::ui::kRowGap;
    constexpr int kStatH = 34;
    constexpr int kToggleH = 24;
    constexpr int kToggleGap = theme::ui::kRowGap;
    constexpr int kDeviceRowH = 24;
    constexpr int kMaxDeviceRows = 6;
    const int innerW = juce::jmax(1, width - 2 * pad);

    body.setSize(width, body.getHeight());

    std::vector<juce::Rectangle<int>> panels;
    int y = 0;

    // A section is its caption and then the panel under it: the caption is a
    // label so it scrolls with the content it names.
    const auto startSection = [&](juce::Label& caption, juce::Label* badge) {
        caption.setBounds(0, y, width, theme::ui::kSectionH);
        if (badge != nullptr) {
            // The BETA tag follows the caption's own width so the two never
            // overlap as the words change.
            const int textWidth =
                juce::GlyphArrangement::getStringWidthInt(caption.getFont(), caption.getText());
            badge->setBounds(textWidth + 8, y, 44, theme::ui::kSectionH);
        }
        y += theme::ui::kSectionH + theme::ui::kRowGap;
        return y;
    };
    const auto endSection = [&](juce::Rectangle<int> panel) {
        panels.push_back(panel);
        y = panel.getBottom() + theme::ui::kSectionGap;
    };

    // AUDIO STATUS
    {
        const int panelTop = startSection(statusCaption, nullptr);
        // A fixed slot is the point: device errors, glitch counters and the
        // held stage sample change every 250 ms, but the card's height - and
        // therefore every section below it - must stay put while the user is
        // tuning or scrolling. Each of the three gets its own row.
        constexpr int kStatusLines = 3;
        const int lineH = WrappedLabel::heightFor("X", innerW, issuesText.getFont());
        const int issuesSlotH = kStatusLines * lineH;
        const int panelH = pad + kStatH + kRowGap + issuesSlotH + pad;
        const auto panel = juce::Rectangle<int>(0, panelTop, width, panelH);

        auto inner = panel.reduced(pad);
        auto stats = inner.removeFromTop(kStatH);
        constexpr int kStatGap = theme::ui::kSpace3;
        const auto placeStat = [](juce::Rectangle<int> cell, juce::Label& caption,
                                  juce::Label& value) {
            caption.setBounds(cell.removeFromTop(13));
            value.setBounds(cell.removeFromTop(18));
        };
        // The clock is the lead: half the row, then the two numbers that say
        // how it is performing, so the three never drift apart.
        auto clockCell = stats.removeFromLeft(stats.getWidth() / 2);
        stats.removeFromLeft(kStatGap);
        const int statW = (stats.getWidth() - kStatGap) / 2;
        auto latencyCell = stats.removeFromLeft(statW);
        stats.removeFromLeft(kStatGap);
        placeStat(clockCell, clockStatCaption, clockStatValue);
        placeStat(latencyCell, latencyStatCaption, latencyStatValue);
        placeStat(stats, bufferStatCaption, bufferStatValue);

        // A WrappedLabel paints at its own left edge, while juce::Label keeps a
        // small text inset. Trim the same inset so the device/counter/stage
        // lines start under the CLOCK caption instead of a few pixels left of
        // it.
        const int textInset = clockStatCaption.getBorderSize().getLeft();
        issuesText.setBounds(inner.removeFromTop(kRowGap + issuesSlotH)
                                 .withTrimmedTop(kRowGap)
                                 .withTrimmedLeft(textInset));
        endSection(panel);
    }

    // BUFFER SIZE: only the two buffer combos live here now. The staged
    // Apply/Revert bar moved into the page header, so the row never crushes
    // the "Unapplied changes" label and the Latency Tuning toggles below
    // share the same Apply step.
    {
        const int panelTop = startSection(bufferCaption, nullptr);
        const int panelH = pad + theme::ui::kControlH + pad;
        const auto panel = juce::Rectangle<int>(0, panelTop, width, panelH);
        auto inner = panel.reduced(pad);

        auto row = inner.removeFromTop(theme::ui::kControlH);
        // Two halves, not a short run against a dead right edge: the two
        // buffers are independent, so they get equal lanes at every width.
        auto inputRow = row.removeFromLeft(row.getWidth() / 2);
        row.removeFromLeft(kRowGap);
        inputBufferSizeLabel.setBounds(inputRow.removeFromLeft(theme::ui::kLabelW));
        inputBufferSizeCombo.setBounds(inputRow.removeFromLeft(150));
        outputBufferSizeLabel.setBounds(row.removeFromLeft(theme::ui::kLabelW));
        outputBufferSizeCombo.setBounds(row.removeFromLeft(150));
        endSection(panel);
    }

    // ROUND-TRIP LATENCY
    {
        const int panelTop = startSection(roundTripLabel, &roundTripBeta);
        constexpr int kHeadlineH = 30;
        constexpr int kDetailH = 16;
        const int budgetH = hasBudget_ ? LatencyBudgetView::preferredHeight() : 0;
        const int panelH = pad + kHeadlineH + theme::ui::kSpace1 + kDetailH
                           + (budgetH > 0 ? kRowGap + budgetH + kRowGap : kRowGap)
                           + kDetailH + pad;
        const auto panel = juce::Rectangle<int>(0, panelTop, width, panelH);
        auto inner = panel.reduced(pad);

        auto headline = inner.removeFromTop(kHeadlineH);
        measureButton.setBounds(headline.removeFromRight(theme::ui::kMeasureW)
                                    .withSizeKeepingCentre(theme::ui::kMeasureW,
                                                           theme::ui::kControlH));
        headline.removeFromRight(theme::ui::kSpace3);
        listenCombo.setBounds(headline.removeFromRight(200)
                                  .withSizeKeepingCentre(200, theme::ui::kControlH));
        headline.removeFromRight(theme::ui::kRowGap);
        listenLabel.setBounds(headline.removeFromRight(64)
                                  .withSizeKeepingCentre(64, theme::ui::kControlH));
        headline.removeFromRight(theme::ui::kSpace3);
        measuredLabel.setBounds(headline.withSizeKeepingCentre(headline.getWidth(), 26));

        inner.removeFromTop(theme::ui::kSpace1);
        measuredDetailLabel.setBounds(inner.removeFromTop(kDetailH));
        budgetView.setVisible(budgetH > 0);
        if (budgetH > 0) {
            inner.removeFromTop(kRowGap);
            // The stage list is read label to value; on a wide window that
            // distance would be a screen wide, so the rows keep a readable
            // measure instead of stretching to the panel edge.
            budgetView.setBounds(inner.removeFromTop(budgetH).removeFromLeft(
                juce::jmin(inner.getWidth(), 760)));
            inner.removeFromTop(kRowGap);
        } else {
            budgetView.setBounds({});
            inner.removeFromTop(kRowGap);
        }
        renderLoadLabel.setBounds(inner.removeFromTop(kDetailH));
        endSection(panel);
    }

    // LATENCY TUNING (OPT-IN)
    {
        const int panelTop = startSection(tuningLabel, &tuningBeta);
        constexpr int kActionW = 200;
        const int statusW = juce::jmax(120, innerW - kActionW - theme::ui::kSectionGap);
        const int profileStatusH = WrappedLabel::heightFor(profileStatusLabel.getText(), statusW,
                                                           profileStatusLabel.getFont());
        const int asioStatusH = WrappedLabel::heightFor(asioStatusLabel.getText(), statusW,
                                                        asioStatusLabel.getFont());
        const int profileRowH = juce::jmax(theme::ui::kControlH, profileStatusH);
        const int asioRowH = juce::jmax(theme::ui::kControlH, asioStatusH);
        // Two readable columns, not half the window: splitting the whole panel
        // left a wide empty gutter between the two lists. 420 px holds the
        // longest label ("Low-latency outputs... reopens outputs") on one line.
        constexpr int kToggleW = 420;
        constexpr int kToggleColGap = theme::ui::kSectionGap;
        // Nine opt-in switches read as one list in a narrow window and as rows
        // of two when the panel is wide enough to hold them side by side.
        const bool twoColumns = innerW >= 2 * kToggleW + kToggleColGap;
        constexpr int kToggleCount = 9;
        const int toggleRows = twoColumns ? (kToggleCount + 1) / 2 : kToggleCount;
        const int togglesH = toggleRows * kToggleH + (toggleRows - 1) * kToggleGap;
        const int panelH = pad + togglesH + theme::ui::kSpace3 + theme::ui::kControlH
                         + kRowGap + theme::ui::kControlH + theme::ui::kSpace3
                         + profileRowH + kRowGap + asioRowH + pad;
        const auto panel = juce::Rectangle<int>(0, panelTop, width, panelH);
        auto inner = panel.reduced(pad);

        const std::array<juce::ToggleButton*, kToggleCount> toggles{{
            &lowLatencyInputToggle, &exclusiveToggle, &lowLatencyOutputsToggle,
            &minimalClockFifoToggle, &fullDuplexToggle,
            &slicedRenderToggle, &scrubToggle, &healthReloadToggle,
            &probeCapToggle,
        }};
        const int columnW = twoColumns ? kToggleW : innerW;
        for (int i = 0; i < (int) toggles.size(); ++i) {
            const int column = twoColumns ? i % 2 : 0;
            const int line = twoColumns ? i / 2 : i;
            // Start from the panel's inner edge, not the body origin: the
            // tick boxes were previously flush against the panel border while
            // every other control sat one panel pad inside it.
            toggles[i]->setBounds(inner.getX() + column * (columnW + kToggleColGap),
                                  inner.getY() + line * (kToggleH + kToggleGap),
                                  columnW, kToggleH);
        }
        inner.removeFromTop(togglesH);

        inner.removeFromTop(theme::ui::kSpace3);
        auto probeCapRow = inner.removeFromTop(theme::ui::kControlH);
        probeCapLabel.setBounds(probeCapRow.removeFromLeft(160));
        probeCapChannels.setBounds(probeCapRow.removeFromLeft(200));

        inner.removeFromTop(kRowGap);
        auto healthRow = inner.removeFromTop(theme::ui::kControlH);
        healthSensitivityLabel.setBounds(healthRow.removeFromLeft(160));
        healthSensitivityCombo.setBounds(healthRow.removeFromLeft(200));

        inner.removeFromTop(theme::ui::kSpace3);
        auto profileRow = inner.removeFromTop(profileRowH);
        profileButton.setBounds(profileRow.removeFromLeft(kActionW)
                                    .withSizeKeepingCentre(kActionW, theme::ui::kControlH));
        profileRow.removeFromLeft(theme::ui::kSectionGap);
        profileStatusLabel.setBounds(profileRow.withSizeKeepingCentre(
            profileRow.getWidth(), juce::jmax(1, profileStatusH)));

        inner.removeFromTop(kRowGap);
        auto asioRow = inner.removeFromTop(asioRowH);
        forceAsioButton.setBounds(asioRow.removeFromLeft(kActionW)
                                      .withSizeKeepingCentre(kActionW, theme::ui::kControlH));
        asioRow.removeFromLeft(theme::ui::kSectionGap);
        asioStatusLabel.setBounds(
            asioRow.withSizeKeepingCentre(asioRow.getWidth(), juce::jmax(1, asioStatusH)));
        endSection(panel);
    }

    // APP
    {
        const int panelTop = startSection(appCaption, nullptr);
        const int themeStatusH = themeStatusLabel.getText().isEmpty()
                                     ? 0
                                     : WrappedLabel::heightFor(themeStatusLabel.getText(), innerW,
                                                               themeStatusLabel.getFont());
        const int panelH = pad + 5 * theme::ui::kControlH + 4 * kRowGap
                           + (themeStatusH > 0 ? kRowGap + themeStatusH : 0) + pad;
        const auto panel = juce::Rectangle<int>(0, panelTop, width, panelH);
        auto inner = panel.reduced(pad);
        const int halfW = (innerW - kRowGap) / 2;

        auto row = inner.removeFromTop(theme::ui::kControlH);
        auto leftRow = row.removeFromLeft(halfW);
        row.removeFromLeft(kRowGap);
        rackThumbnailsLabel.setBounds(leftRow.removeFromLeft(theme::ui::kLabelW));
        rackThumbnailFpsCombo.setBounds(leftRow.removeFromLeft(90));
        peakHoldLabel.setBounds(row.removeFromLeft(theme::ui::kLabelW));
        peakHoldCombo.setBounds(row.removeFromLeft(90));
        row.removeFromLeft(kRowGap);
        meterReadoutButton.setBounds(row.removeFromLeft(64));

        inner.removeFromTop(kRowGap);
        auto row2 = inner.removeFromTop(theme::ui::kControlH);
        auto leftRow2 = row2.removeFromLeft(halfW);
        row2.removeFromLeft(kRowGap);
        clearFaultsButton.setBounds(leftRow2.removeFromLeft(220));
        leftRow2.removeFromLeft(kRowGap);
        faultsLabel.setBounds(leftRow2);
        closeToTrayToggle.setBounds(row2.removeFromLeft(280));
        row2.removeFromLeft(kRowGap);
        latencyCompensationToggle.setBounds(row2.removeFromLeft(240));

        inner.removeFromTop(kRowGap);
        auto row3 = inner.removeFromTop(theme::ui::kControlH);
        liveWarmEditorsToggle.setBounds(row3.removeFromLeft(360));

        inner.removeFromTop(kRowGap);
        auto rowRec = inner.removeFromTop(theme::ui::kControlH);
        recordFolderButton.setBounds(rowRec.removeFromLeft(140));
        rowRec.removeFromLeft(kRowGap);
        recordTapCombo.setBounds(rowRec.removeFromRight(110));
        rowRec.removeFromRight(kRowGap);
        recordFormatCombo.setBounds(rowRec.removeFromRight(150));
        rowRec.removeFromRight(kRowGap);
        recordFolderLabel.setBounds(rowRec);

        inner.removeFromTop(kRowGap);
        auto row4 = inner.removeFromTop(theme::ui::kControlH);
        themeLabel.setBounds(row4.removeFromLeft(theme::ui::kLabelW));
        themeCombo.setBounds(row4.removeFromLeft(210));
        row4.removeFromLeft(kRowGap);
        openThemesFolderButton.setBounds(row4.removeFromLeft(96));
        row4.removeFromLeft(kRowGap);
        reloadThemesButton.setBounds(row4.removeFromLeft(70));
        row4.removeFromLeft(kRowGap);
        exportThemeButton.setBounds(row4.removeFromLeft(116));

        if (themeStatusH > 0) {
            inner.removeFromTop(kRowGap);
            themeStatusLabel.setBounds(inner.removeFromTop(themeStatusH));
        } else {
            themeStatusLabel.setBounds({});
        }
        endSection(panel);
    }

    // AUDIO DEVICES
    {
        const int panelTop = startSection(devicesLabel, nullptr);
        const bool hasDevices = !reloadDevices_.empty();
        const int rows = juce::jlimit(0, kMaxDeviceRows, (int) reloadDevices_.size());
        const int listH = rows * kDeviceRowH;
        // The disclosure wraps, so reserve its height at this width.
        const int noteH = WrappedLabel::heightFor(sharedModeNoteText(), innerW,
                                                  theme::ui::captionFont());
        const int lastOpenH = lastOpenLabel.getText().isEmpty()
                                  ? 0
                                  : WrappedLabel::heightFor(lastOpenLabel.getText(), innerW,
                                                            lastOpenLabel.getFont());
        const int panelH = pad + theme::ui::kControlH + (hasDevices ? kRowGap + listH : 0)
                           + kRowGap + theme::ui::kControlH + kRowGap + noteH
                           + (lastOpenH > 0 ? kRowGap + lastOpenH : 0) + pad;
        const auto panel = juce::Rectangle<int>(0, panelTop, width, panelH);
        auto inner = panel.reduced(pad);

        reloadAllButton.setBounds(inner.removeFromTop(theme::ui::kControlH).removeFromLeft(220));

        // The list sizes to its rows; only a long list needs its own scrollbar,
        // which keeps the page's scroll the one the wheel reaches for.
        reloadDevicesViewport.setVisible(hasDevices);
        if (hasDevices) {
            inner.removeFromTop(kRowGap);
            reloadDevicesViewport.setBounds(inner.removeFromTop(listH).removeFromLeft(430));
        } else {
            reloadDevicesViewport.setBounds({});
        }

        inner.removeFromTop(kRowGap);
        autoReloadToggle.setBounds(inner.removeFromTop(theme::ui::kControlH).removeFromLeft(380));
        inner.removeFromTop(kRowGap);
        if (auto* note = body.findChildWithID("sharedModeNote"))
            note->setBounds(inner.removeFromTop(noteH));
        if (lastOpenH > 0) {
            inner.removeFromTop(kRowGap);
            lastOpenLabel.setBounds(inner.removeFromTop(lastOpenH));
        } else {
            lastOpenLabel.setBounds({});
        }
        endSection(panel);
    }

    body.setPanels(std::move(panels));
    body.setSize(width, y);
    return y;
}
