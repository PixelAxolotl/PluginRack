#include "MixerComponent.h"

#include <algorithm>

#include "DeEsserWindow.h"
#include "EffectEdits.h"
#include "OpenEffectWindows.h"
#include "LimiterWindow.h"
#include "SaturationWindow.h"
#include "ReverbWindow.h"
#include "DelayWindow.h"
#include "FeedbackSuppressorWindow.h"
#include "MultibandWindow.h"

MixerComponent::OutputStrip::OutputStrip(MeterTicker& ticker,
                                                 AudioEngine::Output& outputState,
                                                 AudioEngine& engine, bool isBus)
    : output(outputState), audioEngine(engine), bus(isBus),
      outputId_(outputState.id),
      meter(ticker, gainSlider, outputState.peakL, outputState.peakR, outputState.rmsL,
            outputState.rmsR, nullptr, &outputState.extraMeters,
            &outputState.programLoudness) {
    deviceControl.setTitle(output.name);
    if (bus) {
        // A bus has no device or clock; the same header shows its name and
        // what the strip is. Right-click renames (DeviceControl has no
        // double-click path); the tooltip says exactly that.
        deviceControl.setDeviceName("sum of sends");
        deviceControl.setBusMode(true);
    } else {
        const auto deviceState = audioEngine.getOutputDeviceState(output.id);
        deviceControl.setDeviceName(deviceState.deviceName);
        deviceControl.setBackendType(deviceState.deviceType);
        deviceControl.setError(deviceState.error);
        deviceControl.setClock(audioEngine.isClockOutput(output.id));
    }
    meter.setStereo(output.layout != pluginrack::ChannelLayout::Mono);

    removeOutputButton.setFontSize(13.0f);
    removeOutputButton.setClickAction([this] {
        juce::Component::SafePointer<OutputStrip> safe(this);
        juce::MessageManager::callAsync([safe] {
            if (safe == nullptr) return;
            auto callback = safe->onRemoveRequested;
            if (callback) callback();
        });
    });
    removeOutputButton.setTooltip(bus ? "Remove this bus" : "Remove this output");
    addAndMakeVisible(removeOutputButton);

    spectrumButton.setTooltip("Open a spectrum analyzer for this strip's post-fader signal");
    spectrumButton.setClickAction([this] {
        if (spectrumWindow != nullptr) {
            spectrumWindow->toFront(true);
            return;
        }
        spectrumWindow = std::make_unique<SpectrumWindow>(
            output.name, output.spectrumTap, [this] { return audioEngine.getSampleRate(); });
        spectrumWindow->onClose = [this] {
            // Deferred: the close button is inside the window being destroyed.
            juce::Component::SafePointer<OutputStrip> safe(this);
            juce::MessageManager::callAsync([safe] {
                if (safe != nullptr) safe->spectrumWindow.reset();
            });
        };
        spectrumWindow->setVisible(true);
    });
    addAndMakeVisible(spectrumButton);

    if (!bus) {
    deviceControl.setOnClick([this] {
        DeviceMenu::showDeviceMenu(false, deviceControl,
                                   audioEngine.getOutputDeviceState(output.id).deviceName,
                                   audioEngine.getAvailableOutputDevices(),
                                   [this](juce::String chosen) {
            const std::uint32_t outputId = output.id;
            // The strip is rebuilt (and the engine Output freed) on every
            // structure change, while a device open can take seconds. The
            // worker only touches the engine, which outlives the strips; the
            // UI half re-checks the strip is still alive before touching it.
            auto* engine = &audioEngine;
            juce::Component::SafePointer<OutputStrip> safe(this);
            juce::Thread::launch([engine, outputId, chosen, safe] {
                const auto err = engine->setOutputDevice(outputId, chosen);
                juce::MessageManager::callAsync([safe, outputId, err] {
                    if (safe == nullptr) return;
                    const auto deviceState = safe->audioEngine.getOutputDeviceState(outputId);
                    safe->deviceControl.setDeviceName(deviceState.deviceName);
                    safe->deviceControl.setBackendType(deviceState.deviceType);
                    safe->deviceControl.setError(deviceState.error);
                    // A device choice can move the clock role, including the
                    // internal-clock fallback on a failed open. Re-read every
                    // output strip so the blue clock dot follows it.
                    if (safe->onDeviceChanged) safe->onDeviceChanged();
                    if (err.isNotEmpty()) {
                        juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", err);
                    }

                });
            });
        });
    });
    }
    deviceControl.setOnRename([this] {
        juce::Component::SafePointer<MixerComponent::OutputStrip> safe(this);
        StripDialog::show(bus ? "Rename bus" : "Rename output", output.name, output.colourHue,
                          [safe](const juce::String& newName, float newHue) -> juce::String {
            if (safe == nullptr) return {};
            const auto error = safe->audioEngine.renameOutput(safe->output.id, newName);
            if (error.isNotEmpty()) return error;
            safe->audioEngine.setOutputColourHue(safe->output.id, newHue);
            // Title from the engine (safe->output is a live engine reference),
            // so it can only show a name the scene actually holds.
            safe->deviceControl.setTitle(safe->output.name);
            safe->refreshColour();
            safe->repaint();
            if (safe->onRenamed) safe->onRenamed();
            return {};
        });
    });
    addAndMakeVisible(deviceControl);

    if (!bus) {
    modeCombo.addItem("Mono", 1);
    modeCombo.addItem("Stereo", 2);
    modeCombo.setSelectedId(output.layout == pluginrack::ChannelLayout::Mono ? 1 : 2, juce::dontSendNotification);
    modeCombo.setColour(juce::ComboBox::backgroundColourId, theme::control());
    modeCombo.setColour(juce::ComboBox::textColourId, theme::text());
    modeCombo.setColour(juce::ComboBox::arrowColourId, theme::dim());
    modeCombo.setColour(juce::ComboBox::outlineColourId, theme::border());
    modeCombo.onChange = [this] {
        const bool mono = modeCombo.getSelectedId() == 1;
        audioEngine.setOutputLayout(output.id,
            mono ? pluginrack::ChannelLayout::Mono : pluginrack::ChannelLayout::Stereo);
        meter.setStereo(!mono);
    };
    addAndMakeVisible(modeCombo);

    flipButton.setToggleState(output.flipped.get());
    flipButton.setTooltip("Flip L/R of this output");
    flipButton.setClickAction([this] {
        const bool next = !flipButton.getToggleState();
        flipButton.setToggleState(next);
        audioEngine.setOutputFlipped(output.id, next);
    });
    addAndMakeVisible(flipButton);
    }

    vstHeader.setJustificationType(juce::Justification::centredLeft);
    vstHeader.setFont(juce::Font(juce::FontOptions(10.0f, juce::Font::bold)));
    vstHeader.setColour(juce::Label::textColourId, theme::violet());
    addAndMakeVisible(vstHeader);

    gainSlider.setSliderStyle(juce::Slider::LinearVertical);
    gainSlider.setTextBoxStyle(juce::Slider::TextBoxAbove, false, 64, 20);
    gainSlider.setRange(-60.0, 12.0, 0.1);
    gainSlider.setWheelStep(3.0); // 3 dB per notch
    gainSlider.setTextValueSuffix(" dB");
    gainSlider.setDoubleClickReturnValue(true, 0.0);
    gainSlider.setValue(output.gainDb.get(), juce::dontSendNotification);
    gainSlider.onValueChange = [this] {
        audioEngine.setOutputGain(output.id, static_cast<float>(gainSlider.getValue()));
    };
    gainSlider.setColour(juce::Slider::backgroundColourId, theme::strip());
    gainSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    gainSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    gainSlider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    refreshColour();
    addAndMakeVisible(gainSlider);
    gainSlider.setName(bus ? "Bus" : "Output");

    // Buses trim their summed input before the chain, like a channel trim.
    trimSlider.setSliderStyle(juce::Slider::RotaryVerticalDrag);
    trimSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 60, 18);
    trimSlider.setRange(-12.0, 12.0, 0.1);
    trimSlider.setTextValueSuffix(" dB");
    trimSlider.setDoubleClickReturnValue(true, 0.0);
    trimSlider.setValue(output.trimDb.get(), juce::dontSendNotification);
    trimSlider.onValueChange = [this] {
        audioEngine.setBusTrim(output.id, static_cast<float>(trimSlider.getValue()));
    };
    trimSlider.setColour(juce::Slider::rotarySliderFillColourId, theme::green());
    trimSlider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::deepGreen());
    trimSlider.setColour(juce::Slider::trackColourId, theme::green());
    trimSlider.setColour(juce::Slider::backgroundColourId, theme::strip());
    trimSlider.setColour(juce::Slider::thumbColourId, theme::green());
    trimSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    trimSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    trimSlider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    trimSlider.setName("Trim");
    addAndMakeVisible(trimSlider);
    trimSlider.setVisible(bus);
    trimLabel.setJustificationType(juce::Justification::centred);
    trimLabel.setFont(juce::Font(juce::FontOptions(11.0f)));
    trimLabel.setColour(juce::Label::textColourId, theme::dim());
    addAndMakeVisible(trimLabel);
    trimLabel.setVisible(bus);

    addAndMakeVisible(meter);

    muteButton.setClickingTogglesState(true);
    muteButton.setToggleState(output.muted.get(), juce::dontSendNotification);
    muteButton.setColour(juce::TextButton::buttonColourId, theme::control());
    muteButton.setColour(juce::TextButton::buttonOnColourId, theme::red());
    muteButton.setColour(juce::TextButton::textColourOffId, theme::text());
    muteButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::red()));
    muteButton.onClick = [this] {
        audioEngine.setOutputMuted(output.id, muteButton.getToggleState());
    };
    addAndMakeVisible(muteButton);
    // Record arm for this output/bus (taken post-fader, post-chain).
    recButton.setClickingTogglesState(true);
    recButton.setToggleState(output.recordArmed.get(), juce::dontSendNotification);
    recButton.setTooltip("Arm for recording (post-fader mix).");
    recButton.setColour(juce::TextButton::buttonColourId, theme::control());
    recButton.setColour(juce::TextButton::buttonOnColourId, theme::red());
    recButton.setColour(juce::TextButton::textColourOffId, theme::text());
    recButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::red()));
    recButton.onClick = [this] {
        audioEngine.setOutputRecordArmed(output.id, recButton.getToggleState());
    };
    // Buses cannot be recorded: no Rec button on a bus strip.
    addChildComponent(recButton);
    recButton.setVisible(!bus);

    refreshInserts();
}

