#pragma once

#include <JuceHeader.h>

#include <pluginrack/AudioTelemetry.h>
#include <pluginrack/CaptureCursor.h>
#include <pluginrack/ClockFailover.h>
#include <pluginrack/DelayTargetController.h>
#include <pluginrack/DeviceTypePolicy.h>
#include <pluginrack/InputDelayPlan.h>
#include <pluginrack/OutputBufferPolicy.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

namespace DeviceEnumeration {
juce::StringArray inputs();
juce::StringArray outputs();
// ASIO driver names only. Empty when this build has no ASIO support or no
// driver is installed, which is exactly what "Force ASIO" needs to know.
juce::StringArray asioDevices();
// Last resolved Windows default render endpoint name seen by enumeration or a
// default-output open; empty until known. Reads the cache only (no scan).
juce::String defaultOutputNameCached();
// Returns the highest-precedence backend type name from policyOrder that
// reported deviceName during the last enumeration pass, or empty if not cached
// or none match (does not force a scan).
juce::String preferredTypeFor(bool wantInput,
                              const juce::String& deviceName,
                              const std::vector<std::string_view>& policyOrder);
// Rescans on a background thread; returns at once. Startup calls it so the scan
// is done by the time the plugins are loaded and the devices open.
void refreshInBackground();
}

// Every AudioDeviceManager adds itself to one unguarded JUCE list (of MIDI
// device listeners) and removes itself when it is destroyed. JUCE expects the
// message thread; streams come and go on workers, and two at once corrupted the
// heap. As the first base this is held while the manager joins or leaves.
class DeviceManagerListLock {
protected:
    DeviceManagerListLock() { mutex().lock(); }
    ~DeviceManagerListLock() { mutex().unlock(); }
    static std::mutex& mutex() {
        static std::mutex m;
        return m;
    }
};

// JUCE's manager creates and scans every backend twice before it opens anything,
// which costs about a second per stream once an ASIO driver is installed. A
// stream uses one backend, so this one starts empty and the opener registers
// only the type it picked.
class StreamDeviceManager final : private DeviceManagerListLock, public juce::AudioDeviceManager {
public:
    StreamDeviceManager() { mutex().unlock(); }
    ~StreamDeviceManager() override {
        closeAudioDevice(); // may be slow, so not under the lock
        mutex().lock();
    }
    void createAudioDeviceTypes(juce::OwnedArray<juce::AudioIODeviceType>&) override {}
};

// Closing an AudioDeviceManager deletes the underlying WASAPI device. That
// device is also an AsyncUpdater: the driver's own thread can ask the message
// thread to reopen it at any moment, and doing both at once frees memory the
// message thread is still inside. Streams therefore tear down on the message
// thread even when a device worker started the close.
namespace DeviceThreading {
// Runs fn on the message thread and waits for it. On the message thread, with
// no message loop running, or while that thread is joining a device worker
// (see setMessageThreadJoining), fn runs in place instead.
void runOnMessageThreadAndWait(const std::function<void()>& fn);

// Runs the calls above that are still queued. The message thread must call this
// while it blocks on a device helper: it is not pumping messages then, and the
// helper it waits for may be waiting for it. No-op on any other thread.
void serviceMessageThreadCalls();

// Set by the message thread immediately before it blocks waiting for a device
// worker to exit. Those workers then close in place rather than queue work
// onto a thread that is not pumping messages, which would deadlock.
void setMessageThreadJoining(bool joining);
}

// Windows shared-mode default formats this process rewrote are recorded per
// endpoint and written back here. Idempotent and never throws; a no-op on
// other platforms. Called from the stream destructors so a normal teardown
// restores the machine-wide setting the format rewrite changed.
namespace DeviceStream {
void restoreOriginalEndpointFormats() noexcept;
}

// Pure sizing rules the stream opens share with their unit tests. Message
// thread and tests only; the audio thread never calls these.

