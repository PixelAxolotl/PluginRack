#include "PluginProcessHost.h"

#include "ParameterMetadata.h"
#include "RealtimeThread.h"
#include "SafeMode.h"

#include <pluginrack/SceneLimits.h>

#include <atomic>
#include <cmath>
#include <immintrin.h>
#if JUCE_WINDOWS
#include <windows.h>
#endif

namespace {

juce::String exitCodeText(int code) {
    return "0x" + juce::String::toHexString(code).paddedLeft('0', 8).toUpperCase();
}

// Pulls one value out of the child's one-line JSON reply.
juce::var jsonValue(const juce::String& json, const juce::Identifier& key) {
    const auto parsed = juce::JSON::parse(json);
    if (auto* object = parsed.getDynamicObject()) return object->getProperty(key);
    return {};
}

} // namespace

PluginProcessHost::PluginProcessHost() = default;

PluginProcessHost::~PluginProcessHost() {
    killAndReap();
}

bool PluginProcessHost::start(const juce::File& file, int pluginUniqueId, double sampleRate,
                              int blockSize, juce::String& error) {
    if (!safeMode::allowsPluginLoad()) {
        error = safeMode::kPluginBlockedMessage;
        return false;
    }
    static std::atomic<bool> tokenNoticeLogged{false};
    if (!tokenNoticeLogged.exchange(true, std::memory_order_relaxed)) {
        juce::Logger::writeToLog("plugin: child hosts run with the normal user token "
                                 "(process isolation only; AppContainer launch is not wired up)");
    }

    realtime::disableProcessPowerThrottling();
    realtime::requestHighResolutionTimer();
    const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    if (!executable.existsAsFile()) {
        error = "The plugin host process is missing. No plugin was loaded.";
        return false;
    }

    pluginPath = file.getFullPathName();
    if (!openChannel(file)) {
        error = "Could not create the plugin host channels. No plugin was loaded.";
        return false;
    }

    // The mapping name goes before the state so the empty-state placeholder
    // keeps every later argument in a fixed position (an empty argument would
    // be dropped by the command-line split and shift them by one).
    //
    // The saved state is NOT passed here: base64 state can reach 1 MiB and
    // Windows caps a command line at 32767 characters. It travels as the first
    // setState control request once the child reports HOSTREADY.
    const juce::StringArray arguments =
        pluginHostIpc::HostLaunch{file, pluginUniqueId, sharedName, {}, sampleRate, blockSize}
            .toArguments(executable.getFullPathName());
    child = std::make_unique<juce::ChildProcess>();
    if (!child->start(arguments, juce::ChildProcess::wantStdOut)) {
        error = "The plugin host process could not start. No plugin was loaded.";
        child.reset();
        killAndReap();
        return false;
    }

    launched = true;
    hostDead.store(false, std::memory_order_relaxed);
    stopWatcher.store(false, std::memory_order_relaxed);
    // Clear the stop signal left over from a previous killAndReap(); otherwise
    // the new watcher's first wait(100) returns at once and the loop spins
    // until the flag is seen. No watcher thread is running here: start() only
    // spawns one after the previous one was joined.
    stopWatcherEvent.reset();
    startWatcher();
    juce::Logger::writeToLog("plugin: child host started for " + file.getFileName());
    return true;
}

