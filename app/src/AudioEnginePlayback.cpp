// Recorded-track playback sources: choosing a file, transport, the sample-
// aligned group and the take list. The audio-thread half is one pull() in
// AudioEngine::render(); the decoding lives in core/ (FilePlayer, tested).
// UNCOMPILED: written without a Windows toolchain; mirrors AudioEngineRecord.cpp.

#include "AudioEngineInternal.h"

#include "DeviceNames.h"

#include <algorithm>
#include <cmath>
#include <thread>

namespace {

// Largest block the reader ring is sized for. pull() writes silence for a
// block beyond it, so this must cover any device block the clock can negotiate.
constexpr int kPlaybackMaxBlockFrames = 8192;

std::shared_ptr<pluginrack::FilePlayer> openPlaybackPlayer(const juce::File& file, double rate,
                                                           juce::String& error) {
    auto player = std::make_shared<pluginrack::FilePlayer>();
    std::string reason;
    if (!player->open(file.getFullPathName().toStdString(), static_cast<int>(std::lround(rate)),
                      kPlaybackMaxBlockFrames, &reason)) {
        error = "Cannot play \"" + file.getFileName() + "\": " + juce::String(reason);
        return nullptr;
    }
    return player;
}

// Closing a capture waits on the message thread, so a capture released on that
// thread is handed to a short-lived worker instead (see releaseOffProbeThread
// in AudioEngineDevices.cpp).
void releaseCapturesOffThread(std::vector<std::shared_ptr<InputCapture>>&& captures) {
    if (captures.empty()) return;
    auto holder = std::make_shared<std::vector<std::shared_ptr<InputCapture>>>(std::move(captures));
    std::thread([h = std::move(holder)]() mutable { h->clear(); }).detach();
}

} // namespace

std::shared_ptr<pluginrack::FilePlayer> AudioEngine::findPlayer(std::uint32_t channelId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels)
        if (channel->id == channelId) return channel->player;
    return nullptr;
}

juce::String AudioEngine::setBusPlaybackFile(std::uint32_t busId, const juce::File& file) {
    if (file == juce::File()) {
        clearBusPlayback(busId);
        return {};
    }
    if (isOpeningDevices()) return "Audio devices are still starting up. Try again in a moment.";
    double rate = 48000.0;
    {
        const juce::ScopedLock lock(stateLock);
        if (currentSampleRate > 0.0) rate = currentSampleRate;
    }

    juce::String error;
    std::shared_ptr<pluginrack::FilePlayer> player;
    if (!file.existsAsFile()) error = "File not found: " + file.getFullPathName();
    else player = openPlaybackPlayer(file, rate, error);

    std::shared_ptr<pluginrack::FilePlayer> retired;
    {
        const juce::ScopedLock lock(stateLock);
        const auto bus = std::find_if(buses.begin(), buses.end(),
                                      [busId](const auto& b) { return b->id == busId; });
        if (bus == buses.end()) return "The bus no longer exists.";
        retired = std::move((*bus)->player);
        if (retired != nullptr) playbackGroup_.remove(*retired);
        if (player != nullptr) {
            player->setLoop((*bus)->playbackLoop);
            playbackGroup_.add(*player);
            (*bus)->playbackBuffer.setSize(2, kPlaybackMaxBlockFrames, false, true, true);
        }
        (*bus)->player = std::move(player);
        (*bus)->playbackFile = file.getFullPathName().toStdString();
        (*bus)->playbackError = error;
    }
    retired.reset(); // joins the old reader thread, off the lock
    resetLatencyMeasurement();
    bumpStructureRevision();
    return error;
}

void AudioEngine::clearBusPlayback(std::uint32_t busId) {
    std::shared_ptr<pluginrack::FilePlayer> retired;
    {
        const juce::ScopedLock lock(stateLock);
        const auto bus = std::find_if(buses.begin(), buses.end(),
                                      [busId](const auto& b) { return b->id == busId; });
        if (bus == buses.end() || (*bus)->playbackFile.empty()) return;
        retired = std::move((*bus)->player);
        if (retired != nullptr) playbackGroup_.remove(*retired);
        (*bus)->playbackFile.clear();
        (*bus)->playbackLoop = false;
        (*bus)->playbackError.clear();
    }
    retired.reset();
    bumpStructureRevision();
}

