#include "pluginrack/FilePlayer.h"
#include "pluginrack/RecordingScanner.h"
#include "pluginrack/Utf8Path.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <system_error>

namespace pluginrack {

namespace {

std::vector<std::string> wavSequencePaths(const std::string& path) {
    std::vector<std::string> paths;
    for (const auto& part : logicalTrackFiles(utf8Path(path))) {
        paths.push_back(utf8String(part));
    }
    if (paths.empty()) paths.push_back(path);
    return paths;
}

} // namespace

// ---------------------------------------------------------------------------
// WavFileStream

bool WavFileStream::open(const std::string& path, double outRate, std::string* error) {
    close();
    if (!(outRate > 0.0)) {
        if (error != nullptr) *error = "invalid output rate";
        return false;
    }
    for (const std::string& partPath : wavSequencePaths(path)) {
        auto reader = std::make_unique<WavReader>();
        std::string partError;
        if (!reader->open(partPath, &partError)) {
            if (parts_.empty()) {
                if (error != nullptr) *error = partError;
                close();
                return false;
            }
            break;
        }
        const WavInfo& info = reader->info();
        if (parts_.empty()) {
            info_ = info;
        } else if (info.numChannels != info_.numChannels ||
                   info.sampleRate != info_.sampleRate ||
                   info.bitsPerSample != info_.bitsPerSample || info.isFloat != info_.isFloat) {
            break; // a same-named sibling in another format is a separate track
        }
        Part part;
        part.start = totalSourceFrames_;
        part.frames = info.numFrames;
        part.reader = std::move(reader);
        totalSourceFrames_ += part.frames;
        parts_.push_back(std::move(part));
    }
    if (parts_.empty()) {
        if (error != nullptr) *error = "cannot open file";
        close();
        return false;
    }
    const double fileRate = static_cast<double>(info_.sampleRate);
    passthrough_ = (fileRate == outRate);
    ratio_ = fileRate / outRate;
    length_ = passthrough_
                  ? totalSourceFrames_
                  : static_cast<std::uint64_t>(
                        std::floor(static_cast<double>(totalSourceFrames_) / ratio_));
    position_ = 0;
    return true;
}

void WavFileStream::close() {
    parts_.clear();
    info_ = WavInfo{};
    totalSourceFrames_ = 0;
    length_ = 0;
    position_ = 0;
}

void WavFileStream::seek(std::uint64_t outFrame) noexcept {
    position_ = std::min(outFrame, length_);
}

int WavFileStream::read(float* left, float* right, int frames) {
    if (parts_.empty() || frames <= 0 || position_ >= length_) {
        return 0;
    }
    const int count = static_cast<int>(
        std::min<std::uint64_t>(static_cast<std::uint64_t>(frames), length_ - position_));
    const std::size_t channels = static_cast<std::size_t>(info_.numChannels);

    const auto fetch = [&](std::uint64_t first, std::size_t n) {
        raw_.assign(n * channels, 0.0f);
        std::size_t done = 0;
        while (done < n) {
            const std::uint64_t src = first + done;
            if (src >= totalSourceFrames_) break;
            std::size_t partIndex = 0;
            while (partIndex < parts_.size() &&
                   src >= parts_[partIndex].start + parts_[partIndex].frames) {
                ++partIndex;
            }
            if (partIndex >= parts_.size()) break;
            const Part& part = parts_[partIndex];
            const std::uint64_t offset = src - part.start;
            const std::size_t want = static_cast<std::size_t>(
                std::min<std::uint64_t>(n - done, part.frames - offset));
            part.reader->seek(offset);
            const std::size_t got = part.reader->read(raw_.data() + done * channels, want);
            if (got == 0) break;
            done += got;
        }
    };

    if (passthrough_) {
        fetch(position_, static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) {
            const auto k = static_cast<std::size_t>(i);
            left[i] = raw_[k * channels];
            right[i] = channels == 2 ? raw_[k * channels + 1] : raw_[k * channels];
        }
        position_ += static_cast<std::uint64_t>(count);
        return count;
    }

    const auto sourceIndex = [&](std::uint64_t outFrame) {
        return static_cast<std::int64_t>(std::floor(static_cast<double>(outFrame) * ratio_));
    };
    const std::int64_t last = static_cast<std::int64_t>(totalSourceFrames_) - 1;
    const std::int64_t lo = std::clamp<std::int64_t>(sourceIndex(position_) - 1, 0, last);
    const std::int64_t hi = std::clamp<std::int64_t>(
        sourceIndex(position_ + static_cast<std::uint64_t>(count) - 1) + 2, 0, last);
    const auto span = static_cast<std::size_t>(hi - lo + 1);
    fetch(static_cast<std::uint64_t>(lo), span);
    winL_.resize(span);
    winR_.resize(span);
    for (std::size_t i = 0; i < span; ++i) {
        winL_[i] = raw_[i * channels];
        winR_[i] = channels == 2 ? raw_[i * channels + 1] : raw_[i * channels];
    }
    const auto at = [&](const std::vector<float>& w, std::int64_t index) {
        const std::int64_t clamped = std::clamp<std::int64_t>(index, 0, last);
        return static_cast<double>(w[static_cast<std::size_t>(clamped - lo)]);
    };
    const auto cubic = [](double y0, double y1, double y2, double y3, double t) {
        return 0.5 * ((2.0 * y1) + (-y0 + y2) * t + (2.0 * y0 - 5.0 * y1 + 4.0 * y2 - y3) * t * t +
                      (-y0 + 3.0 * y1 - 3.0 * y2 + y3) * t * t * t);
    };
    for (int i = 0; i < count; ++i) {
        const double p = static_cast<double>(position_ + static_cast<std::uint64_t>(i)) * ratio_;
        const auto base = static_cast<std::int64_t>(std::floor(p));
        const double t = p - static_cast<double>(base);
        left[i] = static_cast<float>(cubic(at(winL_, base - 1), at(winL_, base), at(winL_, base + 1),
                                           at(winL_, base + 2), t));
        right[i] = static_cast<float>(cubic(at(winR_, base - 1), at(winR_, base), at(winR_, base + 1),
                                            at(winR_, base + 2), t));
    }
    position_ += static_cast<std::uint64_t>(count);
    return count;
}

// ---------------------------------------------------------------------------
// OfflineFilePlayback

void OfflineFilePlayback::render(float* left, float* right, int frames) {
    int done = 0;
    while (done < frames) {
        if (stream_.position() >= stream_.lengthFrames() && loop_ && stream_.lengthFrames() > 0) {
            stream_.seek(0); // same wrap rule as the FilePlayer reader
        }
        const int n = stream_.read(left + done, right + done, frames - done);
        if (n <= 0) break;
        done += n;
    }
    for (int i = done; i < frames; ++i) {
        left[i] = 0.0f;
        right[i] = 0.0f;
    }
}

// ---------------------------------------------------------------------------
// FilePlayer

bool FilePlayer::open(const std::string& path, int engineRate, int maxBlockFrames,
                      std::string* error, double ringSeconds) {
    close();
    if (engineRate <= 0 || maxBlockFrames <= 0) {
        if (error != nullptr) *error = "invalid engine configuration";
        return false;
    }
    auto stream = std::make_unique<WavFileStream>();
    if (!stream->open(path, static_cast<double>(engineRate), error)) {
        return false;
    }
    stream_ = std::move(stream);
    path_ = path;
    rate_ = engineRate;
    maxBlock_ = maxBlockFrames;
    length_ = stream_->lengthFrames();

    const double seconds = std::clamp(ringSeconds, 0.1, 30.0);
    slots_ = std::max<std::size_t>(
        4, static_cast<std::size_t>(std::ceil(seconds * engineRate / kSlotFrames)));
    // The consumer can hold one slot while it drains the rest, so the ring must
    // also hold a full block plus a slot.
    const auto blockSlots = static_cast<std::size_t>(maxBlockFrames / kSlotFrames) + 2;
    slots_ = std::max(slots_, blockSlots * 2);
    prefillSlots_ = std::max<std::size_t>(1, std::min<std::size_t>(slots_ / 2, 8));
    data_.assign(slots_ * 2 * static_cast<std::size_t>(kSlotFrames), 0.0f);
    meta_.assign(slots_, Slot{});
    fadeFrames_ = std::max(1, engineRate / 200);
    fade_.assign(4 * static_cast<std::size_t>(fadeFrames_), 0.0f);
    tailPos_ = 0;
    tailLen_ = 0;
    fadeInPos_ = -1;
    sounding_ = false;

    head_.store(0);
    tail_.store(0);
    quit_.store(false);
    state_.store(static_cast<int>(State::Stopped));
    strict_.store(false);
    underruns_.store(0);
    underrunFrames_.store(0);
    position_.store(0);
    seekTarget_.store(0);
    readyGen_.store(0xFFFFFFFFu);
    playTime_ = 0;
    gotData_ = false;
    // A fresh generation so the reader's first sync primes the ring from 0.
    gen_.fetch_add(1);
    consumerGen_ = gen_.load();
    open_ = true;
    thread_ = std::thread([this] { readerLoop(); });
    return true;
}

void FilePlayer::close() {
    if (PlaybackGroup* group = group_.load(std::memory_order_acquire)) {
        group->remove(*this); // never leave a dangling member behind
    }
    if (thread_.joinable()) {
        quit_.store(true, std::memory_order_release);
        thread_.join();
    }
    open_ = false;
    stream_.reset();
    data_.clear();
    data_.shrink_to_fit();
    meta_.clear();
    slots_ = 0;
    length_ = 0;
    path_.clear();
    state_.store(static_cast<int>(State::Stopped));
    position_.store(0);
}

bool FilePlayer::isReady() const noexcept {
    return open_ && readyGen_.load(std::memory_order_acquire) == gen_.load(std::memory_order_acquire);
}

void FilePlayer::requestSeek(std::uint64_t frame) noexcept {
    const std::uint64_t clamped = std::min(frame, length_);
    seekTarget_.store(clamped, std::memory_order_release);
    gen_.fetch_add(1, std::memory_order_acq_rel);
    position_.store(clamped, std::memory_order_release);
}

void FilePlayer::play() {
    if (!open_) return;
    strict_.store(false, std::memory_order_release);
    if (state() == State::Ended) {
        requestSeek(0);
    }
    state_.store(static_cast<int>(State::Playing), std::memory_order_release);
}

void FilePlayer::pause() {
    if (!open_) return;
    strict_.store(false, std::memory_order_release);
    int expected = static_cast<int>(State::Playing);
    state_.compare_exchange_strong(expected, static_cast<int>(State::Paused));
}

void FilePlayer::stop() {
    if (!open_) return;
    strict_.store(false, std::memory_order_release);
    state_.store(static_cast<int>(State::Stopped), std::memory_order_release);
    requestSeek(0);
}

void FilePlayer::seek(std::uint64_t frame) {
    if (!open_) return;
    requestSeek(frame);
    int expected = static_cast<int>(State::Ended);
    state_.compare_exchange_strong(expected, static_cast<int>(State::Paused));
}

void FilePlayer::setLoop(bool loop) noexcept {
    const bool was = loop_.exchange(loop, std::memory_order_acq_rel);
    // A reader that already reached the end has queued the end marker; seeking
    // to the current position restarts it so the loop takes effect.
    if (loop && !was && open_ && state() != State::Ended
        && readerAtEnd_.load(std::memory_order_acquire)) {
        requestSeek(positionFrames());
    }
}

void FilePlayer::setGroup(PlaybackGroup* group) noexcept {
    appliedGroupSeq_ = group != nullptr ? (group->pendingCommand() >> 8) : 0;
    group_.store(group, std::memory_order_release);
}

void FilePlayer::applyGroupCommand(std::uint64_t latched) noexcept {
    const std::uint64_t seq = latched >> 8;
    if (seq <= appliedGroupSeq_) return; // latched_ starts at 0 before the first beginBlock()
    appliedGroupSeq_ = seq;
    switch (static_cast<PlaybackGroup::Action>(latched & 0xFFu)) {
        case PlaybackGroup::Action::Play: {
            strict_.store(true, std::memory_order_release);
            state_.store(static_cast<int>(State::Playing), std::memory_order_release);
            break;
        }
        case PlaybackGroup::Action::Pause: {
            strict_.store(false, std::memory_order_release);
            int expected = static_cast<int>(State::Playing);
            state_.compare_exchange_strong(expected, static_cast<int>(State::Paused));
            break;
        }
        case PlaybackGroup::Action::Stop:
            strict_.store(false, std::memory_order_release);
            state_.store(static_cast<int>(State::Stopped), std::memory_order_release);
            requestSeek(0);
            break;
        case PlaybackGroup::Action::None:
            break;
    }
}

// Keeps what would have been heard next, faded to nothing. The slots are read,
// not popped, so a pause resumes where the position says.
void FilePlayer::captureTail() noexcept {
    float* tail = fade_.data();
    float* next = tail + 2 * fadeFrames_;
    int got = 0;
    std::uint64_t time = playTime_;
    const std::uint64_t head = head_.load(std::memory_order_acquire);
    for (std::uint64_t at = tail_.load(std::memory_order_relaxed); at != head && got < fadeFrames_; ++at) {
        const std::size_t index = static_cast<std::size_t>(at % slots_);
        const Slot& slot = meta_[index];
        // Stop where playback would: another position, the end or a gap.
        if (slot.gen != consumerGen_ || slot.eos || slot.t0 > time) break;
        if (slot.wraps && time == slot.t0 && !loop_.load(std::memory_order_acquire)) break;
        const auto offset = static_cast<int>(time - slot.t0);
        const int n = std::min(fadeFrames_ - got, slot.frames - offset);
        if (n <= 0) continue;
        const float* src = slotLeft(index);
        std::copy_n(src + offset, n, next + got);
        std::copy_n(src + kSlotFrames + offset, n, next + fadeFrames_ + got);
        got += n;
        time += static_cast<std::uint64_t>(n);
    }
    // A tail that is still running carries on underneath the new one.
    const int kept = tailLen_ - tailPos_;
    const float level = static_cast<float>(std::clamp(fadeInPos_, 0, fadeFrames_)) /
                        static_cast<float>(fadeFrames_);
    const float step = level / static_cast<float>(got + 1);
    for (int side = 0; side < 2; ++side) {
        float* out = tail + side * fadeFrames_;
        const float* in = next + side * fadeFrames_;
        std::copy(out + tailPos_, out + tailLen_, out);
        std::fill(out + kept, out + fadeFrames_, 0.0f);
        for (int i = 0; i < got; ++i) out[i] += in[i] * (step * static_cast<float>(got - i));
    }
    tailPos_ = 0;
    tailLen_ = std::max(kept, got);
}

void FilePlayer::syncGeneration(std::uint32_t gen) noexcept {
    if (gen == consumerGen_) return;
    consumerGen_ = gen;
    playTime_ = 0;
    gotData_ = false;
    position_.store(std::min(seekTarget_.load(std::memory_order_acquire), length_),
                    std::memory_order_release);
}

void FilePlayer::pull(float* left, float* right, int frames) noexcept {
    if (frames <= 0) return;
    if (!open_ || frames > maxBlock_) {
        std::memset(left, 0, static_cast<std::size_t>(frames) * sizeof(float));
        std::memset(right, 0, static_cast<std::size_t>(frames) * sizeof(float));
        return;
    }
    if (PlaybackGroup* group = group_.load(std::memory_order_acquire)) {
        applyGroupCommand(group->latched());
    }
    // Read once: a transport call during this block takes effect on the next.
    const std::uint32_t gen = gen_.load(std::memory_order_acquire);
    const bool playing = state() == State::Playing;
    if (!playing || gen != consumerGen_) {
        if (sounding_) captureTail(); // before the old position is thrown away
        sounding_ = false;
        fadeInPos_ = -1;
    }
    syncGeneration(gen);

    const auto silence = [&](int from) {
        if (from < frames) {
            std::memset(left + from, 0, static_cast<std::size_t>(frames - from) * sizeof(float));
            std::memset(right + from, 0, static_cast<std::size_t>(frames - from) * sizeof(float));
        }
    };

    const auto mixTail = [&] {
        const int n = std::min(frames, tailLen_ - tailPos_);
        const float* tail = fade_.data() + tailPos_;
        for (int i = 0; i < n; ++i) {
            left[i] += tail[i];
            right[i] += tail[fadeFrames_ + i];
        }
        tailPos_ += n;
    };

    // Retire stale-generation slots so the reader never stalls behind them.
    const auto dropStale = [&] {
        std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        while (tail != head && meta_[static_cast<std::size_t>(tail % slots_)].gen != consumerGen_) {
            ++tail;
        }
        tail_.store(tail, std::memory_order_release);
    };

    if (!playing) {
        dropStale();
        silence(0);
        mixTail();
        return;
    }

    const bool strict = strict_.load(std::memory_order_acquire);
    int produced = 0;
    std::uint64_t pos = position_.load(std::memory_order_relaxed);
    bool underran = false;
    int heard = 0; // where the last run of file audio ends in this block
    std::uint64_t lostFrames = 0;
    while (produced < frames) {
        std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        if (tail == head) {
            // Nothing queued. Before the first block of a generation the clock
            // waits (plain play after a seek); after that, or in a group start,
            // it runs and the lost time is silence.
            if (gotData_ || strict) {
                const int rest = frames - produced;
                playTime_ += static_cast<std::uint64_t>(rest);
                pos = std::min(pos + static_cast<std::uint64_t>(rest), length_);
                lostFrames += static_cast<std::uint64_t>(rest);
                underran = true;
                std::memset(left + produced, 0, static_cast<std::size_t>(rest) * sizeof(float));
                std::memset(right + produced, 0, static_cast<std::size_t>(rest) * sizeof(float));
                produced = frames;
            }
            break;
        }
        const std::size_t index = static_cast<std::size_t>(tail % slots_);
        const Slot& slot = meta_[index];
        if (slot.gen != consumerGen_) {
            tail_.store(tail + 1, std::memory_order_release);
            continue;
        }
        gotData_ = true;
        if (slot.eos) {
            if (playTime_ >= slot.t0) {
                int expected = static_cast<int>(State::Playing);
                state_.compare_exchange_strong(expected, static_cast<int>(State::Ended));
                pos = length_;
                break; // remainder of the block is silence
            }
            const int gap = static_cast<int>(
                std::min<std::uint64_t>(slot.t0 - playTime_, static_cast<std::uint64_t>(frames - produced)));
            std::memset(left + produced, 0, static_cast<std::size_t>(gap) * sizeof(float));
            std::memset(right + produced, 0, static_cast<std::size_t>(gap) * sizeof(float));
            produced += gap;
            playTime_ += static_cast<std::uint64_t>(gap);
            lostFrames += static_cast<std::uint64_t>(gap);
            underran = true;
            continue;
        }
        if (slot.wraps && playTime_ == slot.t0 && !loop_.load(std::memory_order_acquire)) {
            // Loop was switched off after the reader had started over: the file
            // ends here instead of playing once more from the top.
            int expected = static_cast<int>(State::Playing);
            state_.compare_exchange_strong(expected, static_cast<int>(State::Ended));
            pos = length_;
            break;
        }
        const std::uint64_t slotEnd = slot.t0 + static_cast<std::uint64_t>(slot.frames);
        if (slotEnd <= playTime_) {
            // Arrived after its time: skipped to keep the track aligned.
            tail_.store(tail + 1, std::memory_order_release);
            continue;
        }
        if (slot.t0 > playTime_) {
            const int gap = static_cast<int>(
                std::min<std::uint64_t>(slot.t0 - playTime_, static_cast<std::uint64_t>(frames - produced)));
            std::memset(left + produced, 0, static_cast<std::size_t>(gap) * sizeof(float));
            std::memset(right + produced, 0, static_cast<std::size_t>(gap) * sizeof(float));
            produced += gap;
            playTime_ += static_cast<std::uint64_t>(gap);
            pos = std::min(pos + static_cast<std::uint64_t>(gap), length_);
            lostFrames += static_cast<std::uint64_t>(gap);
            underran = true;
            continue;
        }
        const auto offset = static_cast<int>(playTime_ - slot.t0);
        const int n = std::min(frames - produced, slot.frames - offset);
        const float* src = slotLeft(index);
        std::memcpy(left + produced, src + offset, static_cast<std::size_t>(n) * sizeof(float));
        std::memcpy(right + produced, src + kSlotFrames + offset,
                    static_cast<std::size_t>(n) * sizeof(float));
        if (fadeInPos_ < 0) {
            fadeInPos_ = slot.filePos + static_cast<std::uint64_t>(offset) == 0 ? fadeFrames_ : 0;
        }
        for (int i = produced; fadeInPos_ < fadeFrames_ && i < produced + n; ++i, ++fadeInPos_) {
            const float g = static_cast<float>(fadeInPos_) / static_cast<float>(fadeFrames_);
            left[i] *= g;
            right[i] *= g;
        }
        produced += n;
        heard = produced;
        playTime_ += static_cast<std::uint64_t>(n);
        pos = std::min<std::uint64_t>(slot.filePos + static_cast<std::uint64_t>(offset + n), length_);
        if (offset + n >= slot.frames) {
            tail_.store(tail + 1, std::memory_order_release);
        }
    }
    silence(produced);
    sounding_ = heard == frames;
    mixTail();
    position_.store(pos, std::memory_order_release);
    if (underran) {
        underruns_.fetch_add(1, std::memory_order_relaxed);
        underrunFrames_.fetch_add(lostFrames, std::memory_order_relaxed);
    }
}

void FilePlayer::readerLoop() {
    std::uint32_t myGen = gen_.load(std::memory_order_acquire) - 1u;
    std::uint64_t timeline = 0;
    bool eos = false;
    std::size_t pushed = 0;
    const auto nap = [] { std::this_thread::sleep_for(std::chrono::milliseconds(3)); };
    while (!quit_.load(std::memory_order_acquire)) {
        const std::uint32_t gen = gen_.load(std::memory_order_acquire);
        if (gen != myGen) {
            myGen = gen;
            stream_->seek(seekTarget_.load(std::memory_order_acquire));
            timeline = 0;
            eos = false;
            readerAtEnd_.store(false, std::memory_order_release);
            pushed = 0;
        }
        if (eos || hold_.load(std::memory_order_acquire)) {
            nap();
            continue;
        }
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail >= slots_) {
            nap();
            continue;
        }
        const std::size_t index = static_cast<std::size_t>(head % slots_);
        float* left = slotLeft(index);
        float* right = left + kSlotFrames;
        const bool looping = loop_.load(std::memory_order_acquire);
        const bool wraps = stream_->position() >= stream_->lengthFrames() && looping &&
                           stream_->lengthFrames() > 0;
        if (wraps) stream_->seek(0);
        const std::uint64_t filePos = stream_->position();
        const int n = stream_->read(left, right, kSlotFrames);
        Slot& slot = meta_[index];
        slot.gen = myGen;
        slot.wraps = wraps;
        slot.t0 = timeline;
        if (n <= 0) {
            slot.eos = true;
            slot.frames = 0;
            slot.filePos = filePos;
            eos = true;
            readerAtEnd_.store(true, std::memory_order_release);
        } else {
            slot.eos = false;
            slot.frames = n;
            slot.filePos = filePos;
            timeline += static_cast<std::uint64_t>(n);
        }
        head_.store(head + 1, std::memory_order_release);
        ++pushed;
        if (pushed >= prefillSlots_ || eos) {
            readyGen_.store(myGen, std::memory_order_release);
        }
    }
}