bool PluginProcessHost::openChannel(const juce::File& file) {
    // Per hosted instance, not per plugin file: a scene can use the same VST3
    // in several slots, and two children must never share one block.
    static std::atomic<unsigned> channelCounter{0};
    sharedName = pluginHostIpc::sharedNameFor(file.getFullPathName()) + "-"
                 + juce::String(static_cast<int>(++channelCounter));

    if (!audioSection.create(sharedName.toWideCharPointer(),
                             sizeof(pluginHostIpc::SharedAudioBlock))) {
        juce::Logger::writeToLog("plugin: audio channel '" + sharedName + "' unavailable (err "
                                 + juce::String(static_cast<int>(audioSection.error())) + ")");
        return false;
    }
    if (!paramSection.create(
            pluginHostIpc::paramSectionNameFor(sharedName).toWideCharPointer(),
                             sizeof(pluginHostIpc::ParamSection))) {
        juce::Logger::writeToLog("plugin: param channel '" + sharedName + "' unavailable (err "
                                 + juce::String(static_cast<int>(paramSection.error())) + ")");
        audioSection.close();
        return false;
    }
    if (!openControlChannel()) {
        audioSection.close();
        paramSection.close();
        return false;
    }

    auto* block = static_cast<pluginHostIpc::SharedAudioBlock*>(audioSection.data());
    block->sequence = 0;
    block->responseSequence = 0;
    block->blockSequence = 0;
    block->numFrames = 0;
    block->bufferSize = 0;
    block->sampleRate = 0.0;
    block->latencySamples = 0;
    block->formatVersion = pluginHostIpc::kSharedAudioFormatVersion;
    block->keyChannels = 0;

    const auto requestName = pluginHostIpc::requestEventNameFor(sharedName);
    const auto responseName = pluginHostIpc::responseEventNameFor(sharedName);
    if (!requestEvent.create(requestName.toWideCharPointer())
        || !responseEvent.create(responseName.toWideCharPointer())) {
        juce::Logger::writeToLog("plugin: audio events '" + requestName + "', '" + responseName
                                 + "' unavailable (err "
                                 + juce::String(static_cast<int>(requestEvent.error())) + "/"
                                 + juce::String(static_cast<int>(responseEvent.error())) + ")");
        return false;
    }

    juce::Logger::writeToLog("plugin: audio channel '" + sharedName + "' ready ("
                             + juce::String(static_cast<int>(sizeof(
                                   pluginHostIpc::SharedAudioBlock)))
                             + " bytes)");
    return true;
}

bool PluginProcessHost::openControlChannel() {
    if (!controlSection.create(pluginHostIpc::controlSectionNameFor(sharedName).toWideCharPointer(),
                               sizeof(pluginHostIpc::ControlSection))) {
        juce::Logger::writeToLog("plugin: control channel '" + sharedName + "' unavailable (err "
                                 + juce::String(static_cast<int>(controlSection.error())) + ")");
        return false;
    }
    const auto requestName = pluginHostIpc::controlRequestEventNameFor(sharedName);
    const auto responseName = pluginHostIpc::controlResponseEventNameFor(sharedName);
    if (!controlRequestEvent.create(requestName.toWideCharPointer())
        || !controlResponseEvent.create(responseName.toWideCharPointer())) {
        juce::Logger::writeToLog("plugin: control events '" + requestName + "', '" + responseName
                                 + "' unavailable (err "
                                 + juce::String(static_cast<int>(controlRequestEvent.error())) + "/"
                                 + juce::String(static_cast<int>(controlResponseEvent.error()))
                                 + ")");
        return false;
    }
    return true;
}

bool PluginProcessHost::waitReady(int timeoutMs, juce::String& error) {
    if (!launched || child == nullptr) {
        error = "The plugin host process is not running.";
        return false;
    }
    if (controlSection.data() == nullptr) {
        error = "The plugin host control channel is not open.";
        return false;
    }

    // Poll the shared ready flag, never stdout: reading the child's output pipe
    // blocks when there is nothing buffered, which would freeze the caller (see
    // ControlSection::hostReady).
    const auto* control = static_cast<const pluginHostIpc::ControlSection*>(controlSection.data());
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + timeoutMs;
    for (;;) {
        const auto state = control->hostReady.load(std::memory_order_acquire);
        if (state == pluginHostIpc::kHostReadyLoaded) {
                    return true;
        }
        if (state == pluginHostIpc::kHostReadyFailed) {
            error = "The plugin host could not load '" + juce::File(pluginPath).getFileName()
                    + "'. " + outputAfterExit();
            return false;
        }
        if (isDead()) {
            error = "The plugin host exited before it was ready (exit " + exitCodeText(exitCode())
                    + "). " + outputAfterExit();
            return false;
        }
        if (juce::Time::getMillisecondCounterHiRes() >= deadline) {
            error = "The plugin host did not load '" + juce::File(pluginPath).getFileName()
                    + "' within " + juce::String(timeoutMs / 1000) + " s.";
            return false;
        }
        juce::Thread::sleep(20);
    }
}

