#include "RecordView.h"
#include "DialogOwner.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>

#include "Theme.h"

namespace {

// The scanner speaks std::filesystem; go through wide characters so a
// non-ASCII record folder survives the trip on Windows.
std::filesystem::path toFsPath(const juce::File& file) {
    return std::filesystem::path(
        std::wstring(file.getFullPathName().toWideCharPointer()));
}

juce::File toJuceFile(const std::filesystem::path& path) {
    return juce::File(juce::String(path.wstring().c_str()));
}

juce::String kindPrefix(pluginrack::RecordSourceKind kind) {
    switch (kind) {
        case pluginrack::RecordSourceKind::Bus: return "BUS ";
        case pluginrack::RecordSourceKind::Output: return "OUT ";
        case pluginrack::RecordSourceKind::Channel: break;
    }
    return {};
}

juce::String clockText(double seconds) {
    const auto total = static_cast<int>(juce::jmax(0.0, seconds));
    return juce::String::formatted("%02d:%02d:%02d", total / 3600, (total / 60) % 60, total % 60);
}

juce::String sizeText(std::uint64_t bytes) {
    return juce::String(pluginrack::formatByteSize(bytes));
}

juce::String trackMeta(const pluginrack::RecordedTrack& track) {
    if (!track.info.valid) return track.partial ? "unfinished, header not readable yet" : "unreadable";
    juce::String text = juce::String(track.info.channels) + " ch - "
                        + (track.info.isFloat ? juce::String("32-bit float")
                                              : juce::String(track.info.bitsPerSample) + "-bit")
                        + " - " + juce::String(track.info.sampleRate / 1000.0, 1) + " kHz - "
                        + juce::String(pluginrack::formatTakeLength(track.info.seconds()))
                        + " - " + sizeText(track.sizeBytes);
    if (track.partial) text += " - unfinished";
    return text;
}

juce::String trackCountLabel(int count) {
    return juce::String(count) + (count == 1 ? " track" : " tracks");
}

juce::String trackLabel(const pluginrack::RecordedTrack& track) {
    const std::string& base = track.baseName.empty() ? track.name : track.baseName;
    juce::String label = juce::String::fromUTF8(base.c_str());
    if (track.partCount > 1) {
        label += " - part " + juce::String(track.part) + " of " + juce::String(track.partCount);
    }
    return label;
}

} // namespace

// ---- LevelBar ------------------------------------------------------------

void RecordView::LevelBar::setPeak(float peak) {
    // Instant attack, ~20 dB/s release at 30 Hz; the thin hold line follows the
    // loudest recent peak for about a second.
    const float clamped = juce::jlimit(0.0f, 4.0f, peak);
    shown = juce::jmax(clamped, shown * 0.93f);
    if (clamped >= hold) {
        hold = clamped;
        holdTicks = 30;
    } else if (holdTicks > 0) {
        --holdTicks;
    } else {
        hold *= 0.93f;
    }
    repaint();
}

void RecordView::LevelBar::reset() {
    shown = 0.0f;
    hold = 0.0f;
    holdTicks = 0;
    repaint();
}

void RecordView::LevelBar::paint(juce::Graphics& g) {
    auto bounds = getLocalBounds().toFloat();
    g.setColour(theme::control());
    g.fillRect(bounds);
    const auto position = [&bounds](float linear) {
        const float db = linear > 0.00001f ? juce::Decibels::gainToDecibels(linear) : -100.0f;
        return juce::jlimit(0.0f, 1.0f, (db + 60.0f) / 60.0f) * bounds.getWidth();
    };
    const float w = position(shown);
    const float db = shown > 0.00001f ? juce::Decibels::gainToDecibels(shown) : -100.0f;
    g.setColour(db > -1.0f ? theme::red() : db > -12.0f ? theme::amber() : theme::green());
    g.fillRect(bounds.withWidth(w));
    if (hold > 0.001f) {
        g.setColour(theme::text().withAlpha(0.8f));
        const float x = juce::jmin(position(hold), bounds.getWidth() - 1.0f);
        g.fillRect(x, bounds.getY(), 1.5f, bounds.getHeight());
    }
    g.setColour(theme::border());
    g.drawRect(getLocalBounds(), 1);
}

// ---- TrackRow ------------------------------------------------------------

RecordView::TrackRow::TrackRow(const juce::String& name, const juce::String& detail) {
    nameLabel.setText(name, juce::dontSendNotification);
    nameLabel.setTooltip(name + " - " + detail);
    nameLabel.setFont(theme::ui::itemFont());
    nameLabel.setColour(juce::Label::textColourId, theme::text());
    nameLabel.setJustificationType(juce::Justification::centredLeft);
    addAndMakeVisible(nameLabel);
    addAndMakeVisible(meter);
    for (auto* label : {&timeLabel, &bytesLabel, &dropsLabel}) {
        label->setFont(theme::ui::captionFont());
        label->setColour(juce::Label::textColourId, theme::dim());
        label->setJustificationType(juce::Justification::centredRight);
        addAndMakeVisible(*label);
    }
}

void RecordView::TrackRow::update(const AudioEngine::RecordTrackStatus& status,
                                  double elapsedSeconds, bool recording) {
    if (recording) meter.setPeak(status.peak);
    else meter.reset();
    timeLabel.setText(clockText(elapsedSeconds), juce::dontSendNotification);
    bytesLabel.setText(sizeText(status.bytesWritten), juce::dontSendNotification);
    const bool dropped = status.droppedFrames > 0;
    dropsLabel.setText(status.failed ? juce::String("write error")
                                     : dropped ? juce::String((juce::int64) status.droppedFrames) + " dropped"
                                               : juce::String("0 dropped"),
                       juce::dontSendNotification);
    dropsLabel.setColour(juce::Label::textColourId,
                         status.failed ? theme::red() : (dropped ? theme::amber() : theme::dim()));
}

