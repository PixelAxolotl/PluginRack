#include <catch2/catch_test_macros.hpp>

#include "PluginIpcLayout.h"
#include "PluginParamMirror.h"

#include <cstddef>

#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace pluginHostIpc;

TEST_CASE("shared audio block v2 has a stereo key bus") {
    SharedAudioBlock block;
    CHECK(block.formatVersion == kSharedAudioFormatVersion);
    CHECK(block.keyChannels == 0);
    CHECK(sizeof(block.key) == sizeof(block.interleave));
    CHECK(offsetof(SharedAudioBlock, sequence) < offsetof(SharedAudioBlock, responseSequence));
    CHECK(offsetof(SharedAudioBlock, responseSequence) < offsetof(SharedAudioBlock, blockSequence));
    CHECK(offsetof(SharedAudioBlock, blockSequence) < offsetof(SharedAudioBlock, numFrames));
    CHECK(offsetof(SharedAudioBlock, numFrames) < offsetof(SharedAudioBlock, bufferSize));
    CHECK(offsetof(SharedAudioBlock, bufferSize) < offsetof(SharedAudioBlock, sampleRate));
    CHECK(offsetof(SharedAudioBlock, sampleRate) < offsetof(SharedAudioBlock, latencySamples));
    CHECK(offsetof(SharedAudioBlock, latencySamples) < offsetof(SharedAudioBlock, formatVersion));
    CHECK(offsetof(SharedAudioBlock, formatVersion) < offsetof(SharedAudioBlock, keyChannels));
    CHECK(offsetof(SharedAudioBlock, keyChannels) < offsetof(SharedAudioBlock, interleave));
    CHECK(offsetof(SharedAudioBlock, interleave) < offsetof(SharedAudioBlock, key));
}

TEST_CASE("shared audio block version rejects the old layout") {
    CHECK(kSharedAudioFormatVersion == 2);
}

TEST_CASE("param ring round-trips a message") {
    ParamRing ring;
    ParamMsg sent;
    sent.id = 42;
    sent.value = 0.25f;
    sent.flags = kParamFlagGestureActive;
    paramTextSet(sent, "-6.0 dB");

    REQUIRE(paramRingPush(ring, sent));

    ParamMsg received;
    REQUIRE(paramRingPop(ring, received));
    CHECK(received.id == 42);
    CHECK(received.value == 0.25f);
    CHECK(received.flags == kParamFlagGestureActive);
    CHECK(received.seq == 1);
    // The plugin's own display text rides with the value: the app has no
    // instance to format a normalised value with.
    CHECK(std::string(received.text) == "-6.0 dB");

    ParamMsg empty;
    CHECK_FALSE(paramRingPop(ring, empty));
}

TEST_CASE("param text truncates to the field and always terminates") {
    ParamMsg msg;
    CHECK(std::string(msg.text).empty());

    paramTextSet(msg, "-12.0 dB");
    CHECK(std::string(msg.text) == "-12.0 dB");

    // A plugin longer than the field is cut, never overwritten past its end.
    const std::string longText(200, 'x');
    paramTextSet(msg, longText.c_str());
    CHECK(std::string(msg.text).size() == static_cast<std::size_t>(kParamTextBytes - 1));
    CHECK(msg.text[kParamTextBytes - 1] == '\0');

    // Null and empty clear it, so a message never carries the previous
    // value's text.
    paramTextSet(msg, "");
    CHECK(std::string(msg.text).empty());
    paramTextSet(msg, nullptr);
    CHECK(std::string(msg.text).empty());
}

