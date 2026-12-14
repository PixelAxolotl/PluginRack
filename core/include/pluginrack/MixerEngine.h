#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "pluginrack/AudioBlock.h"
#include "pluginrack/EqEngine.h"
#include "pluginrack/DynamicsEffect.h"
#include "pluginrack/MultibandEffect.h"
#include "pluginrack/DeEsserEffect.h"
#include "pluginrack/LimiterEffect.h"
#include "pluginrack/FeedbackSuppressorEffect.h"
#include "pluginrack/GeneratorEffect.h"
#include "pluginrack/InsertChain.h"
#include "pluginrack/Meters.h"
#include "pluginrack/PluginHost.h"
#include "pluginrack/Recorder.h"
#include "pluginrack/Scene.h"
#include "pluginrack/SceneAvailability.h"
#include "pluginrack/TapDelay.h"

namespace pluginrack {

class MixerEngine {
public:
    MixerEngine();

    void setPluginFactory(IPluginFactory* factory) noexcept;
    // Scene-v6 opt-in for non-finite scrubbing. Must be set before prepare()
    // so the owned InsertChains inherit it; render() reads the same flag.
    void setScrubEnabled(bool enabled) noexcept { scrubEnabled_ = enabled; }
    // Returns false and fills *error when the scene is invalid or has no outputs.
    bool prepare(const Scene& scene, int maxBlockFrames, std::string* error);
    // Availability overload: stopped channels render silence and disabled
    // outputs are written as silence; the rest of the scene renders.
    bool prepare(const Scene& scene, const SceneAvailability& availability,
                 int maxBlockFrames, std::string* error);
    void render(std::span<const AudioBlock> channelInputs,
                std::span<AudioBlock> outputBlocks) noexcept;
    std::vector<std::uint32_t> failedPluginSlots() const;
    // Non-finite samples replaced with silence inside the render path,
    // including those scrubbed by the per-strip insert chains.
    std::uint64_t scrubbedSamples() const;
    const MeterBank& meters() const noexcept;
    // Live recording tap. The recorder must outlive rendering; set it while
    // the engine is not rendering. render() offers each armed strip's block to
    // it (channels pre- or post-fader per the recorder's tap point, buses and
    // outputs post-fader); strips without a track are ignored.
    void setRecorder(MultiTrackRecorder* recorder) noexcept { recorder_ = recorder; }
    // EQ mutation API, indexed by scene-order position; out-of-range indexes
    // are ignored. setChannelEq/setOutputEq swap bands (bypass state kept);
    // setChannelEqBypassed/setOutputEqBypassed gate processing live without
    // re-prepare, and bypassing resets filter state so re-enabling starts
    // clean. These four are safe to call while the audio thread renders:
    // an internal mutex serializes them against render()'s EQ taps
    // (mirrors the app-side stateLock pattern). prepare() keeps its
    // existing contract: message thread with rendering stopped.
    void setChannelEq(int ch, const std::vector<EqBand>& bands);
    void setOutputEq(int out, const std::vector<EqBand>& bands);
    void setChannelEqBypassed(int ch, bool bypassed);
    void setOutputEqBypassed(int out, bool bypassed);

private:
    struct ChannelCache {
        float gain = 0.0f;
        float trim = 1.0f; // applied at the strip input, before the chain
        float panLeft = 0.0f;
        float panRight = 0.0f;
        bool muted = false;
        bool soloed = false;
    };

    struct RouteCache {
        std::size_t channelIndex = 0;
        std::size_t outputIndex = 0;
        // The live engine treats the two sides independently; a route that
        // only stored one level rendered a split send as a matched pair.
        float sendGainL = 0.0f;
        float sendGainR = 0.0f;
        std::size_t tapIndex = 0;
        int delaySamples = 0;
        // Destination join, resolved in prepare. An Input destTap keeps the
        // historical whole-strip landing (summed before the chain); any other
        // row joins mid-chain through the destination strip's feed buffer.
        Tap destTap{Tap::Kind::Input};
        std::size_t destFeed = 0;
        bool destJoinsFeed = false;
    };