void RecordView::TrackRow::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kSpace2, 4);
    dropsLabel.setBounds(area.removeFromRight(96));
    bytesLabel.setBounds(area.removeFromRight(80));
    timeLabel.setBounds(area.removeFromRight(72));
    area.removeFromRight(theme::ui::kRowGap);
    const int meterW = juce::jlimit(80, 220, area.getWidth() / 2);
    meter.setBounds(area.removeFromRight(meterW).withSizeKeepingCentre(meterW, 12));
    area.removeFromRight(theme::ui::kRowGap);
    nameLabel.setBounds(area);
}

void RecordView::TrackRow::paint(juce::Graphics& g) {
    g.fillAll(theme::panel());
    g.setColour(theme::border());
    g.drawRect(getLocalBounds(), 1);
}

void RecordView::TrackRow::lookAndFeelChanged() {
    nameLabel.setColour(juce::Label::textColourId, theme::text());
    for (auto* label : {&timeLabel, &bytesLabel})
        label->setColour(juce::Label::textColourId, theme::dim());
    repaint();
}

// ---- TakeRow -------------------------------------------------------------

RecordView::TakeRow::TakeRow(const pluginrack::RecordedTake& take, bool expanded, bool playable,
                             bool busy) {
    const auto when = juce::Time(static_cast<juce::int64>(take.startTime) * 1000);
    nameLabel.setText(take.startTime > 0 ? when.toString(true, true) : juce::String::fromUTF8(take.name.c_str()),
                      juce::dontSendNotification);
    nameLabel.setTooltip(juce::String::fromUTF8(take.name.c_str()));
    nameLabel.setFont(theme::ui::itemFont());
    nameLabel.setColour(juce::Label::textColourId, theme::text());
    nameLabel.setJustificationType(juce::Justification::centredLeft);
    nameLabel.setInterceptsMouseClicks(false, false);
    addAndMakeVisible(nameLabel);

    const int fileCount = static_cast<int>(take.tracks.size());
    const int trackCount = take.trackCount > 0 ? static_cast<int>(take.trackCount) : fileCount;
    juce::String meta = juce::String(pluginrack::formatTakeLength(take.seconds)) + " - "
                        + trackCountLabel(trackCount);
    if (fileCount > trackCount)
        meta += " - " + juce::String(fileCount) + " files";
    meta += " - " + sizeText(take.sizeBytes);
    if (take.partial) meta += " - unfinished";
    metaLabel.setText(meta, juce::dontSendNotification);
    metaLabel.setFont(theme::ui::captionFont());
    metaLabel.setColour(juce::Label::textColourId, take.partial ? theme::amber() : theme::dim());
    metaLabel.setJustificationType(juce::Justification::centredLeft);
    metaLabel.setInterceptsMouseClicks(false, false);
    addAndMakeVisible(metaLabel);

    expandButton.setButtonText(expanded ? "-" : "+");
    expandButton.setTooltip(expanded ? "Hide the channel files" : "Show the channel files");
    expandButton.onClick = [this] { if (onToggleExpand) onToggleExpand(); };
    addAndMakeVisible(expandButton);

    playButton.onClick = [this] { if (onPlay) onPlay(); };
    addAndMakeVisible(playButton);
    patchButton.setTooltip("Open the patch bay to choose which channel plays each file of this take");
    patchButton.onClick = [this] { if (onEditPatch) onEditPatch(); };
    addAndMakeVisible(patchButton);
    renameButton.setTooltip("Rename this take's folder");
    renameButton.onClick = [this] { if (onRename) onRename(); };
    addAndMakeVisible(renameButton);
    openButton.setTooltip("Show this take in the file manager");
    openButton.onClick = [this] { if (onOpenFolder) onOpenFolder(); };
    addAndMakeVisible(openButton);
    deleteButton.setTooltip("Move this take to the Recycle Bin");
    deleteButton.onClick = [this] { if (onDelete) onDelete(); };
    addAndMakeVisible(deleteButton);
    for (auto* button : {&expandButton, &playButton, &renameButton, &openButton, &deleteButton})
        theme::ui::styleButton(*button);
    deleteButton.setColour(juce::TextButton::textColourOffId, theme::red());

    setPlayable(playable);
    const bool canModify = take.verified && !busy;
    renameButton.setEnabled(canModify);
    deleteButton.setEnabled(canModify);
    if (busy) {
        renameButton.setTooltip("This take is still recording");
        deleteButton.setTooltip("This take is still recording");
    } else if (!take.verified) {
        const juce::String tip =
            "Only takes created by PluginRack can be renamed or moved to the Recycle Bin";
        renameButton.setTooltip(tip);
        deleteButton.setTooltip(tip);
    }
}

void RecordView::TakeRow::setPlayable(bool playable) {
    playButton.setEnabled(playable);
    playButton.setTooltip(playable ? juce::String("Play every track of this take")
                                   : juce::String("needs channel playback"));
}

void RecordView::TakeRow::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kSpace3, theme::ui::kRowGap);
    expandButton.setBounds(area.removeFromLeft(24).withSizeKeepingCentre(24, 24));
    area.removeFromLeft(theme::ui::kSpace1);
    deleteButton.setBounds(area.removeFromRight(64));
    area.removeFromRight(theme::ui::kRowGap);
    openButton.setBounds(area.removeFromRight(96));
    area.removeFromRight(theme::ui::kRowGap);
    renameButton.setBounds(area.removeFromRight(64));
    area.removeFromRight(theme::ui::kRowGap);
    playButton.setBounds(area.removeFromRight(52));
    area.removeFromRight(theme::ui::kRowGap);
    patchButton.setBounds(area.removeFromRight(88));
    area.removeFromRight(theme::ui::kSpace3);
    nameLabel.setBounds(area.removeFromTop(area.getHeight() / 2));
    metaLabel.setBounds(area);
}

void RecordView::TakeRow::paint(juce::Graphics& g) {
    g.fillAll(theme::panel());
    g.setColour(theme::border());
    g.drawRect(getLocalBounds(), 1);
}

void RecordView::TakeRow::lookAndFeelChanged() {
    nameLabel.setColour(juce::Label::textColourId, theme::text());
    for (auto* button : {&expandButton, &playButton, &patchButton, &renameButton, &openButton, &deleteButton})
        theme::ui::styleButton(*button);
    deleteButton.setColour(juce::TextButton::textColourOffId, theme::red());
    repaint();
}

