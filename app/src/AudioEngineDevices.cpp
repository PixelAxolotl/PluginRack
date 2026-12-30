// Device open, clock failover and the device-facing getters and setters. The
// bodies moved out of AudioEngine.cpp unchanged.

#include "AudioEngineInternal.h"

#include "AppPaths.h"
#include "CrashContext.h"
#include "DeviceBackend.h"
#include "DeviceNames.h"
#include "Theme.h"
#include "WasapiLoopbackCapture.h"

#include <pluginrack/AsioDeviceMatch.h>
#include <pluginrack/AudioDeviceProbe.h>
#include <pluginrack/ChainOrder.h>
#include <pluginrack/ClockFailover.h>
#include <pluginrack/DeviceTypePolicy.h>
#include <pluginrack/DspMath.h>
#include <pluginrack/InputBufferPolicy.h>
#include <pluginrack/InputFollowPolicy.h>
#include <pluginrack/LatencyTuningPolicy.h>
#include <pluginrack/OutputBufferPolicy.h>
#include <pluginrack/RenderSlicer.h>
#include <pluginrack/SampleScrub.h>
#include <pluginrack/SceneLimits.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>

#if JUCE_WINDOWS
 #include <objbase.h>
 // COM's headers drag in windows.h, whose min/max macros break
 // std::numeric_limits<int>::max() and juce::jmax below.
 #ifdef max
  #undef max
 #endif
 #ifdef min
  #undef min
 #endif
#endif

// The probe reserve is shared with the scene unit; a using-declaration keeps
// the statements that read it spelled the way they always were.
using audioengine_detail::kProbeRenderBlockFrames;

namespace {

#if JUCE_WINDOWS
constexpr bool kWindowsDeviceModes = true;
#else
constexpr bool kWindowsDeviceModes = false;
#endif

// A single-client ASIO driver (M-Audio M-Track) refuses a second client for a
// moment after the previous stream is closed, reporting the bare "No such
// device" from loadDriver(). The clock gets one short retry; a driver that
// still refuses is reopened on the message thread, which is the same recovery
// as pressing Force ASIO by hand.
constexpr int kClockOpenAttempts = 2;
constexpr int kClockRetryDelayMs = 150;
// Prefix of the error shown for an assigned device that is not enumerated.
const juce::String kNoSuchDevice = "No such device: ";

// A clock callback that has not run for this long is treated as dead. Large
// driver buffers still call back far more often than this; the grace only has
// to absorb a busy machine or a sleep/resume hiccup.
constexpr std::uint64_t kClockStallGraceMs = 2000;
// Auto-reclaim: the first output is the preferred clock. Reopening a returned
// endpoint is rate-limited so a dead device is not hammered every UI tick, and
// bounded so an endpoint that cannot open at the session rate stops trying.
constexpr std::uint32_t kReclaimRetryMs = 5000;
constexpr int kReclaimMaxAttempts = 3;

// A driver open that never returns cannot be interrupted from the outside.
// Run it on a helper thread and stop waiting at the deadline. The helper owns
// everything it is opening (passed in through the callable), so this thread
// never touches an object it may still be mutating. A helper left behind only
// owns the stream it is opening: the probe thread itself returns, and no
// routing is published from here after a timeout.
bool runBoundedOpen(int timeoutMs, std::function<void()> work,
                    std::shared_ptr<std::atomic<bool>>* doneOut = nullptr) {
    if (!work) return true;

    auto done = std::make_shared<std::atomic<bool>>(false);
    auto finished = std::make_shared<juce::WaitableEvent>(true);
    std::thread helper([work = std::move(work), done, finished]() mutable {
       #if JUCE_WINDOWS
        // The probe thread initialized COM for itself; a helper thread needs
        // its own apartment before the Wasapi types run.
        const auto comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
       #endif
        work();
        done->store(true, std::memory_order_release);
        finished->signal();
       #if JUCE_WINDOWS
        if (SUCCEEDED(comResult)) CoUninitialize();
       #endif
    });

    const auto start = juce::Time::getMillisecondCounter();
    // A probe with no budget left still hands its work to a helper: the helper
    // may own the last reference to a stream, and destroying that here would run
    // close() on this thread.
    const auto budget = static_cast<juce::uint32>(juce::jmax(1, timeoutMs));
    while (!done->load(std::memory_order_acquire)) {
        const auto elapsed = static_cast<juce::uint32>(
            juce::Time::getMillisecondCounter() - start);
        if (elapsed >= budget)
            break;
        const auto remaining = budget - elapsed;
        if (remaining == 0)
            break;
        // On the message thread the helper's stream teardown needs this thread.
        DeviceThreading::serviceMessageThreadCalls();
        finished->wait(static_cast<int>(juce::jmin<juce::uint32>(10, remaining)));
    }
    if (!done->load(std::memory_order_acquire)) {
        if (doneOut != nullptr) *doneOut = done;
        helper.detach();
        return false;
    }
    helper.join();
    return true;
}

// A stream's close() waits on the message thread. A probe thread the supervisor
// joins must never run one, so the last references to retired streams are
// dropped on a helper that only releases them and never publishes routing.
template <typename... Ts>
void releaseOffProbeThread(Ts&&... values) {
    auto held = std::make_tuple(std::forward<Ts>(values)...);
    std::thread([held = std::move(held)] {}).detach();
}

// Same, but wait for the bounded open to stop touching the object first: the
// helper owns a copy until it returns, and dropping the last reference while it
// is still inside open() would be a use-after-free.
template <typename... Ts>
void releaseOffProbeThreadAfter(const std::shared_ptr<std::atomic<bool>>& done, Ts&&... values) {
    auto held = std::make_tuple(std::forward<Ts>(values)...);
    std::thread([done, held = std::move(held)] {
        while (done != nullptr && !done->load(std::memory_order_acquire))
            juce::Thread::sleep(10);
    }).detach();
}

} // namespace

juce::String AudioEngine::reassignChannelInputDevice(std::uint32_t channelId,
                                                     const juce::String& deviceName) {
    const DeviceClaim claim(*this, DeviceWork::inputPick);
    if (!claim) return "Audio devices are still starting up. Try again in a moment.";
    const auto error = setChannelInputDeviceImpl(channelId, deviceName);
    // The previous figure described the previous capture chain.
    if (error.isEmpty()) resetLatencyMeasurement();
    return error;
}

juce::String AudioEngine::setChannelInputDevice(std::uint32_t channelId, const juce::String& deviceName) {
    const auto error = reassignChannelInputDevice(channelId, deviceName);
    // Picking a device (or "None") ends a recorded-track source; no-op otherwise.
    if (error.isEmpty() && isSilentDeviceName(deviceName)) {
        // "None" also forgets the microphone a recording strip would return to.
        const juce::ScopedLock lock(stateLock);
        if (auto* channel = findChannel(channelId)) channel->sourceDeviceId.clear();
    }
    if (error.isEmpty()) clearChannelPlayback(channelId);
    if (error.isEmpty()) bumpStructureRevision();
    return error;
}

void AudioEngine::assignChannelInputDevice(std::uint32_t channelId, const juce::String& deviceName) {
    // State only: the capture is opened by the worker pass the caller queues.
    const juce::ScopedLock lock(stateLock);
    auto* channel = findChannel(channelId);
    if (channel == nullptr) return;
    channel->inputDeviceName = deviceName;
    channel->sourceDeviceId = deviceName.toStdString();
    channel->inputError.clear();
    channel->duplexInput = false;
    channel->duplexInputChannels = 0;
}

juce::String AudioEngine::setChannelInputDeviceImpl(std::uint32_t channelId, const juce::String& deviceName,
                                                     bool forceReopen, double engineRate,
                                                     const std::shared_ptr<DeviceOpenDeadline>& deadline,
                                                     bool requireCurrentInput) {
    const auto timedOut = "Timed out after " + juce::String(kDeviceOpenTimeoutMs / 1000)
                        + " s opening \"" + deviceName + "\".";
    auto* channel = findChannel(channelId);
    if (channel == nullptr) {
        if (deadline) deadline->finish();
        return "The channel no longer exists.";
    }

    if (isSilentDeviceName(deviceName)) {
        // Closing a capture waits on the message thread, so destroy it after
        // stateLock is released. Declared first so the lock destructs first.
        std::vector<std::shared_ptr<InputCapture>> retiredCaptures;
        {
            const juce::ScopedLock sl(stateLock);
            if (deadline && !deadline->beginInstall()) return timedOut;
            channel->input.reset();
            channel->duplexInput = false;
            channel->duplexInputChannels = 0;
            channel->inputDeviceName = silentDeviceName();
            // A recording strip keeps the device it will return to.
            if (channel->sourceKind != pluginrack::SourceKind::Recording)
                channel->sourceDeviceId.clear();
            channel->inputError.clear();
            pruneUnusedCaptures(retiredCaptures);
            if (deadline) deadline->finish();
        }
        if (!retiredCaptures.empty()) releaseOffProbeThread(std::move(retiredCaptures));
        return {};
    }

    {
        // The clock's duplex callback already owns this endpoint for capture.
        std::vector<std::shared_ptr<InputCapture>> retiredCaptures;
        bool duplexCommitted = false;
        {
            // Opening a second client on it is exactly what ASIO refuses, so the
            // channel is fed from that callback instead of a capture ring.
            const juce::ScopedLock sl(stateLock);
            if (duplexActive_.load(std::memory_order_acquire) && deviceName == duplexDeviceName_) {
                // Win the commit under the lock so a cancelled probe never mutates
                // routing after the supervisor has given up.
                if (deadline && !deadline->beginInstall()) return timedOut;
                int available = 0;
                for (const auto& o : outputs) {
                    if (o->id == clockOutputId && o->output != nullptr) {
                        available = o->output->getDuplexInputChannels();
                    }
                }
                const bool staleCurrentInput = requireCurrentInput
                    && (channel->sourceKind == pluginrack::SourceKind::Recording
                        || channel->inputDeviceName != deviceName);
                for (auto& c : channels) {
                    if (c->inputDeviceName != deviceName) continue;
                    c->input.reset();
                    c->duplexInput = true;
                    c->duplexInputChannels = available;
                }
                if (!staleCurrentInput) {
                    channel->inputDeviceName = deviceName;
                    channel->sourceDeviceId = deviceName.toStdString();
                    channel->inputError.clear();
                }
                pruneUnusedCaptures(retiredCaptures);
                if (deadline) deadline->finish();
                duplexCommitted = true;
            }
        }
        if (duplexCommitted) {
            if (!retiredCaptures.empty()) releaseOffProbeThread(std::move(retiredCaptures));
            return {};
        }
    }

    // The shared capture for this device must cover the highest physical index
    // used by any channel on it, including this channel's new mapping.
    int needed = 2;
    {
        const juce::ScopedLock sl(stateLock);
        for (const auto& c : channels) {
            if (c.get() == channel || c->inputDeviceName == deviceName) {
                for (const int index : c->inputChannels) {
                    needed = juce::jmax(needed, index + 1);
                }
            }
        }
    }

    int renderBlockFrames = 0;
    int capacityReserveFrames = 0;
    {
        const juce::ScopedLock sl(stateLock);
        // The read delay must follow the real render block; only the ring
        // reserves room for a block the clock may still be negotiating.
        renderBlockFrames = currentBufferSize;
        capacityReserveFrames = juce::jmax(currentBufferSize, kProbeRenderBlockFrames);
    }

    // A shared capture of one app dies with that app and nothing marks it
    // dead, so picking the app again would reuse the stale stream. App taps are
    // cheap to open, so they are always reopened rather than reused.
    const bool appTap = !wasapiloopback::appExeFromName(deviceName.toStdString()).empty();

    std::shared_ptr<InputCapture> reuse;
    if (!forceReopen && !appTap) {
        const juce::ScopedLock sl(stateLock);
        const auto it = inputCaptures_.find(deviceName);
        // Compare against the ring the capture was actually sized for, not the
        // render block: the clock has not negotiated when inputs start, so an
        // exact block comparison rejects every capture on the next pass and
        // reopens a device this process already holds open.
        if (it != inputCaptures_.end() && it->second.requestedChannels >= needed
            && it->second.requestedBufferSize == requestedInputBufferSize_.load()
            && it->second.renderBlockFrames >= capacityReserveFrames) {
            reuse = it->second.capture;
        }
    }

    if (reuse != nullptr) {
        std::vector<std::shared_ptr<InputCapture>> retiredCaptures;
        {
            // One device stays open for every logical channel mapped into it.
            const juce::ScopedLock sl(stateLock);
            if (requireCurrentInput
                && (channel->sourceKind == pluginrack::SourceKind::Recording
                    || channel->inputDeviceName != deviceName)) {
                if (deadline) deadline->finish();
                return {};
            }
            // Gate immediately before the routing mutation, under the lock.
            if (deadline && !deadline->beginInstall()) return timedOut;
            channel->input = reuse;
            channel->inputDeviceName = deviceName;
            channel->sourceDeviceId = deviceName.toStdString();
            channel->duplexInput = false;
            channel->duplexInputChannels = 0;
            // The capture may have been opened for a wider mapping on this device
            // (or refused inputs it does not have). Report the error for this
            // strip's own mapping, so narrowing it back clears the message.
            const int availableInputs = juce::jmax(1, reuse->availableInputCount());
            juce::StringArray missing;
            for (int index : channel->inputChannels) {
                if (index >= availableInputs) missing.add(juce::String(index + 1));
            }
            channel->inputError = missing.isEmpty()
                ? juce::String()
                : "Missing input" + (missing.size() > 1 ? juce::String("s ") : juce::String(" "))
                      + missing.joinIntoString(", ");
            pruneUnusedCaptures(retiredCaptures);
            // The commit has landed; mark installation complete so the supervisor
            // stops waiting even if capture teardown below stalls.
            if (deadline) deadline->finish();
        }
        if (!retiredCaptures.empty()) releaseOffProbeThread(std::move(retiredCaptures));
        return {};
    }

    // P6: only the buffer changed on the same endpoint and rate. Reconfigure
    // the live capture instead of the full open below; a refusal falls
    // through to that open. Runs even under forceReopen: a buffer Apply is
    // exactly this case.
    bool installWon = false;
    std::shared_ptr<InputCapture> bufferOnly;
    int fastRequested = 0;
    int fastSettledBlock = 0;
    {
        const juce::ScopedLock sl(stateLock);
        fastRequested = requestedInputBufferSize_.load();
        fastSettledBlock = maxBlockFrames_;
        const auto it = inputCaptures_.find(deviceName);
        if (it != inputCaptures_.end() && it->second.capture != nullptr
            && it->second.requestedChannels >= needed
            && fastRequested > 0
            && it->second.capture->getSampleRate() > 0.0
            && it->second.capture->getSampleRate() == (engineRate > 0.0 ? engineRate : currentSampleRate)
            && it->second.capture->getDeviceBufferSize() > 0
            && it->second.capture->getDeviceBufferSize() != fastRequested) {
            // Win the install before the destructive restart. From here the
            // supervisor joins instead of cancelling.
            if (deadline && !deadline->beginInstall()) return timedOut;
            installWon = true;
            bufferOnly = it->second.capture;
        }
    }
    if (bufferOnly != nullptr) {
        // Off stateLock: the restart hops to the message thread, which may
        // itself be waiting for it. Shared ownership keeps the capture alive
        // while its channels keep reading it.
        const auto inPlaceErr = bufferOnly->applyBufferSize(fastRequested);
        if (inPlaceErr.isEmpty()) {
            auto modeName = audioengine_detail::deviceModeName(bufferOnly->getActiveDeviceType());
            const int availInputs = bufferOnly->availableInputCount();
            const double rate = bufferOnly->getSampleRate();
            const int buf = bufferOnly->getDeviceBufferSize();
            {
                const juce::ScopedLock sl(stateLock);
                // Another thread may have replaced the map entry while the
                // restart ran; only touch what is still ours. The render
                // thread is excluded here, so the delay plan can re-settle
                // on the new device size.
                const auto it = inputCaptures_.find(deviceName);
                if (it != inputCaptures_.end() && it->second.capture == bufferOnly) {
                    it->second.requestedBufferSize = fastRequested;
                    for (auto& c : channels) {
                        if (c->input == bufferOnly)
                            c->inputError = bufferOnly->getInputError();
                    }
                    bufferOnly->resettleForBufferSize(fastSettledBlock);
                }
            }
            recordDeviceCapabilities(deviceName, true, availInputs, 0, rate, buf,
                                     0, modeName);
            if (deadline) deadline->finish();
            return {};
        }
        // Not this case after all: drop the extra reference before the full
        // open below so pruneUnusedCaptures sees the last owner.
        bufferOnly.reset();
    }

    // No usable capture yet (or it is too narrow): open one sized for all
    // channels on this device.
    //
    // The capture being replaced has to be closed first: a driver hands an
    // endpoint out once, so opening the replacement while the old stream still
    // runs fails and leaves the user with an error next to working audio. The
    // cost is one device-open of silence on an explicit reload.
    std::shared_ptr<InputCapture> previousCapture;
    {
        const juce::ScopedLock sl(stateLock);
        const auto it = inputCaptures_.find(deviceName);
        if (it != inputCaptures_.end()) previousCapture = it->second.capture;
        // Win the install under stateLock, immediately before the first
        // destructive step. A cancelled probe fails here and leaves the
        // live capture untouched; from here the supervisor joins instead
        // of cancelling. The close itself runs on the bounded helper below,
        // so the join never waits on the message thread. The in-place
        // buffer path above may already hold the gate.
        if (deadline && !installWon && !deadline->beginInstall()) return timedOut;
        if (previousCapture != nullptr) {
            inputCaptures_.erase(deviceName);
            for (auto& c : channels) {
                if (c->input == previousCapture) c->input.reset();
            }
        }
    }

    auto capture = std::make_shared<InputCapture>();
    juce::String err;
    // Same-device input usually follows the same hardware clock, so the
    // optional one-block delay is a reasonable starting point. The capture
    // promotes itself to a safer delay after a real starvation.
    const auto clockDevice = getClockOutputDeviceName();
    const bool inputOnClockDevice = fullDuplexInput_.load(std::memory_order_relaxed)
                                    && clockDevice.isNotEmpty() && clockDevice == deviceName;
    const bool useLowLatencyInput = lowLatencyInput_.load(std::memory_order_relaxed)
                                    || inputOnClockDevice;
    // Do not create an exclusive input client for an endpoint already used by
    // the clock output. Two independent exclusive clients cannot share the
    // endpoint; shared WASAPI is the stable fallback for same-device capture.
    const bool inputPreferExclusive = preferExclusive_.load(std::memory_order_relaxed)
                                   && !(clockDevice.isNotEmpty() && clockDevice == deviceName);
    const double requestedRate = engineRate > 0.0 ? engineRate : currentSampleRate;
    // Auto (0) follows the render block instead of handing the driver a "you
    // decide": the driver picks a different shared-mode period between launches
    // (480 one time, 600 the next) and the read delay moved with it.
    const auto cachedCap = cachedCapabilities(deviceName);
    int bufferRequest =
        pluginrack::inputBufferRequest(requestedInputBufferSize_.load(), renderBlockFrames);
    // Cache-first hint: with the size on Auto, reuse the buffer this endpoint
    // negotiated last time. A refused size is retried once without the hint
    // and the entry is forgotten, so a stale entry can never wedge a device.
    if (requestedInputBufferSize_.load() == 0) {
        if (cachedCap.has_value()) {
            const int cached =
                pluginrack::reusableRememberedBufferSize(cachedCap->negotiatedBuffer);
            if (cached > 0) bufferRequest = cached;
        }
    }
    // The driver call cannot be interrupted, so it runs on a helper thread
    // bounded by the supervisor's deadline. The helper also closes the replaced
    // capture: close() waits on the message thread, and the probe's join must
    // stay bounded even when that wait does not return. The helper owns
    // everything it touches; a hung driver leaves that helper behind, but this
    // probe thread still returns and can never publish routing afterwards.
    struct InputOpenResult {
        juce::String error;
        int probeMs = 0;
        bool droppedCachedBuffer = false; // the cached size was refused
    };
    auto openResult = std::make_shared<InputOpenResult>();
    const auto openName = isSystemDefaultName(deviceName) ? juce::String() : deviceName;
    const auto backendHint = lookupBackendHint(openName, /*wantInput*/ true);
    const bool autoBuffer = requestedInputBufferSize_.load() == 0;
    const int openBudget = deadline ? deadline->remainingMs() : kDeviceOpenTimeoutMs;
    std::shared_ptr<std::atomic<bool>> openDone;
    const bool openFinished = runBoundedOpen(
        openBudget,
        [capture, previousCapture = std::move(previousCapture), openResult, openName, backendHint,
         requestedRate, needed, bufferRequest, renderBlockFrames, useLowLatencyInput,
         inputPreferExclusive, capacityReserveFrames, autoBuffer]() mutable {
            // Release the endpoint before opening it again: a single-client
            // driver refuses the second open while the old stream runs.
            if (previousCapture != nullptr) {
                previousCapture->close();
                // Drop the last reference here, on the helper: closing from
                // the probe thread would wait on the message thread.
                previousCapture.reset();
            }
            const auto openStartMs = juce::Time::getMillisecondCounterHiRes();
            juce::String err;
            auto openErr = capture->open(openName, requestedRate, needed, err, bufferRequest,
                                         renderBlockFrames, useLowLatencyInput ? 1 : 2,
                                         inputPreferExclusive, capacityReserveFrames, backendHint);
            if (openErr.isNotEmpty() && autoBuffer && bufferRequest > 0) {
                // This device will not follow the engine's period. Its own
                // default is still valid, just less predictable; better than
                // a silent strip.
                err.clear();
                openResult->droppedCachedBuffer = true;
                openErr = capture->open(openName, requestedRate, needed, err, 0,
                                        renderBlockFrames, useLowLatencyInput ? 1 : 2,
                                        inputPreferExclusive, capacityReserveFrames, backendHint);
            }
            openResult->error = openErr;
            openResult->probeMs = static_cast<int>(std::lround(
                juce::Time::getMillisecondCounterHiRes() - openStartMs));
        },
        &openDone);
    if (!openFinished) {
        // The helper owns the capture; release this reference only after it
        // stops touching it, and on a helper thread (a failed open may have a
        // stream to close).
        releaseOffProbeThreadAfter(openDone, std::move(capture));
    }
    if (!openFinished && deadline) deadline->markTimedOut();
    const juce::String openErr = openFinished ? openResult->error : timedOut;
    const int probeMs = openFinished ? openResult->probeMs : 0;
    // The cached size was refused: forget the record so a bad entry cannot
    // keep steering later launches (a successful open records a fresh one).
    if (openFinished && openResult->droppedCachedBuffer) forgetDeviceCapabilities(deviceName);
    juce::Logger::writeToLog("device: open endpoint=\"" + deviceName
        + "\" role=input cached=" + juce::String(cachedCap.has_value() ? 1 : 0)
        + " probe_ms=" + juce::String(probeMs)
        + " err=" + (openErr.isEmpty() ? juce::String("none") : openErr));
    if (openErr.isNotEmpty()) {
        // A refusal is terminal: the supervisor joins and reports this error.
        if (deadline) deadline->fail();
        {
            const juce::ScopedLock sl(stateLock);
            for (auto& c : channels) {
                // The previous capture is closed, so every strip on the device
                // is silent now. A device that was only being picked is not the
                // strip's own yet, but the refusal belongs to that strip too.
                const bool silenced = c->sourceKind != pluginrack::SourceKind::Recording
                                      && c->inputDeviceName == deviceName;
                const bool picked = c.get() == channel && !requireCurrentInput;
                if (silenced || picked) c->inputError = openErr;
            }
        }
        if (capture != nullptr) releaseOffProbeThread(std::move(capture));
        return openErr;
    }

    std::shared_ptr<InputCapture> retired;
    std::vector<std::shared_ptr<InputCapture>> retiredCaptures;
    int settledBlockFrames = 0;
    {
        const juce::ScopedLock sl(stateLock);
        settledBlockFrames = maxBlockFrames_;
        const auto old = inputCaptures_.find(deviceName);
        if (old != inputCaptures_.end()) retired = old->second.capture;
        for (auto& c : channels) {
            if (c.get() == channel) {
                if (requireCurrentInput
                    && (c->sourceKind == pluginrack::SourceKind::Recording
                        || c->inputDeviceName != deviceName))
                    continue;
                c->input = capture;
                c->inputDeviceName = deviceName;
                c->sourceDeviceId = deviceName.toStdString();
                c->inputError = capture->getInputError();
                c->duplexInput = false;
                c->duplexInputChannels = 0;
            } else if (c->inputDeviceName == deviceName) {
                c->input = capture;
                c->inputDeviceName = deviceName;
                c->sourceDeviceId = deviceName.toStdString();
                c->inputError = capture->getInputError();
                c->duplexInput = false;
                c->duplexInputChannels = 0;
            }
        }
        inputCaptures_[deviceName] = SharedInputCapture{capture, needed,
                                                        requestedInputBufferSize_.load(),
                                                        capacityReserveFrames};
        pruneUnusedCaptures(retiredCaptures);
        // Configure before releasing stateLock. The channels above already
        // point at this capture, and render() may be pulling it the moment the
        // lock opens; the delay target and health window are not atomics.
        capture->setHealthThresholds(getHealthThresholds());
        // The clock may have negotiated while this input was probing. Settle
        // the read delay on the real block here as well, so a capture that
        // commits after prepareToPlayImpl's sweep cannot keep its provisional
        // delay.
        capture->applyRenderBlockFrames(settledBlockFrames);
    }
    // The install is committed: a supervisor that could not cancel may now
    // stop waiting. The capture is closed on this thread below.
    if (deadline) deadline->finish();
    recordDeviceCapabilities(deviceName, true, capture->availableInputCount(), 0,
                             capture->getSampleRate(), capture->getDeviceBufferSize(),
                             probeMs, audioengine_detail::deviceModeName(capture->getActiveDeviceType()));
    // Retired captures close on a helper, outside stateLock, once every channel
    // has moved to the new one. On failure the old one was never detached.
    if (retired != nullptr || !retiredCaptures.empty()) {
        releaseOffProbeThread(std::move(retired), std::move(retiredCaptures));
    }
    return {};
}