bool PluginProcessHost::lockControlUntil(double deadlineMs, juce::String& error) {
    // The deadline covers the lock wait too. A parameter-resync worker may be
    // inside a 5 s setState; a save capture must fall back instead of sitting
    // behind it and blowing its own budget.
    while (!controlLock_.tryEnter()) {
        if (juce::Time::getMillisecondCounterHiRes() >= deadlineMs) {
            error = "The plugin host control channel is busy.";
            return false;
        }
        juce::Thread::sleep(1);
    }
    return true;
}

bool PluginProcessHost::controlCall(pluginHostIpc::ControlOp op, const juce::String& requestJson,
                                    int timeoutMs, juce::String& responseJson,
                                    juce::String& error) {
    const auto deadline =
        juce::Time::getMillisecondCounterHiRes() + juce::jmax(0, timeoutMs);
    if (!lockControlUntil(deadline, error)) return false;
    struct Unlock {
        juce::CriticalSection& lock;
        ~Unlock() { lock.exit(); }
    } unlock{controlLock_};
    return controlCallLocked(op, requestJson, timeoutMs, deadline, responseJson, error);
}

bool PluginProcessHost::controlCallLocked(pluginHostIpc::ControlOp op,
                                          const juce::String& requestJson, int timeoutMs,
                                          double deadlineMs, juce::String& responseJson,
                                          juce::String& error) {
    if (!controlSection.isOpen() || !controlRequestEvent.isOpen()
        || !controlResponseEvent.isOpen()) {
        error = "The plugin host control channel is not open.";
        return false;
    }
    if (!isAlive()) {
        error = "The plugin host is not running.";
        return false;
    }

    auto* control = static_cast<pluginHostIpc::ControlSection*>(controlSection.data());
    auto request = control->requestSeq.load(std::memory_order_acquire);
    // A timed-out call may still be running in the child. Wait for its reply
    // before reusing the single request slot, and never roll requestSeq back:
    // a late answer must stay attached to the request that produced it.
    for (;;) {
        if (control->responseSeq.load(std::memory_order_acquire) == request) break;
        if (isDead()) {
            error = "The plugin host exited during a control request (exit "
                    + exitCodeText(exitCode()) + ")";
            return false;
        }
        const double remaining = deadlineMs - juce::Time::getMillisecondCounterHiRes();
        if (remaining <= 0.0) {
            error = "The plugin host did not answer the previous control request in time.";
            return false;
        }
        controlResponseEvent.wait(static_cast<unsigned long>(juce::jmax(1.0, std::ceil(remaining))));
    }

    pluginHostIpc::controlBeginWrite(*control);
    const auto bytes = requestJson.getNumBytesAsUTF8();
    if (!pluginHostIpc::controlSetPayload(*control, requestJson.toRawUTF8(), bytes)) {
        pluginHostIpc::controlEndWrite(*control);
        error = "The control payload is larger than the channel.";
        return false;
    }
    control->op.store(static_cast<std::uint32_t>(op), std::memory_order_release);
    pluginHostIpc::controlEndWrite(*control);

    const auto next = request + 1;
    control->requestSeq.store(next, std::memory_order_release);
    controlRequestEvent.signal();

    for (;;) {
        if (control->responseSeq.load(std::memory_order_acquire) == next) break;
        if (isDead()) {
            error = "The plugin host exited during a control request (exit "
                    + exitCodeText(exitCode()) + ")";
            return false;
        }
        const double remaining = deadlineMs - juce::Time::getMillisecondCounterHiRes();
        if (remaining <= 0.0) {
            error = juce::String("The plugin host did not answer '")
                    + pluginHostIpc::controlOpName(op) + "' within " + juce::String(timeoutMs)
                    + " ms.";
            return false;
        }
        controlResponseEvent.wait(static_cast<unsigned long>(juce::jmax(1.0, std::ceil(remaining))));
    }

    if (!pluginHostIpc::controlPayloadTerminated(*control)) {
        error = "The plugin host sent a malformed control reply.";
        return false;
    }
    responseJson = juce::String::fromUTF8(control->payload);
    if (control->status.load(std::memory_order_acquire)
        != static_cast<std::uint32_t>(pluginHostIpc::ControlStatus::ok)) {
        error = jsonValue(responseJson, "error").toString();
        if (error.isEmpty()) error = "The plugin host refused the request.";
        return false;
    }
    return true;
}

