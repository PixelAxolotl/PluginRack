#include "pluginrack/Recorder.h"
#include "pluginrack/RecordingScanner.h"
#include "pluginrack/Utf8Path.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <set>
#include <system_error>

namespace pluginrack {

namespace {

std::string lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool isReservedDeviceName(const std::string& name) {
    const std::string stem = lower(name.substr(0, name.find('.')));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return true;
    if (stem.size() == 4 && (stem.rfind("com", 0) == 0 || stem.rfind("lpt", 0) == 0) &&
        stem[3] >= '1' && stem[3] <= '9') {
        return true;
    }
    return false;
}

constexpr std::size_t kMaxNameBytes = 64;

std::string reasonSuffix(const StreamingWavWriter& writer) {
    return writer.lastError().empty() ? std::string() : " (" + writer.lastError() + ")";
}

// Keeps rollover part names from colliding with another track whose ordinary
// name looks like "<base>_part<N>", whatever its case or nesting.
std::vector<std::string> takeFileNames(const std::vector<std::string>& names) {
    std::vector<std::string> result = uniqueTrackNames(names);
    std::set<std::string> lowered;
    for (const auto& name : result) lowered.insert(lower(name));
    for (std::size_t i = 0; i < result.size(); ++i) {
        std::string base;
        int part = 1;
        if (!parseRecordingPartStem(lower(result[i]), base, part)) continue;
        const std::string original = result[i];
        lowered.erase(lower(original));
        for (int n = 2;; ++n) {
            const std::string candidate = original + "_" + std::to_string(n);
            if (lowered.insert(lower(candidate)).second) {
                result[i] = candidate;
                break;
            }
        }
    }
    return result;
}

} // namespace

std::string sanitizeTrackName(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (const char ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7F || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
            ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*') {
            out.push_back('_');
        } else {
            out.push_back(ch);
        }
    }
    // Trailing dots and spaces are stripped by Windows; leading ones are legal
    // but make hidden or confusing files.
    const auto first = out.find_first_not_of(" .");
    if (first == std::string::npos) {
        return "track";
    }
    out.erase(0, first);
    out.erase(out.find_last_not_of(" .") + 1);
    if (out.size() > kMaxNameBytes) {
        std::size_t cut = kMaxNameBytes;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0u) == 0x80u) {
            --cut; // never split a UTF-8 sequence
        }
        out.resize(cut);
        const auto last = out.find_last_not_of(" .");
        out.erase(last == std::string::npos ? 0 : last + 1);
    }
    if (out.empty()) {
        return "track";
    }
    if (isReservedDeviceName(out)) {
        out.insert(out.begin(), '_');
    }
    return out;
}

std::vector<std::string> uniqueTrackNames(const std::vector<std::string>& names) {
    std::vector<std::string> result;
    result.reserve(names.size());
    std::set<std::string> used;
    for (const std::string& raw : names) {
        const std::string base = sanitizeTrackName(raw);
        std::string candidate = base;
        for (int n = 2; used.count(lower(candidate)) != 0; ++n) {
            candidate = base + "_" + std::to_string(n);
        }
        used.insert(lower(candidate));
        result.push_back(candidate);
    }
    return result;
}

std::string takeFolderName(const std::tm& t) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d", t.tm_year + 1900,
                  t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    return buf;
}

std::uint64_t estimateBytesPerHour(int sampleRate, WavSampleFormat format, int numChannels) {
    return static_cast<std::uint64_t>(std::max(0, sampleRate)) *
           static_cast<std::uint64_t>(std::max(0, numChannels)) *
           static_cast<std::uint64_t>(StreamingWavWriter::bytesPerSample(format)) * 3600u;
}

std::uint64_t estimateBytesPerHour(int sampleRate, WavSampleFormat format,
                                   const std::vector<RecordTrackSpec>& tracks) {
    std::uint64_t total = 0;
    for (const auto& t : tracks) {
        total += estimateBytesPerHour(sampleRate, format, t.numChannels);
    }
    return total;
}

// ---- BlockRing ----------------------------------------------------------