AudioEngine::PlaybackState AudioEngine::getBusPlaybackState(std::uint32_t busId) const {
    PlaybackState state;
    std::shared_ptr<pluginrack::FilePlayer> player;
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& bus : buses) {
            if (bus->id != busId) continue;
            state.isRecordingSource = !bus->playbackFile.empty();
            state.file = juce::String(bus->playbackFile);
            state.error = bus->playbackError;
            state.loop = bus->playbackLoop;
            player = bus->player;
            break;
        }
    }
    if (player != nullptr) {
        state.hasPlayer = true;
        state.state = player->state();
        state.positionSeconds = player->positionSeconds();
        state.lengthSeconds = player->lengthSeconds();
        state.underruns = player->underrunCount();
    }
    return state;
}

juce::String AudioEngine::setChannelPlaybackFile(std::uint32_t channelId, const juce::File& file) {
    if (file == juce::File()) {
        clearChannelPlayback(channelId);
        return {};
    }
    if (isOpeningDevices()) return "Audio devices are still starting up. Try again in a moment.";
    double rate = 48000.0;
    {
        const juce::ScopedLock lock(stateLock);
        if (findChannel(channelId) == nullptr) return "The channel no longer exists.";
        if (currentSampleRate > 0.0) rate = currentSampleRate;
    }

    // Disk IO happens here, outside stateLock, so a slow drive never starves
    // render(); only the swap below takes the lock.
    juce::String error;
    std::shared_ptr<pluginrack::FilePlayer> player;
    if (!file.existsAsFile()) error = "File not found: " + file.getFullPathName();
    else player = openPlaybackPlayer(file, rate, error);

    std::shared_ptr<pluginrack::FilePlayer> retired;
    std::vector<std::shared_ptr<InputCapture>> retiredCaptures;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr) return "The channel no longer exists.";
        retired = std::move(channel->player);
        if (retired != nullptr) playbackGroup_.remove(*retired);
        if (player != nullptr) {
            player->setLoop(channel->playbackLoop);
            playbackGroup_.add(*player);
        }
        channel->player = std::move(player);
        // Remember the live input this strip had, so unlinking the recording
        // can bring it back. For a Recording strip sourceDeviceId is that
        // remembered device (it is saved with the scene).
        if (channel->sourceKind != pluginrack::SourceKind::Recording && channel->sourceDeviceId.empty()
            && !isSilentDeviceName(channel->inputDeviceName))
            channel->sourceDeviceId = channel->inputDeviceName.toStdString();
        channel->sourceKind = pluginrack::SourceKind::Recording;
        channel->playbackFile = file.getFullPathName().toStdString();
        channel->playbackError = error;
        // The strip keeps the silent device so no device pass opens anything
        // for it; a former capture is released like any other device change.
        channel->input.reset();
        channel->duplexInput = false;
        channel->duplexInputChannels = 0;
        channel->inputDeviceName = silentDeviceName();
        channel->inputError.clear();
        pruneUnusedCaptures(retiredCaptures);
    }
    releaseCapturesOffThread(std::move(retiredCaptures));
    retired.reset(); // joins the old reader thread, off the lock
    resetLatencyMeasurement();
    bumpStructureRevision();
    return error;
}

void AudioEngine::clearChannelPlayback(std::uint32_t channelId, bool restoreLiveInput) {
    std::shared_ptr<pluginrack::FilePlayer> retired;
    juce::String liveDevice;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr || channel->sourceKind != pluginrack::SourceKind::Recording) return;
        retired = std::move(channel->player);
        if (retired != nullptr) playbackGroup_.remove(*retired);
        channel->sourceKind = pluginrack::SourceKind::Hardware;
        channel->playbackFile.clear();
        channel->playbackLoop = false;
        channel->playbackError.clear();
        if (restoreLiveInput && !channel->sourceDeviceId.empty())
            liveDevice = juce::String(channel->sourceDeviceId);
    }
    retired.reset();
    bumpStructureRevision();
    if (liveDevice.isNotEmpty()) {
        // Reopen the device the strip listened to before the recording was
        // linked. The driver probe blocks, so it runs off the message thread.
        juce::Thread::launch([this, channelId, liveDevice] {
            reassignChannelInputDevice(channelId, liveDevice);
            juce::MessageManager::callAsync([this] { bumpStructureRevision(); });
        });
    }
}

