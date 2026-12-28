// Recorded-track playback sources: choosing a file, transport, the sample-
// aligned group and the take list. The audio-thread half is one pull() in
// AudioEngine::render(); the decoding lives in core/ (FilePlayer, tested).

#include "AudioEngineInternal.h"

#include "DeviceNames.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <pluginrack/RecordingScanner.h>

namespace {

// Largest block the reader ring is sized for. pull() writes silence for a
// block beyond it, so this must cover any device block the clock can negotiate.
constexpr int kPlaybackMaxBlockFrames = 8192;

std::filesystem::path toFsPath(const juce::File& file) {
    return std::filesystem::path(std::wstring(file.getFullPathName().toWideCharPointer()));
}

juce::File toJuceFile(const std::filesystem::path& path) {
    return juce::File(juce::String(path.wstring().c_str()));
}

juce::File canonicalPlaybackFile(const juce::File& file) {
    if (file == juce::File()) return file;
    return toJuceFile(pluginrack::canonicalTrackFile(toFsPath(file)));
}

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

juce::String AudioEngine::setChannelPlaybackFile(std::uint32_t channelId, const juce::File& file) {
    if (file == juce::File()) {
        clearChannelPlayback(channelId);
        return {};
    }
    if (isOpeningDevices()) return "Audio devices are still starting up. Try again in a moment.";
    bool reopen = false;
    const auto error = linkPlaybackFile(channelId, file, reopen);
    if (reopen) reopenInputsAsync();
    return error;
}

juce::String AudioEngine::linkPlaybackFile(std::uint32_t channelId, const juce::File& file,
                                           bool& reopenLiveInputs) {
    double rate = 48000.0;
    {
        const juce::ScopedLock lock(stateLock);
        if (findChannel(channelId) == nullptr) return "The channel no longer exists.";
        if (currentSampleRate > 0.0) rate = currentSampleRate;
    }
    const juce::File target = canonicalPlaybackFile(file);

    // Disk IO happens here, outside stateLock, so a slow drive never starves
    // render(); only the swap below takes the lock.
    juce::String error;
    std::shared_ptr<pluginrack::FilePlayer> player;
    if (!target.existsAsFile()) error = "File not found: " + target.getFullPathName();
    else player = openPlaybackPlayer(target, rate, error);

    // A recorded track plays on one channel: assigning it elsewhere unlinks
    // the channel that had it.
    if (player != nullptr) {
        std::vector<std::pair<std::uint32_t, juce::String>> others;
        {
            const juce::ScopedLock lock(stateLock);
            for (const auto& other : channels) {
                if (other->id == channelId) continue;
                if (other->sourceKind != pluginrack::SourceKind::Recording ||
                    other->playbackFile.empty())
                    continue;
                others.emplace_back(other->id, juce::String(other->playbackFile));
            }
        }
        for (const auto& other : others) {
            if (canonicalPlaybackFile(juce::File(other.second))
                    .getFullPathName()
                    .equalsIgnoreCase(target.getFullPathName()))
                reopenLiveInputs |= unlinkPlayback(other.first, true);
        }
    }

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
        channel->playbackFile = target.getFullPathName().toStdString();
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
    // Reopen the device the strip listened to before the recording was linked,
    // through the owned/joined device job instead of a detached thread that
    // could outlive this engine.
    if (unlinkPlayback(channelId, restoreLiveInput)) reopenInputsAsync();
}

bool AudioEngine::unlinkPlayback(std::uint32_t channelId, bool restoreLiveInput) {
    std::shared_ptr<pluginrack::FilePlayer> retired;
    bool restoreInput = false;
    {
        const juce::ScopedLock lock(stateLock);
        auto* channel = findChannel(channelId);
        if (channel == nullptr || channel->sourceKind != pluginrack::SourceKind::Recording)
            return false;
        retired = std::move(channel->player);
        if (retired != nullptr) playbackGroup_.remove(*retired);
        channel->sourceKind = pluginrack::SourceKind::Hardware;
        channel->playbackFile.clear();
        channel->playbackLoop = false;
        channel->playbackError.clear();
        if (restoreLiveInput && !channel->sourceDeviceId.empty()) {
            const auto liveDevice = juce::String(channel->sourceDeviceId);
            if (!isSilentDeviceName(liveDevice)) {
                channel->inputDeviceName = liveDevice;
                channel->inputError.clear();
                restoreInput = true;
            }
        }
    }
    retired.reset();
    bumpStructureRevision();
    if (restoreInput) resetLatencyMeasurement();
    return restoreInput;
}

AudioEngine::TransportState AudioEngine::getTransportState() const {
    TransportState t;
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (channel->player == nullptr) continue;
        ++t.linked;
        const auto state = channel->player->state();
        if (state == pluginrack::FilePlayer::State::Playing) t.playing = true;
        if (t.linked == 1) {
            t.positionSeconds = channel->player->positionSeconds();
            t.loop = channel->playbackLoop;
        }
        t.lengthSeconds = juce::jmax(t.lengthSeconds, channel->player->lengthSeconds());
        t.underruns += channel->player->underrunCount();
    }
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
        for (const auto& channel : channels)
            if (channel->player != nullptr)
                channel->player->seek(static_cast<std::uint64_t>(clamped * channel->player->engineRate()));
    }
    if (wasPlaying) playbackGroup_.playAll(2.0);
}