void AudioEngine::prepareInputs() {
    std::vector<std::pair<std::uint32_t, juce::String>> wanted;
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& channel : channels) {
            if (channel->inputDeviceName.isNotEmpty()
                && !isSilentDeviceName(channel->inputDeviceName)) {
                wanted.emplace_back(channel->id, channel->inputDeviceName);
            }
        }
    }
    // setChannelInputDevice reuses an existing capture when the requested
    // width still covers the mappings and reopens wider when they grew.
    for (const auto& [id, name] : wanted) {
        setChannelInputDeviceImpl(id, name, false, 0.0, {}, true);
    }
}

void AudioEngine::prepareInputsWithoutBlocking() {
    // A capture open is a driver call: never make the UI wait for one.
    if (!juce::MessageManager::existsAndIsCurrentThread()) {
        prepareInputs();
        return;
    }
    bool wanted = false;
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& channel : channels) {
            wanted |= channel->inputDeviceName.isNotEmpty()
                      && !isSilentDeviceName(channel->inputDeviceName);
        }
    }
    if (wanted) reopenInputsAsync();
}

void AudioEngine::pruneUnusedCaptures(
    std::vector<std::shared_ptr<InputCapture>>& retired) {
    for (auto it = inputCaptures_.begin(); it != inputCaptures_.end();) {
        // Only the map itself holds the capture: no channel uses it anymore.
        if (it->second.capture == nullptr || it->second.capture.use_count() == 1) {
            // Hand the last reference to the caller. Destroying it here would
            // close the device while stateLock is held, and close() waits on
            // the message thread, which may be waiting for stateLock.
            retired.push_back(std::move(it->second.capture));
            it = inputCaptures_.erase(it);
        } else {
            ++it;
        }
    }
}

bool AudioEngine::installTestOutputPlayback(std::uint32_t outputId,
                                            std::shared_ptr<OutputPlayback> playback,
                                            const juce::String& deviceName,
                                            int requestedBufferSize) {
    const juce::ScopedLock lock(stateLock);
    Output* out = findOutput(outputId);
    if (out == nullptr) return false;
    out->output = std::move(playback);
    out->outputDeviceName = deviceName;
    out->outputError.clear();
    requestedOutputBufferSize_ = requestedBufferSize;
    return true;
}

juce::String AudioEngine::setOutputDevice(std::uint32_t outputId, const juce::String& deviceName) {
    // This path runs synchronously from a UI worker, unlike the device jobs.
    // Without the claim a timer callback could start a reload while the
    // duplicate silence and the target open are still in flight, and two
    // openers would fight over the same Output.
    const DeviceClaim claim(*this, DeviceWork::outputChange);
    if (!claim) return "Audio devices are still starting up. Try again in a moment.";
    bool targetExists = false;
    std::vector<std::uint32_t> duplicateOwners;
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& output : outputs) {
            if (output->id == outputId) {
                targetExists = true;
                continue;
            }
            if (!isSilentDeviceName(deviceName)
                && !isSilentDeviceName(output->outputDeviceName)
                && output->outputDeviceName == deviceName) {
                duplicateOwners.push_back(output->id);
            }
        }
    }
    if (!targetExists) return "The output no longer exists.";
    // One output per device: selecting a device another output already owns
    // moves the binding, so the endpoint never gets a second stream.
    for (const auto id : duplicateOwners) {
        const auto error = setOutputDeviceImpl(id, silentDeviceName(), currentSampleRate);
        if (error.isNotEmpty()) return error;
    }
    // Moving the clock to an ASIO interface must take its captures with it,
    // otherwise the duplex match never fires, the clock opens output-only and
    // the input keeps its own read delay. Works from the device menu too, not
    // just the Force ASIO button.
    bool isClock = false;
    {
        const juce::ScopedLock lock(stateLock);
        isClock = clockOutputId == outputId || clockOutputId == 0;
    }
    int retargeted = 0;
    std::vector<std::pair<std::uint32_t, juce::String>> previous;
    if (isClock && fullDuplexInput_.load(std::memory_order_relaxed))
        retargeted = retargetInputsToClockDevice(deviceName, &previous);

    const auto error = setOutputDeviceImpl(outputId, deviceName, currentSampleRate);
    if (!error.isEmpty() && retargeted > 0) {
        // The clock refused: put the captures back, or those strips stay
        // flagged as duplex with nothing feeding them and go silent.
        {
            const juce::ScopedLock lock(stateLock);
            for (auto& c : channels) {
                for (const auto& [id, name] : previous) {
                    if (c->id != id) continue;
                    c->input.reset();
                    c->duplexInput = false;
                    c->duplexInputChannels = 0;
                    c->inputDeviceName = name;
                    c->sourceDeviceId = name.toStdString();
                }
            }
        }
        prepareInputsWithoutBlocking();
    }
    if (!error.isEmpty() && isClock) {
        // Opening a replacement clock closes the previous stream first, so a
        // refusal would otherwise leave every other output with no render
        // driver at all. Promote one of them or fall back to the internal clock.
        checkClockHealth();
    }
    // The previous figure described the previous output chain.
    if (error.isEmpty() || !duplicateOwners.empty()) {
        resetLatencyMeasurement();
        // The strip's saved device id changed (the output assignment is what a
        // scene stores), so the autosave poll must see this edit.
        bumpStructureRevision();
    }
    return error;
}

int AudioEngine::retargetInputsToClockDevice(
    const juce::String& clockDevice,
    std::vector<std::pair<std::uint32_t, juce::String>>* previous) {
    const juce::StringArray asio = DeviceEnumeration::asioDevices();
    if (asio.isEmpty() || clockDevice.isEmpty() || isSilentDeviceName(clockDevice)) return 0;

    std::vector<std::string> names;
    names.reserve(static_cast<std::size_t>(asio.size()));
    for (const auto& name : asio) names.push_back(name.toStdString());

    std::vector<std::pair<std::uint32_t, std::string>> assignments;
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& c : channels)
            assignments.emplace_back(c->id, c->inputDeviceName.toStdString());
    }

    int retargeted = 0;
    for (const auto id : pluginrack::inputsToRetargetForClock(assignments, clockDevice.toStdString(), names)) {
        const juce::ScopedLock lock(stateLock);
        for (auto& c : channels) {
            if (c->id != id) continue;
            if (previous != nullptr) previous->emplace_back(c->id, c->inputDeviceName);
            // Release the endpoint now: the clock's duplex callback will feed
            // this strip, and a single-client driver refuses a second client.
            c->input.reset();
            c->inputDeviceName = clockDevice;
            c->sourceDeviceId = clockDevice.toStdString();
            c->duplexInput = true;
            c->inputError.clear();
            ++retargeted;
        }
    }
    if (retargeted > 0) {
        // Header requires stateLock for prune; the close waits on the message
        // thread, so the captures retire after the lock is released.
        std::vector<std::shared_ptr<InputCapture>> retiredCaptures;
        {
            const juce::ScopedLock lock(stateLock);
            pruneUnusedCaptures(retiredCaptures);
        }
        bumpStructureRevision();
    }
    return retargeted;
}

