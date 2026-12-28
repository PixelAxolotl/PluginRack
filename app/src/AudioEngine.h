#pragma once

#include "AnalyzerConfig.h"
#include "DiskScan.h"

#include <JuceHeader.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <pluginrack/AudioTelemetry.h>
#include <pluginrack/AutoReload.h>
#include <pluginrack/ClockFailover.h>
#include <pluginrack/DeviceCache.h>
#include <pluginrack/EqEngine.h>
#include <pluginrack/LatencyProfile.h>
#include <pluginrack/LoudnessMeter.h>
#include <pluginrack/LoudnessStats.h>
#include <pluginrack/SpectrumTap.h>
#include <pluginrack/StripMetering.h>
#include <pluginrack/Meters.h>
#include <pluginrack/FilePlayer.h>
#include <pluginrack/Recorder.h>
#include <pluginrack/SafetyWarnings.h>
#include <pluginrack/Scene.h>
#include <pluginrack/TapDelay.h>
#include <pluginrack/MultibandEffect.h>
#include <pluginrack/DeEsserEffect.h>
#include <pluginrack/AutoTrim.h>
#include <pluginrack/GeneratorEffect.h>
#include <pluginrack/LimiterEffect.h>
#include <pluginrack/SaturationEffect.h>
#include <pluginrack/SaturationMeter.h>
#include <pluginrack/ReverbEffect.h>
#include <pluginrack/DelayEffect.h>
#include <pluginrack/FeedbackSuppressorEffect.h>

#include "PluginHost.h"
#include "DeviceOpenGate.h"
#include "DeviceStream.h"

class AudioEngine : private juce::Timer, private juce::AsyncUpdater {
public:
    // Global VST insert budget: every input and output strip shares this one
    // constant, so the UI's add-row and the engine's refusal can never drift
    // apart. The ceiling is high enough that normal sessions never hit it;
    // it exists so a runaway add-loop cannot allocate without bound.
    static constexpr int kMaxInserts = 64;

    // Send levels live in dB. A send at or below kSendOffDb is silent (the
    // fader cannot go lower), and the routing chips treat anything above
    // kSendAudibleDb as carrying signal. Both rules used to travel as bare
    // literals through the strip, the patch view and the engine.
    static constexpr float kSendOffDb = -60.0f;
    static constexpr float kSendAudibleDb = -30.0f;

    struct InsertSlot {
        std::uint32_t id = 0;
        juce::String pluginPath;
        juce::String pluginName;
        // The VST3 class inside the bundle this slot hosts; 0 when unknown.
        int pluginUniqueId = 0;
        PluginHost pluginHost;
        juce::Atomic<bool> bypassed{false};
        // Side-chain routing (schema 8). Written on the message thread while
        // stateLock is held; render() reads them under the same lock.
        pluginrack::SideChainSource sideChainSource = pluginrack::SideChainSource::None;
        std::uint32_t sideChainSourceId = 0;
        pluginrack::SideChainTap sideChainTap = pluginrack::SideChainTap::PostFader;
        juce::Atomic<float> sideChainGainDb{0.0f};
        // Preallocated in prepareToPlayImpl, 2 x maxBlockFrames. The render
        // loop fills it from the selected source before the plugin runs.
        juce::AudioBuffer<float> sideChainBuffer;
        // Peak of the side-chain key the audio thread last fed to this insert,
        // with a light decay so the metering in the racks bar stays readable.
        juce::Atomic<float> sideChainKeyPeak{0.0f};
        // The resolved side-chain source, cached on the message thread whenever
        // the routing or the strip vectors change
        // (refreshAllSideChainCachesLocked). render() then skips the per-insert
        // find_if over channels/outputs/buses; a null pointer means nothing was
        // resolved (no source, or an id that no longer exists) and render falls
        // back to the keyed lookup, writing the answer back into the cache.
        const juce::AudioBuffer<float>* sideChainSourceBuffer = nullptr;
        bool sideChainSourceMono = false;
        // Written by the message thread without stateLock (bypass/reload paths)
        // and read by render and the latency report under it, so it is atomic.
        std::atomic<int> latencySamples{0};
        // Last latency revision the message-thread poll has seen. Message
        // thread only, under stateLock.
        std::uint64_t seenLatencyRevision = 0;
        // State blob from the scene while the plugin could not be loaded (for
        // example a missing bundle). A save must write it back unchanged
        // instead of recording the empty state of the missing instance.
        // Cleared once a live instance owns the state.
        juce::String savedPluginState;
        // Stable text the audio thread publishes while it renders this insert,
        // so a crash inside the plugin names it (see CrashContext.h). Assigned
        // when the insert is created; never freed.
        const char* crashLabel = nullptr;
        // Fault containment: set when the child host dies or wedges; cleared only
        // on a successful Reload. Audio stays dry while this is true.
        juce::Atomic<bool> failed{false};
        juce::Atomic<int> failExitCode{0};
        // Records to faults.json exactly once per failure transition.
        juce::Atomic<bool> faultRecorded{false};
    };

    // One pre-resolved step of a strip's render pass. render() used to walk
    // `chain` and search the effect/insert vectors for every row and every
    // slice; buildRenderPlan does that once on the message thread so the audio
    // thread only switches on `type` and indexes a vector. The two step lists
    // reproduce the old passes exactly: renderSteps is the chain in order,
    // fallbackSteps is the unchained EQ that runs after it when the chain has
    // no Eq row.
    struct RenderStep {
        pluginrack::ChainItemType type = pluginrack::ChainItemType::Insert;
        // Index into the matching effect vector (and its parallel processor
        // vector); size_t(-1) when the row names nothing the strip still owns.
        std::size_t index = std::size_t(-1);
        std::uint32_t itemId = 0;
        // True for the chain row that owns this item's Item tap - the row
        // pluginrack::firstChainItemIndex resolves for the tap's (id, type).
        // A duplicate row of the same family must not push, so the ring and the
        // billed latency stay on the first row.
        bool tapOwned = false;
        // Resolved VST slot for an Insert row; nullptr when the id is gone.
        InsertSlot* insert = nullptr;
    };

    // One pass over a stereo block for the meter: peak and RMS per side, read
    // once per channel. render() used to make four separate AudioBuffer passes
    // (two getMagnitude, two getRMSLevel) over the same samples.
    struct StereoMeterSample {
        float peakL = 0.0f;
        float peakR = 0.0f;
        float rmsL = 0.0f;
        float rmsR = 0.0f;
    };

    // Task 6 analyzer tap: when an EQ window turns the spectrum on, render()
    // memcpy-copies the block around its EQ call into these fixed rings; the
    // window's UI-thread timer snapshot-copies a ring and runs the FFT there.
    // Audio-thread work is mode-gated and allocation-free (rings are lazily
    // allocated on the UI thread in setMode() on first activation); analyzer
    // math never touches the audio thread. The rings are shared, so both sides
    // copy under ringLock: the audio side only try-locks and skips the visual
    // write when the UI holds it, which means render never waits on the UI and
    // the UI only waits for one memcpy.
    struct AnalyzerTap {
        static constexpr int kSamples = analyzer::kFftSize;
        static constexpr std::uint32_t kOff = 0;  // mirrors EQWindow::kAnalyzerOff
        static constexpr std::uint32_t kPre = 1;
        static constexpr std::uint32_t kPost = 2; // mirrors EQWindow::kAnalyzerPost

        AnalyzerTap() = default;

        // UI thread only: lazily allocates and zeroes the rings on first
        // non-kOff activation, then publishes mode. Turning off keeps the
        // allocated rings without deallocating.
        void setMode(std::uint32_t newMode) {
            if (newMode != kOff) {
                const juce::SpinLock::ScopedLockType lock(ringLock);
                if (pre.getNumSamples() < kSamples || post.getNumSamples() < kSamples) {
                    pre.setSize(2, kSamples, false, true, false);
                    post.setSize(2, kSamples, false, true, false);
                    preWrite.set(0);
                    postWrite.set(0);
                }
            }
            mode.set(newMode);
        }
        // Audio thread: copy the block into the ring of the tapped side.
        void writeTap(bool postEq, const float* inL, const float* inR, int frames) noexcept;
        // UI thread: copy the newest maxFrames samples (oldest first) of one
        // side into destL/destR; dest capacity is assumed to be maxFrames.
        void snapshot(bool postEq, float* destL, float* destR, int maxFrames) const noexcept;
        // For a window that is open for longer: whoever else showed this tap
        // (a rack card, the same window elsewhere) switches it off on leaving.
        void snapshotArmed(bool postEq, float* destL, float* destR, int maxFrames) {
            if (mode.get() != kPost) setMode(kPost);
            snapshot(postEq, destL, destR, maxFrames);
        }

        juce::AudioBuffer<float> pre;
        juce::AudioBuffer<float> post;
        juce::Atomic<std::uint32_t> mode{ kOff };
        juce::Atomic<std::uint32_t> preWrite{ 0 };  // next write index (ring cursor)
        juce::Atomic<std::uint32_t> postWrite{ 0 };
        mutable juce::SpinLock ringLock;
    };

    // A child-DSP fault crosses to the message thread through this bounded
    // queue: the render thread only copies fixed fields (no allocation, no
    // message post), and handleChildFaults() writes faults.json later. The
    // per-slot sequence numbers make producer and consumer own a slot at a
    // time without either blocking the other.
    struct ChildFaultRecord {
        char pluginPath[512] = {};
        std::uint32_t insertId = 0;
        int exitCode = 0;
    };
    static constexpr std::uint32_t kChildFaultQueueCapacity = 64; // power of two
    struct ChildFaultSlot {
        std::atomic<std::uint32_t> sequence{0};
        ChildFaultRecord record;
    };
    std::array<ChildFaultSlot, kChildFaultQueueCapacity> childFaultQueue_{};
    std::atomic<std::uint32_t> childFaultWrite{0};
    std::atomic<std::uint32_t> childFaultRead{0};
    std::atomic<std::uint32_t> childFaultDropped{0};
    bool enqueueChildFault(const juce::String& path, int exitCode,
                           std::uint32_t insertId) noexcept;
    bool reportChildFault(InsertSlot& insert, int exitCode) noexcept;
    void drainChildFaults();
    void handleAsyncUpdate() override;

    // A tap point on a channel. The ring holds the signal at that point so a
    // send can read it later, aligned with the strip output. Only taps that a
    // send/route actually uses are allocated (see ensureTapPoint).
    struct TapPoint {
        pluginrack::Tap tap;
        pluginrack::DelayRing ring;
        // tapLatencySamples() for this point, refreshed with the render plan so
        // a send or route never re-walks the chain to bill its delay.
        int cachedLatencySamples = 0;
    };

    // 10 ms linear gain ramp for one mono path. Owned by the audio thread:
    // target changes ramp from the last applied gain so fader, pan, mute and
    // send edits never step the waveform.
    struct GainRamp {
        float current = 1.0f;
        float target = 1.0f;
        float step = 0.0f;
        int remaining = 0;
        bool primed = false;

        void reset() noexcept {
            current = target = 1.0f;
            step = 0.0f;
            remaining = 0;
            primed = false;
        }
        void primeSilent() noexcept {
            current = target = 0.0f;
            step = 0.0f;
            remaining = 0;
            primed = true;
        }
        bool isSettledAtZero() const noexcept {
            return primed && remaining == 0 && target == 0.0f;
        }
        void setTarget(float next, int rampFrames) noexcept {
            if (!primed) {
                primed = true;
                current = target = next;
                step = 0.0f;
                remaining = 0;
                return;
            }
            if (next == target) return;
            target = next;
            if (rampFrames <= 0 || current == target) {
                current = target;
                step = 0.0f;
                remaining = 0;
                return;
            }
            remaining = rampFrames;
            step = (target - current) / static_cast<float>(rampFrames);
        }
        bool isSilent() const noexcept { return remaining == 0 && target == 0.0f; }
        void process(float* data, int frames) noexcept {
            if (frames <= 0) return;
            if (!primed) { primed = true; current = target; }
            int i = 0;
            if (remaining > 0) {
                const int count = juce::jmin(frames, remaining);
                float g = current;
                for (; i < count; ++i) {
                    data[i] *= g;
                    g += step;
                }
                current = g;
                remaining -= count;
                if (remaining == 0) current = target;
            }
            if (i >= frames) return;
            const float g = target;
            if (g == 0.0f) {
                for (; i < frames; ++i) data[i] = 0.0f;
            } else if (g != 1.0f) {
                for (; i < frames; ++i) data[i] *= g;
            }
        }
        void addScaled(float* dest, const float* src, int frames) noexcept {
            if (frames <= 0 || !primed || isSilent()) return;
            int i = 0;
            if (remaining > 0) {
                const int count = juce::jmin(frames, remaining);
                float g = current;
                for (; i < count; ++i) {
                    dest[i] += src[i] * g;
                    g += step;
                }
                current = g;
                remaining -= count;
                if (remaining == 0) current = target;
            }
            if (i >= frames) return;
            const float g = target;
            if (g == 1.0f) {
                for (; i < frames; ++i) dest[i] += src[i];
            } else if (g != 0.0f) {
                for (; i < frames; ++i) dest[i] += src[i] * g;
            }
        }
    };