AudioEngine::TransportState AudioEngine::getTransportState() const {
    TransportState t;
    const juce::ScopedLock lock(stateLock);
    const auto add = [&t](const auto& strip) {
        if (strip.player == nullptr) return;
        ++t.linked;
        if (strip.player->state() == pluginrack::FilePlayer::State::Playing) t.playing = true;
        if (t.linked == 1) {
            t.positionSeconds = strip.player->positionSeconds();
            t.loop = strip.playbackLoop;
        }
        t.lengthSeconds = juce::jmax(t.lengthSeconds, strip.player->lengthSeconds());
        t.underruns += strip.player->underrunCount();
    };
    for (const auto& channel : channels) add(*channel);
    for (const auto& bus : buses) add(*bus);
    return t;
}

void AudioEngine::seekAllLinked(double seconds) {
    // Pause, move every player to the same frame, then resume as one group so
    // the tracks never drift against each other.
    const bool wasPlaying = isAnyLinkedPlaying();
    if (wasPlaying) playbackGroup_.pauseAll();
    {
        const juce::ScopedLock lock(stateLock);
        const double clamped = juce::jmax(0.0, seconds);
        const auto seek = [clamped](const auto& strip) {
            if (strip.player != nullptr)
                strip.player->seek(static_cast<std::uint64_t>(clamped * strip.player->engineRate()));
        };
        for (const auto& channel : channels) seek(*channel);
        for (const auto& bus : buses) seek(*bus);
    }
    if (wasPlaying) playbackGroup_.playAll(2.0);
}

void AudioEngine::setAllLinkedLoop(bool loop) {
    {
        const juce::ScopedLock lock(stateLock);
        const auto apply = [loop](auto& strip) {
            strip.playbackLoop = loop;
            if (strip.player != nullptr) strip.player->setLoop(loop);
        };
        for (auto& channel : channels) apply(*channel);
        for (auto& bus : buses) apply(*bus);
    }
    bumpStructureRevision(); // saved with the scene
}

void AudioEngine::setChannelPlaybackLoop(std::uint32_t channelId, bool loop) {
    std::shared_ptr<pluginrack::FilePlayer> player;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr) return;
        channel->playbackLoop = loop;
        player = channel->player;
    }
    if (player != nullptr) player->setLoop(loop);
    bumpStructureRevision(); // the loop flag is saved with the scene
}

void AudioEngine::playChannelPlayback(std::uint32_t channelId) {
    if (auto player = findPlayer(channelId)) player->play();
}

void AudioEngine::pauseChannelPlayback(std::uint32_t channelId) {
    if (auto player = findPlayer(channelId)) player->pause();
}

void AudioEngine::stopChannelPlayback(std::uint32_t channelId) {
    if (auto player = findPlayer(channelId)) player->stop();
}

void AudioEngine::seekChannelPlayback(std::uint32_t channelId, double seconds) {
    if (auto player = findPlayer(channelId)) {
        const double clamped = juce::jmax(0.0, seconds);
        player->seek(static_cast<std::uint64_t>(clamped * player->engineRate()));
    }
}

AudioEngine::PlaybackState AudioEngine::getChannelPlaybackState(std::uint32_t channelId) const {
    PlaybackState state;
    std::shared_ptr<pluginrack::FilePlayer> player;
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& channel : channels) {
            if (channel->id != channelId) continue;
            state.isRecordingSource = channel->sourceKind == pluginrack::SourceKind::Recording;
            state.file = juce::String(channel->playbackFile);
            state.error = channel->playbackError;
            state.loop = channel->playbackLoop;
            player = channel->player;
            break;
        }
    }
    if (player != nullptr) {
        state.hasPlayer = true;
        state.state = player->state();
        state.positionSeconds = player->positionSeconds();
        state.lengthSeconds = player->lengthSeconds();
        state.underruns = player->underrunCount();
    }
    return state;
}

bool AudioEngine::playAllLinked() {
    // Seeks every member to a common position, waits for their rings, then
    // posts one command that all of them apply on the same render block.
    // Must not hold stateLock: render() needs it to make progress.
    return playbackGroup_.playAll(2.0);
}

void AudioEngine::pauseAllLinked() { playbackGroup_.pauseAll(); }

void AudioEngine::stopAllLinked() { playbackGroup_.stopAll(); }

