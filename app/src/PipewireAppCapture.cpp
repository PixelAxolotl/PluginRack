// Per-app capture on Linux through native PipeWire.
//
// Each "App audio: <name> (PipeWire)" device opens one capture stream of its
// own and links it, port by port, to the output ports of every running
// playback stream that belongs to that app. The links are made here rather
// than left to the session manager: the stream is connected without
// autoconnect, so WirePlumber leaves it alone and the app keeps playing to its
// own output.
//
// Only the Linux build with libpipewire available compiles this; WasapiLoopbackCapture.cpp
// holds the Windows reader and the stub for every other build.

#include "BackendLogGate.h"
#include "WasapiLoopbackCapture.h"

#if ! JUCE_WINDOWS && defined (PLUGINRACK_HAVE_PIPEWIRE)

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

pluginrack::BackendLogGate& pipewireGate()
{
    static pluginrack::BackendLogGate gate;
    return gate;
}

void writePipewireLog (const char* fmt, va_list args)
{
    if (fmt == nullptr)
        return;
    char text[1024];
    std::vsnprintf (text, sizeof (text), fmt, args);
    if (pipewireGate().shouldLog (text))
        std::fprintf (stderr, "%s\n", text);
}

void pipewireLog (void*, spa_log_level, const char*, int, const char*,
                  const char* fmt, ...)
{
    if (fmt == nullptr)
        return;
    va_list args;
    va_start (args, fmt);
    writePipewireLog (fmt, args);
    va_end (args);
}

void pipewireLogV (void*, spa_log_level, const char*, int, const char*,
                   const char* fmt, va_list args)
{
    writePipewireLog (fmt, args);
}

void pipewireLogTopic (void*, spa_log_level, const spa_log_topic*, const char*, int,
                       const char*, const char* fmt, ...)
{
    if (fmt == nullptr)
        return;
    va_list args;
    va_start (args, fmt);
    writePipewireLog (fmt, args);
    va_end (args);
}

void pipewireLogTopicV (void*, spa_log_level, const spa_log_topic*, const char*, int,
                        const char*, const char* fmt, va_list args)
{
    writePipewireLog (fmt, args);
}

void pipewireTopicInit (void*, spa_log_topic*) {}

const spa_log_methods pipewireLogMethods = {
    SPA_VERSION_LOG_METHODS,
    pipewireLog,
    pipewireLogV,
    pipewireLogTopic,
    pipewireLogTopicV,
    pipewireTopicInit
};

spa_log pipewireLogSink = {
    { SPA_TYPE_INTERFACE_Log, SPA_VERSION_LOG, { &pipewireLogMethods, nullptr } },
    SPA_LOG_LEVEL_WARN
};

void initPipewireOnce()
{
    static std::once_flag once;
    std::call_once (once, [] {
        pw_log_set (&pipewireLogSink);
        pw_init (nullptr, nullptr);
    });
}

struct GraphNode
{
    uint32_t id = 0;
    std::string appKey; // process binary, or the application name when there is none
};

struct GraphPort
{
    uint32_t id = 0;
    uint32_t node = 0;
    bool isOutput = false;
    std::string channel;
};

// One registry view of the graph. Both the device list and the opener use it.
struct GraphWatcher
{
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    spa_hook coreHook {};
    spa_hook registryHook {};
    pw_thread_loop* signalLoop = nullptr; // set when the owner waits on a thread loop
    pw_main_loop* mainLoop = nullptr;     // set when the owner runs a main loop
    int pendingSync = -1;
    bool synced = false;
    std::vector<GraphNode> nodes;
    std::vector<GraphPort> ports;
    std::mutex lock;