void AudioEngine::setAllLinkedLoop(bool loop) {
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& channel : channels) {
            channel->playbackLoop = loop;
            if (channel->player != nullptr) channel->player->setLoop(loop);
        }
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

AudioEngine::PlayLinkResult AudioEngine::linkPlayTracks(
    const std::vector<std::pair<std::uint32_t, juce::File>>& tracks) {
    PlayLinkResult result;
    if (isOpeningDevices()) {
        result.errors.add("Audio devices are still starting up. Try again in a moment.");
        return result;
    }
    bool reopen = false;
    std::vector<std::pair<std::uint32_t, juce::String>> links;
    for (const auto& [id, file] : tracks) {
        const auto before = getChannelPlaybackState(id).file;
        const auto error = linkPlaybackFile(id, file, reopen);
        if (error.isEmpty()) ++result.linked;
        else result.errors.add(error);
        const auto held = getChannelPlaybackState(id).file;
        // A link that was there already, and not from a play, stays by hand.
        const bool fromPlay = std::find(playLinks_.begin(), playLinks_.end(),
                                        std::make_pair(id, held)) != playLinks_.end();
        if (held.isNotEmpty() && (held != before || fromPlay)) links.emplace_back(id, held);
    }
    if (result.linked > 0) {
        for (const auto& [id, file] : playLinks_) {
            const bool asked = std::any_of(tracks.begin(), tracks.end(), [id = id](const auto& track) {
                return track.first == id;
            });
            if (!asked && getChannelPlaybackState(id).file == file) reopen |= unlinkPlayback(id, true);
        }
        playLinks_ = std::move(links);
    }
    if (reopen) reopenInputsAsync();
    return result;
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
    return false;
}

namespace {

juce::Array<juce::File> findTakeFolders(const juce::String& recordFolder) {
    juce::Array<juce::File> takes;
    const juce::File root(recordFolder);
    if (recordFolder.isEmpty() || !root.isDirectory()) return takes;
    // Any folder holding WAV files is a take: the recorder adds "_2" to
    // a name already used, and the Record tab lets takes be renamed.
    // The listing brings each folder's time along; asking the disk again
    // for every comparison took most of the time.
    std::vector<std::pair<juce::Time, juce::File>> found;
    for (const auto& entry : juce::RangedDirectoryIterator(root, false, "*", juce::File::findDirectories)) {
        if (juce::Thread::currentThreadShouldExit()) break;
        const auto folder = entry.getFile();
        for (const auto& wav : juce::RangedDirectoryIterator(folder, false, "*.wav")) {
            juce::ignoreUnused(wav);
            found.emplace_back(entry.getModificationTime(), folder);
            break;
        }
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first
                                  : a.second.getFileName() > b.second.getFileName();
    });
    for (const auto& take : found) takes.add(take.second);
    return takes;
}

} // namespace