juce::String AudioEngine::setOutputDeviceImpl(std::uint32_t outputId, const juce::String& deviceName,
                                              double engineRate, bool forceReopen,
                                              const std::shared_ptr<DeviceOpenDeadline>& deadline) {
    const auto timedOut = "Timed out after " + juce::String(kDeviceOpenTimeoutMs / 1000)
                        + " s opening \"" + deviceName + "\".";
    AudioEngine::Output* out = findOutput(outputId);
    // findOutput also resolves buses; only a physical output can take a device.
    // The physical-existence scan reads `outputs`, which moveOutput reorders on
    // the message thread, so it has to run under stateLock like everything
    // else this background opener touches.
    bool missing = (out == nullptr);
    bool isClock = false;
    bool sharesClockInput = false;
    int renderBlockFrames = 0;
    {
        const juce::ScopedLock sl(stateLock);
        if (!missing) {
            missing = std::none_of(outputs.begin(), outputs.end(),
                                   [outputId](const auto& o) { return o->id == outputId; });
        }
        if (!missing) {
            // The startup opener can open several outputs at once. Read the clock
            // role under the same lock that the clock hand-off updates it with;
            // otherwise the first output's negotiation can race another worker's
            // role check.
            isClock = (clockOutputId == outputId) || (clockOutputId == 0);
            renderBlockFrames = juce::jmax(currentBufferSize, kProbeRenderBlockFrames);
            if (isClock) {
                sharesClockInput = std::any_of(
                    channels.begin(), channels.end(), [&deviceName](const auto& channel) {
                        return channel->inputDeviceName == deviceName;
                    });
            }
        }
    }
    if (missing) {
        return "The output no longer exists.";
    }

    if (isSilentDeviceName(deviceName)) {
        bool wasClock = false;
        OutputPlayback* retiredPlayback = nullptr;
        {
            const juce::ScopedLock sl(stateLock);
            wasClock = (clockOutputId == outputId);
            if (out->output != nullptr) {
                out->output->setRenderActive(false);
                // Keep the object alive: the lock-free render-miss path may
                // still hold its raw pointer until the snapshot is rebuilt.
                retiredPlayback = retireOutputLocked(std::move(out->output));
            }
            out->outputDeviceName.clear();
            out->outputDeviceType.clear();
            out->outputError.clear();
            publishRenderOutputsLocked();
        }
        if (wasClock) giveUpClock();
        // Close outside stateLock: removing the callback can wait for an
        // in-flight callback that itself takes stateLock.
        if (retiredPlayback != nullptr) retiredPlayback->close();
        if (deadline) deadline->finish();
        return {};
    }

    std::shared_ptr<OutputPlayback> prevOutput;
    // The strip's pair travels with the new stream: the open below requests
    // room for it, and a changed pair defeats the same-device fast path.
    int pairOffset = 0;
    {
        const juce::ScopedLock sl(stateLock);
        pairOffset = juce::jmax(0, out->firstChannel);
    }
    if (!forceReopen) {
        // The commit above may already have carried this exact stream over:
        // it already runs at the wanted format, so reopening it here would
        // put the seconds of silence back. A stale error or a format change
        // still falls through to the open below.
        const juce::ScopedLock sl(stateLock);
        if (!missing && out->output != nullptr && out->outputError.isEmpty()
            && out->outputDeviceName == deviceName
            && out->output->getSampleRate() > 0.0
            && out->output->getSampleRate() == (engineRate > 0.0 ? engineRate : currentSampleRate)
            && out->output->suitsBufferRequest(requestedOutputBufferSize_)
            && out->output->getNumDeviceOutputChannels()
                   >= (out->layout == pluginrack::ChannelLayout::Mono ? 1 : 2)
            && out->output->getFirstChannel() == pairOffset) {
            if (deadline) deadline->finish();
            return {};
        }
    }
    // P6: only the buffer changed on the same endpoint, rate, and pair.
    // Reconfigure the live stream instead of the full probe below; anything
    // the in-place restart refuses (growth, duplex, a changed format) falls
    // through to that probe. Runs even under forceReopen: a buffer Apply is
    // exactly this case.
    bool installWon = false;
    std::shared_ptr<OutputPlayback> bufferRestart;
    {
        const juce::ScopedLock sl(stateLock);
        const bool duplexOurs = duplexActive_.load(std::memory_order_acquire)
                             && duplexDeviceName_ == deviceName;
        if (!missing && !duplexOurs && out->output != nullptr && out->outputError.isEmpty()
            && out->outputDeviceName == deviceName
            && out->output->getSampleRate() > 0.0
            && out->output->getSampleRate() == (engineRate > 0.0 ? engineRate : currentSampleRate)
            && !out->output->needsReopen()
            && requestedOutputBufferSize_ > 0
            && out->output->getBufferSize() > 0
            && out->output->getBufferSize() != requestedOutputBufferSize_
            && out->output->getNumDeviceOutputChannels()
                   >= (out->layout == pluginrack::ChannelLayout::Mono ? 1 : 2)
            && out->output->getFirstChannel() == pairOffset) {
            // Win the install before the destructive restart. From here the
            // supervisor joins instead of cancelling.
            if (deadline && !deadline->beginInstall()) return timedOut;
            installWon = true;
            // Keep the shared stream in the live slot across the synchronous
            // restart; render() pushes through outputs while we are off-lock.
            bufferRestart = out->output;
        }
    }
    if (bufferRestart != nullptr) {
        // Off stateLock: the restart hops to the message thread, which may
        // itself be waiting for it. The shared stream stays in the live slot
        // so render() keeps pushing through the outputs list.
        const auto inPlaceErr = bufferRestart->applyBufferSize(requestedOutputBufferSize_);
        if (inPlaceErr.isNotEmpty()) {
            // Not this case after all (growth, a refusal, a detached device):
            // fall through to the full open below, which detaches safely.
            bufferRestart.reset();
        } else {
            const double newRate = bufferRestart->getSampleRate();
            if (isClock) interruptRecordingIfRateChanges(newRate);
            const int newBuf = juce::jmax(1, bufferRestart->getBufferSize());
            auto modeName = audioengine_detail::deviceModeName(bufferRestart->getActiveDeviceType());
            const int numOut = juce::jmax(2, bufferRestart->getNumDeviceOutputChannels());
            bool stillOurs = false;
            {
                const juce::ScopedLock sl(stateLock);
                if (out->output == bufferRestart) {
                    stillOurs = true;
                    if (isClock) {
                        currentSampleRate = newRate > 0.0 ? newRate : currentSampleRate;
                        atomicSampleRate_.store(currentSampleRate, std::memory_order_relaxed);
                        currentBufferSize = newBuf;
                        clockOutputId = outputId;
                        clockFailoverActive_ = false;
                    }
                    out->outputError.clear();
                }
            }
            if (!stillOurs) {
                releaseOffProbeThread(std::move(bufferRestart));
                return "The output changed while its buffer was changing.";
            }
            if (isClock) {
                if (openingDevices_.load(std::memory_order_relaxed)) {
                    auto alive = prepareAliveToken_;
                    const int block = newBuf;
                    juce::MessageManager::callAsync([this, alive, block] {
                        if (!alive->load(std::memory_order_acquire)) return;
                        prepareToPlayImpl(block, false);
                    });
                } else {
                    prepareToPlayImpl(newBuf, true);
                }
            }
            recordDeviceCapabilities(isSystemDefaultName(deviceName) ? juce::String() : deviceName,
                                     false, 0, numOut, newRate, newBuf, 0, modeName);
            if (deadline) deadline->finish();
            return {};
        }
    }
    {
        // Move the live playback under stateLock: render() dereferences
        // out->output while holding it, so handing it off outside the lock
        // races the audio thread.
        const juce::ScopedLock sl(stateLock);
        // Gate under stateLock, immediately before the destructive detach. A
        // cancelled probe leaves the live playback in place; once the gate is
        // won the supervisor joins instead of cancelling. The in-place
        // buffer path above may already hold it.
        if (deadline && !installWon && !deadline->beginInstall()) return timedOut;
        prevOutput = std::move(out->output);
    }
    // Keep the old clock rendering while the new device opens: stopping it
    // here would leave every other output's queue unfed for the whole
    // open() (plus prepareToPlay) window. It is stopped at the hand-off
    // below, inside stateLock, so a second render hook never runs.

    // The helper running the driver open may outlive a hung call, so the
    // playback lives in a shared holder: this thread moves the shared
    // reference out on commit, and the helper destroys its copy if the open
    // never returns.
    auto playbackHolder =
        std::make_shared<std::shared_ptr<OutputPlayback>>(std::make_shared<OutputPlayback>());
    auto* newPlayback = playbackHolder->get();
    // Every stream gets the same hook before open() starts its callback. Only
    // the stream holding the clock role is active, so a non-clock callback
    // just plays its queue. Keeping the hook immutable means the audio thread
    // never observes a torn std::function, and a clock hand-off is one atomic
    // store instead of a live closure assignment.
    newPlayback->setRenderHook([this](int n) { this->render(n); });
    newPlayback->setRenderActive(false);
    newPlayback->setFirstChannel(pairOffset);

    const auto openName = isSystemDefaultName(deviceName) ? juce::String() : deviceName;
    // The endpoint's last successful open is advisory: the mode below can skip
    // a probe this endpoint already refused, and the buffer hint below starts
    // from the negotiated size. A refusal always falls through to the live
    // probe inside open(), so a stale entry cannot wedge a device closed.
    const auto cachedCap = cachedCapabilities(openName);
    // Always offer the engine rate, including for the clock: exclusive-mode
    // WASAPI can only negotiate when a concrete sample rate is requested.
    // The queue only counts while another output drives the engine, so the clock
    // gets the same depth for the day it loses that role.
    const int queueBlocks = lowLatencyOutputs_.load(std::memory_order_relaxed) ? 2 : 4;
    // Exclusive mode is limited to a standalone clock output. It is not safe
    // for non-clock outputs (which may share an endpoint) or for a clock whose
    // endpoint is also used by an input capture.
    bool preferExclusive = preferExclusive_.load(std::memory_order_relaxed)
                        && isClock && !sharesClockInput;
    // A warm start does not re-probe a mode this endpoint already refused: if
    // its last successful open was shared, exclusive is not attempted again.
    // Only an output-side record is evidence here: an input record says the
    // capture opened shared, which says nothing about the output's exclusive
    // support (recordDeviceCapabilities writes outputChannels = 0 for inputs).
    // Any explicit Apply/Reload clears modeCacheBypass_, so the user's toggle
    // still forces a fresh probe instead of being pinned to the old answer.
    const bool cachedSharedMode = cachedCap.has_value()
        && cachedCap->outputChannels > 0
        && (cachedCap->mode == pluginrack::deviceModeId(pluginrack::DeviceBackend::Shared)
            || cachedCap->mode == pluginrack::deviceModeId(pluginrack::DeviceBackend::SharedLowLatency));
    if (preferExclusive && cachedSharedMode
        && !modeCacheBypass_.load(std::memory_order_relaxed)) {
        preferExclusive = false;
        juce::Logger::writeToLog("device: exclusive skipped for \"" + openName
                                 + "\" (cached mode " + cachedCap->mode.c_str() + ")");
    }

    // Duplex: when a capture is assigned to this same endpoint and the user
    // opted in, open both directions in one driver client. ASIO refuses a
    // second client on the same interface, and for any driver this removes the
    // capture ring from the path.
    int duplexInputs = 0;
    std::vector<std::shared_ptr<InputCapture>> duplexRetiredCaptures;
    if (isClock && fullDuplexInput_.load(std::memory_order_relaxed)) {
        const juce::ScopedLock sl(stateLock);
        for (const auto& c : channels) {
            if (c->inputDeviceName != deviceName) continue;
            duplexInputs = juce::jmax(1, duplexInputs);
            for (const int index : c->inputChannels) {
                duplexInputs = juce::jmax(duplexInputs, index + 1);
            }
        }
        if (duplexInputs > 0) {
            // The probe already won its install gate above, so the supervisor
            // cannot be waiting to cancel it.
            // A separate capture that already holds this endpoint would make
            // the duplex open fail on any single-client driver (ASIO), and the
            // fallback would silently keep the input on its own clock. Release
            // it first: prepareToPlayImpl re-marks these strips as duplex.
            for (auto& c : channels) {
                if (c->inputDeviceName == deviceName) c->input.reset();
            }
            const auto it = inputCaptures_.find(deviceName);
            if (it != inputCaptures_.end()) {
                // Keep it alive until stateLock is released; close() waits on
                // the message thread, which may be waiting for this lock.
                duplexRetiredCaptures.push_back(std::move(it->second.capture));
                inputCaptures_.erase(it);
            }
        }
    }

    // The replaced playback and the retired duplex captures are closed on the
    // bounded helper below, not here: close() waits on the message thread, and
    // the probe's join must stay bounded even when that wait does not return.
    auto prevHolder =
        std::make_shared<std::shared_ptr<OutputPlayback>>(std::move(prevOutput));
    // Cache-first hint: reuse the buffer this endpoint negotiated last time
    // when the user left the size on Auto. A refusal is retried once without
    // the hint and the entry is forgotten, so the cache remains advisory.
    int outputBufferRequest = requestedOutputBufferSize_;
    bool outputBufferFromCache = false;
    if (outputBufferRequest == 0) {
        if (cachedCap.has_value()) {
            const int cached =
                pluginrack::reusableRememberedBufferSize(cachedCap->negotiatedBuffer);
            if (cached > 0) {
                outputBufferRequest = cached;
                outputBufferFromCache = true;
            }
        }
    }
    // The driver call cannot be interrupted, so it runs on a helper bounded by
    // the supervisor's deadline. The helper also releases the old streams
    // before opening: a single-client driver refuses the second client while
    // they run, and close() waits on the message thread. The helper owns
    // everything it touches; a hung driver leaves that helper behind, but this
    // probe thread still returns and can never publish routing afterwards.
    struct OutputOpenResult {
        juce::String error;
        int duplexInputs = 0;
        int probeMs = 0;
        bool droppedCachedBuffer = false; // the cached size was refused
    };
    auto openResult = std::make_shared<OutputOpenResult>();
    const auto role = isClock ? pluginrack::StreamRole::Clock
                              : pluginrack::StreamRole::Output;
    const auto backendHint = lookupBackendHint(openName, /*wantInput*/ false);
    const int openBudget = deadline ? deadline->remainingMs() : kDeviceOpenTimeoutMs;
    std::shared_ptr<std::atomic<bool>> openDone;
    const bool openFinished = runBoundedOpen(
        openBudget,
        [playbackHolder, prevHolder, retired = std::move(duplexRetiredCaptures), openResult,
         openName, backendHint, engineRate, outputBufferRequest,
         queueBlocks, preferExclusive, renderBlockFrames, role,
         duplexInputs, outputBufferFromCache]() mutable {
            // Release the retired captures before the duplex open so a
            // single-client driver does not see the old stream still holding
            // the endpoint.
            retired.clear();
            // In duplex mode nothing is queued, so closing costs no drain;
            // otherwise the push-silence fallback keeps other outputs fed.
            if (*prevHolder != nullptr) (*prevHolder)->close();
            auto& playback = **playbackHolder;
            juce::String err;
            const auto openStartMs = juce::Time::getMillisecondCounterHiRes();
            auto openErr = playback.open(openName, engineRate, err, outputBufferRequest,
                                         queueBlocks, preferExclusive,
                                         renderBlockFrames, role, duplexInputs, backendHint);
            if (openErr.isNotEmpty() && outputBufferFromCache) {
                // The driver will not take the size it negotiated last time.
                // Its own default is better than a silent strip; ask again
                // without the hint and let the caller forget the entry.
                err.clear();
                openResult->droppedCachedBuffer = true;
                openErr = playback.open(openName, engineRate, err, 0,
                                        queueBlocks, preferExclusive,
                                        renderBlockFrames, role, duplexInputs, backendHint);
            }
            int usedDuplex = duplexInputs;
            if (openErr.isNotEmpty() && usedDuplex > 0) {
                // This endpoint has no usable input side, or another client
                // holds it. Falling back keeps the clock alive; the split path
                // still works.
                err.clear();
                openErr = playback.open(openName, engineRate, err, outputBufferRequest,
                                        queueBlocks, preferExclusive,
                                        renderBlockFrames, role, 0, backendHint);
                usedDuplex = 0;
            }
            openResult->error = openErr;
            openResult->duplexInputs = usedDuplex;
            openResult->probeMs = static_cast<int>(std::lround(
                juce::Time::getMillisecondCounterHiRes() - openStartMs));
        },
        &openDone);
    if (!openFinished && deadline) deadline->markTimedOut();
    // Never read the helper's result after a timeout: it may still be writing.
    juce::String openErr = openFinished ? openResult->error : timedOut;
    if (openFinished)
        duplexInputs = openResult->duplexInputs;
    const int probeMs = openFinished ? openResult->probeMs : 0;
    if (openFinished && openResult->droppedCachedBuffer) forgetDeviceCapabilities(openName);
    juce::Logger::writeToLog("device: open endpoint=\"" + deviceName
        + "\" role=" + juce::String(isClock ? "clock" : "output")
        + " cached=" + juce::String(cachedCap.has_value() ? 1 : 0)
        + " probe_ms=" + juce::String(probeMs)
        + " err=" + (openErr.isEmpty() ? juce::String("none") : openErr));

    if (!openFinished) {
        // Timed out: the helper still owns the old and new streams and may
        // still be closing them. Publish nothing; the supervisor reports the
        // timeout and the strip stays silent. The probe's references go to a
        // helper that waits for the open to stop, so this thread never runs a
        // stream destructor.
        {
            // The lock-free silence path still knows the old stream by address.
            const juce::ScopedLock sl(stateLock);
            if (*prevHolder != nullptr) retireOutputLocked(*prevHolder);
            publishRenderOutputsLocked();
        }
        if (deadline) deadline->fail();
        releaseOffProbeThreadAfter(openDone, std::move(prevHolder), std::move(playbackHolder));
        return openErr;
    }

    // Publish the duplex decision before the inputs are prepared below: that
    // pass decides whether a channel opens its own capture or is fed by this
    // callback.
    if (isClock) {
        duplexInputBuffers_ = nullptr;
        duplexInputBufferCount_ = 0;
        {
            const juce::ScopedLock sl(stateLock);
            duplexDeviceName_ = duplexInputs > 0 ? deviceName : juce::String();
        }
        duplexActive_.store(duplexInputs > 0, std::memory_order_release);
    }
    juce::String failureMessage;
    std::shared_ptr<OutputPlayback> displacedOnFailure;
    if (openErr.isNotEmpty()) {
        {
            const juce::ScopedLock sl(stateLock);
            // The helper has finished, so the holder is ours again. Restore the
            // (closed) prior playback; it keeps the strip's assigned name.
            // Take any stream already in the slot out first: destroying it
            // under stateLock would run close() and wait on the message thread.
            displacedOnFailure = std::move(out->output);
            out->output = std::move(*prevHolder);
            // A clock that failed to open cannot feed its duplex inputs; leaving
            // the flag set would make those channels wait forever for a callback
            // that no longer exists.
            if (isClock) {
                duplexDeviceName_.clear();
                duplexActive_.store(false, std::memory_order_release);
            }
            // A restored stream is closed, so this is mostly belt and braces. Do
            // not leave a non-clock stream active: every stream now carries a
            // render hook and would double-drive the session.
            if (out->output != nullptr) out->output->setRenderActive(isClock);
            // Nothing is playing: keep the name the user assigned so the strip and
            // the saved scene still say which device is missing, instead of
            // dropping back to "Choose device" with only an error line.
            if (out->output == nullptr) out->outputDeviceName = deviceName;
            // The prior playback was closed above, so its name no longer applies;
            // openErr itself is the reason (and a reopened candidate may already
            // have failed above for a different endpoint).
            failureMessage = openErr;
            out->outputError = failureMessage;
            // Same as the input path: this is a refusal, not a commit, so the
            // supervisor must wait for `done` and report this error.
            if (deadline) deadline->fail();
        }
        if (displacedOnFailure != nullptr) {
            displacedOnFailure->close();
            releaseOffProbeThread(std::move(displacedOnFailure));
        }
    }
    if (failureMessage.isNotEmpty()) {
        // The failed playback may still hold a stream; a destructor here would
        // run close() on this thread and wait on the message thread.
        if (*playbackHolder != nullptr) releaseOffProbeThread(std::move(*playbackHolder));
        return failureMessage;
    }

    if (isClock) {
        const double newRate = newPlayback->getSampleRate();
        interruptRecordingIfRateChanges(newRate);
        int newBuf = newPlayback->getBufferSize();
        if (newBuf <= 0) newBuf = 256;
        {
            const juce::ScopedLock sl(stateLock);
            currentSampleRate = newRate;
            // Publish the same value lock-free for the UI timers.
            atomicSampleRate_.store(newRate, std::memory_order_relaxed);
            currentBufferSize = newBuf;
            clockOutputId = outputId;
            clockFailoverActive_ = false;
            // The cached chain/tap latency is rate-dependent (EQ delay,
            // limiter look-ahead). Recompute it here so the first block at the
            // new rate already compensates correctly; prepareToPlayImpl
            // refreshes it again once the processors are re-prepared.
            rebuildAllRenderPlansLocked(newRate);
        }
        // A real device owns the clock again: the free-running fallback must
        // not keep rendering in parallel with it.
        stopInternalClock();
        // Plugins are prepared on the message thread only: some synchronise
        // with it inside prepareToPlay, and the device worker must never wait
        // on a message thread that may itself be waiting for the worker.
        // During startup the input captures are still closed; the opener
        // sizes them for this block when it starts them in parallel.
        if (openingDevices_.load(std::memory_order_relaxed)) {
            auto alive = prepareAliveToken_;
            const int block = newBuf;
            juce::MessageManager::callAsync([this, alive, block] {
                if (!alive->load(std::memory_order_acquire)) return;
                prepareToPlayImpl(block, false);
            });
        } else {
            prepareToPlayImpl(newBuf, true);
        }
    }

    if (openErr.isEmpty()) {
        // A stream opened after the settings were applied still needs the
        // scene's health thresholds, not the tracker's defaults.
        newPlayback->setHealthThresholds(getHealthThresholds());
        recordDeviceCapabilities(
            openName, false, duplexInputs,
            juce::jmax(2, newPlayback->getNumDeviceOutputChannels()),
            newPlayback->getSampleRate(), newPlayback->getBufferSize(), probeMs,
            audioengine_detail::deviceModeName(newPlayback->getActiveDeviceType()));
    }

    std::shared_ptr<OutputPlayback> displaced;
    {
        const juce::ScopedLock sl(stateLock);
        // render() holds stateLock for its whole body, so acquiring it here
        // excludes any in-flight render from the old stream's thread; the flag
        // stops its next callback. The helper already closed the old stream, so
        // it is only retired here, not closed again.
        if (isClock && *prevHolder != nullptr) {
            (*prevHolder)->setRenderActive(false);
        }
        if (*prevHolder != nullptr) {
            retireOutputLocked(std::move(*prevHolder));
        }
        // A stream installed by another writer while this open was in flight
        // must be taken out before the assignment. Its destructor runs close(),
        // which waits on the message thread; doing that under stateLock deadlocks
        // when the message thread is waiting for stateLock in prepareToPlayImpl.
        displaced = std::move(out->output);
        if (displaced != nullptr) displaced->setRenderActive(false);
        out->output = std::move(*playbackHolder);
        out->output->setRenderBlockFrames(maxBlockFrames_);
        if (isClock) {
            // Duplex: the callback now owns both directions, so hand render()
            // the capture pointers as they arrive.
            if (duplexInputs > 0) {
                out->output->setDuplexInputHook([this](const float* const* in, int count) {
                    duplexInputBuffers_ = in;
                    duplexInputBufferCount_ = count;
                });
            }
            out->output->setRenderActive(true);
            // Nothing pulled these while the clock was stopped or its stream
            // was being replaced; resume them from fresh audio, not a backlog
            // counted as an overrun.
            for (auto& entry : inputCaptures_)
                if (entry.second.capture != nullptr) entry.second.capture->restartReadCursor();
        }
        out->outputDeviceName = deviceName;
        out->outputDeviceType = out->output->getActiveDeviceType();
        out->outputError.clear();
        publishRenderOutputsLocked();
    }
    if (displaced != nullptr) {
        displaced->close();
        releaseOffProbeThread(std::move(displaced));
    }
    // The install is committed; the supervisor may stop waiting here.
    if (deadline) deadline->finish();
    return {};
}