    struct Channel {
        std::uint32_t id = 0;
        juce::String name;
        juce::String recordName; // patch: file name to record under ("" = name); stateLock
        juce::Atomic<float> gainDb{0.0f};
        juce::Atomic<float> trimDb{0.0f};
        // Auto mic trim: the message thread posts a command and polls state;
        // the audio thread owns the learner and publishes the result.
        struct AutoTrimLink {
            pluginrack::AutoTrimLearner learner;  // audio thread only
            std::atomic<int> command{0};           // 1 start, 2 cancel
            std::atomic<int> state{0};             // see AutoTrimState
            std::atomic<float> progress{0.0f};
            std::atomic<float> startTrimDb{0.0f};
            std::atomic<float> measuredLufs{0.0f};
            std::atomic<float> peakDbfs{0.0f};
            std::atomic<float> idealTrimDb{0.0f};
            std::atomic<float> trimDb{0.0f};
            std::atomic<float> shortfallDb{0.0f};
            std::atomic<int> flags{0};             // bit0 valid, 1 limitedByPeak, 2 outOfRange, 3 peakAboveCeiling
        } autoTrim;
        juce::Atomic<float> pan{0.0f};
        juce::Atomic<bool> muted{false};
        GainRamp trimRamp;
        GainRamp gainRampL;
        GainRamp gainRampR;
        // Session-only record arm (never saved in a scene).
        juce::Atomic<bool> recordArmed{false};
        juce::Atomic<bool> soloed{false};
        juce::Atomic<float> peak{0.0f};
        // Per-side peaks for the stereo meter, written by render()
        // immediately after the fader and read by the UI without a lock, like
        // peak above.
        juce::Atomic<float> peakL{0.0f};
        juce::Atomic<float> peakR{0.0f};
        // Per-side RMS for the meter's solid bar, written by render() at the
        // same point as the peaks and read by the UI without a lock.
        juce::Atomic<float> rmsL{0.0f};
        juce::Atomic<float> rmsR{0.0f};
        // Momentary loudness (K-weighted, 400 ms) for the LUFS readout. The
        // meter belongs to the audio thread; lufs is the published value.
        juce::Atomic<float> lufs{-70.0f};
        pluginrack::LoudnessMeter loudnessMeter;
        // True peak, sticky clip latch and phase correlation. Written by
        // render(), read (and the latch cleared) by the UI; session-only.
        pluginrack::StripMetering extraMeters;
        std::vector<std::unique_ptr<InsertSlot>> inserts;
        std::vector<pluginrack::ChainItem> chain;
        juce::AudioBuffer<float> buffer;
        // Side-chain taps, preallocated 2 x maxBlockFrames in
        // prepareToPlayImpl. preInsertTap is the signal entering the chain
        // (post-trim), captured before any strip runs. postFaderTap is the
        // final strip signal after fader, pan and mute; sideChainPostTap holds
        // its previous-block copy so a post-fader key does not depend on strip
        // order. Other inserts copy from these, so no insert touches the live
        // strip buffer while it renders.
        juce::AudioBuffer<float> preInsertTap;
        juce::AudioBuffer<float> postFaderTap;
        juce::AudioBuffer<float> sideChainPostTap;
        // Signal snapshots for sends that tap inside the chain. Guarded by
        // stateLock; the rings are allocated on the message thread and only
        // pushed/read by render.
        std::vector<TapPoint> tapPoints;
        // The post-fader snapshot, delayed for tap compensation. Always sized;
        // output taps read it when a shorter path needs padding.
        pluginrack::DelayRing outputTapRing;
        // Pre-resolved render plan (see RenderStep). rebuildRenderPlan fills
        // both lists on the message thread under stateLock; render() only walks
        // them, so a slice never scans the chain or the effect/insert vectors.
        std::vector<RenderStep> renderSteps;
        // The unchained families in fallback-pass order, ending with the EQ
        // when the chain has no Eq row.
        std::vector<RenderStep> fallbackSteps;
        bool hasEqInChain = false;
        // chainLatencySamples() for this strip, kept in step with the plan and
        // refreshed whenever it or an insert's latency changes. The audio
        // thread reads it once per block instead of re-walking the chain.
        int cachedChainLatencySamples = 0;
        // cachedChainLatencySamples minus the user's EQ delay: PDC aligns
        // plugin processing latency, while an EQ delay is an intentional
        // timing offset and must not be cancelled by padding other paths.
        int cachedAlignmentLatencySamples = 0;
        // Six-band channel EQ, tapped before the inserts (pre-fader), mirroring
        // core MixerEngine. Bypassed by default to match scene v3 eqEnabled=false
        // and keep output bit-identical to the pre-EQ engine. eq/eqBands are
        // touched only under stateLock (render holds it; setters take it),
        // mirroring core's EqState mutex; eqBypassed is an atomic so the UI can
        // read it without the lock.
        pluginrack::EqEngine eq;
        std::vector<pluginrack::EqBand> eqBands{pluginrack::defaultEqBands()};
        // Post-EQ delay (0..EqEngine::kMaxDelayMs ms); message-thread state
        // like eqBands, mirrored into eq via setDelayMs under stateLock.
        float eqDelayMs = 0.0f;
        // Strip identity hue (degrees); 0 = unassigned, UI assigns on load.
        float colourHue = 0.0f;
        // EQ polarity flip; mirrored into eq via setPhaseFlip under stateLock.
        juce::Atomic<bool> eqPhaseFlip{false};
        // RTA display offset in dB (0 == the default view). Display only;
        // message-thread state saved with the scene like eqBands.
        float eqRtaOffsetDb = 0.0f;
        // Analyzer weighting: 0 = Z, 1 = A, 2 = C. Display only.
        int eqRtaWeighting = 0;
        float multibandRtaOffsetDb = 0.0f;
        int multibandRtaWeighting = 0;
        float deEsserRtaOffsetDb = 0.0f;
        int deEsserRtaWeighting = 0;
        float feedbackSuppressorRtaOffsetDb = 0.0f;
        int feedbackSuppressorRtaWeighting = 0;
        std::vector<pluginrack::DynamicsEffect> effects{pluginrack::defaultDynamicsEffects()};
        std::vector<pluginrack::DynamicsProcessor> effectProcessors;
        std::vector<pluginrack::MultibandEffect> multibandEffects;
        std::vector<pluginrack::MultibandProcessor> multibandProcessors;
        std::vector<pluginrack::DeEsserEffect> deEsserEffects;
        std::vector<pluginrack::DeEsserProcessor> deEsserProcessors;
        std::vector<pluginrack::LimiterEffect> limiterEffects;
        std::vector<pluginrack::LimiterProcessor> limiterProcessors;
        std::vector<pluginrack::FeedbackSuppressorEffect> feedbackSuppressorEffects;
        std::vector<pluginrack::FeedbackSuppressorProcessor> feedbackSuppressorProcessors;
        std::vector<pluginrack::SpectralDenoiserEffect> spectralDenoiserEffects;
        std::vector<pluginrack::SpectralDenoiserProcessor> spectralDenoiserProcessors;
        std::vector<pluginrack::GeneratorEffect> generatorEffects;
        std::vector<pluginrack::GeneratorProcessor> generatorProcessors;
        std::vector<pluginrack::SaturationEffect> saturationEffects;
        std::vector<pluginrack::SaturationProcessor> saturationProcessors;
        // Live input/output peaks per saturation (indexed like saturationProcessors),
        // written by the render thread and read by the editor and rack card.
        std::array<pluginrack::SaturationMeter, 8> saturationMeters;
        std::vector<pluginrack::ReverbEffect> reverbEffects;
        std::vector<pluginrack::ReverbProcessor> reverbProcessors;
        std::vector<pluginrack::DelayEffect> delayEffects;
        std::vector<pluginrack::DelayProcessor> delayProcessors;
        juce::Atomic<bool> eqBypassed{true};
        // One tap per built-in, each written at its own point in the chain:
        // eqTap after the EQ, dynamicsTap after Comp/Gate, multibandTap
        // after Multiband, deEsserTap after De-esser, limiterTap after
        // Limiter. That's what makes each RTA *independent* — the Multiband
        // RTA shows what leaves the Multiband, not what leaves the EQ
        // (before it in the chain) or the strip end. The shared
        // displayRtaLevelDb()/spectrumLevelAtDb() math stays shared; only
        // the data feeding it is per-plugin now. analyzerTap is kept as
        // the strip-end (post-everything) legacy feed for the mini cards.
        AnalyzerTap eqTap;
        AnalyzerTap dynamicsTap;
        AnalyzerTap multibandTap;
        AnalyzerTap deEsserTap;
        AnalyzerTap limiterTap;
        // Dedicated pre/post feed captured immediately around the feedback
        // suppressor in the chain. The editor's RTA and IN/OUT meters show the
        // suppressor's own input/output, and the tap is independent from
        // analyzerTap so removing a mini-card preview cannot freeze them.
        AnalyzerTap feedbackTap;
        AnalyzerTap analyzerTap; // UI-thread spectrum feed for the EQ window
        // Guarded by stateLock; read them through getChannelDeviceState().
        juce::String inputDeviceName;
        juce::String inputError;
        pluginrack::SourceKind sourceKind = pluginrack::SourceKind::Hardware;
        std::string sourceDeviceId;
        // SourceKind::Recording: a recorded WAV plays in place of
        // a device and the strip keeps the silent device name, so no device
        // pass ever opens anything for it. Guarded by stateLock. The player is
        // pulled by render() under that lock and replaced only on the message
        // thread; a missing or unreadable file leaves it null (silence) with
        // the reason in playbackError.
        std::string playbackFile;
        bool playbackLoop = false;
        juce::String playbackError;
        std::shared_ptr<pluginrack::FilePlayer> player;
        pluginrack::ChannelLayout layout = pluginrack::ChannelLayout::Stereo;
        std::vector<int> inputChannels{0, 1};
        // Shared per-device capture; several logical channels may map into it.
        std::shared_ptr<InputCapture> input;
        // Fed by the clock's duplex callback instead of a capture: the same
        // driver client plays and records, so there is no ring to read.
        juce::Atomic<bool> duplexInput{false};
        // Physical inputs the duplex device exposes, for the input menus.
        int duplexInputChannels = 0;
    };

    struct Output {
        std::uint32_t id = 0;
        juce::String name;
        juce::String recordName; // patch: file name to record under ("" = name); stateLock
        juce::Atomic<float> peak{0.0f};
        // Per-side peaks for the stereo meter; same writer/reader rule as the
        // channel strip's pair.
        juce::Atomic<float> peakL{0.0f};
        juce::Atomic<float> peakR{0.0f};
        juce::Atomic<float> rmsL{0.0f};
        juce::Atomic<float> rmsR{0.0f};
        // True peak, clip latch and phase correlation, as on Channel.
        pluginrack::StripMetering extraMeters;
        // Momentary / integrated loudness and LRA for the output's meter. The
        // UI resets the integrated figures with requestReset().
        pluginrack::ProgramLoudness programLoudness;
        // Mono sum of the post-fader signal for the spectrum display; only
        // written while a UI has enabled it.
        pluginrack::SpectrumTap spectrumTap;
        juce::Atomic<float> gainDb{0.0f};
        // Bus input trim: scales the summed sends before the chain. Outputs
        // never show or use it.
        juce::Atomic<float> trimDb{0.0f};
        juce::Atomic<bool> muted{false};
        GainRamp faderRamp;
        GainRamp muteRamp;
        // Session-only record arm (never saved in a scene).
        juce::Atomic<bool> recordArmed{false};
        pluginrack::ChannelLayout layout = pluginrack::ChannelLayout::Stereo;
        juce::Atomic<bool> flipped{false};
        // Monitor output for Listen solo (at most one; see setOutputMonitor).
        juce::Atomic<bool> monitor{false};
        // Device channel pair this output plays on, as a zero-based even
        // offset: 0 = device channels 1/2, 2 = 3/4. Guarded by stateLock:
        // setOutputFirstChannel writes it, the device opener reads it, and
        // the scene save/load maps it.
        int firstChannel = 0;
        std::vector<std::unique_ptr<InsertSlot>> inserts;
        std::vector<pluginrack::ChainItem> chain;
        juce::AudioBuffer<float> buffer;
        // Side-chain taps, same rules as Channel: preInsertTap is the mixed
        // signal entering the output chain, postFaderTap the final output, and
        // sideChainPostTap its previous-block copy for deterministic keys.
        juce::AudioBuffer<float> preInsertTap;
        juce::AudioBuffer<float> postFaderTap;
        juce::AudioBuffer<float> sideChainPostTap;
        // Holds the finished bus so its route can be delayed against a longer
        // path (PDC). Always sized; unused until compensation pads it.
        pluginrack::DelayRing compensation;
        // Bus tap points for tapped bus outs (schema 20). Mirrors Channel::
        // tapPoints: only taps a bus-bus send or bus route uses are allocated.
        std::vector<TapPoint> tapPoints;
        // Post-fader ring for Output-tap reads with compensation padding.
        pluginrack::DelayRing outputTapRing;
        // Pre-resolved render plan; same rules as Channel's pair.
        std::vector<RenderStep> renderSteps;
        std::vector<RenderStep> fallbackSteps;
        bool hasEqInChain = false;
        int cachedChainLatencySamples = 0;
        // Bus input alignment target: the longest alignment latency among the
        // channels sending here (0 for an output). Rebuilt with the plans.
        int cachedIncomingLatencySamples = 0;
        // Output only: longest path arriving at its mix point, including the
        // channel chain and, for a bus route, the bus input and chain. Shorter
        // paths are padded to this; unrelated outputs never inherit it.
        int cachedMaxPathLatencySamples = 0;
        // Bus only: longest path arriving at its mix point, including channel
        // alignment, upstream bus exits, and each feed's downstream travel
        // through this strip to its destination join. Bus-bus and bus-route
        // delays pad against this; outputs reuse cachedMaxPathLatencySamples.
        int cachedExitLatencySamples = 0;
        // One destination join on this strip: the point where a non-Input
        // destTap feed is added into the chain. stepAfter counts completed
        // renderSteps; the feed enters before step stepAfter and flows through
        // it and everything below. postFader joins run
        // after the fader instead. Sorted postFader-last, then by stepAfter.
        struct DestJoin {
            int stepAfter = 0;
            bool postFader = false;
        };
        std::vector<DestJoin> destJoins;
        // One stereo pair of channels per DestJoin, written by the send/route
        // sums and added into the strip at the join point. Sized with the
        // strip buffers; cleared every block the strip runs.
        juce::AudioBuffer<float> destFeedBuffer;
        int cachedAlignmentLatencySamples = 0;
        // Output EQ, tapped before the output inserts, mirroring core's
        // pre-master-write output tap. Same locking rules as Channel.
        pluginrack::EqEngine eq;
        std::vector<pluginrack::EqBand> eqBands{pluginrack::defaultEqBands()};
        float eqDelayMs = 0.0f; // post-EQ delay, same rules as Channel
        float colourHue = 0.0f; // strip identity hue, same rules as Channel
        juce::Atomic<bool> eqPhaseFlip{false}; // EQ polarity flip, same as Channel
        float eqRtaOffsetDb = 0.0f; // RTA display offset, same rules as Channel
        int eqRtaWeighting = 0;     // analyzer weighting, same rules as Channel
        float multibandRtaOffsetDb = 0.0f;
        int multibandRtaWeighting = 0;
        float deEsserRtaOffsetDb = 0.0f;
        int deEsserRtaWeighting = 0;
        float feedbackSuppressorRtaOffsetDb = 0.0f;
        int feedbackSuppressorRtaWeighting = 0;
        std::vector<pluginrack::DynamicsEffect> effects{pluginrack::defaultDynamicsEffects()};
        std::vector<pluginrack::DynamicsProcessor> effectProcessors;
        std::vector<pluginrack::MultibandEffect> multibandEffects;
        std::vector<pluginrack::MultibandProcessor> multibandProcessors;
        std::vector<pluginrack::DeEsserEffect> deEsserEffects;
        std::vector<pluginrack::DeEsserProcessor> deEsserProcessors;
        std::vector<pluginrack::LimiterEffect> limiterEffects;
        std::vector<pluginrack::LimiterProcessor> limiterProcessors;
        std::vector<pluginrack::FeedbackSuppressorEffect> feedbackSuppressorEffects;
        std::vector<pluginrack::FeedbackSuppressorProcessor> feedbackSuppressorProcessors;
        std::vector<pluginrack::SpectralDenoiserEffect> spectralDenoiserEffects;
        std::vector<pluginrack::SpectralDenoiserProcessor> spectralDenoiserProcessors;
        std::vector<pluginrack::GeneratorEffect> generatorEffects;
        std::vector<pluginrack::GeneratorProcessor> generatorProcessors;
        std::vector<pluginrack::SaturationEffect> saturationEffects;
        std::vector<pluginrack::SaturationProcessor> saturationProcessors;
        // Live input/output peaks per saturation (indexed like saturationProcessors),
        // written by the render thread and read by the editor and rack card.
        std::array<pluginrack::SaturationMeter, 8> saturationMeters;
        std::vector<pluginrack::ReverbEffect> reverbEffects;
        std::vector<pluginrack::ReverbProcessor> reverbProcessors;
        std::vector<pluginrack::DelayEffect> delayEffects;
        std::vector<pluginrack::DelayProcessor> delayProcessors;
        juce::Atomic<bool> eqBypassed{true};
        // One tap per built-in, same rule as Channel.
        AnalyzerTap eqTap;
        AnalyzerTap dynamicsTap;
        AnalyzerTap multibandTap;
        AnalyzerTap deEsserTap;
        AnalyzerTap limiterTap;
        // Dedicated pre/post feed captured immediately around the feedback
        // suppressor in the chain. The editor's RTA and IN/OUT meters show the
        // suppressor's own input/output, and the tap is independent from
        // analyzerTap so removing a mini-card preview cannot freeze them.
        AnalyzerTap feedbackTap;
        AnalyzerTap analyzerTap; // UI-thread spectrum feed for the EQ window
        // Guarded by stateLock; read them through getOutputDeviceState().
        juce::String outputDeviceName;
        juce::String outputError;
        // Device type the open selected ("Windows Audio", "ASIO", ...),
        // copied here so diagnostics never touch the playback object.
        juce::String outputDeviceType;
        std::shared_ptr<OutputPlayback> output;
    };

    // A bus is a full strip fed by channel sends and routed to outputs. It
    // reuses Output's fields so the strip chain, EQ and effects run unchanged;
    // the device fields stay unused. scene::Bus is the persisted form.
    using Bus = Output;

    struct BusSend {
        std::uint32_t channelId = 0;
        std::uint32_t busId = 0;
        juce::Atomic<float> sendGainDbL{0.0f};
        juce::Atomic<float> sendGainDbR{0.0f};
        GainRamp sendRampL;
        GainRamp sendRampR;
        bool detached = false;
        // Where on the channel the send taps. Written under stateLock.
        pluginrack::Tap tap;
        // Where on the destination bus the feed lands. Input means the legacy
        // pre-chain sum; anything else joins destJoins. Written under
        // stateLock, like tap. Defaults to Input: Tap{} is Output, which
        // would silently bypass the destination chain and fader.
        pluginrack::Tap destTap{pluginrack::Tap::Kind::Input};
        // Index into the destination bus's destJoins (-1 = direct sum), plus
        // the feed's downstream travel from its join to the strip exit, for
        // the render delay math. Resolved with the plans under stateLock.
        int cachedDestFeedIndex = -1;
        int cachedDestDownstream = 0;
        // Pre-resolved strip indexes (P01): refreshLatencyAlignmentLocked
        // resolves them whenever the routing or strip order changes, so render
        // does not search every block. Written on the message thread under
        // stateLock.
        std::size_t cachedChannelIndex = 0;
        std::size_t cachedBusIndex = 0;
    };

