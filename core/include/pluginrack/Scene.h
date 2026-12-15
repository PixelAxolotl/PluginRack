#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "pluginrack/EqEngine.h"
#include "pluginrack/DynamicsEffect.h"
#include "pluginrack/MultibandEffect.h"
#include "pluginrack/DeEsserEffect.h"
#include "pluginrack/DelayEffect.h"
#include "pluginrack/LimiterEffect.h"
#include "pluginrack/ReverbEffect.h"
#include "pluginrack/SaturationEffect.h"
#include "pluginrack/FeedbackSuppressorEffect.h"
#include "pluginrack/GeneratorEffect.h"
#include "pluginrack/SpectralDenoiserEffect.h"
#include "pluginrack/Types.h"

namespace pluginrack {

// Bumped only when an older file must be read differently. The writer stamps
// this value, the reader compares against it, and the validator rejects
// anything newer, so the number lives in one place.
inline constexpr int kSchemaVersion = 20;

// Where an insert's side-chain input is fed from. None keeps the pre-v8
// behaviour (the plugin's side-chain bus is disabled). Channel and Output
// reference a live strip by id, Bus references one of the scene's buses,
// which sum their BusSends.
enum class SideChainSource { None, Channel, Output, Bus };

// Which point of the source strip is tapped. PreInsert is the raw input before
// the strip's own chain runs; PostFader is the fully processed signal after
// gain/pan. Both are saved so a session reopens with the same trigger.
enum class SideChainTap { PreInsert, PostFader };

struct InsertSlot {
    std::uint32_t id = 0;
    std::string pluginPath;
    std::string pluginName;
    // Which class inside a multi-class VST3 bundle this slot hosts. A bundle
    // can expose several processors, and the path alone cannot say which one
    // was picked. 0 means "not recorded" (scenes written before this existed,
    // or a slot filled through the file browser), and the loader falls back to
    // the bundle's first class.
    int pluginUniqueId = 0;
    bool bypassed = false;
    // Opaque base64 blob of the plugin's own state (parameters, programs,
    // samples). The core engine never interprets it; the host layer captures
    // it on save and feeds it back to the plugin when the slot is rebuilt.
    // Empty means the plugin keeps its defaults.
    std::string pluginState;
    // Save-time capture markers (schema 19). Set by the host when the child
    // state fetch raced a wedge: stale means the blob is the last known good
    // one, unavailable means no blob was ever known (pluginState is then
    // empty). Absent in older scenes; both default to false with a zero
    // timestamp.
    bool pluginStateStale = false;
    bool pluginStateUnavailable = false;
    std::int64_t pluginStateCapturedAtMs = 0;
    // Side-chain routing (schema 8). Defaults reproduce the old behaviour, so
    // scenes written before v8 load with the side-chain bus disabled.
    SideChainSource sideChainSource = SideChainSource::None;
    std::uint32_t sideChainSourceId = 0;
    SideChainTap sideChainTap = SideChainTap::PostFader;
    float sideChainGainDb = 0.0f;

    bool operator==(const InsertSlot&) const = default;
};

// A dedicated side-chain mix bus. Superseded by Bus in schema 9; kept only so
// the codec can read v8 files and migrate them.
struct AuxBus {
    std::uint32_t id = 0;
    std::string name;
    float gainDb = 0.0f;
    std::vector<std::uint32_t> sourceChannelIds;

    bool operator==(const AuxBus&) const = default;
};

enum class ChainItemType { Eq, Dynamics, Insert, Multiband, DeEsser, Limiter, FeedbackSuppressor, SpectralDenoiser, Generator, Delay, Reverb, Saturation };

struct ChainItem {
    ChainItemType type = ChainItemType::Insert;
    std::uint32_t id = 0;