// ---- FileRow -------------------------------------------------------------

RecordView::FileRow::FileRow(const pluginrack::RecordedTrack& track, bool playable) {
    nameLabel.setText(trackLabel(track), juce::dontSendNotification);
    nameLabel.setTooltip(toJuceFile(track.file).getFullPathName());
    nameLabel.setFont(theme::ui::bodyFont());
    nameLabel.setColour(juce::Label::textColourId, theme::text());
    nameLabel.setJustificationType(juce::Justification::centredLeft);
    addAndMakeVisible(nameLabel);
    metaLabel.setText(trackMeta(track), juce::dontSendNotification);
    metaLabel.setFont(theme::ui::captionFont());
    metaLabel.setColour(juce::Label::textColourId, theme::dim());
    metaLabel.setJustificationType(juce::Justification::centredLeft);
    addAndMakeVisible(metaLabel);
    playButton.onClick = [this] { if (onPlay) onPlay(); };
    theme::ui::styleButton(playButton);
    addAndMakeVisible(playButton);
    setPlayable(playable && track.info.valid && !track.partial);
}

void RecordView::FileRow::setPlayable(bool playable) {
    playButton.setEnabled(playable);
    playButton.setTooltip(playable ? juce::String("Play this track")
                                   : juce::String("needs channel playback"));
}

void RecordView::FileRow::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kSpace2, 3);
    playButton.setBounds(area.removeFromRight(52));
    area.removeFromRight(theme::ui::kRowGap);
    nameLabel.setBounds(area.removeFromLeft(juce::jmin(220, area.getWidth() / 3)));
    metaLabel.setBounds(area);
}

void RecordView::FileRow::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    g.setColour(theme::border().withAlpha(0.6f));
    g.drawRect(getLocalBounds(), 1);
}

void RecordView::FileRow::lookAndFeelChanged() {
    nameLabel.setColour(juce::Label::textColourId, theme::text());
    metaLabel.setColour(juce::Label::textColourId, theme::dim());
    theme::ui::styleButton(playButton);
    repaint();
}

// ---- ScanThread ----------------------------------------------------------

RecordView::ScanThread::ScanThread(juce::File folderIn,
                                   std::function<void(std::vector<pluginrack::RecordedTake>)> doneIn)
    : juce::Thread("Record folder scan")
    , folder(std::move(folderIn))
    , done(std::move(doneIn)) {
    startThread();
}

RecordView::ScanThread::~ScanThread() {
    cancel.store(true);
    signalThreadShouldExit();
    stopThread(5000);
}

void RecordView::ScanThread::run() {
    std::vector<pluginrack::RecordedTake> result;
    try {
        result = pluginrack::scanRecordings(toFsPath(folder), &cancel);
    } catch (...) {
        // A bad entry must never leave the list stuck on "Scanning...".
    }
    if (!threadShouldExit() && done) done(std::move(result));
}

// ---- RecoverThread -------------------------------------------------------

RecordView::RecoverThread::RecoverThread(
    juce::File folderIn, juce::File activeTakeIn,
    std::function<void(std::vector<pluginrack::RecoveredPart>)> doneIn)
    : juce::Thread("Record part recovery")
    , folder(std::move(folderIn))
    , activeTake(std::move(activeTakeIn))
    , done(std::move(doneIn)) {
    startThread();
}

RecordView::RecoverThread::~RecoverThread() {
    cancel.store(true);
    signalThreadShouldExit();
    stopThread(5000);
}

void RecordView::RecoverThread::run() {
    std::vector<pluginrack::RecoveredPart> result;
    try {
        const std::filesystem::path active =
            activeTake.getFullPathName().isEmpty() ? std::filesystem::path{}
                                                   : toFsPath(activeTake);
        result = pluginrack::recoverInterruptedParts(toFsPath(folder), active, &cancel);
    } catch (...) {
        // The UI must always get its "Recovery failed" summary back.
    }
    if (!threadShouldExit() && done) done(std::move(result));
}

// ---- RecordView ----------------------------------------------------------