bool PluginProcessHost::setState(const juce::String& stateBase64, int timeoutMs,
                                 juce::String& error, std::uint64_t paramSeq) {
    if (stateBase64.isEmpty()) return true;
    if (stateBase64.length() > pluginrack::kMaxPluginStateBase64Chars) {
        error = "The plugin state is too large to save.";
        return false;
    }
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + juce::jmax(0, timeoutMs);
    if (!lockControlUntil(deadline, error)) return false;
    struct Unlock {
        juce::CriticalSection& lock;
        ~Unlock() { lock.exit(); }
    } unlock{controlLock_};

    auto makeBody = [](const juce::String& text, int offset, int total, std::uint64_t seq,
                       bool chunked) {
        auto* object = new juce::DynamicObject();
        if (chunked) {
            object->setProperty("stateChunk", text);
            object->setProperty("stateOffset", offset);
            object->setProperty("stateTotal", total);
        } else {
            object->setProperty("state", text);
        }
        if (seq > 0) object->setProperty("paramSeq", (juce::int64) seq);
        return juce::JSON::toString(juce::var(object), false);
    };

    const auto total = static_cast<int>(stateBase64.length());
    const auto full = makeBody(stateBase64, 0, total, paramSeq, false);
    bool ok = false;
    juce::String reply;
    if (static_cast<std::size_t>(full.getNumBytesAsUTF8())
        < pluginHostIpc::kControlPayloadBytes) {
        ok = controlCallLocked(pluginHostIpc::ControlOp::setState, full, timeoutMs, deadline,
                               reply, error);
    } else {
        const int chunkCap =
            static_cast<int>(pluginHostIpc::kControlPayloadBytes) - 1024;
        ok = true;
        for (int offset = 0; offset < total && ok;) {
            const int next = juce::jmin(total, offset + chunkCap);
            const bool last = next >= total;
            const auto chunk = stateBase64.substring(offset, next);
            const auto request =
                makeBody(chunk, offset, total, last ? paramSeq : 0, true);
            ok = controlCallLocked(pluginHostIpc::ControlOp::setState, request, timeoutMs, deadline,
                                   reply, error);
            offset = next;
        }
    }
    if (ok) {
        lastKnownState_ = stateBase64;
        lastKnownStateAtMs_ = juce::Time::currentTimeMillis();
    }
    return ok;
}

juce::String PluginProcessHost::getState(int timeoutMs, juce::String& error) {
    const auto deadline = juce::Time::getMillisecondCounterHiRes() + juce::jmax(0, timeoutMs);
    if (!lockControlUntil(deadline, error)) return {};
    struct Unlock {
        juce::CriticalSection& lock;
        ~Unlock() { lock.exit(); }
    } unlock{controlLock_};

    juce::String state;
    int offset = 0;
    for (;;) {
        const auto request = offset == 0
                                 ? juce::String("{}")
                                 : "{\"offset\":" + juce::String(offset) + "}";
        juce::String response;
        if (!controlCallLocked(pluginHostIpc::ControlOp::getState, request, timeoutMs, deadline,
                               response, error)) {
            return {};
        }
        const auto parsed = juce::JSON::parse(response);
        auto* object = parsed.getDynamicObject();
        if (object == nullptr) {
            error = "The plugin host sent malformed state.";
            return {};
        }
        if (object->hasProperty("state")) {
            state = object->getProperty("state").toString();
            break;
        }
        const auto totalValue = object->getProperty("total");
        const auto nextValue = object->getProperty("nextOffset");
        if ((!totalValue.isInt() && !totalValue.isInt64())
            || (!nextValue.isInt() && !nextValue.isInt64())) {
            error = "The plugin host sent malformed state chunk metadata.";
            return {};
        }
        const auto totalWide = static_cast<juce::int64>(totalValue);
        const auto nextWide = static_cast<juce::int64>(nextValue);
        if (totalWide <= 0 || totalWide > pluginrack::kMaxPluginStateBase64Chars
            || nextWide <= offset || nextWide > totalWide) {
            error = "The plugin host sent an invalid state chunk.";
            return {};
        }
        const auto chunk = object->getProperty("chunk").toString();
        if (chunk.isEmpty()) {
            error = "The plugin host sent an empty state chunk.";
            return {};
        }
        state << chunk;
        offset = static_cast<int>(nextWide);
        if (offset >= totalWide) break;
    }
    if (state.length() > pluginrack::kMaxPluginStateBase64Chars) {
        error = "The plugin state is too large to save.";
        return {};
    }
    if (state.isNotEmpty()) {
        lastKnownState_ = state;
        lastKnownStateAtMs_ = juce::Time::currentTimeMillis();
    }
    return state;
}

