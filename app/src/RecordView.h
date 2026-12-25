#pragma once

// It mirrors SavesView / SettingsView.

#include <JuceHeader.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include <pluginrack/RecordingRecovery.h>
#include <pluginrack/RecordingScanner.h>

#include "AudioEngine.h"
#include "PageHeader.h"
#include "PatchView.h"
#include "PlaybackBar.h"

// The Record tab. Top half: the Record button, record folder / format / tap
// settings, per-track arm switches and, for the running (or last) take, one
// row per track with level, elapsed time, bytes written and dropped frames.
// Bottom half: the takes found in the record folder, newest first.
//
// State is never duplicated: arm flags, folder, format and tap point are read
// from and written to the engine, the same values the strips and Settings use.
class RecordView final : public juce::Component, private juce::Timer {
public:
    explicit RecordView(AudioEngine& engine);
    ~RecordView() override;

    // Same action as the toolbar Record button (wired by the host).
    std::function<void()> onRecordToggle;
    // Fired after the folder, format or tap point changed so the host can
    // persist them (the same hook SettingsView uses).
    std::function<void()> onRecordSettingsChanged;
    // Playback hooks for the channel-playback branch. While unset, the Play
    // buttons are disabled with the tooltip "needs channel playback".
    std::function<void(const juce::File& takeFolder)> onPlayTake;
    std::function<void(const juce::File& wav)> onPlayTrack;

    // Re-reads folder, format and tap from the engine into the controls.
    void refreshSettings();
    // Rescans the record folder on a background thread; the list updates when
    // it finishes. Safe to call repeatedly (a running scan is queued once).
    void refreshTakes();
    // The controller window shares the engine but never persists settings.
    void setSettingsEditable(bool editable);
    // True while the background recovery worker is copying interrupted parts.
    bool isRecovering() const noexcept { return recovering; }

    void resized() override;
    void paint(juce::Graphics& g) override;
    void visibilityChanged() override;
    void lookAndFeelChanged() override;

private:
    class LevelBar final : public juce::Component {
    public:
        LevelBar() = default;
        // Feeds one 30 Hz peak reading; the bar falls back smoothly.
        void setPeak(float peak);
        void reset();
        void paint(juce::Graphics& g) override;

    private:
        float shown = 0.0f;
        float hold = 0.0f;
        int holdTicks = 0;
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(LevelBar)
    };

    class TrackRow final : public juce::Component {
    public:
        TrackRow(const juce::String& name, const juce::String& detail);
        void update(const AudioEngine::RecordTrackStatus& status, double elapsedSeconds,
                    bool recording);
        void resized() override;
        void paint(juce::Graphics& g) override;
        void lookAndFeelChanged() override;

    private:
        juce::Label nameLabel;
        LevelBar meter;
        juce::Label timeLabel;
        juce::Label bytesLabel;
        juce::Label dropsLabel;
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(TrackRow)
    };

    class TakeRow final : public juce::Component {
    public:
        TakeRow(const pluginrack::RecordedTake& take, bool expanded, bool playable,
                bool busy);
        void setPlayable(bool playable);
        void resized() override;
        void paint(juce::Graphics& g) override;
        void lookAndFeelChanged() override;

        std::function<void()> onToggleExpand;
        std::function<void()> onPlay;
        std::function<void()> onEditPatch;
        std::function<void()> onRename;
        std::function<void()> onOpenFolder;
        std::function<void()> onDelete;

    private:
        juce::Label nameLabel;
        juce::Label metaLabel;
        juce::TextButton expandButton{"+"};
        juce::TextButton playButton{"Play"};
        juce::TextButton patchButton{"Edit patch"};
        juce::TextButton renameButton{"Rename"};
        juce::TextButton openButton{"Open folder"};
        juce::TextButton deleteButton{"Delete"};
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(TakeRow)
    };

    class FileRow final : public juce::Component {
    public:
        FileRow(const pluginrack::RecordedTrack& track, bool playable);
        void setPlayable(bool playable);
        void resized() override;
        void paint(juce::Graphics& g) override;
        void lookAndFeelChanged() override;

        std::function<void()> onPlay;

