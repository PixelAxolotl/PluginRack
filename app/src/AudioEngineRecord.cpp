// Live multitrack recording: arm switches, take start/stop and the track list.

#include "AudioEngineInternal.h"

#include <algorithm>
#include <ctime>

void AudioEngine::setChannelRecordArmed(std::uint32_t channelId, bool armed) {
    const juce::ScopedLock lock(stateLock);
    for (auto& channel : channels)
        if (channel->id == channelId) channel->recordArmed.set(armed);
}

void AudioEngine::setOutputRecordArmed(std::uint32_t outputId, bool armed) {
    const juce::ScopedLock lock(stateLock);
    for (auto& output : outputs)
        if (output->id == outputId) output->recordArmed.set(armed);
}

void AudioEngine::setBusRecordArmed(std::uint32_t busId, bool armed) {
    // Buses cannot be recorded. The arm flag is forced off so nothing a bus
    // might still carry (an old call, a stale control) ever starts a track.
    juce::ignoreUnused(armed);
    const juce::ScopedLock lock(stateLock);
    for (auto& bus : buses)
        if (bus->id == busId) bus->recordArmed.set(false);
}

std::vector<AudioEngine::RecordArmEntry> AudioEngine::getRecordArmEntries() const {
    std::vector<RecordArmEntry> entries;
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels)
        entries.push_back({pluginrack::RecordSourceKind::Channel, channel->id, channel->name,
                           channel->recordArmed.get(), channel->recordName, channel->colourHue});
    for (const auto& output : outputs)
        entries.push_back({pluginrack::RecordSourceKind::Output, output->id, output->name,
                           output->recordArmed.get(), output->recordName, output->colourHue});
    return entries;
}

void AudioEngine::setRecordName(pluginrack::RecordSourceKind kind, std::uint32_t id,
                                const juce::String& name) {
    auto trimmed = name.trim();
    if (trimmed.endsWithIgnoreCase(".wav"))
        trimmed = trimmed.dropLastCharacters(4).trimEnd();
    const auto normalized = trimmed.isEmpty()
        ? juce::String()
        : juce::String(pluginrack::sanitizeTrackName(trimmed.toStdString()));
    {
        const juce::ScopedLock lock(stateLock);
        switch (kind) {
            case pluginrack::RecordSourceKind::Channel:
                for (auto& channel : channels)
                    if (channel->id == id) channel->recordName = normalized;
                break;
            case pluginrack::RecordSourceKind::Bus:
                for (auto& bus : buses)
                    if (bus->id == id) bus->recordName = normalized;
                break;
            case pluginrack::RecordSourceKind::Output:
                for (auto& output : outputs)
                    if (output->id == id) output->recordName = normalized;
                break;
        }
    }
    bumpStructureRevision(); // saved with the scene
}

void AudioEngine::setRecordArmed(pluginrack::RecordSourceKind kind, std::uint32_t id, bool armed) {
    switch (kind) {
        case pluginrack::RecordSourceKind::Channel: setChannelRecordArmed(id, armed); break;
        case pluginrack::RecordSourceKind::Bus: setBusRecordArmed(id, armed); break;
        case pluginrack::RecordSourceKind::Output: setOutputRecordArmed(id, armed); break;
    }
}

AudioEngine::RecordTrackStatus AudioEngine::takeRecordTrackStatus(int track) {
    RecordTrackStatus status;
    if (track < 0 || track >= getRecordTrackCount()) return status;
    const auto& spec = recorder_.trackSpec(track);
    status.kind = spec.kind;
    status.id = spec.id;
    status.numChannels = spec.numChannels;
    const auto& names = recorder_.trackFileNames();
    status.fileName = juce::String(static_cast<std::size_t>(track) < names.size()
                                       ? names[static_cast<std::size_t>(track)]
                                       : spec.name);
    status.peak = recorder_.takeTrackPeak(track);
    status.bytesWritten = recorder_.trackBytesWritten(track);
    status.droppedFrames = recorder_.droppedFrames(track);
    status.failed = recorder_.trackFailed(track);
    return status;
}

std::vector<pluginrack::RecordTrackSpec> AudioEngine::getArmedTrackSpecs() const {
    std::vector<pluginrack::RecordTrackSpec> specs;
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (!channel->recordArmed.get()) continue;
        specs.push_back({pluginrack::RecordSourceKind::Channel, channel->id,
                         (channel->recordName.isNotEmpty() ? channel->recordName : channel->name).toStdString(),
                         channel->layout == pluginrack::ChannelLayout::Mono ? 1 : 2});
    }
    for (const auto& output : outputs) {
        if (!output->recordArmed.get()) continue;
        specs.push_back({pluginrack::RecordSourceKind::Output, output->id,
                         (output->recordName.isNotEmpty() ? output->recordName : output->name).toStdString(), 2});
    }
    return specs;
}

AudioEngine::RecordStartResult AudioEngine::startRecording() {
    RecordStartResult result;
    const juce::ScopedLock control(recordControlLock_);
    if (recorder_.isRecording()) {
        result.error = "Already recording.";
        return result;
    }
    if (recordFolder_.isEmpty()) {
        result.error = "Choose a record folder in Settings first.";
        return result;
    }
    const auto specs = getArmedTrackSpecs();
    int blockFrames = 0;
    {
        const juce::ScopedLock lock(stateLock);
        blockFrames = renderBlockFrames_;
    }
    const auto started = recorder_.start(recordFolder_.toStdString(), specs,
                                         static_cast<int>(getCurrentSampleRate()),
                                         juce::jmax(blockFrames, 8192), recordFormat_,
                                         std::time(nullptr));
    result.ok = started.ok;
    result.error = juce::String(started.error);
    result.folder = juce::String(started.folder);
    recordInterrupted_.store(false);
    return result;
}

bool AudioEngine::stopRecording() {
    const juce::ScopedLock control(recordControlLock_);
    const bool stopped = recorder_.stop();
    ++takesEnded_;
    return stopped;
}

double AudioEngine::getRecordElapsedSeconds() const {
    const int rate = recorder_.sampleRate();
    return rate > 0 ? static_cast<double>(recorder_.elapsedFrames()) / rate : 0.0;
}

void AudioEngine::interruptRecordingIfRateChanges(double newRate) {
    const juce::ScopedLock control(recordControlLock_);
    // A take's WAV headers carry the rate it started at.
    if (newRate > 0.0 && recorder_.isRecording()
        && std::abs(newRate - static_cast<double>(recorder_.sampleRate())) > 0.5)
        interruptRecordingForReload();
}

void AudioEngine::interruptRecordingForReload() {
    const juce::ScopedLock control(recordControlLock_);
    if (!recorder_.isRecording()) return;
    recorder_.stop();
    ++takesEnded_;
    recordInterrupted_.store(true);
}