void AudioEngine::stopDuplexInputLocked() {
    // A duplex clock also owned the capture callback. Its buffers stop updating
    // (and may be freed with the device), so stop the channels reading them;
    // they fall back to their own capture.
    duplexActive_.store(false, std::memory_order_release);
    duplexDeviceName_.clear();
    duplexInputBuffers_ = nullptr;
    duplexInputBufferCount_ = 0;
    for (auto& c : channels) {
        c->duplexInput = false;
        c->duplexInputChannels = 0;
    }
}

void AudioEngine::giveUpClock() {
    {
        const juce::ScopedLock lock(stateLock);
        if (std::none_of(outputs.begin(), outputs.end(),
                         [](const auto& output) { return output->output != nullptr; })) {
            // No other output is open, so there is nothing to keep playing.
            stopDuplexInputLocked();
            clockOutputId = 0;
            return;
        }
    }
    handleClockLoss();
}

void AudioEngine::handleClockLoss() {
    std::vector<pluginrack::ClockCandidate> candidates;
    std::uint32_t lost = 0;
    int lastRate = 48000;
    pluginrack::ClockFailoverDecision decision;
    juce::String promotedName;
    int promotedBuffer = 0;
    const auto nowMs = juce::Time::getMillisecondCounter();
    {
        const juce::ScopedLock lock(stateLock);
        lastRate = static_cast<int>(std::lround(
            currentSampleRate > 0.0 ? currentSampleRate : 48000.0));
        lost = clockOutputId;
        for (const auto& output : outputs) {
            if (output->id == lost) continue;
            pluginrack::ClockCandidate candidate;
            // Promoting a stream that already stopped (a second unplugged
            // interface, for example) would only move the silence: it has no
            // callback to drive the engine. Treat it as unavailable so the
            // free-running internal clock takes over instead.
            const auto* stream = output->output.get();
            const bool live = stream != nullptr && !stream->isDeviceStopped()
                              && !stream->isCallbackStalled(nowMs, kClockStallGraceMs);
            candidate.outputId = output->id;
            candidate.clockCapable = live;
            candidate.deviceOpen = live;
            candidate.sampleRate =
                live ? static_cast<int>(std::lround(stream->getSampleRate())) : 0;
            candidates.push_back(candidate);
        }
        decision = pluginrack::chooseClockFailover(candidates, lost, lastRate);
        // Whatever the decision, the lost stream must stop acting as a render
        // driver. If it is only stalled and later resumes, leaving it active
        // would let it render in parallel with the promoted stream or the
        // internal timer, doubling every push.
        for (auto& old : outputs) {
            if (old->id == lost && old->output != nullptr) {
                old->output->setRenderActive(false);
            }
        }
        stopDuplexInputLocked();
        if (decision.action == pluginrack::ClockAction::Promote) {
            for (auto& output : outputs) {
                if (output->id != decision.outputId || output->output == nullptr) continue;
                // The promoted stream already owns an open device; it only
                // needs to become the render driver. The hook was installed
                // before the stream was opened.
                output->output->setRenderActive(true);
                clockOutputId = output->id;
                promotedName = output->outputDeviceName;
                promotedBuffer = output->output->getBufferSize();
                break;
            }
        } else {
            clockOutputId = 0;
        }
        publishRenderOutputsLocked();
    }

    // Logging is file IO: never do it while holding stateLock, or a render
    // callback that misses the lock pays for the write with silence.
    if (decision.action == pluginrack::ClockAction::Promote) {
        stopInternalClock();
        // The promoted output can have a different driver buffer from the clock
        // it replaces. The render ceiling and plugin buffers must follow the
        // stream that now drives the session, or render() would reject its
        // blocks as oversized and push silence. A device job runs this on a
        // worker, and plugins must be prepared on the message thread only.
        if (promotedBuffer > 0 && promotedBuffer != currentBufferSize) {
            if (openingDevices_.load(std::memory_order_relaxed)) {
                auto alive = prepareAliveToken_;
                juce::MessageManager::callAsync([this, alive, promotedBuffer] {
                    if (!alive->load(std::memory_order_acquire)) return;
                    prepareToPlayImpl(promotedBuffer, true);
                });
            } else {
                prepareToPlayImpl(promotedBuffer, true);
            }
        } else {
            // Same block size: no prepare pass runs, but the channels that
            // were fed by the old duplex callback still need their own
            // captures back.
            reopenInputsAsync();
        }
        if (promotedName.isNotEmpty())
            juce::Logger::writeToLog("Clock promoted to " + promotedName);
    } else {
        startInternalClock(lastRate);
        // Nothing re-prepares on the internal clock, so reopen the captures
        // the duplex clear above left empty.
        reopenInputsAsync();
        juce::Logger::writeToLog(
            "Clock output was lost; rendering on the internal clock at "
            + juce::String(lastRate) + " Hz");
    }
}

bool AudioEngine::checkClockHealth() {
    const auto nowMs = juce::Time::getMillisecondCounter();
    bool clockLost = false;
    {
        const juce::ScopedLock lock(stateLock);
        bool otherOutputOpen = false;
        for (const auto& output : outputs) {
            if (output->id == clockOutputId) {
                const auto* stream = output->output.get();
                clockLost = stream == nullptr
                            || stream->isDeviceStopped()
                            || stream->isCallbackStalled(nowMs, kClockStallGraceMs);
                if (clockLost && output->outputError.isEmpty()) {
                    const auto name = isSilentDeviceName(output->outputDeviceName)
                                          ? systemDefaultDeviceName()
                                          : output->outputDeviceName;
                    output->outputError = "Clock device stopped: " + name;
                }
            } else if (output->output != nullptr) {
                otherOutputOpen = true;
            }
        }
        // A session with no other open output has nothing to keep alive; the
        // strips already report the missing clock. Do not start a timer that
        // renders into nothing.
        if (clockLost && !otherOutputOpen) clockLost = false;
    }
    if (!clockLost || clockFailoverActive_) return false;
    clockFailoverActive_ = true;
    handleClockLoss();
    clockFailoverActive_ = false;
    return true;
}

bool AudioEngine::maybeReclaimClock() {
    if (isOpeningDevices()) return false;

    std::uint32_t preferredId = 0;
    juce::String preferredName;
    juce::String preferredLabel;
    bool reclaimed = false;
    int reclaimedBuffer = 0;
    std::uint32_t oldClockId = 0;

    {
        const juce::ScopedLock lock(stateLock);
        if (outputs.empty()) return false;

        // The output pinned by the last reload owns the clock. The first
        // non-silent output is only the fallback when that strip was removed
        // or set to "None - silent", and it becomes the new pin then. A
        // reorder on its own therefore never hands the clock over.
        Output* preferred = nullptr;
        for (auto& output : outputs) {
            if (isSilentDeviceName(output->outputDeviceName)) continue;
            if (preferred == nullptr) preferred = output.get();
            if (output->id == preferredClockOutputId) {
                preferred = output.get();
                break;
            }
        }
        if (preferred == nullptr) return false;
        preferredClockOutputId = preferred->id;
        preferredId = preferred->id;
        preferredName = preferred->outputDeviceName;
        preferredLabel = preferred->name;
        auto* stream = preferred->output.get();

        // System Default is a moving target: after a change it may name a
        // different endpoint, so it is not reclaimed by name. The OS default
        // path still covers it through the normal device selection.
        if (isSystemDefaultName(preferredName)) {
            reclaimGate_.reset();
            return false;
        }

        // Same 32-bit millisecond clock the callback stamps; HiRes has a
        // different epoch and cannot be compared with it.
        const auto nowHi = juce::Time::getMillisecondCounter();
        const bool live = stream != nullptr && !stream->isDeviceStopped()
                          && !stream->isCallbackStalled(nowHi, kClockStallGraceMs);
        // open() seeds the heartbeat, so a just-reopened stream can look live
        // before its driver has called back once. Do not promote it until a
        // real callback has arrived; the fallback keeps playing meanwhile.
        const bool seenCallback = live && stream->getCallbackCount() > 0;
        const int streamRate =
            stream != nullptr ? juce::roundToInt(stream->getSampleRate()) : 0;
        const int engineRate = juce::roundToInt(currentSampleRate);
        const bool liveSameRate = pluginrack::canReclaimClock(
            stream != nullptr, seenCallback, streamRate, engineRate);

        if (clockOutputId == preferredId && live) {
            // Already the clock; do not fight an open that is still starting
            // (its first callback may be a buffer period away).
            reclaimGate_.onSuccess();
            return false;
        }

        if (liveSameRate) {
            // Do not touch the stream here: the old driver still owns the
            // render role. Stop it, demote it and activate this stream in one
            // ordered hand-off below.
            oldClockId = clockOutputId;
            reclaimedBuffer = stream->getBufferSize();
            reclaimed = true;
        } else if (stream != nullptr && live) {
            // Open but not reclaimable yet: another rate class, or its first
            // callback has not arrived. Reclaim must never change the session
            // rate, and a still-starting clock must not be reopened.
            reclaimGate_.reset();
            return false;
        }
    }

    if (reclaimed) {
        const bool blockChange = reclaimedBuffer > 0
                                 && reclaimedBuffer != currentBufferSize;
        // A larger block can be prepared while the old driver still runs: the
        // ceiling stays at the old size until the hosts are ready, then rises,
        // and the old blocks remain valid. A smaller block must wait until
        // after the hand-off, because prepareToPlayImpl lowers the ceiling
        // immediately and would reject the old driver's oversized blocks.
        const bool grew = blockChange && reclaimedBuffer > currentBufferSize;
        if (grew) prepareToPlayImpl(reclaimedBuffer, true);

        // Stop the free-running timer before the new clock starts, so the two
        // drivers never render the same block. stopTimer() can wait for a
        // render that needs stateLock, so it cannot run under the lock.
        stopInternalClock();

        {
            const juce::ScopedLock lock(stateLock);
            for (auto& output : outputs) {
                if (output->output == nullptr) continue;
                if (output->id == oldClockId && output->id != preferredId) {
                    output->output->setRenderActive(false);
                } else if (output->id == preferredId) {
                    // The hook was installed before open().
                    output->output->setRenderActive(true);
                    output->outputError.clear();
                }
            }
            clockOutputId = preferredId;
            publishRenderOutputsLocked();
        }

        // The new stream now drives at its native block, which the old ceiling
        // still admits. Shrink the graph after the switch.
        if (blockChange && !grew)
            prepareToPlayImpl(reclaimedBuffer, true);
        else if (!blockChange)
            prepareInputsWithoutBlocking();  // a duplex clock loss released these captures

        reclaimGate_.onSuccess();
        juce::Logger::writeToLog("audio: Clock reclaimed by " + preferredName);
        return true;
    }

    // No usable stream yet: reopen the preferred endpoint once its name is
    // back in the cached enumeration. A missing device is never hammered.
    const auto present = getAvailableOutputDevices();
    if (present.isEmpty()) return false;
    if (present.indexOf(preferredName, true) < 0) {
        // Gone: the next appearance is a fresh episode with a fresh budget.
        reclaimGate_.onAbsent();
        return false;
    }

    const auto nowMs = juce::Time::getMillisecondCounter();
    if (!reclaimGate_.shouldAttempt(preferredName.toStdString(), nowMs,
                                    kReclaimRetryMs, kReclaimMaxAttempts))
        return false;

    ReloadableDevice device;
    device.label = preferredLabel;
    device.deviceName = preferredName;
    device.stripId = preferredId;
    device.isInput = false;
    // A missing endpoint can still be in the cached enumeration for a few
    // seconds. Do not interrupt playback with a dialog for every retry; the
    // strip already carries the driver error.
    device.quiet = true;
    reloadDevicesAsync({device});
    return false;
}