// ---------------------------------------------------------------------------
// PlaybackGroup

PlaybackGroup::~PlaybackGroup() {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (FilePlayer* member : members_) {
        member->group_.store(nullptr, std::memory_order_release);
    }
}

void PlaybackGroup::add(FilePlayer& player) {
    const std::lock_guard<std::mutex> lock(mutex_);
    if (std::find(members_.begin(), members_.end(), &player) != members_.end()) return;
    members_.push_back(&player);
    player.setGroup(this);
}

void PlaybackGroup::remove(FilePlayer& player) {
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = std::find(members_.begin(), members_.end(), &player);
    if (it == members_.end()) return;
    members_.erase(it);
    player.setGroup(nullptr);
}

std::size_t PlaybackGroup::size() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return members_.size();
}

void PlaybackGroup::post(Action action) {
    const std::uint64_t seq = (pending_.load(std::memory_order_relaxed) >> 8) + 1;
    pending_.store((seq << 8) | static_cast<std::uint64_t>(action), std::memory_order_release);
}

bool PlaybackGroup::playAll(std::uint64_t fromFrame, double timeoutSeconds) {
    std::vector<FilePlayer*> members;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        members = members_;
    }
    for (FilePlayer* m : members) {
        m->pause();
        m->seek(fromFrame);
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                              std::chrono::duration<double>(std::max(0.0, timeoutSeconds)));
    bool allReady = false;
    for (;;) {
        allReady = true;
        for (FilePlayer* m : members) {
            if (m->isOpen() && !m->isReady()) allReady = false;
        }
        if (allReady || std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    post(Action::Play);
    return allReady;
}

bool PlaybackGroup::playAll(double timeoutSeconds) {
    std::uint64_t from = 0;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        // Resume from the furthest member that has not ended: a shorter track
        // is clamped to its own length and must not drag the others back.
        for (const FilePlayer* m : members_) {
            if (m->state() != FilePlayer::State::Ended) {
                from = std::max(from, m->positionFrames());
            }
        }
    }
    return playAll(from, timeoutSeconds);
}

void PlaybackGroup::pauseAll() { post(Action::Pause); }

void PlaybackGroup::stopAll() { post(Action::Stop); }

void PlaybackGroup::seekAll(std::uint64_t frame) {
    std::vector<FilePlayer*> members;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        members = members_;
    }
    for (FilePlayer* m : members) m->seek(frame);
}

} // namespace pluginrack
