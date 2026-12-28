#include "MainComponent.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "AppLogos.h"
#include "AppPaths.h"
#include "PluginLibrary.h"
#include "SafeMode.h"
#include "SceneBridge.h"

#include <pluginrack/RecordingScanner.h>
#include <pluginrack/SceneCodec.h>
#include <pluginrack/SceneDiff.h>
#include <pluginrack/Support.h>

#include <iostream>

#if JUCE_WINDOWS
 #include <psapi.h>
#endif

namespace {
// The packaging build may add a prerelease display version next to the
// numeric one; both the comparison and the diagnostics report use it.
#ifdef PLUGINRACK_DISPLAY_VERSION
constexpr const char* kAppVersion = PLUGINRACK_DISPLAY_VERSION;
#else
constexpr const char* kAppVersion = PLUGINRACK_VERSION;
#endif

std::filesystem::path toFsPath(const juce::File& file) {
    return std::filesystem::path(std::wstring(file.getFullPathName().toWideCharPointer()));
}

juce::File toJuceFile(const std::filesystem::path& path) {
    return juce::File(juce::String(path.wstring().c_str()));
}

juce::File canonicalTrackFile(const juce::File& wav) {
    return toJuceFile(pluginrack::canonicalTrackFile(toFsPath(wav)));
}

// How often the safety net looks for a change that nothing reported.
constexpr double kFullSceneCheckIntervalMs = 30000.0;

// Cheap change detection: serializes the scene structure without any plugin
// state blobs. Once a second is enough to notice an edit and does not enter
// plugin code, so it cannot cause an audio dropout.
constexpr double kScenePollIntervalMs = 1000.0;

// The toolbar logo: dark and light app icons decoded once and shared by every
// ToolbarComponent. Binary data keeps them inside the exe, so the header never
// depends on a loose file next to it.
juce::Image appLogoImage() {
    static juce::Image darkLogo;
    static juce::Image lightLogo;
    if (darkLogo.isNull()) {
        if (const auto* data = AppLogos::logo_dark_png; data != nullptr) {
            darkLogo = juce::ImageFileFormat::loadFrom(
                data, static_cast<size_t>(AppLogos::logo_dark_pngSize));
        }
    }
    if (lightLogo.isNull()) {
        if (const auto* data = AppLogos::logo_light_png; data != nullptr) {
            lightLogo = juce::ImageFileFormat::loadFrom(
                data, static_cast<size_t>(AppLogos::logo_light_pngSize));
        }
    }
    return theme::isLight() ? lightLogo : darkLogo;
}

struct RemovedTopology {
    int channels = 0;
    int outputs = 0;
    int buses = 0;

    bool any() const { return channels + outputs + buses > 0; }

    juce::String summary() const {
        juce::StringArray parts;
        if (channels > 0)
            parts.add(juce::String(channels) + (channels == 1 ? " channel" : " channels"));
        if (outputs > 0)
            parts.add(juce::String(outputs) + (outputs == 1 ? " output" : " outputs"));
        if (buses > 0) parts.add(juce::String(buses) + (buses == 1 ? " bus" : " buses"));
        return parts.joinIntoString(", ");
    }
};

template <typename Strip>
int countMissingStrips(const std::vector<Strip>& base, const std::vector<Strip>& live) {
    return static_cast<int>(std::count_if(
        base.begin(), base.end(), [&](const Strip& strip) {
            return std::none_of(live.begin(), live.end(),
                                [&](const Strip& candidate) { return candidate.id == strip.id; });
        }));
}

RemovedTopology removedTopology(const pluginrack::Scene& base, const pluginrack::Scene& live) {
    return {countMissingStrips(base.channels, live.channels),
            countMissingStrips(base.outputs, live.outputs),
            countMissingStrips(base.buses, live.buses)};
}

// Make the save's base match the strips that actually exist now. A save that
// keeps deleted strips brings them back on the next load, even though the live
// rig no longer has them.
void mirrorTopology(pluginrack::Scene& base, const pluginrack::Scene& live) {
    const auto eraseMissing = [](auto& strips, const auto& liveStrips) {
        std::erase_if(strips, [&](const auto& strip) {
            return std::none_of(liveStrips.begin(), liveStrips.end(),
                                [&](const auto& candidate) { return candidate.id == strip.id; });
        });
    };
    eraseMissing(base.channels, live.channels);
    eraseMissing(base.outputs, live.outputs);
    eraseMissing(base.buses, live.buses);

    const auto hasChannel = [&](std::uint32_t id) {
        return std::any_of(base.channels.begin(), base.channels.end(),
                           [&](const pluginrack::Channel& channel) { return channel.id == id; });
    };
    const auto hasOutput = [&](std::uint32_t id) {
        return std::any_of(base.outputs.begin(), base.outputs.end(),
                           [&](const pluginrack::Output& output) { return output.id == id; });
    };
    const auto hasBus = [&](std::uint32_t id) {
        return std::any_of(base.buses.begin(), base.buses.end(),
                           [&](const pluginrack::Bus& bus) { return bus.id == id; });
    };

    std::erase_if(base.routes, [&](const pluginrack::Route& route) {
        return !hasChannel(route.channelId) || !hasOutput(route.outputId);
    });
    std::erase_if(base.busSends, [&](const pluginrack::BusSend& send) {
        return !hasChannel(send.channelId) || !hasBus(send.busId);
    });
    std::erase_if(base.busRoutes, [&](const pluginrack::BusRoute& route) {
        return !hasBus(route.busId) || !hasOutput(route.outputId);
    });
    std::erase_if(base.busBusSends, [&](const pluginrack::BusBusSend& send) {
        return !hasBus(send.fromBusId) || !hasBus(send.toBusId);
    });

    const auto resetSideChains = [&](auto& strips) {
        for (auto& strip : strips) {
            for (auto& insert : strip.inserts) {
                const bool missing =
                    (insert.sideChainSource == pluginrack::SideChainSource::Channel &&
                     !hasChannel(insert.sideChainSourceId))
                    || (insert.sideChainSource == pluginrack::SideChainSource::Output &&
                        !hasOutput(insert.sideChainSourceId))
                    || (insert.sideChainSource == pluginrack::SideChainSource::Bus &&
                        !hasBus(insert.sideChainSourceId));
                if (!missing) continue;
                insert.sideChainSource = pluginrack::SideChainSource::None;
                insert.sideChainSourceId = 0;
            }
        }
    };
    resetSideChains(base.channels);
    resetSideChains(base.outputs);
    resetSideChains(base.buses);
}
} // namespace

// Owns the manual update-check fetch: one worker thread with cancellation of
// the open stream and a bounded join. The worker only touches its shared
// state and never the message loop, so destruction or process termination
// cannot post into JUCE shutdown or touch a deleted window.
class UpdateCheck {
public:
    enum class Outcome { Ok, FetchError, TruncatedBody, InvalidResponse, NoStableRelease };

    struct Result {
        Outcome outcome = Outcome::FetchError;
        pluginrack::ReleaseInfo release;
    };

    UpdateCheck() : shared_(std::make_shared<Shared>()) {}
    UpdateCheck(const UpdateCheck&) = delete;
    UpdateCheck& operator=(const UpdateCheck&) = delete;
    ~UpdateCheck() { stop(); }

    bool start() {
        if (thread_.joinable()) return false;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            shared_->stream = nullptr;
            shared_->cancelled = false;
            shared_->done = false;
            shared_->hasResult = false;
            shared_->result = {};
        }
        thread_ = std::thread([shared = shared_] { run(shared); });
        return true;
    }

    // Message thread: takes a finished result and reaps the thread.
    bool takeResult(Result& out) {
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            if (!shared_->hasResult) return false;
            out = shared_->result;
            shared_->hasResult = false;
        }
        if (thread_.joinable()) thread_.join();
        return true;
    }

    void stop() {
        if (!thread_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(shared_->mutex);
            shared_->cancelled = true;
            if (shared_->stream != nullptr) shared_->stream->cancel();
        }
        std::unique_lock<std::mutex> lock(shared_->mutex);
        if (shared_->finished.wait_for(lock, std::chrono::milliseconds(1500),
                                       [this] { return shared_->done; })) {
            lock.unlock();
            thread_.join();
        } else {
            // Bounded join: the worker owns only shared state from here on.
            thread_.detach();
        }
    }