TEST_CASE("param ring preserves order across a wrap") {
    ParamRing ring;
    // Fill once, drain once: head and tail now both point past the first lap,
    // so the next pushes wrap around the end of the slot array.
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(kParamRingSlots); ++i) {
        ParamMsg msg;
        msg.id = i;
        msg.value = static_cast<float>(i);
        REQUIRE(paramRingPush(ring, msg));
    }
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(kParamRingSlots); ++i) {
        ParamMsg msg;
        REQUIRE(paramRingPop(ring, msg));
        REQUIRE(msg.id == i);
    }
    ParamMsg leftover;
    CHECK_FALSE(paramRingPop(ring, leftover));

    for (std::uint32_t i = 0; i < 8; ++i) {
        ParamMsg msg;
        msg.id = 1000 + i;
        REQUIRE(paramRingPush(ring, msg));
    }
    for (std::uint32_t i = 0; i < 8; ++i) {
        ParamMsg msg;
        REQUIRE(paramRingPop(ring, msg));
        CHECK(msg.id == 1000 + i);
    }
}

TEST_CASE("a full param ring drops the message and leaves a detectable gap") {
    ParamRing ring;
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(kParamRingSlots); ++i) {
        ParamMsg msg;
        msg.id = i;
        REQUIRE(paramRingPush(ring, msg));
    }

    ParamMsg overflow;
    overflow.id = 9999;
    CHECK_FALSE(paramRingPush(ring, overflow));

    // The dropped message consumed a sequence number but never entered the
    // ring, so the consumer must learn about it from the counters after it has
    // drained - not from a gap between two delivered messages.
    ParamMsg drained;
    while (paramRingPop(ring, drained)) {
    }
    CHECK(paramRingLostMessages(ring) == 1);

    // Draining makes room again, and a clean drain reports no loss.
    ParamMsg after;
    after.id = 7;
    REQUIRE(paramRingPush(ring, after));
    REQUIRE(paramRingPop(ring, drained));
    CHECK(paramRingLostMessages(ring) == 0);
}

TEST_CASE("every param ring drop consumes its own sequence number") {
    // Regression: the drop branch used to store `head + 1`, and the head does
    // not move while the ring is full, so back-to-back drops re-published the
    // last delivered sequence and a later drain reported "nothing lost".
    ParamRing ring;
    CHECK(ring.paramGapCount.load() == 0);

    const auto fill = [&ring] {
        for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(kParamRingSlots); ++i) {
            ParamMsg msg;
            msg.id = i;
            REQUIRE(paramRingPush(ring, msg));
        }
    };
    const auto drain = [&ring] {
        std::uint64_t lastSeq = 0;
        ParamMsg msg;
        while (paramRingPop(ring, msg)) {
            lastSeq = msg.seq;
        }
        return lastSeq;
    };

    // Cycle one: fill, two back-to-back drops while full, drain. Each drop
    // must count as exactly one lost message.
    fill();
    ParamMsg overflow;
    overflow.id = 9999;
    CHECK_FALSE(paramRingPush(ring, overflow));
    CHECK_FALSE(paramRingPush(ring, overflow));
    const auto firstDelivered = drain();
    CHECK(firstDelivered == static_cast<std::uint64_t>(kParamRingSlots));
    CHECK(paramRingLostMessages(ring) == 2);

    // The next delivered message skips both consumed-but-undelivered numbers,
    // so a draining receiver sees the gap with paramSeqGapped.
    ParamMsg resumed;
    resumed.id = 9000;
    REQUIRE(paramRingPush(ring, resumed));
    ParamMsg popped;
    REQUIRE(paramRingPop(ring, popped));
    CHECK(popped.seq == firstDelivered + 3);
    CHECK(paramSeqGapped(firstDelivered, popped.seq));

    // Cycle two: a drop after the counters moved on must still advance. With
    // the old head + 1 store the counter fell back below the delivered
    // sequences and the loss read back as zero.
    fill();
    CHECK_FALSE(paramRingPush(ring, overflow));
    CHECK_FALSE(paramRingPush(ring, overflow));
    const auto secondDelivered = drain();
    CHECK(secondDelivered == static_cast<std::uint64_t>(kParamRingSlots) * 2 + 3);
    CHECK(paramRingLostMessages(ring) == 2);

    // And a clean message after the second cycle closes the gap again.
    REQUIRE(paramRingPush(ring, resumed));
    REQUIRE(paramRingPop(ring, popped));
    CHECK(popped.seq == secondDelivered + 3);
    CHECK(paramSeqGapped(secondDelivered, popped.seq));
    CHECK(paramRingLostMessages(ring) == 0);
}