    struct BusRoute {
        std::uint32_t busId = 0;
        std::uint32_t outputId = 0;
        juce::Atomic<float> sendGainDbL{0.0f};
        juce::Atomic<float> sendGainDbR{0.0f};
        GainRamp sendRampL;
        GainRamp sendRampR;
        bool detached = false;
        // Where on the bus the route taps. Written under stateLock.
        pluginrack::Tap tap;
        // Where on the destination output the feed lands (see BusSend).
        // Input default: Tap{} is Output, which would bypass chain+fader.
        pluginrack::Tap destTap{pluginrack::Tap::Kind::Input};
        int cachedDestFeedIndex = -1;
        int cachedDestDownstream = 0;
        std::size_t cachedBusIndex = 0;
        std::size_t cachedOutputIndex = 0;
    };

    struct BusBusSend {
        std::uint32_t fromBusId = 0;
        std::uint32_t toBusId = 0;
        juce::Atomic<float> sendGainDbL{0.0f};
        juce::Atomic<float> sendGainDbR{0.0f};
        GainRamp sendRampL;
        GainRamp sendRampR;
        bool detached = false;
        // Where on the source bus the send taps. Written under stateLock.
        pluginrack::Tap tap;
        // Where on the destination bus the feed lands (see BusSend).
        // Input default: Tap{} is Output, which would bypass chain+fader.
        pluginrack::Tap destTap{pluginrack::Tap::Kind::Input};
        int cachedDestFeedIndex = -1;
        int cachedDestDownstream = 0;
        std::size_t cachedFromIndex = 0;
        std::size_t cachedToIndex = 0;
    };

    struct Route {
        std::uint32_t channelId = 0;
        std::uint32_t outputId = 0;
        juce::Atomic<float> sendGainDbL{0.0f};
        juce::Atomic<float> sendGainDbR{0.0f};
        GainRamp sendRampL;
        GainRamp sendRampR;
        bool detached = false;
        // Where on the channel the route taps. Written under stateLock.
        pluginrack::Tap tap;
        // Where on the destination output the feed lands (see BusSend).
        // Input default: Tap{} is Output, which would bypass chain+fader.
        pluginrack::Tap destTap{pluginrack::Tap::Kind::Input};
        int cachedDestFeedIndex = -1;
        int cachedDestDownstream = 0;
        std::size_t cachedChannelIndex = 0;
        std::size_t cachedOutputIndex = 0;
    };

    struct LatencyReport {
        double inputDeviceMs = 0.0;
        double outputDeviceMs = 0.0;
        double pluginMs = 0.0;
        double fifoMs = 0.0;
        double totalMs = 0.0;
        // Per-stage split. inputDeviceMs/outputDeviceMs keep their historic
        // meaning (device latency plus the FIFO/buffer the stream adds) so
        // existing callers do not change; these break that total apart.
        double inputDeviceLatencyMs = 0.0; // driver-reported capture latency only
        double inputFifoDelayMs = 0.0;     // capture read delay (the jitter buffer)
        double outputDeviceLatencyMs = 0.0; // driver-reported playback latency only
        double outputBufferMs = 0.0;        // one device buffer on the clock output
        double unexpectedMs = 0.0;          // measuredMs - totalMs; 0 when not measured
        int inputBufferSize = 0;
        int outputBufferSize = 0;
        // What the user asked for (0 = "Auto: whatever the driver defaults
        // to"). Comparing it with the granted size is the only way to tell a
        // big buffer the app requested from one the driver imposed.
        int requestedOutputBufferSize = 0;
        juce::String clockDeviceType;
        int inputReadDelayFrames = 0;
        int clockFillFrames = 0;
        int clockTargetFillFrames = 0;
        double sampleRate = 48000.0;
        std::uint64_t underruns = 0;
        std::uint64_t overruns = 0;
        std::uint32_t maxInsertId = 0;
        juce::String maxInsertName;
        double maxInsertMs = 0.0;
        bool valid = false; // false only when no open output owns the clock
        // Measured input-to-output latency: the click's loop plus the capture
        // read delay and plugin chain it never passes through. Comparable
        // with totalMs; unexpectedMs is their difference.
        double measuredMs = 0.0;
        // The raw click loop alone: clock output FIFO + output device + cable
        // + input device, on the capture clock.
        double measuredLoopMs = 0.0;
        bool measuredValid = false;
        bool measureFailed = false;
        // True when capture and playback are different devices. Duplex is then
        // impossible and the read delay is the cost of bridging two clocks.
        bool separateClocks = false;
    };

    struct FifoDiagnostics {
        std::uint64_t inputOverruns = 0;
        std::uint64_t inputUnderruns = 0;
        std::uint64_t inputDroppedFrames = 0;
        std::uint64_t outputUnderruns = 0;
        std::uint64_t outputDroppedFrames = 0;
        std::uint64_t outputLowWatermarks = 0;
        std::uint64_t renderMisses = 0;
    };

    // Strip counts and stream health in one read, for diagnostics that must not
    // take a lock per strip.
    struct SupportSnapshot {
        int channels = 0;
        int outputs = 0;
        int inserts = 0;
        int streamsGreen = 0;
        int streamsYellow = 0;
        int streamsRed = 0;
    };

    // One render stage sample consumed from the engine's latest publish. Kept
    // apart from FifoDiagnostics so a caller cannot mistake the other counters
    // for part of the sample.
    struct RenderStageSample {
        // Each value is the part of that render spent in the stage, ns. Every
        // render publishes; the view shows the latest. dsp covers the
        // chains plus routing, summing and output inserts, including trim and
        // tap capture; the child fetch wait is subtracted so it is not
        // counted twice.
        std::uint64_t inputNs = 0;
        std::uint64_t childNs = 0;
        std::uint64_t dspNs = 0;
        std::uint64_t mixNs = 0;
        std::uint64_t otherNs = 0;
        // steady_clock epoch milliseconds when the engine took the sample, so
        // the view can always show its age, even after a hidden Settings page
        // missed the publish.
        std::uint64_t sampleMs = 0;
    };

    AudioEngine();
    ~AudioEngine();

    void prepareToPlay(int maxBlockFrames);
    // Assigns the default output/input and opens them on the startup worker
    // instead of blocking the message thread (see openStripsDevicesAsync).
    void openDefaultDevicesAsync();
    // Opens every device named by the current strips on a background thread.
    // Startup uses this after restoreScene(..., false) so the window stays
    // responsive while slow WASAPI drivers are probed (a USB endpoint can take
    // over ten seconds to enumerate its formats). All output streams open
    // concurrently against one snapshot of the engine rate (the first output
    // by id owns the clock role); the input captures follow once the clock's
    // final rate is known. Calls while a run is active are ignored. The
    // message thread consumes the result through takeDeviceOpenErrors() /
    // consumeDeviceOpenFinished().
    void openStripsDevicesAsync();
    // Reopens only the capture streams after a mapping/layout change, on the
    // same worker: opening a capture is a driver call that can block for
    // seconds, so the message thread that made the edit must not run it.
    void reopenInputsAsync();
    bool isOpeningDevices() const {
        return openingDevices_.load(std::memory_order_relaxed)
            || changingDevice_.load(std::memory_order_relaxed)
            || inputPicks_.load(std::memory_order_relaxed) > 0;
    }
    int getDeviceOpenProgress() const { return deviceOpenProgress_.load(std::memory_order_relaxed); }
    int getDeviceOpenTotal() const { return deviceOpenTotal_.load(std::memory_order_relaxed); }
    // The endpoints being opened right now, e.g. `... input "Ch 1" - USB Audio`.
    // Every endpoint starts at once, so this renders the in-flight set rather
    // than one name: a single "current" string only ever showed the last
    // worker to start, which read as if devices were opened one at a time.
    juce::String getDeviceOpenStatus() const;
    // One endpoint's result from the last open pass, for Settings. A timed-out
    // open is reported after its probe has joined; the driver call itself runs
    // on a helper bounded by the same deadline, so a stuck driver cannot hold
    // the pass open and cannot commit routing afterwards.
    struct DeviceOpenResult {
        juce::String label;
        juce::String endpoint;
        juce::String outcome;
        int elapsedMs = 0;
        bool timedOut = false;
    };
    std::vector<DeviceOpenResult> getLastDeviceOpenResults() const;
    // True exactly once after a background open finishes.
    bool consumeDeviceOpenFinished() {
        return deviceOpenFinished_.exchange(false, std::memory_order_acq_rel);
    }
    // Returns and clears the errors reported by the last background open.
    juce::String takeDeviceOpenErrors();

    // Latency/robustness trade-offs exposed in Settings. Changing one
    // reopens the affected streams; output changes run on the same background
    // opener as startup so the window stays responsive.
    enum class LatencyOption {
        LowLatencyInput,    // 1-block capture read delay (default 2)
        PreferExclusive,    // try exclusive WASAPI before the shared modes
        LowLatencyOutputs,  // 2-block FIFO target for non-clock outputs
        MinimalClockFifo,   // clock FIFO: no priming, silence top-up only
        FullDuplexInput     // same-device input: start with one-block delay
    };
    void setLatencyOption(LatencyOption option, bool enabled);

    // Everything the Settings page can change. Applied as one unit so a
    // device that refuses the new configuration can fall back cleanly. This is
    // the scene's own struct: the settings travel with a save, so a second
    // copy of the field list would drift from the file format.
    using DeviceSettings = pluginrack::AudioSettings;
    DeviceSettings getDeviceSettings() const;
    // Reopens every device with these settings on the background opener. If a
    // device refuses to open, the previous settings are restored and the
    // previous streams are kept (they are only replaced on success).
    void applyDeviceSettings(const DeviceSettings& settings);
    // Reopens every device with the current settings (no setting change).
    void reloadAllDevicesAsync();

    // ---- Live multitrack recording ----
    // Arm switches live on the strips (channels, outputs, buses) and are
    // session state. startRecording() freezes the track list of armed strips;
    // strips added or removed afterwards do not change the take.
    struct RecordStartResult {
        bool ok = false;
        juce::String error;
        juce::String folder;
    };
    void setChannelRecordArmed(std::uint32_t channelId, bool armed);
    void setOutputRecordArmed(std::uint32_t outputId, bool armed);
    void setBusRecordArmed(std::uint32_t busId, bool armed);
    RecordStartResult startRecording();
    // Finalizes every file. Returns false if one failed to finalize.
    bool stopRecording();
    // Message thread: ends a take before a device reload changes rate/streams.
    void interruptRecordingForReload();
    void interruptRecordingIfRateChanges(double newRate);
    bool isRecording() const { return recorder_.isRecording(); }
    // Whether the running take has a track for this strip. Not the arm flag:
    // that only picks the tracks of the next take.
    bool isInRunningTake(pluginrack::RecordSourceKind kind, std::uint32_t id) const {
        return recorder_.isRecording() && recorder_.trackIndexFor(kind, id) >= 0;
    }
    // Frames recorded so far / frames lost to full rings, for the UI.
    double getRecordElapsedSeconds() const;
    std::uint64_t getRecordDroppedFrames() const { return recorder_.droppedFrames(); }
    bool getRecordDiskError() const { return recorder_.hadDiskError(); }
    juce::String getRecordLastError() const { return juce::String(recorder_.lastError()); }
    // Set when a device reload or rate change ended the take; cleared by read.
    bool takeRecordInterruptedFlag() { return recordInterrupted_.exchange(false); }
    // Armed strips for the disk-usage estimate shown before recording.
    std::vector<pluginrack::RecordTrackSpec> getArmedTrackSpecs() const;
    // Persisted by Main.cpp through the user settings, not by scenes.
    void setRecordFolder(const juce::String& folder) {
        recordFolder_ = folder;
        listRecordedTakes(0); // read ahead, so the first menu has the list
    }
    juce::String getRecordFolder() const { return recordFolder_; }
    void setRecordFormat(const pluginrack::RecordFormat& format) { recordFormat_ = format; }
    pluginrack::RecordFormat getRecordFormat() const { return recordFormat_; }
    double getRecordSampleRate() const { return getCurrentSampleRate(); }

    // Record tab (message thread). The same session arm flags the strips
    // toggle; there is no second copy of the state.
    struct RecordArmEntry {
        pluginrack::RecordSourceKind kind = pluginrack::RecordSourceKind::Channel;
        std::uint32_t id = 0;
        juce::String name;
        bool armed = false;
        juce::String recordName; // "" = records under the strip name
        float hue = 0.0f;        // strip identity colour
    };
    // Every channel, bus and output, in mixer order.
    std::vector<RecordArmEntry> getRecordArmEntries() const;
    void setRecordArmed(pluginrack::RecordSourceKind kind, std::uint32_t id, bool armed);
    // Patch: the file name a source records under ("" = its strip name).
    // Saved with the scene.
    void setRecordName(pluginrack::RecordSourceKind kind, std::uint32_t id, const juce::String& name);
    // The current (or, once stopped, the last) take. Counts stay valid until
    // the next startRecording().
    int getRecordTrackCount() const { return static_cast<int>(recorder_.trackCount()); }
    struct RecordTrackStatus {
        pluginrack::RecordSourceKind kind = pluginrack::RecordSourceKind::Channel;
        std::uint32_t id = 0;
        int numChannels = 1;
        juce::String fileName;       // resolved name without extension
        float peak = 0.0f;           // 0..1 since the previous call
        std::uint64_t bytesWritten = 0;
        std::uint64_t droppedFrames = 0;
        bool failed = false;         // a write or rollover failed for this track
    };
    // Reading the status resets the track's peak, so one view should poll it.
    RecordTrackStatus takeRecordTrackStatus(int track);
    juce::File getLastTakeFolder() const { return juce::File(juce::String(recorder_.takeFolder())); }
    // ---- Recorded-track playback ----
    // A channel can take a recorded WAV as its input source instead of a
    // device. The track runs through the strip's EQ, effects and sends like
    // live audio. The file path and loop flag are saved with the scene
    // (Channel::playbackFile / playbackLoop); transport state is session only.
    //
    // Stable entry points for other code:
    //   setChannelPlaybackFile(channelId, file)  - choose the track ({} clears it)
    //   playAllLinked() / stopAllLinked()        - start or stop every
    //                                              recording channel on the same
    //                                              render block (sample-aligned)
    // All of these run on the message thread and return at once (a file that
    // cannot be opened is reported in the returned string / PlaybackState).
    struct PlaybackState {
        bool isRecordingSource = false;
        bool hasPlayer = false;
        juce::String file;      // full path as saved in the scene
        juce::String error;     // why there is no player ("File not found...")
        pluginrack::FilePlayer::State state = pluginrack::FilePlayer::State::Stopped;
        bool loop = false;
        double positionSeconds = 0.0;
        double lengthSeconds = 0.0;
        std::uint64_t underruns = 0;
    };
    // Returns an error message, or an empty string. When the file cannot be
    // opened the channel still becomes a Recording source that remembers the
    // path (so the scene saves it and a later rescan can find it) and plays
    // silence.
    juce::String setChannelPlaybackFile(std::uint32_t channelId, const juce::File& file);
    // Back to the silent input: drops the player and the saved path.
    // restoreLiveInput brings back the device the strip listened to before the
    // recording was linked (reopened off the message thread).
    void clearChannelPlayback(std::uint32_t channelId, bool restoreLiveInput = false);
    void setChannelPlaybackLoop(std::uint32_t channelId, bool loop);
    void playChannelPlayback(std::uint32_t channelId);
    void pauseChannelPlayback(std::uint32_t channelId);
    void stopChannelPlayback(std::uint32_t channelId);
    void seekChannelPlayback(std::uint32_t channelId, double seconds);
    PlaybackState getChannelPlaybackState(std::uint32_t channelId) const;
    // Every channel whose source is a recording with an open player. Play
    // resumes from the first member's position and starts all of them on the
    // same render block.
    // One transport for every linked recording. Position and length are the
    // first member's position and the longest file; loop applies to all.
    struct TransportState {
        int linked = 0;
        bool playing = false;
        bool loop = false;
        double positionSeconds = 0.0;
        double lengthSeconds = 0.0;
        std::uint64_t underruns = 0;
    };
    TransportState getTransportState() const;
    void seekAllLinked(double seconds);
    void setAllLinkedLoop(bool loop);
    bool playAllLinked();
    // What one press of a Play button on the Record tab links: each recorded
    // track with the channel it goes to. Tracks the last press linked and this
    // one did not are unlinked, or they would play along; links made by hand
    // stay. playAllLinked() is left to the caller.
    struct PlayLinkResult {
        int linked = 0;
        juce::StringArray errors;
    };
    PlayLinkResult linkPlayTracks(const std::vector<std::pair<std::uint32_t, juce::File>>& tracks);
    void pauseAllLinked();
    void stopAllLinked();
    int getLinkedPlaybackCount() const;
    bool isAnyLinkedPlaying() const;
    // Take folders under the record folder (<yyyymmdd_hhmmss>), newest first.
    juce::Array<juce::File> listRecordedTakes(int maxTakes = 20) const;
    // False while the list lacks the folder's first read or the last take.
    bool recordedTakesListed() const;
    // Message thread, ~250 ms: opens players that a scene restore or an engine
    // rate change left missing. Cheap when nothing needs doing.
    void refreshPlaybackSources();