private:
    struct Shared {
        std::mutex mutex;
        std::condition_variable finished;
        juce::WebInputStream* stream = nullptr;
        bool cancelled = false;
        bool done = false;
        bool hasResult = false;
        Result result;
    };

    static void readResponse(juce::WebInputStream& stream, Outcome& outcome,
                             pluginrack::ReleaseInfo& release) {
        if (stream.getStatusCode() != 200) {
            outcome = Outcome::FetchError;
            return;
        }

        constexpr std::size_t kMaxBytes = 512 * 1024;
        std::string body;
        bool readFailed = false;
        char buffer[4096];
        while (body.size() < kMaxBytes) {
            const auto want = static_cast<int>(std::min<std::size_t>(
                sizeof(buffer), kMaxBytes - body.size()));
            const int bytes = stream.read(buffer, want);
            if (bytes < 0) {
                readFailed = true;
                break;
            }
            if (bytes == 0) break;
            body.append(buffer, static_cast<std::size_t>(bytes));
        }
        if (readFailed) {
            outcome = Outcome::FetchError;
            return;
        }

        bool truncated = false;
        if (body.size() >= kMaxBytes) {
            char extra = 0;
            truncated = stream.read(&extra, 1) > 0;
        }
        const auto totalLength = stream.getTotalLength();
        if (!truncated && totalLength >= 0
            && static_cast<std::int64_t>(body.size()) < totalLength) {
            truncated = true;
        }
        if (truncated) {
            outcome = Outcome::TruncatedBody;
            return;
        }

        const auto parsed = pluginrack::parseStableRelease(body);
        release = parsed.release;
        switch (parsed.status) {
            case pluginrack::ReleaseParseStatus::Ok: outcome = Outcome::Ok; break;
            case pluginrack::ReleaseParseStatus::NoStableRelease:
                outcome = Outcome::NoStableRelease;
                break;
            case pluginrack::ReleaseParseStatus::InvalidResponse:
                outcome = Outcome::InvalidResponse;
                break;
        }
    }

    static void run(std::shared_ptr<Shared> shared) {
        Outcome outcome = Outcome::FetchError;
        pluginrack::ReleaseInfo release;
        {
            juce::WebInputStream stream(juce::URL(pluginrack::kReleasesApiUrl), false);
            stream.withConnectionTimeout(5000)
                  .withNumRedirectsToFollow(2)
                  .withExtraHeaders("User-Agent: PluginRack\r\nAccept: application/vnd.github+json");
            bool cancelled = false;
            {
                std::lock_guard<std::mutex> lock(shared->mutex);
                cancelled = shared->cancelled;
            }
            if (!cancelled && stream.connect(nullptr)) {
                bool registered = false;
                {
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    if (!shared->cancelled) {
                        // Publish only once connected, so cancel() never races
                        // the connection handshake.
                        shared->stream = &stream;
                        registered = true;
                    }
                }
                if (registered) {
                    readResponse(stream, outcome, release);
                    std::lock_guard<std::mutex> lock(shared->mutex);
                    shared->stream = nullptr;
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(shared->mutex);
            if (!shared->cancelled) {
                shared->result = {outcome, release};
                shared->hasResult = true;
            }
            shared->done = true;
        }
        shared->finished.notify_all();
    }

    std::shared_ptr<Shared> shared_;
    std::thread thread_;
};

ToolbarComponent::ToolbarComponent() {
    setOpaque(true);
    logoImage = appLogoImage();
    for (auto* b : { &racksButton, &mixerButton, &patchesButton, &ioButton,
                     &savesButton, &recordViewButton, &settingsButton }) {
        b->setClickingTogglesState(true);
        theme::ui::styleButton(*b);
    }
    // Right-clicking the controller's Racks tab toggles racks-only mode
    // (locked = tab filled blue). The tab button ignores right-clicks
    // itself, so this listens in on them.
    racksButton.addMouseListener(this, false);

    racksButton.onClick = [this] { selectView(AppView::Rack); };
    mixerButton.onClick = [this] { selectView(AppView::Mixer); };
    patchesButton.onClick = [this] { selectView(AppView::Patches); };
    ioButton.onClick = [this] { selectView(AppView::IO); };
    savesButton.onClick = [this] { selectView(AppView::Saves); };
    recordViewButton.onClick = [this] { selectView(AppView::Record); };
    settingsButton.onClick = [this] { selectView(AppView::Settings); };

    racksButton.setTooltip("Rack view: plugin chains");
    mixerButton.setTooltip("Mixer view: faders, meters, inline routing");
    patchesButton.setTooltip("Patches view: inputs to outputs map");
    ioButton.setTooltip("I/O view: input and output devices");
    savesButton.setTooltip("Saves view: saved scenes");
    recordViewButton.setTooltip("Record view: armed tracks, live levels and past takes");
    settingsButton.setTooltip("Settings view: buffer, latency tuning, diagnostics");

    snapshotButton.setTooltip("Capture the current mix as a scene in this save");
    snapshotButton.onClick = [this] { if (onSnapshot) onSnapshot(); };

    sceneSelector.setColour(juce::ComboBox::backgroundColourId, theme::control());
    sceneSelector.setColour(juce::ComboBox::textColourId, theme::text());
    sceneSelector.setColour(juce::ComboBox::arrowColourId, theme::dim());
    sceneSelector.setColour(juce::ComboBox::outlineColourId, theme::border());
    sceneSelector.setTextWhenNothingSelected("Scenes");
    sceneSelector.setTooltip("Recall a saved mix; devices and audio settings do not change");
    sceneSelector.setVisible(false);
    sceneSelector.onChange = [this] {
        const int index = sceneSelector.getSelectedItemIndex();
        if (index >= 0 && onSceneSelected) onSceneSelected(index);
    };

    cancelRestoreButton.setTooltip("Stop loading this scene and keep the current mix");
    cancelRestoreButton.onClick = [this] { if (onCancelRestore) onCancelRestore(); };
    theme::ui::styleButton(cancelRestoreButton);
    cancelRestoreButton.setVisible(false);

    latencyLabel.setJustificationType(juce::Justification::centredRight);
    latencyLabel.setFont(theme::ui::captionFont());
    latencyLabel.setColour(juce::Label::textColourId, theme::dim());

    errorButton.setTooltip("Audio errors - click for details");
    errorButton.setVisible(false);
    errorButton.onClick = [this] { if (onErrorClicked) onErrorClicked(); };

    clearSoloButton.setVisible(false);
    clearSoloButton.onClick = [this] { if (onClearSolos) onClearSolos(); };
    theme::ui::styleButton(clearSoloButton);
    clearSoloButton.setColour(juce::TextButton::textColourOffId, theme::amber());

    for (auto* b : { &saveButton, &snapshotButton, &menuButton })
        theme::ui::styleButton(*b);
    theme::ui::styleButton(errorButton);
    errorButton.setColour(juce::TextButton::textColourOffId, theme::red());

    saveButton.onClick = [this] { if (onSave) onSave(); };
    menuButton.onClick = [this] { if (onMenu) onMenu(); };
    controllerButton.setTooltip("Open the tablet-style controller window");
    controllerButton.onClick = [this] { if (onControllerWindow) onControllerWindow(); };

    addAndMakeVisible(racksButton);
    addAndMakeVisible(mixerButton);
    addAndMakeVisible(patchesButton);
    addAndMakeVisible(ioButton);
    addAndMakeVisible(savesButton);
    addAndMakeVisible(recordViewButton);
    addAndMakeVisible(settingsButton);
    addAndMakeVisible(snapshotButton);
    addAndMakeVisible(sceneSelector);
    addAndMakeVisible(cancelRestoreButton);
    addAndMakeVisible(latencyLabel);
    recordButton.setClickingTogglesState(false);
    theme::ui::styleButton(recordButton);
    recordButton.setTooltip("Start or stop recording every armed track into one timestamped folder");
    recordButton.onClick = [this] { if (onRecordToggle) onRecordToggle(); };
    // The Record tab owns the record button; the top bar keeps only the status
    // label. recordButton stays as an unshown member so setRecordState and
    // onRecordToggle are unchanged.
    recordLabel.setJustificationType(juce::Justification::centredRight);
    recordLabel.setFont(theme::ui::captionFont());
    recordLabel.setColour(juce::Label::textColourId, theme::dim());
    addAndMakeVisible(recordLabel);
    addAndMakeVisible(errorButton);
    addChildComponent(clearSoloButton);
    addAndMakeVisible(saveButton);
    addAndMakeVisible(menuButton);
    addAndMakeVisible(controllerButton);

    updateNavToggles();
}

void ToolbarComponent::mouseDown(const juce::MouseEvent& e) {
    // Controller gesture: right-clicking the Racks tab toggles racks-only
    // mode. Main window ignores it.
    if (controllerMode_ && e.mods.isRightButtonDown()
        && (e.eventComponent == &racksButton || e.originalComponent == &racksButton)) {
        if (onRacksOnlyToggled) onRacksOnlyToggled();
    }
}

void ToolbarComponent::selectView(AppView view) {    setView(view);
    if (onViewSelected) onViewSelected(view);
}

void ToolbarComponent::setView(AppView view) {
    currentView = view;
    updateNavToggles();
}

void ToolbarComponent::updateNavToggles() {
    racksButton.setToggleState(currentView == AppView::Rack, juce::dontSendNotification);
    mixerButton.setToggleState(currentView == AppView::Mixer, juce::dontSendNotification);
    patchesButton.setToggleState(currentView == AppView::Patches, juce::dontSendNotification);
    ioButton.setToggleState(currentView == AppView::IO, juce::dontSendNotification);
    savesButton.setToggleState(currentView == AppView::Saves, juce::dontSendNotification);
    recordViewButton.setToggleState(currentView == AppView::Record, juce::dontSendNotification);
    settingsButton.setToggleState(currentView == AppView::Settings, juce::dontSendNotification);
    // A locked tab cannot be picked: Racks is exclusive, so its tab locks
    // while the main window shows it. Mixer, IO and Patches stay pickable.
    patchesButton.setEnabled(true);
    racksButton.setEnabled(!viewLocked_ || lockedView_ != AppView::Rack);
}

void ToolbarComponent::setClockText(const juce::String& text, bool isWarning) {
    if (clockText == text && clockIsWarning == isWarning) return;
    clockText = text;
    clockIsWarning = isWarning;
    clockColour = isWarning ? theme::amber() : theme::dim();
    if (!clockBounds.isEmpty())
        repaint(clockBounds);
    else
        repaint();
}

void ToolbarComponent::setLatencyText(const juce::String& text, juce::Colour colour, const juce::String& tooltip) {
    if (latencyStateInitialised && lastLatencyText == text && lastLatencyColour == colour &&
        lastLatencyTooltip == tooltip) {
        return;
    }
    latencyStateInitialised = true;
    lastLatencyText = text;
    lastLatencyColour = colour;
    lastLatencyTooltip = tooltip;
    latencyLabel.setText(text, juce::dontSendNotification);
    latencyLabel.setColour(juce::Label::textColourId, colour);
    latencyLabel.setTooltip(tooltip);
}

void ToolbarComponent::setRecordState(bool recording, const juce::String& text, bool warning,
                                      const juce::String& tooltip) {
    // Record dot on the button while a take runs.
    recordButton.setButtonText(recording ? juce::String::fromUTF8("\xe2\x97\x8f Stop") : "Record");
    recordButton.setColour(juce::TextButton::textColourOffId,
                           recording ? theme::red() : theme::text());
    recordLabel.setText(text, juce::dontSendNotification);
    recordLabel.setColour(juce::Label::textColourId,
                          warning ? theme::amber() : (recording ? theme::red() : theme::dim()));
    recordLabel.setTooltip(tooltip);
}

void ToolbarComponent::setHasError(bool hasError) {
    if (errorButton.isVisible() == hasError) return;
    errorButton.setVisible(hasError);
    resized();
}

void ToolbarComponent::setSoloCount(int count) {
    if (soloCount_ == count) return;
    const bool visibilityChanged = (soloCount_ > 0) != (count > 0);
    soloCount_ = count;
    clearSoloButton.setTooltip(juce::String(count)
                               + (count == 1 ? " channel is" : " channels are")
                               + " soloed. Click to clear every solo.");
    if (visibilityChanged) {
        clearSoloButton.setVisible(count > 0);
        resized();
    }
}

void ToolbarComponent::setSaveState(const juce::String& saveName, bool dirty) {
    if (saveStateInitialised && lastSaveName == saveName && saveDirty == dirty) return;
    saveStateInitialised = true;
    lastSaveName = saveName;
    saveDirty = dirty;
    saveButton.setButtonText(dirty ? "Save*" : "Save");
    saveButton.setColour(juce::TextButton::textColourOffId,
                         dirty ? theme::amber() : theme::text());
    if (controllerMode_) return;
    const juce::String target = saveName.isNotEmpty() ? "Overwrite save \"" + saveName + "\""
                                                      : "Save this rig under a new name";
    saveButton.setTooltip(target + " - stores the scene. Audio settings use Apply in Settings."
                          + (dirty ? " (unsaved edits)" : ""));
}

void ToolbarComponent::lookAndFeelChanged() {
    logoImage = appLogoImage();
    for (auto* b : { &racksButton, &mixerButton, &patchesButton, &ioButton,
                     &savesButton, &recordViewButton, &settingsButton, &cancelRestoreButton,
                     &saveButton, &snapshotButton, &menuButton, &controllerButton,
                     &errorButton, &clearSoloButton }) {
        theme::ui::styleButton(*b);
    }
    clearSoloButton.setColour(juce::TextButton::textColourOffId, theme::amber());
    errorButton.setColour(juce::TextButton::textColourOffId, theme::red());
    saveButton.setColour(juce::TextButton::textColourOffId,
                         saveDirty ? theme::amber() : theme::text());
    sceneSelector.setColour(juce::ComboBox::backgroundColourId, theme::control());
    sceneSelector.setColour(juce::ComboBox::textColourId, theme::text());
    sceneSelector.setColour(juce::ComboBox::arrowColourId, theme::dim());
    sceneSelector.setColour(juce::ComboBox::outlineColourId, theme::border());
    latencyLabel.setColour(juce::Label::textColourId, theme::dim());
    latencyStateInitialised = false;
    clockColour = clockIsWarning ? theme::amber() : theme::dim();
    repaint();
}

void ToolbarComponent::setSnapshotEnabled(bool enabled) {
    snapshotButton.setEnabled(enabled && !controllerMode_);
    if (controllerMode_) return;
    snapshotButton.setTooltip(enabled
        ? "Capture the current mix as a scene in this save"
        : "Save this session under a name before capturing snapshots");
}

void ToolbarComponent::setControllerMode(bool isController) {
    // Scene writes stay on the main window and a controller never opens a
    // controller of its own. The controller mirrors Racks, Mixer, IO and
    // Patches; the Saves and Settings tabs live on main alone.
    controllerMode_ = isController;
    saveButton.setEnabled(!isController);
    snapshotButton.setEnabled(!isController);
    controllerButton.setVisible(!isController);
    savesButton.setVisible(!isController);
    recordViewButton.setVisible(!isController);
    settingsButton.setVisible(!isController);
    if (isController) {
        saveButton.setTooltip("Scenes save on the main window");
        snapshotButton.setTooltip("Scenes save on the main window");
        resized();
    }
}

void ToolbarComponent::setLockedView(AppView view) {
    viewLocked_ = true;
    lockedView_ = view;
    // Restore the everyday tooltips first: an unlocked tab must not keep
    // the "main window is on this view" note from its last lock. The
    // racks-only lock hint survives: it is the way back out of the mode.
    if (!racksOnlyMode_) racksButton.setTooltip("Rack view: plugin chains");
    mixerButton.setTooltip("Mixer view: faders, meters, inline routing");
    patchesButton.setTooltip("Patches view: inputs to outputs map");
    ioButton.setTooltip("I/O view: input and output devices");
    // Racks is the only exclusive view: it is the only tab a lock can
    // disable. Mixer, IO and Patches render in both windows at once.
    if (view == AppView::Rack)
        racksButton.setTooltip("The main window is on this view");
    updateNavToggles();
}

void ToolbarComponent::setRacksOnlyMode(bool racksOnly) {
    racksOnlyMode_ = racksOnly;
    // The Racks tab stays: filled blue (toggle state) is the lock indicator,
    // and right-clicking it is the way back out.
    for (auto* b : { &mixerButton, &patchesButton, &ioButton })
        b->setVisible(!racksOnly);
    racksButton.setTooltip(racksOnly ? "Racks locked to this controller (right-click to release)"
                                    : "Rack view: plugin chains");
    updateNavToggles();
    resized();
}

void ToolbarComponent::setRacksTabNote(const juce::String& note) {
    racksButton.setTooltip(note);
}

void ToolbarComponent::clearLockedView() {
    viewLocked_ = false;
    racksButton.setTooltip("Rack view: plugin chains");
    updateNavToggles();
}

void ToolbarComponent::setRestoreActive(bool active) {
    if (cancelRestoreButton.isVisible() == active) return;
    cancelRestoreButton.setVisible(active);
    sceneSelector.setEnabled(!active);
    resized();
}

void ToolbarComponent::setScenes(const juce::StringArray& names, int activeIndex) {
    sceneSelector.clear(juce::dontSendNotification);
    sceneSelector.addItemList(names, 1);
    if (activeIndex >= 0 && activeIndex < names.size())
        sceneSelector.setSelectedItemIndex(activeIndex, juce::dontSendNotification);
    const bool show = !names.isEmpty();
    if (sceneSelector.isVisible() != show) {
        sceneSelector.setVisible(show);
        resized();
    }
}

void ToolbarComponent::paint(juce::Graphics& g) {
    g.fillAll(theme::panel());
    g.setColour(theme::border());
    g.drawHorizontalLine(getHeight() - 1, 0.0f, (float)getWidth());

    // App logo left of the wordmark: the mint-on-dark icon at 32 px, centred
    // in the 190 px wordmark lane the layout reserves below.
    if (!logoImage.isNull()) {
        constexpr int kLogoSize = 32;
        const int logoY = (getHeight() - kLogoSize) / 2;
        g.drawImageWithin(logoImage, 8, logoY, kLogoSize, kLogoSize,
                          juce::RectanglePlacement::centred | juce::RectanglePlacement::onlyReduceInSize,
                          false);
    }

    g.setColour(theme::green());
    g.setFont(juce::Font(juce::FontOptions(22.0f, juce::Font::bold)));
    g.drawText("PluginRack", 46, 0, 152, getHeight(), juce::Justification::centredLeft);

    // clock info (single line, clipped - same as the old header paint)
    g.setColour(clockColour);
    g.setFont(theme::ui::captionFont());
    g.drawFittedText(clockText, clockBounds, juce::Justification::centredRight, 1);
}

void ToolbarComponent::resized() {
    auto area = getLocalBounds().reduced(8, 12);
    area.removeFromLeft(190); // painted wordmark space

    const auto placeNav = [&](juce::TextButton& b, int w) {
        if (!b.isVisible()) return;
        b.setBounds(area.removeFromLeft(w));
        area.removeFromLeft(4);
    };
    placeNav(racksButton, 64);
    placeNav(mixerButton, 64);
    placeNav(patchesButton, 76);
    placeNav(ioButton, 48);
    placeNav(savesButton, 64);
    placeNav(recordViewButton, 64);
    placeNav(settingsButton, 64);

    menuButton.setBounds(area.removeFromRight(60));
    area.removeFromRight(8);
    if (controllerButton.isVisible()) {
        controllerButton.setBounds(area.removeFromRight(84));
        area.removeFromRight(8);
    }
    saveButton.setBounds(area.removeFromRight(50));
    area.removeFromRight(8);
    snapshotButton.setBounds(area.removeFromRight(78));
    if (cancelRestoreButton.isVisible()) {
        area.removeFromRight(8);
        cancelRestoreButton.setBounds(area.removeFromRight(64));
    }
    // The warnings come before the scene list: on a narrow window the list can
    // shrink and still work, a clipped warning cannot be read.
    if (errorButton.isVisible()) {
        area.removeFromRight(8);
        errorButton.setBounds(area.removeFromRight(28));
    }
    if (clearSoloButton.isVisible()) {
        area.removeFromRight(8);
        clearSoloButton.setBounds(area.removeFromRight(84));
    }
    if (sceneSelector.isVisible()) {
        area.removeFromRight(8);
        sceneSelector.setBounds(area.removeFromRight(160));
    }
    area.removeFromRight(8);
    latencyLabel.setBounds(area.removeFromRight(128));
    area.removeFromRight(8);
    recordLabel.setBounds(area.removeFromRight(150));
    clockBounds = area;
}

ViewRouter::ViewRouter(AudioEngine& engine, MixerComponent& mixerViewIn)
    : audioEngine(engine)
    , mixerView(mixerViewIn)
    , rackView(audioEngine)
    , patchesView(audioEngine)
    , ioView(audioEngine)
    , savesView([this](const pluginrack::Scene& scene,
                       std::function<void(const juce::String&)> finished) {
          return onRestoreRequested
                     ? onRestoreRequested(scene, std::move(finished))
                     : juce::String("Scene restore is unavailable.");
      },
                [this](const juce::String& name) {
                    if (onSaveLoaded) onSaveLoaded(name);
                },
                [this](const juce::String& oldName, const juce::String& newName) {
                    if (onSaveIdentityChanged) onSaveIdentityChanged(oldName, newName);
                },
                [this](const juce::String& saveName, int sceneIndex,
                       std::function<void(const juce::String&)> finished) {
                    return onRecallSceneRequested
                               ? onRecallSceneRequested(saveName, sceneIndex, std::move(finished))
                               : juce::String("Scene recall is unavailable.");
                },
                [this](const juce::String& saveName, int sceneIndex) {
                    return onDeleteSceneRequested
                               ? onDeleteSceneRequested(saveName, sceneIndex)
                               : juce::String("Snapshot delete is unavailable.");
                },
                [this](const juce::String& saveName, int sceneIndex) {
                    return onSetDefaultSceneRequested
                               ? onSetDefaultSceneRequested(saveName, sceneIndex)
                               : juce::String("Set default is unavailable.");
                },
                [this](const juce::String& saveName, int sceneIndex,
                       const juce::String& newName) {
                    return onRenameSceneRequested
                               ? onRenameSceneRequested(saveName, sceneIndex, newName)
                               : juce::String("Snapshot rename is unavailable.");
                },
                [this](const juce::String& saveName, int sceneIndex) {
                    return onDuplicateSceneRequested
                               ? onDuplicateSceneRequested(saveName, sceneIndex)
                               : juce::String("Snapshot duplicate is unavailable.");
                },
                [this](const juce::String& saveName, int sceneIndex, int delta) {
                    return onMoveSceneRequested
                               ? onMoveSceneRequested(saveName, sceneIndex, delta)
                               : juce::String("Snapshot move is unavailable.");
                })
    , settingsView(audioEngine)
    , recordView(audioEngine) {
    rackView.onJumpToMixer = [this] { setView(AppView::Mixer); };
    rackView.onStructureChanged = [this] {
        if (onStructureChanged) onStructureChanged();
    };
    // Output/Sub strips erase inserts the rack may have docked, and they
    // cannot reach the rack directly. The InsertHost remove button fires
    // this release-only hook synchronously before the engine frees the
    // processor; a full refreshViews here would re-dock the doomed insert
    // before the erase, so this releases without rebuilding.
    pluginRemovingHook() = [this] { releaseDockedEditor(); };
    ioView.onStructureChanged = [this] {
        // Strips added, removed or renamed on the I/O page change every view.
        if (onStructureChanged) onStructureChanged();
    };
    ioView.onStripStructureChanged = [this] {
        // The active I/O board already inserted, removed or reordered its strip
        // in place; mark every other view dirty so it rebuilds on next visit.
        releaseOrphanedEditor();
        markOtherViewsDirty(AppView::IO);
        // Peer boards before the narrow fan-out: same use-after-free hazard
        // as the mixer path if a channel was removed.
        mirrorPeerStructure();
        mirrorToPeer();
    };
    ioView.onInsertsChanged = [this] {
        // The I/O strip already refreshed its own chain; mark mirrored views
        // dirty without rebuilding the active I/O board.
        releaseOrphanedEditor();
        markOtherViewsDirty(AppView::IO);
        mirrorToPeer();
    };
    ioView.onSelectionChanged = [this](int id, bool isOutput) {
        rackView.setSelectedChannel(id, isOutput);
        if (onSelectionMirrored) onSelectionMirrored(id, isOutput);
    };
    // A VST double-click on either strip board jumps to the rack and docks
    // that insert's editor: the selection resets insert focus, so the insert
    // opens after the view switch. The host can redirect the jump (racks-only
    // mode lands it on the controller's rack instead).
    const auto openInsertInRack = [this](std::uint32_t insertId, int id, bool isOutput) {
        if (onRackJumpRequested && onRackJumpRequested(id, isOutput, insertId)) return;
        rackView.setSelectedChannel(id, isOutput);
        setView(AppView::Rack);
        rackView.openInsertEditor(insertId);
    };
    ioView.onInsertEditorRequested = openInsertInRack;
    ioView.onDoubleClicked = [this](int id, bool isOutput) {
        if (onRackJumpRequested && onRackJumpRequested(id, isOutput, 0)) return;
        rackView.setSelectedChannel(id, isOutput);
        setView(AppView::Rack);
    };
    mixerView.onSelectionChanged = [this](int id, bool isOutput) {
        rackView.setSelectedChannel(id, isOutput);
        if (onSelectionMirrored) onSelectionMirrored(id, isOutput);
    };
    mixerView.onDoubleClicked = [this](int id, bool isOutput) {
        // Channels and outputs both open on their rack page (redirectable
        // like the dock jump above).
        if (onRackJumpRequested && onRackJumpRequested(id, isOutput, 0)) return;
        rackView.setSelectedChannel(id, isOutput);
        setView(AppView::Rack);
    };
    mixerView.onInsertEditorRequested = openInsertInRack;
    addAndMakeVisible(mixerView);
    addAndMakeVisible(rackView);
    addAndMakeVisible(patchesView);
    addAndMakeVisible(ioView);
    addAndMakeVisible(savesView);
    addAndMakeVisible(settingsView);
    addAndMakeVisible(recordView);
    setView(AppView::Rack);
}

void ViewRouter::markOtherViewsDirty(AppView activeView) noexcept {
    if (activeView != AppView::Rack) markViewDirty(AppView::Rack);
    if (activeView != AppView::Mixer) {
        markViewDirty(AppView::Mixer);
        mixerView.clearStrips();
    }
    if (activeView != AppView::Patches) markViewDirty(AppView::Patches);
    if (activeView != AppView::IO) {
        markViewDirty(AppView::IO);
        ioView.markDirtyAndClearHidden();
    }
    if (activeView != AppView::Settings) markViewDirty(AppView::Settings);
}

void ViewRouter::releaseSceneSwapEditors() {
    rackView.releaseEditorsNow();
    rackView.closeBuiltInWindows();
    mixerView.closeAllEqWindows();
    ioView.closeAllEffectWindows();
}

void ViewRouter::releaseStrip(std::uint32_t id, bool isChannel) {
    rackView.releaseStrip(id, isChannel);
    mixerView.dropStrip(id, isChannel);
    ioView.dropStrip(id, isChannel);
}

void ViewRouter::setView(AppView view) {
    const AppView oldView = currentView;
    currentView = view;
    if (view == AppView::Rack && isViewDirty(AppView::Rack)) {
        rackView.rebuild();
        clearViewDirty(AppView::Rack);
    }
    if (view == AppView::Mixer && isViewDirty(AppView::Mixer)) {
        mixerView.rebuild();
        clearViewDirty(AppView::Mixer);
    }
    if (view == AppView::Patches && isViewDirty(AppView::Patches)) {
        patchesView.rebuild();
        clearViewDirty(AppView::Patches);
    }
    if (view == AppView::IO && isViewDirty(AppView::IO)) {
        ioView.rebuild();
        clearViewDirty(AppView::IO);
    }
    if (view == AppView::Saves && isViewDirty(AppView::Saves)) {
        savesView.rebuild();
        clearViewDirty(AppView::Saves);
    }
    if (view == AppView::Settings) {
        settingsView.refresh();
        clearViewDirty(AppView::Settings);
    }
    mixerView.setVisible(view == AppView::Mixer);
    rackView.setVisible(view == AppView::Rack);
    patchesView.setVisible(view == AppView::Patches);
    ioView.setVisible(view == AppView::IO);
    savesView.setVisible(view == AppView::Saves);
    settingsView.setVisible(view == AppView::Settings);
    recordView.setVisible(view == AppView::Record);
    applyWarningsToCurrentView();

    // Every path that changes view must reach the toolbar, not just toolbar
    // clicks: double-clicking a strip jumps to the rack from inside a view,
    // and a stale toggle leaves the old tab lit. Guarded because the router
    // sets its initial view before the host wires this up. Carries the
    // previous view so the host can swap sides on a conflict.
    if (onViewChanged) onViewChanged(view, oldView);
}

void ViewRouter::refreshViews() {
    // Only orphaned editors are released here: with the insert still in the
    // engine, rackView.rebuild() reuses the live editor instead of destroying
    // and re-creating a plugin UI (some plugins hang on that teardown).
    releaseOrphanedEditor();
    // Strips re-derive their identity colour and device state without being
    // rebuilt, so a rename made anywhere (rack, mixer, scene load) reaches the
    // fader instead of leaving it in its construction-time colour. Skip when
    // Mixer is already dirty and waiting for a full rebuild on its next visit.
    if (!isViewDirty(AppView::Mixer)) {
        mixerView.refreshStrips();
    }

    markViewDirty(AppView::Rack);
    markViewDirty(AppView::Patches);
    markViewDirty(AppView::IO);
    markViewDirty(AppView::Settings);

    if (currentView != AppView::IO) {
        ioView.markDirtyAndClearHidden();
    }

    switch (currentView) {
        case AppView::Rack:
            rackView.rebuild();
            clearViewDirty(AppView::Rack);
            break;
        case AppView::Patches:
            patchesView.rebuild();
            clearViewDirty(AppView::Patches);
            break;
        case AppView::IO:
            ioView.rebuild();
            clearViewDirty(AppView::IO);
            break;
        case AppView::Settings:
            settingsView.refresh();
            clearViewDirty(AppView::Settings);
            break;
        case AppView::Mixer:
        case AppView::Saves:
        case AppView::Record:
            break;
    }
    applyWarningsToCurrentView();
}

void ViewRouter::syncStripBoards() {
    if (currentView == AppView::Mixer) {
        mixerView.rebuild();
        clearMixerDirty();
    } else {
        mixerView.clearStrips();
        markMixerDirty();
    }
    if (currentView == AppView::IO) {
        ioView.rebuild();
        clearViewDirty(AppView::IO);
    } else {
        ioView.markDirtyAndClearHidden();
    }
    applyWarningsToCurrentView();
}

void ViewRouter::refreshSavesView() {
    markViewDirty(AppView::Saves);
    if (currentView == AppView::Saves) {
        savesView.rebuild();
        clearViewDirty(AppView::Saves);
    }
}

void ViewRouter::refreshDeviceStrips() {
    if (!isViewDirty(AppView::Mixer)) mixerView.refreshStrips();
    if (currentView == AppView::IO && !isViewDirty(AppView::IO)) ioView.refreshDeviceStrips();
}

bool ViewRouter::showsWarnings() const noexcept {
    return currentView == AppView::Mixer || currentView == AppView::IO
           || currentView == AppView::Patches;
}

void ViewRouter::applyWarningsToCurrentView() {
    if (currentView == AppView::Mixer) mixerView.refreshWarnings(cachedWarnings_);
    else if (currentView == AppView::Patches) patchesView.refreshWarnings(cachedWarnings_);
    else if (currentView == AppView::IO) ioView.refreshWarnings(cachedWarnings_);
}

void ViewRouter::applyWarnings(const pluginrack::SafetyWarnings& warnings) {
    if (warnings.clipping == cachedWarnings_.clipping
        && warnings.feedback == cachedWarnings_.feedback) {
        return;
    }
    cachedWarnings_ = warnings;
    applyWarningsToCurrentView();
}

void ViewRouter::resized() {
    mixerView.setBounds(getLocalBounds());
    rackView.setBounds(getLocalBounds());
    patchesView.setBounds(getLocalBounds());
    ioView.setBounds(getLocalBounds());
    savesView.setBounds(getLocalBounds());
    settingsView.setBounds(getLocalBounds());
    recordView.setBounds(getLocalBounds());
}

MainComponent::MainComponent() : MainComponent(nullptr, false) {}

MainComponent::~MainComponent() {
    if (updateCheck_ != nullptr) updateCheck_->stop();
}

MainComponent::MainComponent(AudioEngine* shared, bool controller)
    : ownedEngine(shared != nullptr ? nullptr : std::make_unique<AudioEngine>())
    , audioEngine(shared != nullptr ? *shared : *ownedEngine)
    , mixer(audioEngine)
    , router(audioEngine, mixer)
    , isController_(controller) {
    setOpaque(true);
    const auto args = juce::JUCEApplication::getCommandLineParameterArray();
    bool safeModeSwitch = false;
    for (int i = 0; i < args.size() && !safeModeSwitch; ++i)
        safeModeSwitch = safeMode::isStartupSwitchToken(args[i].toRawUTF8());
    if (safeModeSwitch && !safeMode::isEnabled()) {
        safeMode::setEnabledForSession(true);
        juce::Logger::writeToLog(juce::String("safe mode: ") + safeMode::kStatusText);
    }
    recoveryPhase_ = safeMode::initialRecoveryPhase(safeMode::isEnabled());
    // Render-fault containment is the default: an insert whose audio callback
    // faults or wedges in its child plays dry instead of ending the session.
    // Loading, editors and state capture still run in-process, but an external
    // side-chain no longer keeps a slot in-process: the child carries the key
    // with the block. --in-process-dsp keeps the old whole-app rendering for comparison.
    const bool inProcessDsp = args.contains("--in-process-dsp");
    audioEngine.setChildProcessDsp(!inProcessDsp);
    juce::Logger::writeToLog(inProcessDsp
                                 ? "plugin: in-process DSP requested via --in-process-dsp: plugin DSP and editors run in the app process, so a plugin fault can end the session"
                                 : "plugin: child DSP enabled (default)");
    if (args.contains("--staged-recall")) {
        audioEngine.setStagedRecall(true);
        juce::Logger::writeToLog("scene: per-strip recall enabled via --staged-recall (debug)");
    }
    // --recall-probe "<save>" <sceneIndex>: measure one recall headlessly.
    const int probeIndex = args.indexOf("--recall-probe");
    headlessProbe_ = probeIndex >= 0;
    if (probeIndex >= 0 && probeIndex + 2 < args.size()) {
        recallProbeSave_ = args[probeIndex + 1];
        recallProbeScene_ = args[probeIndex + 2].getIntValue();
        recallProbePending_ = recallProbeScene_ >= 0;
    }
    addAndMakeVisible(toolbar);
    addAndMakeVisible(router);

    toolbar.setView(AppView::Rack);
    toolbar.onViewSelected = [this](AppView view) { selectView(view); };
    router.onViewChanged = [this](AppView view, AppView oldView) {
        toolbar.setView(view);
        if (peer_ == nullptr) return;
        // View exclusivity: Racks renders in one window at a time, so the
        // controller yields it whenever the main window takes it. Toolbar
        // tabs enforce it up front (Racks tab disabled, and selectView
        // bumps a programmatic pick). Mixer, IO and Patches render in both.
        if (!isController_) {
            peer_->toolbar.setLockedView(view);
            if (racksConflict(peer_->router.getView(), view))
                peer_->selectView(controllerRackFallback());
            return;
        }
        // The controller dock-jumped onto the main window's Racks (the
        // locked tab can't pick it): swap instead of sharing — the main
        // window takes the view the controller just left, so the requested
        // editor still opens. Shared views need no swap.
        if (view == AppView::Rack && peer_->router.getView() == view) {
            const auto mainTarget = oldView != view ? oldView : controllerRackFallback();
            peer_->selectView(mainTarget);
        }
    };
    router.onStructureChanged = [this] { refreshViews(); };
    router.onRestoreRequested = [this](const pluginrack::Scene& scene,
                                       std::function<void(const juce::String&)> finished) {
        // Full save loads reopen devices and replace the rig's identity: the
        // controller recalls scenes instead (mix-only, no device changes).
        if (!second_window::canLoadSaveFrom(!isController_))
            return juce::String("Saves load on the main window.");
        if (!namedSaveDirty_) return applySceneAsync(scene, true, std::move(finished));

        // Opening another save replaces the rig. The autosave keeps the current
        // mix for crash recovery, but unsaved work in the named save would be
        // gone with no warning.
        juce::Component::SafePointer<MainComponent> safe(this);
        auto target = std::make_shared<pluginrack::Scene>(scene);
        auto done = std::make_shared<std::function<void(const juce::String&)>>(std::move(finished));
        juce::AlertWindow::showOkCancelBox(
            juce::MessageBoxIconType::WarningIcon, "Unsaved changes",
            "This save has changes that are not stored yet. Opening another save will replace "
            "the live rig and discard them. Continue?",
            "Discard and load", "Cancel", nullptr,
            juce::ModalCallbackFunction::create(
                [safe, target, done](int confirmed) mutable {
                    if (confirmed != 1) {
                        if (*done) (*done)(SceneBridge::kLoadCancelled);
                        return;
                    }
                    if (safe == nullptr) return;
                    auto callback = *done;
                    const auto error =
                        safe->applySceneAsync(*target, true, std::move(callback));
                    if (error.isNotEmpty()) safe->reportNotStarted(error, *done);
                }));
        return juce::String();
    };
    router.onRecallSceneRequested = [this](const juce::String& saveName, int sceneIndex,
                                           std::function<void(const juce::String&)> finished) {
        return recallSavedScene(saveName, sceneIndex, std::move(finished));
    };
    router.onDeleteSceneRequested = [this](const juce::String& saveName, int sceneIndex) {
        return deleteSceneFromSave(saveName, sceneIndex);
    };
    router.onSetDefaultSceneRequested = [this](const juce::String& saveName, int sceneIndex) {
        return setDefaultSceneFromSave(saveName, sceneIndex);
    };
    router.onRenameSceneRequested = [this](const juce::String& saveName, int sceneIndex,
                                           const juce::String& newName) {
        return renameSceneInSave(saveName, sceneIndex, newName);
    };
    router.onDuplicateSceneRequested = [this](const juce::String& saveName, int sceneIndex) {
        return duplicateSceneInSave(saveName, sceneIndex);
    };
    router.onMoveSceneRequested = [this](const juce::String& saveName, int sceneIndex, int delta) {
        return moveSceneInSave(saveName, sceneIndex, delta);
    };
    router.onSaveLoaded = [this](const juce::String& name) {
        activeSaveName_ = name;
        namedSaveDirty_ = false;
        // The autosave row has no save name; its file is the last session.
        if (name.isNotEmpty()) adoptDocumentForName(name);
        else adoptLastDocument();
    };
    router.onSaveIdentityChanged = [this](const juce::String& oldName,
                                          const juce::String& newName) {
        if (!activeSaveName_.equalsIgnoreCase(oldName)) return;
        activeSaveName_ = newName;
        if (newName.isEmpty()) {
            // Deleting the loaded save makes this session untitled: it is the
            // autosave's Default until the next write names it again.
            scenes_.clear();
            scenes_.push_back(pluginrack::captureSceneMix(audioEngine.makeScene(), "Default"));
            activeScene_ = 0;
            namedSaveDirty_ = true;
        }
        // last.json still names the old save as the one it came from.
        autosaveSchedule_.hurry(juce::Time::getMillisecondCounterHiRes());
        refreshSceneSelector();
    };
    toolbar.onSave = [this] {
        // Stay where the user is: the name prompt prefilled with the active
        // save overwrites it unchanged, or saves under a new name when edited.
        saveScenePrompt(activeSaveName_);
    };
    toolbar.onMenu = [this] { showMenu(); };
    toolbar.onRecordToggle = [this] {
        if (audioEngine.isRecording()) {
            if (!audioEngine.stopRecording()) {
                const auto error = audioEngine.getRecordLastError();
                showError(error.isNotEmpty()
                              ? "Recording failed: " + error
                              : "A recording file could not be finalized. Check free disk space.");
            }
            return;
        }
        if (router.getRecordView().isRecovering()) {
            showError("Wait for WAV recovery to finish before recording.");
            return;
        }
        const auto started = audioEngine.startRecording();
        if (!started.ok) showError(started.error);
    };
    // The Record tab starts and stops takes through the same handler as the
    // toolbar button, so there is one code path for a take.
    router.getRecordView().onRecordToggle = [this] {
        if (toolbar.onRecordToggle) toolbar.onRecordToggle();
    };
    // Record tab Play buttons: link a recorded track to the channel it was
    // recorded from (matched by the sanitised channel name, ignoring the _2,
    // _3 suffix added to duplicates), then start every linked channel together.
    // Linking replaces that channel's input source until it is changed in the
    // channel's device menu.
    using Track = std::pair<std::uint32_t, juce::File>;
    const auto findTrack = [this](const juce::File& wav) -> std::optional<Track> {
        const juce::File trackFile = canonicalTrackFile(wav);
        const auto stem = trackFile.getFileNameWithoutExtension().toLowerCase();
        // A channel matches by the file name it records under (its patch name,
        // or the strip name) and by its strip name, for takes made before the
        // patch name was set. The patch bay (Record tab) links files explicitly.
        const auto matches = [&stem](const juce::String& text) {
            if (text.isEmpty()) return false;
            const auto base = juce::String(pluginrack::sanitizeTrackName(text.toStdString())).toLowerCase();
            return stem == base || (stem.startsWith(base + "_") && stem.substring(base.length() + 1).containsOnly("0123456789"));
        };
        // Exact names first. A "_2" suffix means the second strip recording
        // under that name, so two strips called alike each get their own file.
        const auto baseOf = [](const juce::String& text) {
            return juce::String(pluginrack::sanitizeTrackName(text.toStdString())).toLowerCase();
        };
        for (const auto& channel : audioEngine.getChannels()) {
            const auto& own = channel->recordName.isNotEmpty() ? channel->recordName : channel->name;
            if (baseOf(own) == stem) return Track{channel->id, trackFile};
        }
        const auto suffix = stem.fromLastOccurrenceOf("_", false, false);
        if (stem.containsChar('_') && suffix.isNotEmpty() && suffix.containsOnly("0123456789")) {
            const auto base = stem.upToLastOccurrenceOf("_", false, false);
            std::vector<std::uint32_t> named;
            for (const auto& channel : audioEngine.getChannels()) {
                const auto& own = channel->recordName.isNotEmpty() ? channel->recordName : channel->name;
                if (baseOf(own) == base) named.push_back(channel->id);
            }
            if (!named.empty()) {
                const auto index = juce::jlimit(0, static_cast<int>(named.size()) - 1,
                                                suffix.getIntValue() - 1);
                return Track{named[static_cast<std::size_t>(index)], trackFile};
            }
        }
        // Takes made before a patch name was set carry the strip name.
        for (const auto& channel : audioEngine.getChannels())
            if (matches(channel->name)) return Track{channel->id, trackFile};
        return std::nullopt;
    };
    const auto playTracks = [this](const std::vector<Track>& tracks, const char* noMatch) {
        const auto result = audioEngine.linkPlayTracks(tracks);
        for (const auto& error : result.errors) showError(error);
        if (result.linked == 0) showError(noMatch);
        else audioEngine.playAllLinked();
    };
    router.getRecordView().onPlayTake = [findTrack, playTracks](const juce::File& folder) {
        std::vector<Track> tracks;
        juce::StringArray seen;
        for (const auto& wav : folder.findChildFiles(juce::File::findFiles, false, "*.wav")) {
            const auto trackFile = canonicalTrackFile(wav);
            if (seen.contains(trackFile.getFullPathName())) continue;
            seen.add(trackFile.getFullPathName());
            if (const auto track = findTrack(trackFile)) tracks.push_back(*track);
        }
        playTracks(tracks, "No channel in this scene matches the tracks in that take.");
    };
    router.getRecordView().onPlayTrack = [findTrack, playTracks](const juce::File& wav) {
        std::vector<Track> tracks;
        if (const auto track = findTrack(wav)) tracks.push_back(*track);
        playTracks(tracks, "No channel in this scene matches that track.");
    };
    toolbar.onSnapshot = [this] { captureSnapshot(); };
    toolbar.onControllerWindow = [this] {
        if (onOpenSecondWindow) onOpenSecondWindow();
    };
    if (isController_) {
        // Scene writes stay on the main window: the toolbar buttons refuse
        // and every write path below returns the same message unread.
        toolbar.setControllerMode(true);
        toolbar.onSave = [this] { showError("Scenes save on the main window."); };
        toolbar.onSnapshot = [this] { showError("Scenes save on the main window."); };
        // Save-level mutations (rename/delete/default save) write files
        // directly from the Saves view, bypassing the guarded host paths.
        router.getSavesView().setSaveMutationsAllowed(false);
        // Right-click pin: the controller rack can lock onto one channel so
        // the main window's picks stop retargeting it.
        router.getRackView().setPinEnabled(true);
        // Racks-only toggle: the controller keeps Racks alone and the main
        // window leaves it; main-side dock jumps open on this side instead.
        toolbar.onRacksOnlyToggled = [this] {
            setControllerRacksOnly(!controllerRacksOnly_);
        };
    } else {
        // The tablet follows the main session: a channel picked in the main
        // Mixer or I/O view opens on the controller's rack, so the insert
        // editor is one tap away. The controller's own picks stay local.
        router.onSelectionMirrored = [this](int id, bool isOutput) {
            // A pinned controller rack stays put: the lock beats follow.
            if (second_window::shouldFollowMirroredPick(
                    peer_ != nullptr,
                    peer_ != nullptr && peer_->router.getRackView().selectionPinned()))
                peer_->router.getRackView().setSelectedChannel(id, isOutput);
        };
        router.onRackJumpRequested = [this](int id, bool isOutput, std::uint32_t insertId) {
            // Racks-only mode: the rack lives on the controller side, so a
            // main-side double-click or dock jump lands there instead of
            // opening a view the main window no longer has. An explicit open
            // overrides a pin; passive follow does not.
            if (!second_window::shouldRedirectRackJump(controllerRacksOnly_, peer_ != nullptr))
                return false;
            peer_->router.getRackView().setSelectedChannel(id, isOutput);
            if (insertId != 0) peer_->router.getRackView().openInsertEditor(insertId);
            return true;
        };
    }
    toolbar.onCancelRestore = [this] {
        if (audioEngine.cancelSceneRestore(SceneBridge::kRecallCancelled)) {
            juce::Logger::writeToLog("scene: recall cancelled by user");
        }
    };
    toolbar.onSceneSelected = [this](int index) { recallScene(index); };
    toolbar.onErrorClicked = [this] { showAudioErrors(); };
    toolbar.onClearSolos = [this] {
        audioEngine.clearAllSolos();
        toolbar.setSoloCount(0);
    };

    mixer.onStructureChanged = [this] { refreshViews(/*rebuildMixer=*/true); };
    // Incremental strip add/remove: the mixer board already inserted or
    // removed the strip itself, so refresh mirrored views without rebuilding
    // the mixer board a second time.
    mixer.onStripStructureChanged = [this] {
        // Peer boards first: refreshViews fans out to the peer, and the
        // peer must not re-read rows while still bound to a removed
        // channel. The originator's board already applied the change.
        if (peer_ != nullptr) peer_->router.syncStripBoards();
        refreshViews(/*rebuildMixer=*/false);
    };
    // A strip-local chain edit or rename: the strip has already refreshed
    // itself, so refresh the views that mirror engine state without rebuilding
    // the mixer board. Rebuilding it would close every strip's floating effect
    // window and drop scroll/focus for the strips the user did not touch.
    // Goes through refreshViews so the peer window follows the same change.
    mixer.onInsertsChanged = [this] { refreshViews(/*rebuildMixer=*/false); };
    // The rack applies chain/insert edits to its own rows, so a card add,
    // remove or drag must not rebuild the mixer board and close the other
    // strips' floating windows. Route those through the narrow notification
    // and mark Mixer dirty so its insert rows rebuild on the next switch.
    // Goes through refreshViews so the peer window follows the same change.
    router.getRackView().onInsertsChanged = [this] {
        router.markMixerDirty();
        refreshViews(/*rebuildMixer=*/false);
    };
    // Send toggles need no mixer work at all (no send state lives on the
    // strips): fan them out without dirtying Mixer, so floating editors
    // survive a routing change on either window.
    router.getRackView().onSendsChanged = [this] {
        refreshViews(/*rebuildMixer=*/false);
    };
    // A patch cable dropped or deleted here redraws only this window's map:
    // fan it out so the peer's map (and any send chips reading patch state)
    // follows on both windows.
    router.getPatchesView().onPatchesChanged = [this] {
        refreshViews(/*rebuildMixer=*/false);
    };

    // All device/plugin work is deferred to the first paint (see paint()):
    // starting it from the constructor ran it before the window had drawn,
    // which is what made startup look like a hang.
    // Both routers own docked editors, and each ViewRouter construction
    // overwrites the process-global remove hook: re-register it here so one
    // plugin removal releases both windows' editors while their processors
    // are still alive. The peer is read at call time, so the controller
    // overwriting this last still covers main through its peer link.
    pluginRemovingHook() = [this] {
        router.releaseDockedEditor();
        if (peer_ != nullptr) peer_->router.releaseDockedEditor();
    };
    audioEngine.onStripRemoving = [this](std::uint32_t id, bool isChannel) {
        router.releaseStrip(id, isChannel);
        if (peer_ != nullptr) peer_->router.releaseStrip(id, isChannel);
    };
    startTimerHz(4);
    const auto nowMs = juce::Time::getMillisecondCounterHiRes();
    nextScenePollMs_ = nowMs + kScenePollIntervalMs;
    nextFullSceneCheckMs_ = nowMs + kFullSceneCheckIntervalMs;
    timerCallback(); // populate the toolbar readouts before the first tick
    setSize(1600, 900);
}

void MainComponent::updateRecordReadout() {
    if (audioEngine.takeRecordInterruptedFlag())
        showError("Recording stopped because audio devices were reloaded. Files up to that point were saved.");
    if (audioEngine.isRecording()) {
        const auto secs = static_cast<int>(audioEngine.getRecordElapsedSeconds());
        juce::String text = juce::String::formatted("REC %02d:%02d:%02d", secs / 3600,
                                                    (secs / 60) % 60, secs % 60);
        const auto dropped = audioEngine.getRecordDroppedFrames();
        const bool diskError = audioEngine.getRecordDiskError();
        juce::String tip = "Recording to " + audioEngine.getRecordFolder();
        if (diskError) {
            const auto error = audioEngine.getRecordLastError();
            text = "WRITE ERROR " + text;
            tip = error.isNotEmpty() ? "Recording error: " + error
                                     : juce::String("A recording file could not be written.");
        } else if (dropped > 0) {
            text = "DROPS " + juce::String((juce::int64) dropped) + " " + text;
            tip = "Warning: the disk could not keep up. Dropped frames were written as silence.";
        }
        toolbar.setRecordState(true, text, diskError || dropped > 0, tip);
        return;
    }
    if (audioEngine.getRecordDiskError()) {
        const auto error = audioEngine.getRecordLastError();
        toolbar.setRecordState(false, "RECORD ERROR", true,
                               error.isNotEmpty() ? "Last take: " + error
                                                  : juce::String("The last take had a recording error."));
        return;
    }
    // The count lasts until the next take starts.
    if (audioEngine.getRecordDroppedFrames() > 0) {
        toolbar.setRecordState(false, "LAST TAKE HAS GAPS", true,
                               "The disk could not keep up. What it could not take in time is "
                               "silent in the files.");
        return;
    }
    // Disk estimate shown before arming/starting.
    const auto armed = audioEngine.getArmedTrackSpecs();
    if (armed.empty()) {
        toolbar.setRecordState(false, {}, false, {});
        return;
    }
    const auto perHour = pluginrack::estimateBytesPerHour(
        static_cast<int>(audioEngine.getRecordSampleRate()),
        audioEngine.getRecordFormat().sample, armed);
    const double gbPerHour = static_cast<double>(perHour) / 1.0e9;
    toolbar.setRecordState(false,
                           juce::String(static_cast<int>(armed.size())) + " armed, ~"
                               + juce::String(gbPerHour, 2) + " GB/h",
                           false,
                           "Estimated disk use per hour for the armed tracks at the current format");
}

void MainComponent::timerCallback() {
    pollUpdateCheck();
    // A window that never paints (minimised, hidden or in the tray) would never
    // start audio from paint(): fall back to the timer after a short grace.
    if (!audioInitQueued_ && !isController_
        && juce::Time::getMillisecondCounter() - constructedAtMs_ > 1500)
        queueDeferredStartup();
    if (recallProbePending_) startRecallProbeIfRequested();
    updateRecordReadout();
    toolbar.setSoloCount(audioEngine.getSoloedChannelCount());
    // The controller shares the main window's engine: it reads levels and
    // status but never drives measurement, clock failover, device probing,
    // autosave or scene bookkeeping. Those have a single owner.
    if (!isController_) audioEngine.pollLatencyMeasurement();
    if (audioEngine.isSceneRestoreActive()) {
        // A staged restore instantiates one plugin per message-loop turn; the
        // clock line reports it so a slow plugin reads as progress, not a hang.
        toolbar.setRestoreActive(recallInProgress_.load());
        toolbar.setClockText("Loading scene... "
                                 + juce::String(audioEngine.getSceneRestoreDone()) + "/"
                                 + juce::String(audioEngine.getSceneRestoreTotal()),
                             true);
        return;
    }
    toolbar.setRestoreActive(false);
    if (audioEngine.isOpeningDevices()) {
        const auto total = audioEngine.getDeviceOpenTotal();
        const auto done = audioEngine.getDeviceOpenProgress();
        const auto status = audioEngine.getDeviceOpenStatus();
        // A device picked from a menu is not a pass over all of them.
        juce::String text = done < total ? "Starting audio... " + juce::String(done) + "/"
                                               + juce::String(total)
                                         : juce::String("Opening device...");
        if (status.isNotEmpty()) text += "  " + status;
        toolbar.setClockText(text, true);
    } else {
        if (!isController_ && audioEngine.consumeDeviceOpenFinished()) {
            const auto deviceErrors = audioEngine.takeDeviceOpenErrors();
            // The strips were built before the background open finished, so
            // their device readouts still show the pre-open state. Refresh them
            // now: a device that no longer exists has to turn red, not stay
            // green.
            refreshDeviceStripsBoth();
            if (deviceErrors.isNotEmpty())
                showError("Some audio devices could not be opened:\n" + deviceErrors);
        }
        // The clock stream can stop between the slower name scans (unplugged,
        // disabled, or closed by the OS). Check its heartbeat every tick so
        // the other outputs hand over to a promoted output or the internal
        // clock instead of going silent for up to ten seconds.
        if (!isController_ && audioEngine.checkClockHealth()) refreshDeviceStripsBoth();
        // The preferred first output takes the clock back after its endpoint
        // returns (promoted output) or is reopened (internal-clock fallback).
        if (!isController_ && audioEngine.maybeReclaimClock()) refreshDeviceStripsBoth();
        // With no clock output the strips already say so on their own device
        // rows; repeating it as a warning in the header only adds noise over
        // the output strips. The Menu keeps the full clock line.
        const auto clockDesc = audioEngine.getClockDescription();
        const bool noClock = clockDesc.startsWith("No output");
        toolbar.setClockText(noClock ? juce::String() : clockDesc, false);
    }

    // A device can vanish while its stream is open (unplugged, disabled in
    // Windows) and the strips would keep showing it as healthy. Check a few
    // times a minute and flip the affected strips to red.
    if (!isController_ && !audioEngine.isOpeningDevices() && ++availabilityTicks_ >= 40) {
        availabilityTicks_ = 0;
        if (audioEngine.refreshDeviceAvailability()) refreshDeviceStripsBoth();
    }

    const auto report = audioEngine.getLatencyReport();
    // The counters are totals for the session. A warning is about now, so it
    // goes away a minute after the last dropout, like the colour of a strip.
    const auto glitches = report.underruns + report.overruns;
    if (glitches > glitchesSeen_) glitchNoticeTicks_ = kGlitchNoticeTicks;
    glitchesSeen_ = glitches;
    const bool glitch = glitchNoticeTicks_ > 0;
    if (glitch) --glitchNoticeTicks_;
    if (!report.valid) {
        smoothedLatencyMs = -1.0;
        toolbar.setLatencyText({}, theme::dim(), {});
    } else {
        // A live glitch counter overrides smoothing: snap to the raw total so
        // the EMA never hides an active underrun/overrun.
        if (glitch || smoothedLatencyMs < 0.0) smoothedLatencyMs = report.totalMs;
        else smoothedLatencyMs += 0.25 * (report.totalMs - smoothedLatencyMs);
        const juce::String estimateTip = "Estimated (approx.) input to output: input " +
                            juce::String((int)std::round(report.inputDeviceMs)) + " ms (buffer " +
                            juce::String(report.inputBufferSize) + " smp) + plugins " +
                            juce::String((int)std::round(report.pluginMs)) + " ms + output " +
                            juce::String((int)std::round(report.outputDeviceMs)) + " ms (buffer " +
                            juce::String(report.outputBufferSize) + " smp) + output FIFO " +
                            juce::String((int)std::round(report.fifoMs)) + " ms" +
                            (glitch ? " - dropouts detected" : "");
        juce::String latText;
        juce::String tip;
        if (report.measuredValid) {
            latText = "LAT " + juce::String((int)std::round(report.measuredMs)) + " ms";
            tip = "Measured input to output: " + juce::String((int)std::round(report.measuredMs))
                + " ms (" + estimateTip + ")";
        } else {
            latText = "LAT ~" + juce::String((int)std::round(smoothedLatencyMs)) + " ms (est.)";
            tip = estimateTip;
        }
        if (glitch) latText += " !";
        juce::Colour colour = theme::dim();
        if (glitch) colour = theme::red();
        else if (smoothedLatencyMs > 60.0) colour = theme::red();
        else if (smoothedLatencyMs > 30.0) colour = theme::amber();
        toolbar.setLatencyText(latText, colour, tip);
    }

    bool hasError = !report.valid || glitch;
    if (!hasError) hasError = !audioEngine.getDeviceErrors().empty();
    toolbar.setHasError(hasError);
    // The autosave always owns one Default scene, even in a fresh session with
    // no file yet. Build it once the rig exists so the selector and Save have
    // an identity from the first edit. Controller windows mirror the main
    // window's list instead (see syncScenesFrom).
    if (!isController_ && activeSaveName_.isEmpty() && scenes_.empty() && !audioEngine.isOpeningDevices() &&
        !audioEngine.getChannels().empty() && !audioEngine.getOutputs().empty()) {
        scenes_.push_back(pluginrack::captureSceneMix(audioEngine.makeScene(), "Default"));
        activeScene_ = 0;
        refreshSceneSelector();
    }
    toolbar.setSaveState(activeSaveName_, namedSaveDirty_);

    // Autosave is a debounce, not a repeating snapshot. The cheap poll runs at
    // 1 Hz and only notices edits; the scene is captured and written once the
    // schedule says so. The slow full-scene check is a safety net for plugins
    // that change state without a parameter callback.
    // Time-based rather than tick-based so the early returns above cannot make
    // the interval drift. Single writer: the main window owns this.
    if (!second_window::canAutosaveFrom(!isController_)) return;
    pollSceneChanges();
    const auto nowMs = juce::Time::getMillisecondCounterHiRes();
    if (nowMs >= nextFullSceneCheckMs_) {
        nextFullSceneCheckMs_ = nowMs + kFullSceneCheckIntervalMs;
        checkFullSceneSafetyNet();
    }
    if (autosaveSchedule_.due(nowMs)) autosaveIfChanged();
    // Control-value convergence for the second window: a fader/knob drag
    // writes the engine but no view refresh, so the other window's strip
    // would sit stale until the next rebuild. Re-read both boards' values
    // from the engine every tick instead. Skipped mid-restore while strips
    // are being swapped; the post-restore rebuild plus the next ticks
    // converge them. Single writer: the main window owns this.
    if (!audioEngine.isSceneRestoreActive()) {
        refreshWarningsIfVisible();
        router.refreshControlValues();
        if (peer_ != nullptr) peer_->router.refreshControlValues();
    }
}

void MainComponent::refreshWarningsIfVisible() {
    if (isController_) return;
    const bool mainShows = isShowing() && router.showsWarnings();
    const bool peerShows = peer_ != nullptr && peer_->isShowing() && peer_->router.showsWarnings();
    if (!mainShows && !peerShows) return;
    const auto warnings = evaluateLiveWarnings(audioEngine);
    router.applyWarnings(warnings);
    if (peer_ != nullptr) peer_->router.applyWarnings(warnings);
}

void MainComponent::selectView(AppView view) {
    // Racks-only mode: the main window has no Racks — a programmatic pick
    // lands on Mixer. The controller side is already locked to Rack (its
    // tabs are hidden), so it never reaches this branch with another view.
    if (!isController_ && !second_window::mainMayShowRacks(controllerRacksOnly_) &&
        view == AppView::Rack)
        view = AppView::Mixer;
    // The controller never shares Racks with the main window: bump the
    // request to the fallback before anything changes. Mixer, IO and
    // Patches render in both windows at once.
    if (isController_ && peer_ != nullptr && racksConflict(view, peer_->router.getView()))
        view = controllerRackFallback();
    toolbar.setView(view);
    router.setView(view);
}

void MainComponent::applyRacksOnlyMain() {
    if (controllerRacksOnly_) {
        toolbar.setLockedView(AppView::Rack);
        toolbar.setRacksTabNote("Racks live on the controller while racks-only mode is on");
        if (router.getView() == AppView::Rack) selectView(AppView::Mixer);
    } else {
        toolbar.clearLockedView();
    }
}

void MainComponent::applyRacksOnlyController() {
    toolbar.setRacksOnlyMode(controllerRacksOnly_);
    router.getRackView().setRacksOnlyMode(controllerRacksOnly_);
    if (controllerRacksOnly_) {
        selectView(AppView::Rack);
    } else if (peer_ != nullptr) {
        // Back to shared tabs: re-track the main window's view for the
        // Racks lock instead of the stale mode state.
        toolbar.setLockedView(peer_->router.getView());
    }
}

// The controller mirrors Racks, Mixer, IO and Patches, but Racks renders
// in one window at a time. A controller pick that would share Racks with
// the main window falls back to the Mixer view instead.
AppView MainComponent::controllerRackFallback() {
    return AppView::Mixer;
}

bool MainComponent::racksConflict(AppView controllerView, AppView mainView) {
    return second_window::racksConflict(controllerView == AppView::Rack,
                                        mainView == AppView::Rack);
}

const std::vector<std::unique_ptr<AudioEngine::Channel>>& MainComponent::getChannelsForDiagnostics() {
    return audioEngine.getChannels();
}

juce::String MainComponent::loadSaveForDiagnostics(const juce::String& name) {
    juce::String error;
    auto saved = SceneBridge::loadNamed(name, error);
    if (error.isNotEmpty()) return error;
    if (!saved.has_value()) return "Save not found: " + name;
    adoptDocumentForName(name);
    return applyScene(*saved);
}

void MainComponent::feedDiagnosticsSignal(int /*numBins*/, double sampleRateHz) {
    // Headless screenshot: no audio engine runs, so the analyzer taps stay
    // silent and one timer frame of zeros floors every RTA to -60 dB.
    // Synthesize a broadband-ish spectrum: pink-noise magnitude with a
    // gentle sweep, written straight into spectrumAvg-equivalent level
    // (the post ring the Multiband/De-esser windows snapshot). One frame
    // of zeros floored it before; this gives a real trace for the capture.
    const auto& channels = audioEngine.getChannels();
    if (channels.empty()) return;
    auto* channel = channels.front().get();
    // Write the legacy strip tap AND every per-plugin tap, so the editor
    // and the mini previews — which now read their own taps — all show the
    // same synthetic spectrum in the capture.
    constexpr int n = 8192;
    auto fillRing = [&](juce::AudioBuffer<float>& ring) {
        for (int i = 0; i < n; ++i) {
            float s = 0.0f;
            for (int b = 0; b < 16; ++b) {
                const double f = 80.0 * std::pow(150.0, b / 15.0); // 80Hz..12kHz log
                const double level = 0.18 / std::sqrt(1.0 + b * 0.8)
                                   * (0.8 + 0.2 * std::sin(i * 0.0007 + b * 1.3));
                s += static_cast<float>(level * std::sin(
                    2.0 * juce::MathConstants<double>::pi * f * i / sampleRateHz + b));
            }
            ring.setSample(0, i, s * 0.35f);
            ring.setSample(1, i, s * 0.35f);
        }
    };
    for (auto* tap : {&channel->analyzerTap, &channel->eqTap, &channel->dynamicsTap,
                      &channel->multibandTap, &channel->deEsserTap, &channel->limiterTap}) {
        fillRing(tap->pre);
        fillRing(tap->post);
        tap->preWrite.set(0);
        tap->postWrite.set(0);
        tap->setMode(AudioEngine::AnalyzerTap::kPost);
    }
}

juce::Component* MainComponent::focusDiagnosticsEffect(pluginrack::ChainItemType type) {
    router.getRackView().setSelectedChannel(1, false);
    if (type == pluginrack::ChainItemType::SpectralDenoiser
        || type == pluginrack::ChainItemType::FeedbackSuppressor) {
        router.getRackView().focusDiagnosticsWindow(type);
        feedDiagnosticsSignal(4097, 48000.0);
        return router.getRackView().getFocusedDiagnosticsEffect();
    }
    const auto& channels = audioEngine.getChannels();
    std::vector<pluginrack::ChainItem> chain;
    if (!channels.empty()) {
        auto* channel = channels.front().get();
        if (type == pluginrack::ChainItemType::Multiband) {
            for (auto& e : channel->multibandEffects)
                if (!e.bypassed) chain.push_back({type, e.id});
        } else if (type == pluginrack::ChainItemType::DeEsser) {
            for (auto& e : channel->deEsserEffects)
                if (!e.bypassed) chain.push_back({type, e.id});
        } else if (type == pluginrack::ChainItemType::Limiter) {
            for (auto& e : channel->limiterEffects)
                if (!e.bypassed) chain.push_back({type, e.id});
        }
        if (!chain.empty()) {
            audioEngine.setChannelChain(channel->id, chain);
        }
    }
    router.getRackView().activateBuiltIn({type, !chain.empty() ? chain.front().id : 1});
    // focusMultiband/focusDeEsser already call rebuild(), so the mini cards
    // exist — but feed them the synthetic signal so their previews also
    // show a trace instead of an empty pane. Then repaint both surfaces.
    feedDiagnosticsSignal(4097, 48000.0);
    return router.getRackView().getFocusedDiagnosticsEffect();
}

void MainComponent::lookAndFeelChanged() {
    repaint();
}

void MainComponent::paint(juce::Graphics& g) {
    g.fillAll(theme::bg());
}

void MainComponent::paintOverChildren(juce::Graphics&) {
    // Queue the audio startup only once the first frame has been drawn: a
    // restore running from the constructor paints nothing until it finishes.
    // Not from paint(): JUCE skips that one when opaque children cover the
    // whole component, which they do here, and every launch then sat out the
    // timer fallback. An off-screen snapshot has no peer and starts nothing.
    if (!audioInitQueued_ && getPeer() != nullptr) queueDeferredStartup();
}

void MainComponent::queueDeferredStartup() {
    // The controller shares the main window's engine and never starts audio.
    if (!audioInitQueued_ && !isController_) {
        audioInitQueued_ = true;
        // The openers need the device list; read it while the plugins load.
        if (!safeMode::isEnabled()) DeviceEnumeration::refreshInBackground();
        juce::Component::SafePointer<MainComponent> safe(this);
        juce::MessageManager::callAsync([safe] {
            if (safe != nullptr) safe->initialiseAudio();
        });
    }
    // The plugin catalogue warms the Add-plugin menu: cached results are shown
    // at once and only changed bundles are scanned, so this stays in the
    // background even on a machine with a large collection. Main window only:
    // the controller shares the same catalogue.
    queuePluginScan();
}

void MainComponent::queuePluginScan() {
    if (pluginScanQueued_ || isController_) return;
    if (pendingPluginScan_.request(recoveryPhase_, safeMode::isEnabled()))
        startPluginScan();
}

void MainComponent::flushPendingPluginScan() {
    if (pluginScanQueued_ || isController_) return;
    if (pendingPluginScan_.advance(recoveryPhase_, safeMode::isEnabled())
        || safeMode::allowsPluginScan(recoveryPhase_, safeMode::isEnabled())) {
        startPluginScan();
    }
}

void MainComponent::startPluginScan() {
    if (pluginScanQueued_ || isController_
        || !safeMode::allowsPluginScan(recoveryPhase_, safeMode::isEnabled())) {
        return;
    }
    pluginScanQueued_ = true;
    juce::MessageManager::callAsync([] {
        if (safeMode::allowsPluginScan())
            PluginLibrary::getInstance().beginBackgroundScan();
    });
}

bool MainComponent::isSafeMode() const { return safeMode::isEnabled(); }

bool MainComponent::blocksSessionWrites() const {
    return safeMode::blocksSessionWrites(recoveryPhase_, safeMode::isEnabled());
}

bool MainComponent::blocksRecoveryWrites() const {
    return safeMode::blocksRecoveryWrites(recoveryPhase_, safeMode::isEnabled());
}

bool MainComponent::exitCountsAsClean() const {
    return safeMode::exitCountsAsClean(recoveryPhase_, safeMode::isEnabled());
}

void MainComponent::showSafeModeReason(const juce::String& reason) {
    juce::Logger::writeToLog("safe mode: " + reason);
    if (headlessProbe_) return;
    juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::InfoIcon, "Safe mode",
                                           reason);
}