TEST_CASE("consecutive param messages are not reported as a gap") {
    ParamRing ring;
    ParamMsg a;
    a.id = 1;
    ParamMsg b;
    b.id = 2;
    REQUIRE(paramRingPush(ring, a));
    REQUIRE(paramRingPush(ring, b));

    ParamMsg first;
    ParamMsg second;
    REQUIRE(paramRingPop(ring, first));
    REQUIRE(paramRingPop(ring, second));
    CHECK_FALSE(paramSeqGapped(first.seq, second.seq));
}

TEST_CASE("param ring drain up to a sequence stops at the cutoff") {
    ParamRing ring;
    for (std::uint32_t i = 1; i <= 5; ++i) {
        ParamMsg msg;
        msg.id = i;
        REQUIRE(paramRingPush(ring, msg));
    }

    // The cutoff is inclusive, and a cutoff below every queued sequence drains
    // nothing.
    CHECK(paramRingDrainUpTo(ring, 0) == 0);
    CHECK(paramRingDrainUpTo(ring, 3) == 3);
    CHECK(ring.consumerSeq.load() == 3);

    // The entries published after the cutoff stay queued, in order and with no
    // gap: the state that carried sequence 3 does not cover them.
    ParamMsg next;
    REQUIRE(paramRingPop(ring, next));
    CHECK(next.id == 4);
    CHECK(next.seq == 4);
    CHECK_FALSE(paramSeqGapped(3, next.seq));
    REQUIRE(paramRingPop(ring, next));
    CHECK(next.id == 5);
    CHECK(next.seq == 5);
    CHECK_FALSE(paramRingPop(ring, next));
}

TEST_CASE("param ring drain up to a sequence keeps a dropped edit detectable") {
    ParamRing ring;
    for (std::uint32_t i = 1; i <= 3; ++i) {
        ParamMsg msg;
        msg.id = i;
        REQUIRE(paramRingPush(ring, msg));
    }
    // Emulate the full-ring drop at sequence 4: a real gap that early needs 512
    // messages already queued, but the effect on the counters is this one
    // store - the producer advances without anything entering the ring.
    ring.producerSeq.store(ring.producerSeq.load(std::memory_order_acquire) + 1,
                           std::memory_order_release);
    ParamMsg later;
    later.id = 5;
    REQUIRE(paramRingPush(ring, later));
    REQUIRE(ring.producerSeq.load() == 5);

    CHECK(paramRingDrainUpTo(ring, 3) == 3);

    // The delivered message skipped the dropped one, so the child still sees
    // the gap even though the state push swallowed sequences 1..3.
    ParamMsg next;
    REQUIRE(paramRingPop(ring, next));
    CHECK(next.id == 5);
    CHECK(next.seq == 5);
    CHECK(paramSeqGapped(3, next.seq));
}

TEST_CASE("control payload copies text and stays terminated") {
    // The control section is ~1 MiB; a stack instance overflows the default
    // 1 MB thread stack, so tests own it on the heap like the shared mapping.
    auto section = std::make_unique<ControlSection>();
    const char* json = "{\"ping\":{}}";

    REQUIRE(controlSetPayload(*section, json, std::char_traits<char>::length(json)));
    CHECK(section->payloadBytes.load() == std::char_traits<char>::length(json));
    CHECK(controlPayloadTerminated(*section));
    CHECK(std::string(section->payload) == std::string(json));
}

TEST_CASE("control payload refuses text that does not fit instead of truncating") {
    auto section = std::make_unique<ControlSection>();
    std::vector<char> big(kControlPayloadBytes + 1, 'x');

    CHECK_FALSE(controlSetPayload(*section, big.data(), big.size()));
    CHECK(section->payloadBytes.load() == 0);

    // One byte under the cap still fits, and still terminates.
    std::vector<char> fits(kControlPayloadBytes - 1, 'y');
    REQUIRE(controlSetPayload(*section, fits.data(), fits.size()));
    CHECK(controlPayloadTerminated(*section));
}