// Shared verdict both applyBufferSize bodies reach after asking the driver
// to restart at the new size: the driver must report exactly the requested
// size. Anything else (including a driver that silently keeps the running
// size, so actual == the old current) must take the caller's full-open
// path, which negotiates properly and reports a real refusal.
inline bool bufferRestartNeedsFullOpen(int newSize, int actual) {
    return actual != newSize;
}

// How much rendered audio an output keeps in front of its device while another
// stream drives the engine: the larger of the two blocks, so that a whole one is
// always there, and spare device blocks for a callback that comes late. At the
// worst moment a quarter block still has to be left over.
inline int outputQueueFrames(int deviceBlock, int renderBlock, int blocks) {
    if (blocks <= 0) return 0;
    if (renderBlock <= 0) renderBlock = deviceBlock;
    const int depth = juce::jmax(deviceBlock, renderBlock) + deviceBlock * (blocks - 1);
    const int needed = deviceBlock + juce::jmax(1, deviceBlock / 4);
    return depth + juce::jmax(0, needed - pluginrack::worstLevel(depth, renderBlock, deviceBlock));
}

inline int outputRingCapacity(int deviceBlock, int renderBlockReserve, int blocks) {
    return 4 * juce::jmax(deviceBlock, renderBlockReserve)
           + deviceBlock * juce::jmax(0, blocks - 1);
}

// Ring depth for InputCapture::open. blockFrames covers the larger of the
// device and render blocks; the probe reserve only sizes the ring and must
// never reach the read delay, which stays tied to the real render block.
inline int inputRingBlockFrames(int deviceBufferSize, int renderBlockFrames) {
    return juce::jmax(deviceBufferSize,
                      renderBlockFrames > 0 ? renderBlockFrames : deviceBufferSize);
}

inline int inputRingCapacity(int blockFrames, int capacityReserveFrames) {
    const int capacityUnit = juce::jmax(blockFrames, capacityReserveFrames);
    return juce::jmax(capacityUnit * 4, juce::jmin(capacityUnit * 8, 65536));
}

// Test seam for both applyBufferSize bodies (message thread only; unset in
// production). `current` is the size the driver runs now, `afterRestart`
// what it reports after the restart request, so the call site is testable
// without hardware: a stub that keeps the old size must take the refusal
// path, one that reports the new size the success path. `onRestart` runs
// while the stub pretends to drive the restart, so tests can coordinate a
// render against the blocked call.
struct TestDriverStub {
    int current = 0;
    int afterRestart = 0;
    std::function<void()> onRestart;
};

class InputCapture : public juce::AudioIODeviceCallback {
public:
    InputCapture();
    ~InputCapture() override;

    // numChannelsNeeded = highest selected physical input index + 1 across the
    // logical channels using this device. At least 2 inputs are requested so
    // stereo passthrough keeps working. Inputs the device does not provide
    // stay silent and are reported by getInputError().
    juce::String open(const juce::String& preferredDeviceName,
                      double engineSampleRate,
                      int numChannelsNeeded,
                      juce::String& errorOut,
                      int requestedBufferSize = 0,
                      int renderBlockFrames = 0,
                      // Read delay in render blocks: 2 absorbs callback phase
                      // jitter, 1 is the low-latency choice.
                      int readDelayBlocks = 2,
                      // Try exclusive mode before the shared modes.
                      bool preferExclusive = false,
                      // Extra ring history for a render block the clock may
                      // still be negotiating. Sizes the ring only: it must not
                      // reach the read delay, which stays tied to the real
                      // render block or it turns straight into input latency.
                      int capacityReserveFrames = 0,
                      // Advisory backend type name to probe first (policy-gated).
                      const juce::String& preferredBackendHint = {});
    void close();