void MainComponent::enableSafeModeForSession() {
    if (isController_) return;
    const bool newlyEnabled = !safeMode::isEnabled();
    safeMode::setEnabledForSession(true);
    recoveryPhase_ = safeMode::chooseSafeMode(recoveryPhase_);
    pendingPluginScan_.cancel();
    if (auto* window = findParentComponentOfClass<juce::DocumentWindow>())
        window->setName(safeMode::kWindowTitle);
    if (!newlyEnabled) return;
    PluginLibrary::getInstance().cancelScan();
    autosaveSchedule_.clear();
    juce::Logger::writeToLog("safe mode: enabled for this session; plugin scanning, "
                             "plugin loading, editors and session writes disabled");
    refreshSceneSelector();
    timerCallback();
}

void MainComponent::startSafeModeSession(const juce::String& reasonIn) {
    if (isController_) return;
    enableSafeModeForSession();
    const juce::String reason =
        reasonIn.isNotEmpty()
            ? reasonIn
            : juce::String("Safe mode is active for this session. The failed session was "
                           "not retried, previous-session recovery markers and notes were "
                           "left untouched, and plugin scanning, plugin loading, editors "
                           "and saving are disabled.");
    scenes_.clear();
    activeScene_ = -1;
    defaultScene_ = 0;
    activeSaveName_.clear();
    autosaveSchedule_.clear();
    namedSaveDirty_ = false;
    pendingPluginScan_.cancel();
    if (auto* window = findParentComponentOfClass<juce::DocumentWindow>())
        window->setName(safeMode::kWindowTitle);
    showSafeModeReason(reason);
    audioEngine.openDefaultDevicesAsync();
    refreshSceneSelector();
    timerCallback();
}