TEST_CASE("control begin/end write brackets the payload with an even sequence") {
    auto section = std::make_unique<ControlSection>();
    controlBeginWrite(*section);
    CHECK(section->blockSequence.load() % 2 == 1);
    controlEndWrite(*section);
    CHECK(section->blockSequence.load() % 2 == 0);
    CHECK(section->blockSequence.load() == 2);
}

TEST_CASE("param mirror coalesces edits and only works while armed") {
    PluginParamMirror mirror;
    mirror.resize(3);

    // Disarmed (no child): the listener pays one load and nothing is recorded,
    // which is what an in-process slot must cost.
    mirror.markDirty(0, 0.5f);
    CHECK(mirror.empty());
    CHECK(mirror.drain([](int, float) { return true; }) == 0);

    mirror.setArmed(true);
    mirror.markDirty(1, 0.1f);
    mirror.markDirty(1, 0.7f); // latest wins
    mirror.markDirty(2, 0.25f);
    mirror.markDirty(7, 0.9f); // out of range is ignored, not a crash
    mirror.markDirty(-1, 0.9f);

    std::vector<std::pair<int, float>> seen;
    const auto drained = mirror.drain([&seen](int index, float value) {
        seen.emplace_back(index, value);
        return true;
    });
    CHECK(drained == 2);
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].first == 1);
    CHECK(seen[0].second == 0.7f);
    CHECK(seen[1].first == 2);
    CHECK(mirror.empty());
}

TEST_CASE("a refused param push keeps the edit for the next drain") {
    PluginParamMirror mirror;
    mirror.resize(2);
    mirror.setArmed(true);
    mirror.markDirty(0, 0.4f);

    // Ring full: the sink reports the loss and the entry must survive so the
    // next tick retries it instead of the edit vanishing.
    CHECK(mirror.drain([](int, float) { return false; }) == 1);
    CHECK_FALSE(mirror.empty());

    float retried = -1.0f;
    CHECK(mirror.drain([&retried](int, float value) {
        retried = value;
        return true;
    }) == 1);
    CHECK(retried == 0.4f);
    CHECK(mirror.empty());
}

TEST_CASE("a newer edit during a refused push is not overwritten by the retry") {
    PluginParamMirror mirror;
    mirror.resize(1);
    mirror.setArmed(true);
    mirror.markDirty(0, 0.2f);

    // The sink fails *and* the plugin reports a newer value while it runs (the
    // knob keeps moving): the retry entry must hold the newer value, not the
    // one that just failed.
    CHECK(mirror.drain([&mirror](int, float) {
        mirror.markDirty(0, 0.9f);
        return false;
    }) == 1);

    float retried = -1.0f;
    CHECK(mirror.drain([&retried](int, float value) {
        retried = value;
        return true;
    }) == 1);
    CHECK(retried == 0.9f);
    CHECK(mirror.empty());
}

TEST_CASE("disarming and clearing a param mirror forgets pending edits") {
    PluginParamMirror mirror;
    mirror.resize(2);
    mirror.setArmed(true);
    mirror.markDirty(0, 0.3f);
    mirror.clear();
    CHECK(mirror.empty());
    mirror.markDirty(1, 0.6f);
    mirror.setArmed(false);
    mirror.clear();
    CHECK(mirror.empty());
    CHECK(mirror.drain([](int, float) { return true; }) == 0);
}

TEST_CASE("control op names match the wire vocabulary") {
    CHECK(std::string(controlOpName(ControlOp::prepare)) == "prepare");
    CHECK(std::string(controlOpName(ControlOp::setState)) == "setState");
    CHECK(std::string(controlOpName(ControlOp::getState)) == "getState");
    CHECK(std::string(controlOpName(ControlOp::getLatency)) == "getLatency");
    CHECK(std::string(controlOpName(ControlOp::ping)) == "ping");
    CHECK(std::string(controlOpName(ControlOp::getParameters)) == "getParameters");
    CHECK(std::string(controlOpName(ControlOp::none)) == "none");
    CHECK(static_cast<std::uint32_t>(ControlOp::getParameters) == 6);
}