juce::Array<juce::File> AudioEngine::listRecordedTakes(int maxTakes) const {
    const auto now = juce::Time::getMillisecondCounter();
    const int ended = takesEnded_.load();
    if ((takeScanFolder_ != recordFolder_ || takeScanEnded_ != ended || takeScanTime_ == 0
         || now - takeScanTime_ > 2000)
        && takeScan_.start([folder = recordFolder_, ended] {
               return TakeList{folder, findTakeFolders(folder), ended};
           })) {
        takeScanFolder_ = recordFolder_;
        takeScanEnded_ = ended;
        takeScanTime_ = now;
    }
    const auto found = takeScan_.last();
    auto takes = found.folder == recordFolder_ ? found.takes : juce::Array<juce::File>();
    if (takes.size() > maxTakes) takes.removeRange(maxTakes, takes.size() - maxTakes);
    return takes;
}

bool AudioEngine::recordedTakesListed() const {
    const auto found = takeScan_.last();
    return found.folder == recordFolder_ && found.ended == takesEnded_.load();
}

void AudioEngine::refreshPlaybackSources() {
    struct Job {
        std::uint32_t id = 0;
        juce::File file;
        double seconds = 0.0;
        bool playing = false;
    };
    std::vector<Job> jobs;
    double rate = 0.0;
    {
        const juce::ScopedLock lock(stateLock);
        rate = currentSampleRate;
        if (rate <= 0.0) return;
        const int want = static_cast<int>(std::lround(rate));
        for (const auto& channel : channels) {
            if (channel->sourceKind != pluginrack::SourceKind::Recording
                || channel->playbackFile.empty())
                continue;
            // No player yet (a scene restore) and no recorded failure, or one
            // opened for another engine rate (a device reload changed it).
            const bool needs = channel->player != nullptr
                                   ? channel->player->engineRate() != want
                                   : channel->playbackError.isEmpty();
            if (!needs) continue;
            Job job{channel->id, juce::File(juce::String(channel->playbackFile))};
            if (channel->player != nullptr) {
                // All of them stop on this block: opening the files takes a
                // while, and the tracks of a take must go on in step.
                job.seconds = channel->player->positionSeconds();
                job.playing = channel->player->isPlaying();
                channel->player->pause();
            }
            jobs.push_back(std::move(job));
        }
    }
    std::vector<std::shared_ptr<pluginrack::FilePlayer>> resume;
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
            auto* channel = findChannel(job.id);
            if (channel == nullptr || channel->sourceKind != pluginrack::SourceKind::Recording
                || juce::File(juce::String(channel->playbackFile)) != job.file)
                continue; // the user chose something else meanwhile
            retired = std::move(channel->player);
            if (fresh != nullptr) {
                fresh->setLoop(channel->playbackLoop);
                // Carry the position and play state across a rate change.
                fresh->seek(static_cast<std::uint64_t>(std::llround(job.seconds * fresh->engineRate())));
                if (job.playing) resume.push_back(fresh);
                playbackGroup_.add(*fresh);
            }
            if (retired != nullptr) playbackGroup_.remove(*retired);
            channel->player = std::move(fresh);
            channel->playbackError = error;
        }
        retired.reset();
    }
    if (resume.empty()) return;
    const auto ready = [](const auto& player) { return player->isReady(); };
    for (int wait = 0; wait < 100 && !std::all_of(resume.begin(), resume.end(), ready); ++wait)
        juce::Thread::sleep(5);
    // render() cannot run in between, so they start on the same block.
    const juce::ScopedLock lock(stateLock);
    for (const auto& player : resume) player->play();
}
