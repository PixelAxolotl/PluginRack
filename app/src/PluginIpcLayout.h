#pragma once

// Shared-memory payload layouts for the plugin host IPC, kept free of JUCE so
// the core test binary can cover them (the same reason NamedSection.h and
// NamedEvent.h are JUCE-free). PluginHostIpc.h includes this header and adds
// the juce::String helpers.
//
// All structures here live in a named section created by the app and opened by
// the child process. They are only ever accessed through the accessors below;
// no code memcpy's them, because the mapping address differs per process.
//
// Threading model, per ring: single producer, single consumer. The producer
// writes the slot first and only then publishes the new head with release
// ordering; the consumer reads the head with acquire ordering before touching
// the slot. That is why the rings need no even/odd torn-read marker (the audio
// block still uses one: several writers-slot fields there are published as a
// group, see SharedAudioBlock::blockSequence).
//
// On x64 the atomic<unsigned long long> members are lock-free and a zeroed
// mapping is a valid initial state, which is what the app relies on when it
// creates the section. SharedAudioBlock is the exception
// to the std::atomic rule: its sequence, responseSequence and blockSequence
// are plain volatile std::uint64_t. Each has at most one writer at a time
// (blockSequence alternates: the app writes it while publishing a block, the
// host while acking, and the request/ack event handshake orders the two),
// aligned 64-bit stores are never torn on x64, and readers only compare
// counters or test blockSequence for even/odd, so volatile alone keeps them
// honest across the event waits.

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pluginHostIpc {

constexpr int kMaxBlockFrames = 8192;
inline constexpr int kUiAudioFrames = kMaxBlockFrames * 4;
static_assert((kUiAudioFrames & (kUiAudioFrames - 1)) == 0, "ui audio ring size must be a power of two");

struct UiAudioRing {
    std::atomic<std::uint64_t> writeFrame{0}; // producer publishes here
    std::atomic<std::uint64_t> readFrame{0}; // consumer publishes here
    std::atomic<std::uint64_t> sampleRateBits{0};
    std::atomic<int> blockSize{0};
    float samples[kUiAudioFrames * 2] = {};
};

// Single producer, single consumer. The writer stores the format fields
// before publishing writeFrame with release ordering; the reader loads
// writeFrame with acquire before touching the samples. A full ring refuses
// the block outright: no partial writes, so the reader never sees a torn
// block. The format only changes while the ring is empty, so buffered audio
// is never labelled with the next block's format.
inline bool uiAudioWrite(UiAudioRing& ring, const float* interleaved, int frames, double sampleRate,
                         int blockSize) noexcept {
    if (frames <= 0 || interleaved == nullptr) return false;
    const auto write = ring.writeFrame.load(std::memory_order_relaxed);
    const auto read = ring.readFrame.load(std::memory_order_acquire);
    const std::uint64_t used = write - read;
    if (static_cast<std::uint64_t>(frames) > static_cast<std::uint64_t>(kUiAudioFrames) - used)
        return false;
    if (used > 0) {
        const auto currentRate =
            std::bit_cast<double>(ring.sampleRateBits.load(std::memory_order_acquire));
        if (currentRate != sampleRate || ring.blockSize.load(std::memory_order_acquire) != blockSize)
            return false;
    }
    constexpr std::uint64_t mask = static_cast<std::uint64_t>(kUiAudioFrames - 1);
    const std::uint32_t start = static_cast<std::uint32_t>(write & mask);
    const std::uint32_t first =
        (static_cast<std::uint32_t>(frames) < static_cast<std::uint32_t>(kUiAudioFrames) - start)
            ? static_cast<std::uint32_t>(frames)
            : static_cast<std::uint32_t>(kUiAudioFrames) - start;
    std::memcpy(ring.samples + start * 2, interleaved, first * 2 * sizeof(float));
    const std::uint32_t second = static_cast<std::uint32_t>(frames) - first;
    if (second > 0) std::memcpy(ring.samples, interleaved + first * 2, second * 2 * sizeof(float));
    if (used == 0) {
        ring.sampleRateBits.store(std::bit_cast<std::uint64_t>(sampleRate), std::memory_order_release);
        ring.blockSize.store(blockSize, std::memory_order_release);
    }
    ring.writeFrame.store(write + static_cast<std::uint64_t>(frames), std::memory_order_release);
    return true;
}

inline int uiAudioAvailable(const UiAudioRing& ring) noexcept {
    const auto write = ring.writeFrame.load(std::memory_order_acquire);
    const auto read = ring.readFrame.load(std::memory_order_acquire);
    return static_cast<int>(write - read);
}

// Copies at most maxFrames and never more than available. Empty (or a null
// destination) reads zero frames and leaves readFrame untouched.
inline int uiAudioRead(UiAudioRing& ring, float* interleaved, int maxFrames, double& sampleRate,
                       int& blockSize) noexcept {
    if (interleaved == nullptr || maxFrames <= 0) return 0;
    const auto write = ring.writeFrame.load(std::memory_order_acquire);
    const auto read = ring.readFrame.load(std::memory_order_relaxed);
    const std::uint64_t available = write - read;
    std::uint64_t toRead = available;
    if (toRead > static_cast<std::uint64_t>(maxFrames)) toRead = static_cast<std::uint64_t>(maxFrames);
    if (toRead == 0) {
        sampleRate = std::bit_cast<double>(ring.sampleRateBits.load(std::memory_order_acquire));
        blockSize = ring.blockSize.load(std::memory_order_acquire);
        return 0;
    }
    constexpr std::uint64_t mask = static_cast<std::uint64_t>(kUiAudioFrames - 1);
    const std::uint32_t start = static_cast<std::uint32_t>(read & mask);
    const std::uint32_t first =
        (toRead < static_cast<std::uint64_t>(kUiAudioFrames - start))
            ? static_cast<std::uint32_t>(toRead)
            : static_cast<std::uint32_t>(kUiAudioFrames - start);
    std::memcpy(interleaved, ring.samples + start * 2, first * 2 * sizeof(float));
    const std::uint32_t second = static_cast<std::uint32_t>(toRead) - first;
    if (second > 0) std::memcpy(interleaved + first * 2, ring.samples, second * 2 * sizeof(float));
    sampleRate = std::bit_cast<double>(ring.sampleRateBits.load(std::memory_order_acquire));
    blockSize = ring.blockSize.load(std::memory_order_acquire);
    ring.readFrame.store(read + toRead, std::memory_order_release);
    return static_cast<int>(toRead);
}
inline constexpr std::uint32_t kSharedAudioFormatVersion = 2;

struct SharedAudioBlock {
    volatile std::uint64_t sequence = 0;
    volatile std::uint64_t responseSequence = 0;
    volatile std::uint64_t blockSequence = 0;
    int numFrames = 0;
    int bufferSize = 0;
    double sampleRate = 0.0;
    std::int32_t latencySamples = 0;
    std::uint32_t formatVersion = kSharedAudioFormatVersion;
    std::uint32_t keyChannels = 0;
    float interleave[kMaxBlockFrames * 2] = {};
    float key[kMaxBlockFrames * 2] = {};
};

// Copies the side-chain key bus into the shared block when the caller passed
// a complete one. Only the submit path writes here (audio thread); the child
// reads keyChannels to decide whether block->key holds this block's key.
inline void packKeyBus(SharedAudioBlock& block, const float* keyL, const float* keyR,
                       int keySamples, int numSamples, int frames) {
    const bool hasKey = keyL != nullptr && keyR != nullptr && keySamples >= numSamples;
    block.keyChannels = hasKey ? 2u : 0u;
    if (hasKey) {
        for (int i = 0; i < frames; ++i) {
            block.key[i * 2] = keyL[i];
            block.key[i * 2 + 1] = keyR[i];
        }
    }
}

// --- Parameter ring -------------------------------------------------------

constexpr std::uint32_t kParamFlagGestureActive = 1u << 0; // live edit in progress
constexpr std::uint32_t kParamFlagGestureEnd = 1u << 1; // gesture released

// Room for the plugin's own display text for one value ("-6.0 dB", "1.2 kHz").
// The app has no instance for an isolated editor (child-only slot), so it can
// never convert a normalised value into the plugin's scale itself; this field
// is what lets the touch strip read like the plugin instead of 0..1.
inline constexpr int kParamTextBytes = 32;

struct ParamMsg {
    std::uint32_t id = 0;
    // Normalised 0..1, the domain AudioProcessorParameter reports. Carrying an
    // already-normalised value keeps per-plugin conversion out of the IPC.
    float value = 0.0f;
    std::uint32_t flags = 0;
    std::uint32_t reserved = 0;
    // Display text the sender's plugin printed for `value`; empty when the
    // sender could not format it (see paramTextSet).
    char text[kParamTextBytes] = {};
    // Monotonic per-ring counters: a gap tells the receiver a message was
    // dropped (ring full) and that a full state resync is needed.
    std::uint64_t seq = 0;
};

// Copies display text into a message, truncating to the field and always
// terminating. Null or empty text clears the field, which tells the receiver
// "no text for this value" instead of leaving the previous value's text behind.
inline void paramTextSet(ParamMsg& msg, const char* text) noexcept {
    std::size_t length = 0;
    if (text != nullptr) {
        while (length < static_cast<std::size_t>(kParamTextBytes - 1) && text[length] != '\0')
            ++length;
        std::memcpy(msg.text, text, length);
    }
    msg.text[length] = '\0';
}

constexpr int kParamRingSlots = 512;
static_assert((kParamRingSlots & (kParamRingSlots - 1)) == 0, "ring size must be a power of two");

struct ParamRing {
    std::atomic<std::uint64_t> head{0}; // producer publishes here
    std::atomic<std::uint64_t> tail{0}; // consumer publishes here
    std::atomic<std::uint64_t> producerSeq{0};
    std::atomic<std::uint64_t> consumerSeq{0};
    // Consumer-side count of sequence gaps seen while draining: the parent
    // watches it (along with its own failed pushes) to know when a dropped
    // parameter edit needs a full state resync at the child.
    std::atomic<std::uint64_t> paramGapCount{0};
    ParamMsg slots[kParamRingSlots];
};

struct ParamSection {
    ParamRing toHost; // editor/app → child
};

inline bool paramRingPush(ParamRing& ring, ParamMsg msg) {
    const auto head = ring.head.load(std::memory_order_relaxed);
    const auto tail = ring.tail.load(std::memory_order_acquire);
    if (head - tail >= static_cast<std::uint64_t>(kParamRingSlots)) {
        // Full. Skipping the sequence number is deliberate: the receiver sees
        // the gap and asks for a full state resync instead of silently
        // applying a stale parameter value. The counter advances by one per
        // dropped message: the head did not move, so re-storing head + 1
        // would collapse repeated drops onto the last delivered sequence and
        // report them as "nothing lost".
        const auto nextSeq = ring.producerSeq.load(std::memory_order_relaxed) + 1;
        ring.producerSeq.store(nextSeq, std::memory_order_release);
        return false;
    }
    msg.seq = ring.producerSeq.load(std::memory_order_relaxed) + 1;
    ring.slots[head % static_cast<std::uint64_t>(kParamRingSlots)] = msg;
    ring.producerSeq.store(msg.seq, std::memory_order_release);
    ring.head.store(head + 1, std::memory_order_release);
    return true;
}

inline bool paramRingPop(ParamRing& ring, ParamMsg& msg) {
    const auto tail = ring.tail.load(std::memory_order_relaxed);
    if (tail == ring.head.load(std::memory_order_acquire)) return false;
    msg = ring.slots[tail % static_cast<std::uint64_t>(kParamRingSlots)];
    ring.consumerSeq.store(msg.seq, std::memory_order_release);
    ring.tail.store(tail + 1, std::memory_order_release);
    return true;
}

// Single-consumer drain with a sequence cutoff: discards every queued message
// whose sequence number is <= maxSeq, leaving anything the producer published
// after that cutoff queued for the caller. Used when a full state blob is
// applied at the child: the blob was snapshotted at producer sequence maxSeq,
// so entries up to that number are already inside it and applying them again
// would replay stale values over the restored state. Same release/acquire
// discipline as paramRingPop (slot read after the acquire head load, consumer
// index published with release), and it advances consumerSeq per message so
// paramRingLostMessages keeps reading correctly after the cutoff.
inline std::uint64_t paramRingDrainUpTo(ParamRing& ring, std::uint64_t maxSeq) {
    std::uint64_t drained = 0;
    for (;;) {
        const auto tail = ring.tail.load(std::memory_order_relaxed);
        if (tail == ring.head.load(std::memory_order_acquire)) break;
        const auto& slot = ring.slots[tail % static_cast<std::uint64_t>(kParamRingSlots)];
        // Sequences are published in ring order, so the first entry past the
        // cutoff means every later one is past it too.
        if (slot.seq > maxSeq) break;
        ring.consumerSeq.store(slot.seq, std::memory_order_release);
        ring.tail.store(tail + 1, std::memory_order_release);
        ++drained;
    }
    return drained;
}

// True when the producer published sequence numbers the consumer never saw.
// Call this after draining the ring: a message dropped because the ring was
// full still consumed a sequence number, so the receiver can detect the loss
// and request a full state resync instead of applying a stale value.
inline std::uint64_t paramRingLostMessages(const ParamRing& ring) {
    const auto produced = ring.producerSeq.load(std::memory_order_acquire);
    const auto consumed = ring.consumerSeq.load(std::memory_order_acquire);
    return produced > consumed ? produced - consumed : 0;
}

// True when a sequence number did not follow the previous one.
inline bool paramSeqGapped(std::uint64_t previous, std::uint64_t next) {
    return next > previous + 1;
}

// --- Control channel ------------------------------------------------------

// One request/reply in flight at a time, message/worker threads only. Large
// plugin state is chunked across several control round trips, so this bounds
// one message rather than the whole state blob; sections are pagefile-backed,
// so the committed cost is the touched pages.
constexpr std::size_t kControlPayloadBytes = 1024 * 1024 + 4096;

enum class ControlOp : std::uint32_t {
    none = 0,
    prepare = 1,
    setState = 2,
    getState = 3,
    getLatency = 4,
    ping = 5,
    getParameters = 6
};

enum class ControlStatus : std::uint32_t {
    ok = 0,
    refused = 1, // understood, declined (e.g. state over the cap)
    failed = 2   // could not do it (plugin rejected the state, no instance)
};

// A refused getState with this text means the plugin is healthy but exposes
// no state blob. The app records that as unavailable (not a timed-out stale
// capture); keep both sides on one spelling.
constexpr const char* kNoStateReply = "the plugin exposes no state";

// Handshake states for ControlSection::hostReady. Zero is the zeroed mapping
// (still starting), so there is no named pending state.
constexpr std::uint32_t kHostReadyLoaded = 1;
constexpr std::uint32_t kHostReadyFailed = 2;

struct ControlSection {
    // The child records its own process id here before it prints HOSTREADY, so
    // the app can name the process in a fault record (and a diagnostic can kill
    // exactly this child) without changing the handshake text.
    std::atomic<std::uint32_t> hostPid{0};
    // 0 = starting, 1 = plugin loaded and every channel wired, 2 = failed.
    // The app polls this for the handshake: ChildProcess::readProcessOutput
    // BLOCKS when the pipe has no data, so polling stdout would deadlock the
    // loading worker. Stdout is read only after the child has exited.
    std::atomic<std::uint32_t> hostReady{0};
    // Same even/odd discipline as the audio block: the writer marks odd while
    // filling op/payload, then marks even and only then publishes requestSeq.
    std::atomic<std::uint64_t> blockSequence{0};
    std::atomic<std::uint64_t> requestSeq{0};
    std::atomic<std::uint64_t> responseSeq{0};
    std::atomic<std::uint64_t> payloadBytes{0};
    std::atomic<std::uint32_t> op{0};
    std::atomic<std::uint32_t> status{0};
    char payload[kControlPayloadBytes] = {};
};

inline void controlBeginWrite(ControlSection& section) {
    section.blockSequence.store(section.blockSequence.load(std::memory_order_relaxed) + 1,
                                std::memory_order_release); // odd
}

inline void controlEndWrite(ControlSection& section) {
    section.blockSequence.store(section.blockSequence.load(std::memory_order_relaxed) + 1,
                                std::memory_order_release); // even
}

// Copies `text` into the section payload. Returns false (and leaves the payload
// untouched) when it would not fit, so an oversized state is a refused request
// rather than a truncated one: the length check runs before the copy, so no
// prefix of an oversized string is ever written.
inline bool controlSetPayload(ControlSection& section, const char* text, std::size_t length) {
    if (text == nullptr) return false;
    // Same accept/reject rule as before (reject when length + 1 > cap), written
    // without the addition so a SIZE_MAX length cannot wrap into a pass.
    if (length > kControlPayloadBytes - 1) return false;
    // `length` bytes plus the terminator are known to fit: the check above
    // guarantees length + 1 <= kControlPayloadBytes, so the byte after the
    // copied range is in bounds. memcpy is safe here because the source and the
    // section payload never overlap (the payload is the shared mapping).
    if (length > 0) std::memcpy(section.payload, text, length);
    section.payload[length] = '\0';
    section.payloadBytes.store(length, std::memory_order_release);
    return true;
}

// True when the payload is NUL-terminated inside the buffer. A child that
// writes a length without a terminator must be treated as failed, not parsed.
inline bool controlPayloadTerminated(const ControlSection& section) {
    const auto bytes = section.payloadBytes.load(std::memory_order_acquire);
    return bytes < kControlPayloadBytes && section.payload[bytes] == '\0';
}

inline const char* controlOpName(ControlOp op) {
    switch (op) {
        case ControlOp::prepare: return "prepare";
        case ControlOp::setState: return "setState";
        case ControlOp::getState: return "getState";
        case ControlOp::getLatency: return "getLatency";
        case ControlOp::ping: return "ping";
        case ControlOp::getParameters: return "getParameters";
        case ControlOp::none: break;
    }
    return "none";
}

// --- UI host channel --------------------------------------------------------

// One editor window per slot, hosted out-of-process so a crashing editor
// cannot take the app window with it. Same single-command discipline as the
// control channel: the app writes op/payload, the UI host answers with
// status/error. Parameter edits travel over UiParamSection's rings.
enum class UiOp : std::uint32_t { none = 0, show = 1, hide = 2, setState = 3, close = 4, ping = 5, getState = 6, prepare = 7 };

// Handshake states for UiSection::hostReady. Zero is the zeroed mapping
// (still starting), mirroring kHostReadyLoaded/kHostReadyFailed.
constexpr std::uint32_t kUiReadyLoaded = 1;
constexpr std::uint32_t kUiReadyFailed = 2;

struct UiSection {
    // The UI host records its own process id here before it publishes
    // kUiReadyLoaded, so the app can name the process in a fault record.
    std::atomic<std::uint32_t> hostPid{0};
    // 0 = starting, 1 = editor created and every channel wired, 2 = failed.
    std::atomic<std::uint32_t> hostReady{0};
    // Single-command discipline, same as the control channel: the client must
    // wait for responseSeq to catch up before publishing the next command. A
    // request that arrives more than one ahead of the last answer means an op
    // was overwritten mid-slot, so the host refuses it (never runs it) and
    // the client must resend.
    std::atomic<std::uint64_t> requestSeq{0};
    std::atomic<std::uint64_t> responseSeq{0};
    // Win32 HWND of the editor window, carried as an integer: the app embeds
    // it once hostReady reports loaded.
    std::atomic<std::uint64_t> editorHwnd{0};
    std::atomic<std::int32_t> editorWidth{0};
    std::atomic<std::int32_t> editorHeight{0};
    // Win32 HWND of the app-side parent window the editor is embedded into.
    std::atomic<std::uint64_t> parentHwnd{0};
    std::atomic<std::int32_t> x{0};
    std::atomic<std::int32_t> y{0};
    std::atomic<std::int32_t> width{0};
    std::atomic<std::int32_t> height{0};
    std::atomic<std::uint32_t> op{0};
    std::atomic<std::uint32_t> status{0};
    // Request number of the last show or prepare whose window is really where
    // it was sent. The answer comes earlier: placing a window can need the app's
    // thread, and a plugin may build its whole UI the first time it is shown.
    std::atomic<std::uint64_t> placedSeq{0};
    UiAudioRing audio;
    std::atomic<std::uint64_t> audioBlocksProcessed{0};
    // Move-gate telemetry (child writes, app reads): strips = foreign
    // WM_WINDOWPOSCHANGING move/size attempts blocked; regates = ticks where
    // the gate's WNDPROC was no longer installed (re-subclassed or new HWND).
    std::atomic<std::uint64_t> gateStrips{0};
    std::atomic<std::uint64_t> gateRegates{0};
    // Set when the window rect right after the host's own SetWindowPos does
    // not match what it asked for: something re-entered inside the call.
    std::atomic<std::uint64_t> gateReentrant{0};
    char payload[kControlPayloadBytes] = {};
    char error[512] = {};
};

struct UiParamSection {
    ParamRing toApp; // editor → app (knob moved in the embedded editor)
    ParamRing toHost; // app → editor (automation, program change)
};

} // namespace pluginHostIpc