TEST_CASE("ui host section exposes distinct command values") {
    const std::uint32_t ops[] = {
        static_cast<std::uint32_t>(UiOp::none),   static_cast<std::uint32_t>(UiOp::show),
        static_cast<std::uint32_t>(UiOp::hide),   static_cast<std::uint32_t>(UiOp::setState),
        static_cast<std::uint32_t>(UiOp::close),  static_cast<std::uint32_t>(UiOp::ping),
        static_cast<std::uint32_t>(UiOp::getState)};
    // Every command shares one op field, so no two values may collide.
    for (std::size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); ++i) {
        for (std::size_t j = i + 1; j < sizeof(ops) / sizeof(ops[0]); ++j) {
            CHECK(ops[i] != ops[j]);
        }
    }
    auto section = std::make_unique<UiSection>();
    CHECK(section->hostReady.load() == 0);
    CHECK(section->editorHwnd.load() == 0);
    CHECK(section->payload[0] == '\0');
}

TEST_CASE("ui audio ring round-trips blocks and format") {
    UiAudioRing ring;
    const float input[8] = {0.1f, -0.1f, 0.2f, -0.2f, 0.3f, -0.3f, 0.4f, -0.4f};
    REQUIRE(uiAudioWrite(ring, input, 4, 48000.0, 512));
    CHECK(uiAudioAvailable(ring) == 4);

    float output[8] = {};
    double rate = 0.0;
    int block = 0;
    CHECK(uiAudioRead(ring, output, 8, rate, block) == 4);
    CHECK(rate == 48000.0);
    CHECK(block == 512);
    for (int i = 0; i < 8; ++i) CHECK(output[i] == input[i]);
    CHECK(uiAudioAvailable(ring) == 0);
}

TEST_CASE("ui audio ring keeps the format stable for buffered audio") {
    UiAudioRing ring;
    const float first[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    REQUIRE(uiAudioWrite(ring, first, 2, 44100.0, 256));

    const float second[4] = {0.5f, 0.6f, 0.7f, 0.8f};
    CHECK_FALSE(uiAudioWrite(ring, second, 2, 48000.0, 512));

    float output[4] = {};
    double rate = 0.0;
    int block = 0;
    REQUIRE(uiAudioRead(ring, output, 4, rate, block) == 2);
    CHECK(rate == 44100.0);
    CHECK(block == 256);

    REQUIRE(uiAudioWrite(ring, second, 2, 48000.0, 512));
    REQUIRE(uiAudioRead(ring, output, 4, rate, block) == 2);
    CHECK(rate == 48000.0);
    CHECK(block == 512);
}

TEST_CASE("ui audio ring wraps a block across the end") {
    UiAudioRing ring;
    double rate = 0.0;
    int block = 0;
    std::vector<float> silence(kUiAudioFrames * 2, 0.0f);
    REQUIRE(uiAudioWrite(ring, silence.data(), kUiAudioFrames - 2, 44100.0, 256));
    REQUIRE(uiAudioRead(ring, silence.data(), kUiAudioFrames - 2, rate, block)
            == kUiAudioFrames - 2);

    const float tail[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    REQUIRE(uiAudioWrite(ring, tail, 4, 44100.0, 256));
    float output[8] = {};
    REQUIRE(uiAudioRead(ring, output, 8, rate, block) == 4);
    for (int i = 0; i < 8; ++i) CHECK(output[i] == tail[i]);
}

TEST_CASE("ui audio ring refuses a full block without partial writes") {
    UiAudioRing ring;
    std::vector<float> block(kUiAudioFrames * 2, 1.0f);
    REQUIRE(uiAudioWrite(ring, block.data(), kUiAudioFrames, 48000.0, 512));
    const auto before = ring.writeFrame.load();
    const float extra[2] = {9.0f, 9.0f};
    CHECK_FALSE(uiAudioWrite(ring, extra, 1, 48000.0, 512));
    CHECK(ring.writeFrame.load() == before);
}