juce::String PluginProcessHost::lastKnownState() const {
    const juce::ScopedLock lock(controlLock_);
    return lastKnownState_;
}

std::int64_t PluginProcessHost::lastKnownStateAtMs() const {
    const juce::ScopedLock lock(controlLock_);
    return lastKnownStateAtMs_;
}

std::uint64_t PluginProcessHost::paramProducerSeq() const {
    // Producer-side read, no lock: the param mapping is only closed from the
    // same thread that owns the producer (see the header contract), and a stale
    // sequence is harmless here - it can only make the child keep one more
    // queued edit, never drop one the state skipped.
    if (paramSection.data() == nullptr) return 0;
    const auto* params = static_cast<const pluginHostIpc::ParamSection*>(paramSection.data());
    return params->toHost.producerSeq.load(std::memory_order_acquire);
}

std::uint64_t PluginProcessHost::paramGapCount() const {
    if (paramSection.data() == nullptr) return 0;
    const auto* params = static_cast<const pluginHostIpc::ParamSection*>(paramSection.data());
    return params->toHost.paramGapCount.load(std::memory_order_acquire);
}

bool PluginProcessHost::prepare(double sampleRate, int blockSize, int timeoutMs,
                                juce::String& error) {
    auto* object = new juce::DynamicObject();
    object->setProperty("sampleRate", sampleRate);
    object->setProperty("blockSize", blockSize);
    juce::String reply;
    return controlCall(pluginHostIpc::ControlOp::prepare,
                       juce::JSON::toString(juce::var(object), true), timeoutMs, reply, error);
}

int PluginProcessHost::latencySamples(int timeoutMs) {
    juce::String reply;
    juce::String error;
    if (!controlCall(pluginHostIpc::ControlOp::getLatency, "{}", timeoutMs, reply, error)) {
        return -1;
    }
    return static_cast<int>(jsonValue(reply, "latencySamples").toString().getIntValue());
}

bool PluginProcessHost::getParameters(int timeoutMs, juce::String& json, juce::String& error) {
    json.clear();
    juce::Array<juce::var> all;
    int offset = 0;
    for (;;) {
        const auto request = "{\"offset\":" + juce::String(offset) + "}";
        juce::String response;
        if (!controlCall(pluginHostIpc::ControlOp::getParameters, request,
                         timeoutMs, response, error)) {
            return false;
        }
        const auto parsed = juce::JSON::parse(response);
        auto* object = parsed.getDynamicObject();
        if (object == nullptr) {
            error = "The plugin host sent malformed parameter metadata.";
            return false;
        }
        const auto totalValue = object->getProperty("total");
        if (!totalValue.isInt() && !totalValue.isInt64()) {
            error = "The plugin host sent an invalid parameter count.";
            return false;
        }
        const auto totalWide = static_cast<juce::int64>(totalValue);
        if (totalWide < 0 || totalWide > pluginrack::kMaxParameterMetadataEntries) {
            error = "The plugin host reported an invalid parameter count.";
            return false;
        }
        const auto total = static_cast<int>(totalWide);
        const auto items = object->getProperty("items");
        if (!items.isArray()) {
            error = "The plugin host sent malformed parameter metadata.";
            return false;
        }
        const auto nextValue = object->getProperty("nextOffset");
        if (!nextValue.isInt() && !nextValue.isInt64()) {
            error = "The plugin host sent an invalid parameter offset.";
            return false;
        }
        const auto nextWide = static_cast<juce::int64>(nextValue);
        if (nextWide < 0 || nextWide > total) {
            error = "The plugin host sent an invalid parameter offset.";
            return false;
        }
        const auto nextOffset = static_cast<int>(nextWide);
        if (nextOffset < offset) {
            error = "The plugin host sent an invalid parameter offset.";
            return false;
        }
        const auto* chunk = items.getArray();
        if (nextOffset == offset && !chunk->isEmpty()) {
            error = "The plugin host did not advance the parameter offset.";
            return false;
        }
        for (const auto& item : *chunk) all.add(item);
        if (nextOffset >= total || chunk->isEmpty()) break;
        offset = nextOffset;
    }
    json = juce::JSON::toString(juce::var(all), false);
    return true;
}