void MainComponent::offerSafeModeAfterFailedRecovery(const juce::String& failure,
                                                     std::function<void()> startSafe,
                                                     std::function<void()> continueNormally) {
    if (isController_) {
        if (continueNormally) continueNormally();
        return;
    }
    recoveryPhase_ = safeMode::recoveryFailed(recoveryPhase_);
    if (safeMode::isEnabled()) {
        recoveryPhase_ = safeMode::chooseSafeMode(recoveryPhase_);
        pendingPluginScan_.cancel();
        if (auto* window = findParentComponentOfClass<juce::DocumentWindow>())
            window->setName(safeMode::kWindowTitle);
        if (startSafe) startSafe();
        return;
    }
    if (headlessProbe_) {
        juce::Logger::writeToLog("failed recovery (safe mode offer skipped headless): " + failure);
        recoveryPhase_ = safeMode::chooseNormalAfterDecision(recoveryPhase_);
        if (continueNormally) continueNormally();
        return;
    }
    auto safe = juce::Component::SafePointer<MainComponent>(this);
    auto safeStart = std::make_shared<std::function<void()>>(std::move(startSafe));
    auto normalStart = std::make_shared<std::function<void()>>(std::move(continueNormally));
    juce::AlertWindow::showOkCancelBox(
        juce::MessageBoxIconType::WarningIcon, "Recovery failed",
        failure + "\n\nStart in safe mode for this session?\n"
            + juce::String(safeMode::kStatusText),
        "Start in Safe Mode", "Continue", nullptr,
        juce::ModalCallbackFunction::create([safe, safeStart, normalStart](int confirmed) mutable {
            if (safe == nullptr) return;
            if (confirmed == 1) {
                safe->enableSafeModeForSession();
                if (*safeStart) (*safeStart)();
            } else {
                safe->recoveryPhase_ = safeMode::chooseNormalAfterDecision(safe->recoveryPhase_);
                if (*normalStart) (*normalStart)();
                // The first-run guide waited for this recovery decision.
                safe->maybeShowFirstRunGuide();
            }
        }));
}

void MainComponent::resized() {
    auto area = getLocalBounds();
    toolbar.setBounds(area.removeFromTop(56));
    router.setBounds(area);
}

namespace {

juce::String guideText(const std::string& value) {
    return juce::String::fromUTF8(value.c_str());
}

// One topic's page as plain text for the read-only editor: selectable,
// scrollable and readable by a screen reader.
juce::String guidePageText(guide::Topic topic) {
    juce::String page;
    switch (topic) {
        case guide::Topic::GettingStarted:
            for (const auto& section : guide::gettingStartedSections()) {
                page << guideText(section.heading) << "\n";
                for (const auto& line : section.lines)
                    page << "  " << guideText(line) << "\n";
                page << "\n";
            }
            break;
        case guide::Topic::Shortcuts:
            for (const auto& shortcut : guide::shortcuts())
                page << guideText(shortcut.keys) << "  -  "
                     << guideText(shortcut.action) << "\n";
            page << "\n" << guideText(guide::shortcutsNote()) << "\n";
            break;
        case guide::Topic::Compatibility:
            for (const auto& entry : guide::compatibility())
                page << "[" << guideText(guide::supportLabel(entry.support)) << "] "
                     << guideText(entry.item) << "\n  " << guideText(entry.note)
                     << "\n\n";
            page << guideText("Verified means exercised by this project. Unknown "
                              "means not tested: it may work, but the guide does "
                              "not promise it.");
            break;
        case guide::Topic::Examples:
            for (const auto& example : guide::exampleRigs())
                page << guideText(example.name) << "\n  "
                     << guideText(example.summary) << "\n\n";
            page << guideText("Every example output starts muted. Load one with "
                              "the buttons below, unmute headphones first, and "
                              "keep the fader down until you know what is "
                              "connected.");
            break;
    }
    return page;
}

// First-run bookkeeping. The marker is written on dismiss, not on show, so a
// crash while the guide is open shows it again instead of losing it.
bool firstRunGuideSeen() {
    return appPaths::file(guide::kFirstRunMarker).existsAsFile();
}

void markFirstRunGuideSeen() {
    const auto marker = appPaths::file(guide::kFirstRunMarker);
    marker.getParentDirectory().createDirectory();
    marker.create();
}

class GuideContent final : public juce::Component {
public:
    GuideContent(bool firstRun, bool canLoadExamples,
                 std::function<void(const guide::ExampleRig&)> onLoadExample,
                 std::function<void()> onOpenAudioSettings,
                 std::function<void()> onClose)
        : firstRun_(firstRun)
        , onLoadExample_(std::move(onLoadExample))
        , onOpenAudioSettings_(std::move(onOpenAudioSettings))
        , onClose_(std::move(onClose)) {
        setWantsKeyboardFocus(true);
        setTitle("PluginRack guide");
        setDescription("Getting started, keyboard shortcuts, plugin compatibility "
                       "and example rigs.");

        text.setMultiLine(true);
        text.setReadOnly(true);
        text.setCaretVisible(false);
        text.setScrollbarsShown(true);
        text.setReturnKeyStartsNewLine(false);
        text.setFont(theme::ui::bodyFont());
        text.setColour(juce::TextEditor::backgroundColourId, theme::panel());
        text.setColour(juce::TextEditor::textColourId, theme::text());
        text.setColour(juce::TextEditor::outlineColourId, theme::border());
        text.setTitle("Guide text");
        text.onEscapeKey = [this] { closeGuide(); };
        addAndMakeVisible(text);

        for (const auto topic : guide::topics()) {
            auto* button = topicButtons.add(new juce::TextButton(guide::topicTitle(topic)));
            button->setClickingTogglesState(true);
            button->setRadioGroupId(1);
            theme::ui::styleButton(*button);
            button->onClick = [this, topic] { showTopic(topic); };
            addAndMakeVisible(button);
        }

        settingsButton.setButtonText("Open audio settings");
        theme::ui::styleButton(settingsButton);
        settingsButton.onClick = [this] {
            if (onOpenAudioSettings_) onOpenAudioSettings_();
            closeGuide(); // otherwise the guide stays in front of the page it opened
        };
        addChildComponent(settingsButton);

        for (const auto& example : guide::exampleRigs()) {
            auto* button = exampleButtons.add(new juce::TextButton(
                "Load " + juce::String(example.name) + " example"));
            theme::ui::styleButton(*button);
            button->setEnabled(canLoadExamples);
            button->setTooltip(canLoadExamples
                                   ? "Loads the rig muted, after asking first"
                                   : "Examples load on the main window");
            button->onClick = [this, example] {
                if (onLoadExample_) onLoadExample_(example);
            };
            addChildComponent(button);
        }

        skipButton.setButtonText("Skip guide");
        theme::ui::styleButton(skipButton);
        skipButton.onClick = [this] { closeGuide(); };
        addChildComponent(skipButton);
        skipButton.setVisible(firstRun_);

        closeButton.setButtonText("Close");
        theme::ui::styleButton(closeButton);
        closeButton.onClick = [this] { closeGuide(); };
        addAndMakeVisible(closeButton);
    }

    void showTopic(guide::Topic topic) {
        const auto allTopics = guide::topics();
        for (int i = 0; i < topicButtons.size(); ++i) {
            topicButtons[i]->setToggleState(
                allTopics[static_cast<std::size_t>(i)] == topic,
                juce::dontSendNotification);
        }
        juce::String page;
        if (firstRun_ && topic == guide::Topic::GettingStarted)
            page << guideText(guide::firstRunIntro()) << "\n\n";
        page << guidePageText(topic);
        text.setText(page, false);
        text.setCaretPosition(0);
        settingsButton.setVisible(topic == guide::Topic::GettingStarted);
        for (auto* button : exampleButtons)
            button->setVisible(topic == guide::Topic::Examples);
        resized();
    }

    void focusText() { text.grabKeyboardFocus(); }

    void paint(juce::Graphics& g) override { g.fillAll(theme::panel()); }

    void resized() override {
        auto area = getLocalBounds().reduced(theme::ui::kSpace3);
        auto topicRow = area.removeFromTop(theme::ui::kControlH);
        if (!topicButtons.isEmpty()) {
            const int gap = theme::ui::kSpace2;
            const int width = (topicRow.getWidth() - gap * (topicButtons.size() - 1))
                              / topicButtons.size();
            for (auto* button : topicButtons) {
                button->setBounds(topicRow.removeFromLeft(width));
                topicRow.removeFromLeft(gap);
            }
        }
        area.removeFromTop(theme::ui::kSpace2);
        auto actionRow = area.removeFromBottom(theme::ui::kControlH);
        area.removeFromBottom(theme::ui::kSpace2);
        text.setBounds(area);

        actionRow.removeFromRight(theme::ui::kSpace2);
        closeButton.setBounds(actionRow.removeFromRight(90));
        actionRow.removeFromRight(theme::ui::kSpace2);
        if (skipButton.isVisible())
            skipButton.setBounds(actionRow.removeFromRight(110));
        actionRow.removeFromRight(theme::ui::kSpace2);
        if (settingsButton.isVisible())
            settingsButton.setBounds(actionRow.removeFromLeft(160));
        actionRow.removeFromLeft(theme::ui::kSpace2);
        for (auto* button : exampleButtons) {
            if (!button->isVisible()) continue;
            button->setBounds(actionRow.removeFromLeft(190));
            actionRow.removeFromLeft(theme::ui::kSpace2);
        }
    }

    bool keyPressed(const juce::KeyPress& key) override {
        if (key == juce::KeyPress::escapeKey) {
            closeGuide();
            return true;
        }
        return false;
    }

private:
    void closeGuide() {
        if (onClose_) onClose_();
    }

    bool firstRun_ = false;
    juce::TextEditor text;
    juce::OwnedArray<juce::TextButton> topicButtons;
    juce::OwnedArray<juce::TextButton> exampleButtons;
    juce::TextButton settingsButton;
    juce::TextButton skipButton;
    juce::TextButton closeButton;
    std::function<void(const guide::ExampleRig&)> onLoadExample_;
    std::function<void()> onOpenAudioSettings_;
    std::function<void()> onClose_;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(GuideContent)
};

class GuideWindow final : public juce::DocumentWindow {
public:
    GuideWindow(guide::Topic topic, bool firstRun, bool canLoadExamples,
                std::function<void(const guide::ExampleRig&)> onLoadExample,
                std::function<void()> onOpenAudioSettings,
                std::function<void()> onDismiss)
        : juce::DocumentWindow(firstRun ? "Welcome to PluginRack" : "PluginRack guide",
                               theme::panel(), juce::DocumentWindow::closeButton, true)
        , onDismiss_(std::move(onDismiss)) {
        setUsingNativeTitleBar(true);
        auto guideContent = std::make_unique<GuideContent>(
            firstRun, canLoadExamples, std::move(onLoadExample),
            std::move(onOpenAudioSettings), [this] { closeButtonPressed(); });
        guideContent->showTopic(topic);
        setContentOwned(guideContent.release(), false);
        setResizable(true, false);
        setResizeLimits(560, 420, 10000, 10000);
        theme::ui::placeWindowOverApp(*this, 780, 640);
        setVisible(true);
        toFront(true);
        if (auto* page = dynamic_cast<GuideContent*>(getContentComponent()))
            page->focusText();
    }

    void showTopic(guide::Topic topic) {
        if (auto* page = dynamic_cast<GuideContent*>(getContentComponent()))
            page->showTopic(topic);
        toFront(true);
    }

    void closeButtonPressed() override {
        if (onDismiss_) {
            auto dismiss = std::move(onDismiss_);
            onDismiss_ = nullptr;
            dismiss();
        }
        // The owner (MainComponent) drops this window after this returns.
        setVisible(false);
    }

    bool keyPressed(const juce::KeyPress& key) override {
        if (key == juce::KeyPress::escapeKey) {
            closeButtonPressed();
            return true;
        }
        return juce::DocumentWindow::keyPressed(key);
    }

private:
    std::function<void()> onDismiss_;
    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(GuideWindow)
};

} // namespace

void MainComponent::showGuide(guide::Topic topic, bool firstRun) {
    if (guideWindow_ != nullptr) {
        // One guide per window: Help reopens the open one on its topic.
        static_cast<GuideWindow*>(guideWindow_.get())->showTopic(topic);
        return;
    }
    juce::Component::SafePointer<MainComponent> safe(this);
    guideWindow_ = std::make_unique<GuideWindow>(
        topic, firstRun, !isController_,
        [safe](const guide::ExampleRig& example) {
            if (safe != nullptr) safe->loadExampleRig(example);
        },
        [safe] {
            if (safe != nullptr) safe->selectView(AppView::Settings);
        },
        [safe, firstRun] {
            // Skipping and closing both count as seen; Help never touches it.
            if (firstRun && safe != nullptr) markFirstRunGuideSeen();
            // The window is owned here: drop it after this callback returns.
            juce::MessageManager::callAsync([safe] {
                if (safe != nullptr) safe->guideWindow_.reset();
            });
        });
}

void MainComponent::maybeShowFirstRunGuide() {
    if (firstRunGuideResolved_ || isController_) return;
    const auto args = juce::JUCEApplicationBase::getCommandLineParameterArray();
    std::vector<std::string> switches;
    switches.reserve(static_cast<std::size_t>(args.size()));
    for (const auto& arg : args) switches.push_back(arg.toStdString());
    const bool hasSession = SceneBridge::getLastSceneFile().existsAsFile()
                            || !SceneBridge::getSaveNames().isEmpty();
    switch (guide::firstRunDecision(firstRunGuideSeen(), hasSession,
                                   guide::isDiagnosticRun(switches), isSafeMode(),
                                   blocksSessionWrites())) {
        case guide::FirstRunDecision::WaitForRecovery:
            return; // retried when the recovery decision resolves
        case guide::FirstRunDecision::SuppressExistingSession:
            // Record it: an upgraded install must never be greeted later.
            markFirstRunGuideSeen();
            firstRunGuideResolved_ = true;
            return;
        case guide::FirstRunDecision::SuppressThisRun:
        case guide::FirstRunDecision::AlreadySeen:
            firstRunGuideResolved_ = true;
            return;
        case guide::FirstRunDecision::Show:
            firstRunGuideResolved_ = true;
            showGuide(guide::Topic::GettingStarted, /*firstRun=*/true);
            return;
    }
}

juce::PopupMenu MainComponent::buildHelpMenu() {
    // Separate from showMenu so each support action can add its own entries
    // where it lives instead of growing this list.
    juce::PopupMenu help;
    help.addItem("Getting started", [this] { showGuide(guide::Topic::GettingStarted); });
    help.addItem("Keyboard shortcuts", [this] { showGuide(guide::Topic::Shortcuts); });
    help.addItem("Plugin compatibility", [this] { showGuide(guide::Topic::Compatibility); });
    help.addItem("Example rigs", [this] { showGuide(guide::Topic::Examples); });
    return help;
}

void MainComponent::showMenu() {
    juce::PopupMenu menu;
    // Grouped under one label so "Load Scene" is found by its old name instead
    // of hiding in a flat list.
    juce::PopupMenu sceneMenu;
    // Save/load entries are main-only: the controller recalls scenes but
    // never replaces the rig's identity (guarded in the functions too).
    sceneMenu.addItem("Save Scene As...", !isController_ && !blocksSessionWrites(), false,
                      [this] { saveSceneAs(); });
    sceneMenu.addItem("Load Scene", !isController_, false, [this] { loadScene(true); });
    sceneMenu.addItem("Restore Scene Before Last Load",
                      !isController_ && sessionUndo_.available(), false,
                      [this] { undoLastLoad(); });
    sceneMenu.addItem("Open Scenes Folder", [this] {
        const auto dir = SceneBridge::getSceneFile().getParentDirectory();
        dir.createDirectory();
        dir.startAsProcess();
    });
    menu.addSubMenu("Scene", sceneMenu);
    menu.addSeparator();
    if (!isController_) {
        menu.addSectionHeader("Window");
        menu.addItem("Open Controller Window", true, false, [this] {
            if (onOpenSecondWindow) onOpenSecondWindow();
        });
        menu.addSeparator();
    }
    menu.addItem("Reset to Defaults", [this] {
        // A staged restore owns the live strips until its commit; mutating
        // them now would be thrown away, and saveScene would refuse anyway.
        if (refuseSaveWhileRestoring()) return;
        if (audioEngine.isOpeningDevices()) {
            showError("Audio is still starting up. Please try again in a moment.");
            return;
        }
        juce::AlertWindow::showOkCancelBox(juce::MessageBoxIconType::QuestionIcon,
                                            "PluginRack",
                                            "Reset engine to defaults (1 channel, 3 outputs)?\n"
                                            "Strip names, device assignments and watched streams are kept.",
                                            "Reset", "Cancel", nullptr,
                                            juce::ModalCallbackFunction::create([this](int result) {
                                                if (result != 1) return;
                                                // A device can have started to open while the question
                                                // was up. No strip can be added then, and the loops
                                                // below would never end.
                                                if (audioEngine.isOpeningDevices()) {
                                                    showError("Audio is still starting up. Please try again in a moment.");
                                                    return;
                                                }
                                                // Strips removed below own docked editors and open
                                                // effect windows that hold Channel&/Output& refs:
                                                // release them while the processors are still alive,
                                                // on both windows' boards. Release-only on purpose
                                                // (see InsertHost.h).
                                                releaseEditorsForSceneSwap();
                                                std::vector<std::uint32_t> chIds;
                                                for (const auto& c : audioEngine.getChannels()) chIds.push_back(c->id);
                                                for (std::size_t i = 1; i < chIds.size(); ++i)
                                                    (void)audioEngine.removeChannel(chIds[i]);
                                                std::vector<std::uint32_t> outIds;
                                                for (const auto& o : audioEngine.getOutputs()) outIds.push_back(o->id);
                                                for (std::size_t i = 3; i < outIds.size(); ++i)
                                                    audioEngine.removeOutput(outIds[i]);
                                                while (audioEngine.getChannels().size() < 1) audioEngine.addChannel();
                                                while (audioEngine.getOutputs().size() < 3) audioEngine.addOutput();
                                                // Truncate keeps the first channel + first 3 outputs, so
                                                // their inserts survive the reset: clear inserts and
                                                // restore default bypassed EQ, then reset the survivors
                                                // themselves to defaults (gains, trim, pan, mutes, solos,
                                                // layouts, routes). Names and devices are kept.
                                                for (const auto& c : audioEngine.getChannels()) {
                                                    std::vector<std::uint32_t> insertIds;
                                                    for (const auto& insert : c->inserts)
                                                        insertIds.push_back(insert->id);
                                                    for (const auto insertId : insertIds)
                                                        audioEngine.removePlugin(c->id, insertId);
                                                    audioEngine.setChannelEq(c->id, pluginrack::defaultEqBands());
                                                    audioEngine.setChannelEqBypassed(c->id, true);
                                                    audioEngine.setChannelEqDelay(c->id, 0.0f);
                                                    audioEngine.setChannelEqRtaOffset(c->id, 0.0f);
                                                    audioEngine.setChannelEqRtaWeighting(c->id, 0);
                                                    audioEngine.setChannelMultibandRtaOffset(c->id, 0.0f);
                                                    audioEngine.setChannelMultibandRtaWeighting(c->id, 0);
                                                    audioEngine.setChannelDeEsserRtaOffset(c->id, 0.0f);
                                                    audioEngine.setChannelDeEsserRtaWeighting(c->id, 0);
                                                    audioEngine.setChannelFeedbackSuppressorRtaOffset(c->id, 0.0f);
                                                    audioEngine.setChannelFeedbackSuppressorRtaWeighting(c->id, 0);
                                                    audioEngine.setChannelEffects(c->id, pluginrack::defaultDynamicsEffects());
                                                    audioEngine.setChannelMultiband(c->id, pluginrack::defaultMultibandEffects());
                                                    audioEngine.setChannelDeEssers(c->id, pluginrack::defaultDeEsserEffects());
                                                    audioEngine.setChannelLimiters(c->id, pluginrack::defaultLimiterEffects());
audioEngine.setChannelFeedbackSuppressors(c->id, pluginrack::defaultFeedbackSuppressorEffects());
                                                    audioEngine.setChannelSpectralDenoisers(c->id, {});
                                                    audioEngine.setChannelGenerators(c->id, {});
                                                    audioEngine.setChannelSaturations(c->id, {});
                                                    audioEngine.setChannelReverbs(c->id, {});
                                                    audioEngine.setChannelDelays(c->id, {});
                                                    audioEngine.setChannelChain(c->id, AudioEngine::defaultChain());
                                                    audioEngine.setChannelGain(c->id, 0.0f);
                                                    audioEngine.setChannelTrim(c->id, 0.0f);
                                                    audioEngine.setChannelPan(c->id, 0.0f);
                                                    audioEngine.setChannelMuted(c->id, false);
                                                    audioEngine.setChannelSoloed(c->id, false);
                                                    audioEngine.setChannelMapping(c->id, pluginrack::ChannelLayout::Stereo, {0, 1});
                                                }
                                                for (std::size_t i = 0; i < audioEngine.getOutputs().size(); ++i) {
                                                    const auto outputId = audioEngine.getOutputs()[i]->id;
                                                    std::vector<std::uint32_t> insertIds;
                                                    for (const auto& insert : audioEngine.getOutputs()[i]->inserts)
                                                        insertIds.push_back(insert->id);
                                                    for (const auto insertId : insertIds)
                                                        audioEngine.removeOutputPlugin(outputId, insertId);
                                                    audioEngine.setOutputEq(outputId, pluginrack::defaultEqBands());
                                                    audioEngine.setOutputEqBypassed(outputId, true);
                                                    audioEngine.setOutputEqDelay(outputId, 0.0f);
                                                    audioEngine.setOutputEqRtaOffset(outputId, 0.0f);
                                                    audioEngine.setOutputEqRtaWeighting(outputId, 0);
                                                    audioEngine.setOutputMultibandRtaOffset(outputId, 0.0f);
                                                    audioEngine.setOutputMultibandRtaWeighting(outputId, 0);
                                                    audioEngine.setOutputDeEsserRtaOffset(outputId, 0.0f);
                                                    audioEngine.setOutputDeEsserRtaWeighting(outputId, 0);
                                                    audioEngine.setOutputFeedbackSuppressorRtaOffset(outputId, 0.0f);
                                                    audioEngine.setOutputFeedbackSuppressorRtaWeighting(outputId, 0);
                                                    audioEngine.setOutputEffects(outputId, pluginrack::defaultDynamicsEffects());
                                                    audioEngine.setOutputMultiband(outputId, pluginrack::defaultMultibandEffects());
                                                    audioEngine.setOutputDeEssers(outputId, pluginrack::defaultDeEsserEffects());
                                                    audioEngine.setOutputLimiters(outputId, pluginrack::defaultLimiterEffects());
audioEngine.setOutputFeedbackSuppressors(outputId, pluginrack::defaultFeedbackSuppressorEffects());
                                                    audioEngine.setOutputSpectralDenoisers(outputId, {});
                                                    audioEngine.setOutputGenerators(outputId, {});
                                                    audioEngine.setOutputSaturations(outputId, {});
                                                    audioEngine.setOutputReverbs(outputId, {});
                                                    audioEngine.setOutputDelays(outputId, {});
                                                    audioEngine.setOutputChain(outputId, AudioEngine::defaultChain());
                                                    audioEngine.setOutputGain(outputId, 0.0f);
                                                    audioEngine.setOutputMuted(outputId, false);
                                                    audioEngine.setOutputLayout(outputId, pluginrack::ChannelLayout::Stereo);
                                                    audioEngine.setOutputFlipped(outputId, false);
                                                }
                                                // Default routing: the channel is hot (0 dB) to the first
                                                // output only, silent (-60 dB) elsewhere, so no stale Sub
                                                // send survives the reset.
                                                if (!audioEngine.getChannels().empty() && !audioEngine.getOutputs().empty()) {
                                                    const auto firstOutId = audioEngine.getOutputs().front()->id;
                                                    for (const auto& c : audioEngine.getChannels()) {
                                                        for (const auto& o : audioEngine.getOutputs()) {
                                                            audioEngine.setSendGain(c->id, o->id,
                                                                o->id == firstOutId ? 0.0f : -60.0f);
                                                        }
                                                    }
                                                }
                                                // Resetting is not a scene recall: no stored
                                                // scene describes the new default mix.
                                                activeScene_ = -1;
                                                refreshSceneSelector();
                                                refreshViews();
                                                saveScene();
                                            }));
    });
    menu.addSeparator();
    menu.addSectionHeader("Audio");
    menu.addItem(audioEngine.getClockDescription(), false, false, [] {});
    menu.addSectionHeader("Latency (est.)");
    const auto report = audioEngine.getLatencyReport();
    if (!report.valid) {
        menu.addItem("No output device", false, false, [] {});
    } else {
        const auto ms = [](double v) { return juce::String((int)std::round(v)) + " ms"; };
        menu.addItem("Total ~" + ms(report.totalMs), false, false, [] {});
        menu.addItem("Input device " + ms(report.inputDeviceMs) + " (buffer "
                         + juce::String(report.inputBufferSize) + " smp)",
                     false, false, [] {});
        juce::String pluginText = "Plugins " + ms(report.pluginMs);
        if (report.maxInsertId != 0) {
            pluginText += " (max " + report.maxInsertName + " " + ms(report.maxInsertMs) + ")";
        }
        menu.addItem(pluginText, false, false, [] {});
        menu.addItem("Output device " + ms(report.outputDeviceMs) + " (buffer "
                         + juce::String(report.outputBufferSize) + " smp)",
                     false, false, [] {});
        menu.addItem("Output FIFO " + ms(report.fifoMs), false, false, [] {});
        if (report.measuredValid) {
            menu.addItem("Measured input to output " + ms(report.measuredMs), false, false, [] {});
        } else if (report.measureFailed) {
            menu.addItem("Measurement failed", false, false, [] {});
        }
        if (report.underruns > 0 || report.overruns > 0) {
            menu.addItem("Glitches: " + juce::String((juce::int64)report.overruns)
                             + " overruns / " + juce::String((juce::int64)report.underruns)
                             + " underruns",
                         false, false, [] {});
        }
    }

    // Solo behaviour: solo-in-place, or Listen (PFL/AFL) on the monitor output.
    {
        menu.addSeparator();
        const bool listen = audioEngine.isListenSolo();
        const bool after = audioEngine.isListenAfterFader();
        const auto setSolo = [this](bool listenOn, bool afterOn) {
            audioEngine.setListenSolo(listenOn);
            audioEngine.setListenAfterFader(afterOn);
            sendLookAndFeelChange();
        };
        juce::PopupMenu soloMenu;
        soloMenu.addItem("Solo in place (mutes others on all outputs)", true, !listen, [setSolo] { setSolo(false, false); });
        soloMenu.addItem(juce::String("Listen (PFL, before fader) on monitor output")
                         + (audioEngine.hasMonitorOutput() ? "" : "  - set a monitor output first"), true, listen && !after,
                         [setSolo] { setSolo(true, false); });
        soloMenu.addItem(juce::String("Listen (AFL, after fader) on monitor output")
                         + (audioEngine.hasMonitorOutput() ? "" : "  - set a monitor output first"), true, listen && after,
                         [setSolo] { setSolo(true, true); });
        menu.addSubMenu("Solo mode", soloMenu);

        juce::PopupMenu monitorMenu;
        monitorMenu.addItem("None", true, !audioEngine.hasMonitorOutput(), [this] {
            for (const auto& output : audioEngine.getOutputs())
                audioEngine.setOutputMonitor(output->id, false);
            sendLookAndFeelChange();
        });
        for (const auto& output : audioEngine.getOutputs()) {
            const auto id = output->id;
            monitorMenu.addItem(output->name, true, output->monitor.get(),
                                [this, id] {
                                    audioEngine.setOutputMonitor(id, true);
                                    sendLookAndFeelChange();
                                });
        }
        menu.addSubMenu("Monitor output", monitorMenu);
    }

    menu.addSeparator();
    auto helpMenu = buildHelpMenu();
    addSupportMenuItems(helpMenu);
    menu.addSubMenu("Help", helpMenu);

    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(toolbar.getMenuTarget()));
}

