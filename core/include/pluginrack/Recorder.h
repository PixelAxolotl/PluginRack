#pragma once

#include <atomic>
#include <cstdint>
#include <ctime>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "pluginrack/StreamingWav.h"

namespace pluginrack {

enum class RecordTapPoint { PreFader, PostFader };
enum class RecordSourceKind { Channel, Bus, Output };

struct RecordFormat {
    WavSampleFormat sample = WavSampleFormat::Pcm24;
    RecordTapPoint tap = RecordTapPoint::PreFader;
};

// One armed track. `id` is the strip id from the scene; the list is copied
// when recording starts and never changes during the take.
struct RecordTrackSpec {
    RecordSourceKind kind = RecordSourceKind::Channel;
    std::uint32_t id = 0;
    std::string name;
    int numChannels = 1; // 1 records (L+R)/2, 2 records L/R
};

// Replaces characters Windows and POSIX refuse in a file name, avoids the
// reserved device names and caps the length. Never returns an empty string.
std::string sanitizeTrackName(const std::string& name);
// Sanitizes every name and makes them unique (case-insensitively) by
// appending _2, _3, ... in order.
std::vector<std::string> uniqueTrackNames(const std::vector<std::string>& names);
// "yyyymmdd_hhmmss" for the take folder.
std::string takeFolderName(const std::tm& localTime);
// WAV bytes written per hour for one track.
std::uint64_t estimateBytesPerHour(int sampleRate, WavSampleFormat format, int numChannels);
std::uint64_t estimateBytesPerHour(int sampleRate, WavSampleFormat format,
                                   const std::vector<RecordTrackSpec>& tracks);

// Lock-free single-producer / single-consumer ring of fixed-size block slots.
// The audio thread is the producer, the writer thread the consumer. A block
// that finds no free slot is dropped and its frame count rides on the next
// accepted slot as `gapBefore`, so the writer fills the hole with silence and
// every track of a take stays sample-aligned. addGap() leaves such a hole on
// purpose, for a strip that has nothing to record.
class BlockRing {
public:
    void allocate(int slotCount, int maxFrames, int numChannels);
    // Producer. `interleaved` holds frames * numChannels samples.
    // Returns false when the block was dropped.
    bool push(const float* interleaved, int frames) noexcept;
    void addGap(std::uint64_t frames) noexcept { pendingGap_ += frames; }
    // Hands the pending gap over in a slot of its own; it stays pending when
    // there is no free slot.
    bool pushGap() noexcept;
    struct Block {
        const float* samples = nullptr;
        int frames = 0;
        std::uint64_t gapBefore = 0;
    };
    // Consumer. The pointer stays valid until release().
    bool peek(Block& out) const noexcept;
    void release() noexcept;
    std::uint64_t droppedFrames() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }
    // Only after the producer has stopped.
    std::uint64_t takePendingGap() noexcept { auto g = pendingGap_; pendingGap_ = 0; return g; }
    int slotCount() const noexcept { return slots_; }
    int numChannels() const noexcept { return channels_; }

private:
    struct Slot {
        int frames = 0;
        std::uint64_t gapBefore = 0;
    };
    std::vector<float> data_;
    std::vector<Slot> meta_;
    int slots_ = 0;
    int maxFrames_ = 0;
    int channels_ = 1;
    std::atomic<std::uint64_t> head_{0}; // next slot to write
    std::atomic<std::uint64_t> tail_{0}; // next slot to read
    std::atomic<std::uint64_t> dropped_{0};
    std::uint64_t pendingGap_ = 0; // producer-only
};

class MultiTrackRecorder {
public:
    MultiTrackRecorder() = default;
    MultiTrackRecorder(const MultiTrackRecorder&) = delete;
    MultiTrackRecorder& operator=(const MultiTrackRecorder&) = delete;
    ~MultiTrackRecorder() { stop(); }

    struct StartResult {
        bool ok = false;
        std::string error;
        std::string folder;
    };
    // Message thread. Creates `<baseFolder>/<yyyymmdd_hhmmss>/`, opens one WAV
    // per track and starts the writer thread. Not callable while recording.
    // Ring memory is allocated here, never on the audio thread.
    StartResult start(const std::string& baseFolder, const std::vector<RecordTrackSpec>& tracks,
                      int sampleRate, int maxBlockFrames, const RecordFormat& format,
                      std::time_t now, double ringSeconds = 4.0,
                      std::uint64_t maxPartDataBytes =
                          StreamingWavWriter::kDefaultMaxDataBytes);
    // Message thread. Drains the rings, finalizes and renames every file.
    // Returns false if any file failed to finalize. Safe to call when idle.
    bool stop();

