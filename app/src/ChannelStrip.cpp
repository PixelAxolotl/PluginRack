#include "ChannelStrip.h"

#include "EffectEdits.h"

#include <algorithm>
#include <cmath>

namespace {
// Base name for the strips a split creates. A default "Ch 1" turns into
// "Input", and a trailing number is dropped so splitting an already split
// strip ("Input 1") does not grow into "Input 1 1 1".
juce::String splitBaseName(const juce::String& name) {
    if (name.startsWith("Ch ")) return "Input";
    // Strip every trailing " N" segment: a strip that was split twice reads
    // "Input 1 2", and one more split should give "Input 1", not "Input 1 2 1".
    juce::String base = name;
    for (;;) {
        int end = base.length();
        while (end > 0 && juce::CharacterFunctions::isDigit(base[end - 1])) --end;
        if (end > 0 && end < base.length() && base[end - 1] == ' ')
            base = base.substring(0, end - 1);
        else
            return base;
    }
}
}

ChannelStrip::ChannelStrip(MeterTicker& ticker, AudioEngine::Channel& channelState,
                           AudioEngine& engine)
    : channel(channelState),
      audioEngine(engine),
      channelId_(channelState.id),
      levelMeter(ticker, faderSlider, channelState.peakL, channelState.peakR,
                 channelState.rmsL, channelState.rmsR, &channelState.lufs,
                 &channelState.extraMeters) {
    deviceControl.setTitle(channel.name);
    refreshInput();

    // The strip header carries the name and the device; the input chip below
    // states which physical inputs it listens to and turns into the mapping
    // controls when clicked.
    inputChip.setClickingTogglesState(true);
    inputChip.setTooltip("Input channels - click to change");
    inputChip.onClick = [this] {
        inputEditing = inputChip.getToggleState();
        refreshInput();
    };
    addAndMakeVisible(inputChip);

    // Recorded-track transport: shown in place of the input chip while the
    // source is a recording. All state lives in the engine's player.
    playButton.setFontSize(10.0f);
    playButton.setTooltip("Play / pause this recording");
    playButton.setClickAction([this] {
        const auto state = audioEngine.getChannelPlaybackState(channel.id);
        if (state.state == pluginrack::FilePlayer::State::Playing)
            audioEngine.pauseChannelPlayback(channel.id);
        else
            audioEngine.playChannelPlayback(channel.id);
        refreshPlaybackControls();
    });
    stopButton.setFontSize(10.0f);
    stopButton.setTooltip("Stop and rewind this recording");
    stopButton.setClickAction([this] {
        audioEngine.stopChannelPlayback(channel.id);
        refreshPlaybackControls();
    });
    loopButton.setFontSize(9.5f);
    loopButton.setTooltip("Loop this recording");
    loopButton.setClickAction([this] {
        audioEngine.setChannelPlaybackLoop(channel.id, !loopButton.getToggleState());
        refreshPlaybackControls();
    });
    playbackBar.onSeek = [this](double fraction) {
        const auto state = audioEngine.getChannelPlaybackState(channel.id);
        audioEngine.seekChannelPlayback(channel.id, fraction * state.lengthSeconds);
    };
    for (auto* c : std::initializer_list<juce::Component*>{&playButton, &stopButton, &loopButton,
                                                           &playbackBar}) {
        addChildComponent(*c);
        c->setVisible(recordingMode_); // a strip rebuilt around a recording source
    }
    inputChip.setVisible(!recordingMode_);

    removeChannelButton.setFontSize(13.0f);
    removeChannelButton.setClickAction([this] {
        juce::Component::SafePointer<ChannelStrip> safe(this);
        juce::MessageManager::callAsync([safe] {
            if (safe == nullptr) return;
            // Copy the callback: the strip is destroyed by the handler that runs it.
            auto callback = safe->onRemoveRequested;
            if (callback) callback();
        });
    });
    removeChannelButton.setTooltip("Remove this channel");
    addAndMakeVisible(removeChannelButton);

    splitButton.setFontSize(9.5f);
    splitButton.setClickAction([this] { splitIntoMonoChannels(); });
    splitButton.setTooltip("Split into mono channels - one strip per physical input");
    addAndMakeVisible(splitButton);

    deviceControl.setOnClick([this] {
        const auto current = audioEngine.getChannelDeviceState(channel.id);
        const std::uint32_t channelId = channel.id;
        // The strip is rebuilt (and the engine Channel freed) on every
        // structure change, while the popup and a device open can outlive it.
        // The popup and worker only hold the engine (which outlives the
        // strips) and a safe pointer for the UI half.
        auto* engine = &audioEngine;
        juce::Component::SafePointer<ChannelStrip> safe(this);
        // Recorded-track source entries (a file chooser or a recorded take).
        DeviceMenu::RecordingChoices recording;
        recording.takes = audioEngine.listRecordedTakes();
        recording.currentFile = juce::String(audioEngine.getChannelPlaybackState(channelId).file);
        recording.onBrowse = [safe] { if (safe != nullptr) safe->browseForRecording(); };
        recording.onChooseFile = [safe](juce::File file) {
            if (safe != nullptr) safe->chooseRecording(file);
        };
        DeviceMenu::showDeviceMenu(true, deviceControl, current.deviceName,
                                  audioEngine.getAvailableInputDevices(),
                                  [engine, channelId, safe](juce::String chosen) {
            juce::Thread::launch([engine, channelId, chosen, safe] {
                const auto err = engine->setChannelInputDevice(channelId, chosen);
                juce::MessageManager::callAsync([safe, err] {
                    if (safe == nullptr) return;
                    safe->refreshInput();
                    if (err.isNotEmpty()) {
                        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", err);
                    }
                });
            });
        }, &recording);
    });
    deviceControl.setOnRename([this] {
        juce::Component::SafePointer<ChannelStrip> safe(this);
        StripDialog::show("Rename channel", channel.name, channel.colourHue,
                          [safe](const juce::String& newName, float newHue) -> juce::String {
            if (safe == nullptr) return {};
            const auto error = safe->audioEngine.renameChannel(safe->channel.id, newName);
            if (error.isNotEmpty()) return error;
            safe->audioEngine.setChannelColourHue(safe->channel.id, newHue);
            // Title from the engine, which holds the name that was applied.
            safe->deviceControl.setTitle(safe->channel.name);
            safe->refreshColour();
            safe->repaint();
            // The strip shows the new name already; only the mirrored views
            // (rack, routing, saves) need a refresh, so no board rebuild.
            if (safe->onRenamed) safe->onRenamed();
            return {};
        });
    });
    addAndMakeVisible(deviceControl);

    modeCombo.addItem("Mono", 1);
    modeCombo.addItem("Stereo", 2);
    inputComboA.setTooltip("Physical input for this channel (1-based)");
    inputComboB.setTooltip("Physical input for the right side (1-based)");
    const auto setupCombo = [this](juce::ComboBox& combo) {
        combo.setLookAndFeel(&noArrowLookAndFeel);
        combo.onChange = [this] { applyInputMapping(); };
        addAndMakeVisible(combo);
    };
    setupCombo(modeCombo);
    setupCombo(inputComboA);
    setupCombo(inputComboB);

    vstHeader.setJustificationType(juce::Justification::centredLeft);
    vstHeader.setFont(juce::Font(juce::FontOptions(10.0f, juce::Font::bold)));
    addAndMakeVisible(vstHeader);

    levelLabel.setText("TRIM", juce::dontSendNotification);
    levelLabel.setJustificationType(juce::Justification::centred);
    levelLabel.setFont(juce::Font(juce::FontOptions(11.0f)));
    addAndMakeVisible(levelLabel);

    levelKnob.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    levelKnob.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 60, 20);
    levelKnob.setRange(-12.0, 12.0, 0.1);
    levelKnob.setTextValueSuffix(" dB");
    levelKnob.setDoubleClickReturnValue(true, 0.0);
    levelKnob.setValue(channel.trimDb.get(), juce::dontSendNotification);
    levelKnob.onValueChange = [this] {
        audioEngine.setChannelTrim(channel.id, static_cast<float>(levelKnob.getValue()));
    };
    addAndMakeVisible(levelKnob);
    levelKnob.setName("Trim");

    // The strip's channel is fixed, so the id never changes (cached: the
    // channel object may be freed while the board removes the strip).
    learnTrimButton = std::make_unique<AutoTrimButton>(
        audioEngine, [id = channelId_]() -> std::uint32_t { return id; });
    learnTrimButton->onTrimApplied = [this](float v) {
        levelKnob.setValue(v, juce::dontSendNotification);
    };
    learnTrimButton->syncToChannel();
    addAndMakeVisible(*learnTrimButton);

    panLabel.setText("PAN", juce::dontSendNotification);
    panLabel.setJustificationType(juce::Justification::centred);
    panLabel.setFont(juce::Font(juce::FontOptions(11.0f)));
    addAndMakeVisible(panLabel);

    panKnob.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    panKnob.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 60, 20);
    panKnob.setRange(-1.0, 1.0, 0.01);
    panKnob.setDoubleClickReturnValue(true, 0.0);
    panKnob.setValue(channel.pan.get(), juce::dontSendNotification);
    panKnob.onValueChange = [this] {
        audioEngine.setChannelPan(channel.id, static_cast<float>(panKnob.getValue()));
    };
    addAndMakeVisible(panKnob);
    panKnob.setName("Pan");

    faderSlider.setSliderStyle(juce::Slider::LinearVertical);
    faderSlider.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 64, 20);
    faderSlider.setRange(-60.0, 12.0, 0.1);
    faderSlider.setTextValueSuffix(" dB");
    faderSlider.setDoubleClickReturnValue(true, 0.0);
    faderSlider.setValue(channel.gainDb.get(), juce::dontSendNotification);
    faderSlider.onValueChange = [this] {
        audioEngine.setChannelGain(channel.id, static_cast<float>(faderSlider.getValue()));
    };
    addAndMakeVisible(faderSlider);
    faderSlider.setName("Gain");

    addAndMakeVisible(levelMeter);

    for (auto* b : {&muteButton, &soloButton, &recButton}) {
        b->setClickingTogglesState(true);
        addAndMakeVisible(*b);
    }
    muteButton.setToggleState(channel.muted.get(), juce::dontSendNotification);
    muteButton.onClick = [this] {
        audioEngine.setChannelMuted(channel.id, muteButton.getToggleState());
    };
    soloButton.setToggleState(channel.soloed.get(), juce::dontSendNotification);
    soloButton.onClick = [this] {
        audioEngine.setChannelSoloed(channel.id, soloButton.getToggleState());
    };
    recButton.setToggleState(channel.recordArmed.get(), juce::dontSendNotification);
    recButton.setTooltip("Arm this channel for recording. A take records every armed track together.");
    recButton.onClick = [this] {
        // The track list is fixed when a take starts; arming mid-take only
        // affects the next one.
        audioEngine.setChannelRecordArmed(channel.id, recButton.getToggleState());
        refreshControlValues();
    };

    refreshThemeColours();
    refreshInserts();
    refreshInput();
}