    double getSampleRate() const { return sampleRate.load(std::memory_order_relaxed); }
    // Device type the last successful open() selected (e.g. "Windows Audio
    // (Low Latency Mode)"). Diagnostics only; empty while closed.
    juce::String getActiveDeviceType() const
    {
        const juce::SpinLock::ScopedLockType lock(textLock);
        return activeDeviceType_;
    }

    // The clock has negotiated its buffer: settle the read delay on the real
    // render block instead of the placeholder the open may have used. Skipped
    // once a starvation has taught this device that it needs more.
    void applyRenderBlockFrames(int blockFrames);

    // In-place buffer change without a reopen: restarts the driver on the
    // same endpoint at newSize and returns an error when the driver refuses.
    // Shrink-only: the ring was sized for the running buffer, so a larger
    // size falls back to the caller's full open. Runs the driver call on the
    // message thread; never hold stateLock across it.
    juce::String applyBufferSize(int newSize);
    // stateLock only (the render thread is excluded there): re-settle the
    // read delay on a device buffer applyBufferSize just changed. Skips the
    // cursor move once a starvation has taught this device it needs more,
    // the same rule applyRenderBlockFrames follows.
    void resettleForBufferSize(int renderBlockFrames);
    // stateLock only (the render thread is excluded there): nothing pulled
    // while the clock output was stopped or replaced. Read again from the
    // newest samples instead of counting the unread history as an overrun.
    void restartReadCursor() {
        readCursor.restart(totalWritten.load(std::memory_order_acquire));
    }
    // Test seam, message thread only: stub the driver side of applyBufferSize
    // (see TestDriverStub). Unset in production.
    void setTestDriverStub(std::optional<TestDriverStub> stub) { testDriverStub_ = stub; }
    // Test seam: a running capture without a device. The test plays the driver
    // and calls audioDeviceIOCallbackWithContext().
    void openForTest(double rate, int inputs, int deviceBlock, int renderBlockFrames,
                     int readDelayBlocks, bool pausesInSilence = false);

    // Total inputs the device itself provides; may exceed the channels the
    // opener requested. Atomic because the opener writes it on its worker
    // thread while the views read it.
    int availableInputCount() const { return availableInputCount_.load(std::memory_order_relaxed); }
    juce::String getInputError() const
    {
        {
            const juce::SpinLock::ScopedLockType lock(textLock);
            if (inputError.isNotEmpty()) return inputError;
        }
        if (inputUnavailable_.load(std::memory_order_relaxed))
            return "An input became unavailable.";
        return {};
    }

    int getLatencySamples() const { return latencySamples.load(std::memory_order_relaxed); }
    int getDeviceBufferSize() const { return deviceBufferSize.load(std::memory_order_relaxed); }
    std::uint64_t getInputOverruns() const { return inputOverruns.load(std::memory_order_relaxed); }
    std::uint64_t getInputUnderruns() const { return inputUnderruns.load(std::memory_order_relaxed); }
    std::uint64_t getInputDroppedFrames() const { return inputDroppedFrames.load(std::memory_order_relaxed); }
    int getReadDelaySamples() const { return readDelaySamples.load(std::memory_order_relaxed); }
    // Green/yellow/red from the rolling underrun + fill window. The audio
    // thread classifies once per block and publishes the enum atomically, so
    // the UI never races the tracker.
    pluginrack::StreamHealth healthState() const {
        return publishedHealth_.load(std::memory_order_relaxed);
    }
    // Message thread: adopt the thresholds a scene carries. Resets the window
    // so a classification made under the old thresholds cannot linger.
    void setHealthThresholds(const pluginrack::StreamHealthThresholds& thresholds) {
        health_.configure(60000.0, thresholds);
        publishedHealth_.store(pluginrack::StreamHealth::Green,
                               std::memory_order_relaxed);
    }
    // Round-trip measurement: the render thread starts the hunt on every
    // capture at the moment the impulse is placed on the clock output, so the
    // capture clock is snapshot before the impulse can come back. The result
    // is measured in captured samples, not in render blocks.
    void beginLatencyMeasurement() {
        latencyMeasureStartSample.store(totalWritten.load(std::memory_order_acquire),
                                        std::memory_order_relaxed);
        latencyImpulseDetected.store(false, std::memory_order_relaxed);
        latencyMeasureActive.store(true, std::memory_order_relaxed);
    }
    void endLatencyMeasurement() {
        latencyMeasureActive.store(false, std::memory_order_relaxed);
        latencyImpulseDetected.store(false, std::memory_order_relaxed);
    }
    bool isLatencyImpulseDetected() const { return latencyImpulseDetected.load(std::memory_order_relaxed); }
    // Captured samples between the impulse leaving the render callback and
    // the captured copy of it; 0 until the impulse is seen.
    std::uint64_t getLatencyRoundTripSamples() const {
        const auto start = latencyMeasureStartSample.load(std::memory_order_relaxed);
        const auto hit = latencyImpulseInputSample.load(std::memory_order_relaxed);
        return hit > start ? hit - start : 0;
    }