    bool isRecording() const noexcept {
        return state_.load(std::memory_order_acquire) == State::Recording;
    }
    // Audio thread, once at the top of a render pass, before its pushBlock()
    // calls. This is the clock of the take: it decides for all tracks at once
    // whether the block belongs to the take, and a track whose strip is missing
    // (a scene without it) gets silence for that time, so its later audio is
    // not pulled forward against the other tracks.
    void beginBlock(int frames) noexcept;
    // Any audio thread. Stands in for a render pass that could not run: the
    // block is silence on every track.
    void skipBlock(int frames) noexcept;
    // Audio thread. Wait-free, allocation-free. Routes one stereo block to the
    // track for (kind, id); ignores strips that are not armed. `right` may be
    // null for a mono source.
    void pushBlock(RecordSourceKind kind, std::uint32_t id, const float* left,
                   const float* right, int frames) noexcept;
    // Index into the take's track list, or -1. Read-only during a take.
    int trackIndexFor(RecordSourceKind kind, std::uint32_t id) const noexcept;
    RecordTapPoint tapPoint() const noexcept { return tap_.load(std::memory_order_relaxed); }

    std::uint64_t droppedFrames() const noexcept;
    std::uint64_t droppedFrames(int track) const noexcept;
    bool hadDiskError() const noexcept { return diskError_.load(std::memory_order_relaxed); }
    bool trackFailed(int track) const noexcept;
    // First write/finalize error of the current (or last) take, or empty.
    std::string lastError() const;
    std::uint64_t elapsedFrames() const noexcept {
        return clock_.load(std::memory_order_relaxed);
    }
    int sampleRate() const noexcept { return sampleRate_; }
    std::string takeFolder() const { return takeFolder_; }
    // The take's resolved file names (without extension), in track order.
    const std::vector<std::string>& trackFileNames() const noexcept { return fileNames_; }
    std::size_t trackCount() const noexcept { return tracks_.size(); }
    // Message thread only (the track list is replaced by start()). The take's
    // tracks stay readable after stop() until the next start().
    const RecordTrackSpec& trackSpec(int track) const noexcept {
        return tracks_[static_cast<std::size_t>(track)]->spec;
    }
    // Peak (0..1) of the audio pushed to the track since the last call; the
    // call resets it, so a UI timer reads one decaying-peak value per tick.
    float takeTrackPeak(int track) noexcept;
    // WAV bytes the writer thread has flushed to the track's file so far,
    // headers excluded. Zero for an out-of-range index.
    std::uint64_t trackBytesWritten(int track) const noexcept;

private:
    enum class State { Idle, Recording, Stopping };
    struct Track {
        RecordTrackSpec spec;
        BlockRing ring;
        StreamingWavWriter writer;
        std::vector<float> scratch; // audio-thread interleave buffer
        std::uint64_t position = 0; // audio thread: take time covered so far
        std::uint64_t gapWritten = 0; // writer thread: part of the front slot's gap
        std::string baseName;
        std::string currentPath;
        int partNumber = 1;
        std::uint64_t finalizedFrames = 0; // frames in earlier parts
        std::atomic<bool> failed{false};
        std::atomic<float> peak{0.0f};              // audio thread max, UI reset
        std::atomic<std::uint64_t> framesWritten{0}; // cumulative, writer thread -> UI
    };
    // Keeps stop() out while an audio thread works on the rings. False when no
    // take is recording; every true is matched by leaveAudio().
    bool enterAudio() noexcept;
    void leaveAudio() noexcept { inPush_.fetch_sub(1, std::memory_order_acq_rel); }
    // Moves a track that is behind up to `takeTime` with silence.
    static void catchUp(Track& track, std::uint64_t takeTime) noexcept;
    void writerLoop();
    bool drainOnce(bool everything);
    bool writeSilence(Track& track, std::uint64_t frames);
    bool writeFrames(Track& track, const float* interleaved, std::uint64_t frames);
    bool rollPart(Track& track);
    void failTrack(Track& track, const std::string& message);
    void recordError(const std::string& message);
    void publishFrames(Track& track);
    std::string allocatePartStem(const std::string& base, int part);

    std::atomic<State> state_{State::Idle};
    std::atomic<int> inPush_{0};
    std::atomic<RecordTapPoint> tap_{RecordTapPoint::PreFader};
    std::atomic<bool> diskError_{false};
    std::atomic<std::uint64_t> clock_{0}; // frames of the take so far
    std::uint64_t takeNumber_ = 0;        // written while no take is recording
    std::uint64_t passTake_ = 0;          // audio thread: take of the current pass
    std::uint64_t passStart_ = 0;         // audio thread: take time of the pass
    std::vector<float> silence_;          // writer thread
    std::vector<std::unique_ptr<Track>> tracks_;
    std::vector<std::string> fileNames_;
    std::thread thread_;
    std::string takeFolder_;
    std::set<std::string> usedFileStems_;
    mutable std::mutex errorMutex_;
    std::string lastError_;
    std::uint64_t framesPerPart_ = 0;
    int sampleRate_ = 48000;
    WavSampleFormat sampleFormat_ = WavSampleFormat::Pcm24;
    int maxFrames_ = 0;
};

} // namespace pluginrack