    // Auto-reload: the flag and the watched strips are session state, so they
    // belong to the engine that saves them.
    void setAutoReloadDevices(bool enabled);
    bool getAutoReloadDevices() const { return autoReloadDevices_.load(); }
    // Rack insert thumbnails: takes effect on the next UI tick, never reopens
    // a stream, so it is set straight from Settings instead of being staged.
    void setRackThumbnailFps(int fps);
    int getRackThumbnailFps() const { return rackThumbnailFps_.load(); }
    // Running outputs only take over what an open decides when they are opened again.
    void markOutputsForReopen();
    void setWatchedDevices(const std::vector<pluginrack::WatchedDevice>& devices);
    std::vector<pluginrack::WatchedDevice> getWatchedDevices() const;
    // Drops watched entries whose channel or output strip no longer exists, so
    // deleting a strip cannot make every later save fail validation.
    void pruneWatchedDevices();

    // Snapshot of a strip's device strings, copied under stateLock. The device
    // opener writes those fields on its own worker thread; copying a juce::String
    // that another thread is reassigning reads a torn StringHolder pointer and
    // crashes, so views must never read the strip fields directly.
    struct DeviceState {
        juce::String deviceName;
        juce::String error;
        // Physical inputs the assigned device exposes; 0 when none is open and
        // always 0 for outputs. Read under the same lock so the input menus can
        // size themselves without touching the capture object.
        int availableInputs = 0;
        // Backend the stream actually opened in ("ASIO", "Windows Audio", ...).
        // The strips show this so the user never has to guess.
        juce::String deviceType;
    };
    DeviceState getChannelDeviceState(std::uint32_t channelId) const;
    DeviceState getOutputDeviceState(std::uint32_t outputId) const;
    // Active feedback-suppressor notch frequencies for the editor's response
    // graph, copied under stateLock. Returns the number written.
    int getChannelFeedbackNotches(std::uint32_t channelId, float* freqs, int max) const;
    int getChannelFeedbackNotches(std::uint32_t channelId, float* freqs,
                                  float* depthsDb, int max) const;
    int getOutputFeedbackNotches(std::uint32_t outputId, float* freqs, int max) const;
    int getOutputFeedbackNotches(std::uint32_t outputId, float* freqs,
                                 float* depthsDb, int max) const;
    // Locked copies for the views that list failures or watch devices.
    std::vector<std::pair<juce::String, juce::String>> getDeviceErrors() const;
    std::vector<juce::String> getAssignedInputDeviceNames() const;

    struct ReloadableDevice {
        juce::String label;
        juce::String deviceName;
        std::uint32_t stripId = 0;
        bool isInput = false;
        // Background recovery attempts keep their driver error on the strip
        // but must not raise a modal "devices could not be opened" dialog.
        bool quiet = false;
    };
    std::vector<ReloadableDevice> getReloadableDevices() const;
    // Several channels can share an input device and any of them may be the one
    // that was watched, so an input counts by its device and an output by its strip.
    bool isDeviceWatched(const ReloadableDevice& device) const;
    // Message thread, a few times a second, from as many windows as there are:
    // opens watched devices again that fail. See pluginrack::AutoReload.
    void pollAutoReload(std::uint32_t nowMs);
    // Reopens one device on the background opener. If it refuses, the current
    // stream is kept (the old playback/capture is only replaced on success).
    void reloadDeviceAsync(const ReloadableDevice& device);
    // Reopens several devices and automatically retries any that fail, so a
    // device that was busy during a reload gets another chance.
    void reloadDevicesAsync(const std::vector<ReloadableDevice>& devices);
    void render(int frames);
    void releaseResources();
    // Device-free render tests only (app/tests/support/EngineHarness). The
    // app never sets these: without a device every channel reads silence,
    // and the scene-swap fade is armed by the restore commit. Tests drive
    // render() directly, so they need a way to feed channel inputs and arm
    // the fade. (The restore commit resolves cached route/send indexes
    // itself via rebuildRenderPlan, so no routing workaround is needed.)
    // Per-block input feed, keyed by strip position in getChannels().
    // render() calls it in place of the device captures when set; an unset
    // channel keeps the silence render() cleared into its buffer. Single
    // threaded by construction: install once from the message thread before
    // the first render and never replace it while render() can run. The
    // setter takes stateLock, so a concurrent render either sees the old
    // feed, the new one, or takes the render-miss silence path — never a
    // torn read. EngineHarness upholds this: it installs the feed in its
    // constructor and only renders on its own thread afterwards.
    using TestInputFeed = std::function<void(Channel&, int)>;
    void setTestInputFeed(TestInputFeed feed);
    // Device-free render tests only: attaches a plugin-free insert row to a
    // channel and keys its side chain from a strip, so tests can observe the
    // filled key buffer without loading a plugin. The insert stays bypassed
    // (processBlock is a no-op) while render() fills its sideChainBuffer from
    // the selected source every block. Returns the probe insert id, or 0 when
    // the channel does not exist. Message thread only, before rendering (the
    // same single-threaded contract as setTestInputFeed): takes stateLock and
    // refreshes the render plan and side-chain caches like any structural
    // edit. Read the key back with channelSideChainKey().
    std::uint32_t addTestSideChainProbe(std::uint32_t channelId,
                                        pluginrack::SideChainSource source,
                                        std::uint32_t sourceId,
                                        pluginrack::SideChainTap tap);
    // Device-free render tests only: the key buffer addTestSideChainProbe's
    // insert filled on the last render(), or nullptr when the channel/insert
    // is unknown. Call between blocks on the render thread, like the
    // EngineHarness buffer readers.
    const juce::AudioBuffer<float>* channelSideChainKey(std::uint32_t channelId,
                                                        std::uint32_t insertId) const;
    // Device-free app tests only: installs a playback as an output's live
    // stream and records the requested output buffer size, so setOutputDevice
    // drives the synchronous in-place buffer path without opening hardware.
    bool installTestOutputPlayback(std::uint32_t outputId,
                                   std::shared_ptr<OutputPlayback> playback,
                                   const juce::String& deviceName,
                                   int requestedBufferSize);
    // Arms the scene-swap fade render() applies to every output: the next
    // totalFrames samples ramp from silence. Non-positive clears it. Atomics
    // only: safe to call from any thread, including while render() runs.
    void startSceneFade(int totalFrames);
    // Ensures every channel with an assigned input device shares one capture
    // opened wide enough for the highest physical index it maps. Callers that
    // change inputChannels/layout must re-assign the device or call this.
    void prepareInputs();
    // prepareInputs on a worker when called from the message thread.
    void prepareInputsWithoutBlocking();

    std::uint32_t addChannel();
    // Removes a channel and its routes. Returns an empty string on success, or
    // the reason the change was refused: the startup opener holds Channel*
    // across a device probe, and the scene validator needs at least one
    // channel, so the last strip cannot be removed.
    juce::String removeChannel(std::uint32_t channelId);
    // Called on the message thread just before a channel, output or bus is
    // freed, and only when it really will be. Several boards and two windows
    // can show the same strip; whatever refers to it has to let go here.
    std::function<void(std::uint32_t id, bool isChannel)> onStripRemoving;
    // Moves a channel to scene-order position targetIndex (clamped). The mixer's
    // drag handle calls this; the engine order is what scenes save, so the new
    // arrangement survives a save/load. Channel objects never move in memory
    // (only the owning unique_ptrs do), so strips' Channel& stays valid.
    void moveChannel(std::uint32_t channelId, int targetIndex);
    // Output-side twin of moveChannel: the mixer's output strips reorder with
    // the same handle. Routes and EQ windows address outputs by id/scene-order,
    // so a move only reshuffles the scene order.
    void moveOutput(std::uint32_t outputId, int targetIndex);
    std::uint32_t addOutput();
    juce::String removeOutput(std::uint32_t outputId);
    juce::String setChannelInputDevice(std::uint32_t channelId, const juce::String& deviceName);
    // Names a capture device on a strip without opening it: the caller batches
    // several assignments (a mono split) and then calls reopenInputsAsync()
    // so the shared capture opens once at the widest mapping.
    void assignChannelInputDevice(std::uint32_t channelId, const juce::String& deviceName);
    juce::String setOutputDevice(std::uint32_t outputId, const juce::String& deviceName);
    juce::String getClockDescription() const;
    // The device name behind the clock output; empty when no output owns the
    // clock. I/O uses it to name the stream the measurement travels through.
    juce::String getClockOutputDeviceName() const;
    // True for the single output strip whose stream currently drives the
    // engine clock; the mixer paints its status dot blue.
    bool isClockOutput(std::uint32_t outputId) const;
    // On the message thread these never wait for a scan: they return the last
    // list and refresh it in the background when it is stale.
    juce::StringArray getAvailableInputDevices() const;
    juce::StringArray getAvailableOutputDevices() const;
    // ASIO drivers this build can reach; empty means "Force ASIO" is a no-op.
    juce::StringArray getAsioDeviceNames() const;
    // Points the clock output at the ASIO device that corresponds to the
    // current clock endpoint, enabling the duplex switch so that interface can
    // also carry a capture. Returns a user-facing status line: what happened,
    // or what the user has to choose instead of guessing.
    juce::String forceAsio();
    // Moves input strips that name the same interface as `clockDevice` onto
    // that device, so the clock's duplex callback can feed them. Returns how
    // many strips moved. `previous` receives their old assignments so a failed
    // clock open can put them back.
    int retargetInputsToClockDevice(
        const juce::String& clockDevice,
        std::vector<std::pair<std::uint32_t, juce::String>>* previous = nullptr);
    // Message-thread watchdog: flags a strip whose assigned device is no longer
    // enumerated (unplugged or disabled while the stream was open), so the UI
    // shows it as missing instead of leaving the status dot green. Only adds
    // the marker; a successful open clears it. Returns true when any strip
    // changed. Cheap enough for a UI timer: enumeration is cached.
    bool refreshDeviceAvailability();
    // Cheap companion to refreshDeviceAvailability for the fast UI timer: no
    // enumeration. Notices the clock stream that stopped or went silent
    // (unplugged, disabled, system default switched, or failed to open) and
    // promotes another output or the internal clock so every other device keeps
    // playing. Returns true when the clock changed.
    bool checkClockHealth();
    // Gives the clock role back to the first output when its endpoint returns.
    // Message-thread only; no-op while a device job is running. Returns true
    // when the clock changed.
    bool maybeReclaimClock();
    // Loads the VST3 on a worker and installs it on the message thread:
    // instantiation blocks for as long as the plugin needs to initialise, and
    // doing that here froze the window. pluginUniqueId selects the class
    // inside a multi-class bundle (0 = the bundle's first one). done() runs on
    // the message thread with an error message, or an empty string on success.
    void addPluginAsync(std::uint32_t channelId, const juce::File& file, int pluginUniqueId,
                        std::function<void(juce::String)> done);
    void removePlugin(std::uint32_t channelId, std::uint32_t insertId);
    void setPluginBypassed(std::uint32_t channelId, std::uint32_t insertId, bool bypassed);
    // Side-chain routing for one insert (schema 8). Takes stateLock, like the
    // other setters; the render thread reads the same fields under it.
    void setPluginSideChain(std::uint32_t channelId, std::uint32_t insertId,
                            pluginrack::SideChainSource source, std::uint32_t sourceId,
                            pluginrack::SideChainTap tap, float gainDb);
    // Buses: full strips between channels and outputs. Channel sends are
    // post-fader; bus routes into outputs are additive, so a channel can feed
    // the dry output and one or more buses in parallel. A bus with no routes is
    // key-only, which is what the old aux bus became in schema 9.
    std::uint32_t addBus(const juce::String& name = {});
    void removeBus(std::uint32_t busId);
    // Sends and routes are sparse: created by the first non-off edit, erased
    // when set back to kSendOffDb. Creation past the scene cap is refused.
    void setBusSend(std::uint32_t channelId, std::uint32_t busId, float gainDbL, float gainDbR);
    // Input trim on the summed bus signal (-12..+12 dB).
    void setBusTrim(std::uint32_t busId, float trimDb);
    void setBusRoute(std::uint32_t busId, std::uint32_t outputId, float gainDbL, float gainDbR);
    // Moves an existing send/route to another point on the channel. A tap with
    // no matching strip connection does nothing.
    void setBusSendTap(std::uint32_t channelId, std::uint32_t busId, pluginrack::Tap tap);
    pluginrack::Tap getBusSendTap(std::uint32_t channelId, std::uint32_t busId) const;
    pluginrack::Tap getSendTap(std::uint32_t channelId, std::uint32_t outputId) const;
    // Moves a send/route's landing point on its destination strip. Input is
    // the legacy pre-chain sum; an Item tap names the chain row the feed
    // joins after; Output joins after the fader. A tap with no matching
    // strip connection does nothing.
    void setSendDestTap(std::uint32_t channelId, std::uint32_t outputId, pluginrack::Tap tap);
    pluginrack::Tap getSendDestTap(std::uint32_t channelId, std::uint32_t outputId) const;
    void setBusSendDestTap(std::uint32_t channelId, std::uint32_t busId, pluginrack::Tap tap);
    pluginrack::Tap getBusSendDestTap(std::uint32_t channelId, std::uint32_t busId) const;
    // Bus-bus sends (schema 20) and tapped bus routes. Creation past the cap
    // is refused; self patch and cycles are refused.
    void setBusBusSend(std::uint32_t fromBusId, std::uint32_t toBusId, float gainDbL, float gainDbR);
    void setBusBusSendTap(std::uint32_t fromBusId, std::uint32_t toBusId, pluginrack::Tap tap);
    pluginrack::Tap getBusBusSendTap(std::uint32_t fromBusId, std::uint32_t toBusId) const;
    void setBusRouteTap(std::uint32_t busId, std::uint32_t outputId, pluginrack::Tap tap);
    pluginrack::Tap getBusRouteTap(std::uint32_t busId, std::uint32_t outputId) const;
    void setBusRouteDestTap(std::uint32_t busId, std::uint32_t outputId, pluginrack::Tap tap);
    pluginrack::Tap getBusRouteDestTap(std::uint32_t busId, std::uint32_t outputId) const;
    void setBusBusSendDestTap(std::uint32_t fromBusId, std::uint32_t toBusId, pluginrack::Tap tap);
    pluginrack::Tap getBusBusSendDestTap(std::uint32_t fromBusId, std::uint32_t toBusId) const;
    bool busBusWouldCycle(std::uint32_t fromBusId, std::uint32_t toBusId) const;
    // End-to-end latency alignment for taps. On by default; turning it off
    // makes every send/route read the channel output (the old behaviour).
    void setLatencyCompensationEnabled(bool enabled);
    bool isLatencyCompensationEnabled() const;
    // Longest compensated path at any output, and whether it exceeds the tap
    // delay cap (in which case paths are padded only up to the cap).
    int getLatencyCompensationRequiredSamples() const {
        return latencyCompensationRequiredSamples_.load(std::memory_order_relaxed);
    }
    bool isLatencyCompensationIncomplete() const {
        return latencyCompensationIncomplete_.load(std::memory_order_relaxed);
    }
    // Fault containment: re-spawn the child host for a failed insert (Reload).
    // Clears `failed` only on a successful HOSTREADY. Message thread only.
    bool reloadInsert(std::uint32_t channelId, std::uint32_t insertId);
    void moveChannelChainItem(std::uint32_t channelId, pluginrack::ChainItem item, int targetIndex);
    // Removes a chain entry (a built-in effect). Picking the same effect from
    // the plugin menu appends it back; the scene save keeps whatever chain is
    // current, so a saved scene restores the removed state as-is.
    void removeChannelChainItem(std::uint32_t channelId, pluginrack::ChainItem item);
    void removeOutputChainItem(std::uint32_t outputId, pluginrack::ChainItem item);
    // Replaces a strip's chain order wholesale: "Reset to Defaults" needs to
    // put the built-in rows back, which no move can express.
    void setChannelChain(std::uint32_t channelId, const std::vector<pluginrack::ChainItem>& chain);
    void setOutputChain(std::uint32_t outputId, const std::vector<pluginrack::ChainItem>& chain);
    // The chain a freshly created or reset strip starts with.
    static std::vector<pluginrack::ChainItem> defaultChain();
    void addOutputPluginAsync(std::uint32_t outputId, const juce::File& file, int pluginUniqueId,
                              std::function<void(juce::String)> done);
    struct HighestLatencyInsert { std::uint32_t channelId = 0; std::uint32_t insertId = 0; juce::String name; int latencySamples = 0; };
    HighestLatencyInsert getHighestLatencyInsert(std::uint32_t channelId) const;
    void removeOutputPlugin(std::uint32_t outputId, std::uint32_t insertId);
    void setOutputPluginBypassed(std::uint32_t outputId, std::uint32_t insertId, bool bypassed);
    void setOutputPluginSideChain(std::uint32_t outputId, std::uint32_t insertId,
                                  pluginrack::SideChainSource source, std::uint32_t sourceId,
                                  pluginrack::SideChainTap tap, float gainDb);
    void moveOutputChainItem(std::uint32_t outputId, pluginrack::ChainItem item, int targetIndex);
    // Appends a built-in effect not currently in the strip's chain, so picking
    // a removed built-in from the plugin menu restores it. No-op if present.
    void ensureChannelChainItem(std::uint32_t channelId, pluginrack::ChainItem item);
    void ensureOutputChainItem(std::uint32_t outputId, pluginrack::ChainItem item);