void ChannelStrip::refreshThemeColours() {
    inputChip.setColour(juce::TextButton::buttonColourId, theme::control());
    inputChip.setColour(juce::TextButton::buttonOnColourId, theme::line());
    inputChip.setColour(juce::TextButton::textColourOffId, theme::text());
    inputChip.setColour(juce::TextButton::textColourOnId, theme::text());

    for (auto* combo : {&modeCombo, &inputComboA, &inputComboB}) {
        combo->setColour(juce::ComboBox::backgroundColourId, theme::control());
        combo->setColour(juce::ComboBox::textColourId, theme::text());
        combo->setColour(juce::ComboBox::outlineColourId, theme::border());
    }

    vstHeader.setColour(juce::Label::textColourId, theme::violet());
    levelLabel.setColour(juce::Label::textColourId, theme::dim());

    levelKnob.setColour(juce::Slider::rotarySliderFillColourId, theme::green());
    levelKnob.setColour(juce::Slider::rotarySliderOutlineColourId, theme::deepGreen());
    levelKnob.setColour(juce::Slider::textBoxTextColourId, theme::text());
    levelKnob.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    levelKnob.setColour(juce::Slider::textBoxOutlineColourId, theme::line());

    panLabel.setColour(juce::Label::textColourId, theme::dim());
    panKnob.setColour(juce::Slider::rotarySliderFillColourId, theme::cyan());
    panKnob.setColour(juce::Slider::rotarySliderOutlineColourId, theme::border());
    panKnob.setColour(juce::Slider::textBoxTextColourId, theme::text());
    panKnob.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    panKnob.setColour(juce::Slider::textBoxOutlineColourId, theme::line());

    // Fader in the channel's own identity colour; refreshColour() keeps it in
    // step with the live hue when the strip is renamed or the theme changes.
    faderSlider.setColour(juce::Slider::backgroundColourId, theme::strip());
    faderSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    faderSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    faderSlider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    appliedHue = -1.0f;
    refreshColour();

    muteButton.setColour(juce::TextButton::buttonColourId, theme::control());
    muteButton.setColour(juce::TextButton::buttonOnColourId, theme::red());
    muteButton.setColour(juce::TextButton::textColourOffId, theme::text());
    muteButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::red()));

    recButton.setColour(juce::TextButton::buttonColourId, theme::control());
    recButton.setColour(juce::TextButton::buttonOnColourId, theme::red());
    recButton.setColour(juce::TextButton::textColourOffId, theme::text());
    recButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::red()));
    soloButton.setColour(juce::TextButton::buttonColourId, theme::control());
    // Listen (PFL/AFL) solo uses violet so it never reads as solo-in-place.
    const auto soloOn = audioEngine.isListenSolo() ? theme::violet() : theme::amber();
    soloButton.setColour(juce::TextButton::buttonOnColourId, soloOn);
    soloButton.setColour(juce::TextButton::textColourOffId, theme::text());
    soloButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(soloOn));
    soloButton.setTooltip(
        !audioEngine.isListenSolo()
            ? "Solo in place: silences every other channel on all outputs. "
              "Menu > Solo mode switches to headphone listening."
        : audioEngine.hasMonitorOutput()
            ? "Listen solo: plays soloed channels on the monitor output only. "
              "Your other outputs keep the normal mix."
            : "Listen solo is on, but no monitor output is set (Menu > Monitor output), "
              "so solo is acting as solo in place.");

    repaint();
}

void ChannelStrip::lookAndFeelChanged() {
    refreshThemeColours();
}