    // Copies physicalChannels (1 entry = mono, 2 = stereo) into dest channels
    // 0/1 in order. dest must already be sized by the caller — no resizing
    // here (audio thread). A missing physical input leaves its dest channel
    // silent and returns false. `epoch` identifies one render pass: channels
    // sharing this capture get the same window instead of consuming it twice.
    bool pull(juce::AudioBuffer<float>& dest, int frames,
              const std::vector<int>& physicalChannels, std::uint64_t epoch);
    void audioDeviceIOCallbackWithContext (const float* const* inputChannelData, int numInputChannels, float* const* outputChannelData, int numOutputChannels, int numSamples, const juce::AudioIODeviceCallbackContext& context) override;
    void audioDeviceAboutToStart(juce::AudioIODevice* device) override;
    void audioDeviceStopped() override;

private:
    // Sizes the ring for the opened device and settles the read delay.
    void prepareRing(int renderBlockFrames, int readDelayBlocks, int capacityReserveFrames);

    StreamDeviceManager manager;
    // A stream that never opened has nothing to close, and closing waits for
    // the message thread.
    bool everOpened_ = false;
    // Test stub for the driver side of applyBufferSize (see setTestDriverStub).
    std::optional<TestDriverStub> testDriverStub_;
    juce::AudioBuffer<float> storage;
    int capacity = 0;
    // Producer state (input device callback only).
    int writePos = 0;
    // Published total; readers use it as the ring's high-water mark without
    // ever taking a lock, so a capture callback can never block or be dropped.
    std::atomic<std::uint64_t> totalWritten{0};
    // Reader state (render/audio thread only).
    pluginrack::CaptureReadCursor readCursor;
    // Last sample every device input played in the current render pass and in the
    // one before it. Fades start there, however the strips map the inputs.
    std::vector<float> blockEnd_;
    std::vector<float> previousBlockEnd_;
    // Declick: remember the epoch whose window was short and the next full
    // epoch that should ramp in. Epoch-scoped so every channel sharing this
    // capture receives the same fade.
    std::uint64_t lastUnderrunEpoch_ = 0;
    std::uint64_t fadeInEpoch_ = 0;
    std::atomic<int> readDelaySamples{0};
    std::atomic<int> initialReadDelay_{0};
    // Owns the read-delay target: grows on a real starvation and gives the
    // latency back only after a long calm period. Reader-thread only.
    pluginrack::DelayTargetController delayTarget_;
    // Where the delay comes from: one place that knows the device buffer and
    // the final render block, so every load settles on the same value.
    pluginrack::InputDelayPlan delayPlan_;
    // Frames played since the open. The first half second is the device
    // starting up, not a sign of a sick stream or of a margin that is too
    // small; honouring it made loads inconsistent. Reader-thread only.
    std::int64_t playedFrames_ = 0;
    // A loopback capture: nothing arrives while no app plays, which is no fault
    // of the device and no reason for a longer delay.
    bool pausesInSilence_ = false;
    std::int64_t gapFrames_ = -1; // length of the running gap, -1 when there is none
    std::atomic<double> sampleRate{0.0};
    // Open/close run on device workers while the UI reads these.
    mutable juce::SpinLock textLock;
    juce::String inputError;
    juce::String activeDeviceType_;
    int inputChannelCount_ = 0;
    std::atomic<int> availableInputCount_{0};
    std::atomic<bool> inputUnavailable_{false};
    // Written on the driver-restart thread, read by the render clock.
    std::atomic<int> deviceInputLatency{0};
    std::atomic<int> deviceBufferSize{0};
    // Read-delay width open() was asked for (1 = low latency, 2 =
    // conservative). Reused when resettleForBufferSize rebuilds the plan.
    int readDelayBlocks_ = 2;
    std::atomic<int> latencySamples{0};
    std::atomic<std::uint64_t> inputOverruns{0};
    std::atomic<std::uint64_t> inputUnderruns{0};
    std::atomic<std::uint64_t> inputDroppedFrames{0};
    pluginrack::StreamHealthTracker health_;
    std::atomic<pluginrack::StreamHealth> publishedHealth_{pluginrack::StreamHealth::Green};
    // Round-trip latency measurement support.
    std::atomic<bool> latencyMeasureActive{false};
    std::atomic<bool> latencyImpulseDetected{false};
    // Capture-clock position at the moment the impulse was emitted.
    std::atomic<std::uint64_t> latencyMeasureStartSample{0};
    std::atomic<std::uint64_t> latencyImpulseInputSample{0};
};