    void setChannelGain(std::uint32_t channelId, float gainDb);
    void setChannelTrim(std::uint32_t channelId, float trimDb);

    // Auto mic trim. start posts a ~10 s listen on the channel's post-trim
    // signal; poll getChannelAutoTrim from the message thread. A manual trim
    // change while listening interrupts it (the measurement would be mixed).
    enum class AutoTrimState { Idle = 0, Learning = 1, Done = 2, Interrupted = 3 };
    struct AutoTrimStatus {
        AutoTrimState state = AutoTrimState::Idle;
        float progress = 0.0f;
        pluginrack::AutoTrimResult result;  // meaningful once state == Done
        float startTrimDb = 0.0f;
    };
    void startChannelAutoTrim(std::uint32_t channelId);
    void cancelChannelAutoTrim(std::uint32_t channelId);
    AutoTrimStatus getChannelAutoTrim(std::uint32_t channelId);
    // Returns a Done/Interrupted status to Idle once the UI has consumed it.
    void clearChannelAutoTrim(std::uint32_t channelId);
    void setChannelPan(std::uint32_t channelId, float pan);
    // Rename with a reason: empty string means the name was applied, anything
    // else is the message the rename dialog shows while it stays open.
    juce::String renameChannel(std::uint32_t channelId, const juce::String& name);
    void setChannelName(std::uint32_t channelId, const juce::String& name);
    void setChannelMuted(std::uint32_t channelId, bool muted);
    void setChannelSoloed(std::uint32_t channelId, bool soloed);
    // Message thread. A forgotten solo silences every other strip, so the
    // toolbar shows the count and offers one click to clear them all.
    int getSoloedChannelCount() const;
    void clearAllSolos();
    void setChannelLayout(std::uint32_t channelId, pluginrack::ChannelLayout layout);
    void setChannelInputChannels(std::uint32_t channelId, const std::vector<int>& inputChannels);
    void setChannelMapping(std::uint32_t channelId, pluginrack::ChannelLayout layout, const std::vector<int>& inputChannels);
    // Creates the route when the channel does not feed that output yet, unless
    // the gain is off.
    void setSendGain(std::uint32_t channelId, std::uint32_t outputId, float gainDb);
    void setSendGainL(std::uint32_t channelId, std::uint32_t outputId, float gainDb);
    void setSendGainR(std::uint32_t channelId, std::uint32_t outputId, float gainDb);
    // Patches drag-and-drop: create a 0 dB route if absent or off, else keep its
    // level, then move its tap.
    // removeSend erases the route so the output stops receiving the channel.
    void connectSend(std::uint32_t channelId, std::uint32_t outputId,
                     const pluginrack::Tap& tap);
    void removeSend(std::uint32_t channelId, std::uint32_t outputId);
    float getSendGain(std::uint32_t channelId, std::uint32_t outputId) const;
    float getSendGainL(std::uint32_t channelId, std::uint32_t outputId) const;
    float getSendGainR(std::uint32_t channelId, std::uint32_t outputId) const;
    void setOutputGain(std::uint32_t outputId, float gainDb);
    void setOutputMuted(std::uint32_t outputId, bool muted);
    juce::String renameOutput(std::uint32_t outputId, const juce::String& name);
    void setOutputName(std::uint32_t outputId, const juce::String& name);
    void setOutputLayout(std::uint32_t outputId, pluginrack::ChannelLayout layout);
    void setOutputFlipped(std::uint32_t outputId, bool flipped);
    // Marks one output as the monitor (clears the flag on every other output).
    void setOutputMonitor(std::uint32_t outputId, bool monitor);
    // Listen solo (PFL/AFL to the monitor output) instead of solo-in-place.
    // Session-wide; saved in the scene. Listen needs a monitor output.
    void setListenSolo(bool listen);
    bool isListenSolo() const noexcept { return listenSolo_.load(); }
    void setListenAfterFader(bool afterFader);
    bool isListenAfterFader() const noexcept { return listenAfterFader_.load(); }
    bool hasMonitorOutput() const;
    // Picks which device channel pair this output plays on (0 = 1/2, 2 = 3/4).
    // Odd or negative values snap to the pair below. The pair only takes
    // effect on a live stream, so a device-carrying output reopens alone on
    // the background opener; silent outputs just store it for later.
    void setOutputFirstChannel(std::uint32_t outputId, int firstChannel);
    int getOutputFirstChannel(std::uint32_t outputId) const;
    // Physical channels the open device exposes; 0 when nothing is open.
    int getOutputDeviceChannelCount(std::uint32_t outputId) const;

    // EQ API mirroring core MixerEngine: setChannelEq/setOutputEq swap bands
    // (bypass state kept) and rebuild coefficients on the message thread
    // under stateLock; the bypass setters take effect live, no re-prepare,
    // and reset filter state when engaging so re-enabling starts clean.
    // The delay setters size the line on first use and glide the read
    // distance, so they are equally safe to call while render() runs.
    // Outputs are indexed by scene-order position like core; channels by id.
    void setChannelEq(std::uint32_t channelId, const std::vector<pluginrack::EqBand>& bands);
    void setChannelEqBypassed(std::uint32_t channelId, bool bypassed);
    void setChannelEqDelay(std::uint32_t channelId, float delayMs);
    void setChannelEqPhaseFlip(std::uint32_t channelId, bool flipped);
    void setChannelColourHue(std::uint32_t channelId, float hueDegrees);
    void setChannelEqRtaOffset(std::uint32_t channelId, float offsetDb);
    void setChannelEqRtaWeighting(std::uint32_t channelId, int weighting);
    void setChannelMultibandRtaOffset(std::uint32_t channelId, float offsetDb);
    void setChannelMultibandRtaWeighting(std::uint32_t channelId, int weighting);
    void setChannelDeEsserRtaOffset(std::uint32_t channelId, float offsetDb);
    void setChannelDeEsserRtaWeighting(std::uint32_t channelId, int weighting);
    void setChannelFeedbackSuppressorRtaOffset(std::uint32_t channelId, float offsetDb);
    void setChannelFeedbackSuppressorRtaWeighting(std::uint32_t channelId, int weighting);
    void setOutputEq(std::uint32_t outputId, const std::vector<pluginrack::EqBand>& bands);
    void setOutputEqBypassed(std::uint32_t outputId, bool bypassed);
    void setOutputEqDelay(std::uint32_t outputId, float delayMs);
    void setOutputEqPhaseFlip(std::uint32_t outputId, bool flipped);
    void setOutputColourHue(std::uint32_t outputId, float hueDegrees);
    void setOutputEqRtaOffset(std::uint32_t outputId, float offsetDb);
    void setOutputEqRtaWeighting(std::uint32_t outputId, int weighting);
    void setOutputMultibandRtaOffset(std::uint32_t outputId, float offsetDb);
    void setOutputMultibandRtaWeighting(std::uint32_t outputId, int weighting);
    void setOutputDeEsserRtaOffset(std::uint32_t outputId, float offsetDb);
    void setOutputDeEsserRtaWeighting(std::uint32_t outputId, int weighting);
    void setOutputFeedbackSuppressorRtaOffset(std::uint32_t outputId, float offsetDb);
    void setOutputFeedbackSuppressorRtaWeighting(std::uint32_t outputId, int weighting);
    void setChannelEffects(std::uint32_t channelId,
                           const std::vector<pluginrack::DynamicsEffect>& effects);
    void setOutputEffects(std::uint32_t outputId,
                          const std::vector<pluginrack::DynamicsEffect>& effects);
    void setChannelMultiband(std::uint32_t channelId,
                             const std::vector<pluginrack::MultibandEffect>& effects);
    void setOutputMultiband(std::uint32_t outputId,
                            const std::vector<pluginrack::MultibandEffect>& effects);
    void setChannelDeEssers(std::uint32_t channelId,
                            const std::vector<pluginrack::DeEsserEffect>& effects);
    void setOutputDeEssers(std::uint32_t outputId,
                           const std::vector<pluginrack::DeEsserEffect>& effects);
    void setChannelLimiters(std::uint32_t channelId,
                            const std::vector<pluginrack::LimiterEffect>& effects);
    void setOutputLimiters(std::uint32_t outputId,
                           const std::vector<pluginrack::LimiterEffect>& effects);
    void setChannelFeedbackSuppressors(std::uint32_t channelId,
                                      const std::vector<pluginrack::FeedbackSuppressorEffect>& effects);
    void setOutputFeedbackSuppressors(std::uint32_t outputId,
                                     const std::vector<pluginrack::FeedbackSuppressorEffect>& effects);
    void setChannelSpectralDenoisers(std::uint32_t channelId,
                                     const std::vector<pluginrack::SpectralDenoiserEffect>& effects);
    // Listen plays only what the denoiser takes out. It belongs to the open
    // editor: left on, a strip sends nothing but noise and nothing shows why.
    void endDenoiserListen(std::uint32_t stripId, bool isOutput);
    void setOutputSpectralDenoisers(std::uint32_t outputId,
                                    const std::vector<pluginrack::SpectralDenoiserEffect>& effects);
    // Test-tone generator chain items.
    void setChannelGenerators(std::uint32_t channelId,
                              const std::vector<pluginrack::GeneratorEffect>& effects);
    void setOutputGenerators(std::uint32_t outputId,
                             const std::vector<pluginrack::GeneratorEffect>& effects);
    void setChannelSaturations(std::uint32_t channelId,
                         const std::vector<pluginrack::SaturationEffect>& effects);
    void setOutputSaturations(std::uint32_t outputId,
                        const std::vector<pluginrack::SaturationEffect>& effects);
    void setChannelReverbs(std::uint32_t channelId,
                         const std::vector<pluginrack::ReverbEffect>& effects);
    void setOutputReverbs(std::uint32_t outputId,
                        const std::vector<pluginrack::ReverbEffect>& effects);
    void setChannelDelays(std::uint32_t channelId,
                         const std::vector<pluginrack::DelayEffect>& effects);
    void setOutputDelays(std::uint32_t outputId,
                        const std::vector<pluginrack::DelayEffect>& effects);

    // Noise-profile learning runs on the audio thread; these only flip a flag
    // or read the processor's atomic progress. The profile is handed back to
    // the message thread through take*LearnedProfile.
    void startChannelDenoiserLearn(std::uint32_t channelId, std::uint32_t effectId);
    void startOutputDenoiserLearn(std::uint32_t outputId, std::uint32_t effectId);
    float getChannelDenoiserLearnProgress(std::uint32_t channelId, std::uint32_t effectId);
    float getOutputDenoiserLearnProgress(std::uint32_t outputId, std::uint32_t effectId);
    bool takeChannelDenoiserLearnedProfile(std::uint32_t channelId, std::uint32_t effectId,
                                           std::vector<float>& profile, double& sampleRate);
    bool takeOutputDenoiserLearnedProfile(std::uint32_t outputId, std::uint32_t effectId,
                                          std::vector<float>& profile, double& sampleRate);

    // Live gain reduction per trim band for the denoiser editor meter.
    std::array<float, pluginrack::kSpectralDenoiserTrimBandCount>
    getChannelDenoiserBandReduction(std::uint32_t channelId, std::uint32_t effectId);
    std::array<float, pluginrack::kSpectralDenoiserTrimBandCount>
    getOutputDenoiserBandReduction(std::uint32_t outputId, std::uint32_t effectId);

    const std::vector<std::unique_ptr<Channel>>& getChannels() const;
    // One short locked snapshot for the warning UI: cached clip latches, mute/
    // solo, device names and active sends/taps. No per-strip lock churn and no
    // scene capture; render stays unaffected.
    pluginrack::WarningSnapshot captureWarningSnapshot(
        const juce::String& resolvedDefaultOutputName = {}) const;
    double getSampleRate() const;
    // Lock-free mirror of getSampleRate for the UI timers. The engine rate is
    // published to atomicSampleRate_ wherever currentSampleRate is written
    // (the clock output's open path), so a view can follow it without taking
    // stateLock.
    double getCurrentSampleRate() const noexcept {
        return atomicSampleRate_.load(std::memory_order_relaxed);
    }
    // Monotonic counter bumped once by every public mutator that changes state
    // a scene save would write. The autosave poll compares it with the plugin
    // parameter revision and only serialises the scene when one moved. It is a
    // plain atomic load: callable from the message thread without stateLock.
    std::uint64_t getStructureRevision() const noexcept {
        return structureRevision_.load(std::memory_order_relaxed);
    }
    // Delay the strip's chain adds at the engine's current rate, from the same
    // rule table render charges tap compensation with (chainItemLatencySamples:
    // inserts, chained denoisers, non-bypassed limiters, the EQ delay line).
    // Views that label latency must ask here instead of counting rows
    // themselves; a second model goes stale the moment a family joins the
    // table. Bus is an alias of Output, so these two overloads cover every
    // strip kind.
    int stripLatencySamples(const Channel& strip) const;
    int stripLatencySamples(const Output& strip) const;
    // Delay between the strip input and one of its taps, using the same Item
    // identity rule as render (Scene.h firstChainItemIndex).
    int stripTapLatencySamples(const Channel& channel, const pluginrack::Tap& tap) const;
    int stripTapLatencySamples(const Output& strip, const pluginrack::Tap& tap) const;
    const std::vector<std::unique_ptr<Output>>& getOutputs() const;
    const std::vector<std::unique_ptr<Bus>>& getBuses() const;
    std::vector<std::unique_ptr<Bus>>& getBuses() { return buses; }
    const std::vector<std::unique_ptr<BusSend>>& getBusSends() const;
    const std::vector<std::unique_ptr<BusRoute>>& getBusRoutes() const;
    const std::vector<std::unique_ptr<BusBusSend>>& getBusBusSends() const;
    // Peak of the key currently reaching the insert's side-chain input. Zero
    // when the insert has no side-chain source. Read by the UI timer.
    float getSideChainKeyPeak(std::uint32_t ownerId, std::uint32_t insertId, bool isOutput) const;
    const std::vector<std::unique_ptr<Route>>& getRoutes() const;

    Channel* getChannelById(std::uint32_t channelId) {
        for (auto& c : channels) {
            if (c->id == channelId) return c.get();
        }
        return nullptr;
    }

    Output* getOutputById(std::uint32_t outputId) {
        for (auto& o : outputs) {
            if (o->id == outputId) return o.get();
        }
        return nullptr;
    }

    Bus* getBusById(std::uint32_t busId) {
        for (auto& b : buses) {
            if (b->id == busId) return b.get();
        }
        return nullptr;
    }

    LatencyReport getLatencyReport() const;