int AudioEngine::getLinkedPlaybackCount() const {
    return static_cast<int>(playbackGroup_.size());
}

bool AudioEngine::isAnyLinkedPlaying() const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels)
        if (channel->player != nullptr && channel->player->isPlaying()) return true;
    for (const auto& bus : buses)
        if (bus->player != nullptr && bus->player->isPlaying()) return true;
    return false;
}

juce::Array<juce::File> AudioEngine::listRecordedTakes(int maxTakes) const {
    juce::Array<juce::File> takes;
    const juce::File root(recordFolder_);
    if (recordFolder_.isEmpty() || !root.isDirectory()) return takes;
    for (const auto& entry : juce::RangedDirectoryIterator(root, false, "*", juce::File::findDirectories)) {
        const auto name = entry.getFile().getFileName();
        // yyyymmdd_hhmmss, the folder MultiTrackRecorder::start() creates.
        bool match = name.length() == 15 && name[8] == '_';
        for (int i = 0; match && i < 15; ++i)
            if (i != 8 && !juce::CharacterFunctions::isDigit(name[i])) match = false;
        if (match) takes.add(entry.getFile());
    }
    std::sort(takes.begin(), takes.end(), [](const juce::File& a, const juce::File& b) {
        return a.getFileName() > b.getFileName();
    });
    if (takes.size() > maxTakes) takes.removeRange(maxTakes, takes.size() - maxTakes);
    return takes;
}

void AudioEngine::refreshPlaybackSources() {
    struct Job {
        std::uint32_t id = 0;
        juce::File file;
        bool bus = false;
    };
    std::vector<Job> jobs;
    double rate = 0.0;
    {
        const juce::ScopedLock lock(stateLock);
        rate = currentSampleRate;
        if (rate <= 0.0) return;
        const int want = static_cast<int>(std::lround(rate));
        // No player yet (a scene restore) and no recorded failure, or one
        // opened for another engine rate (a device reload changed it).
        const auto collect = [&jobs, want](const auto& strip, bool bus) {
            if (strip.playbackFile.empty()) return;
            const bool needs = strip.player != nullptr ? strip.player->engineRate() != want
                                                       : strip.playbackError.isEmpty();
            if (needs) jobs.push_back({strip.id, juce::File(juce::String(strip.playbackFile)), bus});
        };
        for (const auto& channel : channels)
            if (channel->sourceKind == pluginrack::SourceKind::Recording) collect(*channel, false);
        for (const auto& bus : buses) collect(*bus, true);
    }
    for (const auto& job : jobs) {
        juce::String error;
        std::shared_ptr<pluginrack::FilePlayer> fresh;
        if (!job.file.existsAsFile()) error = "File not found: " + job.file.getFullPathName();
        else fresh = openPlaybackPlayer(job.file, rate, error);
        if (error.isNotEmpty())
            juce::Logger::writeToLog("playback: " + error);

        std::shared_ptr<pluginrack::FilePlayer> retired;
        {
            const juce::ScopedLock lock(stateLock);
            const auto install = [&](auto& strip) {
                if (juce::File(juce::String(strip.playbackFile)) != job.file)
                    return; // the user chose something else meanwhile
                retired = std::move(strip.player);
                if (fresh != nullptr) {
                    fresh->setLoop(strip.playbackLoop);
                    if (retired != nullptr) {
                        // Carry the position and play state across a rate change.
                        const double seconds = retired->positionSeconds();
                        const bool wasPlaying = retired->isPlaying();
                        fresh->seek(static_cast<std::uint64_t>(seconds * fresh->engineRate()));
                        if (wasPlaying) fresh->play();
                    }
                    playbackGroup_.add(*fresh);
                }
                if (retired != nullptr) playbackGroup_.remove(*retired);
                strip.player = std::move(fresh);
                strip.playbackError = error;
            };
            if (job.bus) {
                for (auto& bus : buses)
                    if (bus->id == job.id) {
                        bus->playbackBuffer.setSize(2, kPlaybackMaxBlockFrames, false, true, true);
                        install(*bus);
                    }
            } else if (auto* channel = findChannel(job.id);
                       channel != nullptr && channel->sourceKind == pluginrack::SourceKind::Recording) {
                install(*channel);
            }
        }
        retired.reset();
    }
}