    bool operator==(const ChainItem&) const = default;
};

// The one identity rule for Tap::Kind::Item, keyed by the row's (id, type).
// Built-in families mint ids independently, so a Dynamics row and a Feedback
// Suppressor row on the same strip can both be id 1; the type is what tells
// them apart. The live engine resolves both the ring it writes
// (AudioEngine::render) and the latency it bills
// (AudioEngine::tapLatencySamples) through this function, so a tap's signal
// and its delay always come from the same row. Returns -1 when no row matches.
inline int firstChainItemIndex(const std::vector<ChainItem>& chain,
                               const ChainItem& item) {
    for (int i = 0; i < static_cast<int>(chain.size()); ++i) {
        const auto& row = chain[static_cast<std::size_t>(i)];
        if (row.id == item.id && row.type == item.type) return i;
    }
    return -1;
}

// Legacy id-only lookup: a tap minted before taps carried their row's type.
// It means the first row with that id, the rule every older scene relies on.
inline int firstChainItemIndex(const std::vector<ChainItem>& chain,
                               std::uint32_t itemId) {
    for (int i = 0; i < static_cast<int>(chain.size()); ++i) {
        if (chain[static_cast<std::size_t>(i)].id == itemId) return i;
    }
    return -1;
}

// A point in a channel's audio path that a send taps. Input is the trimmed
// signal before the chain, Output is the post-fader signal, and Item is the
// output of one chain item (identified by ChainItem::id and type so reordering
// the chain keeps the tap on the same processor). Output is the default, which
// reproduces the pre-schema-10 behaviour.
//
// Item ids are not unique across families: every built-in family mints its own
// id 1. A tap minted now therefore carries the row's type too, which is what
// tells a Gate row (Dynamics, id 1) apart from a Feedback Suppressor row (id 1)
// on the same strip. Taps loaded from older scenes have no type; they keep the
// historical meaning "the first chain row with that id" (firstChainItemIndex).
struct Tap {
    enum class Kind { Input, Item, Output };

    Kind kind = Kind::Output;
    std::uint32_t itemId = 0;
    // True when itemType names the tapped row. False is a legacy id-only tap.
    bool hasItemType = false;
    ChainItemType itemType = ChainItemType::Insert;

    bool operator==(const Tap&) const = default;
};

// Resolve an Item tap to a row index using the one identity rule: a typed tap
// matches its own (id, type) row, a legacy tap matches the first row with its
// id. Returns -1 when nothing matches (a row that left the chain).
inline int firstChainItemIndex(const std::vector<ChainItem>& chain, const Tap& tap) {
    if (tap.kind != Tap::Kind::Item) return -1;
    if (!tap.hasItemType) return firstChainItemIndex(chain, tap.itemId);
    return firstChainItemIndex(chain, ChainItem{tap.itemType, tap.itemId});
}

// Fill in a legacy Item tap's type from the first row that carries its id, so
// the tap points at one row for good. Untyped taps that match nothing (a row
// that left the chain) are returned unchanged.
inline Tap resolveItemTap(const std::vector<ChainItem>& chain, Tap tap) {
    if (tap.kind != Tap::Kind::Item || tap.hasItemType) return tap;
    const int index = firstChainItemIndex(chain, tap.itemId);
    if (index >= 0) {
        tap.hasItemType = true;
        tap.itemType = chain[static_cast<std::size_t>(index)].type;
    }
    return tap;
}

// Everything a channel and an output share: identity, level, inserts, the
// effect chain and the EQ. Both strip kinds render through the same
// MixerEngine::StripDsp, so a field that changes the audio path belongs here
// and reaches both at once.
struct Strip {
    std::uint32_t id = 0;
    std::string name;
    // File name this strip records under (patch). Empty means "use the strip
    // name". Additive: absent in older scenes.
    std::string recordName;
    ChannelLayout layout = ChannelLayout::Stereo;
    float gainDb = 0.0f;
    bool muted = false;
    std::vector<InsertSlot> inserts;
    std::vector<DynamicsEffect> effects = defaultDynamicsEffects();
    std::vector<MultibandEffect> multibandEffects;
    std::vector<DeEsserEffect> deEsserEffects;
    std::vector<LimiterEffect> limiterEffects;
    std::vector<FeedbackSuppressorEffect> feedbackSuppressorEffects;
    std::vector<SpectralDenoiserEffect> spectralDenoiserEffects;
    // Test-tone generators (additive; absent in older scenes).
    std::vector<GeneratorEffect> generatorEffects;
    std::vector<DelayEffect> delayEffects;
    std::vector<ReverbEffect> reverbEffects;
    std::vector<SaturationEffect> saturationEffects;
    float multibandRtaOffsetDb = 0.0f;
    int multibandRtaWeighting = 0;
    float deEsserRtaOffsetDb = 0.0f;
    int deEsserRtaWeighting = 0;
    float feedbackSuppressorRtaOffsetDb = 0.0f;
    int feedbackSuppressorRtaWeighting = 0;
    std::vector<ChainItem> chain;
    bool eqEnabled = false;
    std::vector<EqBand> eqBands = defaultEqBands();
    // Post-EQ delay in milliseconds, 0..EqEngine::kMaxDelayMs; 0 keeps the
    // chain undelayed. Like the bands it only runs while eqEnabled.
    float eqDelayMs = 0.0f;
    // Strip identity hue in degrees; 0 means "assign on load" so old scenes
    // still get a colour.
    float colourHue = 0.0f;
    // Polarity flip applied after the EQ runs (inverts phase).
    bool eqPhaseFlip = false;
    // RTA display offset in dB, shown relative to the default view (0 ==
    // default). Display only: it never touches the audio path, but it is
    // saved so the analyzer looks the same when the scene comes back.
    float eqRtaOffsetDb = 0.0f;
    // Analyzer weighting: 0 = Z (flat), 1 = A, 2 = C. Display only.
    int eqRtaWeighting = 0;