RecordView::RecordView(AudioEngine& engine)
    : audioEngine(engine) {
    addAndMakeVisible(header);

    theme::ui::styleButton(recordButton);
    recordButton.setTooltip("Start or stop recording every armed track into one timestamped folder");
    recordButton.onClick = [this] { if (onRecordToggle) onRecordToggle(); };
    addAndMakeVisible(recordButton);
    timeLabel.setFont(theme::ui::numberFont());
    timeLabel.setColour(juce::Label::textColourId, theme::dim());
    timeLabel.setJustificationType(juce::Justification::centredLeft);
    addAndMakeVisible(timeLabel);

    theme::ui::styleButton(patchButton);
    patchButton.setClickingTogglesState(true);
    patchButton.setTooltip("Open the patch bay: choose each strip's file name and which channel plays each file");
    patchButton.onClick = [this] {
        patchView.setVisible(patchButton.getToggleState());
        if (patchButton.getToggleState()) patchView.toFront(false);
    };
    patchView.onClose = [this] {
        patchButton.setToggleState(false, juce::dontSendNotification);
        patchView.setVisible(false);
    };
    addAndMakeVisible(patchButton);
    addChildComponent(patchView);

    for (auto* button : {&transportPlay, &transportStop, &transportLoop}) {
        theme::ui::styleButton(*button);
        addAndMakeVisible(*button);
    }
    transportPlay.setTooltip("Play or pause every recording linked to a channel, sample-aligned");
    transportPlay.onClick = [this] {
        if (audioEngine.isAnyLinkedPlaying()) audioEngine.pauseAllLinked();
        else audioEngine.playAllLinked();
        updateTransport();
    };
    transportStop.setTooltip("Stop and rewind every linked recording");
    transportStop.onClick = [this] {
        audioEngine.stopAllLinked();
        updateTransport();
    };
    transportLoop.setTooltip("Loop every linked recording");
    transportLoop.setClickingTogglesState(true);
    transportLoop.onClick = [this] { audioEngine.setAllLinkedLoop(transportLoop.getToggleState()); };
    transportBar.setTooltip("Position of the linked recordings - click or drag to seek them all together");
    transportBar.onSeek = [this](double fraction) {
        audioEngine.seekAllLinked(fraction * audioEngine.getTransportState().lengthSeconds);
    };
    addAndMakeVisible(transportBar);
    transportInfo.setFont(theme::ui::captionFont());
    transportInfo.setColour(juce::Label::textColourId, theme::dim());
    addAndMakeVisible(transportInfo);

    theme::ui::styleButton(folderButton);
    folderButton.setTooltip("Choose the folder that receives one timestamped folder per take.");
    folderButton.onClick = [this] {
        folderChooser = std::make_unique<juce::FileChooser>(
            "Choose record folder", juce::File(audioEngine.getRecordFolder()));
        folderChooser->launchAsync(
            juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
            [this](const juce::FileChooser& chooser) {
                const auto result = chooser.getResult();
                if (result == juce::File()) return;
                audioEngine.setRecordFolder(result.getFullPathName());
                refreshSettings();
                refreshTakes();
                if (onRecordSettingsChanged) onRecordSettingsChanged();
            });
    };
    addAndMakeVisible(folderButton);
    folderLabel.setFont(theme::ui::bodyFont());
    folderLabel.setColour(juce::Label::textColourId, theme::dim());
    addAndMakeVisible(folderLabel);

    theme::ui::styleCombo(formatCombo);
    formatCombo.addItem("24-bit WAV", 1);
    formatCombo.addItem("32-bit float WAV", 2);
    formatCombo.setScrollWheelEnabled(false);
    formatCombo.onChange = [this] {
        auto format = audioEngine.getRecordFormat();
        format.sample = formatCombo.getSelectedId() == 2 ? pluginrack::WavSampleFormat::Float32
                                                         : pluginrack::WavSampleFormat::Pcm24;
        audioEngine.setRecordFormat(format);
        updateStatus();
        if (onRecordSettingsChanged) onRecordSettingsChanged();
    };
    addAndMakeVisible(formatCombo);
    theme::ui::styleCombo(tapCombo);
    tapCombo.addItem("Pre-fader", 1);
    tapCombo.addItem("Post-fader", 2);
    tapCombo.setTooltip("Where channel tracks are tapped. Outputs always record post-fader; buses cannot be recorded.");
    tapCombo.setScrollWheelEnabled(false);
    tapCombo.onChange = [this] {
        auto format = audioEngine.getRecordFormat();
        format.tap = tapCombo.getSelectedId() == 2 ? pluginrack::RecordTapPoint::PostFader
                                                   : pluginrack::RecordTapPoint::PreFader;
        audioEngine.setRecordFormat(format);
        if (onRecordSettingsChanged) onRecordSettingsChanged();
    };
    addAndMakeVisible(tapCombo);

    trackViewport.setViewedComponent(&trackContent, false);
    trackViewport.setScrollBarsShown(true, false);
    addAndMakeVisible(trackViewport);

    theme::ui::styleButton(refreshButton);
    refreshButton.setTooltip("Rescan the record folder for takes");
    refreshButton.onClick = [this] { refreshTakes(); };
    addAndMakeVisible(refreshButton);
    theme::ui::styleButton(recoverButton);
    recoverButton.onClick = [this] { startRecover(); };
    addAndMakeVisible(recoverButton);
    takesStatusLabel.setFont(theme::ui::captionFont());
    takesStatusLabel.setColour(juce::Label::textColourId, theme::dim());
    takesStatusLabel.setJustificationType(juce::Justification::centredRight);
    addAndMakeVisible(takesStatusLabel);
    takeViewport.setViewedComponent(&takeContent, false);
    takeViewport.setScrollBarsShown(true, false);
    addAndMakeVisible(takeViewport);

    refreshSettings();
    updateStatus();
    updateRecordButton();
}

RecordView::~RecordView() {
    stopTimer();
    // Joins the workers; their pending callAsync holds a SafePointer.
    recoverThread.reset();
    scanThread.reset();
}

void RecordView::setSettingsEditable(bool editable) {
    settingsEditable = editable;
    const bool enabled = editable && !audioEngine.isRecording();
    folderButton.setEnabled(enabled);
    formatCombo.setEnabled(enabled);
    tapCombo.setEnabled(enabled);
}

void RecordView::refreshSettings() {
    const auto folder = audioEngine.getRecordFolder();
    folderLabel.setText(folder.isEmpty() ? juce::String("No folder chosen") : folder,
                        juce::dontSendNotification);
    folderLabel.setTooltip(folder);
    const auto format = audioEngine.getRecordFormat();
    formatCombo.setSelectedId(format.sample == pluginrack::WavSampleFormat::Float32 ? 2 : 1,
                              juce::dontSendNotification);
    tapCombo.setSelectedId(format.tap == pluginrack::RecordTapPoint::PostFader ? 2 : 1,
                           juce::dontSendNotification);
    updateRecoverButton();
}

void RecordView::visibilityChanged() {
    if (isShowing()) {
        refreshSettings();
        rebuildArmChips();
        rebuildTrackRows();
        updateStatus();
        updateRecordButton();
        refreshTakes();
        startTimerHz(30);
    } else {
        stopTimer();
    }
}

void RecordView::lookAndFeelChanged() {
    for (auto* button : {&recordButton, &folderButton, &refreshButton, &recoverButton})
        theme::ui::styleButton(*button);
    theme::ui::styleCombo(formatCombo);
    theme::ui::styleCombo(tapCombo);
    folderLabel.setColour(juce::Label::textColourId, theme::dim());
    takesStatusLabel.setColour(juce::Label::textColourId, theme::dim());
    repaint();
}

// ---- Live updates --------------------------------------------------------

