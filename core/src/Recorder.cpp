#include "pluginrack/Recorder.h"
#include "pluginrack/RecordingScanner.h"
#include "pluginrack/Utf8Path.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <filesystem>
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

// Only non-recursive cleanup of files this start created inside its exclusive
// leaf folder; any unexpected content leaves the folder in place.
void removeOwnTakeFiles(const std::filesystem::path& folder,
                        const std::vector<std::string>& names) {
    std::error_code ec;
    std::filesystem::remove(folder / std::filesystem::path(kTakeMarkerFile), ec);
    for (const auto& name : names) {
        ec.clear();
        std::filesystem::remove(folder / utf8Path(name + ".wav"), ec);
        ec.clear();
        std::filesystem::remove(folder / utf8Path(name + ".wav.part"), ec);
    }
    ec.clear();
    std::filesystem::remove(folder, ec);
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
    int maxBlockFrames, const RecordFormat& format, std::time_t now, double ringSeconds) {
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
    std::vector<std::string> names = uniqueTrackNames(rawNames);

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
    const int slots = std::max(
        8, static_cast<int>(ringSeconds * sampleRate / static_cast<double>(maxBlockFrames)));
    for (std::size_t i = 0; i < specs.size(); ++i) {
        auto track = std::make_unique<Track>();
        track->spec = specs[i];
        track->spec.numChannels = specs[i].numChannels >= 2 ? 2 : 1;
        track->ring.allocate(slots, maxBlockFrames, track->spec.numChannels);
        track->scratch.assign(static_cast<std::size_t>(maxBlockFrames) *
                                  static_cast<std::size_t>(track->spec.numChannels),
                              0.0f);
        const std::string path = utf8String(folder / utf8Path(names[i] + ".wav"));
        if (!track->writer.open(path, track->spec.numChannels, sampleRate, format.sample)) {
            result.error = "Cannot write " + path;
            tracks.clear(); // writers finalize and leave empty files
            removeOwnTakeFiles(folder, names);
            return result;
        }
        tracks.push_back(std::move(track));
    }

    tracks_ = std::move(tracks);
    fileNames_ = std::move(names);
    takeFolder_ = utf8String(folder);
    sampleRate_ = sampleRate;
    maxFrames_ = maxBlockFrames;
    diskError_.store(false);
    elapsed_.store(0);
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
    drainOnce(); // blocks accepted before the state flip
    bool ok = !diskError_.load();
    for (auto& t : tracks_) {
        // Frames dropped after the last accepted block still count toward the
        // take length, so every file ends at the same sample.
        std::uint64_t gap = t->ring.takePendingGap();
        t->drain.assign(4096 * static_cast<std::size_t>(t->spec.numChannels), 0.0f);
        while (gap > 0 && !t->failed.load()) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(gap, 4096));
            if (!t->writer.append({t->drain.data(), n * static_cast<std::size_t>(t->spec.numChannels)})) {
                ok = false;
            }
            gap -= n;
        }
        t->framesWritten.store(t->writer.framesWritten(), std::memory_order_relaxed);
        ok = t->writer.finalize() && ok;
    }
    state_.store(State::Idle, std::memory_order_release);
    return ok;
}

void MultiTrackRecorder::pushBlock(RecordSourceKind kind, std::uint32_t id, const float* left,
                                   const float* right, int frames) noexcept {
    if (state_.load(std::memory_order_acquire) != State::Recording) return;
    inPush_.fetch_add(1, std::memory_order_acq_rel);
    if (state_.load(std::memory_order_acquire) == State::Recording && left != nullptr &&
        frames > 0) {
        const int index = trackIndexFor(kind, id);
        if (index >= 0) {
            Track& t = *tracks_[static_cast<std::size_t>(index)];
            const int n = std::min(frames, maxFrames_);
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
            if (index == 0) {
                elapsed_.fetch_add(static_cast<std::uint64_t>(frames), std::memory_order_relaxed);
            }
        }
    }
    inPush_.fetch_sub(1, std::memory_order_acq_rel);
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

bool MultiTrackRecorder::drainOnce() {
    bool any = false;
    for (auto& tp : tracks_) {
        Track& t = *tp;
        BlockRing::Block block;
        while (t.ring.peek(block)) {
            any = true;
            if (!t.failed.load(std::memory_order_relaxed)) {
                bool ok = true;
                if (block.gapBefore > 0) {
                    // Silence for the dropped span, in bounded chunks.
                    const std::size_t chunkFrames = 4096;
                    t.drain.assign(chunkFrames * static_cast<std::size_t>(t.spec.numChannels),
                                   0.0f);
                    std::uint64_t left = block.gapBefore;
                    while (left > 0 && ok) {
                        const auto n = static_cast<std::size_t>(
                            std::min<std::uint64_t>(left, chunkFrames));
                        ok = t.writer.append(
                            {t.drain.data(), n * static_cast<std::size_t>(t.spec.numChannels)});
                        left -= n;
                    }
                }
                if (ok) {
                    ok = t.writer.append(
                        {block.samples, static_cast<std::size_t>(block.frames) *
                                            static_cast<std::size_t>(t.spec.numChannels)});
                }
                t.framesWritten.store(t.writer.framesWritten(), std::memory_order_relaxed);
                if (!ok) {
                    t.failed.store(true);
                    diskError_.store(true);
                }
            }
            t.ring.release();
        }
    }
    return any;
}

void MultiTrackRecorder::writerLoop() {
    while (state_.load(std::memory_order_acquire) == State::Recording) {
        if (!drainOnce()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

} // namespace pluginrack