void AudioEngine::startInternalClock(int sampleRate) {
    if (sampleRate <= 0) sampleRate = 48000;
    int block = 1;
    {
        const juce::ScopedLock lock(stateLock);
        block = maxBlockFrames_ > 0 ? maxBlockFrames_ : juce::jmax(1, currentBufferSize);
    }
    const juce::ScopedLock clockLock(internalClockLock_);
    // The destructor clears this before stopping; a worker that lost the race
    // for the lock must not restart the timer after that stop.
    if (!prepareAliveToken_->load(std::memory_order_acquire)) return;
    if (!internalClock_) {
        internalClock_ = std::make_unique<InternalClock>(*this);
    }
    internalClock_->configure(block, static_cast<double>(sampleRate));
    internalClockActive_.store(true, std::memory_order_relaxed);
}

void AudioEngine::stopInternalClock() {
    const juce::ScopedLock clockLock(internalClockLock_);
    if (internalClock_ != nullptr) internalClock_->stopTimer();
    internalClockActive_.store(false, std::memory_order_relaxed);
}

AudioEngine::DeviceCacheBatchGuard::DeviceCacheBatchGuard(AudioEngine& engine)
    : engine_(engine) {
    const juce::ScopedLock lock(engine_.deviceCacheLock_);
    ++engine_.deviceCacheBatchDepth_;
}

AudioEngine::DeviceCacheBatchGuard::~DeviceCacheBatchGuard() {
    const juce::ScopedLock lock(engine_.deviceCacheLock_);
    if (--engine_.deviceCacheBatchDepth_ == 0 && engine_.deviceCacheDirty_) {
        engine_.flushDeviceCacheLocked();
    }
}

void AudioEngine::flushDeviceCacheLocked() {
    std::vector<std::string> errors;
    const auto file = audioengine_detail::deviceCacheFile();
    file.getParentDirectory().createDirectory();
    if (!deviceCache_.saveToFile(file.getFullPathName().toStdString(), &errors)) {
        for (const auto& error : errors) {
            juce::Logger::writeToLog("device cache: " + juce::String(error));
        }
    }
    deviceCacheDirty_ = false;
}

void AudioEngine::recordDeviceCapabilities(const juce::String& endpoint, bool input,
                                           int inputChannels, int outputChannels,
                                           double sampleRate, int bufferSize, int probeMs,
                                           const juce::String& mode) {
    if (endpoint.isEmpty()) return;
    pluginrack::EndpointCapabilities capabilities;
    capabilities.inputChannels = input ? juce::jmax(0, inputChannels) : 0;
    capabilities.outputChannels = input ? 0 : juce::jmax(0, outputChannels);
    if (sampleRate > 0.0) {
        capabilities.sampleRates.push_back(
            static_cast<int>(std::lround(sampleRate)));
    }
    capabilities.negotiatedRate = capabilities.sampleRates.empty()
                                      ? 0
                                      : capabilities.sampleRates.front();
    // Only ever reused as an Auto hint, so a manual 16 never leaks into Auto.
    capabilities.negotiatedBuffer = pluginrack::reusableRememberedBufferSize(bufferSize);
    capabilities.mode = mode.isEmpty() ? "shared" : mode.toStdString();
    capabilities.probeMs = probeMs;
    const auto now = juce::Time::getCurrentTime();
    capabilities.lastGood = now.toISO8601(true).toStdString();
    capabilities.lastGoodUnixMs = now.toMilliseconds();

    {
        const juce::ScopedLock lock(deviceCacheLock_);
        deviceCache_.put(endpoint.toStdString(), capabilities);
        deviceCacheDirty_ = true;
        if (deviceCacheBatchDepth_ == 0) {
            flushDeviceCacheLocked();
        }
    }
}

void AudioEngine::forgetDeviceCapabilities(const juce::String& endpoint) {
    if (endpoint.isEmpty()) return;
    const juce::ScopedLock lock(deviceCacheLock_);
    if (!deviceCache_.erase(endpoint.toStdString())) return;
    deviceCacheDirty_ = true;
    if (deviceCacheBatchDepth_ == 0) flushDeviceCacheLocked();
}

juce::String AudioEngine::getClockDescription() const {
    // Called from the UI timer while the device opener may be rewriting these
    // strings, so every read here happens under the lock.
    const juce::ScopedLock lock(stateLock);
    const auto khzValue = currentSampleRate / 1000.0;
    const auto khz = std::abs(khzValue - std::round(khzValue)) < 0.001
                         ? juce::String((int)std::round(khzValue))
                         : juce::String(khzValue, 1);
    if (clockOutputId == 0) {
        // The fallback timer is a real clock: keep reporting it, or the header
        // would claim there is no output while every strip is still playing.
        if (internalClockActive_.load(std::memory_order_relaxed)) {
            return "Internal clock  -  " + khz + " kHz  -  "
                 + juce::String(currentBufferSize) + " smp";
        }
        return "No output device - click a master strip";
    }
    for (const auto& o : outputs) {
        if (o->id == clockOutputId) {
            const auto device = isSilentDeviceName(o->outputDeviceName) ? systemDefaultDeviceName()
                                                              : o->outputDeviceName;
            auto desc = o->name + "  -  " + device + "  -  " + khz + " kHz  -  "
                      + juce::String(currentBufferSize) + " smp";
            if (o->outputDeviceType.isNotEmpty())
                desc += " [" + deviceBackendTag(o->outputDeviceType) + "]";
            return desc;
        }
    }
    return "No output device - click a master strip";
}

juce::StringArray AudioEngine::getAvailableInputDevices() const {
    return DeviceEnumeration::inputs();
}

juce::StringArray AudioEngine::getAvailableOutputDevices() const {
    return DeviceEnumeration::outputs();
}

juce::StringArray AudioEngine::getAsioDeviceNames() const {
    return DeviceEnumeration::asioDevices();
}

juce::String AudioEngine::forceAsio() {    const auto asio = DeviceEnumeration::asioDevices();
    if (asio.isEmpty()) {
        return "No ASIO driver found. Install the interface driver (or an ASIO "
               "bridge such as ASIO4ALL) and reopen Settings.";
    }

    std::uint32_t clockId = 0;
    juce::String currentDevice;
    {
        const juce::ScopedLock lock(stateLock);
        clockId = clockOutputId;
        for (const auto& o : outputs) {
            if (o->id == clockOutputId) {
                currentDevice = o->outputDeviceName;
                break;
            }
        }
    }
    if (clockId == 0) {
        return "Assign an output device first: the ASIO device becomes the clock.";
    }

    std::vector<std::string> names;
    names.reserve(static_cast<std::size_t>(asio.size()));
    for (const auto& name : asio) names.push_back(name.toStdString());
    std::string match = pluginrack::bestAsioDeviceMatch(currentDevice.toStdString(), names);
    bool movedClockToInput = false;
    if (match.empty()) {
        // The clock endpoint has no ASIO driver of its own (a virtual Windows
        // cable, for example) but an input strip is already on an interface.
        // Duplex is impossible across two devices, so move the clock onto that
        // interface instead: that is the only way to lose the read delay.
        std::vector<std::string> inputNames;
        {
            const juce::ScopedLock lock(stateLock);
            for (const auto& c : channels) {
                if (c->inputDeviceName.isNotEmpty() && !isSilentDeviceName(c->inputDeviceName))
                    inputNames.push_back(c->inputDeviceName.toStdString());
            }
        }
        match = pluginrack::asioClockFromInputs(inputNames, names);
        movedClockToInput = !match.empty();
        if (match.empty()) {
            return "Pick the ASIO device for the clock by hand: " + asio.joinIntoString(", ")
                 + ". The capture buffer cannot be removed while capture and playback "
                   "run on different devices.";
        }
    }
    const juce::String target(match);

    // 1. Arm duplex without a device job: applyDeviceSettings would start an
    //    async reopen, and setOutputDevice refuses to run while that is in
    //    flight ("devices are still starting up"), so the clock never moved.
    auto settings = getDeviceSettings();
    settings.fullDuplexInput = true;
    settings.latencyTuningOptIn = true;
    applySettingsValues(settings);

    // 2. Point the input strips on this interface at the ASIO device, before
    //    the clock moves: the duplex match is "capture device == clock device",
    //    so doing it afterwards leaves the clock on the split path. Keep the
    //    previous assignments: setOutputDevice only rolls back what *it*
    //    retargets, and these inputs are already on the clock name by then.
    std::vector<std::pair<std::uint32_t, juce::String>> previous;
    const int retargeted = retargetInputsToClockDevice(target, &previous);

    // 3. Move the clock. It now sees a duplex capture, so one driver client
    //    carries both directions and the read delay disappears.
    const auto error = setOutputDevice(clockId, target);
    if (error.isNotEmpty()) {
        // The clock refused: undo step 2, or these strips stay flagged duplex
        // with no capture behind them and stay silent.
        if (!previous.empty()) {
            {
                const juce::ScopedLock lock(stateLock);
                for (auto& c : channels) {
                    for (const auto& [id, name] : previous) {
                        if (c->id != id) continue;
                        c->input.reset();
                        c->duplexInput = false;
                        c->duplexInputChannels = 0;
                        c->inputDeviceName = name;
                        c->sourceDeviceId = name.toStdString();
                    }
                }
            }
            prepareInputsWithoutBlocking();
        }
        return "ASIO refused: " + error;
    }

    if (retargeted > 0) {
        return "Clock and " + juce::String(retargeted) + " input"
             + (retargeted == 1 ? "" : "s") + " are now on " + target
             + " - one callback, no capture delay.";
    }
    if (movedClockToInput) {
        return "Clock moved onto " + target + " to share the input's driver - "
               "the capture read delay is gone.";
    }
    return "Clock is now on " + target
         + ". Assign an input on that interface to use it for capture too.";
}

bool AudioEngine::refreshDeviceAvailability() {
    // Enumerate before taking stateLock: the scan creates a device manager and
    // must never run with the audio lock held.
    const auto outputsPresent = getAvailableOutputDevices();
    const auto inputsPresent = getAvailableInputDevices();
    // An empty list means the enumeration itself failed; do not report every
    // strip as missing in that case.
    const auto markMissing = [](juce::String& error, const juce::String& name,
                                const juce::StringArray& present, bool listUsable) {
        if (!listUsable || isSilentDeviceName(name) || isSystemDefaultName(name))
            return false;
        if (error.isNotEmpty()) return false; // a real open error already explains it
        if (present.indexOf(name, true) >= 0) return false;
        error = kNoSuchDevice + name;
        return true;
    };

    bool changed = false;
    bool clockLost = false;
    {
        const juce::ScopedLock lock(stateLock);
        for (auto& output : outputs) {
            const bool missing = markMissing(output->outputError, output->outputDeviceName,
                                             outputsPresent, !outputsPresent.isEmpty());
            changed |= missing;
            if (missing && output->id == clockOutputId) clockLost = true;
        }
        for (auto& channel : channels) {
            changed |= markMissing(channel->inputError, channel->inputDeviceName,
                                   inputsPresent, !inputsPresent.isEmpty());
        }
    }
    if (clockLost && !clockFailoverActive_) {
        clockFailoverActive_ = true;
        handleClockLoss();
        clockFailoverActive_ = false;
        changed = true;
    }
    return changed;
}

bool AudioEngine::claimDevices(DeviceWork work) {
    const juce::ScopedLock lock(deviceClaimLock_);
    if (devicesShutDown_ || openingDevices_.load() || changingDevice_.load()) return false;
    if (work != DeviceWork::inputPick && inputPicks_.load() > 0) return false;
    switch (work) {
        case DeviceWork::job:          openingDevices_.store(true); break;
        case DeviceWork::outputChange: changingDevice_.store(true); break;
        case DeviceWork::inputPick:    inputPicks_.fetch_add(1); break;
    }
    return true;
}

bool AudioEngine::releaseDevices(DeviceWork work) {
    const juce::ScopedLock lock(deviceClaimLock_);
    switch (work) {
        case DeviceWork::job:          openingDevices_.store(false); break;
        case DeviceWork::outputChange: changingDevice_.store(false); break;
        case DeviceWork::inputPick:    inputPicks_.fetch_sub(1); break;
    }
    if (!inputsReopenPending_ || !claimDevices(DeviceWork::job)) return false;
    inputsReopenPending_ = false;
    return true;
}

bool AudioEngine::startDeviceJob(DeviceJob job) {
    if (!claimDevices(DeviceWork::job)) return false;
    launchDeviceJob(std::move(job));
    return true;
}

void AudioEngine::launchDeviceJob(DeviceJob job) {
    // Errors and the finished flag stay until the UI reads them: an input
    // reopen can start right behind a pass whose result is still unread.
    deviceOpenProgress_.store(0);
    deviceOpenTotal_.store(0);
    clearDeviceOpens();

    const juce::ScopedLock lock(deviceClaimLock_);
    // The previous run has released its claim, so there is nothing to wait for.
    if (deviceOpenThread_ != nullptr) deviceOpenThread_->stopThread(2000);
    deviceOpenThread_ = std::make_unique<DeviceOpenThread>(
        [this, job = std::move(job)](const std::function<bool()>& shouldExit) {
            job(shouldExit);
            for (;;) {
                clearDeviceOpens();
                // Published before the claim ends: the UI reads it after that.
                deviceOpenFinished_.store(true, std::memory_order_release);
                if (!releaseDevices(DeviceWork::job)) return;
                if (!shouldExit()) prepareInputs();
            }
        });
    deviceOpenThread_->startThread();
}

void AudioEngine::reopenInputsAsync() {
    // The channel state already holds the new mapping; this only reopens the
    // shared capture (or widens it) for it. A capture open is a driver call
    // that can block for seconds, so it runs on the device worker. While the
    // devices are in use, whoever holds them runs this pass at the end.
    {
        const juce::ScopedLock lock(deviceClaimLock_);
        if (!claimDevices(DeviceWork::job)) {
            inputsReopenPending_ = true;
            return;
        }
    }
    launchDeviceJob([this](const auto&) { prepareInputs(); });
}

void AudioEngine::openStripsDevicesAsync() {
    interruptRecordingForReload();
    startDeviceJob([this](const std::function<bool()>& shouldExit) {
        openStripsDevicesNow(shouldExit, /*forceInputs=*/false,
                             /*allowClockReopenOnMessageThread=*/false);
    });
}

void AudioEngine::openStripsDevicesNow(const std::function<bool()>& shouldExit, bool forceInputs,
                                       bool allowClockReopenOnMessageThread) {
    // Exactly one pass. A device that refuses is reported and left silent
    // instead of being retried with another type, rate, or buffer size.
    juce::Logger::writeToLog("audio: opening devices");
    const auto errors = openAllDevicesPass(shouldExit, forceInputs,
                                           allowClockReopenOnMessageThread);
    modeCacheBypass_.store(false, std::memory_order_relaxed);
    juce::Logger::writeToLog(errors.isNotEmpty() ? "audio: devices open with errors\n" + errors
                                                 : juce::String("audio: devices open"));

    const juce::ScopedLock lock(deviceOpenErrorsLock_);
    deviceOpenErrors_ = errors;
}

void AudioEngine::stopDeviceOpenThread() {
    {
        const juce::ScopedLock lock(deviceClaimLock_);
        devicesShutDown_ = true;
        if (deviceOpenThread_ != nullptr) deviceOpenThread_->signalThreadShouldExit();
    }
    // Device workers marshal their teardown onto this thread. While this
    // thread is blocked joining them it cannot dispatch that work, so they
    // must close in place: waiting on a queue we are not pumping would
    // deadlock the shutdown.
    const bool joiningFromMessageThread = juce::MessageManager::existsAndIsCurrentThread();
    if (joiningFromMessageThread) DeviceThreading::setMessageThreadJoining(true);
    // Wait for an in-flight driver probe, on the worker or on the thread of a
    // device menu: the alternative is freeing the strips it is still reading.
    for (;; juce::Thread::sleep(5)) {
        const juce::ScopedLock lock(deviceClaimLock_);
        if (!isOpeningDevices()) break;
    }
    if (deviceOpenThread_ != nullptr) deviceOpenThread_->stopThread(-1);
    deviceOpenThread_.reset();
    if (joiningFromMessageThread) DeviceThreading::setMessageThreadJoining(false);
}

juce::String AudioEngine::takeDeviceOpenErrors() {
    const juce::ScopedLock lock(deviceOpenErrorsLock_);
    auto errors = deviceOpenErrors_;
    deviceOpenErrors_.clear();
    return errors;
}

