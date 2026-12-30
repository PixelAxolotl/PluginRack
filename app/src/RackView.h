#pragma once

#include "SecondWindowPolicy.h"

#include <JuceHeader.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "AudioEngine.h"
#include "DeEsserWindow.h"
#include "DynamicsWindow.h"
#include "EQWindow.h"
#include "LimiterWindow.h"
#include "FeedbackSuppressorWindow.h"
#include "SpectralDenoiserWindow.h"
#include "GeneratorWindow.h"
#include "SaturationWindow.h"
#include "ReverbWindow.h"
#include "DelayWindow.h"
#include "MultibandWindow.h"
#include "InsertHost.h"
#include "InsertMiniView.h"
#include "LevelMeter.h"
#include "MeterTicker.h"
#include "NativeThumbnail.h"
#include "PluginKnobWatcher.h"
#include "RemoteEditorPolicy.h"
#include "SideChainBar.h"
#include "AutoTrimButton.h"
#include "StripDialog.h"
#include "Theme.h"
#include "TouchSlideBar.h"
#include "ValueEditSlider.h"

// Channel-centric rack view: 4 columns - channel strip | insert chain (EQ + VSTs)
// | docked plugin editor | output routing. Reuses Mixer fader/meter/EqButton/slots.
class RackView final : public juce::Component,
                       public IInsertHost,
                       private juce::Timer,
                       private juce::ComponentListener {
public:
    explicit RackView(AudioEngine& engine);
    ~RackView() override;

    void resized() override;
    void paint(juce::Graphics& g) override;
    void paintOverChildren(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void visibilityChanged() override;
    void rebuild();
    void mouseDown(const juce::MouseEvent& e) override;

    void setSelectedChannel(int channelId, bool isOutput);
    // Controller pin: right-clicking the rack locks it to the current
    // channel, so the main window's mirrored picks stop retargeting it.
    // Right-click again releases. Any local navigation clears it too.
    void setPinEnabled(bool enabled) { pin_.enabled = enabled; }
    bool selectionPinned() const { return pin_.blocksMirroredPick(); }
    void toggleSelectionPin();
    // Re-reads the header gain/trim/pan/mute controls from the engine (see
    // ChannelStrip::refreshControlValues). Dragged or focused controls are
    // left alone. Called on both windows by the 4 Hz timer.
    void refreshControlValues();
    // Racks-only mode: hides the in-rack Mixer jump, which would leave Racks
    // while the main tab stays locked out.
    void setRacksOnlyMode(bool racksOnly);
    // Docks the given insert's editor in the bay (double-click from the mixer).
    // The strip must already be selected; a stale id is ignored.
    void openInsertEditor(std::uint32_t insertId);
    juce::Component* getFocusedDiagnosticsEffect() { return focusedEffectWindow; }
    void focusDiagnosticsWindow(pluginrack::ChainItemType type);

    // Releases the docked plugin editor before the engine destroys the
    // strip that owns its plugin instance (scene restore). The editor's
    // destructor calls back into its processor, so the processor must
    // still be alive when it is deleted.
    void closeDockedEditor();
    // Synchronous form used before the engine destroys a strip (scene restore,
    // plugin removal): deletes the docked editor now, while its processor is
    // still alive. The deferred form above only queues a timer, which is too
    // late for a scene swap.
    void releaseEditorsNow();
    // Closes the docked built-in panels (EQ, Dynamics and the effect windows)
    // so a strip swap cannot leave one editing the replacement strip.
    void closeBuiltInWindows();
    // Releases the docked editor only when its insert is gone from the engine.
    // A structure change (adding an insert) must not tear a live editor down and
    // rebuild it: that costs a full UI re-create and some plugins hang on the
    // teardown of an editor that was just created.
    void releaseOrphanedDockedEditor();

    std::uint32_t selectedChainId() const;
    // Buses are Output objects with their own ids, so the rack treats a bus as
    // an output everywhere except the side-chain owner kind and its subtitle.
    bool isSelectedBus() const {
        return selectedIsOutput && selectedId >= 0
               && audioEngine.getBusById(static_cast<std::uint32_t>(selectedId)) != nullptr;
    }

    std::function<void()> onJumpToMixer;
    std::function<void()> onStructureChanged;
    // Chain and insert edits the rack has already applied to its own rows. The
    // host refreshes the views that mirror engine state without rebuilding the
    // mixer board, which would close every strip's floating effect window.
    // Unwired hosts keep the old full-structure notification.
    std::function<void()> onInsertsChanged;
    // Send on/off toggles the rack has already applied to its own chips. The
    // mixer board shows no send state, so unlike insert edits these must not
    // mark it dirty (a rebuild would close floating effect windows for a
    // routing change that leaves every strip untouched).
    std::function<void()> onSendsChanged;

    // IInsertHost
    juce::String insertPlugin(const juce::File& file, int pluginUniqueId = 0) override;
    void erasePlugin(std::uint32_t insertId) override;
    void setPluginBypass(std::uint32_t insertId, bool bypassed) override;
    void reloadPlugin(std::uint32_t insertId) override;
    void refreshAfterInsertChange() override;
    void reorderChainItem(pluginrack::ChainItem item, int targetIndex) override;
    void previewChainItem(int targetIndex) override;
    void clearChainPreview() override;
    int chainDropIndexAt(juce::Point<int> parentPoint) override;
    void setBuiltInBypass(pluginrack::ChainItem item, bool bypassed) override;
    void activateBuiltIn(pluginrack::ChainItem item) override;
    void insertBuiltIn(pluginrack::ChainItem item, int chainIndex) override;
    void eraseBuiltIn(pluginrack::ChainItem item) override;
    bool insertActivated(AudioEngine::InsertSlot* insert) override;

private:
    // Const like the accessors built on them: they only read selection state
    // and reach the engine through its reference member, never mutate RackView.
    AudioEngine::Channel* currentChannel() const;
    AudioEngine::Output* currentOutput() const;
    pluginrack::SaturationLevels saturationLevels(bool isOutput, std::uint32_t effectId) const;
    const std::vector<std::unique_ptr<AudioEngine::InsertSlot>>* currentInserts() const;
    const std::vector<pluginrack::ChainItem>* currentChain() const;
    const std::vector<pluginrack::DynamicsEffect>* currentEffects() const;
    const pluginrack::DynamicsEffect* effectOfType(pluginrack::DynamicsEffectType type) const;
    AudioEngine::InsertSlot* findInsert(std::uint32_t insertId);
    void moveChainItemRaw(pluginrack::ChainItem item, int chainIndex);
    // Moves every chain entry a card covers so the card keeps them adjacent.
    void moveChainCard(const std::vector<pluginrack::ChainItem>& items, int targetRowIndex);
    // Resolves a dynamics row to its effect. Scenes store the effect ids they
    // were saved with (the gate's has moved), so a mismatched id falls back to
    // the effect type the row names.
    const pluginrack::DynamicsEffect* dynamicsEffectFor(std::uint32_t itemId);
    void ensureSelection();
    void refreshHeader();
    void refreshSlots();
    // Chain/insert edits go through here: the narrow host notification when it
    // is wired, the full-structure one otherwise.
    void notifyInsertsChanged();
    void notifySendsChanged();
    void layoutSlots();
    int chainBoundaryY(int targetIndex) const;
    void refreshEditor();
    // While a replacement editor is being fitted, keeps its native window
    // behind the outgoing one and clips it to that editor's rectangle.
    void maskIncomingWindow();
    // Hides stray JUCE child windows a plugin parks above the app while its
    // editor is being resized (their unpainted surface shows over the top bar).
    void hideOffscreenPluginWindows();
    // Shows the side-chain strip for the focused VST insert, or hides it when
    // a built-in panel owns the bay.
    void updateSideChainBar();
    // Positions the strip, the viewport and the holder in one place so a show
    // uses the same bay a resize would, instead of refitting mid-paint.
    void layoutEditorBay(const juce::Rectangle<int>& fullBay);
    // Scales the docked plugin editor to fit the bay and centres it in it.
    void layoutDockedEditor();
    // Scales the docked editor so one axis fills the bay and the other fits,
    // keeping the plugin's own aspect ratio. The tighter of width/height wins,
    // so a wide UI (Ozone's EQ) is shrunk instead of clipped.
    void applyDockedEditorFit(const juce::Rectangle<int>& bay);
    // The editor's painted rectangle inside the bay: its bounds, multiplied by
    // the scale when a software-drawn editor was scaled through a transform.
    juce::Rectangle<int> dockedEditorVisualBounds() const;
    void componentMovedOrResized(juce::Component& component, bool wasMoved,
                                 bool wasResized) override;
    bool dockedHostAlive() const;
    // Focus switches only hide the docked plugin editor: destroying and
    // recreating a VST UI on every EQ/dynamics switch stalls the message
    // thread and some plugins hang while being torn down.
    void hideDockedEditor();
    void showDockedEditor();
    // Logical screen bay to physical client pixels for the remote editor:
    // peer->globalToLocal, then scaled. SetParent parents in client pixels.
    juce::Rectangle<int> remoteBayClientRect(const juce::Rectangle<int>& screenBounds);
    // The remote editor's fitted rectangle inside the bay: natural physical
    // size scaled by the tighter axis (up or down) and centred. The UI host
    // applies that fit as a content scale and centres the editor's actual
    // visual size in this rectangle.
    juce::Rectangle<int> remoteEditorClientRect(const juce::Rectangle<int>& screenBounds);
    // The docked slot is alive and its editor lives in another process.
    bool remoteDocked() const;
    // An EQ, dynamics or effect panel covers the bay.
    bool panelOwnsBay() const;
    // The only place that starts, places, reveals and gives up on an isolated
    // editor. It looks at what is true now (RemoteEditorPolicy.h decides) and
    // never waits, so the timer, every layout, a tab change and a closing panel
    // all just call it, in any order and as often as they like.
    void syncRemoteEditor();
    // The same a moment later, for work in progress. The rack's own timer runs
    // at the thumbnail rate, which can be as slow as 5 Hz.
    void syncRemoteEditorSoon();
    void showRemoteEditor(const juce::Rectangle<int>& bounds, bool refit);
    void parkRemoteEditor();
    // Forgets what was docked, before another slot takes the bay.
    void resetRemoteDock();
    // The message in an empty bay. Empty text removes it.
    void setEditorPlaceholder(const juce::String& text);
    // Lets go of the docked editor. An isolated one is kept warm or stopped.
    void undockEditor(bool keepRemoteWarm);
    // Logs an isolated editor that sits outside the rect it was given.
    void watchRemoteEditorRect();
    // Arms the touch strip for an isolated editor: builds the watcher's remote
    // dials from the child's parameter metadata and routes strip moves to the
    // DSP child and the UI host. Editor edits flow back through the host's
    // remote-parameter observer into PluginKnobWatcher::setRemoteValue.
    void armRemoteKnobWatcher(PluginHost* host);
    void jumpToMixer();

    void rebuildChannelCombo();
    void rebuildInputCombos(int count);
    void refreshInputControls();
    void applyInputMapping();
    void focusEq();
    void closeEqWindow();
    void focusMultiband();
    void closeEffectWindows();
    void focusDeEsser();
    void focusLimiter();
    void focusFeedbackSuppressor();    void focusSpectralDenoiser();    void focusGenerator();    void focusSaturation();    void focusReverb();    void focusDelay();    void focusDynamics(pluginrack::DynamicsEffectType type);
    void closeDynamicsWindow();
    void refreshDynamicsButtons();
    void renameSelectedChain();
    void refreshOutputButtons();
    void refreshSourceList();
    // Card thumbnails: the timer refreshes the focused VST's snapshot and the
    // built-in graphs; the tap is re-armed every tick because another view can
    // switch it off.
    void timerCallback() override;
    void startMiniTimer();
    AudioEngine::AnalyzerTap* currentTap();
    AudioEngine::AnalyzerTap* currentPluginTap(pluginrack::ChainItemType type);
    void releaseMiniTap();
    // pluginPath is what the insert held when the picture was requested: it may
    // hold another plugin by the time the picture arrives.
    void applyVstThumbnail(std::uint32_t insertId, const juce::String& pluginPath,
                           const juce::Image& thumbnail);
    // Pictures the preloaded editors while they draw off screen, then hides
    // them. True while the capture worker is on one of those, so the docked
    // editor's own capture has to wait its turn.
    bool pumpPreviews(int targetWidth);
    // Deletes a plugin editor once the capture worker is idle. Never blocks:
    // PrintWindow needs the message thread to pump, so a blocking wait here
    // would deadlock against the worker.
    void destroyEditorWhenIdle(juce::AudioProcessorEditor* editor, PluginHost* host);
    bool pluginHostAlive(PluginHost* host) const;
    // Channel preload: enqueues the selected chain's VST inserts, starts one
    // host at a time from the timer, and retires the oldest beyond the cap,
    // those of other strips first.
    void queueChannelPrewarm();
    bool wantsPrewarm(const AudioEngine::InsertSlot& slot) const;
    void pumpPrewarm();
    void stopPrewarmHosts();
    // Stops warm editors until at most `limit` are left. False when only
    // editors of the strip on screen are left and `evictChain` spares them.
    bool retireWarmHosts(std::size_t limit, bool evictChain);
    // Adds a running or loading, hidden host to the warm list (deduped).
    void keepWarm(PluginHost* host);
    // Settles a warm host's geometry while hidden so its first show is a
    // reveal, not a resize.
    void prepareWarmHost(PluginHost* host);
    juce::Rectangle<int> remoteEditorClientRectFor(PluginHost* host,
                                                   const juce::Rectangle<int>& screenBounds);
    AudioEngine::InsertSlot* findInsertById(std::uint32_t id) const;
    // Any strip, not just the selected one.
    const AudioEngine::InsertSlot* findInsertAnywhere(std::uint32_t id) const;

    AudioEngine& audioEngine;
    int selectedId = -1;
    bool selectedIsOutput = false;
    // Right-click pin (controller only): blocks mirrored selection picks
    // while set. Cleared by any local navigation or a second right-click.
    second_window::RackPin pin_;
    // Racks-only mode (controller): the in-rack Mixer jump hides with it.
    bool racksOnlyMode_ = false;
    std::uint32_t focusedInsertId = 0;

    // Channel selector
    // A ComboBox takes its text font from the LookAndFeel, so scaling just this
    // one control needs its own small override. Declared before the combo so it
    // outlives it.
    class SelectorLookAndFeel final : public juce::LookAndFeel_V4 {
    public:
        juce::Font getComboBoxFont(juce::ComboBox&) override {
            return juce::Font(juce::FontOptions(15.0f, juce::Font::bold));
        }
        juce::Font getPopupMenuFont() override {
            return juce::Font(juce::FontOptions(14.0f));
        }
    };
    SelectorLookAndFeel selectorLookAndFeel;
    juce::ComboBox channelCombo;
    juce::TextButton inputChip;
    bool inputEditing = false;
    juce::ComboBox modeCombo;
    juce::ComboBox inputComboA;
    juce::ComboBox inputComboB;
    // How many entries the input combos currently hold, so they are rebuilt
    // only when the device's input count or the saved mapping changes.
    int inputComboCount = 0;
    std::vector<int> comboIds;
    std::vector<char> comboIsOutput;

    // Left channel strip
    juce::Label nameLabel;
    juce::Label subLabel;
    juce::Label gainCaption;
    ValueEditSlider gainSlider;   // vertical
    juce::Label trimCaption;
    ValueEditSlider trimKnob;     // gain/trim rotary
    std::unique_ptr<AutoTrimButton> learnTrimButton;  // auto mic trim
    // One beat for the single meter this view shows; the meter follows the
    // selected strip and is rebuilt on every header refresh. Declared before
    // the meter so it outlives it: ~LevelMeter unregisters from the ticker.
    MeterTicker meterTicker;
    std::unique_ptr<LevelMeter> meter;
    juce::Label panCaption;
    ValueEditSlider panSlider;    // rotary
    juce::TextButton muteButton{"Mute"};
    juce::TextButton soloButton{"Solo"};
    juce::TextButton mixerButton{"Mixer"};

    // Plugin column: all built-in state now lives in the insert cards, so
    // there are no standalone EQ/Comp/Gate buttons left to keep.
    juce::Label insertsHeader;
    EQWindow* eqWindow = nullptr;
    DynamicsWindow* dynamicsWindow = nullptr;
    MultibandWindow* multibandWindow = nullptr;
    DeEsserWindow* deEsserWindow = nullptr;
    LimiterWindow* limiterWindow = nullptr;
    FeedbackSuppressorWindow* feedbackSuppressorWindow = nullptr;    SpectralDenoiserWindow* spectralDenoiserWindow = nullptr;    GeneratorWindow* generatorWindow = nullptr;    DelayWindow* delayWindow = nullptr;    ReverbWindow* reverbWindow = nullptr;    SaturationWindow* saturationWindow = nullptr;    juce::Component* focusedEffectWindow = nullptr;
    bool eqFocused = false;
    bool dynamicsFocused = false;
    juce::Viewport slotViewport;
    juce::Component slotContent;
    juce::OwnedArray<InsertSlotComponent> slots;
    // Cards that carry a mini view, so the timer can feed them without walking
    // the list. Cleared at the top of refreshSlots(), which rebuilds every row.
    InsertSlotComponent* eqCard = nullptr;
    InsertSlotComponent* multibandCard = nullptr;
    InsertSlotComponent* deEsserCard = nullptr;
    InsertSlotComponent* limiterCard = nullptr;
    InsertSlotComponent* spectralDenoiserCard = nullptr;
    InsertSlotComponent* generatorCard = nullptr;
    InsertSlotComponent* saturationCard = nullptr;
    InsertSlotComponent* reverbCard = nullptr;
    InsertSlotComponent* delayCard = nullptr;
    MiniSpectrum multibandSpectrum;
    MiniSpectrum deEsserSpectrum;
    float multibandMeterLevelDb = -60.0f;
    // Reused every tick for the Multiband card's per-band reductions: the
    // thumbnail timer runs at up to 60 Hz, so the vector keeps its capacity.
    std::vector<float> multibandReductionScratch_;
    float deEsserReductionDb = 0.0f;
    float deEsserDetS1L = 0.0f, deEsserDetS2L = 0.0f, deEsserDetS1R = 0.0f, deEsserDetS2R = 0.0f;
    // Compressor card: the merged Dynamics card when the gate is there too.
    InsertSlotComponent* dynamicsCard = nullptr;
    bool dynamicsCardPaired = false;
    std::map<std::uint32_t, InsertSlotComponent*> vstCards;
    // Last snapshot per insert, for as long as the insert exists and holds the
    // same plugin: neither a rebuilt card nor another strip on screen is a
    // reason to forget what its editor looks like.
    struct VstThumb {
        juce::Image image;
        juce::String pluginPath;
    };
    std::map<std::uint32_t, VstThumb> vstThumbs;
    MiniSpectrum miniSpectrum;
    DynamicsMeterSim compressorMeter;
    DynamicsMeterSim gateMeter;
    std::vector<float> tapLeft;
    std::vector<float> tapRight;
    int miniTimerHz = 0;
    bool rebuildDeferred_ = false;
    // Armed strip, held by id: a scene restore destroys the strip a raw pointer
    // would point at.
    std::uint32_t tapArmedId = 0;
    bool tapArmedIsOutput = false;
    int chainDropTarget = -1;
    int chainRowCount = 0;
    juce::Label chainMarker;

    // Center editor
    // Side-chain routing strip pinned above the docked editor: it edits the
    // focused VST insert's source, tap point and trim.
    SideChainBar sideChainBar;
    bool sideChainBarVisible = false;
    juce::Viewport editorViewport;
    juce::Component editorHolder;
    juce::Label noEditorLabel;
    juce::TextButton noEditorBypass{"Bypass"};
    juce::Label emptyLabel;

    // Right output routing
    juce::Label outputHeader;
    juce::Viewport outputViewport;
    juce::Component outputHolder;
    juce::OwnedArray<juce::TextButton> outputButtons;
    // Shown instead of the sends when an output is selected: the input channels
    // that feed it, each with the device it is receiving from. Painted as rows
    // because a row carries two strings.
    class SourceRowList final : public juce::Component {
    public:
        void setRows(juce::StringArray channelNames, juce::StringArray deviceNames,
                     const std::vector<float>& channelHues,
                     juce::StringArray sectionHeaders = {});
        void paint(juce::Graphics& g) override;

    private:
        static constexpr int kRowH = 34;
        static constexpr int kHeaderH = 22;
        juce::StringArray names;
        juce::StringArray devices;
        std::vector<float> hues;
        juce::StringArray headers;
    };
    SourceRowList sourceList;
    // Paces the Inputs refresh: sends and device names only move on user
    // action, so a few times a second is enough.
    juce::uint32 lastSourceRefreshMs = 0;
    // Paces the delay-line refresh: lookahead/delay knobs move live while
    // their editor is open, so the card re-bills a few times a second.
    juce::uint32 lastLatencyRefreshMs = 0;

    // Far-right touch surface: drives whichever dial was touched last.
    TouchSlideBar touchBar;

    // Makes a knob turned inside the VST's own window the strip's target.
    PluginKnobWatcher knobWatcher;

    // Docked editor
    juce::AudioProcessorEditor* dockedEditor = nullptr;
    PluginHost* dockedHost = nullptr;
    // Name of the insert dockedHost belongs to, for trace lines only.
    juce::String dockedPluginName;
    // --- Isolated editor in the bay. Written by syncRemoteEditor() and
    // resetRemoteDock() only.
    remote_editor::DockState remoteDock_;
    // This rack sent the editor to its bay. The host alone cannot tell: the
    // controller window's rack may be showing the same insert.
    bool remoteShownHere_ = false;
    bool remoteKnobsArmed_ = false;
    bool remoteSyncActive_ = false;
    bool remoteSyncQueued_ = false;
    bool remoteLayoutQueued_ = false;
    // The bay (screen, logical) and the client rect (parent physical pixels)
    // of the last show.
    juce::Rectangle<int> lastRemoteBayBounds;
    juce::Rectangle<int> lastRemoteClientRect;
    double remoteDockedAtMs_ = 0.0;
    double remoteWaitSinceMs_ = 0.0; // the show in progress, 0 = none
    double lastRemoteShowMs_ = 0.0;
    double lastRemoteRectCheckMs_ = 0.0;
    juce::Rectangle<int> lastLoggedRemoteRect_;
    // Editors kept loaded but hidden so a click opens them at once: the ones
    // used last, and the selected chain's, loaded in the background. Oldest
    // first, loading ones included, capped (each is a full plugin instance,
    // ~125 MB). Never dereferenced without pluginHostAlive(). Message thread.
    std::vector<PluginHost*> prewarmHosts;
    std::vector<std::uint32_t> prewarmQueue;
    // Preloaded editors that still draw off screen for their card's preview.
    struct PreviewCapture {
        int taken = 0;
        int tries = 0;
        double nextMs = 0.0; // 0 until the editor has drawn itself
    };
    std::map<std::uint32_t, PreviewCapture> previewCaptures_;
    double previewHoldUntilMs_ = 0.0; // the worker has a preview request
    // Inserts whose background load failed. Without this a plugin that has no
    // editor would be loaded again on every refresh. A click still tries it.
    std::set<std::uint32_t> prewarmFailed_;
    // The bay rectangle before the side-chain strip is cut from it, as laid out
    // by the last resize. A dock show re-runs layoutEditorBay from this so the
    // editor lands where the strip leaves it.
    juce::Rectangle<int> editorBayFullArea;
    // When the isolated editor was last re-fitted from a plugin-driven resize.
    // A plugin that animates its own size must not cost a show round trip per
    // frame, so drift-triggered re-fits are rate limited.
    double lastRemoteRefitMs = 0.0;
    // The plugin's own UI size at scale 1, measured when it was docked. The bay
    // fits the editor to itself from this size (see applyDockedEditorFit), so a
    // plugin that resizes its UI on its own moves this baseline with it.
    juce::Rectangle<int> dockedEditorNaturalSize;
    // Scale currently handed to the plugin. Stays 1 for a plugin that ignores
    // content scaling, so the natural size above is never derived from a size
    // that was not actually scaled.
    float dockedEditorScale = 1.0f;
    // Set while setScaleFactor() runs: the plugin re-sizes itself synchronously
    // there, and that resize must not be read as the plugin choosing a size.
    bool applyingDockedEditorScale = false;
    // Set while layoutDockedEditor() is inside setBounds, so the editor's own
    // resize callbacks cannot recurse back into it.
    bool layingOutDockedEditor = false;
    // True from the moment a replacement editor is added until it is revealed:
    // layoutDockedEditor() keeps its native window below the outgoing editor,
    // which is what keeps the bay from going black while the new one attaches.
    double swapStartedAt = 0.0;
    // For a few seconds after a swap, keep hiding any plugin window that is
    // not the docked editor: some plugins re-show their old view asynchronously
    // after we hide it, which leaves a second (white) UI beside the new one.
    double swapGuardUntilMs = 0.0;
    bool swappingEditor = false;
    // True once the replacement's native window has been shown behind the old
    // editor. The layout passes must not hide it again after that.
    bool editorWindowShown = false;
    // The editor being retired by the current swap. Layout passes use it to
    // keep the incoming window directly below it, so plugin-driven re-shows
    // during scaling cannot put an unpainted frame on top.
    juce::Component::SafePointer<juce::Component> swapOutgoing;
    // Still frame of the bay taken at the start of a swap. While it is active
    // both native editors are hidden and this image is painted in their place,
    // so the user never sees two UIs, a white window or an empty black bay.
    juce::Image frozenBayImage;
    bool frozenBayActive = false;
    // Native window shown over the bay while a swap is prepared. It sits above
    // every plugin window, so the user sees the outgoing editor's still frame
    // instead of two UIs, a white unscaled window or a black gap.
    std::unique_ptr<juce::ImageComponent> frozenOverlay;
    // While set, every timer tick hides plugin windows parked above the app:
    // some editors create a natural-size child window and leave it off screen,
    // where its unpainted surface shows as a white bar over the top bar.
    double offscreenGuardUntilMs = 0.0;
    // A plugin may size itself after being placed; a couple of corrective passes
    // are enough, and more would fight one that insists on its own minimum.
    int dockedEditorLayoutPasses = 0;
    // Native plugin editors are captured on this worker: PrintWindow makes the
    // plugin repaint its whole UI, which stalled the message thread when it ran
    // inside the thumbnail timer.
    // Shared process-lifetime worker: no thread is joined when this view goes.
    nativedisplay::WindowCaptureWorker& thumbnailWorker =
        nativedisplay::sharedWindowCaptureWorker();
    // A software editor can only be rendered on the message thread; pace that
    // by what the previous snapshot actually cost.
    juce::uint32 lastSnapshotMs = 0;
    int lastSnapshotCostMs = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(RackView)
};