    static void onGlobal (void* data, uint32_t id, uint32_t, const char* type, uint32_t,
                          const spa_dict* props)
    {
        auto* self = static_cast<GraphWatcher*> (data);
        if (props == nullptr || type == nullptr)
            return;
        if (std::strcmp (type, PW_TYPE_INTERFACE_Node) == 0)
        {
            const char* mediaClass = spa_dict_lookup (props, PW_KEY_MEDIA_CLASS);
            if (mediaClass == nullptr || std::strcmp (mediaClass, "Stream/Output/Audio") != 0)
                return;
            const char* binary = spa_dict_lookup (props, PW_KEY_APP_PROCESS_BINARY);
            const char* name = spa_dict_lookup (props, PW_KEY_APP_NAME);
            GraphNode node;
            node.id = id;
            node.appKey = (binary != nullptr && *binary != '\0') ? binary : (name != nullptr ? name : "");
            if (node.appKey.empty())
                return;
            const std::lock_guard<std::mutex> guard (self->lock);
            self->nodes.push_back (std::move (node));
        }
        else if (std::strcmp (type, PW_TYPE_INTERFACE_Port) == 0)
        {
            const char* nodeId = spa_dict_lookup (props, PW_KEY_NODE_ID);
            const char* direction = spa_dict_lookup (props, PW_KEY_PORT_DIRECTION);
            const char* channel = spa_dict_lookup (props, PW_KEY_AUDIO_CHANNEL);
            if (nodeId == nullptr || direction == nullptr)
                return;
            GraphPort port;
            port.id = id;
            port.node = (uint32_t) std::strtoul (nodeId, nullptr, 10);
            port.isOutput = std::strcmp (direction, "out") == 0;
            port.channel = channel != nullptr ? channel : "";
            {
                const std::lock_guard<std::mutex> guard (self->lock);
                self->ports.push_back (std::move (port));
            }
            if (self->signalLoop != nullptr)
                pw_thread_loop_signal (self->signalLoop, false);
        }
    }

    static void onGlobalRemove (void* data, uint32_t id)
    {
        auto* self = static_cast<GraphWatcher*> (data);
        const std::lock_guard<std::mutex> guard (self->lock);
        self->nodes.erase (std::remove_if (self->nodes.begin(), self->nodes.end(),
                                           [id] (const GraphNode& n) { return n.id == id; }),
                           self->nodes.end());
        self->ports.erase (std::remove_if (self->ports.begin(), self->ports.end(),
                                           [id] (const GraphPort& p) { return p.id == id; }),
                           self->ports.end());
    }

    static void onDone (void* data, uint32_t, int seq)
    {
        auto* self = static_cast<GraphWatcher*> (data);
        if (seq != self->pendingSync)
            return;
        self->synced = true;
        if (self->signalLoop != nullptr)
            pw_thread_loop_signal (self->signalLoop, false);
        if (self->mainLoop != nullptr)
            pw_main_loop_quit (self->mainLoop);
    }

    void attach (pw_core* c)
    {
        core = c;
        static const pw_core_events coreEvents = [] {
            pw_core_events e {};
            e.version = PW_VERSION_CORE_EVENTS;
            e.done = &GraphWatcher::onDone;
            return e;
        }();
        static const pw_registry_events registryEvents = [] {
            pw_registry_events e {};
            e.version = PW_VERSION_REGISTRY_EVENTS;
            e.global = &GraphWatcher::onGlobal;
            e.global_remove = &GraphWatcher::onGlobalRemove;
            return e;
        }();
        pw_core_add_listener (core, &coreHook, &coreEvents, this);
        registry = pw_core_get_registry (core, PW_VERSION_REGISTRY, 0);
        pw_registry_add_listener (registry, &registryHook, &registryEvents, this);
    }

    void requestSync()
    {
        synced = false;
        pendingSync = pw_core_sync (core, PW_ID_CORE, 0);
    }

    void detach()
    {
        if (registry != nullptr)
        {
            spa_hook_remove (&registryHook);
            pw_proxy_destroy (reinterpret_cast<pw_proxy*> (registry));
            registry = nullptr;
        }
        if (core != nullptr)
        {
            spa_hook_remove (&coreHook);
            core = nullptr;
        }
    }
};

