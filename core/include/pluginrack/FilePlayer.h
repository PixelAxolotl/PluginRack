#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "pluginrack/WavReader.h"

namespace pluginrack {

// Synchronous, deterministic WAV source at a fixed output rate. It always
// produces stereo (a mono file feeds both sides). When the file's rate equals
// the output rate the samples pass through untouched; otherwise output frame n
// is the Catmull-Rom (cubic) interpolation of the file at exactly
// n * fileRate / outRate, computed from the absolute frame index, so the result
// never depends on how the reads are split into blocks and never drifts.
// There is no anti-alias filter: down-sampling by a large ratio folds energy
// above the new Nyquist back in.
//
// This is the one decoder behind both the live FilePlayer (reader thread) and
// the offline renderer (called inline), which is what makes a bounce match
// live playback sample for sample. Not thread safe; allocates while reading.
class WavFileStream {
public:
    // Opens a WAV and, when it is a part registered in its folder's take marker
    // and its base is listed and compatible, every listed part so the track
    // plays as one continuous stream.
    bool open(const std::string& path, double outRate, std::string* error = nullptr);
    void close();
    bool isOpen() const noexcept { return !parts_.empty(); }
    int fileRate() const noexcept { return info_.sampleRate; }
    int fileChannels() const noexcept { return info_.numChannels; }
    // Length in output-rate frames.
    std::uint64_t lengthFrames() const noexcept { return length_; }
    std::uint64_t position() const noexcept { return position_; }
    void seek(std::uint64_t outFrame) noexcept;
    // Writes up to `frames` stereo frames; returns how many (0 at the end).
    int read(float* left, float* right, int frames);

private:
    struct Part {
        std::unique_ptr<WavReader> reader;
        std::uint64_t start = 0; // source frame offset
        std::uint64_t frames = 0;
    };
    std::vector<Part> parts_;
    WavInfo info_;
    double ratio_ = 1.0; // file frames per output frame
    bool passthrough_ = true;
    std::uint64_t totalSourceFrames_ = 0;
    std::uint64_t length_ = 0;
    std::uint64_t position_ = 0;
    std::vector<float> raw_;
    std::vector<float> winL_;
    std::vector<float> winR_;
};

// A mono-layout strip plays one side. Folding the pair to their mean keeps a
// stereo file audible there (a mono file is unchanged: (x + x) / 2 == x) and is
// applied identically by the live engine and the offline renderer.
inline void foldToMono(float* left, float* right, int frames) noexcept {
    for (int i = 0; i < frames; ++i) {
        const float mean = 0.5f * (left[i] + right[i]);
        left[i] = mean;
        right[i] = mean;
    }
}

// Synchronous stand-in for FilePlayer: the offline renderer pulls the same
// decoded samples (same WavFileStream, same loop rule) inline, from frame 0,
// so a bounce matches live playback of an uninterrupted file exactly.
class OfflineFilePlayback {
public:
    bool open(const std::string& path, double outRate, bool loop, std::string* error = nullptr) {
        loop_ = loop;
        return stream_.open(path, outRate, error);
    }
    bool isOpen() const noexcept { return stream_.isOpen(); }
    // Fills `frames` frames; whatever the file cannot supply is silence.
    void render(float* left, float* right, int frames);

private:
    WavFileStream stream_;
    bool loop_ = false;
};

class PlaybackGroup;

// Plays one WAV file into a channel. A reader thread decodes (and resamples to
// the engine rate) into a pre-allocated single-producer / single-consumer ring
// of fixed slots; the audio thread only pops from it in pull(): no allocation,
// locks or disk access.
//
// The consumer keeps a play-time clock. Data that arrives after its time has
// passed is skipped and the gap is silence, counted as an underrun, so a late
// disk read never shifts a track against the others in a multitrack take.
// After a seek the consumer waits for the first block of the new position
// without advancing the clock (not an underrun) unless the start was
// group-triggered (see PlaybackGroup), where the clock runs from the trigger.
//
// So that the transport does not click, about 5 ms of the file go on fading out
// after a pause, stop or seek, and playback that starts anywhere but at frame 0
// fades in as long. From frame 0 the samples are the file's own.
//
// Transport calls are message-thread (play/pause/stop/seek/setLoop); pull() and
// the group hook are audio-thread. open()/close() must not overlap pull().
class FilePlayer {
public:
    enum class State { Stopped = 0, Playing = 1, Paused = 2, Ended = 3 };