void RecordView::timerCallback() {
    const bool recording = audioEngine.isRecording();
    const bool justStopped = wasRecording && !recording;
    wasRecording = recording;

    // A new take swaps the rows; the first fast tick after Record notices.
    const auto signature = audioEngine.getLastTakeFolder().getFullPathName() + "#"
                           + juce::String(audioEngine.getRecordTrackCount()) + "#"
                           + juce::String(recording ? 1 : 0);
    if (signature != takeSignature) rebuildTrackRows();

    if (recording || justStopped) {
        const double elapsed = audioEngine.getRecordElapsedSeconds();
        for (int i = 0; i < static_cast<int>(trackRows.size()); ++i)
            trackRows[static_cast<std::size_t>(i)]->update(audioEngine.takeRecordTrackStatus(i),
                                                          elapsed, recording);
        timeLabel.setText(clockText(elapsed), juce::dontSendNotification);
    }
    if (justStopped) {
        // The finished take is on disk now: list it.
        updateRecordButton();
        updateStatus();
        refreshTakes();
    }
    updateTransport();
    if (++slowTicks >= 8 || justStopped) {
        slowTicks = 0;
        tickSlow();
    }
}

void RecordView::openPatchBay(const juce::File& takeFolder) {
    patchButton.setToggleState(true, juce::dontSendNotification);
    patchView.showPlayback(takeFolder);
    patchView.setVisible(true);
    patchView.toFront(false);
}

void RecordView::updateTransport() {
    const auto t = audioEngine.getTransportState();
    const bool any = t.linked > 0;
    transportPlay.setButtonText(t.playing ? "Pause" : "Play");
    transportPlay.setEnabled(any);
    transportStop.setEnabled(any);
    transportLoop.setEnabled(any);
    transportLoop.setToggleState(t.loop, juce::dontSendNotification);
    transportBar.setActive(any);
    transportBar.setPosition(t.lengthSeconds > 0.0 ? t.positionSeconds / t.lengthSeconds : 0.0,
                             t.positionSeconds, t.lengthSeconds);
    transportInfo.setText(any ? juce::String(t.linked) + (t.linked == 1 ? " track linked" : " tracks linked")
                              : juce::String("Nothing linked - press Play on a take below"),
                          juce::dontSendNotification);
}

void RecordView::tickSlow() {
    // Arm chips follow the strips' own switches and added/renamed strips.
    auto entries = audioEngine.getRecordArmEntries();
    juce::String signature;
    for (const auto& e : entries)
        signature += juce::String(static_cast<int>(e.kind)) + ":" + juce::String((int) e.id) + ":"
                     + e.name + "\n";
    if (signature != armSignature) {
        rebuildArmChips();
    } else {
        for (std::size_t i = 0; i < entries.size() && i < armChips.size(); ++i)
            armChips[i]->setToggleState(entries[i].armed, juce::dontSendNotification);
    }
    refreshSettings();
    setSettingsEditable(settingsEditable);
    updateRecordButton();
    updateStatus();
    applyPlayability();
    // The record folder can change from Settings: rescan when it does.
    if (audioEngine.getRecordFolder() != scannedFolder) refreshTakes();
}

void RecordView::updateRecordButton() {
    const bool recording = audioEngine.isRecording();
    recordButton.setEnabled(recording || !recovering);
    recordButton.setButtonText(recording ? juce::String::fromUTF8("\xe2\x97\x8f Stop") : "Record");
    recordButton.setColour(juce::TextButton::textColourOffId,
                           recording ? theme::red() : theme::text());
}

void RecordView::updateStatus() {
    if (audioEngine.isRecording()) {
        const auto dropped = audioEngine.getRecordDroppedFrames();
        const bool diskError = audioEngine.getRecordDiskError();
        juce::String text = "Recording " + juce::String(audioEngine.getRecordTrackCount())
                            + (audioEngine.getRecordTrackCount() == 1 ? " track" : " tracks");
        if (diskError) {
            const auto error = audioEngine.getRecordLastError();
            text = "WRITE ERROR - " + text;
            header.setStatus(text, theme::amber(),
                             error.isNotEmpty() ? "Recording error: " + error
                                                : juce::String("A recording file could not be written."));
        } else if (dropped > 0) {
            text += " - " + juce::String((juce::int64) dropped) + " frames dropped";
            header.setStatus(text, theme::amber());
        } else {
            header.setStatus(text, theme::red());
        }
        timeLabel.setColour(juce::Label::textColourId, theme::red());
        return;
    }
    timeLabel.setColour(juce::Label::textColourId, theme::dim());
    if (audioEngine.getRecordDiskError()) {
        const auto error = audioEngine.getRecordLastError();
        header.setStatus(error.isNotEmpty() ? "Last take failed - " + error : "Last take failed",
                         theme::amber(), error);
        return;
    }
    // The count lasts until the next take starts.
    if (audioEngine.getRecordDroppedFrames() > 0) {
        header.setStatus("Last take has gaps - the disk could not keep up", theme::amber(),
                         "What the disk could not take in time is silent in the files.");
        return;
    }
    const auto armed = audioEngine.getArmedTrackSpecs();
    if (armed.empty()) {
        header.setStatus("No tracks armed");
        return;
    }
    const auto perHour = pluginrack::estimateBytesPerHour(
        static_cast<int>(audioEngine.getRecordSampleRate()), audioEngine.getRecordFormat().sample,
        armed);
    header.setStatus(juce::String(static_cast<int>(armed.size())) + " armed, ~"
                     + juce::String(static_cast<double>(perHour) / 1.0e9, 2) + " GB/h");
}

// ---- Track area ----------------------------------------------------------

void RecordView::rebuildArmChips() {
    armChips.clear();
    armEntries = audioEngine.getRecordArmEntries();
    armSignature = {};
    for (const auto& e : armEntries)
        armSignature += juce::String(static_cast<int>(e.kind)) + ":" + juce::String((int) e.id) + ":"
                        + e.name + "\n";
    for (const auto& e : armEntries) {
        auto chip = std::make_unique<juce::TextButton>(kindPrefix(e.kind) + e.name);
        chip->setClickingTogglesState(true);
        chip->setToggleState(e.armed, juce::dontSendNotification);
        chip->setTooltip("Arm " + e.name + " for recording. The track list is fixed when a take "
                         "starts; arming mid-take affects the next take.");
        theme::ui::styleButton(*chip);
        chip->setColour(juce::TextButton::buttonOnColourId, theme::red());
        chip->setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::red()));
        auto* raw = chip.get();
        const auto kind = e.kind;
        const auto id = e.id;
        chip->onClick = [this, raw, kind, id] {
            audioEngine.setRecordArmed(kind, id, raw->getToggleState());
            updateStatus();
        };
        trackContent.addAndMakeVisible(*chip);
        armChips.push_back(std::move(chip));
    }
    layoutTrackArea();
}