class OutputPlayback : public juce::AudioIODeviceCallback {
public:
    OutputPlayback();
    ~OutputPlayback() override;

    juce::String open(const juce::String& preferredDeviceName,
                      double engineSampleRate,
                      juce::String& errorOut,
                      int requestedBufferSize = 0,
                      // Rendered audio to keep ahead of the device, in device
                      // buffers (see outputQueueFrames). Only used while another
                      // stream drives the engine: the clock output renders
                      // straight into its device buffer.
                      int queueBlocks = 4,
                      // Try exclusive mode before the shared modes.
                      bool preferExclusive = false,
                      // Largest render block to make room for. The clock may
                      // still be negotiating; setRenderBlockFrames() then says
                      // what it really renders.
                      int renderBlockReserve = 0,
                      // The clock is the only stream allowed to prefer ASIO or
                      // exclusive WASAPI; captures and extra outputs must stay
                      // on types other applications can share.
                      pluginrack::StreamRole role = pluginrack::StreamRole::Output,
                      // > 0 opens the endpoint for capture as well, so one
                      // driver client serves the clock and its inputs. The
                      // callback then hands them to the render without an
                      // input ring.
                      int duplexInputChannels = 0,
                      // Advisory backend type name to probe first (policy-gated).
                      const juce::String& preferredBackendHint = {});
    void close();
    // True once close() has finished its last access to this object. A stream
    // that was never opened reads false until close() runs, so a retire-then-
    // close caller can never see it freed underneath it.
    bool isFullyClosed() const { return fullyClosed_.load(std::memory_order_acquire); }