    FilePlayer() = default;
    FilePlayer(const FilePlayer&) = delete;
    FilePlayer& operator=(const FilePlayer&) = delete;
    ~FilePlayer() { close(); }

    // Message thread. Opens the file, allocates the ring and starts the reader.
    // On failure the player stays closed (pull() writes silence).
    bool open(const std::string& path, int engineRate, int maxBlockFrames,
              std::string* error = nullptr, double ringSeconds = 2.0);
    void close();
    bool isOpen() const noexcept { return open_; }
    const std::string& path() const noexcept { return path_; }

    // Message thread transport. play() on an Ended player restarts from 0.
    void play();
    void pause();
    void stop(); // pause and rewind to 0
    void seek(std::uint64_t frame);
    void setLoop(bool loop) noexcept;
    bool loop() const noexcept { return loop_.load(std::memory_order_acquire); }

    State state() const noexcept {
        return static_cast<State>(state_.load(std::memory_order_acquire));
    }
    bool isPlaying() const noexcept { return state() == State::Playing; }
    std::uint64_t positionFrames() const noexcept {
        return position_.load(std::memory_order_acquire);
    }
    std::uint64_t lengthFrames() const noexcept { return length_; }
    double positionSeconds() const noexcept {
        return rate_ > 0 ? static_cast<double>(positionFrames()) / rate_ : 0.0;
    }
    double lengthSeconds() const noexcept {
        return rate_ > 0 ? static_cast<double>(length_) / rate_ : 0.0;
    }
    int engineRate() const noexcept { return rate_; }
    // True once the reader has prefilled the ring for the latest seek.
    bool isReady() const noexcept;
    // Blocks (or fragments of one) that found no data in time, and the frames
    // of silence they cost, while playing.
    std::uint64_t underrunCount() const noexcept {
        return underruns_.load(std::memory_order_relaxed);
    }
    std::uint64_t underrunFrames() const noexcept {
        return underrunFrames_.load(std::memory_order_relaxed);
    }

    // Slots decoded and waiting (including stale ones not yet retired).
    std::size_t queuedSlots() const noexcept {
        return static_cast<std::size_t>(head_.load(std::memory_order_acquire) -
                                        tail_.load(std::memory_order_acquire));
    }
    // Diagnostics / tests: stops the reader thread from decoding further, as a
    // stalled disk would, so underrun behaviour can be provoked on demand.
    void holdReader(bool hold) noexcept { hold_.store(hold, std::memory_order_release); }

    // Audio thread. Overwrites both outputs with `frames` frames (silence when
    // not playing). frames must not exceed the open() block size.
    void pull(float* left, float* right, int frames) noexcept;

    // Audio thread, optional. Joins a PlaybackGroup (see PlaybackGroup).
    void setGroup(PlaybackGroup* group) noexcept;

    static constexpr int kSlotFrames = 1024;

private:
    friend class PlaybackGroup;
    struct Slot {
        std::uint32_t gen = 0;
        bool eos = false;
        bool wraps = false; // a looping file starts over with this slot
        int frames = 0;
        std::uint64_t t0 = 0;      // play-time frame of the slot's first sample
        std::uint64_t filePos = 0; // file position of its first sample
    };

    void readerLoop();
    void requestSeek(std::uint64_t frame) noexcept;
    void syncGeneration(std::uint32_t gen) noexcept;
    void captureTail() noexcept;
    float* slotLeft(std::size_t index) noexcept {
        return data_.data() + index * 2 * static_cast<std::size_t>(kSlotFrames);
    }
    void applyGroupCommand(std::uint64_t latched) noexcept;