// Frames per ring slot of a take.
constexpr int kRingSlotFrames = 128;
// A missing strip's silence is handed to the writer in steps of this size.
constexpr std::uint64_t kGapStepFrames = 48000;
constexpr std::size_t kSilenceFrames = 4096;
// Silence the writer adds to one track before the other tracks get their turn.
constexpr std::uint64_t kSilencePerRound = 16 * kSilenceFrames;

void BlockRing::allocate(int slotCount, int maxFrames, int numChannels) {
    slots_ = std::max(2, slotCount);
    maxFrames_ = std::max(1, maxFrames);
    channels_ = std::max(1, numChannels);
    data_.assign(static_cast<std::size_t>(slots_) * static_cast<std::size_t>(maxFrames_) *
                     static_cast<std::size_t>(channels_),
                 0.0f);
    meta_.assign(static_cast<std::size_t>(slots_), Slot{});
    head_.store(0);
    tail_.store(0);
    dropped_.store(0);
    pendingGap_ = 0;
}

bool BlockRing::push(const float* interleaved, int frames) noexcept {
    if (frames <= 0 || slots_ == 0) return true;
    // Split oversized blocks across slots; a block never exceeds the slot size.
    while (frames > maxFrames_) {
        if (!push(interleaved, maxFrames_)) {
            // The remainder is dropped too so the gap stays contiguous.
            pendingGap_ += static_cast<std::uint64_t>(frames - maxFrames_);
            dropped_.fetch_add(static_cast<std::uint64_t>(frames - maxFrames_),
                               std::memory_order_relaxed);
            return false;
        }
        interleaved += static_cast<std::size_t>(maxFrames_) * static_cast<std::size_t>(channels_);
        frames -= maxFrames_;
    }
    const std::uint64_t head = head_.load(std::memory_order_relaxed);
    const std::uint64_t tail = tail_.load(std::memory_order_acquire);
    if (head - tail >= static_cast<std::uint64_t>(slots_)) {
        pendingGap_ += static_cast<std::uint64_t>(frames);
        dropped_.fetch_add(static_cast<std::uint64_t>(frames), std::memory_order_relaxed);
        return false;
    }
    const auto index = static_cast<std::size_t>(head % static_cast<std::uint64_t>(slots_));
    float* dst = data_.data() + index * static_cast<std::size_t>(maxFrames_) *
                                    static_cast<std::size_t>(channels_);
    std::copy(interleaved,
              interleaved + static_cast<std::size_t>(frames) * static_cast<std::size_t>(channels_),
              dst);
    meta_[index].frames = frames;
    meta_[index].gapBefore = pendingGap_;
    pendingGap_ = 0;
    head_.store(head + 1, std::memory_order_release);
    return true;
}

bool BlockRing::pushGap() noexcept {
    if (pendingGap_ == 0 || slots_ == 0) return true;
    const std::uint64_t head = head_.load(std::memory_order_relaxed);
    if (head - tail_.load(std::memory_order_acquire) >= static_cast<std::uint64_t>(slots_)) {
        return false;
    }
    Slot& slot = meta_[static_cast<std::size_t>(head % static_cast<std::uint64_t>(slots_))];
    slot.frames = 0;
    slot.gapBefore = pendingGap_;
    pendingGap_ = 0;
    head_.store(head + 1, std::memory_order_release);
    return true;
}

bool BlockRing::peek(Block& out) const noexcept {
    const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
    if (tail == head_.load(std::memory_order_acquire)) return false;
    const auto index = static_cast<std::size_t>(tail % static_cast<std::uint64_t>(slots_));
    out.samples = data_.data() + index * static_cast<std::size_t>(maxFrames_) *
                                     static_cast<std::size_t>(channels_);
    out.frames = meta_[index].frames;
    out.gapBefore = meta_[index].gapBefore;
    return true;
}