    double getSampleRate() const { return sampleRate.load(std::memory_order_relaxed); }
    int getBufferSize() const { return bufferSize.load(std::memory_order_relaxed); }
    // Whether this stream is what an open with this request would get. A device
    // may run another size than it was asked for, and asking again changes nothing.
    bool suitsBufferRequest(int requested) const {
        if (needsReopen()) return false;
        // Auto keeps a stream it opened itself (requestedBufferSize_ 0, even at
        // JACK's fixed 16) or one already in range; a manual 16 is reopened.
        if (requested == 0)
            return pluginrack::isAutoBufferSize(getBufferSize())
                   || requestedBufferSize_.load(std::memory_order_relaxed) == 0;
        return requested == getBufferSize()
               || requested == requestedBufferSize_.load(std::memory_order_relaxed);
    }
    // The way devices are opened was changed, or a reload was asked for: this
    // stream may not be kept although it still runs. Any thread.
    void markForReopen() { needsReopen_.store(true, std::memory_order_relaxed); }
    bool needsReopen() const { return needsReopen_.load(std::memory_order_relaxed); }
    int getFillFrames() const { return fillFrames.load(std::memory_order_relaxed); }
    // The queue depth this stream holds, 0 while it drives the engine itself.
    int getTargetFillFrames() const {
        return renderActive.load(std::memory_order_relaxed)
                   ? 0
                   : outputQueueFrames(bufferSize.load(std::memory_order_relaxed),
                                       renderBlock_.load(std::memory_order_relaxed),
                                       queueBlocks_.load(std::memory_order_relaxed));
    }
    // The engine's render block belongs to the clock and can change while this
    // stream runs. Any thread.
    void setRenderBlockFrames(int frames) {
        renderBlock_.store(juce::jmax(1, frames), std::memory_order_relaxed);
    }
    // Device type the last successful open() selected (e.g. "Windows Audio
    // (Low Latency Mode)"). Diagnostics only; empty while closed.
    juce::String getActiveDeviceType() const
    {
        const juce::SpinLock::ScopedLockType lock(textLock);
        return activeDeviceType_;
    }

    // Liveness for the engine's clock watchdog. The device callback stamps the
    // time it last ran, so a stream whose driver stopped calling back (device
    // unplugged, disabled in the OS, or the system default switched) is
    // detectable without waiting for a name-based enumeration.
    std::uint64_t getLastCallbackMs() const {
        return lastCallbackMs.load(std::memory_order_relaxed);
    }
    // Callbacks actually delivered since open(). A freshly opened stream is
    // not yet live even though open() seeds the heartbeat, so the reclaim path
    // waits for the first real callback before promoting it.
    std::uint64_t getCallbackCount() const {
        return callbackCount.load(std::memory_order_relaxed);
    }
    bool isCallbackStalled(std::uint64_t nowMs, std::uint64_t graceMs) const {
        return pluginrack::callbackStalled(getLastCallbackMs(), nowMs, graceMs);
    }
    // JUCE reports a driver that stopped (unplugged, disabled, or closed by
    // the OS) here, which is the fastest signal that the clock is gone.
    bool isDeviceStopped() const {
        return deviceStopped_.load(std::memory_order_relaxed);
    }

    int getLatencySamples() const { return latencySamples.load(std::memory_order_relaxed); }
    std::uint64_t getOutputUnderruns() const { return outputUnderruns.load(std::memory_order_relaxed); }
    std::uint64_t getOutputDroppedFrames() const { return outputDroppedFrames.load(std::memory_order_relaxed); }
    std::uint64_t getOutputLowWatermarks() const { return outputLowWatermarks.load(std::memory_order_relaxed); }
    pluginrack::StreamHealth healthState() const {
        return publishedHealth_.load(std::memory_order_relaxed);
    }
    void setHealthThresholds(const pluginrack::StreamHealthThresholds& thresholds) {
        health_.configure(60000.0, thresholds);
        publishedHealth_.store(pluginrack::StreamHealth::Green,
                               std::memory_order_relaxed);
    }