bool PluginProcessHost::submitBlock(const juce::AudioBuffer<float>& input, int numSamples,
                                    double sampleRate, int blockSize, const float* keyL,
                                    const float* keyR, int keySamples) {
    if (audioSection.data() == nullptr || !isAlive()) return false;

    auto* block = static_cast<pluginHostIpc::SharedAudioBlock*>(audioSection.data());
    const auto previous = block->sequence;
    if (block->responseSequence != previous) return false; // host still lagging

    const int frames = juce::jmin(numSamples, input.getNumSamples(), pluginHostIpc::kMaxBlockFrames);
    if (frames <= 0) return false;
    block->blockSequence = block->blockSequence + 1; // odd: writing
    block->numFrames = frames;
    block->bufferSize = blockSize;
    block->sampleRate = sampleRate;
    const auto* left = input.getReadPointer(0);
    const auto* right = input.getNumChannels() > 1 ? input.getReadPointer(1) : left;
    for (int i = 0; i < frames; ++i) {
        block->interleave[i * 2] = left[i];
        block->interleave[i * 2 + 1] = right[i];
    }
    pluginHostIpc::packKeyBus(*block, keyL, keyR, keySamples, numSamples, frames);
    block->blockSequence = block->blockSequence + 1; // even: committed
    // Clear any late response signal left behind by a previously timed-out
    // block so fetchBlock cannot wake early on a stale event.
    responseEvent.reset();
    std::atomic_thread_fence(std::memory_order_release);
    const auto next = previous + 1;
    block->sequence = next;
    lastSubmitted = next;
    requestEvent.signal();
    return true;
}

bool PluginProcessHost::fetchBlock(juce::AudioBuffer<float>& output, int deadlineMs) {
    if (audioSection.data() == nullptr) return false;

    auto* block = static_cast<pluginHostIpc::SharedAudioBlock*>(audioSection.data());
    if (!responseEvent.isOpen()) return false;

    const auto expected = lastSubmitted;
    const auto start = juce::Time::getMillisecondCounterHiRes();
    // Spin briefly in user space so fast plugins complete without parking the
    // Pro Audio thread in the kernel and paying a scheduler wakeup on return.
    const double spinLimit = juce::jmin(0.25, static_cast<double>(deadlineMs));
    while (block->responseSequence != expected) {
        if (juce::Time::getMillisecondCounterHiRes() - start >= spinLimit) break;
        _mm_pause();
    }
    while (block->responseSequence != expected) {
        const double remaining = deadlineMs - (juce::Time::getMillisecondCounterHiRes() - start);
        if (remaining <= 0.0) return false;
        // WaitForSingleObject(handle, 1) can time out on the next 1 ms tick
        // (< 1 ms elapsed); keep waiting until the real deadline expires.
        responseEvent.wait(static_cast<unsigned long>(juce::jmax(1.0, std::ceil(remaining))));
    }

    std::atomic_thread_fence(std::memory_order_acquire);
    const auto before = block->blockSequence;
    const int frames = juce::jmin(block->numFrames, pluginHostIpc::kMaxBlockFrames);
    if (output.getNumChannels() < 2 || output.getNumSamples() < frames) {
        return false; // the caller must pre-size this; never reallocate here
    }
    // Read inside the guard: the child stamps this in the same odd/even window
    // as the samples, so a torn header can never hand up a half-written latency.
    const int reportedLatency = block->latencySamples;
    auto* left = output.getWritePointer(0);
    auto* right = output.getWritePointer(1);
    for (int i = 0; i < frames; ++i) {
        left[i] = block->interleave[i * 2];
        right[i] = block->interleave[i * 2 + 1];
    }
    const auto after = block->blockSequence;
    if (before != after || (before % 2) == 1) return false; // torn read
    lastFetchLatency_ = reportedLatency;
    return true;
}