    bool operator==(const Strip&) const = default;
};

struct Channel : Strip {
    // Inputs default to mono; a scene can widen them.
    Channel() { layout = ChannelLayout::Mono; }

    SourceKind sourceKind = SourceKind::Hardware;
    std::string sourceDeviceId;
    // SourceKind::Recording only (additive optional fields; absent in older
    // scenes, which therefore load unchanged). The WAV to play through the
    // strip and whether it loops. An empty or missing file is silence, never a
    // load error; the transport position is session state and is not saved.
    std::string playbackFile;
    bool playbackLoop = false;
    std::vector<int> inputChannels{0};
    float trimDb = 0.0f;
    float pan = 0.0f;
    bool soloed = false;

    bool operator==(const Channel&) const = default;
};

struct Output : Strip {
    OutputKind kind = OutputKind::Physical;
    std::string deviceId;
    bool flipped = false;
    // Zero-based device channel pair this output plays on: 0 plays device
    // channels 1/2, 2 plays 3/4, and so on. Absent in scenes written before
    // schema 12, where every output played 1/2.
    int firstChannel = 0;
    // Monitor output: in Listen solo mode it carries the soloed channels
    // instead of its normal mix. At most one output may be the monitor.
    // Absent in older scenes (false).
    bool monitor = false;

    bool operator==(const Output&) const = default;
};

// A group / parallel bus (schema 9). It is a full strip, so inserts, the
// effect chain, EQ, fader and mute all work exactly as they do on a channel or
// output; only its place in the routing is new.
struct Bus : Strip {
    // Input trim applied to the summed sends before the strip chain, like a
    // channel's trim on its incoming signal.
    float trimDb = 0.0f;
    // A recorded WAV played through the bus in place of what is sent to it.
    // Empty = the live sends. Like a channel's, it belongs to the session:
    // snapshots neither store nor change it.
    std::string playbackFile;
    bool playbackLoop = false;

    bool operator==(const Bus&) const = default;
};

struct BusSend {
    std::uint32_t channelId = 0;
    std::uint32_t busId = 0;
    float sendGainDb = 0.0f;
    std::optional<float> sendGainDbR;
    Tap tap;
    // Where the feed lands in the destination chain: Input is the historical
    // whole-strip landing before the chain, Item enters at that row (the feed
    // flows through it and everything below), Output joins post-fader.
    Tap destTap{Tap::Kind::Input};

    bool operator==(const BusSend&) const = default;
};

struct Route {
    std::uint32_t channelId = 0;
    std::uint32_t outputId = 0;
    float sendGainDb = 0.0f;
    // Right-side send level when it differs from the left. Absent means "same
    // as sendGainDb", so scenes written before the split restore a matched
    // pair. Only written to JSON when the two sides actually differ. The live
    // engine and the offline MixerEngine both apply the sides independently.
    std::optional<float> sendGainDbR;
    Tap tap;
    // Destination row in the output chain, same meaning as BusSend::destTap.
    Tap destTap{Tap::Kind::Input};

    bool operator==(const Route&) const = default;
};

struct BusRoute {
    std::uint32_t busId = 0;
    std::uint32_t outputId = 0;
    float sendGainDb = 0.0f;
    std::optional<float> sendGainDbR;
    Tap tap;
    // Destination row in the output chain, same meaning as BusSend::destTap.
    Tap destTap{Tap::Kind::Input};