    // Install before open() adds the device callback: the audio thread reads
    // the hook without a lock, so it is never reassigned on a live stream.
    // setRenderActive() is the atomic hand-off used after that.
    void setRenderHook(std::function<void(int)> hook) { renderHook = std::move(hook); }
    void setRenderActive(bool active) { renderActive = active; }
    // Duplex only: called at the top of each callback with the captured input
    // channels, before the render hook runs. Valid only during the call.
    void setDuplexInputHook(std::function<void(const float* const*, int)> hook) {
        duplexInputHook = std::move(hook);
    }
    int getDuplexInputChannels() const { return duplexInputChannels_.load(std::memory_order_relaxed); }
    int getDuplexInputLatencySamples() const { return deviceInputLatency_.load(std::memory_order_relaxed); }
    // In-place buffer change without a reopen: restarts the driver on the
    // same endpoint at newSize and returns an error when the driver refuses.
    // Shrink-only: the ring was sized for the running buffer, so a larger
    // size falls back to the caller's full open. Runs the driver call on the
    // message thread; never hold stateLock across it.
    juce::String applyBufferSize(int newSize);
    // Test seam, message thread only: stub the driver side of applyBufferSize
    // (see TestDriverStub). Unset in production.
    void setTestDriverStub(std::optional<TestDriverStub> stub) { testDriverStub_ = stub; }
    // Test seam, message thread only: seed the open-state getters without a
    // device so the engine's in-place buffer path can be driven in tests.
    void setTestOpenState(double rate, int buffer, int channels, int firstChannel = 0,
                          int requestedBuffer = 0) {
        sampleRate.store(rate, std::memory_order_relaxed);
        bufferSize.store(buffer, std::memory_order_relaxed);
        requestedBufferSize_.store(requestedBuffer, std::memory_order_relaxed);
        currentNumOutputChannels.store(channels, std::memory_order_relaxed);
        pairOffset_ = juce::jmax(0, firstChannel);
        fullyClosed_.store(false, std::memory_order_relaxed);
    }
    // Test seam: a running stream without a device. The test plays the driver
    // and calls audioDeviceIOCallbackWithContext().
    void openForTest(double rate, int deviceBlock, int renderBlock, int queueBlocks);
    // Device channel pair this stream plays on, as a zero-based even offset:
    // 0 = device channels 1/2, 2 = 3/4. Installed before open() starts the
    // device callback (same rule as the render hook): the audio thread only
    // reads it, never writes it.
    void setFirstChannel(int firstChannel);
    int getFirstChannel() const { return pairOffset_; }

    // Hands over one rendered block: straight to the device while this stream's
    // own callback is rendering, into the queue otherwise.
    void push(const juce::AudioBuffer<float>& src, int frames) { writeBlock(&src, frames); }
    // Stands in for a block the engine could not render: the audio fades into
    // silence and the next real block fades back in. The queue keeps its depth,
    // so a stall is one clean dropout and not a starved device as well.
    void pushSilence(int frames) { writeBlock(nullptr, frames); }

    int getNumDeviceOutputChannels() const
    {
        return currentNumOutputChannels.load(std::memory_order_relaxed);
    }

    void audioDeviceIOCallbackWithContext (const float* const* inputChannelData, int numInputChannels, float* const* outputChannelData, int numOutputChannels, int numSamples, const juce::AudioIODeviceCallbackContext& context) override;
    void audioDeviceAboutToStart(juce::AudioIODevice* device) override;
    void audioDeviceStopped() override;

private:
    StreamDeviceManager manager;
    // A stream that never opened has nothing to close, and closing waits for
    // the message thread.
    bool everOpened_ = false;
    // Test stub for the driver side of applyBufferSize (see setTestDriverStub).
    std::optional<TestDriverStub> testDriverStub_;
    // The last samples handed over, for the fade in and out of missed blocks.
    struct BlockTail {
        float last[2] = {0.0f, 0.0f};
        bool silent = false;
    };
    // nullptr stands for a block that was not rendered.
    void writeBlock(const juce::AudioBuffer<float>* block, int frames);
    static void copyBlock(const juce::AudioBuffer<float>* block, int frames, float* const* dest,
                          int size, int start, BlockTail& tail);
    void prepareRing(int renderBlockReserve, int queueBlocks);
    int playQueue(float* const* pair, int numSamples, bool& jumped);
    void updateHealth(bool dropout, bool low);