bool sameApp (const std::string& a, const juce::String& b)
{
    return juce::String (a).equalsIgnoreCase (b);
}

// Blocking one-shot list of the apps that currently have a playback stream.
juce::StringArray listRunningApps()
{
    initPipewireOnce();
    juce::StringArray apps;
    auto* loop = pw_main_loop_new (nullptr);
    if (loop == nullptr)
        return apps;
    auto* context = pw_context_new (pw_main_loop_get_loop (loop), nullptr, 0);
    auto* core = context != nullptr ? pw_context_connect (context, nullptr, 0) : nullptr;
    pipewireGate().setAvailable (core != nullptr);
    if (core != nullptr)
    {
        GraphWatcher watcher;
        watcher.mainLoop = loop;
        watcher.attach (core);
        watcher.requestSync();
        // The done event ends the loop; a stuck server must not hang the UI.
        auto* timeout = pw_loop_add_timer (pw_main_loop_get_loop (loop),
                                           [] (void* data, uint64_t) { pw_main_loop_quit (static_cast<pw_main_loop*> (data)); },
                                           loop);
        timespec value { 2, 0 };
        pw_loop_update_timer (pw_main_loop_get_loop (loop), timeout, &value, nullptr, false);
        pw_main_loop_run (loop);
        pw_loop_destroy_source (pw_main_loop_get_loop (loop), timeout);
        for (const auto& node : watcher.nodes)
            apps.addIfNotAlreadyThere (juce::String (wasapiloopback::appDeviceName (node.appKey)));
        watcher.detach();
        pw_core_disconnect (core);
    }
    if (context != nullptr)
        pw_context_destroy (context);
    pw_main_loop_destroy (loop);
    apps.sort (true);
    return apps;
}

} // namespace

// Everything one open device owns: its own thread loop, connection and stream,
// so several apps can be captured at once.
struct WasapiLoopbackDevice::Handles
{
    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_stream* stream = nullptr;
    spa_hook streamHook {};
    GraphWatcher graph;
    std::vector<pw_proxy*> links;

    WasapiLoopbackDevice* owner = nullptr;
    std::atomic<bool> delivering { false };
    std::atomic<int> streamState { (int) PW_STREAM_STATE_UNCONNECTED };
    int channels = 2;
    int blockSize = 0;
    int pending = 0;
    std::vector<std::vector<float>> planar;
    std::vector<const float*> pointers;

    static void onState (void* data, pw_stream_state, pw_stream_state now, const char*)
    {
        auto* self = static_cast<Handles*> (data);
        self->streamState.store ((int) now, std::memory_order_release);
        pw_thread_loop_signal (self->loop, false);
    }

    void fireBlock() noexcept
    {
        if (pending <= 0 || owner == nullptr)
        {
            pending = 0;
            return;
        }
        for (int ch = 0; ch < channels; ++ch)
            pointers[(size_t) ch] = planar[(size_t) ch].data();
        owner->fireCallback (pointers.data(), channels);
        pending = 0;
    }

    static void onProcess (void* data)
    {
        auto* self = static_cast<Handles*> (data);
        pw_buffer* buffer = pw_stream_dequeue_buffer (self->stream);
        if (buffer == nullptr)
            return;
        const spa_data& plane = buffer->buffer->datas[0];
        if (plane.data != nullptr && plane.chunk != nullptr
            && self->delivering.load (std::memory_order_acquire))
        {
            const auto* samples = reinterpret_cast<const float*> (
                static_cast<const char*> (plane.data) + plane.chunk->offset);
            const int frames = (int) (plane.chunk->size / (sizeof (float) * (size_t) self->channels));
            int consumed = 0;
            while (consumed < frames)
            {
                const int take = std::min (self->blockSize - self->pending, frames - consumed);
                for (int i = 0; i < take; ++i)
                    for (int ch = 0; ch < self->channels; ++ch)
                        self->planar[(size_t) ch][(size_t) (self->pending + i)]
                            = samples[(size_t) (consumed + i) * (size_t) self->channels + (size_t) ch];
                self->pending += take;
                consumed += take;
                if (self->pending >= self->blockSize)
                    self->fireBlock();
            }
        }
        pw_stream_queue_buffer (self->stream, buffer);
    }