    struct BusCache {
        float gain = 0.0f;
        float trim = 1.0f;
        bool muted = false;
    };

    struct BusSendCache {
        std::size_t channelIndex = 0;
        std::size_t busIndex = 0;
        float sendGainL = 0.0f;
        float sendGainR = 0.0f;
        std::size_t tapIndex = 0;
        int delaySamples = 0;
        Tap destTap{Tap::Kind::Input};
        std::size_t destFeed = 0;
        bool destJoinsFeed = false;
    };

    struct BusRouteCache {
        std::size_t busIndex = 0;
        std::size_t outputIndex = 0;
        float sendGainL = 0.0f;
        float sendGainR = 0.0f;
        std::size_t tapIndex = 0;
        int delaySamples = 0;
        Tap destTap{Tap::Kind::Input};
        std::size_t destFeed = 0;
        bool destJoinsFeed = false;
    };

    struct BusBusSendCache {
        std::size_t fromBusIndex = 0;
        std::size_t toBusIndex = 0;
        float sendGainL = 0.0f;
        float sendGainR = 0.0f;
        std::size_t tapIndex = 0;
        int delaySamples = 0;
        Tap destTap{Tap::Kind::Input};
        std::size_t destFeed = 0;
        bool destJoinsFeed = false;
    };

    // One strip's built-in processing, in the order the scene asked for.
    // Every effect family lives in its own vector because the processors
    // differ; `steps` is the one list that says what runs when.
    struct Step {
        ChainItemType type = ChainItemType::Insert;
        std::size_t index = 0;
        std::uint32_t id = 0;
        // Item taps name a row by (id, type); only the row that owns the tap
        // pushes the ring, so a duplicate row cannot republish it.
        bool tapOwned = true;
    };

    struct TapState {
        Tap tap;
        DelayRing ring;
        int latencySamples = 0;
    };

    struct TapPush {
        std::vector<TapState>* taps = nullptr;
        float* left = nullptr;
        float* right = nullptr;
        int frames = 0;
    };
    static void pushItemTap(void* ctx, ChainItemType type, std::uint32_t itemId);
    static void pushInsertTap(void* ctx, std::uint32_t itemId);

    struct StripDsp {
        EqEngine eq;
        bool eqEnabled = false;
        std::vector<DynamicsProcessor> dynamics;
        std::vector<MultibandProcessor> multiband;
        std::vector<DeEsserProcessor> deEssers;
        std::vector<LimiterProcessor> limiters;
        std::vector<FeedbackSuppressorProcessor> feedbackSuppressors;
        std::vector<SpectralDenoiserProcessor> spectralDenoisers;
        std::vector<GeneratorProcessor> generators;
        std::vector<DelayProcessor> delays;
        std::vector<ReverbProcessor> reverbs;
        std::vector<SaturationProcessor> saturations;
        std::vector<Step> steps;
    };

    // Mutex and DSP state grouped behind one pointer so MixerEngine stays
    // move-constructible (the class is returned by value from prepare
    // helpers); exactly one owner sees the mutex, render() and the four
    // setters are its only users.
    struct DspState {
        std::mutex mutex;
        std::vector<StripDsp> channels;
        std::vector<StripDsp> outputs;
        std::vector<StripDsp> buses;
    };

    static StripDsp buildStrip(const Strip& source, double sampleRate, int maxFrames);
    static void processStrip(StripDsp& strip, float* left, float* right, int frames,
                             void (*afterStep)(void*, ChainItemType, std::uint32_t) = nullptr,
                             void* ctx = nullptr);
    // Same pass over a step subrange [begin, end): a destination feed joins
    // the strip between segments. processStrip is the full-range case.
    static void processStripRange(StripDsp& strip, float* left, float* right, int frames,
                                  std::size_t begin, std::size_t end,
                                  void (*afterStep)(void*, ChainItemType, std::uint32_t) = nullptr,
                                  void* ctx = nullptr);