    // Shared state.
    std::atomic<int> state_{static_cast<int>(State::Stopped)};
    std::atomic<bool> loop_{false};
    std::atomic<bool> strict_{false};
    std::atomic<bool> quit_{false};
    std::atomic<bool> readerAtEnd_{false}; // end marker queued
    std::atomic<bool> hold_{false};
    std::atomic<std::uint32_t> gen_{0};
    std::atomic<std::uint32_t> readyGen_{0xFFFFFFFFu};
    std::atomic<std::uint64_t> seekTarget_{0};
    std::atomic<std::uint64_t> position_{0};
    std::atomic<std::uint64_t> underruns_{0};
    std::atomic<std::uint64_t> underrunFrames_{0};
    std::atomic<std::uint64_t> head_{0};
    std::atomic<std::uint64_t> tail_{0};
    std::atomic<PlaybackGroup*> group_{nullptr};

    // Ring (allocated in open()).
    std::vector<float> data_;
    std::vector<Slot> meta_;
    std::size_t slots_ = 0;
    std::size_t prefillSlots_ = 1;

    // Consumer-only (audio thread).
    std::uint32_t consumerGen_ = 0;
    std::uint64_t playTime_ = 0;
    bool gotData_ = false;
    std::uint64_t appliedGroupSeq_ = 0;
    // Four rows of fadeFrames_: the fading tail (left, right), then scratch.
    std::vector<float> fade_;
    int fadeFrames_ = 1;
    int tailPos_ = 0;
    int tailLen_ = 0;
    int fadeInPos_ = -1;    // -1 until the first sample of a start is known
    bool sounding_ = false; // the last block ended on the file, not on silence

    std::unique_ptr<WavFileStream> stream_;
    std::thread thread_;
    std::string path_;
    std::uint64_t length_ = 0;
    int rate_ = 0;
    int maxBlock_ = 0;
    bool open_ = false;
};

// Starts, pauses and stops several players on exactly the same render block,
// so a multitrack take stays sample-aligned. The engine calls beginBlock()
// once at the top of each render pass; every member applies the command the
// group latched there, so no member can see it a block before another.
class PlaybackGroup {
public:
    PlaybackGroup() = default;
    PlaybackGroup(const PlaybackGroup&) = delete;
    PlaybackGroup& operator=(const PlaybackGroup&) = delete;
    ~PlaybackGroup();

    // Message thread; the audio thread must not be rendering the player while
    // it is added or removed (the engine holds its render lock).
    void add(FilePlayer& player);
    void remove(FilePlayer& player);
    std::size_t size() const;

    // Message thread. Pauses every member, seeks them all to `fromFrame`, waits
    // up to `timeoutSeconds` for every ring to prefill, then starts them on the
    // same block. Returns false when a member was not ready in time (they still
    // start together; a late member plays silence for what it missed).
    bool playAll(std::uint64_t fromFrame, double timeoutSeconds = 1.0);
    // Resumes from the first member's position (0 when it has ended).
    bool playAll(double timeoutSeconds = 1.0);
    void pauseAll();
    void stopAll();
    // Seeks every member (they keep their paused/stopped state).
    void seekAll(std::uint64_t frame);

    // Audio thread, once per render pass before any member's pull().
    void beginBlock() noexcept {
        latched_ = pending_.load(std::memory_order_acquire);
    }
    std::uint64_t latched() const noexcept { return latched_; }
    std::uint64_t pendingCommand() const noexcept {
        return pending_.load(std::memory_order_acquire);
    }

    enum class Action : std::uint64_t { None = 0, Play = 1, Pause = 2, Stop = 3 };

private:
    void post(Action action);

    mutable std::mutex mutex_;
    std::vector<FilePlayer*> members_;
    std::atomic<std::uint64_t> pending_{0}; // (sequence << 8) | action
    std::uint64_t latched_ = 0;             // audio thread only
};

} // namespace pluginrack