ChannelStrip::~ChannelStrip() {
    closeAllEffectWindows();
}
void ChannelStrip::openMultibandWindow() {
    if (multibandWindow != nullptr) { multibandWindow->toFront(true); return; }
    if (channel.multibandEffects.empty()) {
        auto effects = channel.multibandEffects;
        effects.push_back(pluginrack::makeDefaultMultibandEffect(1));
        audioEngine.setChannelMultiband(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::Multiband, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    multibandWindow = new MultibandWindow("Multiband Compressor - " + channel.name, channel.multibandEffects.front(),
        [safe](const pluginrack::MultibandEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.multibandEffects;
            effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setChannelMultiband(safe->channel.id, effects);
            safe->refreshInserts();
        }, channel.multibandRtaOffsetDb, channel.multibandRtaWeighting, liveRateHz);
    multibandWindow->applySpectrumOffset = [safe](float offsetDb) {
        if (safe != nullptr) safe->audioEngine.setChannelMultibandRtaOffset(safe->channel.id, offsetDb);
    };
    multibandWindow->applyWeighting = [safe](int weighting) {
        if (safe != nullptr) safe->audioEngine.setChannelMultibandRtaWeighting(safe->channel.id, weighting);
    };
    multibandWindow->onClose = [safe] {
        if (safe != nullptr && safe->multibandWindow) {
            safe->channel.multibandTap.setMode(AudioEngine::AnalyzerTap::kOff);
            auto* w = safe->multibandWindow;
            safe->multibandWindow = nullptr;
            delete w;
        }
    };
    multibandWindow->pullAnalyzerTap = [safe](bool post, float* l, float* r, int n) { if (safe != nullptr) safe->channel.multibandTap.snapshot(post, l, r, n); };
    channel.multibandTap.setMode(AudioEngine::AnalyzerTap::kPost);
}
void ChannelStrip::openDeEsserWindow() {
    if (deEsserWindow != nullptr) { deEsserWindow->toFront(true); return; }
    if (channel.deEsserEffects.empty()) {
        auto effects = channel.deEsserEffects;
        effects.push_back(pluginrack::makeDefaultDeEsserEffect(1));
        audioEngine.setChannelDeEssers(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::DeEsser, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    deEsserWindow = new DeEsserWindow("De-esser - " + channel.name, channel.deEsserEffects.front(),
        [safe](const pluginrack::DeEsserEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.deEsserEffects;
            effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setChannelDeEssers(safe->channel.id, effects);
            safe->refreshInserts();
        }, channel.deEsserRtaOffsetDb, channel.deEsserRtaWeighting, liveRateHz);
    deEsserWindow->applySpectrumOffset = [safe](float offsetDb) {
        if (safe != nullptr) safe->audioEngine.setChannelDeEsserRtaOffset(safe->channel.id, offsetDb);
    };
    deEsserWindow->applyWeighting = [safe](int weighting) {
        if (safe != nullptr) safe->audioEngine.setChannelDeEsserRtaWeighting(safe->channel.id, weighting);
    };
    deEsserWindow->onClose = [safe] {
        if (safe != nullptr && safe->deEsserWindow) {
            safe->channel.deEsserTap.setMode(AudioEngine::AnalyzerTap::kOff);
            auto* w = safe->deEsserWindow;
            safe->deEsserWindow = nullptr;
            delete w;
        }
    };
    deEsserWindow->pullAnalyzerTap = [safe](bool post, float* l, float* r, int n) { if (safe != nullptr) safe->channel.deEsserTap.snapshot(post, l, r, n); };
    channel.deEsserTap.setMode(AudioEngine::AnalyzerTap::kPost);
}
void ChannelStrip::openLimiterWindow() {
    if (limiterWindow != nullptr) { limiterWindow->toFront(true); return; }
    if (channel.limiterEffects.empty()) {
        auto effects = channel.limiterEffects;
        effects.push_back(pluginrack::makeDefaultLimiterEffect(1));
        audioEngine.setChannelLimiters(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::Limiter, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    limiterWindow = new LimiterWindow("Limiter - " + channel.name, channel.limiterEffects.front(),
        [safe](const pluginrack::LimiterEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.limiterEffects;
            effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setChannelLimiters(safe->channel.id, effects);
            safe->refreshInserts();
        });
    limiterWindow->onClose = [safe] {
        if (safe != nullptr && safe->limiterWindow) {
            safe->channel.limiterTap.setMode(AudioEngine::AnalyzerTap::kOff);
            auto* w = safe->limiterWindow;
            safe->limiterWindow = nullptr;
            delete w;
        }
    };
    limiterWindow->pullAnalyzerTap = [safe](bool post, float* l, float* r, int n) {
        if (safe != nullptr) safe->channel.limiterTap.snapshot(post, l, r, n);
    };
    channel.limiterTap.setMode(AudioEngine::AnalyzerTap::kPost);
}

void ChannelStrip::openFeedbackSuppressorWindow() {
    if (feedbackSuppressorWindow != nullptr) { feedbackSuppressorWindow->toFront(true); return; }
    if (channel.feedbackSuppressorEffects.empty()) {
        auto effects = channel.feedbackSuppressorEffects;
        effects.push_back(pluginrack::makeDefaultFeedbackSuppressorEffect(1));
        audioEngine.setChannelFeedbackSuppressors(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::FeedbackSuppressor, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    feedbackSuppressorWindow = new FeedbackSuppressorWindow("Feedback Suppressor - " + channel.name,
        channel.feedbackSuppressorEffects.front(),
        [safe](const pluginrack::FeedbackSuppressorEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.feedbackSuppressorEffects;
            const auto found = std::find_if(effects.begin(), effects.end(),
                [&effect](const auto& candidate) { return candidate.id == effect.id; });
            if (found == effects.end()) {
                effects.push_back(effect);
            } else {
                effectedit::applyEdit(effects, effect, bypassChanged);
            }
            safe->audioEngine.setChannelFeedbackSuppressors(safe->channel.id, effects);
            safe->refreshInserts();
        }, channel.feedbackSuppressorRtaOffsetDb, channel.feedbackSuppressorRtaWeighting,
        liveRateHz);
    feedbackSuppressorWindow->applySpectrumOffset = [safe](float offsetDb) {
        if (safe != nullptr)
            safe->audioEngine.setChannelFeedbackSuppressorRtaOffset(safe->channel.id, offsetDb);
    };
    feedbackSuppressorWindow->applyWeighting = [safe](int weighting) {
        if (safe != nullptr)
            safe->audioEngine.setChannelFeedbackSuppressorRtaWeighting(safe->channel.id, weighting);
    };
    feedbackSuppressorWindow->onClose = [safe] {
        if (safe != nullptr) {
            safe->channel.feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
            if (safe->feedbackSuppressorWindow) {
                auto* w = safe->feedbackSuppressorWindow;
                safe->feedbackSuppressorWindow = nullptr;
                delete w;
            }
        }
    };
    feedbackSuppressorWindow->pullAnalyzerTap = [safe](bool postEq, float* l, float* r, int n) {
        if (safe != nullptr) safe->channel.feedbackTap.snapshot(postEq, l, r, n);
    };
    feedbackSuppressorWindow->pullNotches = [safe](float* f, float* d, int n) {
        return safe == nullptr ? 0
                               : safe->audioEngine.getChannelFeedbackNotches(safe->channel.id, f, d, n);
    };
    channel.feedbackTap.setMode(AudioEngine::AnalyzerTap::kPost);
}

void ChannelStrip::openSpectralDenoiserWindow() {
    if (spectralDenoiserWindow != nullptr) { spectralDenoiserWindow->toFront(true); return; }
    if (channel.spectralDenoiserEffects.empty()) {
        auto effects = channel.spectralDenoiserEffects;
        effects.push_back(pluginrack::makeDefaultSpectralDenoiserEffect(1));
        audioEngine.setChannelSpectralDenoisers(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::SpectralDenoiser, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    spectralDenoiserWindow = new SpectralDenoiserWindow(
        "Spectral Denoiser - " + channel.name, channel.spectralDenoiserEffects.front(),
        audioEngine, false, channel.id,
        [safe](const pluginrack::SpectralDenoiserEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.spectralDenoiserEffects;
            const auto found = std::find_if(effects.begin(), effects.end(),
                [&effect](const auto& candidate) { return candidate.id == effect.id; });
            if (found == effects.end()) {
                effects.push_back(effect);
            } else {
                effectedit::applyEdit(effects, effect, bypassChanged);
            }
            safe->audioEngine.setChannelSpectralDenoisers(safe->channel.id, effects);
            safe->refreshInserts();
        });
    spectralDenoiserWindow->onClose = [safe] {
        if (safe != nullptr && safe->spectralDenoiserWindow) {
            auto* w = safe->spectralDenoiserWindow;
            safe->spectralDenoiserWindow = nullptr;
            delete w;
        }
    };
}

void ChannelStrip::openGeneratorWindow() {
    if (generatorWindow != nullptr) { generatorWindow->toFront(true); return; }
    if (channel.generatorEffects.empty()) {
        auto effects = channel.generatorEffects;
        effects.push_back(pluginrack::makeDefaultGeneratorEffect(1));
        audioEngine.setChannelGenerators(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::Generator, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    generatorWindow = new GeneratorWindow(
        "Generator - " + channel.name, channel.generatorEffects.front(),
        [safe](const pluginrack::GeneratorEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.generatorEffects;
            const auto found = std::find_if(effects.begin(), effects.end(),
                [&effect](const auto& candidate) { return candidate.id == effect.id; });
            if (found == effects.end()) {
                effects.push_back(effect);
            } else {
                effectedit::applyEdit(effects, effect, bypassChanged);
            }
            safe->audioEngine.setChannelGenerators(safe->channel.id, effects);
            safe->refreshInserts();
        });
    generatorWindow->onClose = [safe] {
        if (safe != nullptr && safe->generatorWindow) {
            auto* w = safe->generatorWindow;
            safe->generatorWindow = nullptr;
            delete w;
        }
    };
}

void ChannelStrip::openSaturationWindow() {
    if (saturationWindow != nullptr) { saturationWindow->toFront(true); return; }
    if (channel.saturationEffects.empty()) {
        auto effects = channel.saturationEffects;
        effects.push_back(pluginrack::makeDefaultSaturationEffect(1));
        audioEngine.setChannelSaturations(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::Saturation, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    saturationWindow = new SaturationWindow(
        "Saturation - " + channel.name, channel.saturationEffects.front(),
        [safe](const pluginrack::SaturationEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.saturationEffects;
            const auto found = std::find_if(effects.begin(), effects.end(),
                [&effect](const auto& candidate) { return candidate.id == effect.id; });
            if (found == effects.end()) {
                effects.push_back(effect);
            } else {
                effectedit::applyEdit(effects, effect, bypassChanged);
            }
            safe->audioEngine.setChannelSaturations(safe->channel.id, effects);
            safe->refreshInserts();
        });
    saturationWindow->onClose = [safe] {
        if (safe != nullptr && safe->saturationWindow) {
            auto* w = safe->saturationWindow;
            safe->saturationWindow = nullptr;
            delete w;
        }
    };
}

void ChannelStrip::openReverbWindow() {
    if (reverbWindow != nullptr) { reverbWindow->toFront(true); return; }
    if (channel.reverbEffects.empty()) {
        auto effects = channel.reverbEffects;
        effects.push_back(pluginrack::makeDefaultReverbEffect(1));
        audioEngine.setChannelReverbs(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::Reverb, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    reverbWindow = new ReverbWindow(
        "Reverb - " + channel.name, channel.reverbEffects.front(),
        [safe](const pluginrack::ReverbEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.reverbEffects;
            const auto found = std::find_if(effects.begin(), effects.end(),
                [&effect](const auto& candidate) { return candidate.id == effect.id; });
            if (found == effects.end()) {
                effects.push_back(effect);
            } else {
                effectedit::applyEdit(effects, effect, bypassChanged);
            }
            safe->audioEngine.setChannelReverbs(safe->channel.id, effects);
            safe->refreshInserts();
        });
    reverbWindow->onClose = [safe] {
        if (safe != nullptr && safe->reverbWindow) {
            auto* w = safe->reverbWindow;
            safe->reverbWindow = nullptr;
            delete w;
        }
    };
}

void ChannelStrip::openDelayWindow() {
    if (delayWindow != nullptr) { delayWindow->toFront(true); return; }
    if (channel.delayEffects.empty()) {
        auto effects = channel.delayEffects;
        effects.push_back(pluginrack::makeDefaultDelayEffect(1));
        audioEngine.setChannelDelays(channel.id, effects);
        audioEngine.ensureChannelChainItem(channel.id, {pluginrack::ChainItemType::Delay, 1});
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    delayWindow = new DelayWindow(
        "Delay - " + channel.name, channel.delayEffects.front(),
        [safe](const pluginrack::DelayEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.delayEffects;
            const auto found = std::find_if(effects.begin(), effects.end(),
                [&effect](const auto& candidate) { return candidate.id == effect.id; });
            if (found == effects.end()) {
                effects.push_back(effect);
            } else {
                effectedit::applyEdit(effects, effect, bypassChanged);
            }
            safe->audioEngine.setChannelDelays(safe->channel.id, effects);
            safe->refreshInserts();
        });
    delayWindow->onClose = [safe] {
        if (safe != nullptr && safe->delayWindow) {
            auto* w = safe->delayWindow;
            safe->delayWindow = nullptr;
            delete w;
        }
    };
}

void ChannelStrip::openDynamicsWindow(pluginrack::DynamicsEffectType type) {
    if (dynamicsWindow != nullptr) {
        dynamicsWindow->toFront(true);
        return;
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    auto it = std::find_if(channel.effects.begin(), channel.effects.end(),
                           [type](const auto& effect) { return effect.type == type; });
    if (it == channel.effects.end()) return;
    const auto gateIt = std::find_if(channel.effects.begin(), channel.effects.end(),
                                     [](const auto& effect) {
                                         return effect.type == pluginrack::DynamicsEffectType::Gate;
                                     });
    dynamicsWindow = new DynamicsWindow(
        "Dynamics - " + juce::String(it->type == pluginrack::DynamicsEffectType::Compressor
                                         ? "Compressor"
                                         : "Gate"),
        *it,
        [safe](const pluginrack::DynamicsEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->channel.effects;
            effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setChannelEffects(safe->channel.id, effects);
            safe->refreshDynamicsButtons();
        },
        gateIt != channel.effects.end() ? &*gateIt : nullptr);
    dynamicsWindow->onClose = [safe] {
        if (safe != nullptr && safe->dynamicsWindow != nullptr) {
            safe->channel.dynamicsTap.setMode(AudioEngine::AnalyzerTap::kOff);
            safe->channel.analyzerTap.setMode(AudioEngine::AnalyzerTap::kOff);
            auto* window = safe->dynamicsWindow;
            safe->dynamicsWindow = nullptr;
            delete window;
        }
    };
    // Same method as every other RTA; its own tap so the compressor's own
    // signal is what its graph shows, not the strip end or a later plugin.
    // The dot and GR gauge model the dynamics' input, so the window pulls the
    // pre ring; `post` is forwarded for any caller that wants the output.
    dynamicsWindow->pullAnalyzerTap = [safe](bool post, float* left, float* right, int frames) {
        if (safe != nullptr) {
            safe->channel.dynamicsTap.setMode(AudioEngine::AnalyzerTap::kPre);
            safe->channel.dynamicsTap.snapshot(post, left, right, frames);
        }
    };
    channel.dynamicsTap.setMode(AudioEngine::AnalyzerTap::kPre);
    dynamicsWindow->setVisible(true);
}

void ChannelStrip::openEqWindow() {
    if (eqWindow != nullptr) {
        eqWindow->toFront(true);
        return;
    }
    juce::Component::SafePointer<ChannelStrip> safe(this);
    // Live device rate so the curve's magnitude maths matches what the engine
    // applies; getLatencyReport().sampleRate is the UI-thread convention
    // already used for the latency readout.
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    // Bands are snapshotted at open time (same semantics as the title);
    // every in-window edit lands here. Editing implies engagement: the
    // engine starts bypassed (scene default eqEnabled=false) and the
    // window is the app's only engage path, so a drag must be audible.
    auto* window = new EQWindow(
        "EQ - " + channel.name, channel.eqBands,
        [safe](const std::vector<pluginrack::EqBand>& bands) {
            if (safe == nullptr) return;
            safe->audioEngine.setChannelEqBypassed(safe->channel.id, false);
            safe->audioEngine.setChannelEq(safe->channel.id, bands);
        },
        liveRateHz, false, channel.eqRtaOffsetDb, channel.eqRtaWeighting);
    window->applySpectrumOffset = [safe](float offsetDb) {
        if (safe == nullptr) return;
        safe->audioEngine.setChannelEqRtaOffset(safe->channel.id, offsetDb);
    };
    window->applyWeighting = [safe](int weighting) {
        if (safe == nullptr) return;
        safe->audioEngine.setChannelEqRtaWeighting(safe->channel.id, weighting);
    };
    // Analyzer wiring: the EQ reads its own post-EQ tap (eqTap), so its
    // RTA shows what leaves the EQ — a later Multiband can't tint it, and
    // the Multiband RTA (multibandTap) can't see the EQ's boost.
    window->pullAnalyzerTap = [safe](bool postEq, float* destL, float* destR) {
        if (safe == nullptr) return;
        safe->channel.eqTap.snapshot(postEq, destL, destR,
                                     EQWindow::kAnalyzerFftSize);
    };
    window->setAnalyzerTapMode = [safe](int mode) {
        if (safe == nullptr) return;
        safe->channel.eqTap.setMode(static_cast<std::uint32_t>(mode));
    };
    // Start the analyzer AFTER the tap callbacks above are wired: the mode
    // call forwards into the ring, and before this point it addressed no one
    // (this ordering was the "dead RTA until mode toggle" bug). Fixed Post.
    window->setAnalyzerMode(EQWindow::kAnalyzerPost);
    // Delay knob: seeded from the strip, persisted through the engine.
    // Editing engages the EQ like a band drag does, so the new delay is
    // audible in the window the user is looking at.
    window->setDelayMs(channel.eqDelayMs);
    window->applyDelayMs = [safe](float delayMs) {
        if (safe == nullptr) return;
        safe->audioEngine.setChannelEqBypassed(safe->channel.id, false);
        safe->audioEngine.setChannelEqDelay(safe->channel.id, delayMs);
    };
    // Phase flip: seeded from the strip, persisted through the engine.
    // Editing engages the EQ like a band drag does.
    window->setPhaseFlip(channel.eqPhaseFlip.get());
    window->applyPhaseFlip = [safe](bool flipped) {
        if (safe == nullptr) return;
        safe->audioEngine.setChannelEqBypassed(safe->channel.id, false);
        safe->audioEngine.setChannelEqPhaseFlip(safe->channel.id, flipped);
    };
    // Whole-EQ enable: seed from the strip's bypass flag (the ctor defaults to
    // enabled, which would lie about a bypassed scene) and persist clicks
    // through the engine; the strip's EQ card follows immediately.
    window->setEqEnabled(!channel.eqBypassed.get());
    window->applyEnabled = [safe](bool enabled) {
        if (safe == nullptr) return;
        safe->audioEngine.setChannelEqBypassed(safe->channel.id, !enabled);
        safe->refreshInserts();
    };
    eqWindow = window;
    window->onCloseRequest = [safe] {
        if (safe == nullptr) return;
        safe->closeEqWindow();
    };
}

void ChannelStrip::closeEqWindow() {
    if (eqWindow == nullptr) return;
    auto* doomed = eqWindow;
    eqWindow = nullptr;
    delete doomed;
}

void ChannelStrip::closeAllEffectWindows() {
    closeEqWindow();
    if (dynamicsWindow != nullptr) {
        auto* doomed = dynamicsWindow;
        dynamicsWindow = nullptr;
        channel.dynamicsTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (multibandWindow != nullptr) {
        auto* doomed = multibandWindow;
        multibandWindow = nullptr;
        channel.multibandTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (deEsserWindow != nullptr) {
        auto* doomed = deEsserWindow;
        deEsserWindow = nullptr;
        channel.deEsserTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (limiterWindow != nullptr) {
        auto* doomed = limiterWindow;
        limiterWindow = nullptr;
        channel.limiterTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (feedbackSuppressorWindow != nullptr) {
        auto* doomed = feedbackSuppressorWindow;
        feedbackSuppressorWindow = nullptr;
        channel.feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (spectralDenoiserWindow != nullptr) {
        auto* doomed = spectralDenoiserWindow;
        spectralDenoiserWindow = nullptr;
        delete doomed;
    }
    if (generatorWindow != nullptr) {
        auto* doomed = generatorWindow;
        generatorWindow = nullptr;
        delete doomed;
    }
    if (saturationWindow != nullptr) {
        auto* doomed = saturationWindow;
        saturationWindow = nullptr;
        delete doomed;
    }
    if (reverbWindow != nullptr) {
        auto* doomed = reverbWindow;
        reverbWindow = nullptr;
        delete doomed;
    }
    if (delayWindow != nullptr) {
        auto* doomed = delayWindow;
        delayWindow = nullptr;
        delete doomed;
    }
}



void ChannelStrip::refreshDynamicsButtons() {
    // No standalone buttons left: still syncs an open Dynamics window.
    if (dynamicsWindow == nullptr) return;
    const auto type = dynamicsWindow->getType();
    const auto found = std::find_if(channel.effects.begin(), channel.effects.end(),
                                    [type](const auto& effect) { return effect.type == type; });
    if (found == channel.effects.end()) return;
    dynamicsWindow->setBypassed(found->bypassed);
    if (type == pluginrack::DynamicsEffectType::Compressor) {
        const auto gateIt = std::find_if(
            channel.effects.begin(), channel.effects.end(), [](const auto& effect) {
                return effect.type == pluginrack::DynamicsEffectType::Gate;
            });
        if (gateIt != channel.effects.end()) dynamicsWindow->setGate(*gateIt);
    }
}

void ChannelStrip::resized() {
    auto area = getLocalBounds().reduced(theme::ui::kSpace1);

    // Header: the strip's own buttons take a short row of their own so the
    // channel name keeps the full width instead of collapsing to "Cha...".
    auto actionsRow = area.removeFromTop(theme::metrics::kActionH);
    // The grip takes its lane before any action does: a button that eats the
    // row would leave it zero-wide and make the strip impossible to drag.
    dragHandleBounds = dragHandleVisible
                           ? actionsRow.removeFromLeft(theme::metrics::kActionH)
                           : juce::Rectangle<int>();
    removeChannelButton.setBounds(actionsRow.removeFromRight(theme::metrics::kCloseW));
    if (splitButton.isVisible()) {
        actionsRow.removeFromRight(theme::ui::kTightGap);
        splitButton.setBounds(actionsRow.removeFromRight(theme::metrics::kActionW));
    }
    area.removeFromTop(theme::ui::kTightGap);
    deviceControl.setBounds(area.removeFromTop(theme::metrics::kDeviceH));
    area.removeFromTop(theme::ui::kSpace1);

    // A recorded-track source has no input mapping: the chip row becomes the
    // transport (play, stop, loop) with the position bar on a thin row below.
    if (recordingMode_) {
        auto transportRow = area.removeFromTop(theme::metrics::kFieldH);
        const int buttonW = juce::jmax(20, (transportRow.getWidth() - 2 * theme::ui::kTightGap) / 4);
        playButton.setBounds(transportRow.removeFromLeft(buttonW));
        transportRow.removeFromLeft(theme::ui::kTightGap);
        stopButton.setBounds(transportRow.removeFromLeft(buttonW));
        transportRow.removeFromLeft(theme::ui::kTightGap);
        loopButton.setBounds(transportRow);
        area.removeFromTop(theme::ui::kTightGap);
        playbackBar.setBounds(area.removeFromTop(theme::metrics::kActionH));
    } else if (inputEditing) {
        auto editRow = area.removeFromTop(theme::metrics::kFieldH);
        modeCombo.setBounds(editRow.removeFromLeft(44));
        editRow.removeFromLeft(theme::ui::kTightGap);
        if (inputComboB.isVisible()) {
            const int comboW = (editRow.getWidth() - theme::ui::kTightGap) / 2;
            inputComboA.setBounds(editRow.removeFromLeft(comboW));
            editRow.removeFromLeft(theme::ui::kTightGap);
            inputComboB.setBounds(editRow);
        } else {
            inputComboA.setBounds(editRow);
        }
        area.removeFromTop(theme::ui::kTightGap);
        inputChip.setBounds(area.removeFromTop(theme::metrics::kFieldH));
    } else {
        inputChip.setBounds(area.removeFromTop(theme::metrics::kFieldH));
    }
    area.removeFromTop(theme::ui::kTightGap);

    // Trim and Pan share one row, above the chain: the first two things a
    // channel is reached for sit where the eye lands, not below eight slots.
    auto gainRow = area.removeFromTop(88);
    const int knobCellW = (gainRow.getWidth() - theme::ui::kSpace1) / 2;
    auto trimCell = gainRow.removeFromLeft(knobCellW);
    gainRow.removeFromLeft(theme::ui::kSpace1);
    auto panCell = gainRow.removeFromLeft(knobCellW);
    auto trimCaptionRow = trimCell.removeFromTop(14);
    // Learn sits on its own thin row under the knob: beside the caption it left
    // the "Trim" label only a few pixels on a narrow strip.
    // resized() can run during construction, before the button exists.
    auto learnRow = trimCell.removeFromBottom(16).reduced(2, 0);
    if (learnTrimButton != nullptr) learnTrimButton->setBounds(learnRow);
    levelLabel.setBounds(trimCaptionRow);
    levelKnob.setBounds(trimCell.reduced(theme::ui::kTightGap));
    panLabel.setBounds(panCell.removeFromTop(14));
    panKnob.setBounds(panCell.reduced(theme::ui::kTightGap));
    area.removeFromTop(theme::ui::kSpace1);

    // Unified built-in and VST chain: 3 built-ins + the live inserts.
    // The rows give height back before they squeeze the fader out of the strip.
    vstHeader.setBounds(area.removeFromTop(14));
    const int reservedBelow = theme::ui::kSpace1 + 150; // fader
    const int rowCount = juce::jmax(1, slots.size());
    const int chainSpace = juce::jmax(0, area.getHeight() - theme::ui::kSpace1 - reservedBelow);
    const int slotH = juce::jlimit(14, 20, (chainSpace - 2 * rowCount) / rowCount);
    for (int i = 0; i < (int)slots.size(); ++i) {
        slots[i]->setBounds(area.removeFromTop(slotH));
        area.removeFromTop(theme::ui::kTightGap);
    }
    area.removeFromTop(theme::ui::kSpace1);

    // fader + meter (bottom, dominant). The meter lines its bars up with the
    // fader's travel itself and keeps the readouts in the strip above the
    // travel, so it takes the fader's full height.
    auto footer = area.removeFromBottom(theme::metrics::kRowH); // M / S
    const int third = (footer.getWidth() - 2 * theme::ui::kSpace1) / 3;
    auto fm = area;
    auto meterColumn = fm.removeFromRight(LevelMeter::kPreferredWidth);
    fm.removeFromRight(theme::ui::kSpace1);
    faderSlider.setBounds(fm);
    levelMeter.setBounds(meterColumn);

    muteButton.setBounds(footer.removeFromLeft(third));
    footer.removeFromLeft(theme::ui::kSpace1);
    soloButton.setBounds(footer.removeFromLeft(third));
    footer.removeFromLeft(theme::ui::kSpace1);
    recButton.setBounds(footer);
}

void ChannelStrip::refreshInserts() {
    // The compressor and the gate share the Dynamics card, so rows are not a
    // one-to-one map of the chain any more.
    const auto rows = pluginrack::buildChainRows(channel.chain, channel.effects);
    chainRowCount = static_cast<int>(rows.size());
    const bool canAddVst =
        static_cast<int>(channel.inserts.size()) < kChainVstSlots;
    const int totalRows = canAddVst ? chainRowCount + 1 : chainRowCount;
    while (slots.size() < totalRows) {
        auto* slot = slots.add(new InsertSlotComponent(*this, slots.size()));
        addAndMakeVisible(*slot);
    }
    while (slots.size() > totalRows) {
        removeChildComponent(slots.getLast());
        slots.removeLast();
    }
    for (int i = chainRowCount; i < slots.size(); ++i)
        slots[i]->setAddSlot(i == chainRowCount);

    const auto compressor = std::find_if(channel.effects.begin(), channel.effects.end(),
                                         [](const auto& effect) {
                                             return effect.type
                                                    == pluginrack::DynamicsEffectType::Compressor;
                                         });
    const auto gate = std::find_if(channel.effects.begin(), channel.effects.end(),
                                   [](const auto& effect) {
                                       return effect.type == pluginrack::DynamicsEffectType::Gate;
                                   });
    for (int r = 0; r < chainRowCount; ++r) {
        const auto& indices = rows[static_cast<std::size_t>(r)];
        const auto item = channel.chain[static_cast<std::size_t>(indices.front())];
        if (indices.size() > 1) {
            // Compressor + gate: one switch each, and a click on the row opens
            // the panel that carries both.
            const int compIndex =
                pluginrack::compressorIndexInRow(channel.chain, channel.effects, indices);
            const int gateIndex = indices.front() == compIndex ? indices.back() : indices.front();
            const auto compItem = channel.chain[static_cast<std::size_t>(compIndex)];
            const auto gateItem = channel.chain[static_cast<std::size_t>(gateIndex)];
            slots[r]->setBuiltInPair(
                "Dynamics", compItem,
                CardSwitch{ compItem, compressor != channel.effects.end() && compressor->bypassed,
                            "C", "Compressor: click to bypass, right-click to open the panel" },
                CardSwitch{ gateItem, gate != channel.effects.end() && gate->bypassed, "G",
                            "Gate: click to bypass, right-click to open the panel" });
            continue;
        }
        if (item.type == pluginrack::ChainItemType::Insert) {
            auto it = std::find_if(channel.inserts.begin(), channel.inserts.end(),
                                   [id = item.id](const auto& insert) { return insert->id == id; });
            slots[r]->setInsert(it == channel.inserts.end() ? nullptr : it->get());
        } else if (item.type == pluginrack::ChainItemType::Eq) {
            slots[r]->setBuiltIn(item, "EQ", channel.eqBypassed.get());
        } else if (item.type == pluginrack::ChainItemType::Multiband) {
            const auto it = std::find_if(channel.multibandEffects.begin(), channel.multibandEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "Multiband Comp", it!=channel.multibandEffects.end() && it->bypassed);
        } else if (item.type == pluginrack::ChainItemType::DeEsser) {
            const auto it = std::find_if(channel.deEsserEffects.begin(), channel.deEsserEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "De-esser", it!=channel.deEsserEffects.end() && it->bypassed);
        } else if (item.type == pluginrack::ChainItemType::Limiter) {
            const auto it = std::find_if(channel.limiterEffects.begin(), channel.limiterEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "Limiter", it!=channel.limiterEffects.end() && it->bypassed);
        } else if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) {
            const auto it = std::find_if(channel.feedbackSuppressorEffects.begin(), channel.feedbackSuppressorEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "Feedback Suppressor", it!=channel.feedbackSuppressorEffects.end() && it->bypassed);
        } else if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
            const auto it = std::find_if(channel.spectralDenoiserEffects.begin(), channel.spectralDenoiserEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "Spectral Denoiser", it!=channel.spectralDenoiserEffects.end() && it->bypassed);
        } else if (item.type == pluginrack::ChainItemType::Generator) {
            const auto it = std::find_if(channel.generatorEffects.begin(), channel.generatorEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "Generator", it!=channel.generatorEffects.end() && it->bypassed);
        } else if (item.type == pluginrack::ChainItemType::Saturation) {
            const auto it = std::find_if(channel.saturationEffects.begin(), channel.saturationEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "Saturation", it!=channel.saturationEffects.end() && it->bypassed);
        } else if (item.type == pluginrack::ChainItemType::Reverb) {
            const auto it = std::find_if(channel.reverbEffects.begin(), channel.reverbEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "Reverb", it!=channel.reverbEffects.end() && it->bypassed);
        } else if (item.type == pluginrack::ChainItemType::Delay) {
            const auto it = std::find_if(channel.delayEffects.begin(), channel.delayEffects.end(), [id=item.id](const auto& e){return e.id==id;});
            slots[r]->setBuiltIn(item, "Delay", it!=channel.delayEffects.end() && it->bypassed);
        } else {
            const auto it = std::find_if(channel.effects.begin(), channel.effects.end(),
                                         [id = item.id](const auto& effect) { return effect.id == id; });
            const bool isCompressor = it != channel.effects.end()
                                          ? it->type == pluginrack::DynamicsEffectType::Compressor
                                          : item.id == 1;
            slots[r]->setBuiltIn(item, isCompressor ? "Compressor" : "Gate",
                                 it != channel.effects.end() && it->bypassed);
        }
    }
    const auto hottest = audioEngine.getHighestLatencyInsert(channel.id);
    if (hottest.latencySamples > 0) {
        const double sampleRate = audioEngine.getLatencyReport().sampleRate;
        const double ms = hottest.latencySamples / (sampleRate > 0.0 ? sampleRate : 48000.0) * 1000.0;
        vstHeader.setText("VST RACK - hottest " + hottest.name + " "
                              + juce::String((int)std::round(ms)) + " ms",
                          juce::dontSendNotification);
    } else {
        vstHeader.setText("VST RACK", juce::dontSendNotification);
    }
    repaint();
}

void ChannelStrip::rebuildInputCombos(int count) {
    if (count == inputComboCount) return;
    inputComboCount = count;
    inputComboA.clear(juce::dontSendNotification);
    inputComboB.clear(juce::dontSendNotification);
    for (int i = 1; i <= count; ++i) {
        inputComboA.addItem("A" + juce::String(i), i);
        inputComboB.addItem("B" + juce::String(i), i);
    }
}

void ChannelStrip::refreshColour() {
    if (channel.colourHue == appliedHue) return;
    appliedHue = channel.colourHue;
    const auto accent = theme::stripColour(appliedHue);
    faderSlider.setColour(juce::Slider::trackColourId, accent);
    faderSlider.setColour(juce::Slider::thumbColourId, accent);
    // The bottom accent bar paints from the live hue, so it needs the repaint.
    repaint();
}

void ChannelStrip::refreshInput() {
    // A rack-side rename or a scene load reaches the strip through the board's
    // refresh, so the identity colour is re-derived here too.
    refreshColour();
    // Device name/error are written by the device-opener worker: take a locked
    // snapshot instead of reading the strip fields directly.
    const auto deviceState = audioEngine.getChannelDeviceState(channel.id);
    const auto playback = audioEngine.getChannelPlaybackState(channel.id);
    recordingMode_ = playback.isRecordingSource;
    const bool mono = channel.layout == pluginrack::ChannelLayout::Mono;
    // A recorded track has no physical input to map or split.
    const bool hasInputDevice = deviceState.deviceName.isNotEmpty() && !recordingMode_;
    // Splitting is only possible with two or more physical inputs, and a
    // channel already running mono has nothing left to split; hide the button
    // instead of offering a click that can only explain it cannot run.
    const bool canSplit = hasInputDevice && deviceState.availableInputs >= 2 && !mono;
    splitButton.setVisible(canSplit);
    levelMeter.setStereo(!mono);
    modeCombo.setSelectedId(mono ? 1 : 2, juce::dontSendNotification);
    const int a = channel.inputChannels.empty() ? 1 : channel.inputChannels[0] + 1;
    const int b = channel.inputChannels.size() > 1 ? channel.inputChannels[1] + 1 : a;
    // The device decides how many inputs exist; the 16 floor keeps the control
    // usable before a device is open, and the mapping is always allowed so a
    // saved index above the device's count is shown, never silently moved.
    rebuildInputCombos(juce::jmax(16, deviceState.availableInputs, a, b));
    inputComboA.setSelectedId(a, juce::dontSendNotification);
    inputComboB.setSelectedId(b, juce::dontSendNotification);
    const juce::String aText = "A" + juce::String(a);
    if (!hasInputDevice) inputChip.setButtonText("No input");
    else if (inputEditing) inputChip.setButtonText("Done");
    else if (mono) inputChip.setButtonText(aText);
    else inputChip.setButtonText(aText + " + A" + juce::String(b));
    inputChip.setToggleState(inputEditing, juce::dontSendNotification);
    modeCombo.setVisible(hasInputDevice && inputEditing);
    inputComboA.setVisible(hasInputDevice && inputEditing);
    inputComboB.setVisible(hasInputDevice && inputEditing && !mono);
    inputChip.setVisible(!recordingMode_);
    for (auto* c : std::initializer_list<juce::Component*>{&playButton, &stopButton, &loopButton,
                                                           &playbackBar})
        c->setVisible(recordingMode_);
    if (recordingMode_) {
        deviceControl.setDeviceName("Recording: "
                                    + juce::File(playback.file).getFileNameWithoutExtension());
        deviceControl.setBackendType("REC");
        deviceControl.setError(playback.error);
        refreshPlaybackControls();
    } else {
        deviceControl.setDeviceName(deviceState.deviceName);
        deviceControl.setBackendType(deviceState.deviceType);
        // The device control already shows the error in red (and its tooltip), so
        // it is not repeated a second time under the input chip.
        deviceControl.setError(deviceState.error);
    }
    resized();
}

void ChannelStrip::refreshPlaybackControls() {
    if (!recordingMode_) return;
    const auto state = audioEngine.getChannelPlaybackState(channel.id);
    const bool playing = state.state == pluginrack::FilePlayer::State::Playing;
    // Pause glyph while playing, play glyph otherwise.
    playButton.setLabel(playing ? juce::String::fromUTF8("\xe2\x8f\xb8")
                                : juce::String::fromUTF8("\xe2\x96\xb6"));
    playButton.setToggleState(playing);
    playButton.setEnabledState(state.hasPlayer);
    stopButton.setEnabledState(state.hasPlayer);
    loopButton.setToggleState(state.loop);
    playbackBar.setActive(state.hasPlayer);
    playbackBar.setPosition(state.lengthSeconds > 0.0 ? state.positionSeconds / state.lengthSeconds : 0.0,
                            state.positionSeconds, state.lengthSeconds);
    if (state.underruns > 0)
        playbackBar.setTooltip("Playback position - click or drag to seek\nDisk underruns: "
                               + juce::String(static_cast<juce::int64>(state.underruns)));
}

void ChannelStrip::browseForRecording() {
    const juce::File start = audioEngine.getRecordFolder().isNotEmpty()
                                 ? juce::File(audioEngine.getRecordFolder())
                                 : juce::File::getSpecialLocation(juce::File::userMusicDirectory);
    recordingChooser = std::make_unique<juce::FileChooser>("Choose a recording to play", start, "*.wav");
    juce::Component::SafePointer<ChannelStrip> safe(this);
    recordingChooser->launchAsync(
        juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
        [safe](const juce::FileChooser& chooser) {
            const auto file = chooser.getResult();
            if (safe == nullptr || file == juce::File()) return;
            safe->chooseRecording(file);
        });
}

void ChannelStrip::chooseRecording(const juce::File& file) {
    const auto error = audioEngine.setChannelPlaybackFile(channel.id, file);
    refreshInput();
    if (error.isNotEmpty())
        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
}

void ChannelStrip::refreshControlValues() {
    // dontSendNotification throughout: this follows the engine, it never
    // writes it.
    const auto held = [](juce::Slider& s) {
        if (s.isMouseButtonDown()) return true;
        // Focus alone is not holding: it lingers after a drag ends, and
        // polling must resume then. Only an open value box means the user's
        // keystrokes would be clobbered by following the engine.
        const auto* focused = juce::Component::getCurrentlyFocusedComponent();
        if (dynamic_cast<const juce::TextEditor*>(focused) == nullptr) return false;
        for (const auto* c = focused; c != nullptr; c = c->getParentComponent())
            if (c == &s) return true;
        return false;
    };
    const auto follow = [&held](juce::Slider& s, double engineValue) {
        if (!held(s)) s.setValue(engineValue, juce::dontSendNotification);
    };
    follow(faderSlider, channel.gainDb.get());
    follow(panKnob, channel.pan.get());
    follow(levelKnob, channel.trimDb.get());
    muteButton.setToggleState(channel.muted.get(), juce::dontSendNotification);
    soloButton.setToggleState(channel.soloed.get(), juce::dontSendNotification);
    // The source can change under the strip (a scene recall, another view's
    // menu): rebuild the row when it does, otherwise follow the transport.
    if (audioEngine.getChannelPlaybackState(channel.id).isRecordingSource != recordingMode_)
        refreshInput();
    else
        refreshPlaybackControls();
    recButton.setToggleState(channel.recordArmed.get(), juce::dontSendNotification);
    // Record dot: only armed strips that are in the running take.
    recButton.setButtonText(channel.recordArmed.get() && audioEngine.isRecording()
                                ? juce::String::fromUTF8("\xe2\x97\x8f Rec") : "Rec");
}

void ChannelStrip::applyInputMapping() {
    const bool mono = modeCombo.getSelectedId() == 1;
    const int a = juce::jmax(0, juce::jmax(1, inputComboA.getSelectedId()) - 1);
    std::vector<int> mapping;
    if (mono) {
        mapping = {a};
    } else {
        int b = juce::jmax(0, juce::jmax(1, inputComboB.getSelectedId()) - 1);
        if (b == a) b = (a == 0 ? 1 : 0);
        mapping = {a, b};
    }
    audioEngine.setChannelMapping(channel.id,
                                 mono ? pluginrack::ChannelLayout::Mono : pluginrack::ChannelLayout::Stereo,
                                 mapping);
    refreshInput();
}

void ChannelStrip::splitIntoMonoChannels() {
    const auto deviceState = audioEngine.getChannelDeviceState(channel.id);
    const auto& device = deviceState.deviceName;
    // The capture only stores what was requested; the device may expose more
    // physical inputs than this channel's mapping uses.
    const int inputs = deviceState.availableInputs;
    if (device.isEmpty() || inputs < 2) {
        juce::AlertWindow::showMessageBoxAsync(
            juce::MessageBoxIconType::InfoIcon, "PluginRack",
            "Split needs an input device with at least two available physical inputs.");
        return;
    }

    juce::Component::SafePointer<ChannelStrip> safe(this);
    juce::AlertWindow::showAsync(
        juce::MessageBoxOptions()
            .withIconType(juce::MessageBoxIconType::QuestionIcon)
            .withTitle("PluginRack")
            .withMessage("Split into mono channels? The " + juce::String(device) + " device has "
                          + juce::String(inputs) + " inputs; each gets its own mono strip.")
            .withButton("Split")
            .withButton("Cancel"),
        [safe, device, inputs](int result) {
            if (result == 0 || safe == nullptr) return;
            auto& engine = safe->audioEngine;
            const std::uint32_t firstId = safe->channel.id;
            // Keep a custom name: "Shure SM7B" becomes "Shure SM7B 1", while
            // the default "Ch 1" still becomes "Input 1".
            const juce::String baseName = splitBaseName(safe->channel.name);
            // Add every strip before touching a mapping: a mapping edit starts
            // the background capture reopen, and addChannel() refuses while
            // that job is running.
            std::vector<std::uint32_t> ids{firstId};
            for (int i = 1; i < inputs; ++i) {
                // addChannel() refuses at the strip limit; without the count
                // check the rename would land on whatever strip was last.
                const auto before = engine.getChannels().size();
                engine.addChannel();
                const auto& chans = engine.getChannels();
                if (chans.size() <= before) break;
                ids.push_back(chans.back()->id);
                // Name the device without opening it per strip: one worker
                // pass opens the shared capture at the widest mapping.
                engine.assignChannelInputDevice(chans.back()->id, device);
            }
            if (ids.size() < 2) {
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::InfoIcon, "PluginRack",
                    "Split failed: audio was busy. Please try again.");
                return;
            }
            for (std::size_t i = 0; i < ids.size(); ++i) {
                engine.setChannelMapping(ids[i], pluginrack::ChannelLayout::Mono,
                                         {static_cast<int>(i)});
                engine.setChannelName(ids[i], baseName + " " + juce::String(i + 1));
            }
            engine.reopenInputsAsync();
            // Copy the callback: this strip is destroyed when the mixer rebuilds.
            auto callback = safe->rebuildCallback;
            juce::MessageManager::callAsync([callback] { if (callback) callback(); });
        });
}

juce::String ChannelStrip::insertPlugin(const juce::File& file, int pluginUniqueId) {
    // The load is asynchronous; the strip refreshes when it finishes.
    const auto channelId = channel.id;
    juce::Component::SafePointer<ChannelStrip> safe(this);
    audioEngine.addPluginAsync(channelId, file, pluginUniqueId, [safe](juce::String error) {
        if (safe == nullptr) return;
        safe->refreshAfterInsertChange();
        if (error.isNotEmpty()) {
            juce::AlertWindow::showMessageBoxAsync(
                juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
        }
    });
    return {};
}

void ChannelStrip::erasePlugin(std::uint32_t insertId) {
    // Mirror OutputStrip: the rack may have docked an editor owned by this
    // insert. Release-only on purpose (see InsertHost.h): a rebuild here
    // would re-dock the doomed insert. Null-safe; a second release from the
    // slot's remove button is a no-op.
    if (auto release = pluginRemovingHook()) release();
    audioEngine.removePlugin(channel.id, insertId);
}

void ChannelStrip::setPluginBypass(std::uint32_t insertId, bool bypassed) {
    audioEngine.setPluginBypassed(channel.id, insertId, bypassed);
}

void ChannelStrip::reloadPlugin(std::uint32_t insertId) {
    audioEngine.reloadInsert(channel.id, insertId);
    refreshAfterInsertChange();
}

void ChannelStrip::reorderChainItem(pluginrack::ChainItem item, int targetIndex) {
    // A card moves as one: collect every chain entry it covers.
    const auto rows = pluginrack::buildChainRows(channel.chain, channel.effects);
    std::vector<pluginrack::ChainItem> cardItems{ item };
    for (const auto& row : rows) {
        const bool holdsItem = std::any_of(row.begin(), row.end(), [this, &item](int index) {
            return channel.chain[static_cast<std::size_t>(index)] == item;
        });
        if (!holdsItem) continue;
        if (row.size() > 1) {
            cardItems.clear();
            for (const int index : row)
                cardItems.push_back(channel.chain[static_cast<std::size_t>(index)]);
        }
        break;
    }
    // Plan the card against a simulated chain: the engine erases each item
    // before inserting it, so a drop below the card lands where the marker
    // showed instead of one row past it.
    const auto moves =
        pluginrack::planChainCardMoves(channel.chain, rows, targetIndex, cardItems);
    for (const auto& move : moves)
        audioEngine.moveChannelChainItem(channel.id, move.item, move.targetIndex);
    juce::Component::SafePointer<ChannelStrip> safe(this);
    juce::MessageManager::callAsync([safe] {
        if (safe == nullptr) return;
        // Copy the callback before touching anything: a host that still wires
        // only the structural rebuild destroys this strip from inside it.
        auto callback = safe->onInsertsChanged;
        safe->chainDropTarget = -1;
        safe->refreshInserts();
        if (callback) callback();
    });
}

int ChannelStrip::chainBoundaryY(int targetIndex) const {
    if (chainRowCount <= 0) return vstHeader.getBottom() + 1;
    const int target = juce::jlimit(0, chainRowCount, targetIndex);
    if (target < chainRowCount) return juce::jmax(0, slots[target]->getY() - 2);
    return slots[chainRowCount - 1]->getBottom();
}

int ChannelStrip::chainDropIndexAt(juce::Point<int> parentPoint) {
    int index = 0;
    for (int i = 0; i < chainRowCount; ++i)
        if (parentPoint.y > slots[i]->getBounds().getCentreY()) index = i + 1;
    return index;
}

void ChannelStrip::previewChainItem(int targetIndex) {
    chainDropTarget = juce::jlimit(0, chainRowCount, targetIndex);
    repaint();
}

void ChannelStrip::clearChainPreview() {
    chainDropTarget = -1;
    repaint();
}

void ChannelStrip::setBuiltInBypass(pluginrack::ChainItem item, bool bypassed) {
    if (item.type == pluginrack::ChainItemType::Eq) {
        audioEngine.setChannelEqBypassed(channel.id, bypassed);
        // The card is the panel's other bypass switch, so the panel follows it.
        if (eqWindow != nullptr) eqWindow->setEqEnabled(!bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Multiband) {
        auto effects = channel.multibandEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelMultiband(channel.id, effects);
        if (multibandWindow != nullptr) multibandWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::DeEsser) {
        auto effects = channel.deEsserEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelDeEssers(channel.id, effects);
        if (deEsserWindow != nullptr) deEsserWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Limiter) {
        auto effects = channel.limiterEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelLimiters(channel.id, effects);
        if (limiterWindow != nullptr) limiterWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) {
        auto effects = channel.feedbackSuppressorEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelFeedbackSuppressors(channel.id, effects);
        if (feedbackSuppressorWindow != nullptr) feedbackSuppressorWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
        auto effects = channel.spectralDenoiserEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelSpectralDenoisers(channel.id, effects);
        if (spectralDenoiserWindow != nullptr) spectralDenoiserWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Generator) {
        auto effects = channel.generatorEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelGenerators(channel.id, effects);
        if (generatorWindow != nullptr) generatorWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Saturation) {
        auto effects = channel.saturationEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelSaturations(channel.id, effects);
        if (saturationWindow != nullptr) saturationWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Reverb) {
        auto effects = channel.reverbEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelReverbs(channel.id, effects);
        if (reverbWindow != nullptr) reverbWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Delay) {
        auto effects = channel.delayEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setChannelDelays(channel.id, effects);
        if (delayWindow != nullptr) delayWindow->setBypassed(bypassed);
        return;
    }
    auto effects = channel.effects;
    effectedit::setBypass(effects, item.id, bypassed);
    audioEngine.setChannelEffects(channel.id, effects);
    // An open dynamics panel mirrors the gate row; a chain-row toggle has to
    // reach it or the panel keeps showing the old switch state.
    refreshDynamicsButtons();
}

void ChannelStrip::activateBuiltIn(pluginrack::ChainItem item) {
    if (item.type == pluginrack::ChainItemType::Eq)
        openEqWindow();
    else if (item.type == pluginrack::ChainItemType::Multiband)
        openMultibandWindow();
    else if (item.type == pluginrack::ChainItemType::DeEsser)
        openDeEsserWindow();
    else if (item.type == pluginrack::ChainItemType::Limiter)
        openLimiterWindow();
    else if (item.type == pluginrack::ChainItemType::FeedbackSuppressor)
        openFeedbackSuppressorWindow();
    else if (item.type == pluginrack::ChainItemType::SpectralDenoiser)
        openSpectralDenoiserWindow();
    else if (item.type == pluginrack::ChainItemType::Generator)
        openGeneratorWindow();
    else if (item.type == pluginrack::ChainItemType::Saturation)
        openSaturationWindow();
    else if (item.type == pluginrack::ChainItemType::Reverb)
        openReverbWindow();
    else if (item.type == pluginrack::ChainItemType::Delay)
        openDelayWindow();
    // Gate and Compressor share one panel; it is where the gate row lives.
    else
        openDynamicsWindow(pluginrack::DynamicsEffectType::Compressor);
}

void ChannelStrip::insertBuiltIn(pluginrack::ChainItem item, int chainIndex) {
    // Built-ins are singletons: picking one from the menu moves it to the
    // clicked slot and unbypasses it, so the effect audibly lands there.
    // A removed built-in is not in the chain yet, so restore it first — the
    // move planner only relocates entries that exist.
    audioEngine.ensureChannelChainItem(channel.id, item);
    if (item.type == pluginrack::ChainItemType::Multiband && std::none_of(channel.multibandEffects.begin(), channel.multibandEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.multibandEffects; effects.push_back(pluginrack::makeDefaultMultibandEffect(item.id)); audioEngine.setChannelMultiband(channel.id, effects);
    }
    if (item.type == pluginrack::ChainItemType::DeEsser && std::none_of(channel.deEsserEffects.begin(), channel.deEsserEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.deEsserEffects; effects.push_back(pluginrack::makeDefaultDeEsserEffect(item.id)); audioEngine.setChannelDeEssers(channel.id, effects);
    }
    if (item.type == pluginrack::ChainItemType::Limiter && std::none_of(channel.limiterEffects.begin(), channel.limiterEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.limiterEffects; effects.push_back(pluginrack::makeDefaultLimiterEffect(item.id)); audioEngine.setChannelLimiters(channel.id, effects);
    }
    if (item.type == pluginrack::ChainItemType::FeedbackSuppressor && std::none_of(channel.feedbackSuppressorEffects.begin(), channel.feedbackSuppressorEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.feedbackSuppressorEffects; effects.push_back(pluginrack::makeDefaultFeedbackSuppressorEffect(item.id)); audioEngine.setChannelFeedbackSuppressors(channel.id, effects);
    }
    if (item.type == pluginrack::ChainItemType::SpectralDenoiser && std::none_of(channel.spectralDenoiserEffects.begin(), channel.spectralDenoiserEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.spectralDenoiserEffects; effects.push_back(pluginrack::makeDefaultSpectralDenoiserEffect(item.id)); audioEngine.setChannelSpectralDenoisers(channel.id, effects);
    }
    if (item.type == pluginrack::ChainItemType::Generator && std::none_of(channel.generatorEffects.begin(), channel.generatorEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.generatorEffects; effects.push_back(pluginrack::makeDefaultGeneratorEffect(item.id)); audioEngine.setChannelGenerators(channel.id, effects);
    }
    if (item.type == pluginrack::ChainItemType::Saturation && std::none_of(channel.saturationEffects.begin(), channel.saturationEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.saturationEffects; effects.push_back(pluginrack::makeDefaultSaturationEffect(item.id)); audioEngine.setChannelSaturations(channel.id, effects);
    }
    if (item.type == pluginrack::ChainItemType::Reverb && std::none_of(channel.reverbEffects.begin(), channel.reverbEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.reverbEffects; effects.push_back(pluginrack::makeDefaultReverbEffect(item.id)); audioEngine.setChannelReverbs(channel.id, effects);
    }
    if (item.type == pluginrack::ChainItemType::Delay && std::none_of(channel.delayEffects.begin(), channel.delayEffects.end(), [&item](const auto& e){return e.id==item.id;})) {
        auto effects = channel.delayEffects; effects.push_back(pluginrack::makeDefaultDelayEffect(item.id)); audioEngine.setChannelDelays(channel.id, effects);
    }
    // Comp/Gate is one object: picking it restores the partner row too, so
    // the card comes back whole instead of one effect at a time.
    if (item.type == pluginrack::ChainItemType::Dynamics) {
        for (const auto& effect : channel.effects)
            if (effect.id != item.id)
                audioEngine.ensureChannelChainItem(channel.id,
                                                   {pluginrack::ChainItemType::Dynamics, effect.id});
    }
    const auto rows = pluginrack::buildChainRows(channel.chain, channel.effects);
    std::vector<pluginrack::ChainItem> cardItems{ item };
    for (const auto& row : rows) {
        const bool holdsItem = std::any_of(row.begin(), row.end(), [this, &item](int index) {
            return channel.chain[static_cast<std::size_t>(index)] == item;
        });
        if (!holdsItem) continue;
        if (row.size() > 1) {
            cardItems.clear();
            for (const int index : row)
                cardItems.push_back(channel.chain[static_cast<std::size_t>(index)]);
        }
        break;
    }
    const auto moves =
        pluginrack::planChainCardMoves(channel.chain, rows, chainIndex, cardItems);
    for (const auto& move : moves)
        audioEngine.moveChannelChainItem(channel.id, move.item, move.targetIndex);
    setBuiltInBypass(item, false);
    refreshAfterInsertChange();
}

void ChannelStrip::eraseBuiltIn(pluginrack::ChainItem item) {
    // Dynamics is one node: removing the card takes both effects.
    std::vector<pluginrack::ChainItem> cardItems{ item };
    if (item.type == pluginrack::ChainItemType::Dynamics) {
        const auto rows = pluginrack::buildChainRows(channel.chain, channel.effects);
        for (const auto& row : rows) {
            const bool holdsItem =
                std::any_of(row.begin(), row.end(), [this, &item](int index) {
                    return channel.chain[static_cast<std::size_t>(index)] == item;
                });
            if (!holdsItem || row.size() <= 1) continue;
            cardItems.clear();
            for (const int index : row)
                cardItems.push_back(channel.chain[static_cast<std::size_t>(index)]);
            break;
        }
    }
    for (const auto& entry : cardItems)
        audioEngine.removeChannelChainItem(channel.id, entry);
    // The removed card takes its own panel with it; the board no longer
    // rebuilds the strip (which used to close every panel as a side effect),
    // so close the one that just lost its effect and leave the rest open.
    if (item.type == pluginrack::ChainItemType::Eq) {
        closeEqWindow();
    } else if (item.type == pluginrack::ChainItemType::Dynamics
               && dynamicsWindow != nullptr) {
        dynamicsWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::Multiband
               && multibandWindow != nullptr) {
        multibandWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::DeEsser
               && deEsserWindow != nullptr) {
        deEsserWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::Limiter
               && limiterWindow != nullptr) {
        limiterWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::FeedbackSuppressor
               && feedbackSuppressorWindow != nullptr) {
        feedbackSuppressorWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::SpectralDenoiser
               && spectralDenoiserWindow != nullptr) {
        spectralDenoiserWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::Generator
               && generatorWindow != nullptr) {
        generatorWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::Saturation
               && saturationWindow != nullptr) {
        saturationWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::Reverb
               && reverbWindow != nullptr) {
        reverbWindow->onClose();
    } else if (item.type == pluginrack::ChainItemType::Delay
               && delayWindow != nullptr) {
        delayWindow->onClose();
    }
    refreshAfterInsertChange();
}

void ChannelStrip::refreshAfterInsertChange() {
    refreshInserts();
    // The board no longer recreates the strip after a chain edit, so lay the
    // new/removed slot rows out here instead of relying on the rebuild.
    resized();
    juce::Component::SafePointer<ChannelStrip> safe(this);
    juce::MessageManager::callAsync([safe] {
        if (safe == nullptr) return;
        // This strip is up to date; tell the host so it can refresh the other
        // views without rebuilding the board (which would close this strip's
        // and its neighbours' floating effect windows).
        auto callback = safe->onInsertsChanged;
        if (callback) callback();
    });
}

void ChannelStrip::paint(juce::Graphics& g) {
    theme::drawStripFace(g, getLocalBounds());
    auto content = getLocalBounds().reduced(1);
    g.setColour(theme::panel().withAlpha(0.42f));
    g.fillRect(content.removeFromTop(24));
    // Identity colour: bottom accent bar in the strip's own hue, inset for
    // the rounded corners so it never clips under the buttons above.
    theme::drawStripAccent(g, getLocalBounds(), channel.colourHue);
    paintDragHandle(g);
    if (chainDropTarget >= 0) {
        g.setColour(theme::cyan());
        g.fillRoundedRectangle(4.0f, static_cast<float>(chainBoundaryY(chainDropTarget)),
                               static_cast<float>(juce::jmax(0, getWidth() - 8)), 2.0f, 1.0f);
    }
}

void ChannelStrip::setDragHandleVisible(bool visible) {
    if (dragHandleVisible == visible) return;
    dragHandleVisible = visible;
    draggingHandle = false;
    resized();
    repaint();
}

void ChannelStrip::paintDragHandle(juce::Graphics& g) const {
    if (!dragHandleVisible || dragHandleBounds.isEmpty()) return;
    g.setColour(draggingHandle ? theme::cyan() : theme::dim().withAlpha(0.65f));
    const auto centre = dragHandleBounds.toFloat().getCentre();
    // Two columns of three dots: the usual "grab me to reorder" grip.
    for (int row = -1; row <= 1; ++row) {
        for (int column = 0; column <= 1; ++column) {
            g.fillEllipse(centre.x - 2.5f + static_cast<float>(column) * 4.0f,
                          centre.y - 3.0f + static_cast<float>(row) * 3.0f, 2.0f, 2.0f);
        }
    }
}

void ChannelStrip::mouseDown(const juce::MouseEvent& e) {
    if (onSelected) onSelected();
    if (dragHandleVisible && e.mods.isLeftButtonDown()
        && dragHandleBounds.contains(e.getPosition())) {
        draggingHandle = true;
        repaint();
        if (onDragHandleStarted) onDragHandleStarted();
    }
}

void ChannelStrip::mouseDrag(const juce::MouseEvent& e) {
    if (!draggingHandle) return;
    if (onDragHandleMoved) onDragHandleMoved(e.getScreenPosition());
}

void ChannelStrip::mouseUp(const juce::MouseEvent&) {
    if (!draggingHandle) return;
    draggingHandle = false;
    repaint();
    if (onDragHandleFinished) onDragHandleFinished();
}

void ChannelStrip::mouseMove(const juce::MouseEvent& e) {
    setMouseCursor(dragHandleVisible && dragHandleBounds.contains(e.getPosition())
                       ? juce::MouseCursor::DraggingHandCursor
                       : juce::MouseCursor::NormalCursor);
}

void ChannelStrip::mouseDoubleClick(const juce::MouseEvent&) {
    if (onDoubleClicked) onDoubleClicked();
}

bool ChannelStrip::insertDoubleClicked(AudioEngine::InsertSlot* insert) {
    if (insert == nullptr || !onInsertEditorRequested) return false;
    onInsertEditorRequested(insert->id);
    return true;
}
