#include "pluginrack/Meters.h"

#include <algorithm>
#include <cmath>

namespace pluginrack {

namespace {

constexpr float kMaxMeterPeak = 8.0f; // +18 dB; the fader allows +12 dB.

float clampPeak(float peak) noexcept {
    if (!std::isfinite(peak)) {
        return 0.0f;
    }
    return std::clamp(peak, 0.0f, kMaxMeterPeak);
}

float raise(std::atomic<float>& slot, float clamped) noexcept {
    const float current = slot.load(std::memory_order_relaxed);
    if (clamped > current) {
        slot.store(clamped, std::memory_order_relaxed);
        return clamped;
    }
    return current;
}

// Knuth's multiplicative hash; the caller mods by the index row count.
std::uint64_t hashId(std::uint32_t id) noexcept {
    constexpr std::uint64_t kGolden = 11400714819323198485ULL;
    return static_cast<std::uint64_t>(id) * kGolden;
}

constexpr std::uint64_t packEntry(std::uint32_t id, std::size_t slot) noexcept {
    return (static_cast<std::uint64_t>(id) << 32) |
           static_cast<std::uint64_t>(slot + 1);
}

} // namespace

void MeterBank::indexClear(Index& index) noexcept {
    for (auto& entry : index) {
        entry.store(0, std::memory_order_relaxed);
    }
}

MeterBank::MeterBank() noexcept {
    // std::atomic's default constructor leaves the value uninitialized, so
    // zero the index rows explicitly. Slots self-initialize via their
    // in-class member initializers.
    indexClear(channelIndex_);
    indexClear(outputIndex_);
    indexClear(busIndex_);
}

MeterBank::MeterBank(MeterBank&& other) noexcept {
    transfer(channelPeaks_, channelIndex_, other.channelPeaks_,
             other.channelIndex_);
    transfer(outputPeaks_, outputIndex_, other.outputPeaks_,
             other.outputIndex_);
    transfer(busPeaks_, busIndex_, other.busPeaks_, other.busIndex_);
    // Tables move destructively, so the count moves the same way.
    droppedRegistrations_.store(
        other.droppedRegistrations_.exchange(0, std::memory_order_relaxed),
        std::memory_order_relaxed);
}

MeterBank& MeterBank::operator=(MeterBank&& other) noexcept {
    if (this != &other) {
        transfer(channelPeaks_, channelIndex_, other.channelPeaks_,
                 other.channelIndex_);
        transfer(outputPeaks_, outputIndex_, other.outputPeaks_,
                 other.outputIndex_);
        transfer(busPeaks_, busIndex_, other.busPeaks_, other.busIndex_);
        droppedRegistrations_.store(
            other.droppedRegistrations_.exchange(0, std::memory_order_relaxed),
            std::memory_order_relaxed);
    }
    return *this;
}

void MeterBank::observeChannel(std::uint32_t id, float peak) noexcept {
    if (!observe(channelPeaks_, channelIndex_, id, peak)) {
        droppedRegistrations_.fetch_add(1, std::memory_order_relaxed);
    }
}

void MeterBank::observeOutput(std::uint32_t id, float peak) noexcept {
    if (!observe(outputPeaks_, outputIndex_, id, peak)) {
        droppedRegistrations_.fetch_add(1, std::memory_order_relaxed);
    }
}

void MeterBank::observeBus(std::uint32_t id, float peak) noexcept {
    if (!observe(busPeaks_, busIndex_, id, peak)) {
        droppedRegistrations_.fetch_add(1, std::memory_order_relaxed);
    }
}

float MeterBank::observeChannelRealtime(std::uint32_t id, float peak) noexcept {
    return observeRealtime(channelPeaks_, channelIndex_, id, peak);
}

float MeterBank::observeOutputRealtime(std::uint32_t id, float peak) noexcept {
    return observeRealtime(outputPeaks_, outputIndex_, id, peak);
}

float MeterBank::observeBusRealtime(std::uint32_t id, float peak) noexcept {
    return observeRealtime(busPeaks_, busIndex_, id, peak);
}

void MeterBank::advance(int numFrames, double sampleRate) noexcept {
    if (numFrames <= 0 || sampleRate <= 0.0) {
        return;
    }
    // 20 dB/s release. The pow() only reruns when the format changes; a render
    // loop asks for the same block size at the same rate every block.
    if (numFrames != releaseFrames_ || sampleRate != releaseRate_) {
        releaseFrames_ = numFrames;
        releaseRate_ = sampleRate;
        releaseMultiplier_ = static_cast<float>(
            std::pow(10.0, -static_cast<double>(numFrames) / sampleRate));
    }
    decay(channelPeaks_, releaseMultiplier_);
    decay(outputPeaks_, releaseMultiplier_);
    decay(busPeaks_, releaseMultiplier_);
}

float MeterBank::channelPeak(std::uint32_t id) const noexcept {
    return peakOf(channelPeaks_, channelIndex_, id);
}

float MeterBank::outputPeak(std::uint32_t id) const noexcept {
    return peakOf(outputPeaks_, outputIndex_, id);
}

float MeterBank::busPeak(std::uint32_t id) const noexcept {
    return peakOf(busPeaks_, busIndex_, id);
}

std::uint32_t MeterBank::droppedRegistrations() const noexcept {
    return droppedRegistrations_.load(std::memory_order_relaxed);
}

void MeterBank::setTargets(const std::uint32_t* channelIds, std::size_t channelCount,
                           const std::uint32_t* outputIds, std::size_t outputCount,
                           const std::uint32_t* busIds, std::size_t busCount) noexcept {
    clear(channelPeaks_, channelIndex_);
    clear(outputPeaks_, outputIndex_);
    clear(busPeaks_, busIndex_);
    for (std::size_t i = 0; i < channelCount; ++i) {
        observeChannel(channelIds[i], 0.0f);
    }
    for (std::size_t i = 0; i < outputCount; ++i) {
        observeOutput(outputIds[i], 0.0f);
    }
    for (std::size_t i = 0; i < busCount; ++i) {
        observeBus(busIds[i], 0.0f);
    }
}

void MeterBank::reset() noexcept {
    clear(channelPeaks_, channelIndex_);
    clear(outputPeaks_, outputIndex_);
    clear(busPeaks_, busIndex_);
}

// Registered slots always occupy a prefix of the table: observe() takes the
// first inactive slot and single ids are never erased, so a scan can stop at
// the first inactive slot. Only the message thread registers, which is what
// keeps that prefix invariant true. The index is only a fast path: any miss
// falls through to the scan below, so a stale or colliding entry can only
// cost a scan, never a wrong slot.
MeterBank::Slot* MeterBank::findSlot(Table& table, Index& index,
                                     std::uint32_t id) noexcept {
    const std::size_t row =
        static_cast<std::size_t>(hashId(id)) % index.size();
    const std::uint64_t entry = index[row].load(std::memory_order_acquire);
    if (entry != 0 && static_cast<std::uint32_t>(entry >> 32) == id) {
        const std::size_t slotIdx =
            static_cast<std::size_t>(entry & 0xFFFFFFFFULL) - 1;
        if (slotIdx < kMaxSlots) {
            Slot& slot = table[slotIdx];
            if (slot.active.load(std::memory_order_acquire) &&
                slot.id.load(std::memory_order_relaxed) == id) {
                return &slot;
            }
        }
    }
    for (auto& slot : table) {
        if (!slot.active.load(std::memory_order_acquire)) {
            return nullptr;
        }
        if (slot.id.load(std::memory_order_relaxed) == id) {
            return &slot;
        }
    }
    return nullptr;
}

const MeterBank::Slot* MeterBank::findSlot(const Table& table,
                                           const Index& index,
                                           std::uint32_t id) noexcept {
    const std::size_t row =
        static_cast<std::size_t>(hashId(id)) % index.size();
    const std::uint64_t entry = index[row].load(std::memory_order_acquire);
    if (entry != 0 && static_cast<std::uint32_t>(entry >> 32) == id) {
        const std::size_t slotIdx =
            static_cast<std::size_t>(entry & 0xFFFFFFFFULL) - 1;
        if (slotIdx < kMaxSlots) {
            const Slot& slot = table[slotIdx];
            if (slot.active.load(std::memory_order_acquire) &&
                slot.id.load(std::memory_order_relaxed) == id) {
                return &slot;
            }
        }
    }
    for (const auto& slot : table) {
        if (!slot.active.load(std::memory_order_acquire)) {
            return nullptr;
        }
        if (slot.id.load(std::memory_order_relaxed) == id) {
            return &slot;
        }
    }
    return nullptr;
}

bool MeterBank::observe(Table& table, Index& index, std::uint32_t id,
                        float peak) noexcept {
    const float clamped = clampPeak(peak);
    if (auto* slot = findSlot(table, index, id)) {
        raise(slot->peak, clamped);
        return true;
    }
    for (std::size_t i = 0; i < kMaxSlots; ++i) {
        auto& slot = table[i];
        if (slot.active.load(std::memory_order_relaxed)) {
            continue;
        }
        slot.peak.store(clamped, std::memory_order_relaxed);
        slot.id.store(id, std::memory_order_relaxed);
        // Published last: a reader that sees active also sees the id and peak.
        slot.active.store(true, std::memory_order_release);
        // Point the id's row at the new slot when nothing else claims it. A
        // colliding row keeps its old entry and the id uses the scan instead.
        const std::size_t row =
            static_cast<std::size_t>(hashId(id)) % index.size();
        const std::uint64_t entry = index[row].load(std::memory_order_relaxed);
        if (entry == 0 || static_cast<std::uint32_t>(entry >> 32) == id) {
            index[row].store(packEntry(id, i), std::memory_order_release);
        }
        return true;
    }
    return false; // table full: the caller counts the drop, never logs here.
}

float MeterBank::observeRealtime(Table& table, Index& index, std::uint32_t id,
                                 float peak) noexcept {
    auto* slot = findSlot(table, index, id);
    if (slot == nullptr) {
        return 0.0f;
    }
    return raise(slot->peak, clampPeak(peak));
}

void MeterBank::decay(Table& table, float multiplier) noexcept {
    for (auto& slot : table) {
        if (!slot.active.load(std::memory_order_relaxed)) {
            continue;
        }
        const float decayed = slot.peak.load(std::memory_order_relaxed) * multiplier;
        slot.peak.store(decayed, std::memory_order_relaxed);
    }
}

float MeterBank::peakOf(const Table& table, const Index& index,
                        std::uint32_t id) noexcept {
    const auto* slot = findSlot(table, index, id);
    return slot == nullptr ? 0.0f : slot->peak.load(std::memory_order_relaxed);
}

void MeterBank::clear(Table& table, Index& index) noexcept {
    for (auto& slot : table) {
        slot.active.store(false, std::memory_order_release);
        slot.peak.store(0.0f, std::memory_order_relaxed);
    }
    indexClear(index);
}

// Registered slots form a prefix in both tables, so the copy keeps their order
// and leaves the source empty. Index entries are plain copies: slot order is
// preserved, so every packed slot number stays valid.
void MeterBank::transfer(Table& to, Index& toIndex, Table& from,
                         Index& fromIndex) noexcept {
    clear(to, toIndex);
    for (std::size_t i = 0; i < kMaxSlots; ++i) {
        auto& source = from[i];
        if (!source.active.load(std::memory_order_relaxed)) {
            break;
        }
        auto& target = to[i];
        target.peak.store(source.peak.load(std::memory_order_relaxed), std::memory_order_relaxed);
        target.id.store(source.id.load(std::memory_order_relaxed), std::memory_order_relaxed);
        target.active.store(true, std::memory_order_release);
    }
    for (std::size_t i = 0; i < kMaxSlots; ++i) {
        toIndex[i].store(fromIndex[i].load(std::memory_order_relaxed),
                         std::memory_order_relaxed);
    }
    clear(from, fromIndex);
}

} // namespace pluginrack