void AudioEngine::beginDeviceOpen(const juce::String& label) {
    const juce::ScopedLock lock(deviceOpenActiveLock_);
    deviceOpenActive_.push_back({label, juce::Time::getMillisecondCounter()});
}

void AudioEngine::endDeviceOpen(const juce::String& label) {
    const juce::ScopedLock lock(deviceOpenActiveLock_);
    const auto it = std::find_if(deviceOpenActive_.begin(), deviceOpenActive_.end(),
                                 [&label](const ActiveDeviceOpen& open) {
                                     return open.label == label;
                                 });
    if (it != deviceOpenActive_.end()) deviceOpenActive_.erase(it);
}

void AudioEngine::clearDeviceOpens() {
    const juce::ScopedLock lock(deviceOpenActiveLock_);
    deviceOpenActive_.clear();
}

juce::String AudioEngine::getDeviceOpenStatus() const {
    const juce::ScopedLock lock(deviceOpenActiveLock_);
    if (deviceOpenActive_.empty()) return {};

    // The toolbar polls at 4 Hz: the elapsed time makes a slow endpoint
    // visible instead of leaving the same label on screen.
    auto describe = [](const ActiveDeviceOpen& open) {
        const auto elapsed = (juce::uint32) (juce::Time::getMillisecondCounter()
                                             - open.startedMs);
        return open.label + " (" + juce::String(elapsed / 1000.0, 1) + " s)";
    };

    if (deviceOpenActive_.size() == 1) return "opening " + describe(deviceOpenActive_.front());

    // The clock and every strip start together; say so instead of showing one.
    const auto count = (int) deviceOpenActive_.size();
    juce::String text = "opening " + juce::String(count) + " endpoints in parallel: "
                      + describe(deviceOpenActive_[0]) + ", " + describe(deviceOpenActive_[1]);
    if (count > 2) text << " (+" + juce::String(count - 2) + " more)";
    return text;
}

std::vector<AudioEngine::DeviceOpenResult> AudioEngine::getLastDeviceOpenResults() const {
    const juce::ScopedLock lock(deviceOpenResultsLock_);
    return lastDeviceOpenResults_;
}

juce::String AudioEngine::getClockOutputDeviceName() const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& output : outputs) {
        if (output->id == clockOutputId) return output->outputDeviceName;
    }
    return {};
}

bool AudioEngine::isClockOutput(std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    return outputId != 0 && clockOutputId == outputId;
}

AudioEngine::DeviceSettings AudioEngine::getDeviceSettings() const {
    DeviceSettings settings;
    settings.inputBuffer = requestedInputBufferSize_.load();
    settings.outputBuffer = requestedOutputBufferSize_;
    settings.latencyTuningOptIn = latencyTuningOptIn_.load();
    settings.lowLatencyInput = lowLatencyInput_.load();
    settings.preferExclusive = preferExclusive_.load();
    settings.lowLatencyOutputs = lowLatencyOutputs_.load();
    settings.minimalClockFifo = minimalClockFifo_.load();
    settings.fullDuplexInput = fullDuplexInput_.load();
    settings.wasapiProbeCapEnabled = wasapiProbeCapEnabled_.load();
    settings.wasapiProbeCapChannels = wasapiProbeCapChannels_.load();
    settings.autoReloadDevices = autoReloadDevices_.load();
    settings.slicedRender = slicedRender_.load();
    settings.nonFiniteScrub = nonFiniteScrub_.load();
    settings.healthReload = healthReload_.load();
    settings.healthYellowUnderrunsPerMinute =
        healthYellowUnderrunsPerMinute_.load();
    settings.healthRedUnderrunsPerMinute =
        healthRedUnderrunsPerMinute_.load();
    settings.healthPinnedToEdgeMs = healthPinnedToEdgeMs_.load();
    settings.rackThumbnailFps = rackThumbnailFps_.load();
    settings.latencyCompensation = latencyCompensation_.load();
    settings.watchedDevices = getWatchedDevices();
    return settings;
}

void AudioEngine::setAutoReloadDevices(bool enabled) {
    autoReloadDevices_.store(enabled);
    bumpStructureRevision();
}

void AudioEngine::setWatchedDevices(const std::vector<pluginrack::WatchedDevice>& devices) {
    const juce::ScopedLock lock(watchedDevicesLock_);
    watchedDevices_ = devices;
    bumpStructureRevision();
}

std::vector<pluginrack::WatchedDevice> AudioEngine::getWatchedDevices() const {
    const juce::ScopedLock lock(watchedDevicesLock_);
    return watchedDevices_;
}

void AudioEngine::pruneWatchedDevices() {
    const juce::ScopedLock lock(stateLock);
    const juce::ScopedLock watchedLock(watchedDevicesLock_);
    const auto exists = [&](const pluginrack::WatchedDevice& device) {
        if (device.isInput) {
            return std::any_of(channels.begin(), channels.end(),
                               [&](const auto& channel) { return channel->id == device.stripId; });
        }
        return std::any_of(outputs.begin(), outputs.end(),
                           [&](const auto& output) { return output->id == device.stripId; });
    };
    const auto before = watchedDevices_.size();
    std::erase_if(watchedDevices_, [&](const auto& device) { return !exists(device); });
    if (watchedDevices_.size() != before) bumpStructureRevision();
}

pluginrack::StreamHealth AudioEngine::getChannelHealth(std::uint32_t channelId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (channel->id != channelId) continue;
        if (channel->input == nullptr) return pluginrack::StreamHealth::Green;
        return channel->input->healthState();
    }
    return pluginrack::StreamHealth::Green;
}

pluginrack::StreamHealth AudioEngine::getOutputHealth(std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& output : outputs) {
        if (output->id != outputId) continue;
        if (output->output == nullptr) return pluginrack::StreamHealth::Green;
        return output->output->healthState();
    }
    return pluginrack::StreamHealth::Green;
}

AudioEngine::SupportSnapshot AudioEngine::getSupportSnapshot() const {
    SupportSnapshot snapshot;
    const juce::ScopedLock lock(stateLock);
    const auto note = [&snapshot](pluginrack::StreamHealth health) {
        switch (health) {
            case pluginrack::StreamHealth::Green: ++snapshot.streamsGreen; break;
            case pluginrack::StreamHealth::Yellow: ++snapshot.streamsYellow; break;
            case pluginrack::StreamHealth::Red: ++snapshot.streamsRed; break;
        }
    };
    for (const auto& channel : channels) {
        ++snapshot.channels;
        snapshot.inserts += static_cast<int>(channel->inserts.size());
        note(channel->input != nullptr ? channel->input->healthState()
                                       : pluginrack::StreamHealth::Green);
    }
    for (const auto& output : outputs) {
        ++snapshot.outputs;
        snapshot.inserts += static_cast<int>(output->inserts.size());
        note(output->output != nullptr ? output->output->healthState()
                                       : pluginrack::StreamHealth::Green);
    }
    return snapshot;
}

pluginrack::StreamHealthThresholds AudioEngine::getHealthThresholds() const {
    pluginrack::StreamHealthThresholds thresholds;
    thresholds.yellowUnderrunsPerMinute = healthYellowUnderrunsPerMinute_.load();
    thresholds.redUnderrunsPerMinute = healthRedUnderrunsPerMinute_.load();
    thresholds.pinnedToEdgeMs = healthPinnedToEdgeMs_.load();
    return thresholds;
}

std::optional<pluginrack::EndpointCapabilities> AudioEngine::cachedCapabilities(
    const juce::String& endpoint) const {
    if (endpoint.isEmpty()) return std::nullopt;
    const juce::ScopedLock lock(deviceCacheLock_);
    return deviceCache_.lookupUsable(endpoint.toStdString(),
                                     juce::Time::currentTimeMillis());
}

juce::String AudioEngine::lookupBackendHint(const juce::String& endpoint, bool wantInput) const {
    if (endpoint.isEmpty() || isSystemDefaultName(endpoint) || isSilentDeviceName(endpoint))
        return {};

    if (modeCacheBypass_.load(std::memory_order_relaxed))
        return {};

    std::optional<pluginrack::EndpointCapabilities> entry;
    {
        const juce::ScopedLock lock(deviceCacheLock_);
        entry = deviceCache_.lookupUsable(endpoint.toStdString(),
                                          juce::Time::currentTimeMillis());
    }
    if (!entry.has_value())
        return {};

    const bool matchesDirection = wantInput ? (entry->inputChannels > 0)
                                            : (entry->outputChannels > 0);
    if (!matchesDirection)
        return {};

    const auto mapped = pluginrack::deviceTypeNameForCacheMode(entry->mode);
    if (mapped.empty())
        return {};

    return juce::String(mapped.data(), static_cast<int>(mapped.size()));
}

void AudioEngine::applyHealthThresholdsToStreams() {
    const auto thresholds = getHealthThresholds();
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (channel->input != nullptr) channel->input->setHealthThresholds(thresholds);
    }
    for (const auto& output : outputs) {
        if (output->output != nullptr) output->output->setHealthThresholds(thresholds);
    }
}

AudioEngine::DeviceState AudioEngine::getChannelDeviceState(std::uint32_t channelId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (channel->id == channelId) {
            juce::String type;
            if (channel->input != nullptr) {
                type = channel->input->getActiveDeviceType();
            } else if (channel->duplexInput.get()) {
                // Fed by the clock's callback: that is the device's backend.
                for (const auto& o : outputs) {
                    if (o->id == clockOutputId) {
                        type = o->outputDeviceType;
                        break;
                    }
                }
            }
            return {channel->inputDeviceName, channel->inputError,
                    channel->input != nullptr ? channel->input->availableInputCount()
                                              : channel->duplexInputChannels,
                    type};
        }
    }
    return {};
}

AudioEngine::DeviceState AudioEngine::getOutputDeviceState(std::uint32_t outputId) const {
    const juce::ScopedLock lock(stateLock);
    for (const auto& output : outputs) {
        if (output->id == outputId)
            return {output->outputDeviceName, output->outputError, 0, output->outputDeviceType};
    }
    return {};
}

std::vector<std::pair<juce::String, juce::String>> AudioEngine::getDeviceErrors() const {
    std::vector<std::pair<juce::String, juce::String>> errors;
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (channel->inputError.isNotEmpty())
            errors.emplace_back(channel->name, channel->inputError);
    }
    for (const auto& output : outputs) {
        if (output->outputError.isNotEmpty())
            errors.emplace_back(output->name, output->outputError);
    }
    return errors;
}

std::vector<juce::String> AudioEngine::getAssignedInputDeviceNames() const {
    std::vector<juce::String> names;
    const juce::ScopedLock lock(stateLock);
    for (const auto& channel : channels) {
        if (channel->input == nullptr || channel->inputDeviceName.isEmpty())
            continue;
        if (std::find(names.begin(), names.end(), channel->inputDeviceName) == names.end())
            names.push_back(channel->inputDeviceName);
    }
    return names;
}

void AudioEngine::markOutputsForReopen() {
    const juce::ScopedLock lock(stateLock);
    for (const auto& output : outputs)
        if (output->output != nullptr) output->output->markForReopen();
}

void AudioEngine::applySettingsValues(const DeviceSettings& settings) {
    const auto openedLike = [this] {
        const auto reopens = [](pluginrack::LatencyTuningOption option) {
            return pluginrack::latencyTuningOptionReopensOutputs(option, kWindowsDeviceModes);
        };
        return std::array{
            reopens(pluginrack::LatencyTuningOption::PreferExclusive) && preferExclusive_.load(),
            reopens(pluginrack::LatencyTuningOption::LowLatencyOutputs) && lowLatencyOutputs_.load(),
            reopens(pluginrack::LatencyTuningOption::FullDuplexInput) && fullDuplexInput_.load()};
    };
    const auto before = openedLike();
    requestedInputBufferSize_.store(settings.inputBuffer);
    requestedOutputBufferSize_ = settings.outputBuffer;
    latencyTuningOptIn_.store(settings.latencyTuningOptIn);
    lowLatencyInput_.store(settings.latencyTuningOptIn && settings.lowLatencyInput);
    preferExclusive_.store(settings.latencyTuningOptIn && settings.preferExclusive);
    lowLatencyOutputs_.store(settings.latencyTuningOptIn && settings.lowLatencyOutputs);
    minimalClockFifo_.store(settings.latencyTuningOptIn && settings.minimalClockFifo);
    fullDuplexInput_.store(settings.latencyTuningOptIn && settings.fullDuplexInput);
    if (openedLike() != before) markOutputsForReopen();
    wasapiProbeCapEnabled_.store(settings.wasapiProbeCapEnabled);
    wasapiProbeCapChannels_.store(settings.wasapiProbeCapChannels);
    audioengine_detail::setWasapiProbeCapEnvironment(settings.wasapiProbeCapEnabled,
                                 settings.wasapiProbeCapChannels);
    autoReloadDevices_.store(settings.autoReloadDevices);
    slicedRender_.store(settings.slicedRender);
    nonFiniteScrub_.store(settings.nonFiniteScrub);
    healthReload_.store(settings.healthReload);
    healthYellowUnderrunsPerMinute_.store(settings.healthYellowUnderrunsPerMinute);
    healthRedUnderrunsPerMinute_.store(settings.healthRedUnderrunsPerMinute);
    healthPinnedToEdgeMs_.store(settings.healthPinnedToEdgeMs);
    applyHealthThresholdsToStreams();
    if (settings.rackThumbnailFps > 0) rackThumbnailFps_.store(settings.rackThumbnailFps);
    // Older scenes carry no value: leave the live switch exactly as it is.
    if (settings.latencyCompensation.has_value())
        latencyCompensation_.store(*settings.latencyCompensation);
    // Buffer and stream-mode changes replace every device, so a measurement
    // taken against the old configuration is no longer true.
    resetLatencyMeasurement();
}

void AudioEngine::applyDeviceSettings(const DeviceSettings& settings) {
    if (isOpeningDevices()) return;
    interruptRecordingForReload();
    applySettingsValues(settings);
    setWatchedDevices(settings.watchedDevices);
    // A user-initiated apply must re-probe the mode: the cached answer is only
    // trusted by the automatic startup pass.
    modeCacheBypass_.store(true, std::memory_order_relaxed);
    startDeviceJob([this](const std::function<bool()>& shouldExit) {
        openStripsDevicesNow(shouldExit, /*forceInputs=*/true,
                             /*allowClockReopenOnMessageThread=*/true);
    });
}

void AudioEngine::setLatencyOption(LatencyOption option, bool enabled) {
    auto settings = getDeviceSettings();
    switch (option) {
        case LatencyOption::LowLatencyInput:   settings.lowLatencyInput = enabled; break;
        case LatencyOption::PreferExclusive:   settings.preferExclusive = enabled; break;
        case LatencyOption::LowLatencyOutputs: settings.lowLatencyOutputs = enabled; break;
        case LatencyOption::MinimalClockFifo:  settings.minimalClockFifo = enabled; break;
        case LatencyOption::FullDuplexInput:   settings.fullDuplexInput = enabled; break;
    }
    settings.latencyTuningOptIn = settings.lowLatencyInput
                               || settings.preferExclusive
                               || settings.lowLatencyOutputs
                               || settings.minimalClockFifo
                               || settings.fullDuplexInput;
    applyDeviceSettings(settings);
}

void AudioEngine::reloadAllDevicesAsync() {
    if (isOpeningDevices()) return;
    markOutputsForReopen();
    applyDeviceSettings(getDeviceSettings());
}

std::vector<AudioEngine::ReloadableDevice> AudioEngine::getReloadableDevices() const {
    std::vector<ReloadableDevice> devices;
    const juce::ScopedLock lock(stateLock);
    for (const auto& output : outputs) {
        if (output->outputDeviceName.isNotEmpty()
            && !isSilentDeviceName(output->outputDeviceName)) {
            devices.push_back({"Output  " + output->name + "  -  " + output->outputDeviceName,
                               output->outputDeviceName, output->id, false});
        }
    }
    std::set<juce::String> seenInputs;
    for (const auto& channel : channels) {
        if (channel->inputDeviceName.isNotEmpty()
            && !isSilentDeviceName(channel->inputDeviceName)
            && seenInputs.insert(channel->inputDeviceName).second) {
            devices.push_back({"Input  " + channel->name + "  -  " + channel->inputDeviceName,
                               channel->inputDeviceName, channel->id, true});
        }
    }
    return devices;
}

bool AudioEngine::isDeviceWatched(const ReloadableDevice& device) const {
    const auto watched = getWatchedDevices();
    const auto isEntry = [&](std::uint32_t stripId) {
        return std::any_of(watched.begin(), watched.end(), [&](const auto& entry) {
            return entry.isInput == device.isInput && entry.stripId == stripId;
        });
    };
    if (!device.isInput) return isEntry(device.stripId);
    const juce::ScopedLock lock(stateLock);
    return std::any_of(channels.begin(), channels.end(), [&](const auto& channel) {
        return channel->inputDeviceName == device.deviceName && isEntry(channel->id);
    });
}