    // Caller holds the thread-loop lock.
    template <typename Ready>
    bool waitUntil (Ready ready, int timeoutMs)
    {
        const auto deadline = juce::Time::getMillisecondCounter() + (juce::uint32) timeoutMs;
        while (! ready (*this))
        {
            const auto now = juce::Time::getMillisecondCounter();
            if (now >= deadline)
                return false;
            timespec abstime;
            pw_thread_loop_get_time (loop, &abstime, (int64_t) (deadline - now) * 1000000LL);
            pw_thread_loop_timed_wait_full (loop, &abstime);
        }
        return true;
    }

    void teardown()
    {
        if (loop != nullptr)
        {
            pw_thread_loop_lock (loop);
            for (auto* link : links)
                pw_proxy_destroy (link);
            links.clear();
            if (stream != nullptr)
            {
                spa_hook_remove (&streamHook);
                pw_stream_destroy (stream);
                stream = nullptr;
            }
            graph.detach();
            if (core != nullptr)
            {
                pw_core_disconnect (core);
                core = nullptr;
            }
            pw_thread_loop_unlock (loop);
            pw_thread_loop_stop (loop);
        }
        if (context != nullptr)
        {
            pw_context_destroy (context);
            context = nullptr;
        }
        if (loop != nullptr)
        {
            pw_thread_loop_destroy (loop);
            loop = nullptr;
        }
        graph.nodes.clear();
        graph.ports.clear();
    }
};

class WasapiLoopbackDevice::Reader {}; // unused on this backend; the stream thread delivers

WasapiLoopbackDevice::WasapiLoopbackDevice (const juce::String& deviceName)
    : juce::AudioIODevice (deviceName, "PipeWire app capture"),
      h_ (std::make_unique<Handles>()),
      targetExe_ (juce::String (wasapiloopback::appExeFromName (deviceName.toStdString())))
{
}

WasapiLoopbackDevice::~WasapiLoopbackDevice()
{
    close();
}

juce::StringArray WasapiLoopbackDevice::getOutputChannelNames() { return {}; }

juce::StringArray WasapiLoopbackDevice::getInputChannelNames()
{
    const int n = openFlag_.load (std::memory_order_acquire) ? numCaptureChannels_ : 2;
    juce::StringArray names;
    for (int i = 0; i < n; ++i)
        names.add ("App " + juce::String (i + 1));
    return names;
}

juce::Array<double> WasapiLoopbackDevice::getAvailableSampleRates()
{
    return { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 };
}

juce::Array<int> WasapiLoopbackDevice::getAvailableBufferSizes() { return { 64, 128, 256, 512, 1024, 2048 }; }
int WasapiLoopbackDevice::getDefaultBufferSize() { return 480; }