    private:
        juce::Label nameLabel;
        juce::Label metaLabel;
        juce::TextButton playButton{"Play"};
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FileRow)
    };

    struct FileRowRef {
        int take = -1;
        std::unique_ptr<FileRow> row;
    };

    // Background folder scan. One at a time; a request that arrives mid-scan
    // sets rescanQueued_ and runs once more when the first one lands.
    class ScanThread final : public juce::Thread {
    public:
        ScanThread(juce::File folder, std::function<void(std::vector<pluginrack::RecordedTake>)> done);
        ~ScanThread() override;
        void run() override;

    private:
        juce::File folder;
        std::function<void(std::vector<pluginrack::RecordedTake>)> done;
        std::atomic<bool> cancel{false};
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ScanThread)
    };

    class RecoverThread final : public juce::Thread {
    public:
        RecoverThread(juce::File folder, juce::File activeTake,
                      std::function<void(std::vector<pluginrack::RecoveredPart>)> done);
        ~RecoverThread() override;
        void run() override;

    private:
        juce::File folder;
        juce::File activeTake;
        std::function<void(std::vector<pluginrack::RecoveredPart>)> done;
        std::atomic<bool> cancel{false};
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(RecoverThread)
    };

    void timerCallback() override;
    void tickSlow();
    void rebuildArmChips();
    void rebuildTrackRows();
    void rebuildTakeRows();
    void layoutTrackArea();
    void layoutTakeArea();
    void updateStatus();
    void updateRecordButton();
    void updateTransport();
    void openPatchBay(const juce::File& takeFolder);
    void startScan();
    void onScanFinished(std::vector<pluginrack::RecordedTake> takes);
    void startRecover();
    void onRecoverFinished(std::vector<pluginrack::RecoveredPart> parts);
    void updateRecoverButton();
    void applyPlayability();
    bool isTakeBusy(const juce::File& takeFolder) const;
    void promptRenameTake(const juce::File& takeFolder);
    void confirmDeleteTake(const juce::File& takeFolder, const juce::String& summary);

    AudioEngine& audioEngine;

    PageHeader header{"Record"};
    juce::TextButton recordButton{"Record"};
    juce::Label timeLabel;
    // Global transport for every recording linked to a channel. One set of
    // controls so the linked tracks start, pause, stop and seek together.
    juce::TextButton transportPlay{"Play"};
    juce::TextButton transportStop{"Stop"};
    juce::TextButton transportLoop{"Loop"};
    PlaybackBar transportBar;
    juce::Label transportInfo;
    // Patch bay overlay: record names and playback targets drawn as cables.
    juce::TextButton patchButton{"Patch"};
    PatchView patchView{audioEngine};
    juce::TextButton folderButton{"Record folder..."};
    juce::Label folderLabel;
    juce::ComboBox formatCombo;
    juce::ComboBox tapCombo;
    std::unique_ptr<juce::FileChooser> folderChooser;

    // Armed-track chips (one toggle per channel, bus and output).
    std::vector<AudioEngine::RecordArmEntry> armEntries;
    std::vector<std::unique_ptr<juce::TextButton>> armChips;
    juce::String armSignature;
    // Rows of the running / last take.
    std::vector<std::unique_ptr<TrackRow>> trackRows;
    juce::String takeSignature;
    juce::Viewport trackViewport;
    juce::Component trackContent;
    int armChipsHeight = 0;
    juce::Rectangle<int> tracksCaptionBounds;
    juce::Rectangle<int> takesCaptionBounds;

    // Takes list.
    juce::TextButton refreshButton{"Refresh"};
    juce::TextButton recoverButton{"Recover unfinished"};
    juce::Label takesStatusLabel;
    juce::Viewport takeViewport;
    juce::Component takeContent;
    std::vector<pluginrack::RecordedTake> takes;
    std::vector<std::unique_ptr<TakeRow>> takeRows;
    std::vector<FileRowRef> fileRows;
    juce::StringArray expandedTakes;
    std::unique_ptr<ScanThread> scanThread;
    std::unique_ptr<RecoverThread> recoverThread;
    bool scanQueued = false;
    bool scanRunning = false;
    bool recovering = false;
    bool scannedOnce = false;
    juce::String scannedFolder;

    bool wasRecording = false;
    bool settingsEditable = true;
    bool lastPlayable = false;
    int slowTicks = 0;

    static constexpr int kTakeRowHeight = 52;
    static constexpr int kFileRowHeight = 30;
    static constexpr int kTrackRowHeight = 30;
    static constexpr int kChipHeight = 24;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(RecordView)
};