void BlockRing::release() noexcept {
    tail_.store(tail_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

// ---- MultiTrackRecorder -------------------------------------------------

MultiTrackRecorder::StartResult MultiTrackRecorder::start(
    const std::string& baseFolder, const std::vector<RecordTrackSpec>& specs, int sampleRate,
    int maxBlockFrames, const RecordFormat& format, std::time_t now, double ringSeconds,
    std::uint64_t maxPartDataBytes) {
    StartResult result;
    if (state_.load() != State::Idle) {
        result.error = "Already recording.";
        return result;
    }
    if (specs.empty()) {
        result.error = "No tracks are armed.";
        return result;
    }
    if (baseFolder.empty() || sampleRate <= 0 || maxBlockFrames <= 0) {
        result.error = "Invalid record settings.";
        return result;
    }
    const std::uint64_t maxDataBytes =
        std::min(maxPartDataBytes, StreamingWavWriter::kDefaultMaxDataBytes);
    std::uint64_t framesPerPart = std::numeric_limits<std::uint64_t>::max();
    for (const auto& spec : specs) {
        const int channels = spec.numChannels >= 2 ? 2 : 1;
        const std::uint64_t frameBytes =
            static_cast<std::uint64_t>(channels) *
            static_cast<std::uint64_t>(StreamingWavWriter::bytesPerSample(format.sample));
        framesPerPart = std::min(framesPerPart, maxDataBytes / frameBytes);
    }
    if (maxDataBytes == 0 || framesPerPart == 0) {
        result.error = "Invalid record settings.";
        return result;
    }
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = utf8Path(baseFolder);
    fs::create_directories(base, ec);
    if (ec) {
        result.error = "Cannot create " + utf8String(base) + ": " + ec.message();
        return result;
    }
    const std::string folderStem = takeFolderName(local);
    fs::path folder;
    bool created = false;
    constexpr int kMaxFolderAttempts = 10000;
    for (int n = 1; n <= kMaxFolderAttempts; ++n) {
        const std::string name =
            n == 1 ? folderStem : folderStem + "_" + std::to_string(n);
        folder = base / utf8Path(name);
        ec.clear();
        if (fs::create_directory(folder, ec)) {
            created = true;
            break;
        }
        // Any existing entry is a name collision: try the next suffix.
        std::error_code statusEc;
        const auto status = fs::symlink_status(folder, statusEc);
        if (!statusEc && fs::exists(status)) continue;
        result.error = "Cannot create " + utf8String(folder);
        if (ec) result.error += ": " + ec.message();
        return result;
    }
    if (!created) {
        result.error = "Cannot create a unique take folder in " + utf8String(base);
        return result;
    }

    std::vector<std::string> rawNames;
    for (const auto& s : specs) rawNames.push_back(s.name);
    std::vector<std::string> names = takeFileNames(rawNames);

    std::vector<std::string> markedNames;
    markedNames.reserve(names.size());
    for (const auto& name : names) markedNames.push_back(name + ".wav");
    if (!writeTakeMarker(folder, markedNames)) {
        result.error = "Cannot write the take marker in " + utf8String(folder);
        std::error_code cleanupEc;
        fs::remove(folder, cleanupEc); // only our empty leaf; never recurse
        return result;
    }

    std::vector<std::unique_ptr<Track>> tracks;
    // Every pushed block takes at least one slot, whatever its length. Slots the
    // size of the largest block would hold only a fraction of a second at the
    // small blocks a live device uses, so keep them short: the ring splits a
    // longer block across several.
    const int slotFrames = std::min(kRingSlotFrames, maxBlockFrames);
    const int blockSlots = (maxBlockFrames + slotFrames - 1) / slotFrames;
    const int slots = std::max(
        8 * blockSlots, static_cast<int>(ringSeconds * sampleRate / static_cast<double>(slotFrames)));
    for (std::size_t i = 0; i < specs.size(); ++i) {
        auto track = std::make_unique<Track>();
        track->spec = specs[i];
        track->spec.numChannels = specs[i].numChannels >= 2 ? 2 : 1;
        track->ring.allocate(slots, slotFrames, track->spec.numChannels);
        track->scratch.assign(static_cast<std::size_t>(maxBlockFrames) *
                                  static_cast<std::size_t>(track->spec.numChannels),
                              0.0f);
        track->baseName = names[i];
        const std::string path = utf8String(folder / utf8Path(names[i] + ".wav"));
        const std::uint64_t partBytes =
            framesPerPart * static_cast<std::uint64_t>(track->spec.numChannels) *
            static_cast<std::uint64_t>(StreamingWavWriter::bytesPerSample(format.sample));
        if (!track->writer.open(path, track->spec.numChannels, sampleRate, format.sample,
                                partBytes)) {
            result.error = "Cannot write " + path + reasonSuffix(track->writer);
            // Take back what this call created, or every try would leave an
            // empty take in the list. The folder only goes when it is empty.
            std::vector<std::string> opened;
            for (const auto& t : tracks) opened.push_back(t->currentPath);
            tracks.clear(); // closes the files under their final names
            std::error_code cleanupEc;
            for (const auto& file : opened) fs::remove(utf8Path(file), cleanupEc);
            fs::remove(folder / kTakeMarkerFile, cleanupEc);
            fs::remove(folder, cleanupEc);
            return result;
        }
        track->currentPath = path;
        tracks.push_back(std::move(track));
    }

    tracks_ = std::move(tracks);
    fileNames_ = std::move(names);
    usedFileStems_.clear();
    for (const auto& name : fileNames_) usedFileStems_.insert(lower(name));
    {
        const std::lock_guard<std::mutex> lock(errorMutex_);
        lastError_.clear();
    }
    takeFolder_ = utf8String(folder);
    framesPerPart_ = framesPerPart;
    sampleRate_ = sampleRate;
    maxFrames_ = maxBlockFrames;
    diskError_.store(false);
    clock_.store(0);
    ++takeNumber_; // a pass that is under way belongs to no take
    silence_.assign(kSilenceFrames * 2, 0.0f);
    tap_.store(format.tap);
    sampleFormat_ = format.sample;
    state_.store(State::Recording, std::memory_order_release);
    thread_ = std::thread([this] { writerLoop(); });
    result.ok = true;
    result.folder = takeFolder_;
    return result;
}

bool MultiTrackRecorder::stop() {
    if (state_.load() != State::Recording) {
        return true;
    }
    state_.store(State::Stopping, std::memory_order_release);
    while (inPush_.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
    }
    if (thread_.joinable()) thread_.join();
    drainOnce(true); // blocks accepted before the state flip
    const std::uint64_t length = clock_.load(std::memory_order_relaxed);
    for (auto& tp : tracks_) {
        Track& t = *tp;
        // Frames dropped after the last accepted block, a missing strip and a
        // pass that was cut short still count toward the take length, so every
        // file ends at the same sample.
        catchUp(t, length);
        writeSilence(t, t.ring.takePendingGap());
        if (!t.writer.finalize()) {
            const std::string message =
                "Cannot finalize " + t.currentPath + reasonSuffix(t.writer);
            t.failed.store(true, std::memory_order_relaxed);
            recordError(message);
        }
        publishFrames(t);
    }
    const bool ok = !diskError_.load(std::memory_order_relaxed);
    state_.store(State::Idle, std::memory_order_release);
    return ok;
}

bool MultiTrackRecorder::enterAudio() noexcept {
    if (state_.load(std::memory_order_acquire) != State::Recording) return false;
    inPush_.fetch_add(1, std::memory_order_acq_rel);
    if (state_.load(std::memory_order_acquire) == State::Recording) return true;
    leaveAudio();
    return false;
}

void MultiTrackRecorder::catchUp(Track& track, std::uint64_t takeTime) noexcept {
    if (track.position >= takeTime) return;
    track.ring.addGap(takeTime - track.position);
    track.position = takeTime;
}

void MultiTrackRecorder::beginBlock(int frames) noexcept {
    passTake_ = 0;
    if (frames <= 0 || !enterAudio()) return;
    passTake_ = takeNumber_;
    passStart_ = clock_.fetch_add(static_cast<std::uint64_t>(frames), std::memory_order_relaxed);
    for (auto& t : tracks_) {
        // Hand the silence over as it grows: nobody waits for hours of it at the
        // end of the take or when the strip comes back.
        if (passStart_ - t->position < kGapStepFrames) continue;
        catchUp(*t, passStart_);
        t->ring.pushGap();
    }
    leaveAudio();
}

void MultiTrackRecorder::skipBlock(int frames) noexcept {
    if (frames <= 0 || !enterAudio()) return;
    clock_.fetch_add(static_cast<std::uint64_t>(frames), std::memory_order_relaxed);
    leaveAudio();
}

void MultiTrackRecorder::pushBlock(RecordSourceKind kind, std::uint32_t id, const float* left,
                                   const float* right, int frames) noexcept {
    if (left == nullptr || frames <= 0 || !enterAudio()) return;
    const int index = passTake_ == takeNumber_ ? trackIndexFor(kind, id) : -1;
    if (index >= 0) {
        Track& t = *tracks_[static_cast<std::size_t>(index)];
        if (t.position <= passStart_) { // else the pass is in the file already
            catchUp(t, passStart_);
            const int n = std::min(frames, maxFrames_);
            t.position += static_cast<std::uint64_t>(n);
            const float* r = right != nullptr ? right : left;
            if (t.spec.numChannels == 2) {
                for (int i = 0; i < n; ++i) {
                    t.scratch[static_cast<std::size_t>(i) * 2] = left[i];
                    t.scratch[static_cast<std::size_t>(i) * 2 + 1] = r[i];
                }
            } else {
                for (int i = 0; i < n; ++i) {
                    t.scratch[static_cast<std::size_t>(i)] = 0.5f * (left[i] + r[i]);
                }
            }
            float peak = t.peak.load(std::memory_order_relaxed);
            for (int i = 0; i < n; ++i) {
                peak = std::max(peak, std::max(std::fabs(left[i]), std::fabs(r[i])));
            }
            t.peak.store(peak, std::memory_order_relaxed);
            t.ring.push(t.scratch.data(), n);
        }
    }
    leaveAudio();
}

int MultiTrackRecorder::trackIndexFor(RecordSourceKind kind, std::uint32_t id) const noexcept {
    for (std::size_t i = 0; i < tracks_.size(); ++i) {
        if (tracks_[i]->spec.kind == kind && tracks_[i]->spec.id == id) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::uint64_t MultiTrackRecorder::droppedFrames() const noexcept {
    std::uint64_t total = 0;
    for (const auto& t : tracks_) total += t->ring.droppedFrames();
    return total;
}

float MultiTrackRecorder::takeTrackPeak(int track) noexcept {
    if (track < 0 || static_cast<std::size_t>(track) >= tracks_.size()) return 0.0f;
    return tracks_[static_cast<std::size_t>(track)]->peak.exchange(0.0f,
                                                                    std::memory_order_relaxed);
}

std::uint64_t MultiTrackRecorder::trackBytesWritten(int track) const noexcept {
    if (track < 0 || static_cast<std::size_t>(track) >= tracks_.size()) return 0;
    const Track& t = *tracks_[static_cast<std::size_t>(track)];
    return t.framesWritten.load(std::memory_order_relaxed) *
           static_cast<std::uint64_t>(t.spec.numChannels) *
           static_cast<std::uint64_t>(StreamingWavWriter::bytesPerSample(sampleFormat_));
}

std::uint64_t MultiTrackRecorder::droppedFrames(int track) const noexcept {
    if (track < 0 || static_cast<std::size_t>(track) >= tracks_.size()) return 0;
    return tracks_[static_cast<std::size_t>(track)]->ring.droppedFrames();
}

bool MultiTrackRecorder::trackFailed(int track) const noexcept {
    if (track < 0 || static_cast<std::size_t>(track) >= tracks_.size()) return false;
    return tracks_[static_cast<std::size_t>(track)]->failed.load(std::memory_order_relaxed);
}

std::string MultiTrackRecorder::lastError() const {
    const std::lock_guard<std::mutex> lock(errorMutex_);
    return lastError_;
}

void MultiTrackRecorder::recordError(const std::string& message) {
    const std::lock_guard<std::mutex> lock(errorMutex_);
    if (lastError_.empty()) lastError_ = message.empty() ? "Recording failed." : message;
    diskError_.store(true, std::memory_order_relaxed);
}

void MultiTrackRecorder::failTrack(Track& track, const std::string& message) {
    track.failed.store(true, std::memory_order_relaxed);
    recordError(message);
}

void MultiTrackRecorder::publishFrames(Track& track) {
    track.framesWritten.store(track.finalizedFrames + track.writer.framesWritten(),
                              std::memory_order_relaxed);
}

std::string MultiTrackRecorder::allocatePartStem(const std::string& base, int part) {
    const std::string first = recordingPartStem(base, part);
    if (usedFileStems_.insert(lower(first)).second) return first;
    for (int n = 2;; ++n) {
        const std::string candidate = first + "_" + std::to_string(n);
        if (usedFileStems_.insert(lower(candidate)).second) return candidate;
    }
}

bool MultiTrackRecorder::rollPart(Track& track) {
    if (!track.writer.finalize()) {
        failTrack(track, "Cannot finalize " + track.currentPath + reasonSuffix(track.writer));
        publishFrames(track);
        return false;
    }
    track.finalizedFrames += track.writer.framesWritten();
    ++track.partNumber;
    const std::string stem = allocatePartStem(track.baseName, track.partNumber);
    const std::string path = utf8String(utf8Path(takeFolder_) / utf8Path(stem + ".wav"));
    const std::uint64_t partBytes =
        framesPerPart_ * static_cast<std::uint64_t>(track.spec.numChannels) *
        static_cast<std::uint64_t>(StreamingWavWriter::bytesPerSample(sampleFormat_));
    if (!track.writer.open(path, track.spec.numChannels, sampleRate_, sampleFormat_, partBytes)) {
        failTrack(track, "Cannot write " + path + reasonSuffix(track.writer));
        publishFrames(track);
        return false;
    }
    track.currentPath = path;
    if (!registerTakeFileName(utf8Path(takeFolder_), stem + ".wav")) {
        recordError("Cannot update the take marker in " + takeFolder_ + " for " + stem + ".wav");
    }
    publishFrames(track);
    return true;
}

bool MultiTrackRecorder::writeFrames(Track& track, const float* interleaved,
                                     std::uint64_t frames) {
    const std::uint64_t channels = static_cast<std::uint64_t>(track.spec.numChannels);
    const float* data = interleaved;
    while (frames > 0) {
        if (track.failed.load(std::memory_order_relaxed)) return false;
        const std::uint64_t used = track.writer.framesWritten();
        if (used >= framesPerPart_) {
            if (!rollPart(track)) return false;
            continue;
        }
        const std::uint64_t room = framesPerPart_ - used;
        const std::uint64_t n = std::min(frames, room);
        if (!track.writer.append({data, static_cast<std::size_t>(n * channels)})) {
            failTrack(track, "Write failed: " + track.currentPath + reasonSuffix(track.writer));
            publishFrames(track);
            return false;
        }
        data += static_cast<std::size_t>(n * channels);
        frames -= n;
        publishFrames(track);
    }
    return true;
}

bool MultiTrackRecorder::writeSilence(Track& track, std::uint64_t frames) {
    while (frames > 0) {
        const auto n = std::min<std::uint64_t>(frames, kSilenceFrames);
        if (!writeFrames(track, silence_.data(), n)) return false;
        frames -= n;
    }
    return true;
}

bool MultiTrackRecorder::drainOnce(bool everything) {
    bool any = false;
    for (auto& tp : tracks_) {
        Track& t = *tp;
        std::uint64_t allowance =
            everything ? std::numeric_limits<std::uint64_t>::max() : kSilencePerRound;
        BlockRing::Block block;
        while (t.ring.peek(block)) {
            any = true;
            // A failed track only drains its ring; writeFrames recorded why.
            if (!t.failed.load(std::memory_order_relaxed)) {
                const std::uint64_t n = std::min(block.gapBefore - t.gapWritten, allowance);
                if (writeSilence(t, n)) {
                    t.gapWritten += n;
                    allowance -= n;
                    if (t.gapWritten < block.gapBefore) break; // the rest next round
                    writeFrames(t, block.samples, static_cast<std::uint64_t>(block.frames));
                }
            }
            t.gapWritten = 0;
            t.ring.release();
        }
    }
    return any;
}

void MultiTrackRecorder::writerLoop() {
    while (state_.load(std::memory_order_acquire) == State::Recording) {
        if (!drainOnce(false)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

} // namespace pluginrack