void MainComponent::addSupportMenuItems(juce::PopupMenu& menu) {
    menu.addSeparator();
    menu.addSectionHeader("Support");
    menu.addItem("Export Diagnostics...", [this] { exportDiagnostics(); });
    menu.addItem("Check for Updates...", !updateCheckInFlight_.load(), false,
                 [this] { checkForUpdates(); });
}

void MainComponent::exportDiagnostics() {
    pluginrack::SupportCounters counters;
    counters.appVersion = kAppVersion;
    counters.platform = juce::SystemStats::getOperatingSystemName().toStdString();

    const auto latency = audioEngine.getLatencyReport();
    counters.latencyAvailable = latency.valid;
    if (latency.valid) {
        counters.sampleRate = latency.sampleRate;
        counters.inputBufferSize = latency.inputBufferSize;
        counters.outputBufferSize = latency.outputBufferSize;
        counters.inputLatencyMs = latency.inputDeviceMs;
        counters.outputLatencyMs = latency.outputDeviceMs;
        counters.pluginLatencyMs = latency.pluginMs;
        counters.fifoMs = latency.fifoMs;
        counters.totalLatencyMs = latency.totalMs;
        counters.deviceUnderruns = latency.underruns;
        counters.deviceOverruns = latency.overruns;
    }

    const auto fifo = audioEngine.getFifoDiagnostics();
    counters.fifoAvailable = true;
    counters.inputOverruns = fifo.inputOverruns;
    counters.inputUnderruns = fifo.inputUnderruns;
    counters.inputDroppedFrames = fifo.inputDroppedFrames;
    counters.outputUnderruns = fifo.outputUnderruns;
    counters.outputDroppedFrames = fifo.outputDroppedFrames;
    counters.outputLowWatermarks = fifo.outputLowWatermarks;
    counters.renderMisses = fifo.renderMisses;

    const auto render = audioEngine.getRenderTelemetry();
    counters.renderSamples = render.count;
    counters.renderP50Ms = render.renderP50Ms;
    counters.renderP95Ms = render.renderP95Ms;
    counters.renderP99Ms = render.renderP99Ms;
    counters.renderMaxMs = render.renderMaxMs;
    counters.telemetryRenderMisses = render.renderMisses;
    counters.oversizedBlocks = render.oversizedBlocks;
    counters.partialRenders = render.partialRenders;
    counters.nonFiniteScrubs = render.nonFiniteScrubs;

    const auto snapshot = audioEngine.getSupportSnapshot();
    counters.structureAvailable = true;
    counters.channels = snapshot.channels;
    counters.outputs = snapshot.outputs;
    counters.inserts = snapshot.inserts;
    counters.streamsGreen = snapshot.streamsGreen;
    counters.streamsYellow = snapshot.streamsYellow;
    counters.streamsRed = snapshot.streamsRed;

    const auto report = pluginrack::buildSupportReport(counters);
    fileChooser = std::make_unique<juce::FileChooser>(
        "Export Diagnostics",
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory)
            .getChildFile("PluginRack Diagnostics.txt"),
        "*.txt");
    juce::Component::SafePointer<MainComponent> safe(this);
    fileChooser->launchAsync(
        juce::FileBrowserComponent::saveMode
            | juce::FileBrowserComponent::canSelectFiles
            | juce::FileBrowserComponent::warnAboutOverwriting,
        [safe, report](const juce::FileChooser& chooser) {
            if (safe == nullptr) return;
            const auto file = chooser.getResult();
            if (file == juce::File{}) return;
            if (!file.replaceWithText(juce::String(report))) {
                safe->showError("Could not write the diagnostics file.");
                return;
            }
            juce::AlertWindow::showMessageBoxAsync(
                juce::MessageBoxIconType::InfoIcon, "Diagnostics exported",
                "Saved to " + file.getFullPathName()
                    + "\n\nThe report contains counters only: no audio, plugin state, logs or personal data.");
        });
}

void MainComponent::checkForUpdates() {
    if (updateCheckInFlight_.exchange(true)) return;
    if (updateCheck_ == nullptr) updateCheck_ = std::make_unique<UpdateCheck>();
    if (!updateCheck_->start()) updateCheckInFlight_.store(false);
}

void MainComponent::pollUpdateCheck() {
    if (updateCheck_ == nullptr) return;
    UpdateCheck::Result result;
    if (!updateCheck_->takeResult(result)) return;
    updateCheckInFlight_.store(false);

    const auto showInfo = [](const juce::String& message) {
        juce::AlertWindow::showMessageBoxAsync(
            juce::MessageBoxIconType::InfoIcon, "Check for Updates", message);
    };
    switch (result.outcome) {
        case UpdateCheck::Outcome::FetchError:
            showError("Could not check for updates. Check your internet connection or try again later.");
            return;
        case UpdateCheck::Outcome::TruncatedBody:
            showInfo("The update response was incomplete or too large. Try again later.");
            return;
        case UpdateCheck::Outcome::InvalidResponse:
            showInfo("The update response could not be read. Try again later.");
            return;
        case UpdateCheck::Outcome::NoStableRelease:
            showInfo("No stable release was found.");
            return;
        case UpdateCheck::Outcome::Ok:
            break;
    }

    const auto& release = result.release;
    const juce::String current = kAppVersion;
    if (!pluginrack::isNewerVersion(release.tag, kAppVersion)) {
        showInfo("PluginRack " + current + " is up to date.");
        return;
    }
    // The page comes from the compile-time prefix and validated tag only.
    const auto releaseUrl = pluginrack::releasePageUrl(release.tag);
    if (releaseUrl.empty()) {
        showInfo("The update response could not be read. Try again later.");
        return;
    }
    juce::AlertWindow::showOkCancelBox(
        juce::MessageBoxIconType::InfoIcon, "Update available",
        "PluginRack " + juce::String(release.tag) + " is available (you have "
            + current + ").\n\nNothing is downloaded or installed automatically.",
        "Open Release Page", "Later", nullptr,
        juce::ModalCallbackFunction::create([releaseUrl](int chosen) {
            if (chosen == 1)
                (void) juce::URL(juce::String(releaseUrl)).launchInDefaultBrowser();
        }));
}

void MainComponent::showAudioErrors() {
    const auto report = audioEngine.getLatencyReport();
    juce::StringArray lines;
    if (!report.valid) {
        lines.add("No output device open.");
    } else if ((report.underruns + report.overruns) > 0) {
        lines.add("Glitches: " + juce::String((juce::int64)report.overruns) + " overruns / "
                  + juce::String((juce::int64)report.underruns) + " underruns.");
    }
    const auto fifo = audioEngine.getFifoDiagnostics();
    if (fifo.inputUnderruns > 0 || fifo.inputOverruns > 0)
        lines.add("Input capture: " + juce::String((juce::int64)fifo.inputUnderruns)
                  + " underruns / " + juce::String((juce::int64)fifo.inputOverruns) + " overruns");
    if (fifo.outputLowWatermarks > 0 || fifo.renderMisses > 0)
        lines.add("Output safety: " + juce::String((juce::int64)fifo.outputLowWatermarks)
                  + " low-watermark events / " + juce::String((juce::int64)fifo.renderMisses)
                  + " render misses");
    for (const auto& [stripName, stripError] : audioEngine.getDeviceErrors())
        lines.add(stripName + ": " + stripError);
    if (lines.isEmpty()) lines.add("No audio errors.");
    showError(lines.joinIntoString("\n"));
}

bool MainComponent::refuseSaveWhileRestoring() {
    if (!audioEngine.isSceneRestoreActive()) return false;
    showError("The scene is still loading. Please try saving again in a moment.");
    return true;
}