juce::String WasapiLoopbackDevice::open (const juce::BigInteger& inputChannels,
                                         const juce::BigInteger&, double sampleRate,
                                         int bufferSizeSamples)
{
    const juce::ScopedLock sl (stateLock_);
    close();
    lastError_.clear();

    if (targetExe_.isEmpty())
    {
        lastError_ = "Only per-app capture is available on this platform.";
        return lastError_;
    }
    if (sampleRate <= 0.0 || bufferSizeSamples <= 0)
    {
        lastError_ = "Invalid sample rate or buffer size.";
        return lastError_;
    }

    int requested = 0;
    for (int i = 0; i < 64; ++i)
        if (inputChannels[i])
            ++requested;
    const int channels = requested >= 2 || requested == 0 ? 2 : 1;

    initPipewireOnce();
    auto& h = *h_;
    h.owner = this;
    h.channels = channels;
    h.blockSize = bufferSizeSamples;
    h.pending = 0;
    h.planar.assign ((size_t) channels, std::vector<float> ((size_t) bufferSizeSamples, 0.0f));
    h.pointers.assign ((size_t) channels, nullptr);

    h.loop = pw_thread_loop_new ("pluginrack-app-capture", nullptr);
    if (h.loop == nullptr)
    {
        lastError_ = "PipeWire is not available.";
        return lastError_;
    }
    h.context = pw_context_new (pw_thread_loop_get_loop (h.loop), nullptr, 0);
    if (h.context == nullptr || pw_thread_loop_start (h.loop) != 0)
    {
        h.teardown();
        lastError_ = "PipeWire is not available.";
        return lastError_;
    }

    pw_thread_loop_lock (h.loop);
    juce::String error;
    h.core = pw_context_connect (h.context, nullptr, 0);
    if (h.core == nullptr)
    {
        error = "PipeWire is not running.";
    }
    else
    {
        h.graph.signalLoop = h.loop;
        h.graph.attach (h.core);
        h.graph.requestSync();
        if (! h.waitUntil ([] (Handles& x) { return x.graph.synced; }, 3000))
            error = "PipeWire did not answer.";
    }

    std::vector<uint32_t> appNodes;
    if (error.isEmpty())
    {
        const std::lock_guard<std::mutex> guard (h.graph.lock);
        for (const auto& node : h.graph.nodes)
            if (sameApp (node.appKey, targetExe_))
                appNodes.push_back (node.id);
        if (appNodes.empty())
            error = targetExe_ + " is not playing audio.";
    }

    if (error.isEmpty())
    {
        auto* props = pw_properties_new (PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                                         PW_KEY_MEDIA_ROLE, "Production",
                                         PW_KEY_NODE_NAME, "PluginRack app capture",
                                         PW_KEY_NODE_DONT_RECONNECT, "true", nullptr);
        h.stream = pw_stream_new (h.core, "PluginRack app capture", props);
        if (h.stream == nullptr)
        {
            error = "Could not create a capture stream.";
        }
        else
        {
            static const pw_stream_events events = [] {
                pw_stream_events e {};
                e.version = PW_VERSION_STREAM_EVENTS;
                e.state_changed = &Handles::onState;
                e.process = &Handles::onProcess;
                return e;
            }();
            pw_stream_add_listener (h.stream, &h.streamHook, &events, &h);

            uint8_t podBuffer[1024];
            spa_pod_builder builder = SPA_POD_BUILDER_INIT (podBuffer, sizeof (podBuffer));
            spa_audio_info_raw format {};
            format.format = SPA_AUDIO_FORMAT_F32;
            format.rate = (uint32_t) std::lround (sampleRate);
            format.channels = (uint32_t) channels;
            if (channels == 2)
            {
                format.position[0] = SPA_AUDIO_CHANNEL_FL;
                format.position[1] = SPA_AUDIO_CHANNEL_FR;
            }
            else
            {
                format.position[0] = SPA_AUDIO_CHANNEL_MONO;
            }
            const spa_pod* params[1] = { spa_format_audio_raw_build (&builder, SPA_PARAM_EnumFormat, &format) };
            // No AUTOCONNECT: the session manager must not route this stream
            // to a default device. The links below are the only connections.
            const int rc = pw_stream_connect (h.stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                                              (pw_stream_flags) (PW_STREAM_FLAG_MAP_BUFFERS
                                                                 | PW_STREAM_FLAG_RT_PROCESS),
                                              params, 1);
            if (rc < 0)
                error = "Could not start the capture stream.";
            else if (! h.waitUntil ([] (Handles& x)
                                    { return x.streamState.load() == (int) PW_STREAM_STATE_PAUSED
                                          || x.streamState.load() == (int) PW_STREAM_STATE_ERROR; }, 3000)
                     || h.streamState.load() == (int) PW_STREAM_STATE_ERROR)
                error = "The capture stream did not start.";
        }
    }

    if (error.isEmpty())
    {
        const uint32_t mine = pw_stream_get_node_id (h.stream);
        // Our ports appear a moment after the stream pauses.
        const bool portsSeen = h.waitUntil ([mine] (Handles& x)
        {
            const std::lock_guard<std::mutex> guard (x.graph.lock);
            int inputs = 0;
            for (const auto& p : x.graph.ports)
                if (p.node == mine && ! p.isOutput)
                    ++inputs;
            return inputs >= x.channels;
        }, 3000);
        if (! portsSeen)
        {
            error = "The capture stream has no ports.";
        }
        else
        {
            const std::lock_guard<std::mutex> guard (h.graph.lock);
            std::vector<GraphPort> mine_in, theirs_out;
            for (const auto& p : h.graph.ports)
            {
                if (p.node == mine && ! p.isOutput)
                    mine_in.push_back (p);
                else if (p.isOutput
                         && std::find (appNodes.begin(), appNodes.end(), p.node) != appNodes.end())
                    theirs_out.push_back (p);
            }
            for (const auto& out : theirs_out)
            {
                for (const auto& in : mine_in)
                {
                    // Match channels by name; a mono source feeds every input.
                    const bool sameChannel = out.channel == in.channel;
                    const bool monoSource = out.channel == "MONO";
                    const bool monoSink = in.channel == "MONO";
                    if (! (sameChannel || monoSource || monoSink))
                        continue;
                    const auto outId = std::to_string (out.id);
                    const auto inId = std::to_string (in.id);
                    auto* linkProps = pw_properties_new (PW_KEY_LINK_OUTPUT_PORT, outId.c_str(),
                                                         PW_KEY_LINK_INPUT_PORT, inId.c_str(), nullptr);
                    auto* link = static_cast<pw_proxy*> (pw_core_create_object (
                        h.core, "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK,
                        &linkProps->dict, 0));
                    pw_properties_free (linkProps);
                    if (link != nullptr)
                        h.links.push_back (link);
                }
            }
            if (h.links.empty())
                error = targetExe_ + " has no audio channels to capture.";
        }
    }
    pw_thread_loop_unlock (h.loop);

    if (error.isNotEmpty())
    {
        h.teardown();
        lastError_ = error;
        return lastError_;
    }

    numCaptureChannels_ = channels;
    bufferSizeSamples_ = bufferSizeSamples;
    sampleRate_ = sampleRate;
    inputLatencySamples_ = bufferSizeSamples;
    openFlag_.store (true, std::memory_order_release);
    return {};
}

