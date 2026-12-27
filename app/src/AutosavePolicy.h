#pragma once

#include <pluginrack/Scene.h>
#include <pluginrack/SceneCodec.h>

#include <cstdint>
#include <optional>
#include <string>

// Decides whether the live rig differs from the one seen before, and when that
// is due to be written. No JUCE dependency, so the core suite pins it;
// MainComponent owns the clock and the writes.
namespace autosave {

// How long the rig must stay untouched before it is written, so a busy edit
// session produces one write, not one every 30 s.
constexpr double kQuietMs = 30000.0;
// Continuous fader or knob movement never goes quiet. No edit waits longer than
// this, or a plugin crash can lose a set.
constexpr double kMaxWaitMs = 120000.0;

// When the session is due to be written. Times are any steadily rising
// millisecond clock.
class Schedule {
public:
    // True for the first edit that is not on disk yet.
    bool edited(double nowMs) {
        lastEditMs_ = nowMs;
        if (firstEditMs_.has_value()) return false;
        firstEditMs_ = nowMs;
        return true;
    }

    bool pending() const { return firstEditMs_.has_value(); }

    // The file has to catch up at once, whatever is edited meanwhile.
    void hurry(double nowMs) {
        edited(nowMs);
        overdue_ = true;
    }

    bool due(double nowMs) const {
        return firstEditMs_.has_value()
            && (overdue_ || nowMs - lastEditMs_ >= kQuietMs
                || nowMs - *firstEditMs_ >= kMaxWaitMs);
    }

    // Everything is on disk.
    void clear() {
        firstEditMs_.reset();
        overdue_ = false;
    }

    // Something is still not: the write failed, or an edit landed while the rig
    // was being read. Both waits start over. Left running, the longer one would
    // write again on every tick for as long as a control keeps moving.
    void restart(double nowMs) {
        clear();
        edited(nowMs);
    }

private:
    std::optional<double> firstEditMs_;
    double lastEditMs_ = 0.0;
    bool overdue_ = false;
};

// FNV-1a and length of the serialized scene. The JSON embeds every plugin's
// state blob and is only built for the comparison, so keep the digest cheap.
struct Fingerprint {
    std::uint64_t hash = 1469598103934665603ull;
    std::uint64_t size = 0;

    bool operator==(const Fingerprint&) const = default;
};

inline Fingerprint fingerprintOf(const pluginrack::Scene& scene) {
    const std::string text = pluginrack::toJson(scene);
    Fingerprint result;
    for (const unsigned char byte : text) {
        result.hash ^= byte;
        result.hash *= 1099511628211ull;
    }
    result.size = text.size();
    return result;
}

// The rig without what opening its devices settles: rate, buffer and endpoint
// names. For comparing it before and after they open.
inline Fingerprint mixFingerprintOf(pluginrack::Scene scene) {
    scene.sampleRate = 0.0;
    scene.bufferFrames = 0;
    for (auto& channel : scene.channels) channel.sourceDeviceId.clear();
    for (auto& output : scene.outputs) output.deviceId.clear();
    return fingerprintOf(scene);
}

// One look at the rig. `structure` covers everything but the plugins' state, so
// a structural look and a full look can be compared with each other. `full` is
// set only when every plugin was asked for its state.
struct Observation {
    Fingerprint structure;
    std::optional<Fingerprint> full;
};

// For a scene captured without plugin state.
inline Observation observeStructure(const pluginrack::Scene& scene) {
    return {fingerprintOf(scene), std::nullopt};
}

// For a scene captured with plugin state. When and how fresh each capture was is
// left out: the time moves on every one, and a plugin that answers late now and
// then would make an idle rig look edited.
inline Observation observeFull(pluginrack::Scene scene) {
    const auto forEachInsert = [&scene](auto&& visit) {
        for (auto& channel : scene.channels)
            for (auto& slot : channel.inserts) visit(slot);
        for (auto& output : scene.outputs)
            for (auto& slot : output.inserts) visit(slot);
        for (auto& bus : scene.buses)
            for (auto& slot : bus.inserts) visit(slot);
    };
    forEachInsert([](pluginrack::InsertSlot& slot) {
        slot.pluginStateCapturedAtMs = 0;
        slot.pluginStateStale = false;
    });
    const auto full = fingerprintOf(scene);
    forEachInsert([](pluginrack::InsertSlot& slot) {
        slot.pluginState.clear();
        slot.pluginStateUnavailable = false;
    });
    return {fingerprintOf(scene), full};
}

// The slow check behind the cheap edit poll. Most looks are structural and a few
// are full; each depth has its own baseline, because the two never serialize to
// the same text.
class SafetyNet {
public:
    // Takes the look as the new baseline. True when it differs from the last
    // look at the same depth; the first look at a depth has nothing to differ
    // from.
    bool changed(const Observation& now) {
        const bool differs = now.full.has_value() && full_.has_value()
                                 ? *now.full != *full_
                                 : structure_.has_value() && now.structure != *structure_;
        adopt(now);
        return differs;
    }

    // Takes a look that is already accounted for, such as the scene an autosave
    // just captured.
    void adopt(const Observation& now) {
        structure_ = now.structure;
        if (now.full.has_value()) full_ = now.full;
    }

    // A load or recall put another rig in place: what it installed is the
    // baseline, not an edit.
    void reset() {
        structure_.reset();
        full_.reset();
    }

    bool hasFullBaseline() const { return full_.has_value(); }

private:
    std::optional<Fingerprint> structure_;
    std::optional<Fingerprint> full_;
};

} // namespace autosave