void RecordView::rebuildTrackRows() {
    trackRows.clear();
    const bool recording = audioEngine.isRecording();
    takeSignature = audioEngine.getLastTakeFolder().getFullPathName() + "#"
                    + juce::String(audioEngine.getRecordTrackCount()) + "#"
                    + juce::String(recording ? 1 : 0);
    // Rows exist only while a take is recording. A finished take lives in the
    // Recordings list, so strips removed afterwards leave nothing stale here.
    const int count = recording ? audioEngine.getRecordTrackCount() : 0;
    const double elapsed = audioEngine.getRecordElapsedSeconds();
    for (int i = 0; i < count; ++i) {
        const auto status = audioEngine.takeRecordTrackStatus(i);
        const juce::String detail = status.numChannels == 2 ? "stereo" : "mono";
        auto row = std::make_unique<TrackRow>(kindPrefix(status.kind) + status.fileName, detail);
        row->update(status, elapsed, recording);
        trackContent.addAndMakeVisible(*row);
        trackRows.push_back(std::move(row));
    }
    layoutTrackArea();
    repaint();
}

void RecordView::layoutTrackArea() {
    int width = trackViewport.getWidth();
    if (width <= 0) width = getWidth();
    width = juce::jmax(200, width);
    constexpr int chipW = 120;
    int x = 0;
    int y = 0;
    for (auto& chip : armChips) {
        if (x > 0 && x + chipW > width) {
            x = 0;
            y += kChipHeight + theme::ui::kTightGap * 2;
        }
        chip->setBounds(x, y, chipW, kChipHeight);
        x += chipW + theme::ui::kTightGap * 2;
    }
    armChipsHeight = armChips.empty() ? 0 : y + kChipHeight + theme::ui::kRowGap;
    y = armChipsHeight;
    for (auto& row : trackRows) {
        row->setBounds(0, y, width, kTrackRowHeight);
        y += kTrackRowHeight + theme::ui::kTightGap;
    }
    trackContent.setSize(width, juce::jmax(y, trackViewport.getHeight()));
}

// ---- Takes list ----------------------------------------------------------

void RecordView::refreshTakes() {
    startScan();
}

void RecordView::startScan() {
    if (scanRunning) {
        scanQueued = true;
        return;
    }
    const auto folder = audioEngine.getRecordFolder();
    scannedFolder = folder;
    if (folder.isEmpty()) {
        takes.clear();
        rebuildTakeRows();
        takesStatusLabel.setText("Choose a record folder to list takes", juce::dontSendNotification);
        return;
    }
    scanRunning = true;
    takesStatusLabel.setText("Scanning...", juce::dontSendNotification);
    juce::Component::SafePointer<RecordView> safe(this);
    scanThread.reset(); // a finished thread from the previous scan
    scanThread = std::make_unique<ScanThread>(
        juce::File(folder), [safe](std::vector<pluginrack::RecordedTake> result) {
            auto shared = std::make_shared<std::vector<pluginrack::RecordedTake>>(std::move(result));
            juce::MessageManager::callAsync([safe, shared] {
                if (safe != nullptr) safe->onScanFinished(std::move(*shared));
            });
        });
}

void RecordView::onScanFinished(std::vector<pluginrack::RecordedTake> result) {
    scanRunning = false;
    scannedOnce = true;
    takes = std::move(result);
    takesStatusLabel.setText(juce::String(static_cast<int>(takes.size()))
                                 + (takes.size() == 1 ? " take" : " takes"),
                             juce::dontSendNotification);
    rebuildTakeRows();
    if (scanQueued) {
        scanQueued = false;
        startScan();
    }
}

void RecordView::updateRecoverButton() {
    const bool hasFolder = audioEngine.getRecordFolder().isNotEmpty();
    const bool recording = audioEngine.isRecording();
    recoverButton.setEnabled(hasFolder && !recovering && !recording);
    if (recovering)
        recoverButton.setTooltip("Recovering interrupted WAV parts...");
    else if (recording)
        recoverButton.setTooltip("Stop recording before recovering interrupted WAV parts.");
    else
        recoverButton.setTooltip("Create new playable WAV copies from interrupted .wav.part "
                                 "files. Originals are kept and the active take is skipped.");
}

void RecordView::startRecover() {
    if (recovering || audioEngine.isRecording()) return;
    const auto folder = audioEngine.getRecordFolder();
    if (folder.isEmpty()) return;
    recovering = true;
    updateRecoverButton();
    updateRecordButton();
    takesStatusLabel.setText("Recovering unfinished parts...", juce::dontSendNotification);
    juce::Component::SafePointer<RecordView> safe(this);
    recoverThread.reset(); // a finished thread from the previous recovery
    recoverThread = std::make_unique<RecoverThread>(
        juce::File(folder), juce::File(),
        [safe](std::vector<pluginrack::RecoveredPart> result) {
            auto shared =
                std::make_shared<std::vector<pluginrack::RecoveredPart>>(std::move(result));
            juce::MessageManager::callAsync([safe, shared] {
                if (safe != nullptr) safe->onRecoverFinished(std::move(*shared));
            });
        });
}