bool MainComponent::refuseWriteInSafeMode() {
    if (!blocksSessionWrites()) return false;
    showError(safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
    return true;
}

void MainComponent::saveScene() {
    if (isController_) {
        showError("Scenes save on the main window.");
        return;
    }
    if (refuseWriteInSafeMode() || refuseSaveWhileRestoring()) return;
    juce::Component::SafePointer<MainComponent> safe(this);
    captureLiveSceneAsync([safe](pluginrack::Scene base, const CaptureMark& mark) mutable {
        if (safe == nullptr) return;
        const auto error = safe->writeActiveDocumentFromBase(base, true);
        if (error.isEmpty()) {
            safe->noteNamedSaveWritten(mark);
            return;
        }
        // One damaged snapshot must not make the whole save read-only. Find
        // the first scene that fails validation on its own and offer to drop
        // it; the remaining scenes keep saving.
        if (safe->activeSaveName_.isNotEmpty() && safe->scenes_.size() > 1) {
            int invalid = -1;
            juce::String detail;
            for (int i = 0; i < static_cast<int>(safe->scenes_.size()); ++i) {
                const auto merged = pluginrack::applySceneMix(
                    base, safe->scenes_[static_cast<std::size_t>(i)]);
                const auto errors = pluginrack::validate(merged);
                if (!errors.empty()) {
                    invalid = i;
                    detail = juce::String(errors.front().message);
                    break;
                }
            }
            if (invalid >= 0) {
                const auto sceneName =
                    juce::String(safe->scenes_[static_cast<std::size_t>(invalid)].name);
                juce::AlertWindow::showOkCancelBox(
                    juce::MessageBoxIconType::WarningIcon, "Snapshot cannot be saved",
                    "The snapshot \"" + sceneName + "\" is invalid: " + detail +
                        "\n\nDrop it and save the rest of this session?",
                    "Drop snapshot", "Cancel", nullptr,
                    juce::ModalCallbackFunction::create(
                        [safe, invalid, mark, base = std::move(base)](int confirmed) mutable {
                            if (confirmed != 1 || safe == nullptr) return;
                            if (invalid < 0 ||
                                invalid >= static_cast<int>(safe->scenes_.size()))
                                return;
                            safe->scenes_.erase(safe->scenes_.begin() + invalid);
                            if (safe->activeScene_ == invalid) safe->activeScene_ = -1;
                            else if (safe->activeScene_ > invalid) --safe->activeScene_;
                            if (safe->defaultScene_ == invalid) safe->defaultScene_ = 0;
                            else if (safe->defaultScene_ > invalid) --safe->defaultScene_;
                            if (safe->defaultScene_ >=
                                static_cast<int>(safe->scenes_.size()))
                                safe->defaultScene_ = 0;
                            const auto retry =
                                safe->writeActiveDocumentFromBase(std::move(base), true);
                            if (retry.isNotEmpty()) safe->showError(retry);
                            else {
                                safe->noteNamedSaveWritten(mark);
                                safe->refreshSceneSelector();
                                safe->refreshViews();
                            }
                        }));
                return;
            }
        }
        safe->showError(error);
    });
}

void MainComponent::saveSceneAs() {
    saveScenePrompt({});
}

void MainComponent::saveScenePrompt(const juce::String& initialName) {
    if (isController_) {
        showError("Scenes save on the main window.");
        return;
    }
    if (refuseWriteInSafeMode() || refuseSaveWhileRestoring()) return;
    const bool hasActive = activeSaveName_.isNotEmpty();
    auto* w = new juce::AlertWindow(
        "Save Scene",
        hasActive ? "Keep \"" + activeSaveName_ +
                        "\" to overwrite it, or enter a new name to save a new save."
                  : "Enter a name for this save.",
        juce::MessageBoxIconType::QuestionIcon);
    w->addTextEditor("name", initialName, "Save name");
    w->addButton("Save", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    juce::Component::SafePointer<MainComponent> safe(this);
    w->enterModalState(true, juce::ModalCallbackFunction::create([safe, w](int result) {
        if (result == 1 && safe != nullptr) {
            const auto typedName = w->getTextEditorContents("name").trim();
            juce::String clean;
            if (const auto error = SceneBridge::checkSaveName(typedName, clean);
                error.isNotEmpty()) {
                safe->showError(error);
                delete w;
                return;
            }
            if (safe->activeSaveName_.isNotEmpty() &&
                clean.equalsIgnoreCase(safe->activeSaveName_)) {
                // Unchanged name: overwrite the loaded save, live mix included.
                safe->captureLiveSceneAsync(
                    [safe](pluginrack::Scene base, const CaptureMark& mark) mutable {
                        if (safe == nullptr) return;
                        const auto error =
                            safe->writeActiveDocumentFromBase(std::move(base), true);
                        if (error.isNotEmpty()) {
                            safe->showError(error);
                            return;
                        }
                        safe->noteNamedSaveWritten(mark);
                        safe->router.refreshViews();
                    });
                delete w;
                return;
            }
            const auto write = [safe, clean] {
                if (safe == nullptr) return;
                safe->captureLiveSceneAsync(
                    [safe, clean](pluginrack::Scene base, const CaptureMark& mark) mutable {
                        if (safe == nullptr) return;
                        // A save taken from a loaded save keeps its snapshots.
                        // From an untitled session it starts with one Default
                        // from the live mix.
                        pluginrack::SceneDocument document;
                        document.name = clean.toStdString();
                        document.base = std::move(base);
                        if (safe->activeSaveName_.isNotEmpty()) {
                            document.scenes = safe->scenes_;
                            for (auto& scene : document.scenes)
                                scene = pluginrack::pruneSceneMix(document.base,
                                                                 std::move(scene));
                        }
                        if (document.scenes.empty()) {
                            document.scenes.push_back(
                                pluginrack::captureSceneMix(document.base, "Default"));
                            document.defaultScene = 0;
                            document.activeScene = 0;
                        } else {
                            if (safe->activeScene_ >= 0 &&
                                safe->activeScene_ <
                                    static_cast<int>(document.scenes.size())) {
                                auto& current =
                                    document.scenes[static_cast<std::size_t>(
                                        safe->activeScene_)];
                                current = pluginrack::captureSceneMix(
                                    document.base, current.name);
                            }
                            document.defaultScene = std::clamp(
                                safe->defaultScene_, 0,
                                static_cast<int>(document.scenes.size()) - 1);
                            document.activeScene =
                                safe->activeScene_ >= 0 &&
                                        safe->activeScene_ <
                                            static_cast<int>(document.scenes.size())
                                    ? safe->activeScene_
                                    : document.defaultScene;
                        }
                        const auto error =
                            SceneBridge::saveDocumentNamed(document, clean);
                        if (error.isNotEmpty()) {
                            safe->showError(error);
                            return;
                        }
                        safe->activeSaveName_ = clean;
                        safe->scenes_ = std::move(document.scenes);
                        safe->activeScene_ = document.activeScene;
                        safe->defaultScene_ = document.defaultScene;
                        safe->noteNamedSaveWritten(mark);
                        safe->refreshSceneSelector();
                        safe->router.refreshSavesView();
                        safe->refreshViews();
                    });
            };
            // Same guard as toolbar Save: an existing name is overwritten
            // only after the user confirms it, and the warning says how many
            // snapshots the overwrite destroys.
            if (SceneBridge::getSaveFile(clean).existsAsFile()) {
                int existingScenes = 0;
                const auto text = SceneBridge::getSaveFile(clean).loadFileAsString();
                const auto parsed = pluginrack::fromJsonDocument(text.toStdString());
                if (parsed.document.has_value())
                    existingScenes = static_cast<int>(parsed.document->scenes.size());
                const juce::String countNote =
                    existingScenes > 0
                        ? " and its " + juce::String(existingScenes) + " snapshot" +
                              (existingScenes == 1 ? "" : "s")
                        : juce::String();
                juce::AlertWindow::showOkCancelBox(
                    juce::MessageBoxIconType::QuestionIcon, "Overwrite save",
                    "A save named \"" + clean + "\" already exists" + countNote +
                        ". Overwrite it?",
                    "Overwrite Save", "Cancel", nullptr,
                    juce::ModalCallbackFunction::create(
                        [write](int confirmed) { if (confirmed == 1) write(); }));
            } else {
                write();
            }
        }
        delete w;
    }), false);
}

void MainComponent::captureSnapshot() {
    if (isController_) {
        showError("Scenes save on the main window.");
        return;
    }
    if (refuseWriteInSafeMode() || refuseSaveWhileRestoring()) return;
    if (activeSaveName_.isEmpty()) {
        showError("Save this session under a name before capturing snapshots.");
        return;
    }
    if (audioEngine.getChannels().empty() || audioEngine.getOutputs().empty()) {
        showError("Audio is still starting up. Please try the snapshot again in a moment.");
        return;
    }
    juce::Component::SafePointer<MainComponent> safe(this);
    captureLiveSceneAsync([safe](pluginrack::Scene live, const CaptureMark& mark) {
        if (safe != nullptr) safe->captureSnapshotWithLive(std::move(live), mark);
    });
}

void MainComponent::captureSnapshotWithLive(pluginrack::Scene liveScene, const CaptureMark& mark) {
    if (isController_) {
        showError("Scenes save on the main window.");
        return;
    }
    if (refuseWriteInSafeMode()) return;
    auto live = std::make_shared<pluginrack::Scene>(std::move(liveScene));
    auto* w = new juce::AlertWindow(
        "Snapshot", "Name this mix. A scene with the same name is replaced.",
        juce::MessageBoxIconType::QuestionIcon);
    juce::String suggested = "Scene " + juce::String(scenes_.size() + 1);
    for (int suffix = 2; suffix < 1000; ++suffix) {
        const auto candidateKey = pluginrack::sceneNameKey(suggested.toStdString());
        const bool used = std::any_of(
            scenes_.begin(), scenes_.end(), [&](const pluginrack::Scene& scene) {
                return pluginrack::sceneNameKey(scene.name) == candidateKey;
            });
        if (!used) break;
        suggested = "Scene " + juce::String(static_cast<int>(scenes_.size()) + suffix);
    }
    w->addTextEditor("name", suggested, "Scene name");
    w->addButton("Capture", 1, juce::KeyPress(juce::KeyPress::returnKey));
    w->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    juce::Component::SafePointer<MainComponent> safe(this);
    w->enterModalState(true, juce::ModalCallbackFunction::create([safe, w, live, mark](int result) {
        if (result != 1 || safe == nullptr) {
            delete w;
            return;
        }
        auto name = w->getTextEditorContents("name").trim();
        delete w;
        if (name.isEmpty()) {
            safe->showError("Please enter a scene name.");
            return;
        }
        if (pluginrack::sceneNameLength(name.toStdString())
            > pluginrack::kMaxSceneDocumentNameLength) {
            safe->showError("Scene names must be 64 characters or fewer.");
            return;
        }

        const std::string sceneName = name.toStdString();
        const auto key = pluginrack::sceneNameKey(sceneName);
        int existing = -1;
        for (int i = 0; i < static_cast<int>(safe->scenes_.size()); ++i) {
            if (pluginrack::sceneNameKey(safe->scenes_[static_cast<std::size_t>(i)].name) == key) {
                existing = i;
                break;
            }
        }

        auto removalConfirmed = std::make_shared<bool>(false);
        auto capture = std::make_shared<std::function<void()>>();
        std::weak_ptr<std::function<void()>> weakCapture = capture;
        *capture = [safe, sceneName, key, removalConfirmed, weakCapture, live, mark] {
            if (safe == nullptr) return;
            // A snapshot changes only the scene list. The base (devices, input
            // mapping, audio tuning) comes from the stored save, so pressing
            // Snapshot cannot silently rewrite it.
            juce::String error;
            auto document = SceneBridge::loadDocumentNamed(safe->activeSaveName_, error);
            if (!document.has_value()) {
                safe->showError(error.isNotEmpty() ? error
                                                   : juce::String("That save could not be read."));
                return;
            }

            // The save's base is what comes back on load. If a strip was
            // deleted from the live rig, keep the base in step; otherwise the
            // next load resurrects it. Ask first because scenes that use the
            // strip will lose that part of their mix.
            const auto removed = removedTopology(document->base, *live);
            if (removed.any() && !*removalConfirmed) {
                *removalConfirmed = true;
                juce::AlertWindow::showOkCancelBox(
                    juce::MessageBoxIconType::WarningIcon, "Remove deleted strips?",
                    "This save still contains " + removed.summary() +
                        " that no longer exist in the live rig. Remove them from the save? " +
                        "Scenes that use them will lose those strips.",
                    "Remove", "Cancel", nullptr,
                    // The prompt outlives the dialog that owned this capture, so
                    // it has to hold it: a weak reference left Remove doing nothing.
                    juce::ModalCallbackFunction::create(
                        [run = weakCapture.lock()](int confirmed) {
                            if (confirmed == 1 && run != nullptr) (*run)();
                        }));
                return;
            }
            if (*removalConfirmed) mirrorTopology(document->base, *live);

            // A strip added since the save was written is not in its base yet.
            // Add it there, so Snapshot can extend the save without a Save that
            // would overwrite the scene the user wants to keep.
            auto addMissingStrips = [&](auto& baseStrips, const auto& liveStrips,
                                        auto& baseRoutes, auto& liveRoutes) {
                for (const auto& strip : liveStrips) {
                    const bool known = std::any_of(
                        baseStrips.begin(), baseStrips.end(),
                        [&](const auto& candidate) { return candidate.id == strip.id; });
                    if (known) continue;
                    baseStrips.push_back(strip);
                }
                for (const auto& route : liveRoutes) {
                    const bool known = std::any_of(
                        baseRoutes.begin(), baseRoutes.end(), [&](const auto& candidate) {
                            return candidate.channelId == route.channelId &&
                                   candidate.outputId == route.outputId;
                        });
                    if (!known) baseRoutes.push_back(route);
                }
            };
            addMissingStrips(document->base.channels, live->channels,
                             document->base.routes, live->routes);
            addMissingStrips(document->base.outputs, live->outputs,
                             document->base.routes, live->routes);
            for (const auto& liveBus : live->buses) {
                const bool known = std::any_of(
                    document->base.buses.begin(), document->base.buses.end(),
                    [&](const pluginrack::Bus& candidate) { return candidate.id == liveBus.id; });
                if (!known) document->base.buses.push_back(liveBus);
            }
            // A row added to a known strip since the save is not in the base
            // yet. Sync the strip topology (chain, slots, effect rows) so a
            // patch landing on a new row validates against the base instead
            // of being pruned as a missing row. Names, gains, devices and
            // input mappings are the saved rig and stay untouched.
            const auto syncStripTopology = [&](auto& baseStrip, const auto& liveStrip) {
                baseStrip.chain = liveStrip.chain;
                baseStrip.inserts = liveStrip.inserts;
                baseStrip.effects = liveStrip.effects;
                baseStrip.multibandEffects = liveStrip.multibandEffects;
                baseStrip.deEsserEffects = liveStrip.deEsserEffects;
                baseStrip.limiterEffects = liveStrip.limiterEffects;
                baseStrip.feedbackSuppressorEffects = liveStrip.feedbackSuppressorEffects;
                baseStrip.spectralDenoiserEffects = liveStrip.spectralDenoiserEffects;
                baseStrip.generatorEffects = liveStrip.generatorEffects;
                baseStrip.saturationEffects = liveStrip.saturationEffects;
                baseStrip.reverbEffects = liveStrip.reverbEffects;
                baseStrip.delayEffects = liveStrip.delayEffects;
            };
            // A row the live rig deleted can strand a saved cable that names
            // it. Retarget those taps to the live delete-path fallbacks so
            // the base still validates after the sync above.
            const auto strandedIn = [&](const pluginrack::Tap& tap,
                                        const std::vector<pluginrack::ChainItem>& chain) {
                return tap.kind == pluginrack::Tap::Kind::Item
                    && pluginrack::firstChainItemIndex(chain, tap) < 0;
            };
            const auto syncKnownStrips = [&](auto& baseStrips, const auto& liveStrips,
                                             auto repairEdges) {
                for (const auto& liveStrip : liveStrips) {
                    for (auto& baseStrip : baseStrips) {
                        if (baseStrip.id != liveStrip.id) continue;
                        syncStripTopology(baseStrip, liveStrip);
                        repairEdges(baseStrip);
                        break;
                    }
                }
            };
            syncKnownStrips(document->base.channels, live->channels,
                            [&](const pluginrack::Channel& channel) {
                                for (auto& route : document->base.routes) {
                                    if (route.channelId == channel.id
                                        && strandedIn(route.tap, channel.chain))
                                        route.tap.kind = pluginrack::Tap::Kind::Output;
                                }
                                for (auto& send : document->base.busSends) {
                                    if (send.channelId == channel.id
                                        && strandedIn(send.tap, channel.chain))
                                        send.tap.kind = pluginrack::Tap::Kind::Output;
                                }
                            });
            syncKnownStrips(document->base.outputs, live->outputs,
                            [&](const pluginrack::Output& output) {
                                for (auto& route : document->base.routes) {
                                    if (route.outputId == output.id
                                        && strandedIn(route.destTap, output.chain))
                                        route.destTap.kind = pluginrack::Tap::Kind::Input;
                                }
                                for (auto& send : document->base.busRoutes) {
                                    if (send.outputId == output.id
                                        && strandedIn(send.destTap, output.chain))
                                        send.destTap.kind = pluginrack::Tap::Kind::Input;
                                }
                            });
            syncKnownStrips(document->base.buses, live->buses,
                            [&](const pluginrack::Bus& bus) {
                                for (auto& send : document->base.busSends) {
                                    if (send.busId == bus.id
                                        && strandedIn(send.destTap, bus.chain))
                                        send.destTap.kind = pluginrack::Tap::Kind::Input;
                                }
                                for (auto& route : document->base.busRoutes) {
                                    if (route.busId == bus.id
                                        && strandedIn(route.tap, bus.chain))
                                        route.tap.kind = pluginrack::Tap::Kind::Output;
                                }
                                for (auto& send : document->base.busBusSends) {
                                    if (send.toBusId == bus.id
                                        && strandedIn(send.destTap, bus.chain))
                                        send.destTap.kind = pluginrack::Tap::Kind::Input;
                                    if (send.fromBusId == bus.id
                                        && strandedIn(send.tap, bus.chain))
                                        send.tap.kind = pluginrack::Tap::Kind::Output;
                                }
                            });
            for (const auto& liveSend : live->busSends) {
                const bool known = std::any_of(
                    document->base.busSends.begin(), document->base.busSends.end(),
                    [&](const pluginrack::BusSend& candidate) {
                        return candidate.channelId == liveSend.channelId &&
                               candidate.busId == liveSend.busId;
                    });
                if (!known) document->base.busSends.push_back(liveSend);
            }
            for (const auto& liveRoute : live->busRoutes) {
                const bool known = std::any_of(
                    document->base.busRoutes.begin(), document->base.busRoutes.end(),
                    [&](const pluginrack::BusRoute& candidate) {
                        return candidate.busId == liveRoute.busId &&
                               candidate.outputId == liveRoute.outputId;
                    });
                if (!known) document->base.busRoutes.push_back(liveRoute);
            }
            for (const auto& liveSend : live->busBusSends) {
                const bool known = std::any_of(
                    document->base.busBusSends.begin(), document->base.busBusSends.end(),
                    [&](const pluginrack::BusBusSend& candidate) {
                        return candidate.fromBusId == liveSend.fromBusId &&
                               candidate.toBusId == liveSend.toBusId;
                    });
                // Same rule as the recall merge: a live edge that would close
                // a cycle against the stored edges is dropped, or the next
                // save would fail validation.
                if (!known && !pluginrack::busBusEdgeClosesCycle(
                                  document->base.busBusSends, liveSend.fromBusId,
                                  liveSend.toBusId))
                    document->base.busBusSends.push_back(liveSend);
            }

            // Deleting a strip from the base must also clean the scenes that
            // used it, or the save would fail validation after the removal.
            for (auto& stored : document->scenes)
                stored = pluginrack::pruneSceneMix(document->base, stored);

            auto mix = pluginrack::captureSceneMix(*live, sceneName);
            mix = pluginrack::pruneSceneMix(document->base, std::move(mix));

            // Resolve the target against the document just loaded, not the
            // in-memory list: normalization or another window may have changed
            // the order since the replace prompt appeared.
            int index = -1;
            for (int i = 0; i < static_cast<int>(document->scenes.size()); ++i) {
                if (pluginrack::sceneNameKey(document->scenes[static_cast<std::size_t>(i)].name) ==
                    key) {
                    index = i;
                    break;
                }
            }
            if (index >= 0) {
                document->scenes[static_cast<std::size_t>(index)] = mix;
            } else {
                if (document->scenes.size() >= pluginrack::kMaxSceneDocumentScenes) {
                    safe->showError("This save already holds " +
                                    juce::String(pluginrack::kMaxSceneDocumentScenes) +
                                    " scenes. Delete one before adding another.");
                    return;
                }
                document->scenes.push_back(mix);
                index = static_cast<int>(document->scenes.size()) - 1;
            }
            document->activeScene = index;
            if (document->defaultScene < 0 ||
                document->defaultScene >= static_cast<int>(document->scenes.size())) {
                document->defaultScene = 0;
            }

            error = SceneBridge::saveDocumentNamed(*document, safe->activeSaveName_);
            if (error.isNotEmpty()) {
                safe->showError(error);
                return;
            }
            safe->scenes_ = std::move(document->scenes);
            safe->activeScene_ = index;
            safe->defaultScene_ = document->defaultScene;
            // The new scene mirrors the live mix. Devices, names and audio
            // settings are not part of one: changes to those still need a Save.
            safe->noteNamedSaveWritten(mark);
            safe->namedSaveDirty_ = !pluginrack::sameSessionSetup(document->base, *live);
            safe->refreshSceneSelector();
            safe->router.refreshSavesView();
            safe->refreshViews();
        };

        if (existing >= 0) {
            juce::AlertWindow::showOkCancelBox(
                juce::MessageBoxIconType::QuestionIcon, "Replace snapshot",
                "\"" + name + "\" already exists in this save. Replace it?",
                "Replace", "Cancel", nullptr,
                juce::ModalCallbackFunction::create(
                    [capture](int confirmed) { if (confirmed == 1) (*capture)(); }));
            return;
        }
        (*capture)();
    }), false);
}

juce::String MainComponent::writeActiveDocument(bool updateActiveScene) {
    if (!second_window::canWriteFrom(!isController_))
        return juce::String("Scenes save on the main window.");
    if (blocksSessionWrites())
        return juce::String(safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
    return writeActiveDocumentFromBase(audioEngine.makeScene(), updateActiveScene);
}

void MainComponent::captureLiveSceneAsync(
    std::function<void(pluginrack::Scene, const CaptureMark&)> done) {
    CaptureMark mark;
    mark.structureRevision = audioEngine.getStructureRevision();
    mark.pluginRevision = audioEngine.getPluginEditRevision();
    auto partial = audioEngine.makeScene(false);
    mark.structure = autosave::fingerprintOf(partial);
    auto* progress = new juce::AlertWindow(
        "Saving", "Capturing plugin settings...", juce::MessageBoxIconType::NoIcon);
    progress->enterModalState(true, nullptr, false);
    audioEngine.captureScenePluginStates(
        std::move(partial),
        [progress, mark, done = std::move(done)](pluginrack::Scene scene) mutable {
            progress->exitModalState(0);
            delete progress;
            if (done) done(std::move(scene), mark);
        });
}

juce::String MainComponent::writeActiveDocumentFromBase(pluginrack::Scene base,
                                                        bool updateActiveScene) {
    if (!second_window::canWriteFrom(!isController_))
        return juce::String("Scenes save on the main window.");
    if (blocksSessionWrites())
        return juce::String(safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
    pluginrack::SceneDocument document = makeDocumentForWrite(std::move(base));

    std::optional<pluginrack::Scene> updated;
    if (updateActiveScene && !scenes_.empty() && activeScene_ >= 0 &&
        activeScene_ < static_cast<int>(scenes_.size())) {
        const auto& current = scenes_[static_cast<std::size_t>(activeScene_)];
        updated = pluginrack::captureSceneMix(document.base, current.name);
        if (activeScene_ < static_cast<int>(document.scenes.size()))
            document.scenes[static_cast<std::size_t>(activeScene_)] = *updated;
    }

    const auto error = activeSaveName_.isEmpty()
                           ? SceneBridge::saveDocumentLast(document)
                           : SceneBridge::saveDocumentNamed(document, activeSaveName_);
    if (error.isNotEmpty()) return error;

    if (activeSaveName_.isEmpty()) {
        // The autosave always owns exactly one Default mirroring this write.
        scenes_ = std::move(document.scenes);
        activeScene_ = document.activeScene;
    } else if (updated.has_value() && activeScene_ < static_cast<int>(scenes_.size())) {
        scenes_[static_cast<std::size_t>(activeScene_)] = std::move(*updated);
    }
    router.refreshSavesView();
    return {};
}

pluginrack::SceneDocument MainComponent::makeAutosaveDocument(pluginrack::Scene base) const {
    pluginrack::SceneDocument document;
    document.name = "Autosave";
    document.sourceSave = activeSaveName_.toStdString();
    document.base = std::move(base);
    document.scenes.push_back(pluginrack::captureSceneMix(document.base, "Default"));
    document.defaultScene = 0;
    document.activeScene = 0;
    return document;
}

pluginrack::SceneDocument MainComponent::makeDocumentForWrite(pluginrack::Scene base) const {
    pluginrack::SceneDocument document;
    document.name = (activeSaveName_.isNotEmpty() ? activeSaveName_ : juce::String("Untitled"))
                        .toStdString();
    document.base = std::move(base);
    if (activeSaveName_.isEmpty()) {
        document.scenes.clear();
        document.scenes.push_back(
            pluginrack::captureSceneMix(document.base, "Default"));
        document.defaultScene = 0;
        document.activeScene = 0;
        return document;
    }
    document.scenes = scenes_;
    for (auto& scene : document.scenes)
        scene = pluginrack::pruneSceneMix(document.base, std::move(scene));
    document.activeScene = activeScene_;
    document.defaultScene = std::clamp(
        defaultScene_, 0, std::max(0, static_cast<int>(document.scenes.size()) - 1));
    return document;
}

void MainComponent::refreshSceneSelector() {
    juce::StringArray names;
    for (const auto& scene : scenes_) names.add(scene.name);
    toolbar.setScenes(names, activeScene_);
    toolbar.setSnapshotEnabled(activeSaveName_.isNotEmpty() && !isController_
                               && !blocksSessionWrites());
    // Only the loaded save's selected snapshot carries the ACTIVE marker; a
    // save's last-written active index is not necessarily live now.
    router.setLiveScene(activeSaveName_, activeScene_);
    if (onSceneListChanged) onSceneListChanged();
}

void MainComponent::adoptDocumentForName(const juce::String& name) {
    juce::String error;
    auto document = SceneBridge::loadDocumentNamed(name, error);
    if (!document.has_value()) {
        // Never leave another save's scenes under this save's name: the next
        // Snapshot or Save would write them into it.
        scenes_.clear();
        activeScene_ = -1;
        defaultScene_ = 0;
        activeSaveName_.clear();
        refreshSceneSelector();
        return;
    }
    scenes_ = std::move(document->scenes);
    activeScene_ = document->activeScene;
    defaultScene_ = document->defaultScene;
    refreshSceneSelector();
}

void MainComponent::adoptLastDocument() {
    juce::String error;
    auto document = SceneBridge::loadDocumentLast(error);
    if (!document.has_value()) {
        scenes_.clear();
        activeScene_ = -1;
        defaultScene_ = 0;
        activeSaveName_.clear();
        refreshSceneSelector();
        return;
    }
    scenes_ = std::move(document->scenes);
    activeScene_ = document->activeScene;
    defaultScene_ = document->defaultScene;
    refreshSceneSelector();
}

SceneBridge::SessionUndo MainComponent::captureUndoState(pluginrack::Scene scene) const {
    SceneBridge::SessionUndo undo;
    undo.scene = std::move(scene);
    undo.saveName = activeSaveName_;
    undo.scenes = scenes_;
    undo.activeScene = activeScene_;
    undo.defaultScene = defaultScene_;
    undo.namedSaveDirty = namedSaveDirty_;
    return undo;
}

namespace {
// A snapshot recalled from a save other than the active one brings that save's
// strips, but it still must not move the user's audio devices. Copy the live
// device selection, input mapping, sample rate, buffer and audio tuning onto
// the target wherever the strip ids match.
void carryLiveDevices(pluginrack::Scene& target, const pluginrack::Scene& live) {
    target.sampleRate = live.sampleRate;
    target.bufferFrames = live.bufferFrames;
    target.audio = live.audio;
    for (auto& channel : target.channels) {
        const auto match = std::find_if(live.channels.begin(), live.channels.end(),
                                        [&channel](const pluginrack::Channel& candidate) {
                                            return candidate.id == channel.id;
                                        });
        if (match == live.channels.end()) continue;
        channel.sourceKind = match->sourceKind;
        channel.sourceDeviceId = match->sourceDeviceId;
        channel.playbackFile = match->playbackFile;
        channel.playbackLoop = match->playbackLoop;
        channel.inputChannels = match->inputChannels;
    }
    for (auto& output : target.outputs) {
        const auto match = std::find_if(live.outputs.begin(), live.outputs.end(),
                                        [&output](const pluginrack::Output& candidate) {
                                            return candidate.id == output.id;
                                        });
        if (match == live.outputs.end()) continue;
        output.kind = match->kind;
        output.deviceId = match->deviceId;
        output.firstChannel = match->firstChannel;
    }
}

} // namespace

void MainComponent::loadExampleRig(const guide::ExampleRig& example) {
    const auto request = guide::exampleRequest(
        isController_, blocksSessionWrites(), audioEngine.isSceneRestoreActive());
    if (request == guide::ExampleRequest::RefuseController) {
        showError("Example rigs load on the main window.");
        return;
    }
    if (request == guide::ExampleRequest::RefuseWriteBlocked) {
        // Chosen: refuse, because an example replaces the session and clears
        // its save identity while autosave is disabled. It stays allowed
        // whenever session writes are allowed.
        showError(juce::String("Loading an example replaces this session, so it is "
                               "disabled now. ")
                  + safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
        return;
    }
    if (request == guide::ExampleRequest::RefuseLoading) {
        showError("A scene is still loading. Please try the example again in a moment.");
        return;
    }
    // Keep the devices that are already open: the example only decides the mix,
    // and its outputs are muted, so an unmapped strip simply stays silent.
    auto target = example.scene;
    carryLiveDevices(target, audioEngine.makeScene(false));
    // An example always describes live inputs: a recorded track carried from
    // the old session would turn "Mic" into a file player. A mapping that does
    // not fit the example's layout, or asks for more inputs than the device
    // exposes, would fail validation or leave the strip asking for silence.
    for (auto& channel : target.channels) {
        channel.sourceKind = pluginrack::SourceKind::Hardware;
        channel.playbackFile.clear();
        channel.playbackLoop = false;
        const int available =
            audioEngine.getChannelDeviceState(channel.id).availableInputs;
        if (channel.layout == pluginrack::ChannelLayout::Mono) {
            int input = channel.inputChannels.empty() ? 0 : channel.inputChannels[0];
            if (available > 0) input = juce::jlimit(0, available - 1, input);
            channel.inputChannels = {input};
            continue;
        }
        int a = channel.inputChannels.empty() ? 0 : channel.inputChannels[0];
        int b = channel.inputChannels.size() > 1 ? channel.inputChannels[1] : 1;
        if (available > 0) {
            a = juce::jlimit(0, available - 1, a);
            b = juce::jlimit(0, available - 1, b);
        }
        // A stereo strip still needs two distinct indexes; on a single-input
        // device the second one stays silent and is reported missing.
        if (a == b) b = a == 0 ? 1 : 0;
        channel.inputChannels = {a, b};
    }
    if (const auto errors = pluginrack::validate(target); !errors.empty()) {
        showError("The example does not fit this rig: "
                  + juce::String(errors.front().message));
        return;
    }
    juce::Component::SafePointer<MainComponent> safe(this);
    juce::AlertWindow::showOkCancelBox(
        juce::MessageBoxIconType::QuestionIcon,
        "Load " + juce::String(example.name) + " example?",
        "This replaces the live rig with the example. Every output starts muted, "
        "so nothing is heard until you unmute one.\n\n"
        "Your current rig and save identity stay available as one-level undo: "
        "Scene > Restore Scene Before Last Load.",
        "Load example", "Cancel", nullptr,
        juce::ModalCallbackFunction::create([safe, target](int confirmed) mutable {
            if (confirmed != 1 || safe == nullptr) return;
            // The same staged restore (and undo capture) a save load uses.
            const auto error = safe->applySceneAsync(
                std::move(target), /*openDevicesNow=*/true,
                [safe](const juce::String& pluginErrors) {
                    if (safe == nullptr) return;
                    // Cancelled: the previous rig, identity, snapshots, dirty
                    // state and undo entry are all left untouched.
                    if (!SceneBridge::rigWasReplaced(pluginErrors)) return;
                    // An example is not a stored save: Save must ask for a name
                    // instead of overwriting the one that was loaded. The undo
                    // entry captured above still holds that identity.
                    safe->activeSaveName_.clear();
                    safe->scenes_.clear();
                    safe->activeScene_ = -1;
                    safe->defaultScene_ = 0;
                    safe->namedSaveDirty_ = false;
                    safe->refreshSceneSelector();
                    safe->router.refreshSavesView();
                    if (pluginErrors.isNotEmpty())
                        safe->showError("The example loaded, but some plugins could not "
                                        "be restored:\n" + pluginErrors);
                });
            if (error.isNotEmpty()) safe->showError(error);
        }));
}

void MainComponent::recallScene(int index) {
    const auto error = recallSceneAt(index, {});
    if (error.isNotEmpty()) reportNotStarted(error, {});
}

void MainComponent::reportNotStarted(const juce::String& error,
                                     const std::function<void(const juce::String&)>& onFinished) {
    // The selector already moved to the snapshot that was picked. Left there,
    // picking it again would do nothing.
    refreshSceneSelector();
    if (onFinished) onFinished(SceneBridge::kNotStarted + error);
    else showError(error);
}

juce::String MainComponent::recallSceneAt(int index, std::function<void(const juce::String&)> onFinished) {
    if (index < 0 || index >= static_cast<int>(scenes_.size())) return "That snapshot no longer exists.";
    if (audioEngine.isSceneRestoreActive())
        return "The scene is still loading. Please try again in a moment.";
    if (namedSaveDirty_ && !suppressRecallDirtyPrompt_ && index != activeScene_) {
        juce::Component::SafePointer<MainComponent> safe(this);
        const auto sceneName = juce::String(scenes_[static_cast<std::size_t>(index)].name);
        auto finished = std::move(onFinished);
        juce::AlertWindow::showOkCancelBox(
            juce::MessageBoxIconType::WarningIcon, "Unsaved changes",
            "The live mix has changes that are not in the active snapshot. "
            "Recalling \"" + sceneName + "\" discards them.\n\nRecall anyway?",
            "Discard and recall", "Cancel", nullptr,
            juce::ModalCallbackFunction::create(
                [safe, index, finished = std::move(finished)](int confirmed) mutable {
                    if (safe == nullptr) return;
                    if (confirmed != 1) {
                        safe->refreshSceneSelector();
                        if (finished) finished(SceneBridge::kRecallCancelled);
                        return;
                    }
                    safe->suppressRecallDirtyPrompt_ = true;
                    const auto error = safe->recallSceneAt(index, finished);
                    safe->suppressRecallDirtyPrompt_ = false;
                    if (error.isNotEmpty()) safe->reportNotStarted(error, finished);
                }));
        return {};
    }
    // Device fields come from the live rig at this moment, never from the
    // stored scene, so recall cannot change a device, input mapping, sample
    // rate or buffer. A layout the live mapping cannot feed is refused here,
    // before anything audible changes, so the next save still validates.
    const auto current = audioEngine.makeScene();
    auto mergeResult = pluginrack::tryApplySceneMix(
        current, scenes_[static_cast<std::size_t>(index)]);
    if (!mergeResult.errors.empty()) {
        return "Scene \"" + juce::String(scenes_[static_cast<std::size_t>(index)].name) +
               "\" was not recalled: " +
               juce::String(mergeResult.errors.front().message);
    }
    auto target = std::move(*mergeResult.scene);
    const auto diff = pluginrack::diffSceneMix(current, target);
    if (!diff.structural && !diff.valuesChanged) {
        // No audible difference: selecting the scene must not rebuild plugins.
        activeScene_ = index;
        namedSaveDirty_ = false;
        refreshSceneSelector();
        if (isController_ && peer_ != nullptr) peer_->mirrorRecallFrom(*this);
        if (onFinished) onFinished({});
        return {};
    }
    if (!diff.structural) {
        // Value-only recall: the same plugin instances stay alive, so delay and
        // reverb tails, editors and latency readings survive. This is the
        // common fader/pan/EQ/plugin-knob case and needs no staged restore.
        sessionUndo_.commit(captureUndoState(current));
        const auto valueError = audioEngine.applySceneValues(target, current);
        activeScene_ = index;
        // The recalled mix is the new live state; if the process dies before
        // the next edit, crash recovery must restore it, not the pre-recall mix.
        noteRigReplaced();
        armSessionAutosave();
        namedSaveDirty_ = false;
        refreshSceneSelector();
        if (isController_ && peer_ != nullptr) peer_->mirrorRecallFrom(*this);
        refreshViews(/*rebuildMixer=*/false);
        if (valueError.isNotEmpty()) {
            showError("Scene \"" + juce::String(scenes_[static_cast<std::size_t>(index)].name) +
                      "\" was recalled, but some plugin settings could not be applied:\n" +
                      valueError);
        }
        if (onFinished) onFinished(valueError);
        return {};
    }
    const std::string sceneName = scenes_[static_cast<std::size_t>(index)].name;
    juce::Component::SafePointer<MainComponent> safe(this);

    // Pre-flight: a missing plugin file should be a choice before the rig is
    // swapped, not an error afterwards. Only inserts that are not already live
    // are checked; a plugin that is playing now stays.
    juce::StringArray missing;
    auto checkInserts = [&](const auto& targetStrips, const auto& liveStrips) {
        for (const auto& wantedStrip : targetStrips) {
            const auto live = std::find_if(
                liveStrips.begin(), liveStrips.end(),
                [&](const auto& strip) { return strip.id == wantedStrip.id; });
            for (const auto& slot : wantedStrip.inserts) {
                if (slot.pluginPath.empty()) continue;
                const bool alreadyLive = live != liveStrips.end() &&
                    std::any_of(live->inserts.begin(), live->inserts.end(),
                                [&](const auto& current) {
                                    return current.id == slot.id &&
                                           current.pluginPath == slot.pluginPath &&
                                           current.pluginUniqueId == slot.pluginUniqueId;
                                });
                if (alreadyLive) continue;
                if (juce::File(juce::String(slot.pluginPath)).existsAsFile()) continue;
                missing.add(juce::String(slot.pluginName.empty() ? slot.pluginPath
                                                                 : slot.pluginName));
            }
        }
    };
    checkInserts(target.channels, current.channels);
    checkInserts(target.outputs, current.outputs);
    checkInserts(target.buses, current.buses);

    // Keep the pre-recall snapshot for the undo slot and the engine's strip
    // reuse comparison, so a structural recall does one state sweep, not three.
    auto previous = std::make_shared<pluginrack::Scene>(current);
    auto cancelFinished = onFinished;
    auto runRecall = [safe, index, sceneName, previous,
                      finished = std::move(onFinished)](pluginrack::Scene scene) mutable {
        if (safe == nullptr) return;
        const auto finishedCopy = finished;
        safe->recallInProgress_.store(true);
        safe->toolbar.setRestoreActive(true);
        safe->toolbar.setClockText("Loading scene...", true);
        // openDevicesNow=false: a recall never reopens devices or changes the
        // clock/sample rate. The staged restore carries the live streams over.
        const auto startError = safe->applySceneAsync(
            std::move(scene), false,
            [safe, index, sceneName,
             finished = std::move(finished)](const juce::String& pluginErrors) mutable {
                if (safe == nullptr) return;
                safe->recallInProgress_.store(false);
                safe->toolbar.setRestoreActive(false);
                if (!SceneBridge::rigWasReplaced(pluginErrors)) {
                    safe->refreshSceneSelector();
                    if (finished) finished(pluginErrors);
                    return;
                }
                safe->activeScene_ = index;
                safe->namedSaveDirty_ = false;
                safe->refreshSceneSelector();
                if (safe->isController_ && safe->peer_ != nullptr)
                    safe->peer_->mirrorRecallFrom(*safe);
                if (pluginErrors.isNotEmpty()) {
                    safe->showError("Scene \"" + juce::String(sceneName) +
                                    "\" was recalled, but some plugins could not be loaded:\n" +
                                    pluginErrors);
                }
                if (finished) finished(pluginErrors);
            },
            /*keepClockRunning=*/true,
            /*liveScene=*/previous.get());
        if (startError.isNotEmpty()) {
            safe->recallInProgress_.store(false);
            safe->toolbar.setRestoreActive(false);
            safe->reportNotStarted(startError, finishedCopy);
        }
    };

    if (!missing.isEmpty()) {
        const auto list = missing.joinIntoString(", ");
        juce::AlertWindow::showOkCancelBox(
            juce::MessageBoxIconType::WarningIcon, "Missing plugins",
            "These plugins are not installed:\n" + list +
                "\n\nSkip them and recall the scene, or cancel?",
            "Skip missing", "Cancel", nullptr,
            juce::ModalCallbackFunction::create(
                [safe, target, cancelFinished = std::move(cancelFinished),
                 runRecall = std::move(runRecall)](int confirmed) mutable {
                    if (safe == nullptr) return;
                    if (confirmed != 1) {
                        safe->refreshSceneSelector();
                        if (cancelFinished) cancelFinished(SceneBridge::kRecallCancelled);
                        return;
                    }
                    // Keep the slot and its saved state as a failed insert. The
                    // engine runs the strip dry and writes the blob back on the
                    // next save, so uninstalling a plugin never erases years of
                    // presets from the scene. Erasing the slot instead would
                    // leave its chain row, taps and side-chain dangling, and
                    // that scene could never be saved again.
                    runRecall(std::move(target));
                }));
        return {};
    }
    runRecall(std::move(target));
    return {};
}

void MainComponent::startRecallProbeIfRequested() {
    if (!recallProbePending_ || recallProbeScene_ < 0) return;
    // Wait until the app has finished its own startup restore and opened the
    // devices, or the probe would measure a rig that is still being built.
    // sceneLoading_ goes true before the engine reports a restore as active
    // (the load snapshots the outgoing rig first), so the engine flags alone
    // let the probe start inside that window and fail with "A scene is already
    // loading."
    if (sceneLoading_ || audioEngine.isOpeningDevices() || audioEngine.isSceneRestoreActive())
        return;

    recallProbePending_ = false;
    // A headless run must never stop on a modal. The live rig at startup is the
    // app's own restore, not unsaved work worth protecting.
    namedSaveDirty_ = false;
    suppressCrossSaveDirtyPrompt_ = true;
    recallProbePass_ = 0;
    // Pass 0 only opens the save and settles it on scene 0, so the timed pass
    // that follows has the save already active and no document read in front of
    // the recall it is measuring.
    juce::Component::SafePointer<MainComponent> safe(this);
    const auto error = recallSavedScene(
        recallProbeSave_, 0, [safe](const juce::String& result) {
            if (safe != nullptr) safe->finishRecallProbe(result);
        });
    if (error.isNotEmpty()) {
        std::cout << "recall-probe: could not start: " << error << std::endl;
        juce::JUCEApplication::quit();
    }
}

void MainComponent::finishRecallProbe(const juce::String& result) {
    if (recallProbePass_ == 0) {
        recallProbePass_ = 1;
        recallProbeStartMs_ = juce::Time::getMillisecondCounterHiRes();
        juce::Component::SafePointer<MainComponent> safe(this);
        const auto error = recallSavedScene(
            recallProbeSave_, recallProbeScene_, [safe](const juce::String& next) {
                if (safe != nullptr) safe->finishRecallProbe(next);
            });
        if (error.isNotEmpty()) {
            std::cout << "recall-probe: could not start timed pass: " << error << std::endl;
            juce::JUCEApplication::quit();
        }
        return;
    }
    const auto elapsedMs = juce::Time::getMillisecondCounterHiRes() - recallProbeStartMs_;
    const auto telemetry = audioEngine.getRenderTelemetry();
    std::uint64_t peakBytes = 0;
#if JUCE_WINDOWS
    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        peakBytes = static_cast<std::uint64_t>(counters.PeakWorkingSetSize);
#endif
    std::cout << "recall-probe:"
              << " staged=" << (audioEngine.getStagedRecall() ? "on" : "off")
              << " save=\"" << recallProbeSave_ << "\""
              << " scene=" << recallProbeScene_
              << " elapsedMs=" << juce::String(elapsedMs, 1)
              << " peakWorkingSetMb=" << (peakBytes / (1024 * 1024))
              << " renderP99Ms=" << juce::String(telemetry.renderP99Ms, 2)
              << " renderMisses=" << telemetry.renderMisses
              << " inputUnderruns=" << telemetry.inputUnderruns
              << " outputUnderruns=" << telemetry.outputUnderruns
              << " result=\"" << result << "\""
              << std::endl;
    juce::JUCEApplication::quit();
}

juce::String MainComponent::recallSavedScene(const juce::String& saveName, int sceneIndex,
                                             std::function<void(const juce::String&)> finished) {
    if (audioEngine.isSceneRestoreActive())
        return "The scene is still loading. Please try again in a moment.";

    const bool autosave = saveName.isEmpty();
    const bool activeSave = autosave ? activeSaveName_.isEmpty()
                                     : activeSaveName_.equalsIgnoreCase(saveName);
    if (activeSave) return recallSceneAt(sceneIndex, std::move(finished));

    if (namedSaveDirty_ && !suppressCrossSaveDirtyPrompt_) {
        juce::Component::SafePointer<MainComponent> safe(this);
        auto done = std::make_shared<std::function<void(const juce::String&)>>(std::move(finished));
        juce::AlertWindow::showOkCancelBox(
            juce::MessageBoxIconType::WarningIcon, "Unsaved changes",
            "This save has changes that are not stored yet. Recalling a snapshot from another "
            "save will replace the live rig and discard them. Continue?",
            "Discard and recall", "Cancel", nullptr,
            juce::ModalCallbackFunction::create(
                [safe, saveName, sceneIndex, done](int confirmed) mutable {
                    if (confirmed != 1) {
                        if (*done) (*done)(SceneBridge::kRecallCancelled);
                        return;
                    }
                    if (safe == nullptr) return;
                    auto callback = *done;
                    safe->suppressCrossSaveDirtyPrompt_ = true;
                    const auto error =
                        safe->recallSavedScene(saveName, sceneIndex, std::move(callback));
                    // Still set when the recall was refused before it got there.
                    safe->suppressCrossSaveDirtyPrompt_ = false;
                    if (error.isNotEmpty()) safe->reportNotStarted(error, *done);
                }));
        return {};
    }
    suppressCrossSaveDirtyPrompt_ = false;

    juce::String error;
    auto document = autosave ? SceneBridge::loadDocumentLast(error)
                             : SceneBridge::loadDocumentNamed(saveName, error);
    if (!document.has_value())
        return error.isNotEmpty() ? error : juce::String("That save could not be read.");
    if (sceneIndex < 0 || sceneIndex >= static_cast<int>(document->scenes.size()))
        return "That snapshot no longer exists.";

    // Another save: bring its base strips in, then put the chosen snapshot on
    // top. The live device selection wins, so this still cannot stop a stream.
    // The live mapping can still mismatch the recalled layout, so the merged
    // scene is validated after the carry and refused before anything changes.
    auto mergeResult = pluginrack::tryApplySceneMix(
        document->base, document->scenes[static_cast<std::size_t>(sceneIndex)]);
    const auto sceneName = document->scenes[static_cast<std::size_t>(sceneIndex)].name;
    if (!mergeResult.errors.empty()) {
        return "Scene \"" + juce::String(sceneName) +
               "\" was not recalled: " +
               juce::String(mergeResult.errors.front().message);
    }
    auto target = std::move(*mergeResult.scene);
    auto live = audioEngine.makeScene();
    carryLiveDevices(target, live);
    // The carry brings the live mapping back, which can name two inputs for a
    // strip the recall narrowed to mono. Truncate before the gate so the legal
    // narrowing is not refused after the merge already accepted it.
    pluginrack::truncateMonoMappings(target);
    const auto liveErrors = pluginrack::validate(target);
    if (!liveErrors.empty()) {
        return "Scene \"" + juce::String(sceneName) +
               "\" was not recalled: " + juce::String(liveErrors.front().message);
    }
    juce::Component::SafePointer<MainComponent> safe(this);
    recallInProgress_.store(true);
    toolbar.setRestoreActive(true);
    toolbar.setClockText("Loading scene...", true);
    auto startError = applySceneAsync(
        target, false,
        [safe, document = std::move(*document), saveName, sceneIndex, sceneName,
         finished = std::move(finished)](const juce::String& pluginErrors) mutable {
            if (safe == nullptr) return;
            safe->recallInProgress_.store(false);
            safe->toolbar.setRestoreActive(false);
            if (!SceneBridge::rigWasReplaced(pluginErrors)) {
                safe->refreshSceneSelector();
                if (finished) finished(pluginErrors);
                return;
            }
            safe->scenes_ = std::move(document.scenes);
            safe->activeScene_ = sceneIndex;
            safe->defaultScene_ = document.defaultScene;
            safe->activeSaveName_ = saveName;
            safe->namedSaveDirty_ = false;
            safe->refreshSceneSelector();
            if (safe->isController_ && safe->peer_ != nullptr)
                safe->peer_->mirrorRecallFrom(*safe);
            safe->refreshViews(/*rebuildMixer=*/false);
            if (pluginErrors.isNotEmpty()) {
                safe->showError("Scene \"" + juce::String(sceneName) +
                                "\" was recalled, but some plugins could not be loaded:\n" +
                                pluginErrors);
            }
            if (finished) finished(pluginErrors);
        },
        /*keepClockRunning=*/true,
        /*liveScene=*/&live);
    if (startError.isNotEmpty()) {
        recallInProgress_.store(false);
        toolbar.setRestoreActive(false);
        return startError;
    }
    return {};
}

juce::String MainComponent::deleteSceneFromSave(const juce::String& saveName, int sceneIndex) {
    if (!second_window::canWriteFrom(!isController_))
        return juce::String("Scenes save on the main window.");
    if (blocksSessionWrites())
        return juce::String(safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
    if (audioEngine.isSceneRestoreActive())
        return "The scene is still loading. Please try again in a moment.";
    if (saveName.isEmpty() || !activeSaveName_.equalsIgnoreCase(saveName))
        return "Only snapshots of the loaded save can be deleted.";
    if (activeSaveName_.isEmpty())
        return "The autosave's Default scene cannot be deleted.";

    juce::String error;
    auto document = SceneBridge::loadDocumentNamed(saveName, error);
    if (!document.has_value())
        return error.isNotEmpty() ? error : juce::String("That save could not be read.");
    if (sceneIndex < 0 || sceneIndex >= static_cast<int>(document->scenes.size()))
        return "That snapshot no longer exists.";
    if (pluginrack::sceneNameKey(document->scenes[static_cast<std::size_t>(sceneIndex)].name) ==
        "default")
        return "The Default scene cannot be deleted.";

    // The stored document is the source of truth: deleting a snapshot must not
    // commit unsaved live fader or plugin edits into the save.
    document->scenes.erase(document->scenes.begin() + sceneIndex);
    if (document->activeScene == sceneIndex) document->activeScene = -1;
    else if (document->activeScene > sceneIndex) --document->activeScene;
    if (document->defaultScene == sceneIndex) document->defaultScene = 0;
    else if (document->defaultScene > sceneIndex) --document->defaultScene;
    if (document->defaultScene >= static_cast<int>(document->scenes.size()))
        document->defaultScene = 0;

    // Delete first, then validate: one bad scene must not make the save
    // read-only, and removing it must always be possible.
    error = SceneBridge::saveDocumentNamed(*document, saveName);
    if (error.isNotEmpty()) return error;

    scenes_ = std::move(document->scenes);
    if (activeScene_ == sceneIndex) activeScene_ = -1;
    else if (activeScene_ > sceneIndex) --activeScene_;
    defaultScene_ = document->defaultScene;
    refreshSceneSelector();
    router.refreshSavesView();
    router.refreshViews();
    return {};
}

juce::String MainComponent::setDefaultSceneFromSave(const juce::String& saveName,
                                                    int sceneIndex) {
    if (!second_window::canWriteFrom(!isController_))
        return juce::String("Scenes save on the main window.");
    if (blocksSessionWrites())
        return juce::String(safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
    if (audioEngine.isSceneRestoreActive())
        return "The scene is still loading. Please try again in a moment.";
    if (saveName.isEmpty() || !activeSaveName_.equalsIgnoreCase(saveName))
        return "Only the loaded save can set its default scene.";
    if (activeSaveName_.isEmpty())
        return "The autosave's Default scene is always its default.";

    juce::String error;
    auto document = SceneBridge::loadDocumentNamed(saveName, error);
    if (!document.has_value())
        return error.isNotEmpty() ? error : juce::String("That save could not be read.");
    if (sceneIndex < 0 || sceneIndex >= static_cast<int>(document->scenes.size()))
        return "That snapshot no longer exists.";

    document->defaultScene = sceneIndex;
    error = SceneBridge::saveDocumentNamed(*document, saveName);
    if (error.isNotEmpty()) return error;

    defaultScene_ = sceneIndex;
    refreshSceneSelector();
    router.refreshSavesView();
    router.refreshViews();
    return {};
}

juce::String MainComponent::renameSceneInSave(const juce::String& saveName, int sceneIndex,
                                              const juce::String& newName) {
    if (!second_window::canWriteFrom(!isController_))
        return juce::String("Scenes save on the main window.");
    if (blocksSessionWrites())
        return juce::String(safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
    if (audioEngine.isSceneRestoreActive())
        return "The scene is still loading. Please try again in a moment.";
    if (saveName.isEmpty() || !activeSaveName_.equalsIgnoreCase(saveName))
        return "Only snapshots of the loaded save can be renamed.";
    const auto clean = newName.trim();
    if (clean.isEmpty()) return "Please enter a snapshot name.";
    if (pluginrack::sceneNameLength(clean.toStdString())
        > pluginrack::kMaxSceneDocumentNameLength)
        return "Snapshot names must be 64 characters or fewer.";

    juce::String error;
    auto document = SceneBridge::loadDocumentNamed(saveName, error);
    if (!document.has_value())
        return error.isNotEmpty() ? error : juce::String("That save could not be read.");
    if (sceneIndex < 0 || sceneIndex >= static_cast<int>(document->scenes.size()))
        return "That snapshot no longer exists.";
    if (pluginrack::sceneNameKey(document->scenes[static_cast<std::size_t>(sceneIndex)].name) ==
        "default")
        return "The Default snapshot cannot be renamed.";
    const auto key = pluginrack::sceneNameKey(clean.toStdString());
    for (int i = 0; i < static_cast<int>(document->scenes.size()); ++i) {
        if (i != sceneIndex &&
            pluginrack::sceneNameKey(document->scenes[static_cast<std::size_t>(i)].name) == key)
            return "Another snapshot in this save already has that name.";
    }
    document->scenes[static_cast<std::size_t>(sceneIndex)].name = clean.toStdString();
    error = SceneBridge::saveDocumentNamed(*document, saveName);
    if (error.isNotEmpty()) return error;
    scenes_ = std::move(document->scenes);
    refreshSceneSelector();
    router.refreshSavesView();
    router.refreshViews();
    return {};
}

juce::String MainComponent::duplicateSceneInSave(const juce::String& saveName, int sceneIndex) {
    if (!second_window::canWriteFrom(!isController_))
        return juce::String("Scenes save on the main window.");
    if (blocksSessionWrites())
        return juce::String(safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
    if (audioEngine.isSceneRestoreActive())
        return "The scene is still loading. Please try again in a moment.";
    if (saveName.isEmpty() || !activeSaveName_.equalsIgnoreCase(saveName))
        return "Only snapshots of the loaded save can be copied.";
    juce::String error;
    auto document = SceneBridge::loadDocumentNamed(saveName, error);
    if (!document.has_value())
        return error.isNotEmpty() ? error : juce::String("That save could not be read.");
    if (sceneIndex < 0 || sceneIndex >= static_cast<int>(document->scenes.size()))
        return "That snapshot no longer exists.";
    if (document->scenes.size() >= pluginrack::kMaxSceneDocumentScenes)
        return "This save already holds " +
               juce::String(pluginrack::kMaxSceneDocumentScenes) +
               " scenes. Delete one before adding another.";

    const std::string sourceName = document->scenes[static_cast<std::size_t>(sceneIndex)].name;
    auto uniqueName = [&](std::string base) {
        auto exists = [&](const std::string& candidate) {
            const auto key = pluginrack::sceneNameKey(candidate);
            return std::any_of(document->scenes.begin(), document->scenes.end(),
                               [&](const auto& scene) {
                                   return pluginrack::sceneNameKey(scene.name) == key;
                               });
        };
        if (!exists(base)) return base;
        for (int n = 2;; ++n) {
            auto candidate = base + " " + std::to_string(n);
            if (!exists(candidate)) return candidate;
        }
    };
    auto copy = document->scenes[static_cast<std::size_t>(sceneIndex)];
    copy.name = uniqueName(sourceName + " copy");
    const int insertAt = sceneIndex + 1;
    document->scenes.insert(document->scenes.begin() + insertAt, std::move(copy));
    if (document->defaultScene > sceneIndex) ++document->defaultScene;
    if (document->activeScene > sceneIndex) ++document->activeScene;
    error = SceneBridge::saveDocumentNamed(*document, saveName);
    if (error.isNotEmpty()) return error;
    scenes_ = std::move(document->scenes);
    defaultScene_ = document->defaultScene;
    if (activeScene_ > sceneIndex) ++activeScene_;
    refreshSceneSelector();
    router.refreshSavesView();
    router.refreshViews();
    return {};
}

juce::String MainComponent::moveSceneInSave(const juce::String& saveName, int sceneIndex,
                                            int delta) {
    if (!second_window::canWriteFrom(!isController_))
        return juce::String("Scenes save on the main window.");
    if (blocksSessionWrites())
        return juce::String(safeMode::sessionWriteBlockedMessage(safeMode::isEnabled()));
    if (audioEngine.isSceneRestoreActive())
        return "The scene is still loading. Please try again in a moment.";
    if (saveName.isEmpty() || !activeSaveName_.equalsIgnoreCase(saveName))
        return "Only snapshots of the loaded save can be moved.";
    if (delta != -1 && delta != 1) return "Invalid snapshot move.";
    juce::String error;
    auto document = SceneBridge::loadDocumentNamed(saveName, error);
    if (!document.has_value())
        return error.isNotEmpty() ? error : juce::String("That save could not be read.");
    const int count = static_cast<int>(document->scenes.size());
    if (sceneIndex < 0 || sceneIndex >= count) return "That snapshot no longer exists.";
    const int target = sceneIndex + delta;
    if (target < 0 || target >= count) return "That snapshot cannot move further.";
    if (pluginrack::sceneNameKey(document->scenes[static_cast<std::size_t>(sceneIndex)].name)
            == "default"
        || pluginrack::sceneNameKey(document->scenes[static_cast<std::size_t>(target)].name)
               == "default")
        return "The Default snapshot always stays first.";

    const auto mapIndex = [sceneIndex, target](int index) {
        if (index == sceneIndex) return target;
        if (sceneIndex < target && index > sceneIndex && index <= target) return index - 1;
        if (target < sceneIndex && index >= target && index < sceneIndex) return index + 1;
        return index;
    };
    std::swap(document->scenes[static_cast<std::size_t>(sceneIndex)],
                document->scenes[static_cast<std::size_t>(target)]);
    document->defaultScene = mapIndex(document->defaultScene);
    document->activeScene = mapIndex(document->activeScene);

    error = SceneBridge::saveDocumentNamed(*document, saveName);
    if (error.isNotEmpty()) return error;
    scenes_ = std::move(document->scenes);
    activeScene_ = mapIndex(activeScene_);
    defaultScene_ = mapIndex(defaultScene_);
    refreshSceneSelector();
    router.refreshSavesView();
    router.refreshViews();
    return {};
}

void MainComponent::undoLastLoad() {
    if (isController_) {
        showError("Saves load on the main window.");
        return;
    }
    if (!sessionUndo_.available() || refuseSaveWhileRestoring()) return;
    const auto undo = sessionUndo_.snapshot();
    juce::Component::SafePointer<MainComponent> safe(this);
    const auto error = applySceneAsync(undo.scene, true, [safe, undo](const juce::String& pluginErrors) {
        if (safe == nullptr) return;
        if (!SceneBridge::rigWasReplaced(pluginErrors)) return;
        // The rig, save identity and snapshots come back together so Save
        // targets the old save (or asks for a name when it was unnamed).
        SceneBridge::applySessionUndo(undo, safe->activeSaveName_, safe->scenes_,
                                      safe->activeScene_, safe->defaultScene_,
                                      safe->namedSaveDirty_);
        // Do not chain undos: this was a correction, not a new load to undo.
        safe->sessionUndo_.clear();
        safe->refreshSceneSelector();
        safe->router.refreshSavesView();
        if (pluginErrors.isEmpty()) return;
        safe->showError("The previous scene was restored, but some plugins could not be loaded:\n"
                        + pluginErrors);
    });
    if (error.isNotEmpty()) {
        // applySceneAsync cancelled its pending capture, so the undo entry
        // stays available after a restore that could not start.
        showError(error);
    }
}

void MainComponent::loadScene(bool showMissingMessage) {
    if (isController_) {
        showError("Saves load on the main window.");
        return;
    }
    juce::String error;
    auto saved = SceneBridge::loadDefaultOrLast(error);
    if (error.isNotEmpty()) { showError(error); return; }
    if (!saved.has_value()) {
        if (showMissingMessage) showError("No scene has been saved yet.");
        return;
    }
    const auto defaultName = SceneBridge::getDefaultSaveName();
    juce::Component::SafePointer<MainComponent> safe(this);
    // Adopt the loaded document only after the rig is replaced, so the undo
    // capture still sees the save identity and snapshots being left behind.
    const auto startError = applySceneAsync(*saved, true,
                                            [safe, defaultName](const juce::String& pluginErrors) {
        if (safe == nullptr) return;
        // A cancelled restore keeps the previous rig, identity and snapshots.
        if (!SceneBridge::rigWasReplaced(pluginErrors)) return;
        if (defaultName.isNotEmpty()) {
            // The startup scene becomes the active save, so Save overwrites it.
            safe->activeSaveName_ = defaultName;
            safe->adoptDocumentForName(defaultName);
            safe->namedSaveDirty_ = false;
        } else {
            // An unnamed load must drop the old save identity and dirty flag
            // before adopting the autosave document, or Save would retarget
            // the save that was just left.
            safe->activeSaveName_.clear();
            safe->namedSaveDirty_ = false;
            safe->adoptLastDocument();
        }
        if (pluginErrors.isNotEmpty()) {
            safe->showError("The scene was loaded, but some plugins could not be restored:\n"
                            + pluginErrors);
        }
        safe->refreshSceneSelector();
    });
    if (startError.isNotEmpty()) showError(startError);
}

juce::String MainComponent::applySceneAsync(const pluginrack::Scene& scene, bool openDevicesNow,
                                            std::function<void(const juce::String&)> onFinished,
                                            bool keepClockRunning,
                                            const pluginrack::Scene* liveScene,
                                            bool captureUndo) {
    // The engine instantiates one insert per message-loop turn; this call only
    // validates and starts the staged build. Editors are released from the
    // pre-commit hook, right before the strips swap. sceneLoading_ keeps
    // menu/Saves loads and saves from overlapping it.
    if (sceneLoading_.exchange(true))
        return "A scene is already loading. Please try again in a moment.";
    if (audioEngine.isOpeningDevices()) {
        sceneLoading_.store(false);
        return "Audio is still starting up. Please try again in a moment.";
    }
    // One-level undo: capture the rig, save identity and snapshots being
    // replaced before any strip is released. A recall already captured the
    // rig for the diff; reusing it keeps one plugin-state sweep per recall.
    // The snapshot only becomes the undo entry once the restore commits, so a
    // cancelled restore or a failed start keeps the previous entry.
    if (captureUndo) {
        if (liveScene != nullptr)
            sessionUndo_.beginRestore(captureUndoState(*liveScene));
        else if (!audioEngine.getChannels().empty() || !audioEngine.getOutputs().empty())
            sessionUndo_.beginRestore(captureUndoState(audioEngine.makeScene()));
    }
    juce::Component::SafePointer<MainComponent> safe(this);
    const auto error = audioEngine.beginSceneRestore(
        scene, openDevicesNow,
        [safe, onFinished, captureUndo](juce::String pluginErrors) {
            if (safe != nullptr) {
                safe->sceneLoading_.store(false);
                safe->sessionUndo_.finishRestore(pluginErrors);
                if (SceneBridge::rigWasReplaced(pluginErrors)) {
                    safe->noteRigReplaced();
                    // The startup restores came from disk. A load or recall the
                    // user asked for is not in last.json yet.
                    if (captureUndo) safe->armSessionAutosave();
                }
                safe->refreshViews();
            }
            if (onFinished) onFinished(pluginErrors);
        },
        keepClockRunning, liveScene,
        [safe] {
            if (safe != nullptr) safe->releaseEditorsForSceneSwap();
        });
    if (error.isNotEmpty()) {
        sceneLoading_.store(false);
        sessionUndo_.cancelRestore();
        return error;
    }
    return {};
}

juce::String MainComponent::applyScene(const pluginrack::Scene& scene, bool openDevicesNow) {
    // All of restoreScene runs here, on the message thread: it
    // instantiates plugins, swaps the strip vectors, and destroys the old
    // strips whose PluginHosts own JUCE editor windows - none of which may
    // happen on a worker thread. The device streams themselves are opened by
    // the engine's startup worker when openDevicesNow is false. The flag
    // serialises overlapping menu/Saves loads and resets on every path;
    // dialogs stay on the message thread too.
    if (sceneLoading_.exchange(true))
        return "A scene is already loading. Please try again in a moment.";
    if (audioEngine.isOpeningDevices()) {
        sceneLoading_.store(false);
        const juce::String message =
            "Audio is still starting up. Please try again in a moment.";
        showError(message);
        return message;
    }
    // The rack may dock an editor from a strip whose plugin dies inside
    // restoreScene; release it first (an editor outliving its processor
    // is unsafe to delete). refreshViews below re-docks against the new
    // strips. Mixer strips hold Channel&/Output& refs and their open EQ
    // windows call back into those refs on destruction (analyzerTap): close
    // them while the engine strips are still alive, before restoreScene
    // frees the refs the pending rebuild would otherwise tear down.
    releaseEditorsForSceneSwap();
    const juce::String pluginErrors = audioEngine.restoreScene(scene, openDevicesNow);
    sceneLoading_.store(false);
    noteRigReplaced();
    refreshViews();
    return pluginErrors;
}

void MainComponent::initialiseAudio() {
    // The controller shares the main window's engine and never starts audio.
    if (isController_) return;
    if (safeMode::isEnabled()) {
        startSafeModeSession(
            "Safe mode was requested with --safe-mode. Previous-session recovery was "
            "skipped and recovery markers, quarantine files and save notes were left "
            "untouched; plugin scanning, plugin loading, editors and saving are disabled "
            "for this session. Close PluginRack and reopen without --safe-mode for normal "
            "operation.");
        return;
    }
    // Crash recovery: the last scene is newer than the clean-exit marker, so
    // the previous run died without reaching shutdown(). Restore it without
    // asking: the owner asked for restore-always, and a refused restore would
    // only ever lose the session they wanted back. A corrupt autosave is
    // reported by restoreCrashedSession itself.
    const auto recovery = SceneBridge::beginStartupRecovery();
    if (recovery.action == SceneBridge::StartupRecovery::Action::SetAsideFailed) {
        // A restore that began on the previous launch never completed, so the
        // failing autosave was set aside (its backup stays) instead of being
        // restored into the same crash again.
        const juce::String where =
            recovery.quarantined.existsAsFile()
                ? " (moved to " + recovery.quarantined.getFileName() + ")"
                : juce::String();
        juce::Component::SafePointer<MainComponent> safe(this);
        offerSafeModeAfterFailedRecovery(
            "Restoring the previous session did not reach a clean exit, so it "
            "was set aside" + where +
                " instead of being restored again. The file stays in the scenes "
                "folder if you need it back.",
            [safe] { if (safe != nullptr) safe->startSafeModeSession(); },
            [safe] { if (safe != nullptr) safe->startNormalSession(); });
        return;
    }
    if (recovery.action == SceneBridge::StartupRecovery::Action::RestoreCrash) {
        restoreCrashedSession();
        return;
    }
    recoveryPhase_ = safeMode::resolveStartup(recoveryPhase_);
    startNormalSession();
    maybeShowFirstRunGuide();
}

void MainComponent::restoreCrashedSession() {
    recoveryPhase_ = safeMode::beginRecovery(recoveryPhase_);
    const auto recovered = SceneBridge::loadCrashedSession();
    juce::Component::SafePointer<MainComponent> safe(this);
    if (recovered.error.isNotEmpty() || !recovered.scene.has_value()) {
        // The attempt ended without a restored rig: close it and set the
        // failing autosave aside so a relaunch does not retry it.
        SceneBridge::finishRestoreAttempt(false);
        offerSafeModeAfterFailedRecovery(
            recovered.error.isNotEmpty()
                ? "The previous session could not be restored:\n" + recovered.error
                : juce::String("No readable previous session was found."),
            [safe] { if (safe != nullptr) safe->startSafeModeSession(); },
            [safe] {
                if (safe == nullptr) return;
                // The dialog already reported the loss; a kept note would blame a later launch.
                const auto note = SceneBridge::takeSaveFailureNote();
                if (note.isNotEmpty())
                    juce::Logger::writeToLog("previous exit autosave had failed: " + note);
                safe->audioEngine.openDefaultDevicesAsync();
                safe->flushPendingPluginScan();
            });
    } else {
        // Same staged restore the startup path uses: one plugin per
        // message-loop turn, devices open on the worker once it lands.
        adoptLastDocument();
        const auto sourceSave = recovered.sourceSave;
        const auto startError = applySceneAsync(
            *recovered.scene, /*openDevicesNow=*/false,
            [safe, sourceSave](const juce::String& pluginErrors) {
                if (safe == nullptr) return;
                // The attempt is complete; a later crash is its own crash.
                SceneBridge::finishRestoreAttempt(true);
                safe->recoveryPhase_ = safeMode::recoverySucceeded(safe->recoveryPhase_);
                if (pluginErrors.isNotEmpty())
                    safe->showError(
                        "The session was restored, but some plugins could not be restored:\n"
                        + pluginErrors);
                if (sourceSave.isNotEmpty()) {
                    // The crash autosave remembers which named save it came from;
                    // give that identity back so Snapshot and Save work again.
                    safe->activeSaveName_ = sourceSave;
                    safe->adoptDocumentForName(sourceSave);
                    safe->activeScene_ = -1;
                    safe->namedSaveDirty_ = true;
                    safe->refreshSceneSelector();
                    juce::AlertWindow::showMessageBoxAsync(
                        juce::MessageBoxIconType::InfoIcon, "Session re-linked",
                        "This recovered session is linked to the save \"" + sourceSave +
                            "\". Save will update that save; take a snapshot to name the "
                            "recovered mix.");
                }
                safe->audioEngine.openStripsDevicesAsync();
                safe->flushPendingPluginScan();
            },
            /*keepClockRunning=*/false, /*liveScene=*/nullptr, /*captureUndo=*/false);
        if (startError.isNotEmpty()) {
            SceneBridge::finishRestoreAttempt(false);
            recoveryPhase_ = safeMode::recoverySucceeded(recoveryPhase_);
            showError(startError);
            audioEngine.openDefaultDevicesAsync();
            flushPendingPluginScan();
        }
    }
    // The restored crash session has no named save behind it, so Save must
    // ask for a name instead of claiming everything is written.
    namedSaveDirty_ = true;
    if (!safeMode::recoveryDecisionPending(recoveryPhase_)) {
        const auto saveFailure = SceneBridge::takeSaveFailureNote();
        if (saveFailure.isNotEmpty()) {
            showError("The session from your last quit could not be saved, so the previous "
                      "session was restored.\n" + saveFailure);
        }
    }
    timerCallback();
    maybeShowFirstRunGuide();
}

void MainComponent::startNormalSession() {
    juce::String error;
    auto saved = SceneBridge::loadDefaultOrLast(error);
    if (error.isNotEmpty()) {
        showError(error);
        audioEngine.openDefaultDevicesAsync();
    } else if (saved.has_value()) {
        // Build the strips and load the plugins in the staged restore (one
        // plugin per message-loop turn), then let the engine open the streams
        // on its worker: a slow plugin or WASAPI probe must not take the
        // message thread with it.
        const auto defaultName = SceneBridge::getDefaultSaveName();
        if (defaultName.isNotEmpty()) adoptDocumentForName(defaultName);
        else adoptLastDocument();
        juce::Component::SafePointer<MainComponent> safe(this);
        const auto startError = applySceneAsync(*saved, /*openDevicesNow=*/false,
                                                [safe](const juce::String& pluginErrors) {
            if (safe == nullptr) return;
            if (pluginErrors.isNotEmpty())
                safe->showError("The scene was loaded, but some plugins could not be restored:\n"
                                + pluginErrors);
            // The startup save is the live identity, so the Saves page marks
            // its snapshot as ACTIVE instead of every save's last selection.
            const auto defaultName = SceneBridge::getDefaultSaveName();
            if (defaultName.isNotEmpty()) safe->activeSaveName_ = defaultName;
            safe->refreshSceneSelector();
            safe->audioEngine.openStripsDevicesAsync();
        },
                                                /*keepClockRunning=*/false,
                                                /*liveScene=*/nullptr,
                                                /*captureUndo=*/false);
        if (startError.isNotEmpty()) {
            showError(startError);
            audioEngine.openDefaultDevicesAsync();
        }
    } else {
        audioEngine.openDefaultDevicesAsync();
    }
    // A failed exit autosave restored the previous session instead of the one
    // the user left: say so, or the state looks inexplicably stale.
    const auto saveFailure = SceneBridge::takeSaveFailureNote();
    if (saveFailure.isNotEmpty()) {
        showError("The session from your last quit could not be saved, so the previous "
                  "session was restored.\n" + saveFailure);
    }
    timerCallback();
    queuePluginScan();
}

void MainComponent::saveSceneOnExit() {
    // The controller never writes: exit autosave has a single writer.
    if (!second_window::canAutosaveFrom(!isController_)) return;
    if (blocksSessionWrites()) {
        juce::Logger::writeToLog("exit autosave skipped: session is read-only or recovery is pending");
        return;
    }
    if (audioEngine.isSceneRestoreActive()) {
        // The live strips are mid-replacement; saving now would write the old
        // rig. The previous exit autosave stays as the last good session.
        juce::Logger::writeToLog("exit autosave skipped: a scene restore was still running");
        return;
    }
    // shutdown() terminates the process right after this returns, so a dialog
    // cannot be shown here. Log it and leave a note the next launch surfaces.
    pluginrack::SceneDocument document = makeAutosaveDocument(audioEngine.makeScene());
    const auto error = SceneBridge::saveDocumentLast(document);
    if (error.isNotEmpty()) {
        juce::Logger::writeToLog("exit autosave failed: " + error);
        SceneBridge::writeSaveFailureNote(error);
    }
}

void MainComponent::pollSceneChanges() {
    if (blocksSessionWrites()) return;
    const auto nowMs = juce::Time::getMillisecondCounterHiRes();
    if (nowMs < nextScenePollMs_) return;
    nextScenePollMs_ = nowMs + kScenePollIntervalMs;

    // Half a rig is neither a baseline nor an edit; noteRigReplaced() runs
    // when the new one is in place.
    if (sceneLoading_ || audioEngine.isSceneRestoreActive()) return;
    if (audioEngine.isOpeningDevices()) return;
    if (audioEngine.getChannels().empty() || audioEngine.getOutputs().empty()) return;

    // Both counters are lock-free reads published by the engine: an idle poll
    // costs two atomic loads and nothing else. A setter that changes saved
    // state bumps the structure revision; a plugin editor knob bumps its
    // parameter revision.
    const auto structureRevision = audioEngine.getStructureRevision();
    const auto pluginRevision = audioEngine.getPluginEditRevision();
    // Early return: the scene can only have changed if one of the two
    // revisions moved, so no makeScene, no toJson, no fingerprint.
    if (haveChangeBaseline_ && structureRevision == lastStructureRevision_
        && pluginRevision == lastPluginRevision_)
        return;

    // A revision moved, but the edit may serialise exactly like the last
    // polled scene (an undo, or a setter that reapplied the same value). Only
    // this exact-fingerprint comparison decides the save, as before.
    const auto scene = audioEngine.makeScene(false);
    const auto structure = autosave::fingerprintOf(scene);
    const bool changed =
        haveChangeBaseline_
            ? structure != lastStructure_ || pluginRevision != lastPluginRevision_
            // The first look at a loaded rig: only a mix that was edited while
            // its devices were still opening differs from what was loaded.
            : loadedMix_.has_value() && autosave::mixFingerprintOf(scene) != *loadedMix_;
    loadedMix_.reset();
    lastStructure_ = structure;
    lastStructureRevision_ = structureRevision;
    lastPluginRevision_ = pluginRevision;
    haveChangeBaseline_ = true;
    if (!changed) return;

    if (autosaveSchedule_.edited(nowMs))
        juce::Logger::writeToLog("autosave: change detected, saving after 30 s of quiet");
    namedSaveDirty_ = true;
}

void MainComponent::checkFullSceneSafetyNet() {
    if (blocksSessionWrites()) return;
    if (sceneLoading_ || audioEngine.isSceneRestoreActive() || audioEngine.isOpeningDevices())
        return;
    if (audioEngine.getChannels().empty() || audioEngine.getOutputs().empty()) return;
    // The autosave capture that is running becomes the net's baseline.
    if (stateCaptureInFlight_) return;

    // A plugin that loads a preset without touching a parameter is invisible
    // to the cheap poll. Capture all plugin state every tenth pass; the other
    // passes compare the structural half, so an idle rig never waits on ten
    // plugin state calls every 30 seconds.
    const bool deep = !safetyNet_.hasFullBaseline() || (++fullSceneChecks_ % 10) == 0;
    if (!deep) {
        noteSafetyNetLook(autosave::observeStructure(audioEngine.makeScene(false)));
        return;
    }
    captureRigInTurns([this](pluginrack::Scene scene) {
        noteSafetyNetLook(autosave::observeFull(std::move(scene)));
    });
}

void MainComponent::noteSafetyNetLook(const autosave::Observation& now) {
    if (!safetyNet_.changed(now)) return;
    if (!autosaveSchedule_.pending()) {
        autosaveSchedule_.edited(juce::Time::getMillisecondCounterHiRes());
        juce::Logger::writeToLog("autosave: scene changed without a parameter notification");
    }
    namedSaveDirty_ = true;
}

void MainComponent::autosaveIfChanged() {
    if (blocksSessionWrites()) return;
    // A restore or device open owns the rig: capturing now would mix the old
    // and new strips, or save a half-built output list. Leave the pending
    // change in place; the next quiet interval retries it.
    if (sceneLoading_ || audioEngine.isSceneRestoreActive() || audioEngine.isOpeningDevices())
        return;
    if (audioEngine.getChannels().empty() || audioEngine.getOutputs().empty())
        return;
    if (stateCaptureInFlight_) return;

    const auto structureRevision = audioEngine.getStructureRevision();
    const auto pluginRevision = audioEngine.getPluginEditRevision();
    captureRigInTurns([this, structureRevision, pluginRevision](pluginrack::Scene scene) {
        const bool unchanged = audioEngine.getStructureRevision() == structureRevision
                               && audioEngine.getPluginEditRevision() == pluginRevision;
        finishAutosave(std::move(scene), unchanged);
    });
}

void MainComponent::noteRigReplaced() {
    // The controller shares the engine, but only the main window polls it.
    if (isController_ && peer_ != nullptr) {
        peer_->noteRigReplaced();
        return;
    }
    ++rigGeneration_;
    // Opening the devices still changes the rate and buffer, so the next quiet
    // poll takes the baselines. Until then only the mix is held on to.
    haveChangeBaseline_ = false;
    loadedMix_ = autosave::mixFingerprintOf(audioEngine.makeScene(false));
    safetyNet_.reset();
}

void MainComponent::armSessionAutosave() {
    if (isController_ && peer_ != nullptr) {
        peer_->armSessionAutosave();
        return;
    }
    autosaveSchedule_.edited(juce::Time::getMillisecondCounterHiRes());
}

void MainComponent::noteNamedSaveWritten(const CaptureMark& saved) {
    // Edits up to the capture are in the file; the next poll finds later ones.
    lastStructure_ = saved.structure;
    lastStructureRevision_ = saved.structureRevision;
    lastPluginRevision_ = saved.pluginRevision;
    haveChangeBaseline_ = true;
    namedSaveDirty_ = false;
    // The save went to its own file. Crash recovery restores last.json, links
    // it to the save it names and offers to overwrite that save, so an older
    // session left there would take this one's newer work with it.
    autosaveSchedule_.hurry(juce::Time::getMillisecondCounterHiRes());
}

void MainComponent::captureRigInTurns(std::function<void(pluginrack::Scene)> onDone) {
    stateCaptureInFlight_ = true;
    juce::Component::SafePointer<MainComponent> safe(this);
    audioEngine.captureScenePluginStates(
        audioEngine.makeScene(false),
        [safe, onDone = std::move(onDone), generation = rigGeneration_](pluginrack::Scene scene) {
            if (safe == nullptr) return;
            safe->stateCaptureInFlight_ = false;
            if (safe->rigGeneration_ == generation) onDone(std::move(scene));
        });
}

void MainComponent::finishAutosave(pluginrack::Scene scene, bool unchangedSinceCapture) {
    if (blocksSessionWrites()) {
        autosaveSchedule_.clear();
        juce::Logger::writeToLog("autosave skipped: session is read-only or recovery is pending");
        return;
    }
    // An edit that landed during the capture is not in it and waits its turn.
    const auto settle = [this, unchangedSinceCapture] {
        if (unchangedSinceCapture) autosaveSchedule_.clear();
        else autosaveSchedule_.restart(juce::Time::getMillisecondCounterHiRes());
    };
    // This capture is also the newest full-scene observation, or the safety
    // net would report the just-saved scene as a change on its next run.
    const auto seen = autosave::observeFull(scene);
    safetyNet_.adopt(seen);

    auto session = std::make_pair(*seen.full, activeSaveName_);
    if (lastSaved_ == session) {
        // The edit was undone back to what is already on disk.
        settle();
        juce::Logger::writeToLog("autosave: scene matches the save, write skipped");
        return;
    }
    // Errors are logged, not surfaced in a dialog: this runs while the user is
    // playing, and an exit save remains the second line of defence. No failure
    // note here, so a transient autosave failure does not make the next launch
    // claim the previous quit was lost.
    pluginrack::SceneDocument document = makeAutosaveDocument(std::move(scene));
    const auto error = SceneBridge::saveDocumentLast(document);
    if (error.isNotEmpty()) {
        juce::Logger::writeToLog("autosave failed: " + error);
        if (!autosaveFailureShown_) {
            autosaveFailureShown_ = true;
            showError("Auto-save failed: " + error);
        }
        // Retry after another quiet interval instead of on every tick.
        autosaveSchedule_.restart(juce::Time::getMillisecondCounterHiRes());
        return;
    }
    lastSaved_ = std::move(session);
    settle();
    router.refreshSavesView();
    juce::Logger::writeToLog("autosave: wrote last scene");
}

void MainComponent::releaseEditorsForSceneSwap() {
    router.releaseSceneSwapEditors();
    // Both windows share the engine, so the peer's boards hold the same
    // strips; release them too. One hop only: setPeer wires both sides.
    if (peer_ != nullptr) peer_->router.releaseSceneSwapEditors();
}

void MainComponent::refreshViews(bool rebuildMixer) {
    // Only drop the docked editor when its insert is gone: a structure change
    // (an insert being added) must not destroy and rebuild a live plugin UI.
    router.releaseOrphanedEditor();
    if (rebuildMixer) {
        if (router.getView() == AppView::Mixer) {
            mixer.rebuild();
            router.clearMixerDirty();
        } else {
            mixer.clearStrips();
            router.markMixerDirty();
        }
    }
    router.refreshViews();
    // Second window fan-out: the peer mirrors this window's refresh with the
    // same rebuild decision, so a structural change drops its stale strips
    // instead of leaving them bound to freed channels. The refreshingPeer_
    // flag stops the call bouncing back.
    if (second_window::shouldFanOutToPeer(peer_ != nullptr, refreshingPeer_))
        peer_->refreshViewsFromPeer(rebuildMixer);
}

void MainComponent::refreshViewsFromPeer(bool rebuildMixer) {
    if (refreshingPeer_) return;
    refreshingPeer_ = true;
    refreshViews(rebuildMixer);
    // A rebuild already produced fresh rows; otherwise re-read the insert
    // rows in place (chain edits keep every channel object alive, so the
    // peer's strips are still bound).
    if (!rebuildMixer) mixer.refreshInsertRows();
    refreshingPeer_ = false;
}

void MainComponent::refreshDeviceStripsBoth() {
    router.refreshDeviceStrips();
    if (peer_ != nullptr) peer_->router.refreshDeviceStrips();
}

void MainComponent::mirrorRecallFrom(const MainComponent& controller) {
    activeSaveName_ = controller.activeSaveName_;
    scenes_ = controller.scenes_;
    activeScene_ = controller.activeScene_;
    defaultScene_ = controller.defaultScene_;
    namedSaveDirty_ = controller.namedSaveDirty_;
    refreshSceneSelector();
}

void MainComponent::syncScenesFrom(const MainComponent& main) {
    // Controller mirror of the main window's scene list: recall works from
    // either window, writes stay main-only (guarded at every write path).
    // The dirty flag mirrors too, so a controller recall cannot skip the
    // unsaved-changes prompt when the main window has edits.
    activeSaveName_ = main.activeSaveName_;
    scenes_ = main.scenes_;
    activeScene_ = main.activeScene_;
    defaultScene_ = main.defaultScene_;
    namedSaveDirty_ = main.namedSaveDirty_;
    refreshSceneSelector();
}

void MainComponent::showError(const juce::String& message) {
    // A headless probe has nobody to dismiss an alert, so a modal does not
    // report the problem — it wedges the run with the process still alive.
    if (headlessProbe_) {
        juce::Logger::writeToLog("headless probe: " + message);
        return;
    }
    juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", message);
}