void AudioEngine::pollAutoReload(std::uint32_t nowMs) {
    if (!getAutoReloadDevices()) {
        autoReloads_.clear();
        return;
    }
    if (isOpeningDevices() || getWatchedDevices().empty()) return;
    for (const auto& device : getReloadableDevices()) {
        if (!isDeviceWatched(device)) continue;
        const auto health = !getHealthReloadDevices() ? pluginrack::StreamHealth::Green
                            : device.isInput          ? getChannelHealth(device.stripId)
                                                      : getOutputHealth(device.stripId);
        const bool error = (device.isInput ? getChannelDeviceState(device.stripId)
                                           : getOutputDeviceState(device.stripId))
                               .error.isNotEmpty();
        auto& retry = autoReloads_[device.isInput ? "in " + device.deviceName
                                                  : "out " + juce::String((int) device.stripId)];
        if (!retry.due(error, health, nowMs)) continue;

        // A device that is not installed cannot be reopened. Skip it without
        // spending one of the bounded rounds, so re-plugging it retries at once.
        const auto present = device.isInput ? getAvailableInputDevices() : getAvailableOutputDevices();
        if (!present.isEmpty() && present.indexOf(device.deviceName, true) < 0
            && !isSystemDefaultName(device.deviceName) && !isSilentDeviceName(device.deviceName))
            continue;

        // One at a time: the engine would refuse a second job meanwhile.
        retry.started(nowMs);
        reloadDevicesAsync({device});
        return;
    }
}

void AudioEngine::reloadDeviceAsync(const ReloadableDevice& device) {
    reloadDevicesAsync({device});
}

void AudioEngine::reloadDevicesAsync(const std::vector<ReloadableDevice>& devices) {
    if (devices.empty()) return;
    // A background reclaim retry must not disturb the visible latency readout
    // or the opening banner; only user-visible reloads reset that state.
    bool anyVisible = false;
    for (const auto& device : devices) {
        if (!device.quiet) {
            anyVisible = true;
            break;
        }
    }
    if (anyVisible) resetLatencyMeasurement();
    startDeviceJob([this, devices](const std::function<bool()>& shouldExit) {
        DeviceCacheBatchGuard cacheBatch(*this);
        // A single-device Reload is an explicit request too: re-probe the mode
        // instead of trusting the cached answer, like Reload All does.
        modeCacheBypass_.store(true, std::memory_order_relaxed);
        deviceOpenTotal_.store((int) devices.size());
        deviceOpenProgress_.store(0);
        juce::StringArray failures;

        if (devices.size() <= 1) {
            for (const auto& device : devices) {
                if (shouldExit()) break;
                // An endpoint the enumeration says is gone cannot open: the
                // driver call would sit there for up to kDeviceOpenTimeoutMs.
                // An empty list means enumeration failed, so try anyway.
                const auto present = device.isInput ? getAvailableInputDevices()
                                                    : getAvailableOutputDevices();
                if (!present.isEmpty() && present.indexOf(device.deviceName, true) < 0
                    && !isSystemDefaultName(device.deviceName)
                    && !isSilentDeviceName(device.deviceName)) {
                    if (!device.quiet)
                        failures.add(device.label + ": " + kNoSuchDevice + device.deviceName);
                    deviceOpenProgress_.fetch_add(1);
                    continue;
                }
                const auto status = "reloading " + device.label;
                if (!device.quiet) beginDeviceOpen(status);
                // Single attempt: a device that refuses stays silent and is
                // reported, instead of being retried with a 400 ms pause.
                const auto error = device.isInput
                                       ? setChannelInputDeviceImpl(device.stripId, device.deviceName,
                                                                   /*forceReopen=*/true)
                                       : setOutputDeviceImpl(device.stripId, device.deviceName,
                                                             currentSampleRate, /*forceReopen=*/true);
                if (!device.quiet) endDeviceOpen(status);
                if (error.isNotEmpty() && !device.quiet)
                    failures.add(device.label + ": " + error);
                deviceOpenProgress_.fetch_add(1);
            }
        } else {
            std::vector<std::size_t> outputIndices;
            std::vector<std::size_t> inputIndices;
            outputIndices.reserve(devices.size());
            inputIndices.reserve(devices.size());
            for (std::size_t i = 0; i < devices.size(); ++i) {
                if (devices[i].isInput)
                    inputIndices.push_back(i);
                else
                    outputIndices.push_back(i);
            }

            const auto asioNames = DeviceEnumeration::asioDevices();
            juce::String clockName;
            double openRate = 48000.0;
            {
                const juce::ScopedLock sl(stateLock);
                openRate = currentSampleRate;
                for (const auto idx : outputIndices) {
                    if (devices[idx].stripId == clockOutputId) {
                        clockName = devices[idx].deviceName;
                        break;
                    }
                }
                if (clockName.isEmpty() && !outputIndices.empty()) {
                    for (const auto& output : outputs) {
                        if (output->id == clockOutputId
                            && output->outputDeviceName.isNotEmpty()
                            && !isSilentDeviceName(output->outputDeviceName)) {
                            clockName = output->outputDeviceName;
                            break;
                        }
                    }
                    if (clockName.isEmpty())
                        clockName = devices[outputIndices.front()].deviceName;
                }
            }

            const bool anyAsioOutput = std::any_of(
                outputIndices.begin(), outputIndices.end(),
                [&](std::size_t idx) { return asioNames.contains(devices[idx].deviceName); });
            const bool defaultMayBeAsio = !asioNames.isEmpty() && isSystemDefaultName(clockName);

            std::vector<std::size_t> parallelOutputIndices;
            std::vector<std::size_t> asioOutputIndices;
            for (const auto idx : outputIndices) {
                const auto& name = devices[idx].deviceName;
                if (asioNames.contains(name)
                    || (!asioNames.isEmpty() && isSystemDefaultName(name))) {
                    asioOutputIndices.push_back(idx);
                } else {
                    parallelOutputIndices.push_back(idx);
                }
            }

            std::vector<std::size_t> independentInputIndices;
            std::vector<std::size_t> dependentInputIndices;
            independentInputIndices.reserve(inputIndices.size());
            dependentInputIndices.reserve(inputIndices.size());
            if (outputIndices.empty()) {
                independentInputIndices = inputIndices;
            } else {
                const auto clockNameStd = clockName.toStdString();
                for (const auto idx : inputIndices) {
                    const auto& inputName = devices[idx].deviceName;
                    const bool inputIsAsio = asioNames.contains(inputName);
                    const bool inputIsSystemDefault = isSystemDefaultName(inputName);
                    if (pluginrack::inputDependsOnClockPass(
                            inputName.toStdString(), clockNameStd, inputIsAsio,
                            inputIsSystemDefault, anyAsioOutput, defaultMayBeAsio)) {
                        dependentInputIndices.push_back(idx);
                    } else {
                        independentInputIndices.push_back(idx);
                    }
                }
            }

            struct ReloadProbe {
                std::shared_ptr<DeviceOpenDeadline> deadline = std::make_shared<DeviceOpenDeadline>();
                std::atomic<bool> done{false};
                juce::WaitableEvent finished{true};
                std::atomic<bool> progressCounted{false};
                juce::String status, result, endpoint;
                std::uint32_t stripId = 0;
                std::size_t resultIndex = 0;
                juce::uint32 startedMs = 0;
                bool isInput = false;
                std::thread thread;
            };

            std::vector<juce::String> results(devices.size());

            auto launchProbe = [this, shouldExit, &devices](
                                   std::size_t idx, double rate,
                                   std::vector<std::shared_ptr<ReloadProbe>>& probes) {
                const auto& device = devices[idx];
                auto probe = std::make_shared<ReloadProbe>();
                probe->endpoint = device.deviceName;
                probe->stripId = device.stripId;
                probe->resultIndex = idx;
                probe->isInput = device.isInput;
                probe->status = "reloading " + device.label;
                probe->startedMs = juce::Time::getMillisecondCounter();
                probes.push_back(probe);
                probe->thread = std::thread([this, shouldExit, probe, device, rate] {
                    if (shouldExit()) {
                        probe->done.store(true, std::memory_order_release);
                        probe->finished.signal();
                        return;
                    }
                   #if JUCE_WINDOWS
                    const auto comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                   #endif
                    // Same fail-fast as the open pass: only call the driver
                    // for an endpoint the enumeration still lists.
                    const auto present = device.isInput ? getAvailableInputDevices()
                                                        : getAvailableOutputDevices();
                    const bool absent = !present.isEmpty()
                                        && present.indexOf(device.deviceName, true) < 0
                                        && !isSystemDefaultName(device.deviceName)
                                        && !isSilentDeviceName(device.deviceName);
                    if (absent) {
                        probe->result = kNoSuchDevice + device.deviceName;
                    } else {
                        if (!device.quiet) beginDeviceOpen(probe->status);
                        probe->result = device.isInput
                                            ? setChannelInputDeviceImpl(device.stripId, device.deviceName,
                                                                        /*forceReopen=*/true, rate,
                                                                        probe->deadline)
                                            : setOutputDeviceImpl(device.stripId, device.deviceName,
                                                                  rate, /*forceReopen=*/true,
                                                                  probe->deadline);
                        if (!device.quiet) endDeviceOpen(probe->status);
                    }
                    if (!probe->progressCounted.exchange(true))
                        deviceOpenProgress_.fetch_add(1);
                    probe->done.store(true, std::memory_order_release);
                    probe->finished.signal();
                   #if JUCE_WINDOWS
                    if (SUCCEEDED(comResult)) CoUninitialize();
                   #endif
                });
            };

            auto settleProbes = [this, &results](std::vector<std::shared_ptr<ReloadProbe>>& probes) {
                for (auto& probePtr : probes) {
                    auto& probe = *probePtr;
                    while (!probe.done.load(std::memory_order_acquire)) {
                        const auto elapsed = (juce::uint32) (juce::Time::getMillisecondCounter()
                                                             - probe.startedMs);
                        if (elapsed >= (juce::uint32) kDeviceOpenTimeoutMs) break;
                        probe.finished.wait(static_cast<int>(juce::jmin<juce::uint32>(
                            50, (juce::uint32) kDeviceOpenTimeoutMs - elapsed)));
                    }

                    if (!probe.done.load(std::memory_order_acquire)) {
                        probe.deadline->cancel();
                    }
                    probe.thread.join();
                    const auto resultIdx = probe.resultIndex;
                    results[resultIdx] = probe.result;
                    const bool timedOut = probe.deadline->timedOut()
                                          && results[resultIdx].isNotEmpty();
                    if (timedOut) {
                        juce::Logger::writeToLog(
                            "device: reload timeout endpoint=\"" + probe.endpoint + "\" role="
                            + (probe.isInput ? "input" : "output") + " after_ms="
                            + juce::String(kDeviceOpenTimeoutMs));
                        const juce::ScopedLock sl(stateLock);
                        if (probe.isInput) {
                            if (auto* channel = findChannel(probe.stripId))
                                channel->inputError = results[resultIdx];
                        } else if (auto* output = findOutput(probe.stripId)) {
                            output->outputError = results[resultIdx];
                        }
                    }
                    if (!probe.progressCounted.exchange(true))
                        deviceOpenProgress_.fetch_add(1);
                }
            };

            std::vector<std::shared_ptr<ReloadProbe>> outputProbes;
            std::vector<std::shared_ptr<ReloadProbe>> independentInputProbes;
            std::vector<std::shared_ptr<ReloadProbe>> dependentInputProbes;

            if (!shouldExit()) {
                for (const auto idx : parallelOutputIndices)
                    launchProbe(idx, openRate, outputProbes);
                for (const auto idx : independentInputIndices)
                    launchProbe(idx, openRate, independentInputProbes);
                // Serialize ASIO outputs so single-client drivers never contend
                // while non-ASIO outputs and independent inputs probe in parallel.
                for (const auto idx : asioOutputIndices) {
                    if (shouldExit()) break;
                    std::vector<std::shared_ptr<ReloadProbe>> singleAsio;
                    launchProbe(idx, openRate, singleAsio);
                    settleProbes(singleAsio);
                }
            }
            settleProbes(outputProbes);

            if (!dependentInputIndices.empty() && !shouldExit()) {
                {
                    const juce::ScopedLock sl(stateLock);
                    openRate = currentSampleRate;
                }
                for (const auto idx : dependentInputIndices)
                    launchProbe(idx, openRate, dependentInputProbes);
            }
            settleProbes(independentInputProbes);
            settleProbes(dependentInputProbes);

            for (std::size_t i = 0; i < devices.size(); ++i) {
                if (results[i].isNotEmpty() && !devices[i].quiet)
                    failures.add(devices[i].label + ": " + results[i]);
            }
        }

        // A failed clock reload closes the old stream before trying the new
        // endpoint. Hand the render role to a live output or the internal
        // clock now, so the other devices do not stay silent until the next UI
        // availability poll.
        checkClockHealth();
        modeCacheBypass_.store(false, std::memory_order_relaxed);
        if (failures.isEmpty())
            juce::Logger::writeToLog("audio: reloaded " + juce::String((int) devices.size())
                                     + " device(s)");
        else
            juce::Logger::writeToLog("audio: reload failed\n" + failures.joinIntoString("\n"));
        const juce::ScopedLock lock(deviceOpenErrorsLock_);
        deviceOpenErrors_ = failures.joinIntoString("\n");
    });
}