void RecordView::onRecoverFinished(std::vector<pluginrack::RecoveredPart> parts) {
    recovering = false;
    updateRecoverButton();
    updateRecordButton();
    int recovered = 0;
    juce::StringArray skipped;
    for (const auto& part : parts) {
        if (part.recovered) {
            ++recovered;
        } else {
            juce::String item = toJuceFile(part.source).getFileName();
            if (!part.error.empty())
                item += ": " + juce::String::fromUTF8(part.error.c_str());
            skipped.add(item);
        }
    }
    juce::String message =
        recovered > 0
            ? "Recovered " + juce::String(recovered)
                  + (recovered == 1 ? " interrupted WAV part" : " interrupted WAV parts")
                  + " into new WAV files. The original files were left unchanged."
            : juce::String("No playable copies were recovered from interrupted WAV parts.");
    if (!skipped.isEmpty()) {
        message += "\n\nSkipped " + juce::String(skipped.size())
                   + (skipped.size() == 1 ? " part:" : " parts:");
        const int shown = juce::jmin(4, skipped.size());
        for (int i = 0; i < shown; ++i) message += "\n" + skipped[i];
        if (skipped.size() > shown)
            message += "\n... and " + juce::String(skipped.size() - shown) + " more";
    }
    juce::AlertWindow::showMessageBoxAsync(
        recovered > 0 && skipped.isEmpty() ? juce::MessageBoxIconType::InfoIcon
                                            : juce::MessageBoxIconType::WarningIcon,
        "PluginRack", message);
    refreshTakes();
}

bool RecordView::isTakeBusy(const juce::File& takeFolder) const {
    return audioEngine.isRecording() && audioEngine.getLastTakeFolder() == takeFolder;
}

void RecordView::applyPlayability() {
    const bool playable = static_cast<bool>(onPlayTake) && static_cast<bool>(onPlayTrack);
    if (playable == lastPlayable) return;
    lastPlayable = playable;
    for (auto& row : takeRows) row->setPlayable(static_cast<bool>(onPlayTake));
    for (auto& ref : fileRows) ref.row->setPlayable(static_cast<bool>(onPlayTrack));
}

void RecordView::rebuildTakeRows() {
    const auto scrollPos = takeViewport.getViewPosition();
    takeRows.clear();
    fileRows.clear();
    takeContent.removeAllChildren();
    lastPlayable = static_cast<bool>(onPlayTake) && static_cast<bool>(onPlayTrack);
    for (int i = 0; i < static_cast<int>(takes.size()); ++i) {
        const auto& take = takes[static_cast<std::size_t>(i)];
        const auto folder = toJuceFile(take.folder);
        const bool expanded = expandedTakes.contains(folder.getFullPathName());
        auto row = std::make_unique<TakeRow>(take, expanded, static_cast<bool>(onPlayTake),
                                             isTakeBusy(folder));
        const int fileCount = static_cast<int>(take.tracks.size());
        const int trackCount = take.trackCount > 0 ? static_cast<int>(take.trackCount) : fileCount;
        juce::String summary = juce::String::fromUTF8(take.name.c_str()) + " ("
                               + trackCountLabel(trackCount);
        if (fileCount > trackCount) summary += ", " + juce::String(fileCount) + " files";
        summary += ", " + sizeText(take.sizeBytes) + ")";
        row->onToggleExpand = [this, folder] {
            const auto key = folder.getFullPathName();
            if (expandedTakes.contains(key)) expandedTakes.removeString(key);
            else expandedTakes.add(key);
            // The click came from a row this rebuild destroys: defer it.
            juce::Component::SafePointer<RecordView> safe(this);
            juce::MessageManager::callAsync([safe] {
                if (safe != nullptr) safe->rebuildTakeRows();
            });
        };
        row->onPlay = [this, folder] { if (onPlayTake) onPlayTake(folder); };
        row->onEditPatch = [this, folder] { openPatchBay(folder); };
        row->onRename = [this, folder] { promptRenameTake(folder); };
        row->onOpenFolder = [this, folder] { folder.revealToUser(); };
        row->onDelete = [this, folder, summary] { confirmDeleteTake(folder, summary); };
        takeContent.addAndMakeVisible(*row);
        takeRows.push_back(std::move(row));

        if (!expanded) continue;
        for (const auto& track : take.tracks) {
            FileRowRef ref;
            ref.take = i;
            ref.row = std::make_unique<FileRow>(track, static_cast<bool>(onPlayTrack));
            const auto wav = toJuceFile(track.file);
            ref.row->onPlay = [this, wav] { if (onPlayTrack) onPlayTrack(wav); };
            takeContent.addAndMakeVisible(*ref.row);
            fileRows.push_back(std::move(ref));
        }
    }
    layoutTakeArea();
    takeViewport.setViewPosition(scrollPos);
    repaint();
}

void RecordView::layoutTakeArea() {
    int width = takeViewport.getWidth();
    if (width <= 0) width = getWidth();
    width = juce::jmax(300, width);
    constexpr int indent = 28;
    int y = 0;
    std::size_t fileCursor = 0;
    for (int i = 0; i < static_cast<int>(takeRows.size()); ++i) {
        takeRows[static_cast<std::size_t>(i)]->setBounds(0, y, width, kTakeRowHeight);
        y += kTakeRowHeight;
        while (fileCursor < fileRows.size() && fileRows[fileCursor].take == i) {
            fileRows[fileCursor].row->setBounds(indent, y, juce::jmax(200, width - indent),
                                                kFileRowHeight);
            y += kFileRowHeight;
            ++fileCursor;
        }
        y += theme::ui::kRowGap;
    }
    takeContent.setSize(width, juce::jmax(y, takeViewport.getHeight()));
}

void RecordView::promptRenameTake(const juce::File& takeFolder) {
    if (isTakeBusy(takeFolder) || !pluginrack::verifyTakeFolder(toFsPath(takeFolder))) return;
    auto* w = new juce::AlertWindow("Rename Take",
                                    "New folder name for '" + takeFolder.getFileName() + "'.",
                                    juce::MessageBoxIconType::QuestionIcon);
    w->addTextEditor("name", takeFolder.getFileName(), "New name");
    w->addButton("Rename", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    juce::Component::SafePointer<RecordView> safe(this);
    dialogs::attachToAppWindow(*w);
    w->enterModalState(true, juce::ModalCallbackFunction::create([safe, w, takeFolder](int result) {
        if (result == 1 && safe != nullptr) {
            const auto newName = juce::File::createLegalFileName(
                w->getTextEditorContents("name").trim());
            const auto target = takeFolder.getSiblingFile(newName);
            if (newName.isEmpty() || newName == takeFolder.getFileName()) {
                // Nothing to do.
            } else if (safe->isTakeBusy(takeFolder)) {
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                                       "PluginRack",
                                                       "That take is still recording.");
            } else if (!pluginrack::verifyTakeFolder(toFsPath(takeFolder))) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::WarningIcon, "PluginRack",
                    "This take folder changed or was not created by PluginRack. "
                    "It was not renamed.");
                safe->refreshTakes();
            } else if (target.exists()) {
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                                       "PluginRack",
                                                       "A take or folder named '" + newName
                                                           + "' already exists.");
            } else if (!takeFolder.moveFileTo(target)) {
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                                       "PluginRack",
                                                       "Could not rename the take. A file in it may "
                                                       "be open in another program.");
            } else {
                safe->refreshTakes();
            }
        }
        delete w;
    }), true);
}