    FifoDiagnostics getFifoDiagnostics() const;
    SupportSnapshot getSupportSnapshot() const;
    // Copies the latest render stage sample and resets the hold. Settings owns
    // this consume; getFifoDiagnostics does not read the stage hold.
    RenderStageSample consumeRenderStageDiagnostics();
    // Green/yellow/red per stream, from the same underrun + fill window the
    // strips display. A missing stream reads green so the auto-reload
    // controller falls back to the error path.
    pluginrack::StreamHealth getChannelHealth(std::uint32_t channelId) const;
    pluginrack::StreamHealth getOutputHealth(std::uint32_t outputId) const;
    bool getSlicedRenderEnabled() const { return slicedRender_.load(); }
    // The K-weighted loudness meter costs four biquads per sample per strip, so
    // it only runs while a LUFS readout is on screen (the UI turns it on).
    void setLoudnessMeterEnabled(bool enabled) { loudnessMeterEnabled_.store(enabled); }
    bool getLoudnessMeterEnabled() const { return loudnessMeterEnabled_.load(); }
    bool getNonFiniteScrubEnabled() const { return nonFiniteScrub_.load(); }
    bool getHealthReloadDevices() const { return healthReload_.load(); }
    // Fault containment (beta): run insert DSP in a child process. Default off;
    // persisted scene/schema changes are deferred until Stage 2 passes.
    void setChildProcessDsp(bool enabled) { childProcessDsp_.store(enabled, std::memory_order_release); }
    bool getChildProcessDsp() const { return childProcessDsp_.load(std::memory_order_acquire); }
    // Per-strip recall (--staged-recall, off by default). Crashed with
    // 0xC0000005 on the first headless probe run (fixed 2026-12-01, null
    // strip placeholders reaching the plan rebuild) and re-measured since
    // (2026-12-10, no win at the measured sizes), so the default is unchanged.
    // See docs/snapshot-open-items.md. Kept as a member so the commit shapes
    // stay testable.
    void setStagedRecall(bool enabled) { stagedRecall_.store(enabled, std::memory_order_release); }
    bool getStagedRecall() const { return stagedRecall_.load(std::memory_order_acquire); }
    pluginrack::StreamHealthThresholds getHealthThresholds() const;
    // Render-load summary from the clock callback: percentiles of the time
    // spent inside render(), the share of a block period that p99 costs, and
    // the fill distribution that shows whether the FIFO target is right.
    pluginrack::AudioTelemetry::Summary getRenderTelemetry() const;

    struct LatencyProfileState {
        bool active = false;
        bool finished = false;
        bool failed = false;
        int stepIndex = 0;
        int totalSteps = 0;
        int startBuffer = 0;
        int currentBuffer = 0;
        int remainingMs = 0;
    };
    // Guided search for the smallest buffer this device survives: it steps the
    // size down one notch, watches for real audio events, and puts the sizes it
    // found back on the first failure.
    void startLatencyProfile();
    void cancelLatencyProfile();
    // Call from a UI timer while the search is active.
    LatencyProfileState tickLatencyProfile();
    LatencyProfileState getLatencyProfileState() const;
    bool isLatencyProfileActive() const { return latencyProfile_.status().active; }

    // listenDevice selects the capture that listens for the returning click
    // (an open input device name). Empty means any open input.
    void startLatencyMeasurement(const juce::String& listenDevice = {});
    void cancelLatencyMeasurement();
    // Message-thread watchdog for a measurement that can never finish: no
    // clock output renders, no input capture is open, or the audio clock is
    // stopped. The render path times out a hunt it started; this covers the
    // case where nothing renders at all. Safe to call at UI refresh rate.
    void pollLatencyMeasurement();
    // Drops a stale result; called whenever the device graph or its buffer
    // configuration changes, because the old figure no longer describes it.
    void resetLatencyMeasurement();
    bool isLatencyMeasuring() const { return latencyMeasureActive_.load(std::memory_order_relaxed); }
    double getMeasuredLatencyMs() const;

    // includePluginState=false builds the structural half of the scene only:
    // strips, routes, buses and device settings, without asking every plugin
    // for its state blob. The autosave polls this cheap form to notice edits.
    pluginrack::Scene makeScene(bool includePluginState = true) const;
    // Fills pluginState one insert at a time on the message loop, so a slow or
    // wedged plugin cannot block the UI for the whole save. The engine only
    // resolves each host when its turn arrives; a strip removed meanwhile is
    // skipped.
    void captureScenePluginStates(pluginrack::Scene scene,
                                  std::function<void(pluginrack::Scene)> onDone);
    // Applies a value-only scene to the live strips without rebuilding plugins:
    // faders, pan, mute, solo, layout, EQ, built-in effects and plugin state go
    // into the existing instances, so editors and tails survive. Routing and
    // the strip/bus graph are not touched; SceneDiff decides when this is safe.
    // Message thread. Returns plugin-state errors, empty on success.
    // `live` is the scene captured from the current rig. Only inserts whose
    // state differs from that capture are asked to apply state: a shared blob
    // must not reset a knob the user just moved, and an unchanged recall must
    // not reset plugin tails.
    juce::String applySceneValues(const pluginrack::Scene& scene, const pluginrack::Scene& live);
    // Sum of the live inserts' parameter-edit counters. Compared by the
    // autosave so a knob turned inside a plugin editor counts as a change
    // without capturing any plugin state.
    std::uint64_t getPluginEditRevision() const;
    // Rebuilds strips, plugins, and devices from a saved scene. MUST run on
    // the JUCE message thread: plugin instantiation, editor-window
    // destruction with the old strips, and strip swapping are message-thread
    // operations. openDevicesNow=false records the scene's device assignments
    // and leaves the streams closed; the caller then runs
    // openStripsDevicesAsync() so a slow driver probe never blocks the UI.
    // Returns plugin/device load errors, empty on full success.
    juce::String restoreScene(const pluginrack::Scene& scene, bool openDevicesNow = true);

    // Staged restore for the UI: prepares the strips exactly like restoreScene,
    // then instantiates one insert per message-loop turn and finally commits
    // the swap. A scene with slow plugins therefore keeps repainting and can
    // report progress, instead of freezing the window until the last plugin
    // answers. Returns an error when a restore is already active or devices are
    // still opening; on success onFinished runs once, on the message thread,
    // with the same plugin errors restoreScene returns.
    juce::String beginSceneRestore(const pluginrack::Scene& scene, bool openDevicesNow,
                                   std::function<void(juce::String)> onFinished,
                                   bool keepClockRunning = false,
                                   const pluginrack::Scene* liveScene = nullptr,
                                   std::function<void()> beforeCommit = {});
    bool isSceneRestoreActive() const noexcept {
        return restoreActive_.load(std::memory_order_acquire);
    }
    // Stops a staged restore before it swaps the rig. The completion registered
    // by beginSceneRestore runs with the cancellation message, so UI callers
    // clear their progress state exactly as they do on success.
    bool cancelSceneRestore(const juce::String& reason);
    int getSceneRestoreDone() const noexcept {
        return restoreDone_.load(std::memory_order_relaxed);
    }
    int getSceneRestoreTotal() const noexcept {
        return restoreTotal_.load(std::memory_order_relaxed);
    }

    // RAII guard that batches device-cache.json writes while active. Nested
    // guards reference-count via deviceCacheBatchDepth_ and flush once when
    // the outermost guard exits if any entry was recorded.
    struct DeviceCacheBatchGuard {
        explicit DeviceCacheBatchGuard(AudioEngine& engine);
        ~DeviceCacheBatchGuard();
        DeviceCacheBatchGuard(const DeviceCacheBatchGuard&) = delete;
        DeviceCacheBatchGuard& operator=(const DeviceCacheBatchGuard&) = delete;
        DeviceCacheBatchGuard(DeviceCacheBatchGuard&&) = delete;
        DeviceCacheBatchGuard& operator=(DeviceCacheBatchGuard&&) = delete;

    private:
        AudioEngine& engine_;
    };

private:
    class DeviceOpenThread;
    class InternalClock;

    // One plugin still waiting to be instantiated by the staged restore.
    struct PendingInsertLoad {
        InsertSlot* insert = nullptr;
        juce::String ownerName;
        juce::String pluginState;
        int pluginUniqueId = 0;
    };

    // One child insert mid-handshake. The worker owns a shared copy and fills
    // it after the blocking startChildInsert returns; the message thread
    // consumes it on the next timer tick. done is the handoff flag, cancelled
    // tells a late worker to reap its child instead of publishing it.
    struct AsyncInsertLoad {
        PendingInsertLoad load;
        std::unique_ptr<PluginProcessHost> child;
        int latencySamples = 0;
        juce::String error;
        std::atomic<bool> done{false};
        std::atomic<bool> cancelled{false};
    };

    // Everything a staged restore owns between begin and commit. Prepared
    // strips stay private to the engine; the live rig only changes hands in
    // commitSceneRestore(), which is the same brief swap restoreScene always
    // performed.
    struct SceneRestoreJob {
        std::vector<std::unique_ptr<Channel>> channels;
        std::vector<std::unique_ptr<Output>> outputs;
        std::vector<std::unique_ptr<Bus>> buses;
        std::vector<std::unique_ptr<Route>> routes;
        std::vector<std::unique_ptr<BusSend>> busSends;
        std::vector<std::unique_ptr<BusRoute>> busRoutes;
        std::vector<std::unique_ptr<BusBusSend>> busBusSends;
        std::vector<std::uint32_t> channelIds;
        std::vector<std::uint32_t> outputIds;
        std::vector<std::uint32_t> busIds;
        std::vector<PendingInsertLoad> pending;
        // The in-flight async inserts, at most kMaxParallelInsertLoads. Empty
        // while the message thread is idle and while the blocking drain runs.
        std::vector<std::shared_ptr<AsyncInsertLoad>> loading;
        std::map<std::uint32_t, juce::String> desiredInputDevices;
        std::map<std::uint32_t, juce::String> desiredOutputDevices;
        juce::String errors;
        double sampleRate = 0.0;
        int bufferSize = 0;
        std::uint32_t maxInsertId = 0;
        std::uint32_t maxChannelId = 0;
        std::uint32_t maxOutputId = 0;
        bool openDevicesNow = false;
        // Scenes written before schema 4 carry no tuning block, and loading
        // one leaves the live settings alone.
        std::optional<pluginrack::AudioSettings> audio;
        bool listenSolo = false;
        bool listenAfterFader = false;
        // A scene recall keeps the device streams and their render hook alive;
        // only a full load that may reopen devices parks the clock.
        bool keepClockRunning = false;
        std::function<void(juce::String)> onFinished;
        // Runs once on the message thread after the last insert load and
        // immediately before the rig swap. UI callers close editors and effect
        // windows here, while the strips they reference still exist.
        std::function<void()> beforeCommit;
    };

    juce::String prepareSceneRestore(const pluginrack::Scene& scene, bool openDevicesNow,
                                     bool reuseUnchangedStrips = false,
                                     const pluginrack::Scene* liveScene = nullptr);
    // Starts one DSP child for a new insert: spawn, the HOSTREADY handshake,
    // the format publish, and the latency query. Worker thread only (it waits
    // for the plugin to load and blocks on the control channel). Restores push
    // their saved scene blob here (empty for a new insert); the message thread
    // publishes the host with adoptPreparedChildHost. Static so the worker
    // never touches `this` (the engine may be destroyed while it runs; the
    // worker checks the alive token instead). Kills and reaps the child on any
    // failure. Returns false with `error` set; `latencySamples` carries the
    // worker-side query (0 when the child reported none).
    static bool startChildInsert(const juce::File& file, int pluginUniqueId, double rate,
                                 int blockSize, int readyTimeoutMs, int prepareTimeoutMs,
                                 const juce::String& stateBase64,
                                 std::unique_ptr<PluginProcessHost>& out, int& latencySamples,
                                 juce::String& error);
    bool loadNextPendingInsert();
    void startPendingInsertLoad(SceneRestoreJob& job);
    void publishLoadedInsert(SceneRestoreJob& job, AsyncInsertLoad& result);
    // The synchronous twin of the staged loader: pops one pending insert and
    // runs the same child handshake inline. restoreScene drains it; the async
    // timer never runs it. On the child path no app-side instance is ever
    // built; only --in-process-dsp loads in-process.
    // Child startup budgets shared by the add paths and the scene restore:
    // the HOSTREADY wait matches the old message-thread loadChildHost call,
    // and the adoption budget matches the control timeout loadChildHost gives
    // the same state push and format publish.
    static constexpr int kChildInsertReadyTimeoutMs = 20000;
    static constexpr int kChildInsertAdoptTimeoutMs = 500;
    // A staged restore starts a few children at once. They compete for the
    // CPU while their plugins initialise, so the worker-side handshake gets a
    // wider budget; nothing on the message thread waits for it.
    static constexpr std::size_t kMaxParallelInsertLoads = 3;
    static constexpr int kRestoreInsertPrepareTimeoutMs = 5000;
    bool loadNextPendingInsertBlocking();
    juce::String commitSceneRestore();
    // The two commit shapes. The dispatcher above picks one per job.
    juce::String commitSceneRestoreWholeRig();
    juce::String commitSceneRestorePerStrip();
    // Both need stateLock. The tuning goes in while the old strips are still in
    // place, so their streams are the ones told to reopen; the solo mode goes
    // in with the strips whose solo buttons it reads.
    void applyRestoreTuningLocked(const SceneRestoreJob& job);
    void applyRestoreSoloModeLocked(const SceneRestoreJob& job);
    // True when the job keeps every strip the live rig already has, in the
    // same order, so a per-strip swap can publish the target order once and
    // then replace one channel at a time.
    bool stagedRecallGraphMatches();    void abortSceneRestore();
    void timerCallback() override;

    std::unique_ptr<SceneRestoreJob> restoreJob_;
    std::atomic<bool> restoreActive_{false};
    std::atomic<int> restoreDone_{0};
    std::atomic<int> restoreTotal_{0};
    // Short fade-in after a structural scene recall. The swap itself happens
    // under stateLock; starting the new mix at zero removes the step at the
    // seam without parking the device clock.
    std::atomic<int> sceneSwapFadeTotal_{1};
    std::atomic<int> sceneSwapFadeRemaining_{0};

    // Kept separate from the scene-restore timer, which starts and stops per
    // recall job; plugin latency changes need a steady poll.
    struct LatencyPollTimer final : juce::Timer {
        explicit LatencyPollTimer(AudioEngine& ownerIn) : owner(ownerIn) {}
        void timerCallback() override {
            owner.pollPluginLatencyChanges();
            owner.refreshPlaybackSources();
            owner.pruneDetachedSends();
        }
        AudioEngine& owner;
    };
    LatencyPollTimer latencyPollTimer{*this};
    void pruneDetachedSends();
    // Tap and landing of channel to bus sends that were switched off, by
    // {channel, bus}. Under stateLock; a scene starts without any.
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::pair<pluginrack::Tap, pluginrack::Tap>>
        droppedBusSendTaps_;

    template <typename Strip, typename Effect, typename Processor>
    void setStripEffects(Strip* (AudioEngine::*find)(std::uint32_t), std::uint32_t stripId,
                         std::vector<Effect> Strip::*stored, std::vector<Processor> Strip::*running,
                         const std::vector<Effect>& effects);
    Channel* findChannel(std::uint32_t channelId);
    // Locked copy of a recording channel's player (null when it has none).
    std::shared_ptr<pluginrack::FilePlayer> findPlayer(std::uint32_t channelId) const;
    // The two halves of linking a recording, without the device job: each says
    // when a live input is left to reopen, so several changes share one job.
    juce::String linkPlaybackFile(std::uint32_t channelId, const juce::File& file,
                                  bool& reopenLiveInputs);
    bool unlinkPlayback(std::uint32_t channelId, bool restoreLiveInput);
    InsertSlot* findInsert(std::uint32_t channelId, std::uint32_t insertId);
    Output* findOutput(std::uint32_t outputId);
    InsertSlot* findOutputInsert(std::uint32_t outputId, std::uint32_t insertId);
    // Publishes a scene-persisted edit to the autosave poll (see
    // getStructureRevision). Each public mutator whose change a save would
    // write calls this exactly once, however many render plans it rebuilds.
    // The audio thread never calls it.
    void bumpStructureRevision() noexcept {
        structureRevision_.fetch_add(1, std::memory_order_relaxed);
    }
    // New fader-to-output send. stateLock must be held.
    void addRouteLocked(std::uint32_t channelId, std::uint32_t outputId, float gainDb,
                        const pluginrack::Tap& tap);
    // Device assignment with the startup guard and the stale-measurement reset
    // but no revision bump: the layout/mapping setters call it and bump once
    // for the whole logical edit, so it is not counted twice.
    juce::String reassignChannelInputDevice(std::uint32_t channelId,
                                            const juce::String& deviceName);

