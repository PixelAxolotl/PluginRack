#include "pluginrack/InsertChain.h"

#include <string>

#include "pluginrack/SampleScrub.h"

namespace pluginrack {

InsertChain::InsertChain(const std::vector<InsertSlot>& slots, IPluginFactory& factory,
                         double sampleRate, int maxBlockFrames, bool scrubEnabled)
    : scrubEnabled_(scrubEnabled) {
    entries_.reserve(slots.size());
    // Reserve for every slot so recording a processing failure cannot allocate.
    failed_.reserve(slots.size());
    for (const InsertSlot& slot : slots) {
        if (slot.bypassed) {
            entries_.push_back(Entry{slot.id, nullptr, false});
            continue;
        }
        std::string error;
        std::unique_ptr<IPluginInstance> instance = factory.create(slot.pluginPath, &error);
        if (instance == nullptr) {
            failed_.push_back(slot.id);
            entries_.push_back(Entry{slot.id, nullptr, true});
            continue;
        }
        instance->prepare(sampleRate, maxBlockFrames);
        entries_.push_back(Entry{slot.id, std::move(instance), false});
    }
}

void InsertChain::process(AudioBlock& block) noexcept {
    process(block, nullptr, nullptr);
}

void InsertChain::process(AudioBlock& block, void (*afterSlot)(void*, std::uint32_t),
                          void* ctx) noexcept {
    processSlotRange(block, 0, entries_.size(), afterSlot, ctx);
}

std::uint32_t InsertChain::slotIdAt(std::size_t index) const noexcept {
    return index < entries_.size() ? entries_[index].id : 0;
}

void InsertChain::processSlotRange(AudioBlock& block, std::size_t first, std::size_t last,
                                   void (*afterSlot)(void*, std::uint32_t),
                                   void* ctx) noexcept {
    const std::size_t count = entries_.size();
    if (first >= count) {
        return;
    }
    if (last > count) {
        last = count;
    }
    for (std::size_t i = first; i < last; ++i) {
        Entry& entry = entries_[i];
        if (entry.instance != nullptr && !entry.failed) {
            const bool failed = entry.instance->process(block) == ProcessResult::Failed;
            // Scrub even a failed render: the plugin may have written NaNs
            // before it reported failure, and those must not reach the next
            // insert or the mix bus. The guard is the v6 opt-in.
            if (scrubEnabled_) {
                scrubbedSamples_ += static_cast<std::uint64_t>(
                    scrubNonFinite(block.channels, block.numChannels, block.numFrames));
            }
            if (failed) {
                entry.failed = true;
                failed_.push_back(entry.id);
            }
        }
        if (afterSlot != nullptr) {
            afterSlot(ctx, entry.id);
        }
    }
}

int InsertChain::latencySamples(std::uint32_t slotId) const noexcept {
    for (const Entry& entry : entries_) {
        if (entry.id == slotId) {
            return entry.instance != nullptr && !entry.failed
                       ? entry.instance->latencySamples()
                       : 0;
        }
    }
    return 0;
}

std::vector<std::uint32_t> InsertChain::failedSlots() const {
    return failed_;
}

} // namespace pluginrack