    std::vector<ChannelCache> channels_;
    std::vector<RouteCache> routes_;
    std::vector<BusCache> buses_;
    std::vector<BusSendCache> busSends_;
    std::vector<BusRouteCache> busRoutes_;
    // Output fader/mute, applied after the output inserts like the app.
    std::vector<float> outputGains_;
    std::vector<char> outputMuted_;
    std::vector<char> outputMono_;    // layout Mono: copy L over R after the fader
    std::vector<char> outputFlipped_; // swap L/R after the layout fold
    std::vector<float> scratch_;
    std::vector<float> accumulators_;
    std::vector<float> busBuffers_;
    std::vector<float> tapScratch_;
    // One ring per channel tap the scene actually uses, one per bus tap,
    // plus one compensation ring per bus for the post-fader alignment.
    std::vector<std::vector<TapState>> channelTaps_;
    std::vector<std::vector<TapState>> busTaps_;
    std::vector<BusBusSendCache> busBusSends_;
    std::vector<std::size_t> busProcessOrder_;
    // Mid-chain destination joins, one feed buffer per used join point.
    // A join fires before its chain row runs, so the feed enters at the
    // named row and flows through it and everything below; taps captured
    // while the walk runs see the same order. postFader joins fire after
    // the fader instead and skip the strip walk entirely. The row walk
    // renders rows in chain order — built-ins and VST slots interleaved —
    // matching the billing, which is cumulative in row order.
    struct DestFeedPoint {
        int joinRow = -1;
        bool postFader = false;
        bool operator==(const DestFeedPoint&) const = default;
    };
    std::vector<std::vector<DestFeedPoint>> busFeedPoints_;
    std::vector<std::vector<DestFeedPoint>> outputFeedPoints_;
    // One entry per chain row for the render row walk. slot is the VST-chain
    // position for live-insert rows, -1 for rows the chain skips (built-ins
    // and stale inserts run as strip steps); id names the row so a row with
    // no chain object (no factory) still pushes its Item tap as a wire.
    // Slot order follows row order, so the walk can interleave slots and
    // steps by row.
    struct RowSlot {
        int slot = -1;
        std::uint32_t id = 0;
    };
    std::vector<std::vector<RowSlot>> channelRowSlots_;
    std::vector<std::vector<RowSlot>> busRowSlots_;
    std::vector<std::vector<RowSlot>> outputRowSlots_;
    std::vector<std::vector<std::size_t>> busFeedOrder_;
    std::vector<std::vector<std::size_t>> outputFeedOrder_;
    std::vector<float> busFeedBuffers_;
    std::vector<float> outputFeedBuffers_;
    std::vector<std::size_t> busFeedBase_;
    std::vector<std::size_t> outputFeedBase_;
    std::vector<DelayRing> busCompensation_;
    std::vector<int> busLatencies_;
    std::vector<std::unique_ptr<InsertChain>> insertChains_;
    std::vector<std::unique_ptr<InsertChain>> outputInsertChains_;
    std::vector<std::unique_ptr<InsertChain>> busInsertChains_;
    std::unique_ptr<DspState> dsp_;
    IPluginFactory* pluginFactory_ = nullptr;
    MultiTrackRecorder* recorder_ = nullptr;
    std::vector<char> stoppedChannels_;
    std::vector<char> disabledOutputs_;
    std::vector<std::uint32_t> channelIds_;
    std::vector<std::uint32_t> outputIds_;
    std::vector<std::uint32_t> busIds_;
    MeterBank meters_;
    std::uint64_t scrubbedSamples_ = 0;
    bool scrubEnabled_ = false;
    double sampleRate_ = 48000.0;
    std::size_t outputCount_ = 0;
    int maxBlockFrames_ = 0;
    bool anySolo_ = false;
    // Listen solo: active only when the scene asks for it and has a monitor
    // output. The soloed sum is built in monitorScratch_ (prepare-sized).
    bool listenActive_ = false;
    bool listenAfterFader_ = false;
    int monitorIndex_ = -1;
    std::vector<float> monitorScratch_;
};

} // namespace pluginrack