    // Tap plumbing: a channel keeps one ring per tap that a send or route
    // points at. Buses keep the same for tapped bus outs. Rings are allocated
    // on the message thread under stateLock; render only pushes and reads them.
    void ensureTapPoint(Channel& channel, const pluginrack::Tap& tap);
    // Allocate tap points for the swapped-in edges on the merged strips.
    // A commit can reuse a live strip whose routing changed, and the new
    // edge may read a tap the strip never allocated a point for
    // (prepareRestoreStrips only covered the rebuilt job strips). Requires
    // stateLock; runs after the edge swap, before render can use the graph.
    // Legacy id-only Item taps are skipped on purpose: they re-resolve to
    // the first surviving row with the id, and allocating that row's point
    // would silently retarget a tap whose ensured row is gone — those keep
    // the miss-to-post-fader fallback.
    void ensureRestoredEdgeTapsLocked();
    TapPoint* findTapPoint(Channel& channel, const pluginrack::Tap& tap);
    const TapPoint* findTapPoint(const Channel& channel, const pluginrack::Tap& tap) const;
    void ensureTapPoint(Output& bus, const pluginrack::Tap& tap);
    TapPoint* findTapPoint(Output& bus, const pluginrack::Tap& tap);
    const TapPoint* findTapPoint(const Output& bus, const pluginrack::Tap& tap) const;
    // Resolve a strip's chain into renderSteps/fallbackSteps, then refresh
    // cachedChainLatencySamples and every TapPoint's cached latency. Requires
    // stateLock; called from every setter that changes the chain, an effect
    // vector, the inserts, the EQ state or the sample rate (see the report for
    // the full list).
    void rebuildRenderPlan(Channel& channel, double sampleRate);
    void rebuildRenderPlan(Output& output, double sampleRate);
    // Every strip at once. The alignment between strips is worked out one time at
    // the end, not once per strip: audio waits while this runs.
    void rebuildAllRenderPlansLocked(double sampleRate);
    // The strip's own part of a rebuild, without that alignment.
    template <typename Strip>
    void rebuildStripPlan(Strip& strip, double sampleRate);
    // Retargets every patch tap that names a row this output/bus strip no
    // longer has: destination taps fall back to the pre-chain sum, source
    // taps to post-fader, so no patch names a dead row (the latency refresh
    // would otherwise mint an Item ring no step pushes). Requires stateLock;
    // the predicate decides "stranded".
    void retargetOutputRowTapsLocked(
        std::uint32_t outputId,
        const std::function<bool(const pluginrack::Tap&)>& stranded);
    // Recomputes the per-bus input target and per-output longest path from the
    // current routes and the cached strip plans. Message thread, stateLock.
    void refreshLatencyAlignmentLocked();
    // Sizes and re-prepares the staged restore strips for one format. Runs
    // before the publication lock; commitSceneRestore checks that the format
    // did not change and re-runs it rather than publishing a wrong graph.
    void prepareRestoreStrips(SceneRestoreJob& job, int frames, double rate,
                              const std::vector<std::unique_ptr<Route>>& jobRoutes,
                              const std::vector<std::unique_ptr<BusSend>>& jobBusSends);
    // F04: an in-process plugin can change its reported latency mid-session or
    // when a state is recalled. The listener only bumps a counter, so these
    // message-thread passes query the hosts and republish the plans.
    void pollPluginLatencyChanges();
    void republishPluginLatencies();
    // Resolve the side-chain source of one insert from its current settings.
    // Requires stateLock; returns nullptr when no strip carries the id.
    const juce::AudioBuffer<float>* resolveSideChainSource(const InsertSlot& insert,
                                                           bool& mono) const;
    // Re-resolve every insert's cached side-chain source. Requires stateLock;
    // called after any change that can invalidate a cached strip pointer.
    void refreshAllSideChainCachesLocked();
    // Peak and RMS for both sides in one read pass. Same numbers as two
    // getMagnitude() plus two getRMSLevel() calls over the same range.
    static StereoMeterSample measureStereoBlock(const juce::AudioBuffer<float>& buffer,
                                                int frames) noexcept;
    // Latency a strip's chain adds, and how much of it sits before a tap.
    // One rule table, shared with tapLatencySamples and getLatencyReport:
    // an insert reports its plugin latency; a denoiser named by the chain
    // always contributes its one-frame OLA delay, which follows its FFT size,
    // because render calls process() for chain items even when the effect is
    // bypassed and the processor delays even a bypassed signal; a limiter's
    // look-ahead counts only while the effect is not bypassed (its processor
    // skips the delay line then); the EQ contributes its delay line through
    // eqLatencySamples, gated by the strip's bypass flag, at its Eq chain row
    // or - without one - at the end of render's fallback pass. All at the
    // engine's current rate.
    // An effect with no chain row runs nothing, so it bills nothing;
    // tapLatencySamples falls back to the chain total when its item is not in
    // the chain.
    template <typename StripType>
    static int chainItemLatencySamples(const StripType& strip,
                                       const pluginrack::ChainItem& item,
                                       double sampleRate) {
        if (item.type == pluginrack::ChainItemType::Insert) {
            for (const auto& insert : strip.inserts) {
                if (insert->id == item.id)
                    return insert->latencySamples.load();
            }
            return 0;
        }
        if (item.type == pluginrack::ChainItemType::SpectralDenoiser) {
            for (const auto& effect : strip.spectralDenoiserEffects) {
                if (effect.id == item.id)
                    return pluginrack::spectralDenoiserLatencySamples(effect);
            }
            return 0;
        }
        if (item.type == pluginrack::ChainItemType::Saturation) {
            for (const auto& effect : strip.saturationEffects) {
                if (effect.id == item.id)
                    return effect.bypassed
                               ? 0
                               : pluginrack::saturationLatencySamples(effect, sampleRate);
            }
            return 0;
        }
        if (item.type == pluginrack::ChainItemType::Limiter) {
            for (const auto& effect : strip.limiterEffects) {
                if (effect.id == item.id)
                    return effect.bypassed
                               ? 0
                               : pluginrack::limiterLatencySamples(effect, sampleRate);
            }
            return 0;
        }
        if (item.type == pluginrack::ChainItemType::Multiband) {
            for (const auto& effect : strip.multibandEffects) {
                if (effect.id == item.id)
                    return effect.bypassed
                               ? 0
                               : pluginrack::multibandLatencySamples(effect, sampleRate);
            }
            return 0;
        }
        if (item.type == pluginrack::ChainItemType::Eq) {
            return pluginrack::eqLatencySamples(true, strip.eqBypassed.get(),
                                                strip.eqDelayMs, sampleRate);
        }
        return 0;
    }
    template <typename StripType>
    static int chainLatencySamples(const StripType& strip, double sampleRate) {
        // The chain is the only thing that runs a built-in, so it is also the
        // only thing that bills one: an effect with no row is silent and its
        // latency is not in the path.
        int total = 0;
        for (const auto& item : strip.chain)
            total += chainItemLatencySamples(strip, item, sampleRate);
        // The EQ is one engine, not an effect vector: a row runs it in place,
        // and without a row render's fallback pass runs it last. Either path
        // bills the same expression, so the total never depends on which one
        // the strip is on and stripEqLatencySamples can report it directly.
        const bool eqChained = std::any_of(
            strip.chain.begin(), strip.chain.end(), [](const pluginrack::ChainItem& item) {
                return item.type == pluginrack::ChainItemType::Eq;
            });
        if (!eqChained) {
            total += pluginrack::eqLatencySamples(true, strip.eqBypassed.get(),
                                                  strip.eqDelayMs, sampleRate);
        }
        return total;
    }
    // Plugin/bus alignment bills everything except the user's EQ delay, which
    // is an intentional timing offset (see cachedAlignmentLatencySamples).
    template <typename StripType>
    static int alignmentLatencySamples(const StripType& strip, double sampleRate) {
        return chainLatencySamples(strip, sampleRate)
             - pluginrack::eqLatencySamples(true, strip.eqBypassed.get(),
                                            strip.eqDelayMs, sampleRate);
    }
    // How much chain latency still sits downstream of a destination join that
    // fires after stepAfter renderSteps have completed (chain rows map 1:1 to
    // plan steps). The surviving rows' DSP bills in full, including an EQ
    // below the join: the feed traverses that EQ line, so the exit must pad
    // the direct copy to the same point or the two copies split. The user's
    // EQ delay never bills in the *alignment* figure (matching
    // alignmentLatencySamples), but downstream travel is physical travel and
    // bills everything the feed passes through. stepAfter = -1 is the
    // pre-chain sum and bills the whole alignment figure.
    template <typename StripType>
    static int destDownstreamSamples(const StripType& strip, int stepAfter,
                                     double sampleRate) {
        const int total = chainLatencySamples(strip, sampleRate);
        int through = 0;
        for (int i = 0; i < static_cast<int>(strip.chain.size()); ++i) {
            const auto& item = strip.chain[static_cast<std::size_t>(i)];
            if (i < stepAfter)
                through += chainItemLatencySamples(strip, item, sampleRate);
        }
        return total - through;
    }
    static int tapLatencySamples(const Channel& channel, const pluginrack::Tap& tap,
                                 double sampleRate);
    static int tapLatencySamples(const Output& bus, const pluginrack::Tap& tap,
                                 double sampleRate);
    // Inserts on other strips that key off a removed strip fall back to no
    // side chain instead of pointing at an id that no longer exists.
    // Requires stateLock; called from removeChannel, removeOutput, removeBus.
    void clearSideChainRefsLocked(pluginrack::SideChainSource source, std::uint32_t id);
    static float decibelsToGain(float gainDb);
    // A driver open that never returns must not hold the pass (and the scene
    // restore behind it) open forever. Covers the ~16 s USB enumeration with
    // margin; a timed-out endpoint is left to Reload All / auto-reload.
    static constexpr int kDeviceOpenTimeoutMs = 20000;
    // Shared with the thread doing one open. The probe wins beginInstall()
    // before its first destructive step; once it has, the supervisor cannot
    // cancel and must join it. The driver call itself is bounded inside the
    // probe (see runBoundedOpen), so a driver that never returns cannot make
    // the join unbounded. cancel() and beginInstall() are mutually exclusive,
    // so a cancelled probe never reaches a routing mutation.
    class DeviceOpenDeadline {
    public:
        bool cancel() { return gate_.cancel(); }

        // Wins the right to tear down, open and publish. From here on the
        // supervisor has to wait for the probe instead of cancelling it.
        bool beginInstall() { return gate_.beginInstall(); }

        void finish() { gate_.finish(); }
        void fail() { gate_.fail(); }
        // The probe's own bounded driver call gave up: report a timeout even
        // though the supervisor still joined it normally.
        void markTimedOut() { gate_.markTimedOut(); }
        bool timedOut() const { return gate_.timedOut(); }
        // Milliseconds left before the supervisor's absolute deadline. A probe
        // that won beginInstall() hands this to the helper running the driver
        // open, so it always returns before the supervisor stops waiting.
        int remainingMs() const {
            const auto elapsed = (juce::uint32) (juce::Time::getMillisecondCounter() - startedMs);
            if (elapsed >= (juce::uint32) kDeviceOpenTimeoutMs) return 0;
            return kDeviceOpenTimeoutMs - (int) elapsed;
        }

    private:
        pluginrack::DeviceOpenGate gate_;
        const juce::uint32 startedMs = juce::Time::getMillisecondCounter();
    };
    // Implementation of the public device setters without the "starting up"
    // check: the background opener calls these directly from its worker.
    juce::String setChannelInputDeviceImpl(
        std::uint32_t channelId, const juce::String& deviceName,
        bool forceReopen = false, double engineRate = 0.0,
        const std::shared_ptr<DeviceOpenDeadline>& deadline = {},
        bool requireCurrentInput = false);
    // engineRate lets the startup opener open every output against one
    // snapshot of the clock rate instead of racing the clock's own open.
    // forceReopen skips the already-open fast path: an explicit Reload or a
    // buffer-size change must probe the driver again even when the device and
    // format look unchanged.
    juce::String setOutputDeviceImpl(
        std::uint32_t outputId, const juce::String& deviceName, double engineRate,
        bool forceReopen = false,
        const std::shared_ptr<DeviceOpenDeadline>& deadline = {});
    void prepareToPlayImpl(int maxBlockFrames, bool openInputs);
    // One full open pass over every output and input; returns the errors
    // without publishing them, so the caller can retry with previous settings.
    juce::String openAllDevicesPass(const std::function<bool()>& shouldExit, bool forceInputs,
                                    bool allowClockReopenOnMessageThread);
    void openStripsDevicesNow(const std::function<bool()>& shouldExit, bool forceInputs,
                              bool allowClockReopenOnMessageThread);
    // Who is opening devices. The openers keep bare Channel and Output pointers
    // across driver calls, so nothing else may open a device or change the strips
    // meanwhile. Input picks are the exception: several may run side by side.
    enum class DeviceWork { job, outputChange, inputPick };
    // Returns false while other work is in the way.
    bool claimDevices(DeviceWork work);
    // Returns true when an input pass was asked for meanwhile. The devices are
    // then already claimed for it as a job, and the caller has to run that job.
    bool releaseDevices(DeviceWork work);
    // Holds the devices for a change that runs on the caller's thread.
    class DeviceClaim {
    public:
        DeviceClaim(AudioEngine& engine, DeviceWork work)
            : engine_(engine), work_(work), held_(engine.claimDevices(work)) {}
        ~DeviceClaim() {
            if (held_ && engine_.releaseDevices(work_))
                engine_.launchDeviceJob([&engine = engine_](const auto&) { engine.prepareInputs(); });
        }
        DeviceClaim(const DeviceClaim&) = delete;
        DeviceClaim& operator=(const DeviceClaim&) = delete;
        explicit operator bool() const { return held_; }

    private:
        AudioEngine& engine_;
        const DeviceWork work_;
        const bool held_;
    };
    using DeviceJob = std::function<void(const std::function<bool()>&)>;
    // Returns false, without running the job, while the devices are in use.
    bool startDeviceJob(DeviceJob job);
    // Runs a job for which the devices are already claimed.
    void launchDeviceJob(DeviceJob job);
    // Tracks which endpoints are mid-open so the UI can show them all.
    void beginDeviceOpen(const juce::String& label);
    void endDeviceOpen(const juce::String& label);
    void clearDeviceOpens();
    void applySettingsValues(const DeviceSettings& settings);
    void stopDeviceOpenThread();
    // Drops separate captures on the clock device before the clock reopens:
    // ASIO is single-client, and an input holding the endpoint blocks the clock.
    void releaseDeviceInputsForClock(const juce::String& deviceName);
    // Audio-thread silence feed: pushes a fade-to-silence block to every
    // published output. Never allocates and never takes stateLock, so it also
    // works on the render-miss path when the message thread holds the lock.
    void pushSilenceToOutputs(int frames);
    void pushSilenceToOutputsLocked(int frames);
    // Audio thread: copies one capture window out of the duplex device buffers
    // into a channel, applying its physical-channel mapping. Same rules as
    // InputCapture::pull (mono maps one channel, the rest stay silent).
    void pullDuplexInput(Channel& channel, int frames) const;
    // Audio-thread telemetry: one record per clock callback. Never allocates
    // or blocks, so it can be called on every exit path of render().
    void recordRenderTelemetry(int frames, std::uint32_t renderNanos, std::uint16_t flags,
                               std::int32_t outputFill) const;
    // Rebuilds the lock-free playback snapshot. Requires stateLock.
    void publishRenderOutputsLocked();
    // Drops captures no channel references anymore. Their device is closed by
    // destroying the returned captures, so the caller must do that after
    // releasing stateLock: InputCapture::close() waits on the message thread,
    // and the message thread can be waiting for stateLock at the same moment.
    // Requires stateLock.
    void pruneUnusedCaptures(std::vector<std::shared_ptr<InputCapture>>& retired);
    // Scene-restore stream carry-over (see commitSceneRestore): moves the
    // playbacks/captures the new scene still names at the same open format
    // into the fresh strips instead of closing and reopening them. Requires
    // stateLock and runs on the message thread; it never touches a JUCE
    // device object — only ownership moves, and closes still happen outside
    // the lock. Fills oldPlaybacks with the streams that really retired.
    // Returns the new strip id that inherited the clock, or 0 when the clock
    // did not survive.
    std::uint32_t carryOverSceneDevicesLocked(
        std::vector<std::unique_ptr<Output>>& oldOutputs,
        const std::vector<std::unique_ptr<Channel>>& oldChannels,
        std::vector<OutputPlayback*>& oldPlaybacks);
    void cancelLatencyMeasurementImpl();
    // Clock failover: promote the next live output in the same rate class, or
    // keep rendering on a free-running internal clock when none qualifies.
    // Called from the message-thread availability watchdog; never silent.
    void handleClockLoss();
    // The clock output was removed or set to None: hands the clock over, or
    // leaves the session without one when no other output is open.
    void giveUpClock();
    // Requires stateLock.
    void stopDuplexInputLocked();
    void startInternalClock(int sampleRate);
    void stopInternalClock();
    // Records and persists what one endpoint cost and negotiated. Worker
    // thread; serialized by deviceCacheLock_. A failure to write is logged,
    // never fatal: the cache is advisory.
    void recordDeviceCapabilities(const juce::String& endpoint, bool input,
                                  int inputChannels, int outputChannels,
                                  double sampleRate, int bufferSize, int probeMs,
                                  const juce::String& mode);
    // Persists deviceCache_ to disk and clears deviceCacheDirty_. Requires
    // deviceCacheLock_ to be held by the caller.
    void flushDeviceCacheLocked();
    // Removes an endpoint's cached record after its cached hint failed an open.
    void forgetDeviceCapabilities(const juce::String& endpoint);
    // Fresh cache entry only; a stale one is ignored and the live probe runs.
    std::optional<pluginrack::EndpointCapabilities> cachedCapabilities(
        const juce::String& endpoint) const;
    // Advisory backend type name for openWithPreferredType(). Skips deviceCache_
    // when modeCacheBypass_ is set so explicit reloads re-probe live order.
    juce::String lookupBackendHint(const juce::String& endpoint, bool wantInput) const;
    // Pushes the current health thresholds into every open stream tracker.
    void applyHealthThresholdsToStreams();