void WasapiLoopbackDevice::close()
{
    const juce::ScopedLock sl (stateLock_);
    stop();
    if (h_ != nullptr)
        h_->teardown();
    openFlag_.store (false, std::memory_order_release);
    bufferSizeSamples_ = 0;
    sampleRate_ = 0.0;
    inputLatencySamples_ = 0;
}

bool WasapiLoopbackDevice::isOpen() { return openFlag_.load (std::memory_order_acquire); }

void WasapiLoopbackDevice::start (juce::AudioIODeviceCallback* callback)
{
    const juce::ScopedLock sl (stateLock_);
    if (callback_ == callback && isPlaying())
        return;
    stop();
    if (! openFlag_.load (std::memory_order_acquire) || callback == nullptr)
    {
        lastError_ = callback == nullptr ? "No callback." : "Device is not open.";
        return;
    }
    callback_ = callback;
    callback_->audioDeviceAboutToStart (this);
    h_->pending = 0;
    h_->delivering.store (true, std::memory_order_release);
    playingFlag_.store (true, std::memory_order_release);
}

void WasapiLoopbackDevice::stop()
{
    if (h_ != nullptr)
        h_->delivering.store (false, std::memory_order_release);
    if (callback_ != nullptr)
    {
        callback_->audioDeviceStopped();
        callback_ = nullptr;
    }
    playingFlag_.store (false, std::memory_order_release);
}

