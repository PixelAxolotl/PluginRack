#include "AutoTrimButton.h"

#include "Theme.h"

AutoTrimButton::AutoTrimButton(AudioEngine& engine, std::function<std::uint32_t()> source)
    : juce::TextButton("Learn"), audioEngine(engine), channelIdSource(std::move(source)) {
    setTooltip("Listen for 10 s and set Trim to reach -18 LUFS, never above -3 dBFS peak. "
               "Speak or play at your normal level while it listens.");
    theme::ui::styleButton(*this);
    setConnectedEdges(0);
}

AutoTrimButton::~AutoTrimButton() { stopTimer(); }

void AutoTrimButton::setMode(Mode m) {
    mode = m;
    switch (m) {
        case Mode::Idle: setButtonText("Learn"); stopTimer(); break;
        case Mode::Learning: setButtonText("0%"); startTimer(100); break;
        case Mode::CanUndo: setButtonText("Undo"); stopTimer(); break;
    }
}

void AutoTrimButton::syncToChannel() {
    const auto id = channelIdSource ? channelIdSource() : 0u;
    if (id == watchedChannel) return;
    // Leaving a channel mid-listen leaves it listening; coming back picks it up.
    watchedChannel = id;
    if (id == 0) { setMode(Mode::Idle); return; }
    const auto status = audioEngine.getChannelAutoTrim(id);
    sawLearning = status.state == AudioEngine::AutoTrimState::Learning;
    // Finished while another channel was shown: apply the result now.
    if (status.state == AudioEngine::AutoTrimState::Done) finish(status);
    else setMode(sawLearning ? Mode::Learning : Mode::Idle);
}

void AutoTrimButton::clicked() {
    const auto id = channelIdSource ? channelIdSource() : 0u;
    if (id == 0) return;
    watchedChannel = id;
    if (mode == Mode::Learning) {
        audioEngine.cancelChannelAutoTrim(id);
        setMode(Mode::Idle);
        return;
    }
    if (mode == Mode::CanUndo) {
        // Undo only while the trim is still what learn set; a manual tweak
        // since then makes this a fresh learn instead of a surprise jump.
        bool untouched = false;
        for (const auto& channel : audioEngine.getChannels())
            if (channel->id == id)
                untouched = std::abs(channel->trimDb.get() - appliedTrimDb) < 0.05f;
        if (untouched) {
            audioEngine.setChannelTrim(id, undoTrimDb);
            if (onTrimApplied) onTrimApplied(undoTrimDb);
            setMode(Mode::Idle);
            return;
        }
    }
    audioEngine.clearChannelAutoTrim(id);
    audioEngine.startChannelAutoTrim(id);
    sawLearning = false;
    setMode(Mode::Learning);
}

void AutoTrimButton::timerCallback() {
    const auto id = watchedChannel;
    const auto status = audioEngine.getChannelAutoTrim(id);
    switch (status.state) {
        case AudioEngine::AutoTrimState::Learning:
            sawLearning = true;
            setButtonText(juce::String(juce::roundToInt(status.progress * 100.0f)) + "%");
            break;
        case AudioEngine::AutoTrimState::Done:
            finish(status);
            break;
        case AudioEngine::AutoTrimState::Interrupted:
            audioEngine.clearChannelAutoTrim(id);
            setMode(Mode::Idle);
            juce::AlertWindow::showMessageBoxAsync(
                juce::MessageBoxIconType::InfoIcon, "Auto trim",
                "Learning stopped because the trim was changed. Start again and leave the "
                "trim alone while it listens.");
            break;
        case AudioEngine::AutoTrimState::Idle:
            // Still waiting for the audio thread to pick the command up, unless
            // learning was already seen (then it was cancelled elsewhere).
            if (sawLearning) setMode(Mode::Idle);
            break;
    }
}

void AutoTrimButton::finish(const AudioEngine::AutoTrimStatus& status) {
    const auto id = watchedChannel;
    audioEngine.clearChannelAutoTrim(id);
    const auto& result = status.result;
    if (!result.valid) {
        setMode(Mode::Idle);
        juce::AlertWindow::showMessageBoxAsync(
            juce::MessageBoxIconType::WarningIcon, "Auto trim",
            "Not enough signal to measure. Check that the right input is selected and "
            "speak or play for the whole ten seconds.");
        return;
    }
    undoTrimDb = status.startTrimDb;
    appliedTrimDb = result.trimDb;
    // One engine call, one change: undo restores undoTrimDb in one call too.
    audioEngine.setChannelTrim(id, result.trimDb);
    if (onTrimApplied) onTrimApplied(result.trimDb);
    setMode(Mode::CanUndo);
    const auto summary = describe(result, result.trimDb);
    if (result.outOfRange || result.peakAboveCeiling || result.limitedByPeak)
        juce::AlertWindow::showMessageBoxAsync(
            result.outOfRange || result.peakAboveCeiling ? juce::MessageBoxIconType::WarningIcon
                                                         : juce::MessageBoxIconType::InfoIcon,
            "Auto trim", summary);
    setTooltip(summary);
}

juce::String AutoTrimButton::describe(const pluginrack::AutoTrimResult& r, float applied) {
    juce::String text;
    text << "Measured " << juce::String(r.measuredLufs, 1) << " LUFS, peak "
         << juce::String(r.peakDbfs, 1) << " dBFS. Trim set to "
         << juce::String(applied, 1) << " dB.";
    if (r.limitedByPeak)
        text << " The peak limit (-3 dBFS) stopped it short of the "
             << juce::String(r.idealTrimDb, 1) << " dB needed for -18 LUFS.";
    if (r.outOfRange)
        text << " The correction needed is "
             << juce::String(std::abs(r.shortfallDb), 1) << " dB beyond the trim range of -12 to +12 dB;"
             << (r.shortfallDb > 0.0f ? " raise the interface or preamp gain."
                                      : " lower the interface or preamp gain.");
    if (r.peakAboveCeiling)
        text << " Peaks still exceed -3 dBFS at this trim; lower the input gain.";
    return text;
}