    // Guards the ring against close() racing a push from the clock device's
    // render thread. A push only tries the lock and drops its block when
    // contended; the audio thread never blocks.
    juce::SpinLock ringLock_;
    juce::AudioBuffer<float> storage;
    int capacity = 0;
    std::atomic<std::uint64_t> totalWritten_{0};
    BlockTail ringTail_;
    std::atomic<int> bufferSize{256};
    std::atomic<int> requestedBufferSize_{0};
    std::atomic<bool> needsReopen_{false};
    std::atomic<int> renderBlock_{0};
    std::atomic<int> queueBlocks_{4};
    std::atomic<double> sampleRate{0.0};
    // Open/close run on device workers while the UI reads these.
    mutable juce::SpinLock textLock;
    juce::String activeDeviceType_;
    // Written on the driver-restart thread, read by the render clock.
    std::atomic<int> deviceOutputLatency{0};
    std::atomic<int> latencySamples{0};
    std::atomic<int> fillFrames{0};
    // Set while close() is retiring this stream: its callback may still run
    // until the device thread stops, but it must not read or count a queue the
    // engine no longer feeds.
    std::atomic<bool> closing_{false};
    std::atomic<bool> fullyClosed_{false};
    // Watchdog liveness (see getLastCallbackMs / isDeviceStopped). Both are
    // written only by the device callback and close(); read by the message
    // thread's clock watchdog.
    std::atomic<std::uint64_t> lastCallbackMs{0};
    std::atomic<std::uint64_t> callbackCount{0};
    std::atomic<bool> deviceStopped_{false};
    std::atomic<std::uint64_t> outputUnderruns{0};
    std::atomic<std::uint64_t> outputDroppedFrames{0};
    std::atomic<std::uint64_t> outputLowWatermarks{0};
    pluginrack::StreamHealthTracker health_;
    std::atomic<pluginrack::StreamHealth> publishedHealth_{pluginrack::StreamHealth::Green};
    // Everything down to renderHook belongs to the device callback thread.
    pluginrack::CaptureReadCursor readCursor_;
    std::uint64_t readEpoch_ = 0;
    // The queue holds audio from before a restart or from before this stream was
    // the clock. Set by the callback, or while no callback runs.
    bool queueStale_ = false;
    bool lowWatermarkActive = false;
    // Where the last block came from and how it ended: anything that does not
    // follow on from it is joined with a short fade.
    enum class Source { nothing, render, queue };
    Source playing_ = Source::nothing;
    float lastPlayed_[2] = {0.0f, 0.0f};
    // The device block being rendered into while the render hook runs.
    float* directPair_[2] = {nullptr, nullptr};
    int directFrames_ = 0;
    int directWritten_ = 0;
    BlockTail directTail_;
    std::function<void(int)> renderHook;
    // Off until the engine makes this stream the clock. Every stream carries
    // the same immutable hook, so a promoted output only flips this atomic.
    std::atomic<bool> renderActive{false};
    // Duplex mode: capture and playback share one driver client, so the input
    // arrives in the same callback that produces the output. The hook hands the
    // input pointers to the engine.
    std::atomic<bool> duplex_{false};
    std::atomic<int> duplexInputChannels_{0};
    std::atomic<int> deviceInputLatency_{0};
    std::function<void(const float* const*, int)> duplexInputHook;
    // The device callback writes this every block; the engine's scene carry
    // reads it from the message thread.
    std::atomic<int> currentNumOutputChannels{0};
    // Requested pair offset (see setFirstChannel). The write paths remap
    // through effectivePairOffset(), so a device that opened narrower than
    // the requested pair falls back to 1/2 instead of going silent.
    int pairOffset_ = 0;
    // First device channel the pair plays on, or 0 when the open device is
    // narrower than the requested pair.
    int effectivePairOffset(int numChannels) const {
        return (pairOffset_ > 0 && pairOffset_ + 1 < numChannels) ? pairOffset_ : 0;
    }
};