bool WasapiLoopbackDevice::isPlaying()
{
    if (! playingFlag_.load (std::memory_order_acquire) || h_ == nullptr)
        return false;
    // The app ending (or the server dropping the stream) stops delivery.
    const auto state = h_->streamState.load (std::memory_order_acquire);
    return state == (int) PW_STREAM_STATE_STREAMING || state == (int) PW_STREAM_STATE_PAUSED;
}

juce::String WasapiLoopbackDevice::getLastError()
{
    const juce::ScopedLock sl (stateLock_);
    return lastError_;
}

int WasapiLoopbackDevice::getCurrentBufferSizeSamples() { return bufferSizeSamples_; }
double WasapiLoopbackDevice::getCurrentSampleRate() { return sampleRate_; }
int WasapiLoopbackDevice::getCurrentBitDepth() { return 32; }
juce::BigInteger WasapiLoopbackDevice::getActiveOutputChannels() const { return {}; }

juce::BigInteger WasapiLoopbackDevice::getActiveInputChannels() const
{
    juce::BigInteger active;
    for (int i = 0; i < numCaptureChannels_; ++i)
        active.setBit (i);
    return active;
}

int WasapiLoopbackDevice::getOutputLatencyInSamples() { return 0; }
int WasapiLoopbackDevice::getInputLatencyInSamples() { return inputLatencySamples_; }

void WasapiLoopbackDevice::fireCallback (const float* const* inputs, int numInputs) noexcept
{
    auto* cb = callback_;
    if (cb == nullptr)
        return;
    try
    {
        juce::AudioIODeviceCallbackContext context {};
        cb->audioDeviceIOCallbackWithContext (inputs, numInputs, nullptr, 0, bufferSizeSamples_, context);
    }
    catch (...)
    {
    }
}

WasapiLoopbackDeviceType::WasapiLoopbackDeviceType() : juce::AudioIODeviceType (kTypeName) {}

void WasapiLoopbackDeviceType::scanForDevices() { appDeviceNames_ = listRunningApps(); }

// Only apps are listed: PipeWire has no single "default output" tap here.
juce::StringArray WasapiLoopbackDeviceType::getDeviceNames (bool) const { return appDeviceNames_; }
int WasapiLoopbackDeviceType::getDefaultDeviceIndex (bool) const { return appDeviceNames_.isEmpty() ? -1 : 0; }

int WasapiLoopbackDeviceType::getIndexOfDevice (juce::AudioIODevice* device, bool) const
{
    if (dynamic_cast<WasapiLoopbackDevice*> (device) == nullptr)
        return -1;
    return appDeviceNames_.indexOf (device->getName());
}

juce::AudioIODevice* WasapiLoopbackDeviceType::createDevice (const juce::String& outputDeviceName,
                                                            const juce::String& inputDeviceName)
{
    for (const auto& name : { outputDeviceName, inputDeviceName })
        if (! wasapiloopback::appExeFromName (name.toStdString()).empty())
            return new WasapiLoopbackDevice (name);
    return nullptr;
}

namespace WasapiLoopback {
juce::String registerWith (juce::AudioDeviceManager& manager)
{
    const juce::String typeName (WasapiLoopbackDeviceType::kTypeName);
    for (auto* type : manager.getAvailableDeviceTypes())
        if (type->getTypeName() == typeName)
            return typeName;
    auto fresh = std::make_unique<WasapiLoopbackDeviceType>();
    auto* raw = fresh.get();
    manager.addAudioDeviceType (std::move (fresh));
    raw->scanForDevices();
    return typeName;
}
} // namespace WasapiLoopback

#endif // ! JUCE_WINDOWS && PLUGINRACK_HAVE_PIPEWIRE