void MixerComponent::OutputStrip::lookAndFeelChanged() {
    if (!bus) {
        modeCombo.setColour(juce::ComboBox::backgroundColourId, theme::control());
        modeCombo.setColour(juce::ComboBox::textColourId, theme::text());
        modeCombo.setColour(juce::ComboBox::arrowColourId, theme::dim());
        modeCombo.setColour(juce::ComboBox::outlineColourId, theme::border());
    }

    vstHeader.setColour(juce::Label::textColourId, theme::violet());

    gainSlider.setColour(juce::Slider::backgroundColourId, theme::strip());
    gainSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    gainSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    gainSlider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());
    appliedHue = -1.0f;
    refreshColour();

    trimSlider.setColour(juce::Slider::rotarySliderFillColourId, theme::green());
    trimSlider.setColour(juce::Slider::rotarySliderOutlineColourId, theme::deepGreen());
    trimSlider.setColour(juce::Slider::trackColourId, theme::green());
    trimSlider.setColour(juce::Slider::backgroundColourId, theme::strip());
    trimSlider.setColour(juce::Slider::thumbColourId, theme::green());
    trimSlider.setColour(juce::Slider::textBoxTextColourId, theme::text());
    trimSlider.setColour(juce::Slider::textBoxBackgroundColourId, theme::control());
    trimSlider.setColour(juce::Slider::textBoxOutlineColourId, theme::line());

    trimLabel.setColour(juce::Label::textColourId, theme::dim());

    muteButton.setColour(juce::TextButton::buttonColourId, theme::control());
    muteButton.setColour(juce::TextButton::buttonOnColourId, theme::red());
    muteButton.setColour(juce::TextButton::textColourOffId, theme::text());
    muteButton.setColour(juce::TextButton::textColourOnId, theme::onAccent(theme::red()));

    repaint();
}

MixerComponent::OutputStrip::~OutputStrip() { closeAllEffectWindows(); }

void MixerComponent::dropStrip(std::uint32_t id, bool isChannel) {
    if (isChannel) {
        removeChannelStrip(id);
    } else {
        // Outputs and buses share one range of ids.
        removeOutputStrip(id);
        removeBusStrip(id);
    }
}