PluginProcessHost::ParameterPushResult PluginProcessHost::setParameter(
    std::uint32_t parameterIndex, float value, std::uint32_t flags) {
    ParameterPushResult result;
    if (paramSection.data() == nullptr) return result;
    auto* params = static_cast<pluginHostIpc::ParamSection*>(paramSection.data());
    pluginHostIpc::ParamMsg msg;
    msg.id = parameterIndex;
    msg.value = value;
    msg.flags = flags;
    result.pushed = pluginHostIpc::paramRingPush(params->toHost, msg);
    // A full ring is a lost edit by construction (the message is not in the
    // ring; its sequence number was consumed).
    if (!result.pushed) result.resyncNeeded = true;
    // The child counts the sequence gaps it sees while draining. A new count
    // means an edit was dropped earlier, so this push succeeding does not make
    // the child correct: the caller hands it a full state instead.
    const auto gaps = params->toHost.paramGapCount.load(std::memory_order_acquire);
    if (gaps != lastParamGapCount) {
        lastParamGapCount = gaps;
        result.resyncNeeded = true;
    }
    return result;
}

bool PluginProcessHost::isAlive() const {
    return launched && child != nullptr && !hostDead.load(std::memory_order_acquire);
}

bool PluginProcessHost::isDead() const {
    return hostDead.load(std::memory_order_acquire);
}

int PluginProcessHost::exitCode() const {
    return child != nullptr ? static_cast<int>(child->getExitCode()) : -1;
}

int PluginProcessHost::childProcessId() const {
    if (controlSection.data() == nullptr) return 0;
    const auto* control = static_cast<const pluginHostIpc::ControlSection*>(controlSection.data());
    return static_cast<int>(control->hostPid.load(std::memory_order_acquire));
}

juce::String PluginProcessHost::outputAfterExit() {
    // Only safe once the child is gone: readProcessOutput blocks while the pipe
    // is still open and empty, so a live child would hang the caller.
    if (child == nullptr) return {};
    if (child->isRunning()) {
        child->kill();
        child->waitForProcessToFinish(1000);
    }
    return child->readAllProcessOutput().trim();
}

void PluginProcessHost::startWatcher() {
    watcher = std::thread([this] {
        while (!stopWatcher.load(std::memory_order_relaxed)) {
            if (child == nullptr || !child->isRunning()) {
                hostDead.store(true, std::memory_order_release);
                return;
            }
            // Bounded wait rather than a sleep: signal() from
            // stopWatcherThread() wakes it immediately, so a plugin removal or
            // reload does not sit out the rest of a tick on the message thread.
            stopWatcherEvent.wait(100);
        }
    });
}

void PluginProcessHost::stopWatcherThread() {
    stopWatcher.store(true, std::memory_order_relaxed);
    // Signal before joining: the watcher may be inside the 100 ms wait, and
    // without the signal join() would block this thread for that long.
    stopWatcherEvent.signal();
    if (watcher.joinable()) watcher.join();
}

void PluginProcessHost::killAndReap() {
    stopWatcherThread();
    // Published before the kill: a control call on another thread (the
    // param-resync worker) must see the host as dead rather than read a
    // channel this call is about to unmap. start() clears it again.
    hostDead.store(true, std::memory_order_release);
    if (child != nullptr && child->isRunning()) {
        child->kill();
        child->waitForProcessToFinish(5000);
    }
    // Wake a control call still waiting for a reply so it takes the death flag
    // now instead of sitting out the rest of its timeout; the lock below must
    // never be entered while that call is still dereferencing the mapping.
    controlResponseEvent.signal();

    const juce::ScopedLock lock(controlLock_);
    child.reset();
    audioSection.close();
    paramSection.close();
    controlSection.close();
    requestEvent.close();
    responseEvent.close();
    controlRequestEvent.close();
    controlResponseEvent.close();
    launched = false;
}