void RecordView::confirmDeleteTake(const juce::File& takeFolder, const juce::String& summary) {
    if (isTakeBusy(takeFolder) || !pluginrack::verifyTakeFolder(toFsPath(takeFolder))) return;
    juce::Component::SafePointer<RecordView> safe(this);
    juce::AlertWindow::showOkCancelBox(
        juce::MessageBoxIconType::QuestionIcon, "PluginRack",
        "Move take " + summary + " to the Recycle Bin? You can restore it from there.",
        "Move to Recycle Bin", "Cancel", nullptr,
        juce::ModalCallbackFunction::create([safe, takeFolder](int result) {
            if (result != 1 || safe == nullptr) return;
            if (safe->isTakeBusy(takeFolder)) return;
            if (!pluginrack::verifyTakeFolder(toFsPath(takeFolder))) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::WarningIcon, "PluginRack",
                    "This take folder changed or was not created by PluginRack. "
                    "It was not moved to the Recycle Bin.");
                safe->refreshTakes();
                return;
            }
            // Never a permanent delete: moveToTrash or nothing.
            if (!takeFolder.moveToTrash()) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::WarningIcon, "PluginRack",
                    "Could not move the take to the Recycle Bin. It was not deleted.");
            }
            safe->refreshTakes();
        }));
}

// ---- Layout --------------------------------------------------------------

void RecordView::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
    theme::ui::drawSectionCaption(g, tracksCaptionBounds,
                                  audioEngine.isRecording() ? "Tracks - recording" : "Tracks - arm to record");
    theme::ui::drawSectionCaption(g, takesCaptionBounds, "Recordings");
    g.setColour(theme::dim());
    g.setFont(theme::ui::bodyFont());
    if (trackRows.empty()) {
        auto empty = trackViewport.getBounds().withTrimmedTop(juce::jmax(0, armChipsHeight - trackViewport.getViewPositionY()));
        g.drawFittedText(armChips.empty() ? "No strips yet." : "Arm tracks above, then press Record.",
                         empty.reduced(theme::ui::kSpace2), juce::Justification::centredTop, 2);
    }
    if (takeRows.empty() && !scanRunning && scannedOnce) {
        g.drawFittedText(audioEngine.getRecordFolder().isEmpty()
                             ? "Choose a record folder to list takes."
                             : "No takes in this folder yet.",
                         takeViewport.getBounds().reduced(theme::ui::kSpace3),
                         juce::Justification::centred, 2);
    }
}

void RecordView::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kPagePad);
    header.setBounds(area.removeFromTop(theme::ui::kHeaderH));
    area.removeFromTop(theme::ui::kHeaderGap);

    auto row1 = area.removeFromTop(theme::ui::kControlH);
    recordButton.setBounds(row1.removeFromLeft(110));
    row1.removeFromLeft(theme::ui::kSpace3);
    patchButton.setBounds(row1.removeFromRight(90));
    timeLabel.setBounds(row1);
    area.removeFromTop(theme::ui::kRowGap);
    patchView.setBounds(area);

    auto row2 = area.removeFromTop(theme::ui::kControlH);
    folderButton.setBounds(row2.removeFromLeft(140));
    row2.removeFromLeft(theme::ui::kRowGap);
    tapCombo.setBounds(row2.removeFromRight(110));
    row2.removeFromRight(theme::ui::kRowGap);
    formatCombo.setBounds(row2.removeFromRight(150));
    row2.removeFromRight(theme::ui::kRowGap);
    folderLabel.setBounds(row2);
    area.removeFromTop(theme::ui::kRowGap);

    auto row3 = area.removeFromTop(theme::ui::kControlH);
    transportPlay.setBounds(row3.removeFromLeft(80));
    row3.removeFromLeft(theme::ui::kRowGap);
    transportStop.setBounds(row3.removeFromLeft(70));
    row3.removeFromLeft(theme::ui::kRowGap);
    transportLoop.setBounds(row3.removeFromLeft(70));
    row3.removeFromLeft(theme::ui::kRowGap);
    transportInfo.setBounds(row3.removeFromRight(juce::jmin(240, row3.getWidth() / 3)));
    transportBar.setBounds(row3);
    area.removeFromTop(theme::ui::kSpace3);

    const int tracksH = juce::jmax(140, (area.getHeight() - theme::ui::kSectionGap) * 2 / 5);
    tracksCaptionBounds = area.removeFromTop(theme::ui::kSectionH);
    trackViewport.setBounds(area.removeFromTop(tracksH));
    area.removeFromTop(theme::ui::kSectionGap - theme::ui::kSpace1);

    auto takesCaption = area.removeFromTop(theme::ui::kControlH);
    refreshButton.setBounds(takesCaption.removeFromRight(80));
    takesCaption.removeFromRight(theme::ui::kRowGap);
    recoverButton.setBounds(takesCaption.removeFromRight(140));
    takesCaption.removeFromRight(theme::ui::kRowGap);
    takesStatusLabel.setBounds(takesCaption.removeFromRight(juce::jmin(220, takesCaption.getWidth() / 2)));
    takesCaptionBounds = takesCaption;
    area.removeFromTop(theme::ui::kSpace1);
    takeViewport.setBounds(area);

    layoutTrackArea();
    layoutTakeArea();
}