void MixerComponent::OutputStrip::closeAllEffectWindows() {
    spectrumWindow.reset(); // it switches off a tap of the strip when it goes
    closeEqWindow();
    if (dynamicsWindow != nullptr) {
        auto* doomed = dynamicsWindow;
        dynamicsWindow = nullptr;
        output.dynamicsTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (multibandWindow != nullptr) {
        auto* doomed = multibandWindow;
        multibandWindow = nullptr;
        output.multibandTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (deEsserWindow != nullptr) {
        auto* doomed = deEsserWindow;
        deEsserWindow = nullptr;
        output.deEsserTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (limiterWindow != nullptr) {
        auto* doomed = limiterWindow;
        limiterWindow = nullptr;
        output.limiterTap.setMode(AudioEngine::AnalyzerTap::kOff);
        delete doomed;
    }
    if (feedbackSuppressorWindow != nullptr) {
        auto* doomed = feedbackSuppressorWindow;
        feedbackSuppressorWindow = nullptr;
        output.feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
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

void MixerComponent::OutputStrip::openMultibandWindow() {
    if (multibandWindow != nullptr) {
        multibandWindow->toFront(true);
        return;
    }
    if (output.multibandEffects.empty()) {
        auto effects = output.multibandEffects;
        effects.push_back(pluginrack::makeDefaultMultibandEffect(1));
        audioEngine.setOutputMultiband(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::Multiband, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    multibandWindow = new MultibandWindow(
        "Multiband Compressor - " + output.name, output.multibandEffects.front(),
        [safe](const pluginrack::MultibandEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.multibandEffects;
            effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputMultiband(safe->output.id, effects);
            safe->refreshInserts();
        },
        output.multibandRtaOffsetDb, output.multibandRtaWeighting, liveRateHz);
    multibandWindow->applySpectrumOffset = [safe](float offsetDb) {
        if (safe != nullptr) safe->audioEngine.setOutputMultibandRtaOffset(safe->output.id, offsetDb);
    };
    multibandWindow->applyWeighting = [safe](int weighting) {
        if (safe != nullptr) safe->audioEngine.setOutputMultibandRtaWeighting(safe->output.id, weighting);
    };
    multibandWindow->onClose = [safe] {
        if (safe != nullptr && safe->multibandWindow != nullptr) {
            safe->output.multibandTap.setMode(AudioEngine::AnalyzerTap::kOff);
            auto* w = safe->multibandWindow;
            safe->multibandWindow = nullptr;
            delete w;
        }
    };
    multibandWindow->pullAnalyzerTap = [safe](bool post, float* l, float* r, int n) {
        if (safe != nullptr) safe->output.multibandTap.snapshotArmed(post, l, r, n);
    };
    output.multibandTap.setMode(AudioEngine::AnalyzerTap::kPost);
}

void MixerComponent::OutputStrip::openDeEsserWindow() {
    if (deEsserWindow != nullptr) {
        deEsserWindow->toFront(true);
        return;
    }
    if (output.deEsserEffects.empty()) {
        auto effects = output.deEsserEffects;
        effects.push_back(pluginrack::makeDefaultDeEsserEffect(1));
        audioEngine.setOutputDeEssers(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::DeEsser, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    deEsserWindow = new DeEsserWindow(
        "De-esser - " + output.name, output.deEsserEffects.front(),
        [safe](const pluginrack::DeEsserEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.deEsserEffects;
            effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputDeEssers(safe->output.id, effects);
            safe->refreshInserts();
        },
        output.deEsserRtaOffsetDb, output.deEsserRtaWeighting, liveRateHz);
    deEsserWindow->applySpectrumOffset = [safe](float offsetDb) {
        if (safe != nullptr) safe->audioEngine.setOutputDeEsserRtaOffset(safe->output.id, offsetDb);
    };
    deEsserWindow->applyWeighting = [safe](int weighting) {
        if (safe != nullptr) safe->audioEngine.setOutputDeEsserRtaWeighting(safe->output.id, weighting);
    };
    deEsserWindow->onClose = [safe] {
        if (safe != nullptr && safe->deEsserWindow != nullptr) {
            safe->output.deEsserTap.setMode(AudioEngine::AnalyzerTap::kOff);
            auto* w = safe->deEsserWindow;
            safe->deEsserWindow = nullptr;
            delete w;
        }
    };
    deEsserWindow->pullAnalyzerTap = [safe](bool post, float* l, float* r, int n) {
        if (safe != nullptr) safe->output.deEsserTap.snapshotArmed(post, l, r, n);
    };
    output.deEsserTap.setMode(AudioEngine::AnalyzerTap::kPost);
}

void MixerComponent::OutputStrip::openLimiterWindow() {
    if (limiterWindow != nullptr) {
        limiterWindow->toFront(true);
        return;
    }
    if (output.limiterEffects.empty()) {
        auto effects = output.limiterEffects;
        effects.push_back(pluginrack::makeDefaultLimiterEffect(1));
        audioEngine.setOutputLimiters(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::Limiter, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    limiterWindow = new LimiterWindow(
        "Limiter - " + output.name, output.limiterEffects.front(),
        [safe](const pluginrack::LimiterEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.limiterEffects;
            effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputLimiters(safe->output.id, effects);
            safe->refreshInserts();
        });
    limiterWindow->onClose = [safe] {
        if (safe != nullptr && safe->limiterWindow != nullptr) {
            safe->output.limiterTap.setMode(AudioEngine::AnalyzerTap::kOff);
            auto* w = safe->limiterWindow;
            safe->limiterWindow = nullptr;
            delete w;
        }
    };
    limiterWindow->pullAnalyzerTap = [safe](bool post, float* l, float* r, int n) {
        if (safe != nullptr) safe->output.limiterTap.snapshotArmed(post, l, r, n);
    };
    output.limiterTap.setMode(AudioEngine::AnalyzerTap::kPost);
}

void MixerComponent::OutputStrip::openFeedbackSuppressorWindow() {
    if (feedbackSuppressorWindow != nullptr) { feedbackSuppressorWindow->toFront(true); return; }
    if (output.feedbackSuppressorEffects.empty()) {
        auto effects = output.feedbackSuppressorEffects;
        effects.push_back(pluginrack::makeDefaultFeedbackSuppressorEffect(1));
        audioEngine.setOutputFeedbackSuppressors(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::FeedbackSuppressor, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    feedbackSuppressorWindow = new FeedbackSuppressorWindow("Feedback Suppressor - " + output.name,
        output.feedbackSuppressorEffects.front(),
        [safe](const pluginrack::FeedbackSuppressorEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.feedbackSuppressorEffects;
            const auto it = std::find_if(effects.begin(), effects.end(), [&effect](const auto& e) {
                return e.id == effect.id;
            });
            if (it == effects.end())
                effects.push_back(effect);
            else
                effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputFeedbackSuppressors(safe->output.id, effects);
            safe->refreshInserts();
        }, output.feedbackSuppressorRtaOffsetDb, output.feedbackSuppressorRtaWeighting,
        liveRateHz);
    feedbackSuppressorWindow->applySpectrumOffset = [safe](float offsetDb) {
        if (safe != nullptr)
            safe->audioEngine.setOutputFeedbackSuppressorRtaOffset(safe->output.id, offsetDb);
    };
    feedbackSuppressorWindow->applyWeighting = [safe](int weighting) {
        if (safe != nullptr)
            safe->audioEngine.setOutputFeedbackSuppressorRtaWeighting(safe->output.id, weighting);
    };
    feedbackSuppressorWindow->onClose = [safe] {
        if (safe != nullptr) {
            safe->output.feedbackTap.setMode(AudioEngine::AnalyzerTap::kOff);
            if (safe->feedbackSuppressorWindow != nullptr) {
                auto* w = safe->feedbackSuppressorWindow;
                safe->feedbackSuppressorWindow = nullptr;
                delete w;
            }
        }
    };
    feedbackSuppressorWindow->pullAnalyzerTap = [safe](bool postEq, float* l, float* r, int n) {
        if (safe != nullptr) safe->output.feedbackTap.snapshotArmed(postEq, l, r, n);
    };
    feedbackSuppressorWindow->pullNotches = [safe](float* f, float* d, int n) {
        return safe == nullptr ? 0
                               : safe->audioEngine.getOutputFeedbackNotches(safe->output.id, f, d, n);
    };
    output.feedbackTap.setMode(AudioEngine::AnalyzerTap::kPost);
}

void MixerComponent::OutputStrip::openSpectralDenoiserWindow() {
    if (spectralDenoiserWindow != nullptr) { spectralDenoiserWindow->toFront(true); return; }
    if (output.spectralDenoiserEffects.empty()) {
        auto effects = output.spectralDenoiserEffects;
        effects.push_back(pluginrack::makeDefaultSpectralDenoiserEffect(1));
        audioEngine.setOutputSpectralDenoisers(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::SpectralDenoiser, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    spectralDenoiserWindow = new SpectralDenoiserWindow(
        "Spectral Denoiser - " + output.name, output.spectralDenoiserEffects.front(),
        audioEngine, true, output.id,
        [safe](const pluginrack::SpectralDenoiserEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.spectralDenoiserEffects;
            const auto it = std::find_if(effects.begin(), effects.end(), [&effect](const auto& e) {
                return e.id == effect.id;
            });
            if (it == effects.end())
                effects.push_back(effect);
            else
                effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputSpectralDenoisers(safe->output.id, effects);
            safe->refreshInserts();
        });
    spectralDenoiserWindow->onClose = [safe] {
        if (safe != nullptr && safe->spectralDenoiserWindow != nullptr) {
            auto* w = safe->spectralDenoiserWindow;
            safe->spectralDenoiserWindow = nullptr;
            delete w;
        }
    };
}

void MixerComponent::OutputStrip::openGeneratorWindow() {
    if (generatorWindow != nullptr) { generatorWindow->toFront(true); return; }
    if (output.generatorEffects.empty()) {
        auto effects = output.generatorEffects;
        effects.push_back(pluginrack::makeDefaultGeneratorEffect(1));
        audioEngine.setOutputGenerators(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::Generator, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    generatorWindow = new GeneratorWindow(
        "Generator - " + output.name, output.generatorEffects.front(),
        [safe](const pluginrack::GeneratorEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.generatorEffects;
            const auto it = std::find_if(effects.begin(), effects.end(), [&effect](const auto& e) {
                return e.id == effect.id;
            });
            if (it == effects.end())
                effects.push_back(effect);
            else
                effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputGenerators(safe->output.id, effects);
            safe->refreshInserts();
        });
    generatorWindow->onClose = [safe] {
        if (safe != nullptr && safe->generatorWindow != nullptr) {
            auto* w = safe->generatorWindow;
            safe->generatorWindow = nullptr;
            delete w;
        }
    };
}

void MixerComponent::OutputStrip::openSaturationWindow() {
    if (saturationWindow != nullptr) { saturationWindow->toFront(true); return; }
    if (output.saturationEffects.empty()) {
        auto effects = output.saturationEffects;
        effects.push_back(pluginrack::makeDefaultSaturationEffect(1));
        audioEngine.setOutputSaturations(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::Saturation, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    saturationWindow = new SaturationWindow(
        "Saturation - " + output.name, output.saturationEffects.front(),
        [safe](const pluginrack::SaturationEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.saturationEffects;
            const auto it = std::find_if(effects.begin(), effects.end(), [&effect](const auto& e) {
                return e.id == effect.id;
            });
            if (it == effects.end())
                effects.push_back(effect);
            else
                effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputSaturations(safe->output.id, effects);
            safe->refreshInserts();
        });
    saturationWindow->onClose = [safe] {
        if (safe != nullptr && safe->saturationWindow != nullptr) {
            auto* w = safe->saturationWindow;
            safe->saturationWindow = nullptr;
            delete w;
        }
    };
    saturationWindow->pullLevels = [safe, id = output.saturationEffects.front().id] {
        return safe != nullptr ? effectedit::saturationLevels(safe->output, id) : pluginrack::SaturationLevels{};
    };
}

void MixerComponent::OutputStrip::openReverbWindow() {
    if (reverbWindow != nullptr) { reverbWindow->toFront(true); return; }
    if (output.reverbEffects.empty()) {
        auto effects = output.reverbEffects;
        effects.push_back(pluginrack::makeDefaultReverbEffect(1));
        audioEngine.setOutputReverbs(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::Reverb, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    reverbWindow = new ReverbWindow(
        "Reverb - " + output.name, output.reverbEffects.front(),
        [safe](const pluginrack::ReverbEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.reverbEffects;
            const auto it = std::find_if(effects.begin(), effects.end(), [&effect](const auto& e) {
                return e.id == effect.id;
            });
            if (it == effects.end())
                effects.push_back(effect);
            else
                effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputReverbs(safe->output.id, effects);
            safe->refreshInserts();
        });
    reverbWindow->onClose = [safe] {
        if (safe != nullptr && safe->reverbWindow != nullptr) {
            auto* w = safe->reverbWindow;
            safe->reverbWindow = nullptr;
            delete w;
        }
    };
}

void MixerComponent::OutputStrip::openDelayWindow() {
    if (delayWindow != nullptr) { delayWindow->toFront(true); return; }
    if (output.delayEffects.empty()) {
        auto effects = output.delayEffects;
        effects.push_back(pluginrack::makeDefaultDelayEffect(1));
        audioEngine.setOutputDelays(output.id, effects);
        audioEngine.ensureOutputChainItem(output.id, {pluginrack::ChainItemType::Delay, 1});
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    delayWindow = new DelayWindow(
        "Delay - " + output.name, output.delayEffects.front(),
        [safe](const pluginrack::DelayEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.delayEffects;
            const auto it = std::find_if(effects.begin(), effects.end(), [&effect](const auto& e) {
                return e.id == effect.id;
            });
            if (it == effects.end())
                effects.push_back(effect);
            else
                effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputDelays(safe->output.id, effects);
            safe->refreshInserts();
        });
    delayWindow->onClose = [safe] {
        if (safe != nullptr && safe->delayWindow != nullptr) {
            auto* w = safe->delayWindow;
            safe->delayWindow = nullptr;
            delete w;
        }
    };
}

void MixerComponent::OutputStrip::openDynamicsWindow(pluginrack::DynamicsEffectType type) {
    if (dynamicsWindow != nullptr) {
        dynamicsWindow->toFront(true);
        return;
    }
    juce::Component::SafePointer<OutputStrip> safe(this);
    const auto outputId = output.id;
    auto it = std::find_if(output.effects.begin(), output.effects.end(),
                           [type](const auto& effect) { return effect.type == type; });
    if (it == output.effects.end()) return;
    const auto gateIt = std::find_if(output.effects.begin(), output.effects.end(),
                                     [](const auto& effect) {
                                         return effect.type == pluginrack::DynamicsEffectType::Gate;
                                     });
    dynamicsWindow = new DynamicsWindow(
        "Dynamics - " + output.name, *it,
        [safe, outputId](const pluginrack::DynamicsEffect& effect, bool bypassChanged) {
            if (safe == nullptr) return;
            auto effects = safe->output.effects;
            effectedit::applyEdit(effects, effect, bypassChanged);
            safe->audioEngine.setOutputEffects(outputId, effects);
            safe->refreshDynamicsButtons();
        },
        gateIt != output.effects.end() ? &*gateIt : nullptr);
    dynamicsWindow->onClose = [safe] {
        if (safe != nullptr && safe->dynamicsWindow != nullptr) {
            safe->output.dynamicsTap.setMode(AudioEngine::AnalyzerTap::kOff);
            auto* window = safe->dynamicsWindow;
            safe->dynamicsWindow = nullptr;
            delete window;
        }
    };
    // Dot and GR gauge read the dynamics' input, so the window pulls the pre
    // ring; `post` is forwarded for any caller that wants the output.
    dynamicsWindow->pullAnalyzerTap = [safe](bool post, float* left, float* right, int frames) {
        if (safe != nullptr) {
            safe->output.dynamicsTap.setMode(AudioEngine::AnalyzerTap::kPre);
            safe->output.dynamicsTap.snapshot(post, left, right, frames);
        }
    };
    output.dynamicsTap.setMode(AudioEngine::AnalyzerTap::kPre);
    dynamicsWindow->setVisible(true);
}

void MixerComponent::OutputStrip::openEqWindow() {
    if (eqWindow != nullptr) {
        eqWindow->toFront(true);
        return;
    }
    const std::uint32_t outputId = output.id;
    juce::Component::SafePointer<OutputStrip> safe(this);
    // Live device rate for the curve's magnitude maths (see ChannelStrip).
    const double liveRateHz = audioEngine.getLatencyReport().sampleRate;
    // Outputs are addressed by id, like channels, so a reordered output list
    // can never retarget an edit that arrives after the window opened.
    auto* window = new EQWindow(
        "EQ - " + output.name, output.eqBands,
        [safe, outputId](const std::vector<pluginrack::EqBand>& bands) {
            if (safe == nullptr) return;
            safe->engageEq();
            safe->audioEngine.setOutputEq(outputId, bands);
        },
        liveRateHz, false, output.eqRtaOffsetDb, output.eqRtaWeighting);
    window->applySpectrumOffset = [safe, outputId](float offsetDb) {
        if (safe == nullptr) return;
        safe->audioEngine.setOutputEqRtaOffset(outputId, offsetDb);
    };
    window->applyWeighting = [safe, outputId](int weighting) {
        if (safe == nullptr) return;
        safe->audioEngine.setOutputEqRtaWeighting(outputId, weighting);
    };
    // Analyzer wiring: the EQ reads its own post-EQ tap (eqTap), so its
    // RTA shows what leaves the EQ — a later plugin can't tint it.
    window->pullAnalyzerTap = [safe](bool postEq, float* destL, float* destR) {
        if (safe == nullptr) return;
        safe->output.eqTap.snapshot(postEq, destL, destR,
                                    EQWindow::kAnalyzerFftSize);
    };
    window->setAnalyzerTapMode = [safe](int mode) {
        if (safe == nullptr) return;
        safe->output.eqTap.setMode(static_cast<std::uint32_t>(mode));
    };
    // Same ordering fix as ChannelStrip: start Post-EQ analysis after the
    // tap callbacks are wired, otherwise the mode call addresses no one.
    window->setAnalyzerMode(EQWindow::kAnalyzerPost);
    // Delay knob, same contract as the channel strip's: seed from the strip
    // and persist through the engine, engaging the EQ on edit.
    window->setDelayMs(output.eqDelayMs);
    window->applyDelayMs = [safe, outputId](float delayMs) {
        if (safe == nullptr) return;
        safe->engageEq();
        safe->audioEngine.setOutputEqDelay(outputId, delayMs);
    };
    // Phase flip, same contract as the channel strip.
    window->setPhaseFlip(output.eqPhaseFlip.get());
    window->applyPhaseFlip = [safe, outputId](bool flipped) {
        if (safe == nullptr) return;
        safe->engageEq();
        safe->audioEngine.setOutputEqPhaseFlip(outputId, flipped);
    };
    // Whole-EQ enable: seed from the strip's bypass flag and persist clicks
    // through the engine; the strip's EQ card follows immediately.
    window->setEqEnabled(!output.eqBypassed.get());
    window->applyEnabled = [safe, outputId](bool enabled) {
        if (safe == nullptr) return;
        safe->audioEngine.setOutputEqBypassed(outputId, !enabled);
        safe->refreshInserts();
    };
    eqWindow = window;
    window->onCloseRequest = [safe] {
        if (safe == nullptr) return;
        safe->closeEqWindow();
    };
}

void MixerComponent::OutputStrip::engageEq() {
    if (!output.eqBypassed.get()) return;
    audioEngine.setOutputEqBypassed(output.id, false);
    refreshInserts(); // the B button of its row
}

void MixerComponent::OutputStrip::closeEqWindow() {
    if (eqWindow == nullptr) return;
    auto* doomed = eqWindow;
    eqWindow = nullptr;
    delete doomed;
}



void MixerComponent::OutputStrip::refreshDynamicsButtons() {
    // No standalone buttons left: still syncs an open Dynamics window.
    if (dynamicsWindow == nullptr) return;
    const auto type = dynamicsWindow->getType();
    const auto found = std::find_if(output.effects.begin(), output.effects.end(),
                                    [type](const auto& effect) { return effect.type == type; });
    if (found == output.effects.end()) return;
    dynamicsWindow->setBypassed(found->bypassed);
    if (type == pluginrack::DynamicsEffectType::Compressor) {
        const auto gateIt = std::find_if(
            output.effects.begin(), output.effects.end(), [](const auto& effect) {
                return effect.type == pluginrack::DynamicsEffectType::Gate;
            });
        if (gateIt != output.effects.end()) dynamicsWindow->setGate(*gateIt);
    }
}

void MixerComponent::OutputStrip::resized() {
    auto area = getLocalBounds().reduced(4);

    // Same rows and heights as the input strip: cross and flip on the short
    // action row, name + device under it, then the mode field.
    auto actionsRow = area.removeFromTop(theme::metrics::kActionH);
    // The grip takes its lane before any action does: a button that eats the
    // row would leave it zero-wide and make the strip impossible to drag.
    dragHandleBounds = dragHandleVisible
                           ? actionsRow.removeFromLeft(theme::metrics::kActionH)
                           : juce::Rectangle<int>();
    removeOutputButton.setBounds(actionsRow.removeFromRight(theme::metrics::kCloseW));
    actionsRow.removeFromRight(2);
    if (!bus) flipButton.setBounds(actionsRow.removeFromRight(theme::metrics::kActionW));
    spectrumButton.setBounds(actionsRow.removeFromRight(theme::metrics::kActionW));
    area.removeFromTop(2);
    deviceControl.setBounds(area.removeFromTop(theme::metrics::kDeviceH));
    area.removeFromTop(4);

    if (!bus) {
        modeCombo.setBounds(area.removeFromTop(theme::metrics::kFieldH));
        area.removeFromTop(4);
    } else {
        auto trimCell = area.removeFromTop(70);
        trimLabel.setBounds(trimCell.removeFromTop(14));
        trimSlider.setBounds(trimCell);
        area.removeFromTop(4);
    }

    // Display block: unified chain (3 built-in + the live inserts).
    // Rows give height back before they squeeze the fader off the strip.
    vstHeader.setBounds(area.removeFromTop(14));
    const int reservedBelow = 22 + 4 + 110;
    const int rowCount = juce::jmax(1, slots.size());
    const int chainSpace = juce::jmax(0, area.getHeight() - 8 - reservedBelow);
    const int slotH = juce::jlimit(14, 20, (chainSpace - 2 * rowCount) / rowCount);
    for (int i = 0; i < (int)slots.size(); ++i) {
        slots[i]->setBounds(area.removeFromTop(slotH));
        area.removeFromTop(2);
    }
    area.removeFromTop(4);
    area.removeFromTop(4);

    // mute at very bottom, matching the input strip's mute/solo height
    auto muteRow = area.removeFromBottom(theme::metrics::kRowH);
    {
        if (bus) {
            muteButton.setBounds(muteRow);
        } else {
            const int halfW = (muteRow.getWidth() - theme::ui::kSpace1) / 2;
            muteButton.setBounds(muteRow.removeFromLeft(halfW));
            muteRow.removeFromLeft(theme::ui::kSpace1);
            recButton.setBounds(muteRow);
        }
    }

    // fader + meter (shorter, ~half of input height) above mute. The meter
    // lines its bars up with the fader's travel itself and keeps the readouts
    // in the strip above the travel, so it takes the fader's full height.
    area.removeFromBottom(4);
    auto meterColumn = area.removeFromRight(LevelMeter::kPreferredWidth);
    area.removeFromRight(4);
    gainSlider.setBounds(area);
    meter.setBounds(meterColumn);
}

void MixerComponent::OutputStrip::paint(juce::Graphics& g) {
    theme::drawStripFace(g, getLocalBounds());
    // Identity colour: bottom accent bar in the strip's own hue.
    theme::drawStripAccent(g, getLocalBounds(), output.colourHue);
    if (meter.isClipping()) theme::drawStripEmber(g, getLocalBounds());
    paintDragHandle(g);
    if (chainDropTarget >= 0) {
        g.setColour(theme::cyan());
        g.fillRoundedRectangle(4.0f, static_cast<float>(chainBoundaryY(chainDropTarget)),
                               static_cast<float>(juce::jmax(0, getWidth() - 8)), 2.0f, 1.0f);
    }
}

void MixerComponent::OutputStrip::setDragHandleVisible(bool visible) {
    if (dragHandleVisible == visible) return;
    dragHandleVisible = visible;
    draggingHandle = false;
    resized();
    repaint();
}

void MixerComponent::OutputStrip::paintDragHandle(juce::Graphics& g) const {
    if (!dragHandleVisible || dragHandleBounds.isEmpty()) return;
    g.setColour(draggingHandle ? theme::cyan() : theme::quietText(0.65f));
    const auto centre = dragHandleBounds.toFloat().getCentre();
    // Two columns of three dots: the same 6-dot grip the input strips carry.
    for (int row = -1; row <= 1; ++row) {
        for (int column = 0; column <= 1; ++column) {
            g.fillEllipse(centre.x - 2.5f + static_cast<float>(column) * 4.0f,
                          centre.y - 3.0f + static_cast<float>(row) * 3.0f, 2.0f, 2.0f);
        }
    }
}

void MixerComponent::OutputStrip::mouseDrag(const juce::MouseEvent& e) {
    if (!draggingHandle) return;
    if (onDragHandleMoved) onDragHandleMoved(e.getScreenPosition());
}

void MixerComponent::OutputStrip::mouseUp(const juce::MouseEvent&) {
    if (!draggingHandle) return;
    draggingHandle = false;
    repaint();
    if (onDragHandleFinished) onDragHandleFinished();
}

void MixerComponent::OutputStrip::mouseMove(const juce::MouseEvent& e) {
    setMouseCursor(dragHandleVisible && dragHandleBounds.contains(e.getPosition())
                       ? juce::MouseCursor::DraggingHandCursor
                       : juce::MouseCursor::NormalCursor);
}

void MixerComponent::OutputStrip::refreshColour() {
    if (output.colourHue == appliedHue) return;
    appliedHue = output.colourHue;
    const auto accent = theme::stripColour(appliedHue);
    gainSlider.setColour(juce::Slider::trackColourId, accent);
    gainSlider.setColour(juce::Slider::thumbColourId, accent);
    // The bottom accent bar paints from the live hue, so it needs the repaint.
    repaint();
}

void MixerComponent::OutputStrip::refresh() {
    refreshColour();
    gainSlider.setValue(output.gainDb.get(), juce::dontSendNotification);
    trimSlider.setValue(output.trimDb.get(), juce::dontSendNotification);
    muteButton.setToggleState(output.muted.get(), juce::dontSendNotification);
    deviceControl.setTitle(output.name);
    if (bus) return;
    // Locked snapshot: the device opener writes these strings off-thread.
    const auto deviceState = audioEngine.getOutputDeviceState(output.id);
    deviceControl.setDeviceName(deviceState.deviceName);
    deviceControl.setBackendType(deviceState.deviceType);
    deviceControl.setError(deviceState.error);
    deviceControl.setClock(audioEngine.isClockOutput(output.id));
    const bool mono = output.layout == pluginrack::ChannelLayout::Mono;
    modeCombo.setSelectedId(mono ? 1 : 2, juce::dontSendNotification);
    meter.setStereo(!mono);
    flipButton.setToggleState(output.flipped.get());
}

void MixerComponent::OutputStrip::refreshControlValues() {
    const auto held = [](juce::Slider& s) {
        if (s.isMouseButtonDown()) return true;
        const auto* focused = juce::Component::getCurrentlyFocusedComponent();
        if (dynamic_cast<const juce::TextEditor*>(focused) == nullptr) return false;
        for (const auto* c = focused; c != nullptr; c = c->getParentComponent())
            if (c == &s) return true;
        return false;
    };
    const auto follow = [&held](juce::Slider& s, double engineValue) {
        if (!held(s)) s.setValue(engineValue, juce::dontSendNotification);
    };
    follow(gainSlider, output.gainDb.get());
    follow(trimSlider, output.trimDb.get());
    muteButton.setToggleState(output.muted.get(), juce::dontSendNotification);
    recButton.setToggleState(output.recordArmed.get(), juce::dontSendNotification);
    recButton.setButtonText(!bus && audioEngine.isInRunningTake(pluginrack::RecordSourceKind::Output, output.id)
                                ? juce::String::fromUTF8("\xe2\x97\x8f Rec") : "Rec");
    effectedit::followStrip(output, eqWindow, dynamicsWindow, multibandWindow, deEsserWindow, limiterWindow,
                            feedbackSuppressorWindow, spectralDenoiserWindow, generatorWindow, saturationWindow,
                            reverbWindow, delayWindow);
}

void MixerComponent::OutputStrip::refreshInserts() {
    // The compressor and the gate share the Dynamics card, so rows are not a
    // one-to-one map of the chain any more.
    const auto rows = pluginrack::buildChainRows(output.chain, output.effects);
    chainRowCount = static_cast<int>(rows.size());
    const bool canAddVst =
        static_cast<int>(output.inserts.size()) < kChainVstSlots;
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

    const auto compressor = std::find_if(output.effects.begin(), output.effects.end(),
                                         [](const auto& effect) {
                                             return effect.type
                                                    == pluginrack::DynamicsEffectType::Compressor;
                                         });
    const auto gate = std::find_if(output.effects.begin(), output.effects.end(),
                                   [](const auto& effect) {
                                       return effect.type == pluginrack::DynamicsEffectType::Gate;
                                   });
    for (int r = 0; r < chainRowCount; ++r) {
        const auto& indices = rows[static_cast<std::size_t>(r)];
        const auto item = output.chain[static_cast<std::size_t>(indices.front())];
        if (indices.size() > 1) {
            // Compressor + gate: one switch each, and a click on the row opens
            // the panel that carries both.
            const int compIndex =
                pluginrack::compressorIndexInRow(output.chain, output.effects, indices);
            const int gateIndex = indices.front() == compIndex ? indices.back() : indices.front();
            const auto compItem = output.chain[static_cast<std::size_t>(compIndex)];
            const auto gateItem = output.chain[static_cast<std::size_t>(gateIndex)];
            slots[r]->setBuiltInPair(
                "Dynamics", compItem,
                CardSwitch{ compItem, compressor != output.effects.end() && compressor->bypassed,
                            "C", "Compressor: click to bypass, right-click to open the panel" },
                CardSwitch{ gateItem, gate != output.effects.end() && gate->bypassed, "G",
                            "Gate: click to bypass, right-click to open the panel" });
            continue;
        }
        if (item.type == pluginrack::ChainItemType::Insert) {
            auto it = std::find_if(output.inserts.begin(), output.inserts.end(),
                                   [id = item.id](const auto& insert) { return insert->id == id; });
            slots[r]->setInsert(it == output.inserts.end() ? nullptr : it->get());
        } else if (item.type == pluginrack::ChainItemType::Eq) {
            slots[r]->setBuiltIn(item, "EQ", output.eqBypassed.get());
        } else if (item.type == pluginrack::ChainItemType::Multiband ||
                   item.type == pluginrack::ChainItemType::DeEsser ||
                   item.type == pluginrack::ChainItemType::Limiter ||
                   item.type == pluginrack::ChainItemType::FeedbackSuppressor ||
                   item.type == pluginrack::ChainItemType::SpectralDenoiser ||
                   item.type == pluginrack::ChainItemType::Generator ||
                   item.type == pluginrack::ChainItemType::Delay ||
                   item.type == pluginrack::ChainItemType::Reverb ||
                   item.type == pluginrack::ChainItemType::Saturation) {
            const juce::String name = item.type == pluginrack::ChainItemType::Multiband ? "Multiband Comp" : item.type == pluginrack::ChainItemType::DeEsser ? "De-esser" : item.type == pluginrack::ChainItemType::Limiter ? "Limiter" : item.type == pluginrack::ChainItemType::SpectralDenoiser ? "Spectral Denoiser" : item.type == pluginrack::ChainItemType::Generator ? "Generator" : item.type == pluginrack::ChainItemType::Saturation ? "Saturation" : item.type == pluginrack::ChainItemType::Reverb ? "Reverb" : item.type == pluginrack::ChainItemType::Delay ? "Delay" : "Feedback Suppressor";
            bool bp = false;
            if (item.type == pluginrack::ChainItemType::Multiband) for (auto& e : output.multibandEffects) if (e.id==item.id) bp=e.bypassed;
            if (item.type == pluginrack::ChainItemType::DeEsser) for (auto& e : output.deEsserEffects) if (e.id==item.id) bp=e.bypassed;
            if (item.type == pluginrack::ChainItemType::Limiter) for (auto& e : output.limiterEffects) if (e.id==item.id) bp=e.bypassed;
            if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) for (auto& e : output.feedbackSuppressorEffects) if (e.id==item.id) bp=e.bypassed;
            if (item.type == pluginrack::ChainItemType::SpectralDenoiser) for (auto& e : output.spectralDenoiserEffects) if (e.id==item.id) bp=e.bypassed;
            if (item.type == pluginrack::ChainItemType::Generator) for (auto& e : output.generatorEffects) if (e.id==item.id) bp=e.bypassed;
            if (item.type == pluginrack::ChainItemType::Saturation) for (auto& e : output.saturationEffects) if (e.id==item.id) bp=e.bypassed;
            if (item.type == pluginrack::ChainItemType::Reverb) for (auto& e : output.reverbEffects) if (e.id==item.id) bp=e.bypassed;
            if (item.type == pluginrack::ChainItemType::Delay) for (auto& e : output.delayEffects) if (e.id==item.id) bp=e.bypassed;
            slots[r]->setBuiltIn(item, name, bp);
        } else {
            const auto it = std::find_if(output.effects.begin(), output.effects.end(),
                                         [id = item.id](const auto& effect) { return effect.id == id; });
            const bool isCompressor = it != output.effects.end()
                                          ? it->type == pluginrack::DynamicsEffectType::Compressor
                                          : item.id == 1;
            slots[r]->setBuiltIn(item, isCompressor ? "Compressor" : "Gate",
                                 it != output.effects.end() && it->bypassed);
        }
    }
    repaint();
}

void MixerComponent::OutputStrip::mouseDown(const juce::MouseEvent& e) {
    if (onSelected) onSelected();
    if (dragHandleVisible && e.mods.isLeftButtonDown()
        && dragHandleBounds.contains(e.getPosition())) {
        draggingHandle = true;
        repaint();
        if (onDragHandleStarted) onDragHandleStarted();
    }
}

void MixerComponent::OutputStrip::mouseDoubleClick(const juce::MouseEvent&) {
    if (onDoubleClicked) onDoubleClicked();
}

bool MixerComponent::OutputStrip::insertDoubleClicked(AudioEngine::InsertSlot* insert) {
    if (insert == nullptr || !onInsertEditorRequested) return false;
    onInsertEditorRequested(insert->id);
    return true;
}

juce::String MixerComponent::OutputStrip::insertPlugin(const juce::File& file, int pluginUniqueId) {
    // The load is asynchronous; the strip refreshes when it finishes.
    const auto outputId = output.id;
    juce::Component::SafePointer<MixerComponent::OutputStrip> safe(this);
    audioEngine.addOutputPluginAsync(outputId, file, pluginUniqueId, [safe](juce::String error) {
        if (safe == nullptr) return;
        safe->refreshAfterInsertChange();
        if (error.isNotEmpty()) {
            juce::AlertWindow::showMessageBoxAsync(
                juce::MessageBoxIconType::WarningIcon, "PluginRack", error);
        }
    });
    return {};
}

void MixerComponent::OutputStrip::erasePlugin(std::uint32_t insertId) {
    // The rack may have docked an editor owned by this insert: release it
    // while the processor is still alive. Release-only on purpose (see
    // InsertHost.h): a rebuild here would re-dock the doomed insert.
    if (auto release = pluginRemovingHook()) release();
    audioEngine.removeOutputPlugin(output.id, insertId);
}

void MixerComponent::OutputStrip::setPluginBypass(std::uint32_t insertId, bool bypassed) {
    audioEngine.setOutputPluginBypassed(output.id, insertId, bypassed);
}

void MixerComponent::OutputStrip::reloadPlugin(std::uint32_t insertId) {
    audioEngine.reloadInsert(output.id, insertId);
    refreshAfterInsertChange();
}

void MixerComponent::OutputStrip::reorderChainItem(pluginrack::ChainItem item, int targetIndex) {
    // A card moves as one: collect every chain entry it covers.
    const auto rows = pluginrack::buildChainRows(output.chain, output.effects);
    std::vector<pluginrack::ChainItem> cardItems{ item };
    for (const auto& row : rows) {
        const bool holdsItem = std::any_of(row.begin(), row.end(), [this, &item](int index) {
            return output.chain[static_cast<std::size_t>(index)] == item;
        });
        if (!holdsItem) continue;
        if (row.size() > 1) {
            cardItems.clear();
            for (const int index : row)
                cardItems.push_back(output.chain[static_cast<std::size_t>(index)]);
        }
        break;
    }
    // Plan the card against a simulated chain: the engine erases each item
    // before inserting it, so a drop below the card lands where the marker
    // showed instead of one row past it.
    const auto moves =
        pluginrack::planChainCardMoves(output.chain, rows, targetIndex, cardItems);
    for (const auto& move : moves)
        audioEngine.moveOutputChainItem(output.id, move.item, move.targetIndex);
    juce::Component::SafePointer<OutputStrip> safe(this);
    juce::MessageManager::callAsync([safe] {
        if (safe == nullptr) return;
        // Copy the callback: a host that only wires the structural rebuild
        // destroys this strip from inside it.
        auto callback = safe->onInsertsChanged;
        safe->chainDropTarget = -1;
        safe->refreshInserts();
        if (callback) callback();
    });
}

int MixerComponent::OutputStrip::chainBoundaryY(int targetIndex) const {
    if (chainRowCount <= 0) return vstHeader.getBottom() + 1;
    const int target = juce::jlimit(0, chainRowCount, targetIndex);
    if (target < chainRowCount) return juce::jmax(0, slots[target]->getY() - 2);
    return slots[chainRowCount - 1]->getBottom();
}

int MixerComponent::OutputStrip::chainDropIndexAt(juce::Point<int> parentPoint) {
    int index = 0;
    for (int i = 0; i < chainRowCount; ++i)
        if (parentPoint.y > slots[i]->getBounds().getCentreY()) index = i + 1;
    return index;
}

void MixerComponent::OutputStrip::previewChainItem(int targetIndex) {
    chainDropTarget = juce::jlimit(0, chainRowCount, targetIndex);
    repaint();
}

void MixerComponent::OutputStrip::clearChainPreview() {
    chainDropTarget = -1;
    repaint();
}

void MixerComponent::OutputStrip::setBuiltInBypass(pluginrack::ChainItem item, bool bypassed) {
    if (item.type == pluginrack::ChainItemType::Eq) {
        audioEngine.setOutputEqBypassed(output.id, bypassed);
        // The card is the panel's other bypass switch, so the panel follows it.
        if (eqWindow != nullptr) eqWindow->setEqEnabled(!bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Multiband) {
        auto effects = output.multibandEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputMultiband(output.id, effects);
        if (multibandWindow != nullptr) multibandWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::DeEsser) {
        auto effects = output.deEsserEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputDeEssers(output.id, effects);
        if (deEsserWindow != nullptr) deEsserWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Limiter) {
        auto effects = output.limiterEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputLimiters(output.id, effects);
        if (limiterWindow != nullptr) limiterWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::FeedbackSuppressor) {
        auto effects = output.feedbackSuppressorEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputFeedbackSuppressors(output.id, effects);
        if (feedbackSuppressorWindow != nullptr) feedbackSuppressorWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
        auto effects = output.spectralDenoiserEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputSpectralDenoisers(output.id, effects);
        if (spectralDenoiserWindow != nullptr) spectralDenoiserWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Generator) {
        auto effects = output.generatorEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputGenerators(output.id, effects);
        if (generatorWindow != nullptr) generatorWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Saturation) {
        auto effects = output.saturationEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputSaturations(output.id, effects);
        if (saturationWindow != nullptr) saturationWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Reverb) {
        auto effects = output.reverbEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputReverbs(output.id, effects);
        if (reverbWindow != nullptr) reverbWindow->setBypassed(bypassed);
        return;
    }
    if (item.type == pluginrack::ChainItemType::Delay) {
        auto effects = output.delayEffects;
        effectedit::setBypass(effects, item.id, bypassed);
        audioEngine.setOutputDelays(output.id, effects);
        if (delayWindow != nullptr) delayWindow->setBypassed(bypassed);
        return;
    }
    auto effects = output.effects;
    effectedit::setBypass(effects, item.id, bypassed);
    audioEngine.setOutputEffects(output.id, effects);
    // Keep an open dynamics panel's gate row in step with the chain row.
    refreshDynamicsButtons();
}

void MixerComponent::OutputStrip::activateBuiltIn(pluginrack::ChainItem item) {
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

void MixerComponent::OutputStrip::insertBuiltIn(pluginrack::ChainItem item, int chainIndex) {
    audioEngine.ensureOutputChainItem(output.id, item);
    if (item.type == pluginrack::ChainItemType::Multiband && std::none_of(output.multibandEffects.begin(), output.multibandEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.multibandEffects; effects.push_back(pluginrack::makeDefaultMultibandEffect(item.id)); audioEngine.setOutputMultiband(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::DeEsser && std::none_of(output.deEsserEffects.begin(), output.deEsserEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.deEsserEffects; effects.push_back(pluginrack::makeDefaultDeEsserEffect(item.id)); audioEngine.setOutputDeEssers(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::Limiter && std::none_of(output.limiterEffects.begin(), output.limiterEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.limiterEffects; effects.push_back(pluginrack::makeDefaultLimiterEffect(item.id)); audioEngine.setOutputLimiters(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::FeedbackSuppressor && std::none_of(output.feedbackSuppressorEffects.begin(), output.feedbackSuppressorEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.feedbackSuppressorEffects; effects.push_back(pluginrack::makeDefaultFeedbackSuppressorEffect(item.id)); audioEngine.setOutputFeedbackSuppressors(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::SpectralDenoiser && std::none_of(output.spectralDenoiserEffects.begin(), output.spectralDenoiserEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.spectralDenoiserEffects; effects.push_back(pluginrack::makeDefaultSpectralDenoiserEffect(item.id)); audioEngine.setOutputSpectralDenoisers(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::Generator && std::none_of(output.generatorEffects.begin(), output.generatorEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.generatorEffects; effects.push_back(pluginrack::makeDefaultGeneratorEffect(item.id)); audioEngine.setOutputGenerators(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::Saturation && std::none_of(output.saturationEffects.begin(), output.saturationEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.saturationEffects; effects.push_back(pluginrack::makeDefaultSaturationEffect(item.id)); audioEngine.setOutputSaturations(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::Reverb && std::none_of(output.reverbEffects.begin(), output.reverbEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.reverbEffects; effects.push_back(pluginrack::makeDefaultReverbEffect(item.id)); audioEngine.setOutputReverbs(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::Delay && std::none_of(output.delayEffects.begin(), output.delayEffects.end(), [&item](const auto& e){return e.id==item.id;})) { auto effects = output.delayEffects; effects.push_back(pluginrack::makeDefaultDelayEffect(item.id)); audioEngine.setOutputDelays(output.id, effects); }
    if (item.type == pluginrack::ChainItemType::Dynamics) {
        for (const auto& effect : output.effects)
            if (effect.id != item.id)
                audioEngine.ensureOutputChainItem(output.id,
                                                  {pluginrack::ChainItemType::Dynamics, effect.id});
    }
    const auto rows = pluginrack::buildChainRows(output.chain, output.effects);
    std::vector<pluginrack::ChainItem> cardItems{ item };
    for (const auto& row : rows) {
        const bool holdsItem = std::any_of(row.begin(), row.end(), [this, &item](int index) {
            return output.chain[static_cast<std::size_t>(index)] == item;
        });
        if (!holdsItem) continue;
        if (row.size() > 1) {
            cardItems.clear();
            for (const int index : row)
                cardItems.push_back(output.chain[static_cast<std::size_t>(index)]);
        }
        break;
    }
    const auto moves =
        pluginrack::planChainCardMoves(output.chain, rows, chainIndex, cardItems);
    for (const auto& move : moves)
        audioEngine.moveOutputChainItem(output.id, move.item, move.targetIndex);
    setBuiltInBypass(item, false);
    refreshAfterInsertChange();
}

void MixerComponent::OutputStrip::eraseBuiltIn(pluginrack::ChainItem item) {
    std::vector<pluginrack::ChainItem> cardItems{ item };
    if (item.type == pluginrack::ChainItemType::Dynamics) {
        const auto rows = pluginrack::buildChainRows(output.chain, output.effects);
        for (const auto& row : rows) {
            const bool holdsItem =
                std::any_of(row.begin(), row.end(), [this, &item](int index) {
                    return output.chain[static_cast<std::size_t>(index)] == item;
                });
            if (!holdsItem || row.size() <= 1) continue;
            cardItems.clear();
            for (const int index : row)
                cardItems.push_back(output.chain[static_cast<std::size_t>(index)]);
            break;
        }
    }
    for (const auto& entry : cardItems)
        audioEngine.removeOutputChainItem(output.id, entry);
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

void MixerComponent::OutputStrip::refreshAfterInsertChange() {
    refreshInserts();
    // The board no longer recreates the strip after a chain edit, so lay the
    // new/removed slot rows out here instead of relying on the rebuild.
    resized();
    juce::Component::SafePointer<MixerComponent::OutputStrip> safe(this);
    juce::MessageManager::callAsync([safe] {
        if (safe == nullptr) return;
        // This strip is up to date; the host refreshes the mirrored views
        // without rebuilding the board, so open effect windows survive.
        auto callback = safe->onInsertsChanged;
        if (callback) callback();
    });
}

MixerComponent::MixerComponent(AudioEngine& engine)
    : audioEngine(engine) {
    addChannelButton.onClick = [this] {
        const auto id = audioEngine.addChannel();
        if (id == 0) return;
        appendChannelStrip(id);
        notifyStripStructureChanged();
    };
    addChannelButton.setColour(juce::TextButton::buttonColourId, theme::control());
    addChannelButton.setColour(juce::TextButton::textColourOffId, theme::text());
    addAndMakeVisible(addChannelButton);

    addOutputButton.onClick = [this] {
        const auto id = audioEngine.addOutput();
        if (id == 0) return;
        appendOutputStrip(id);
        notifyStripStructureChanged();
    };
    theme::ui::styleButton(addOutputButton);
    addAndMakeVisible(addOutputButton);

    addBusButton.onClick = [this] {
        const auto id = audioEngine.addBus({});
        if (id == 0) return;
        appendBusStrip(id);
        notifyStripStructureChanged();
    };
    theme::ui::styleButton(addBusButton);
    addAndMakeVisible(addBusButton);

    channelViewport.setViewedComponent(&stripContent, false);
    channelViewport.setScrollBarsShown(false, true);
    addAndMakeVisible(channelViewport);

    masterHeader.setText("OUTPUTS", juce::dontSendNotification);
    masterHeader.setJustificationType(juce::Justification::centredLeft);
    masterHeader.setFont(theme::ui::sectionFont());
    masterHeader.setColour(juce::Label::textColourId, theme::quietText(0.8f));
    masterPanel.addAndMakeVisible(masterHeader);

    inputHeader.setJustificationType(juce::Justification::centredLeft);
    inputHeader.setFont(theme::ui::sectionFont());
    inputHeader.setColour(juce::Label::textColourId, theme::quietText(0.8f));
    addAndMakeVisible(inputHeader);

    masterViewport.setViewedComponent(&masterContent, false);
    masterViewport.setScrollBarsShown(false, true);
    masterPanel.addAndMakeVisible(masterViewport);
    addAndMakeVisible(masterPanel);

    busHeader.setJustificationType(juce::Justification::centredLeft);
    busHeader.setFont(theme::ui::sectionFont());
    busHeader.setColour(juce::Label::textColourId, theme::quietText(0.8f));
    busPanel.addAndMakeVisible(busHeader);
    busViewport.setViewedComponent(&busContent, false);
    busViewport.setScrollBarsShown(false, true);
    busPanel.addAndMakeVisible(busViewport);
    addAndMakeVisible(busPanel);
    addAndMakeVisible(warningBar);
    warningBar.setVisible(false);

    rebuild();
}

void MixerComponent::lookAndFeelChanged() {
    addChannelButton.setColour(juce::TextButton::buttonColourId, theme::control());
    addChannelButton.setColour(juce::TextButton::textColourOffId, theme::text());
    theme::ui::styleButton(addOutputButton);
    theme::ui::styleButton(addBusButton);
    masterHeader.setColour(juce::Label::textColourId, theme::quietText(0.8f));
    inputHeader.setColour(juce::Label::textColourId, theme::quietText(0.8f));
    busHeader.setColour(juce::Label::textColourId, theme::quietText(0.8f));
    warningBar.repaint();
    repaint();
}

void MixerComponent::resized() {
    const bool showInputs = sections_ != Sections::OutputsOnly && sections_ != Sections::BusesOnly;
    const bool showOutputs = sections_ != Sections::InputsOnly && sections_ != Sections::BusesOnly;
    // The dedicated Buses page is where a first bus is created; the mixer's
    // Both mode only gives the lane room once at least one bus exists.
    const bool busPage = sections_ == Sections::BusesOnly;
    const bool showBusButton = sections_ == Sections::Both || busPage;
    const bool showBuses = busPage || (sections_ == Sections::Both && !audioEngine.getBuses().empty());

    addChannelButton.setVisible(showInputs);
    addOutputButton.setVisible(showOutputs);
    addBusButton.setVisible(showBusButton);
    inputHeader.setVisible(showInputs);
    masterHeader.setVisible(showOutputs);
    busHeader.setVisible(showBuses);
    channelViewport.setVisible(showInputs);
    masterPanel.setVisible(showOutputs);
    busPanel.setVisible(showBuses);

    auto area = getLocalBounds().reduced(4);
    auto toolbar = area.removeFromTop(28);
    if (showInputs) {
        addChannelButton.setBounds(toolbar.removeFromLeft(60));
        toolbar.removeFromLeft(4);
    }
    if (showBusButton) {
        addBusButton.setBounds(toolbar.removeFromLeft(60));
        toolbar.removeFromLeft(4);
    }
    if (showOutputs) addOutputButton.setBounds(toolbar.removeFromLeft(60));
    area.removeFromTop(4);
    if (warningBar.isVisible()) {
        warningBar.setBounds(area.removeFromTop(warningBar.preferredHeight()));
        area.removeFromTop(4);
    }

    if (showInputs && showOutputs) {
        const int panelW = 3 * theme::ui::kStripStep + 24;
        const int masterW = juce::jlimit(0, area.getWidth(), panelW);
        masterPanel.setBounds(area.removeFromRight(juce::jmax(0, masterW)));
        area.removeFromRight(6);
        if (showBuses) {
            const int busW = juce::jlimit(0, area.getWidth(), panelW);
            busPanel.setBounds(area.removeFromRight(juce::jmax(0, busW)));
            area.removeFromRight(6);
        }
        inputHeader.setBounds(area.removeFromTop(theme::ui::kSectionH));
        channelViewport.setBounds(area);
        layoutChannelStrips(area);
        layoutOutputStrips(masterPanel.getLocalBounds());
        if (showBuses) layoutBusStrips(busPanel.getLocalBounds());
    } else if (showInputs) {
        inputHeader.setBounds(area.removeFromTop(theme::ui::kSectionH));
        channelViewport.setBounds(area);
        layoutChannelStrips(area);
    } else if (showOutputs) {
        masterPanel.setBounds(area);
        layoutOutputStrips(masterPanel.getLocalBounds());
    } else {
        busPanel.setBounds(area);
        layoutBusStrips(busPanel.getLocalBounds());
    }
}

void MixerComponent::layoutChannelStrips(juce::Rectangle<int> viewportBounds) {
    const int contentW = juce::jmax(viewportBounds.getWidth(),
                                    (int)strips.size() * theme::ui::kStripStep + 8);
    int stripH = viewportBounds.getHeight();
    if (contentW > channelViewport.getWidth()) {
        stripH = juce::jmax(0, stripH - channelViewport.getScrollBarThickness());
    }
    stripContent.setSize(juce::jmax(0, contentW), juce::jmax(0, stripH));
    for (int i = 0; i < (int)strips.size(); ++i) {
        strips[i]->setBounds(i * theme::ui::kStripStep + theme::ui::kStripInset, 0,
                             theme::ui::kStripW, stripH);
    }
}

void MixerComponent::layoutOutputStrips(juce::Rectangle<int> panelBounds) {
    masterHeader.setBounds(panelBounds.removeFromTop(theme::ui::kSectionH));
    masterViewport.setBounds(panelBounds);
    // Same width as the input strips: both sides read as one console.
    const int contentW = (int)outputStrips.size() * theme::ui::kStripStep + 8;
    int masterH = masterViewport.getHeight();
    if (contentW > masterViewport.getWidth()) {
        masterH = juce::jmax(0, masterH - masterViewport.getScrollBarThickness());
    }
    masterContent.setSize(juce::jmax(0, juce::jmax(masterViewport.getWidth(), contentW)),
                          juce::jmax(0, masterH));
    for (int i = 0; i < (int)outputStrips.size(); ++i) {
        outputStrips[i]->setBounds(i * theme::ui::kStripStep + theme::ui::kStripInset, 0,
                                   theme::ui::kStripW, masterH);
    }
}

void MixerComponent::layoutBusStrips(juce::Rectangle<int> panelBounds) {
    busHeader.setBounds(panelBounds.removeFromTop(theme::ui::kSectionH));
    busViewport.setBounds(panelBounds);
    const int contentW = (int)busStrips.size() * theme::ui::kStripStep + 8;
    int busH = busViewport.getHeight();
    if (contentW > busViewport.getWidth()) {
        busH = juce::jmax(0, busH - busViewport.getScrollBarThickness());
    }
    busContent.setSize(juce::jmax(0, juce::jmax(busViewport.getWidth(), contentW)),
                       juce::jmax(0, busH));
    for (int i = 0; i < (int)busStrips.size(); ++i) {
        busStrips[i]->setBounds(i * theme::ui::kStripStep + theme::ui::kStripInset, 0,
                                theme::ui::kStripW, busH);
    }
}

void MixerComponent::closeAllEqWindows() {
    for (auto* s : strips) {
        if (s != nullptr) s->closeAllEffectWindows();
    }
    for (auto* s : outputStrips) {
        if (s != nullptr) s->closeAllEffectWindows();
    }
    for (auto* s : busStrips) {
        if (s != nullptr) s->closeAllEffectWindows();
    }
}

void MixerComponent::setSections(Sections sections) {
    if (sections_ == sections) return;
    sections_ = sections;
    rebuild();
}

void MixerComponent::clearStrips() {
    channelInsertIndex = -1;
    outputInsertIndex = -1;
    stripContent.dropMarkerX = -1.0f;
    masterContent.dropMarkerX = -1.0f;
    strips.clear();
    outputStrips.clear();
    busStrips.clear();
}

void MixerComponent::rebuild() {
    clearStrips();
    if (sections_ == Sections::Both || sections_ == Sections::InputsOnly) rebuildChannelStrips();
    if (sections_ == Sections::Both || sections_ == Sections::OutputsOnly) rebuildOutputStrips();
    if (sections_ == Sections::Both || sections_ == Sections::BusesOnly) rebuildBusStrips();

    resized();
}

void MixerComponent::StripLane::paint(juce::Graphics& g) {
    if (dropMarkerX < 0.0f || getHeight() <= 0) return;
    // Same light-blue insertion bar the VST chain drag draws, turned upright for
    // a horizontal row of strips: a bright hairline in the gutter where the
    // strip will land, with a soft halo so it reads against the dark lane.
    const float barHeight = static_cast<float>(juce::jmax(0, getHeight() - 4));
    g.setColour(theme::cyan().withAlpha(0.3f));
    g.fillRoundedRectangle(dropMarkerX - 2.0f, 2.0f, 7.0f, barHeight, 3.5f);
    g.setColour(theme::cyan());
    g.fillRoundedRectangle(dropMarkerX, 2.0f, 3.0f, barHeight, 1.5f);
}

float MixerComponent::insertionBarX(int insertionIndex, int inset, int step, int gap) {
    if (insertionIndex <= 0) return 0.5f; // leading edge, in the lane's own inset
    return static_cast<float>(inset + insertionIndex * step - gap) + (gap - 3.0f) * 0.5f;
}

int MixerComponent::moveTargetIndex(int insertionIndex, int sourceIndex, int count) {
    if (count <= 0) return -1;
    int target = insertionIndex;
    if (target > sourceIndex) --target; // the dragged strip leaves its own slot
    return juce::jlimit(0, count - 1, target);
}

void MixerComponent::updateChannelDrag(juce::Point<int> screenPosition) {
    const int count = strips.size();
    if (count <= 0) return;
    const auto local = stripContent.getLocalPoint(nullptr, screenPosition);
    // Nearest boundary between strips: 0 = before the first, count = after last.
    const int index = juce::jlimit(
        0, count,
        (local.x - theme::ui::kStripInset + theme::ui::kStripStep / 2) / theme::ui::kStripStep);
    channelInsertIndex = index;
    stripContent.dropMarkerX = insertionBarX(index, theme::ui::kStripInset, theme::ui::kStripStep,
                                             theme::ui::kStripGap);
    stripContent.repaint();
}

void MixerComponent::finishChannelDrag(std::uint32_t channelId, int sourceIndex) {
    const int insertion = channelInsertIndex;
    channelInsertIndex = -1;
    stripContent.dropMarkerX = -1.0f;
    stripContent.repaint();
    if (insertion < 0 || sourceIndex < 0) return;
    const int target = moveTargetIndex(insertion, sourceIndex, strips.size());
    if (target < 0 || target == sourceIndex) return;
    // Deferred past this mouse-up so the drag handler finishes cleanly.
    juce::Component::SafePointer<MixerComponent> safe(this);
    juce::MessageManager::callAsync([safe, channelId, target] {
        if (safe == nullptr) return;
        safe->audioEngine.moveChannel(channelId, target);
        const int current = safe->channelIndexForId(channelId);
        if (current >= 0 && current < safe->strips.size() && target < safe->strips.size()) {
            safe->strips.move(current, target);
            safe->resized();
            safe->stripContent.repaint();
        } else {
            safe->rebuild();
        }
        safe->notifyStripStructureChanged();
    });
}

void MixerComponent::updateOutputDrag(juce::Point<int> screenPosition) {
    const int count = outputStrips.size();
    if (count <= 0) return;
    const auto local = masterContent.getLocalPoint(nullptr, screenPosition);
    const int index = juce::jlimit(
        0, count,
        (local.x - theme::ui::kStripInset + theme::ui::kStripStep / 2) / theme::ui::kStripStep);
    outputInsertIndex = index;
    masterContent.dropMarkerX = insertionBarX(index, theme::ui::kStripInset, theme::ui::kStripStep,
                                              theme::ui::kStripGap);
    masterContent.repaint();
}

void MixerComponent::finishOutputDrag(std::uint32_t outputId, int sourceIndex) {
    const int insertion = outputInsertIndex;
    outputInsertIndex = -1;
    masterContent.dropMarkerX = -1.0f;
    masterContent.repaint();
    if (insertion < 0 || sourceIndex < 0) return;
    const int target = moveTargetIndex(insertion, sourceIndex, outputStrips.size());
    if (target < 0 || target == sourceIndex) return;
    juce::Component::SafePointer<MixerComponent> safe(this);
    juce::MessageManager::callAsync([safe, outputId, target] {
        if (safe == nullptr) return;
        // A reorder during a startup open races the background device-open
        // thread while it reads the output list; skip the move while busy.
        if (safe->audioEngine.isOpeningDevices()) return;
        safe->audioEngine.moveOutput(outputId, target);
        const int current = safe->outputIndexForId(outputId);
        if (current >= 0 && current < safe->outputStrips.size() && target < safe->outputStrips.size()) {
            safe->outputStrips.move(current, target);
            safe->refreshStrips();
            safe->resized();
            safe->masterContent.repaint();
        } else {
            safe->rebuild();
        }
        safe->notifyStripStructureChanged();
    });
}

void MixerComponent::notifyStripStructureChanged() {
    if (onStripStructureChanged) {
        onStripStructureChanged();
        return;
    }
    if (onStructureChanged) onStructureChanged();
}

void MixerComponent::notifyInsertsChanged() {
    // The strip has refreshed itself, so the board stays put: only the views
    // that mirror engine state need rebuilding. Rebuilding the board here
    // would destroy every strip, closing their floating effect windows and
    // dropping scroll/focus for the ones the user did not touch.
    if (onInsertsChanged) {
        onInsertsChanged();
        return;
    }
    // Hosts that have not split the notifications yet (the I/O page boards)
    // keep the old full-structure path until they wire onInsertsChanged.
    if (onStructureChanged) onStructureChanged();
}

void MixerComponent::refreshStrips() {
    for (auto* s : strips) {
        if (s != nullptr) s->refreshInput();
    }
    for (auto* s : outputStrips) {
        if (s != nullptr) s->refresh();
    }
    for (auto* s : busStrips) {
        if (s != nullptr) s->refresh();
    }
}

void MixerComponent::refreshInsertRows() {
    for (auto* s : strips) {
        if (s == nullptr) continue;
        s->refreshInserts();
        s->resized();
    }
    for (auto* s : outputStrips) {
        if (s == nullptr) continue;
        s->refreshInserts();
        s->resized();
    }
    for (auto* s : busStrips) {
        if (s == nullptr) continue;
        s->refreshInserts();
        s->resized();
    }
}

void MixerComponent::refreshControlValues() {
    // Value convergence only: no rebuilds, no notifications, never touches
    // the insert rows. Strips bound to a removed channel are never reached
    // here — structural changes rebuild the visible board and clear hidden
    // ones before any timer tick can run.
    for (auto* s : strips) {
        if (s != nullptr) s->refreshControlValues();
    }
    for (auto* s : outputStrips) {
        if (s != nullptr) s->refreshControlValues();
    }
    for (auto* s : busStrips) {
        if (s != nullptr) s->refreshControlValues();
    }
}

void MixerComponent::refreshWarnings(const pluginrack::SafetyWarnings& warnings) {
    // Clipping is drawn as an ember on the clipping strip itself; the bar only
    // carries warnings that have nowhere else to live (feedback paths).
    pluginrack::SafetyWarnings barWarnings;
    barWarnings.feedback = warnings.feedback;
    const bool changed = warningBar.setWarnings(barWarnings);
    const bool show = !barWarnings.empty();
    const bool visibleChanged = warningBar.isVisible() != show;
    if (visibleChanged) warningBar.setVisible(show);
    if (visibleChanged || (changed && show)) resized();
}

int MixerComponent::channelIndexForId(std::uint32_t id) const {
    for (int i = 0; i < strips.size(); ++i) {
        if (strips[i] != nullptr && strips[i]->getChannelId() == id) return i;
    }
    return -1;
}

int MixerComponent::outputIndexForId(std::uint32_t id) const {
    for (int i = 0; i < outputStrips.size(); ++i) {
        if (outputStrips[i] != nullptr && outputStrips[i]->getOutputId() == id) return i;
    }
    return -1;
}

int MixerComponent::busIndexForId(std::uint32_t id) const {
    for (int i = 0; i < busStrips.size(); ++i) {
        if (busStrips[i] != nullptr && busStrips[i]->getOutputId() == id) return i;
    }
    return -1;
}

void MixerComponent::confirmStripRemoval(const juce::String& kind, const juce::String& name,
                                         std::function<void()> onConfirmed) {
    // The strip takes its effects, routes and levels with it and there is no
    // undo, so one stray click on the cross must not be enough.
    juce::Component::SafePointer<MixerComponent> safe(this);
    juce::AlertWindow::showOkCancelBox(
        juce::MessageBoxIconType::QuestionIcon, "Remove " + kind,
        "Remove \"" + name + "\" with its effects and routing?", "Remove", "Cancel", this,
        juce::ModalCallbackFunction::create([safe, onConfirmed = std::move(onConfirmed)](int result) {
            if (result == 1 && safe != nullptr) onConfirmed();
        }));
}

ChannelStrip* MixerComponent::createChannelStrip(AudioEngine::Channel& ch) {
    auto* s = strips.add(new ChannelStrip(meterTicker, ch, audioEngine));
    const std::uint32_t id = ch.id;
    const auto remove = [this, id] {
        if (channelIndexForId(id) < 0) return; // gone while the question was open
        // The rack may have docked an editor owned by this strip: release it
        // while the processors are still alive. Release-only on purpose (see
        // InsertHost.h): a rebuild here would re-dock a doomed insert.
        if (auto release = pluginRemovingHook()) release();
        // Close this strip's floating effect windows while its Channel& is
        // still alive (teardown touches analyzerTap on the Channel).
        if (const int idx = channelIndexForId(id); idx >= 0 && strips[idx] != nullptr) {
            strips[idx]->closeAllEffectWindows();
        }
        // Drop the strip before the engine frees the Channel: the strip's meter
        // and child controls hold references into it. Re-add it if the engine
        // refuses (devices still opening, or this was the last channel).
        removeChannelStrip(id);
        const auto err = audioEngine.removeChannel(id);
        if (err.isNotEmpty()) {
            appendChannelStrip(id);
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", err);
            return;
        }
        notifyStripStructureChanged();
    };
    s->onRemoveRequested = [this, id, remove] {
        const int index = channelIndexForId(id);
        if (index < 0) return;
        confirmStripRemoval("channel", strips[index]->getStripName(), remove);
    };
    s->rebuildCallback = [this] {
        // Structural only (split adds channels): the board has to rebuild.
        rebuild();
        if (onStructureChanged) onStructureChanged();
    };
    s->onInsertsChanged = [this] { notifyInsertsChanged(); };
    // A rename is applied to this strip already; the rest of the board only
    // shows channel names, so it needs the light refresh, not a rebuild.
    s->onRenamed = [this] { notifyInsertsChanged(); };
    s->onSelected = [this, id] {
        if (onSelectionChanged) onSelectionChanged(static_cast<int>(id), false);
    };
    s->onDoubleClicked = [this, id] {
        if (onDoubleClicked) onDoubleClicked(static_cast<int>(id), false);
    };
    s->onInsertEditorRequested = [this, id](std::uint32_t insertId) {
        if (onInsertEditorRequested)
            onInsertEditorRequested(insertId, static_cast<int>(id), false);
    };
    // Every board reorders from the same grip, including the I/O tabs.
    s->setDragHandleVisible(true);
    s->onDragHandleStarted = [this] { channelInsertIndex = -1; };
    s->onDragHandleMoved = [this](juce::Point<int> screenPosition) {
        updateChannelDrag(screenPosition);
    };
    s->onDragHandleFinished = [this, id] {
        finishChannelDrag(id, channelIndexForId(id));
    };
    stripContent.addAndMakeVisible(*s);
    return s;
}

MixerComponent::OutputStrip* MixerComponent::createOutputStrip(AudioEngine::Output& out) {
    auto* s = outputStrips.add(new OutputStrip(meterTicker, out, audioEngine));
    const std::uint32_t id = out.id;
    const auto remove = [this, id] {
        if (outputIndexForId(id) < 0) return; // gone while the question was open
        // The rack may have docked an editor owned by this strip: release it
        // while the processors are still alive. Release-only on purpose (see
        // InsertHost.h): a rebuild here would re-dock a doomed insert.
        if (auto release = pluginRemovingHook()) release();
        // Close this strip's floating effect windows while its Output& is
        // still alive (teardown touches analyzerTap / feedbackTap).
        if (const int idx = outputIndexForId(id); idx >= 0 && outputStrips[idx] != nullptr) {
            outputStrips[idx]->closeAllEffectWindows();
        }
        // Drop the strip before the engine frees the Output (same lifetime rule
        // as the channel strip); restore it if the removal is refused.
        removeOutputStrip(id);
        const auto err = audioEngine.removeOutput(id);
        if (err.isNotEmpty()) {
            appendOutputStrip(id);
            juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, "PluginRack", err);
            return;
        }
        notifyStripStructureChanged();
    };
    s->onRemoveRequested = [this, id, remove] {
        const int index = outputIndexForId(id);
        if (index < 0) return;
        confirmStripRemoval("output", outputStrips[index]->getStripName(), remove);
    };
    s->onInsertsChanged = [this] { notifyInsertsChanged(); };
    s->onRenamed = [this] { notifyInsertsChanged(); };
    s->onDeviceChanged = [this] {
        // Only output strips carry the clock dot; refreshing inputs here
        // would needlessly resize their combos.
        for (auto* strip : outputStrips)
            if (strip != nullptr) strip->refresh();
    };
    s->onSelected = [this, id] {
        if (onSelectionChanged) onSelectionChanged(static_cast<int>(id), true);
    };
    s->onDoubleClicked = [this, id] {
        if (onDoubleClicked) onDoubleClicked(static_cast<int>(id), true);
    };
    s->onInsertEditorRequested = [this, id](std::uint32_t insertId) {
        if (onInsertEditorRequested)
            onInsertEditorRequested(insertId, static_cast<int>(id), true);
    };
    // Output strips reorder with the same grip as the input strips.
    s->setDragHandleVisible(true);
    s->onDragHandleStarted = [this] { outputInsertIndex = -1; };
    s->onDragHandleMoved = [this](juce::Point<int> screenPosition) {
        updateOutputDrag(screenPosition);
    };
    s->onDragHandleFinished = [this, id] {
        finishOutputDrag(id, outputIndexForId(id));
    };
    masterContent.addAndMakeVisible(*s);
    return s;
}

MixerComponent::OutputStrip* MixerComponent::createBusStrip(AudioEngine::Bus& bus) {
    auto* s = busStrips.add(new OutputStrip(meterTicker, bus, audioEngine, true));
    const std::uint32_t id = bus.id;
    const auto remove = [this, id] {
        if (busIndexForId(id) < 0) return; // gone while the question was open
        if (auto release = pluginRemovingHook()) release();
        if (const int idx = busIndexForId(id); idx >= 0 && busStrips[idx] != nullptr) {
            busStrips[idx]->closeAllEffectWindows();
        }
        // Drop the strip before the engine frees the Bus (same lifetime rule as
        // the channel strip).
        removeBusStrip(id);
        audioEngine.removeBus(id);
        notifyStripStructureChanged();
    };
    s->onRemoveRequested = [this, id, remove] {
        const int index = busIndexForId(id);
        if (index < 0) return;
        confirmStripRemoval("bus", busStrips[index]->getStripName(), remove);
    };
    // Buses have no device or clock, so a bus rename only has to refresh the
    // mirrored views.
    s->onInsertsChanged = [this] { notifyInsertsChanged(); };
    s->onRenamed = [this] { notifyInsertsChanged(); };
    s->onSelected = [this, id] {
        if (onSelectionChanged) onSelectionChanged(static_cast<int>(id), true);
    };
    s->onDoubleClicked = [this, id] {
        if (onDoubleClicked) onDoubleClicked(static_cast<int>(id), true);
    };
    s->onInsertEditorRequested = [this, id](std::uint32_t insertId) {
        if (onInsertEditorRequested)
            onInsertEditorRequested(insertId, static_cast<int>(id), true);
    };
    busContent.addAndMakeVisible(*s);
    return s;
}

void MixerComponent::appendChannelStrip(std::uint32_t id) {
    if (sections_ != Sections::Both && sections_ != Sections::InputsOnly) return;
    if (channelIndexForId(id) >= 0) return;
    for (const auto& ch : audioEngine.getChannels()) {
        if (ch->id == id) {
            createChannelStrip(*ch);
            resized();
            return;
        }
    }
}

void MixerComponent::removeChannelStrip(std::uint32_t id) {
    const int idx = channelIndexForId(id);
    if (idx < 0) return;
    strips.remove(idx);
    resized();
}

void MixerComponent::appendOutputStrip(std::uint32_t id) {
    if (sections_ != Sections::Both && sections_ != Sections::OutputsOnly) return;
    if (outputIndexForId(id) >= 0) return;
    for (const auto& out : audioEngine.getOutputs()) {
        if (out->id == id) {
            createOutputStrip(*out);
            resized();
            return;
        }
    }
}

void MixerComponent::removeOutputStrip(std::uint32_t id) {
    const int idx = outputIndexForId(id);
    if (idx < 0) return;
    outputStrips.remove(idx);
    resized();
}

void MixerComponent::appendBusStrip(std::uint32_t id) {
    if (sections_ != Sections::Both && sections_ != Sections::BusesOnly) return;
    if (busIndexForId(id) >= 0) return;
    for (const auto& bus : audioEngine.getBuses()) {
        if (bus->id == id) {
            createBusStrip(*bus);
            resized();
            return;
        }
    }
}

void MixerComponent::removeBusStrip(std::uint32_t id) {
    const int idx = busIndexForId(id);
    if (idx < 0) return;
    busStrips.remove(idx);
    resized();
}

void MixerComponent::rebuildChannelStrips() {
    for (const auto& ch : audioEngine.getChannels()) {
        createChannelStrip(*ch);
    }
}

void MixerComponent::rebuildOutputStrips() {
    for (const auto& out : audioEngine.getOutputs()) {
        createOutputStrip(*out);
    }
}

void MixerComponent::rebuildBusStrips() {
    for (const auto& bus : audioEngine.getBuses()) {
        createBusStrip(*bus);
    }
}