juce::String AudioEngine::openAllDevicesPass(const std::function<bool()>& shouldExit,
                                             bool forceInputs,
                                             bool allowClockReopenOnMessageThread) {
    DeviceCacheBatchGuard cacheBatch(*this);
    struct Request {
        std::uint32_t id = 0;
        juce::String name;
        // Strip name, used for the progress line and the error text so the
        // user can see which strip a device belongs to.
        juce::String label;
    };

    // Snapshot the assignments under stateLock. Structural mutators bail out
    // while openingDevices_ is set, so the strips stay valid for this run.
    std::vector<Request> outputsWanted, inputsWanted;
    double openRate = 48000.0;
    // Index of the clock in outputsWanted: normally the first strip, or the
    // carried live clock a scene restore kept. Set under stateLock below.
    std::size_t clockRequestIdx = 0;
    {
        const juce::ScopedLock lock(stateLock);
        for (const auto& output : outputs) {
            if (output->outputDeviceName.isNotEmpty()
                && !isSilentDeviceName(output->outputDeviceName)) {
                outputsWanted.push_back({output->id, output->outputDeviceName, output->name});
            }
        }
        std::set<juce::String> seenInputs;
        for (const auto& channel : channels) {
            if (isSilentDeviceName(channel->inputDeviceName)) {
                continue;
            }
            // Channels sharing one device share one capture: open it once.
            if (seenInputs.insert(channel->inputDeviceName).second) {
                inputsWanted.push_back({channel->id, channel->inputDeviceName, channel->name});
            }
        }
        openRate = currentSampleRate;
        // Claim the clock role before the parallel open: the first output in
        // the strip list defines the engine rate, and no other stream may take
        // over. Reordering the strips and reloading moves the clock. A scene
        // restore may have carried a live clock into its strip: keep it (and
        // its FIFO) instead of moving the role and reopening a working device.
        clockRequestIdx = 0;
        if (!outputsWanted.empty()) {
            bool carriedClockAlive = false;
            for (const auto& output : outputs) {
                if (output->id == clockOutputId && output->output != nullptr
                    && output->output->getSampleRate() > 0.0) {
                    carriedClockAlive = true;
                    break;
                }
            }
            if (!carriedClockAlive) {
                clockOutputId = outputsWanted.front().id;
                // Pin the choice for the reclaim tick: only a reload may move it.
                preferredClockOutputId = clockOutputId;
            }
            for (std::size_t i = 0; i < outputsWanted.size(); ++i) {
                if (outputsWanted[i].id == clockOutputId) {
                    clockRequestIdx = i;
                    break;
                }
            }
        }
    }

    deviceOpenTotal_.store((int) (outputsWanted.size() + inputsWanted.size()));
    juce::String errors;

    // Open the clock first, on its own. ASIO is single-client:
    // an input probe that grabs the endpoint first makes the clock fail with
    // "No such device" while Force ASIO (which opens the clock synchronously
    // first) works. Releasing any separate capture on the clock device before
    // the clock reopens is what lets Apply do in one pass what Force ASIO did.
    if (!outputsWanted.empty())
        releaseDeviceInputsForClock(outputsWanted[clockRequestIdx].name);

    // Only inputs that share the clock endpoint or may contend with a
    // single-client ASIO output need to wait for the output pass to finish.
    // Independent WASAPI inputs probe in parallel with outputs so the slowest
    // endpoint — not their sum — sets startup time.
    std::vector<std::size_t> independentInputIndices;
    std::vector<std::size_t> dependentInputIndices;
    independentInputIndices.reserve(inputsWanted.size());
    dependentInputIndices.reserve(inputsWanted.size());
    if (outputsWanted.empty()) {
        for (std::size_t i = 0; i < inputsWanted.size(); ++i)
            independentInputIndices.push_back(i);
    } else {
        const auto& clockName = outputsWanted[clockRequestIdx].name;
        const auto clockNameStd = clockName.toStdString();
        const auto asioNames = DeviceEnumeration::asioDevices();
        // Any ASIO output is single-client, so an ASIO or System Default input
        // probe can block it — not only the clock. "System Default" resolves to
        // the first type that carries a device, which is ASIO when a driver is
        // installed: unknown means serialize.
        const bool anyAsioOutput = std::any_of(
            outputsWanted.begin(), outputsWanted.end(),
            [&asioNames](const Request& request) {
                return asioNames.contains(request.name);
            });
        const bool defaultMayBeAsio =
            !asioNames.isEmpty() && isSystemDefaultName(clockName);
        for (std::size_t i = 0; i < inputsWanted.size(); ++i) {
            const auto& inputName = inputsWanted[i].name;
            const auto inputNameStd = inputName.toStdString();
            const bool inputIsAsio = asioNames.contains(inputName);
            const bool inputIsSystemDefault = isSystemDefaultName(inputName);
            if (pluginrack::inputDependsOnClockPass(
                    inputNameStd, clockNameStd, inputIsAsio, inputIsSystemDefault,
                    anyAsioOutput, defaultMayBeAsio)) {
                dependentInputIndices.push_back(i);
            } else {
                independentInputIndices.push_back(i);
            }
        }
    }

    // One probe per endpoint. The supervisor waits until the absolute deadline
    // and then cancels a probe that has not committed; a probe that did commit
    // is joined, not detached, and its driver open is bounded inside the probe.
    struct Probe {
        std::shared_ptr<DeviceOpenDeadline> deadline = std::make_shared<DeviceOpenDeadline>();
        std::atomic<bool> done{false};
        juce::WaitableEvent finished{true};
        std::atomic<bool> progressCounted{false};
        juce::String status, result, endpoint, label;
        std::uint32_t stripId = 0;
        std::size_t resultIndex = 0;
        juce::uint32 startedMs = 0;
        int elapsedMs = 0;
        bool isInput = false;
        std::thread thread;
    };

    std::vector<DeviceOpenResult> summary;

    auto settleProbes = [this](std::vector<std::shared_ptr<Probe>>& probes,
                               std::vector<juce::String>& results,
                               std::vector<DeviceOpenResult>& outcomes) {
        for (std::size_t i = 0; i < probes.size(); ++i) {
            auto& probe = *probes[i];
            while (!probe.done.load(std::memory_order_acquire)) {
                const auto elapsed = (juce::uint32) (juce::Time::getMillisecondCounter()
                                                     - probe.startedMs);
                if (elapsed >= (juce::uint32) kDeviceOpenTimeoutMs) break;
                probe.finished.wait(static_cast<int>(juce::jmin<juce::uint32>(
                    50, (juce::uint32) kDeviceOpenTimeoutMs - elapsed)));
            }

            if (!probe.done.load(std::memory_order_acquire)) {
                // Cancel only a probe that has not committed to an install.
                // One that has is bounded inside its own driver open, so the
                // join below cannot outlive the pass.
                probe.deadline->cancel();
            }
            // Always join. Detaching could leave a worker that still commits
            // routing after this pass reported a timeout. A cancelled probe
            // returns at its install gate; a committed one runs its driver
            // open on a helper bounded by the same deadline.
            probe.thread.join();
            const auto resultIdx = probe.resultIndex;
            results[resultIdx] = probe.result;
            const bool timedOut = probe.deadline->timedOut()
                                  && results[resultIdx].isNotEmpty();
            if (timedOut) {
                juce::Logger::writeToLog(
                    "device: open timeout endpoint=\"" + probe.endpoint + "\" role="
                    + (probe.isInput ? "input" : "output") + " after_ms="
                    + juce::String(kDeviceOpenTimeoutMs));
                // Tell the strip why it is silent. A probe cancelled before
                // its install returns at the gate without writing engine state.
                const juce::ScopedLock sl(stateLock);
                if (probe.isInput) {
                    if (auto* channel = findChannel(probe.stripId))
                        channel->inputError = results[resultIdx];
                } else if (auto* output = findOutput(probe.stripId)) {
                    output->outputError = results[resultIdx];
                }
            }
            if (!probe.progressCounted.exchange(true))
                deviceOpenProgress_.fetch_add(1);

            DeviceOpenResult row;
            row.label = probe.label;
            row.endpoint = probe.endpoint;
            row.outcome = timedOut ? results[resultIdx]
                                   : (results[resultIdx].isEmpty()
                                          ? juce::String("opened")
                                          : "failed: " + results[resultIdx]);
            row.elapsedMs = timedOut ? kDeviceOpenTimeoutMs : probe.elapsedMs;
            row.timedOut = timedOut;
            outcomes.push_back(row);
        }
    };

    auto launchOutputs = [this, shouldExit, &outputsWanted](
                             double rate, std::vector<std::shared_ptr<Probe>>& probes) {
        for (std::size_t i = 0; i < outputsWanted.size(); ++i) {
            const auto& request = outputsWanted[i];
            auto probe = std::make_shared<Probe>();
            probe->endpoint = request.name;
            probe->label = request.label;
            probe->stripId = request.id;
            probe->resultIndex = i;
            probe->status = "output \"" + request.label + "\" - " + request.name;
            probe->startedMs = juce::Time::getMillisecondCounter();
            probes.push_back(probe);
            probe->thread = std::thread([this, shouldExit, probe, request, rate] {
                if (shouldExit()) {
                    probe->done.store(true, std::memory_order_release);
                    probe->finished.signal();
                    return;
                }
               #if JUCE_WINDOWS
                const auto comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
               #endif
                // A device the enumeration already says is gone cannot open;
                // calling the driver anyway costs up to kDeviceOpenTimeoutMs
                // inside a driver that waits for the endpoint. An empty list
                // means enumeration failed, so only a non-empty miss fails fast.
                const auto present = getAvailableOutputDevices();
                const bool absent = !present.isEmpty()
                                    && present.indexOf(request.name, true) < 0
                                    && !isSystemDefaultName(request.name)
                                    && !isSilentDeviceName(request.name);
                if (absent) {
                    probe->result = kNoSuchDevice + request.name;
                    // The opener would have written this on refusal; the strip
                    // must not stay green just because no driver call ran.
                    const juce::ScopedLock sl(stateLock);
                    if (auto* output = findOutput(request.id))
                        output->outputError = probe->result;
                } else {
                    beginDeviceOpen(probe->status);
                    probe->result = setOutputDeviceImpl(request.id, request.name, rate, false,
                                                        probe->deadline);
                    endDeviceOpen(probe->status);
                }
                probe->elapsedMs = (int) (juce::Time::getMillisecondCounter() - probe->startedMs);
                if (!probe->progressCounted.exchange(true))
                    deviceOpenProgress_.fetch_add(1);
                probe->done.store(true, std::memory_order_release);
                probe->finished.signal();
               #if JUCE_WINDOWS
                if (SUCCEEDED(comResult)) CoUninitialize();
               #endif
            });
        }
    };

    auto launchInputs = [this, shouldExit, &inputsWanted](
                            const std::vector<std::size_t>& indices,
                            double rate, bool force,
                            std::vector<std::shared_ptr<Probe>>& probes) {
        for (const auto idx : indices) {
            const auto& request = inputsWanted[idx];
            auto probe = std::make_shared<Probe>();
            probe->endpoint = request.name;
            probe->label = request.label;
            probe->stripId = request.id;
            probe->resultIndex = idx;
            probe->isInput = true;
            probe->status = "input \"" + request.label + "\" - " + request.name;
            probe->startedMs = juce::Time::getMillisecondCounter();
            probes.push_back(probe);
            probe->thread = std::thread([this, shouldExit, probe, request, rate, force] {
                if (shouldExit()) {
                    probe->done.store(true, std::memory_order_release);
                    probe->finished.signal();
                    return;
                }
               #if JUCE_WINDOWS
                const auto comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
               #endif
                // Same fail-fast as the output probe: a capture endpoint the
                // enumeration says is gone would otherwise sit in the driver
                // for up to kDeviceOpenTimeoutMs.
                const auto present = getAvailableInputDevices();
                // The loopback pseudo-devices (system tap, one per app) are
                // listed even when Windows enumeration failed, so a list made
                // only of them proves nothing.
                bool listUsable = false;
                for (const auto& listed : present)
                    if (!wasapiloopback::isLoopbackDeviceName(listed.toStdString()))
                        listUsable = true;
                // An app tap is never failed from the cached list: apps start
                // and stop between refreshes, and the opener rescans for them.
                const bool absent = listUsable
                                    && present.indexOf(request.name, true) < 0
                                    && !isSystemDefaultName(request.name)
                                    && !isSilentDeviceName(request.name)
                                    && !wasapiloopback::isLoopbackDeviceName(
                                           request.name.toStdString());
                if (absent) {
                    probe->result = kNoSuchDevice + request.name;
                    const juce::ScopedLock sl(stateLock);
                    for (auto& channel : channels)
                        if (channel->inputDeviceName == request.name)
                            channel->inputError = probe->result;
                } else {
                    beginDeviceOpen(probe->status);
                    probe->result = setChannelInputDeviceImpl(request.id, request.name, force,
                                                              rate, probe->deadline);
                    endDeviceOpen(probe->status);
                }
                probe->elapsedMs = (int) (juce::Time::getMillisecondCounter() - probe->startedMs);
                if (!probe->progressCounted.exchange(true))
                    deviceOpenProgress_.fetch_add(1);
                probe->done.store(true, std::memory_order_release);
                probe->finished.signal();
               #if JUCE_WINDOWS
                if (SUCCEEDED(comResult)) CoUninitialize();
               #endif
            });
        }
    };

    std::vector<juce::String> outputResults(outputsWanted.size());
    std::vector<juce::String> inputResults(inputsWanted.size());
    std::vector<std::shared_ptr<Probe>> outputProbes;
    std::vector<std::shared_ptr<Probe>> independentInputProbes;
    std::vector<std::shared_ptr<Probe>> dependentInputProbes;

    // Outputs start first, joined immediately by independent WASAPI inputs.
    // Inputs that share the clock endpoint or may contend with a single-client
    // ASIO output wait until outputs (and any clock retries) finish.
    if (!shouldExit()) {
        launchOutputs(openRate, outputProbes);
        if (!independentInputIndices.empty()) {
            launchInputs(independentInputIndices, openRate, forceInputs, independentInputProbes);
        }
    }
    settleProbes(outputProbes, outputResults, summary);

    // retryClockOpen: a single-client ASIO driver (M-Audio M-Track) keeps
    // refusing CoCreateInstance for a moment after the previous stream is
    // closed — JUCE only releases the driver when the old device object is
    // destroyed — and reports the bare "No such device" from loadDriver().
    // Retry the clock a bounded number of times before any input opens, which
    // is exactly the recovery pressing Force ASIO performs by hand.
    if (!shouldExit() && !outputResults.empty() && !outputsWanted.empty()) {
        const auto firstError = outputResults[clockRequestIdx];
        // One enumeration read serves the retry loop and the message-thread
        // reopen below: an endpoint that is not installed cannot be opened by
        // either, and calling the driver anyway is where the 20 s stall comes
        // from. "System Default" may resolve to ASIO, exactly as the input
        // ordering above already assumes.
        const auto& clockName = outputsWanted[clockRequestIdx].name;
        const auto asioNames = DeviceEnumeration::asioDevices();
        const auto presentOutputs = getAvailableOutputDevices();
        const bool clockIsAsio = asioNames.contains(clockName)
                                 || (!asioNames.isEmpty() && isSystemDefaultName(clockName));
        const bool clockPresent = presentOutputs.indexOf(clockName, true) >= 0
                                  || (isSystemDefaultName(clockName) && !presentOutputs.isEmpty());
        for (int attempt = 2;
             clockPresent && attempt <= kClockOpenAttempts
                 && outputResults[clockRequestIdx].isNotEmpty();
             ++attempt) {
            // Only a driver-busy refusal is worth retrying; a rejected buffer
            // size or a missing endpoint would fail the same way again.
            if (!audioengine_detail::isNoSuchDeviceError(outputResults[clockRequestIdx])) break;
            juce::Thread::sleep(kClockRetryDelayMs);
            const auto status = "output \"" + outputsWanted[clockRequestIdx].label + "\" - "
                              + outputsWanted[clockRequestIdx].name + " (retry "
                              + juce::String(attempt) + ")";
            beginDeviceOpen(status);
            const auto retryError = setOutputDeviceImpl(outputsWanted[clockRequestIdx].id,
                                                        outputsWanted[clockRequestIdx].name, openRate);
            endDeviceOpen(status);
            juce::Logger::writeToLog("audio: clock retry " + juce::String(attempt)
                                     + (retryError.isEmpty() ? juce::String(" ok")
                                                             : " failed: " + retryError));
            if (retryError.isEmpty()) outputResults[clockRequestIdx].clear();
        }

        // A single-client ASIO driver can keep refusing while the open runs on
        // this worker thread's throwaway COM apartment — retrying forever makes
        // no difference. Force ASIO succeeds because it opens from the message
        // thread, so a clock that is still refused is reopened there, which is
        // the same call on the same thread the user's workaround uses. The wait
        // is interruptible: quitting must not leave the message thread blocked
        // in stopDeviceOpenThread() while this worker waits for it to dispatch
        // the reopen.
        // The message-thread reopen is the ASIO single-client workaround, so it
        // runs only for a user-initiated pass, on an ASIO clock that is still
        // installed. A WASAPI endpoint that is simply gone cannot be fixed by
        // opening it on the message thread - that call is where the 20 s UI
        // freeze in the log comes from.
        if (!shouldExit() && outputResults[clockRequestIdx].isNotEmpty()
            && audioengine_detail::isNoSuchDeviceError(outputResults[clockRequestIdx])
            && allowClockReopenOnMessageThread && clockIsAsio && clockPresent
            && !juce::MessageManager::existsAndIsCurrentThread()) {
            struct ClockReopen {
                std::uint32_t id = 0;
                juce::String name;
                double rate = 0.0;
                juce::String result;
                juce::WaitableEvent done{false};
            };
            auto state = std::make_shared<ClockReopen>();
            state->id = outputsWanted[clockRequestIdx].id;
            state->name = outputsWanted[clockRequestIdx].name;
            state->rate = openRate;
            auto alive = prepareAliveToken_;
            juce::MessageManager::callAsync([this, alive, state] {
                if (!alive->load(std::memory_order_acquire)) {
                    state->done.signal();
                    return;
                }
                state->result = setOutputDeviceImpl(state->id, state->name, state->rate);
                state->done.signal();
            });
            while (!state->done.wait(100)) {
                if (shouldExit()) break;
            }
            if (!shouldExit()) {
                outputResults[clockRequestIdx] = state->result;
                juce::Logger::writeToLog("audio: clock reopened on the message thread: "
                                         + (outputResults[clockRequestIdx].isEmpty()
                                                ? juce::String("ok")
                                                : outputResults[clockRequestIdx]));
            }
        }
        if (outputResults[clockRequestIdx].isNotEmpty()) outputResults[clockRequestIdx] = firstError;
    }

    if (!dependentInputIndices.empty() && !shouldExit()) {
        // The clock just opened and may have negotiated a new rate; inputs
        // joined after it must follow that rate, not the pre-open snapshot.
        {
            const juce::ScopedLock sl(stateLock);
            openRate = currentSampleRate;
        }
        launchInputs(dependentInputIndices, openRate, forceInputs, dependentInputProbes);
    }
    settleProbes(independentInputProbes, inputResults, summary);
    settleProbes(dependentInputProbes, inputResults, summary);

    {
        const juce::ScopedLock lock(deviceOpenResultsLock_);
        lastDeviceOpenResults_ = std::move(summary);
    }

    // The saved clock endpoint can be gone (unplugged or disabled since the
    // scene was saved). Its refusal must not silence every other output:
    // promote a live one or fall back to the internal clock before reporting.
    const bool clockRecovered = checkClockHealth();

    // Every stream the new rig still needs was attempted exactly once, except
    // the ones the restore carried over: those already run at the wanted
    // format, so setOutputDeviceImpl leaves them alone. Report each refusal
    // against the strip it belongs to; the failing device is already closed
    // and silent.
    for (std::size_t i = 0; i < outputResults.size(); ++i) {
        if (outputResults[i].isEmpty()) continue;
        const auto label = "Output \"" + outputsWanted[i].label + "\" ("
                         + outputsWanted[i].name + ")";
        if (i == clockRequestIdx) {
            errors += label + " could not be opened as the clock";
            if (clockRecovered)
                errors += "; playback continues on " + getClockDescription();
            else
                errors += ", so nothing can play";
            errors += ": " + outputResults[i] + "\n";
        } else {
            errors += label + ": " + outputResults[i] + "\n";
        }
    }
    for (std::size_t i = 0; i < inputResults.size(); ++i) {
        if (inputResults[i].isEmpty()) continue;
        errors += "Input \"" + inputsWanted[i].label + "\" (" + inputsWanted[i].name
               + "): " + inputResults[i] + "\n";
    }

    return errors;
}

void AudioEngine::releaseDeviceInputsForClock(const juce::String& deviceName) {
    if (isSilentDeviceName(deviceName)) return;
    std::shared_ptr<InputCapture> previous;
    {
        const juce::ScopedLock lock(stateLock);
        const auto it = inputCaptures_.find(deviceName);
        if (it != inputCaptures_.end()) previous = it->second.capture;
        for (auto& c : channels) {
            if (c->inputDeviceName == deviceName) c->input.reset();
        }
        if (it != inputCaptures_.end()) inputCaptures_.erase(it);
    }
    if (previous != nullptr) previous->close();
}