    struct SharedInputCapture {
        std::shared_ptr<InputCapture> capture;
        // Physical input count the device was opened with; >= a later request
        // means the capture can be reused even when the device itself offers
        // fewer inputs (missing ones stay silent and are reported).
        int requestedChannels = 0;
        // Buffer size the capture was opened with. Drivers may clamp to the
        // nearest supported size, so reuse compares requests, not actuals.
        int requestedBufferSize = 0;
        // Render block the ring was sized for; growing past it needs a reopen.
        int renderBlockFrames = 0;
    };

    std::vector<std::unique_ptr<Channel>> channels;
    std::vector<std::unique_ptr<Output>> outputs;
    std::vector<std::unique_ptr<Bus>> buses;
    std::vector<std::unique_ptr<Route>> routes;
    std::vector<std::unique_ptr<BusSend>> busSends;
    std::vector<std::unique_ptr<BusRoute>> busRoutes;
    std::vector<std::unique_ptr<BusBusSend>> busBusSends;
    // Message-thread-only cache for captureWarningSnapshot(), keyed by the
    // structural revision, lock-free clip latches and resolved default output.
    mutable pluginrack::WarningSnapshot warningCache_;
    mutable juce::String warningCacheDefaultOutput_;
    mutable std::uint64_t warningCacheRevision_ = 0;
    mutable std::uint64_t warningCacheClipHash_ = 0;
    static constexpr double kWarningCacheMs = 2000.0;
    mutable double warningCacheMs_ = 0.0;
    mutable bool warningCacheValid_ = false;
    // Topological bus build order (indices into buses). Rebuilt with the
    // latency plan; render walks it so a bus-bus feed lands before the
    // destination bus runs its chain.
    std::vector<std::size_t> busProcessOrder;
    std::map<juce::String, SharedInputCapture> inputCaptures_;
    pluginrack::MeterBank meters;
    mutable juce::CriticalSection stateLock;
    std::uint32_t nextChannelId = 1;
    // Outputs and buses share this counter so an id names exactly one strip;
    // findOutput() relies on that when it searches both lists.
    std::uint32_t nextOutputId = 1;
    std::uint32_t nextInsertId = 1;
    double currentSampleRate = 48000.0;
    // Published with currentSampleRate so getCurrentSampleRate() can be read
    // from a UI timer without contending for stateLock.
    std::atomic<double> atomicSampleRate_{48000.0};
    // Bumped by bumpStructureRevision() on every scene-persisted edit; read
    // lock-free by MainComponent::pollSceneChanges to skip the scene
    // serialisation when nothing changed.
    std::atomic<std::uint64_t> structureRevision_{0};
    int currentBufferSize = 256;
    // Read by background device-opener workers while applySettingsValues writes
    // it on the message thread, so it is atomic.
    std::atomic<int> requestedInputBufferSize_{0};
    int requestedOutputBufferSize_ = 0;
    int maxBlockFrames_ = 256;
    // Scratch for reading a tap at a compensation delay. 2 x maxBlockFrames,
    // allocated in prepareToPlayImpl.
    juce::AudioBuffer<float> tapScratch;
    // Sum of soloed channels for Listen solo. 2 x maxBlockFrames, allocated
    // in prepareToPlayImpl.
    juce::AudioBuffer<float> monitorScratch;
    std::atomic<bool> listenSolo_{false};
    std::atomic<bool> listenAfterFader_{false};
    // Guards the tap compensation maths; toggled from Settings.
    // Written by the Settings switch and by a scene load (which may run
    // outside stateLock), read by render under it, so it is atomic.
    std::atomic<bool> latencyCompensation_{true};
    std::atomic<int> latencyCompensationRequiredSamples_{0};
    std::atomic<bool> latencyCompensationIncomplete_{false};
    // Ceiling the audio thread may render at. Lowered before a device reopen
    // and raised only after every plugin has been re-prepared, so a callback
    // that lands mid-reprepare can never hand a plugin more frames than it
    // allocated for. Guarded by stateLock.
    int renderBlockFrames_ = 256;
    // Live recorder: audio thread pushes through pushRecordTap, the recorder's
    // own writer thread drains. Format/folder are message-thread state.
    pluginrack::MultiTrackRecorder recorder_;
    // Serialises start and stop: the device worker can end a take too.
    juce::CriticalSection recordControlLock_;
    // listRecordedTakes() is polled by views; rescan at most every 2 s.
    struct TakeList {
        juce::String folder;
        juce::Array<juce::File> takes;
        int ended = 0; // takesEnded_ when the read began
    };
    std::atomic<int> takesEnded_{0}; // the device worker ends takes too
    mutable int takeScanEnded_ = 0;
    mutable DiskScan<TakeList> takeScan_;
    mutable juce::String takeScanFolder_;
    mutable juce::uint32 takeScanTime_ = 0;
    // Starts every recording channel on one render block; beginBlock() runs at
    // the top of each render pass. Members are the Channel::player objects.
    pluginrack::PlaybackGroup playbackGroup_;
    // Channel id and file of each link a Play button made. Session only.
    std::vector<std::pair<std::uint32_t, juce::String>> playLinks_;
    pluginrack::RecordFormat recordFormat_;
    juce::String recordFolder_;
    std::atomic<bool> recordInterrupted_{false};
    std::atomic<std::uint64_t> renderMisses_{0};
    // Stage timings of the latest render sample, ns, plus the steady-clock
    // millisecond when it was taken. The audio thread writes the five values
    // and stageSampleMs_ from one sample and stores the peak total last, so the
    // peak marks a complete snapshot; consumeRenderStageDiagnostics resets it.
    std::atomic<std::uint64_t> stagePeakTotalNs_{0};
    std::atomic<std::uint64_t> stageSampleMs_{0};
    std::atomic<std::uint64_t> stageInputNs_{0};
    std::atomic<std::uint64_t> stageChildNs_{0};
    std::atomic<std::uint64_t> stageDspNs_{0};
    std::atomic<std::uint64_t> stageMixNs_{0};
    std::atomic<std::uint64_t> stageOtherNs_{0};
    // Written by the clock callback only, read by the UI. Mutable so the
    // const report getters can summarise it without a lock.
    mutable pluginrack::AudioTelemetry renderTelemetry_;

    // Guided buffer search state. Message thread only.
    pluginrack::LatencyProfile latencyProfile_;
    std::uint32_t latencyProfileLastMs_ = 0;
    std::uint64_t latencyProfileLastEvents_ = 0;
    // Devices are reopening, or did so a moment ago.
    bool latencyProfileSettling_ = false;
    std::uint32_t latencyProfileReopenedMs_ = 0;
    std::size_t latencyProfileErrors_ = 0; // strips without their device so far
    // The sizes to go back to.
    int latencyProfileInputBuffer_ = 0;
    int latencyProfileOutputBuffer_ = 0;
    // Tells the search what was heard since the last look and does what it asks.
    void advanceLatencyProfile(int events, double elapsedMs);
    void restoreLatencyProfileBuffers();
    // Lock-free playback snapshot for the render-miss silence path. Slots are
    // published under stateLock and a replaced playback stays allocated in
    // retiredOutputs_ until reclaimRetiredOutputs() proves the audio thread
    // cannot hold its pointer, so the audio thread can load a pointer and push
    // to it without racing an output swap. Closed playbacks ignore the push.
    static constexpr std::size_t kMaxRenderOutputs = 64;
    std::array<std::atomic<OutputPlayback*>, kMaxRenderOutputs> renderOutputs_{};
    // Each retired stream records the render epoch and clock time it left the
    // snapshot. reclaimRetiredOutputs() frees it once it is closed, two blocks
    // have rendered (so no render-miss call can still hold its pointer) and a
    // few seconds have passed (so a caller still holding it to close() is done).
    struct RetiredOutput {
        std::shared_ptr<OutputPlayback> playback;
        std::uint64_t epoch = 0;
        std::uint32_t retiredAtMs = 0;
    };
    std::vector<RetiredOutput> retiredOutputs_;
    // Requires stateLock. Returns the raw pointer the caller closes afterwards.
    OutputPlayback* retireOutputLocked(std::shared_ptr<OutputPlayback> playback);
    // Message thread; takes stateLock briefly and destroys outside it.
    void reclaimRetiredOutputs();
    // Incremented once per rendered block; channels sharing an InputCapture
    // use it to read one window per block instead of consuming it per channel.
    std::uint64_t renderEpoch_ = 0;
    std::uint32_t clockOutputId = 0;
    // Output that owned the clock at the last device open. The reload pins it
    // to the first output in the strip list; the reclaim tick returns the clock
    // to this id, so a cosmetic reorder alone never moves the clock.
    std::uint32_t preferredClockOutputId = 0;
    // Serialises the fallback clock's start and stop across the message thread
    // and device workers. stopTimer() waits for a render that needs stateLock,
    // so callers must never hold stateLock across this lock or stopTimer().
    juce::CriticalSection internalClockLock_;
    std::unique_ptr<InternalClock> internalClock_;
    // Read by the UI to describe the fallback without touching the timer
    // object, which is created and stopped on opener/message threads.
    std::atomic<bool> internalClockActive_{false};
    bool clockFailoverActive_ = false;
    // Auto-reclaim watch state. Message thread only: the device job excludes
    // the tick that calls maybeReclaimClock(), so no lock is needed for these.
    pluginrack::ReclaimGate reclaimGate_;
    mutable juce::CriticalSection deviceCacheLock_;
    pluginrack::DeviceCache deviceCache_;
    int deviceCacheBatchDepth_ = 0;
    bool deviceCacheDirty_ = false;

    // Background device opener (startup path). Kept last so its lifetime ends
    // before the strips it reports on.
    std::unique_ptr<DeviceOpenThread> deviceOpenThread_;
    // Guards the claims below, the thread above and inputsReopenPending_. The
    // flags are atomics only so that the busy checks need no lock.
    juce::CriticalSection deviceClaimLock_;
    // Cleared in the destructor so a prepare callback posted from the device
    // worker cannot run against a destroyed engine.
    std::shared_ptr<std::atomic<bool>> prepareAliveToken_ =
        std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> openingDevices_{false};
    // Changes that run on the caller's thread (the device menus) instead of the
    // device worker. The startup-only size/prepare branches read
    // openingDevices_ directly.
    std::atomic<bool> changingDevice_{false};
    std::atomic<int> inputPicks_{0};
    // A mapping edit arrived while the devices were in use. That work may have
    // read the old channel state, so the inputs get one more pass when it ends.
    bool inputsReopenPending_ = false;
    bool devicesShutDown_ = false; // the engine is going away: no new claims
    std::atomic<int> deviceOpenProgress_{0};
    std::atomic<int> deviceOpenTotal_{0};
    std::atomic<bool> deviceOpenFinished_{false};
    juce::CriticalSection deviceOpenErrorsLock_;
    juce::String deviceOpenErrors_;
    // Endpoints mid-open. Each open runs on its own thread with its own COM
    // apartment, so several are in flight at once; this lock guards the small
    // label list the UI renders. The start time drives the elapsed readout.
    struct ActiveDeviceOpen {
        juce::String label;
        juce::uint32 startedMs = 0;
    };
    mutable juce::CriticalSection deviceOpenActiveLock_;
    std::vector<ActiveDeviceOpen> deviceOpenActive_;
    // Last pass's per-endpoint outcome, shown in Settings.
    mutable juce::CriticalSection deviceOpenResultsLock_;
    std::vector<DeviceOpenResult> lastDeviceOpenResults_;

    // v5 graduation: a fresh session starts with the two bounded low-latency
    // switches on. Both self-correct (a starvation grows the read delay / the
    // FIFO target and a long calm period gives it back), which is what makes
    // them safe to default on. Exclusive mode and the minimal clock FIFO stay
    // opt-in because they cannot heal themselves.
    std::atomic<bool> latencyTuningOptIn_{true};
    std::atomic<bool> lowLatencyInput_{true};
    std::atomic<bool> preferExclusive_{false};
    // Set by a user-initiated Apply/Reload so that pass re-probes the device
    // mode instead of trusting the cached answer; cleared when the pass ends.
    std::atomic<bool> modeCacheBypass_{false};
    std::atomic<bool> wasapiProbeCapEnabled_{false};
    std::atomic<int> wasapiProbeCapChannels_{8};
    std::atomic<bool> lowLatencyOutputs_{true};
    std::atomic<bool> minimalClockFifo_{false};
    std::atomic<bool> fullDuplexInput_{false};
    // Same-device duplex: the clock callback carries the captures too. The name
    // is guarded by stateLock; the pointers are only touched on the audio
    // thread inside that callback.
    std::atomic<bool> duplexActive_{false};
    juce::String duplexDeviceName_;
    const float* const* duplexInputBuffers_ = nullptr;
    int duplexInputBufferCount_ = 0;
    // Device-free render tests only (see setTestInputFeed). Written on the
    // message thread before render() runs; read by render() under stateLock.
    TestInputFeed testInputFeed_;
    std::atomic<bool> autoReloadDevices_{false};
    std::atomic<bool> slicedRender_{false};
    std::atomic<bool> loudnessMeterEnabled_{false};
    std::atomic<bool> nonFiniteScrub_{false};
    std::atomic<bool> healthReload_{false};
    std::atomic<bool> childProcessDsp_{false};
    std::atomic<bool> stagedRecall_{false};
    std::atomic<double> healthYellowUnderrunsPerMinute_{1.0};
    std::atomic<double> healthRedUnderrunsPerMinute_{10.0};
    std::atomic<double> healthPinnedToEdgeMs_{5000.0};
    std::atomic<int> rackThumbnailFps_{15};
    juce::CriticalSection watchedDevicesLock_;
    std::vector<pluginrack::WatchedDevice> watchedDevices_;
    std::map<juce::String, pluginrack::AutoReload> autoReloads_; // message thread

    // Round-trip latency measurement state.
    std::atomic<bool> latencyMeasureActive_{false};
    std::atomic<bool> latencyMeasureEmitted_{false};
    std::atomic<bool> latencyMeasuredValid_{false};
    std::atomic<int> latencyMeasuredSamples_{0};
    std::atomic<double> latencyMeasuredRate_{0.0};
    std::atomic<std::uint32_t> latencyMeasureStartMs_{0};
    std::atomic<bool> latencyMeasureFailed_{false};
    // Which capture listens for the return. Written by startLatencyMeasurement
    // under stateLock and read by render(), which also holds it.
    juce::String latencyListenDevice_;

    void resetLatencyMeasurementLocked();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(AudioEngine)
};