    bool operator==(const BusRoute&) const = default;
};

// Bus -> bus send (schema 20). Mirrors BusSend, but the source is a bus tap
// so a bus can feed another bus. Whole-strip landing: the sum enters the
// destination bus pre-chain, like every other send.
struct BusBusSend {
    std::uint32_t fromBusId = 0;
    std::uint32_t toBusId = 0;
    float sendGainDb = 0.0f;
    std::optional<float> sendGainDbR;
    Tap tap;
    // Destination row in the destination bus chain, same meaning as
    // BusSend::destTap.
    Tap destTap{Tap::Kind::Input};

    bool operator==(const BusBusSend&) const = default;
};

// One stream the Settings page watches for auto-reload. Identified by the
// strip that owns it, so renaming a strip does not lose the selection.
struct WatchedDevice {
    bool isInput = false;
    std::uint32_t stripId = 0;

    bool operator==(const WatchedDevice&) const = default;
};

// The audio engine settings a session is tuned with: buffer sizes, the
// low-latency trade-offs, and whether watched devices reopen themselves after
// an error. Saved with the scene so a load restores the same running setup.
struct AudioSettings {
    int inputBuffer = 0;
    int outputBuffer = 0;
    // Beta latency tuning is an explicit opt-in. This marker lets older
    // scenes that happened to contain tuning keys migrate back to the stable
    // defaults instead of silently enabling the aggressive modes on startup.
    bool latencyTuningOptIn = false;
    // Scene v5 graduated the two bounded low-latency switches in the engine's
    // own defaults (a fresh session runs with them on), but the schema stays
    // conservative: an absent key means off, and pre-v5 scenes never opt in.
    bool lowLatencyInput = false;
    bool preferExclusive = false;
    bool lowLatencyOutputs = false;
    bool minimalClockFifo = false;
    bool fullDuplexInput = false;
    bool autoReloadDevices = false;
    std::vector<WatchedDevice> watchedDevices;
    // Scene v6 audio-pipeline hardening. Optional and off by default, so a
    // pre-v6 save keeps its exact behaviour until the user opts in. Once a
    // scene is saved with them on, the switch travels with the session.
    bool slicedRender = false;
    bool nonFiniteScrub = false;
    bool healthReload = false;
    // Scene v7: opt-in cap for JUCE's WASAPI channel-count probe. Off by
    // default; pre-v7 saves never turn it on.
    bool wasapiProbeCapEnabled = false;
    int wasapiProbeCapChannels = 8;
    // Health thresholds travel with the scene; defaults are the proposed
    // values when a save predates v6.
    double healthYellowUnderrunsPerMinute = 1.0;
    double healthRedUnderrunsPerMinute = 10.0;
    double healthPinnedToEdgeMs = 5000.0;
    // Refresh rate of the Rack view's insert thumbnails, in frames per
    // second. Not an audio stream option, but it saves and loads with the
    // rest so a session comes back looking the way it was left.
    int rackThumbnailFps = 15;
    // Whether automatic delay compensation is on. Optional because a scene
    // saved before the switch travelled with the session must leave the live
    // setting alone; an explicit value round-trips and restores it.
    std::optional<bool> latencyCompensation;

    bool operator==(const AudioSettings&) const = default;
};

// How soloing behaves. SoloInPlace (default) silences every non-soloed channel
// on all outputs. Listen leaves the main mix alone and sends the soloed
// channels to the monitor output only (PFL, or AFL when listenAfterFader).
enum class SoloMode { SoloInPlace, Listen };

struct Scene {
    int schemaVersion = kSchemaVersion;
    std::string name;
    double sampleRate = 48000;
    int bufferFrames = 256;
    std::vector<Channel> channels;
    std::vector<Output> outputs;
    std::vector<Bus> buses;
    std::vector<Route> routes;
    std::vector<BusSend> busSends;
    std::vector<BusRoute> busRoutes;
    std::vector<BusBusSend> busBusSends;
    // Absent in scenes written before schema 4; loading one then leaves the
    // live tuning alone instead of resetting it to the defaults.
    std::optional<AudioSettings> audio;
    // Additive optional fields; defaults match scenes written without them.
    SoloMode soloMode = SoloMode::SoloInPlace;
    bool listenAfterFader = false;

    bool operator==(const Scene&) const = default;
};

} // namespace pluginrack
