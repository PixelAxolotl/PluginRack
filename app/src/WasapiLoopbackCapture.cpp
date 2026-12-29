#include "WasapiLoopbackCapture.h"

#include "WasapiLoopbackDecode.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

#if JUCE_WINDOWS
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <propidl.h>
#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

namespace {
template <typename ComClass>
class ComRef
{
public:
    ComRef() = default;
    ComRef (const ComRef&) = delete;
    ComRef& operator= (const ComRef&) = delete;
    ~ComRef() { if (p != nullptr) p->Release(); }

    ComClass* operator->() const noexcept { return p; }
    ComClass* get() const noexcept { return p; }
    explicit operator bool() const noexcept { return p != nullptr; }

    ComClass** resetAndGetPointerAddress()
    {
        if (p != nullptr)
        {
            p->Release();
            p = nullptr;
        }
        return &p;
    }

    ComClass* release() noexcept
    {
        ComClass* raw = p;
        p = nullptr;
        return raw;
    }

private:
    ComClass* p = nullptr;
};

juce::String hresultMessage (const char* what, HRESULT hr)
{
    return juce::String (what) + " (0x" + juce::String::toHexString ((int) hr) + ")";
}

// One application that currently owns an audio session on a render endpoint.
struct AppSession
{
    DWORD pid = 0;
    juce::String exeName;
    ULONGLONG createdAt = 0; // FILETIME ticks; the oldest process is the tree root
};

ULONGLONG fileTimeToTicks (const FILETIME& ft) noexcept
{
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

// Lists the processes that own an audio session on any active render
// endpoint, excluding the system-sounds session and PluginRack itself. Safe
// to call from any thread; it initialises COM for the call only.
std::vector<AppSession> enumerateAppSessions()
{
    std::vector<AppSession> found;
    const auto init = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
    const bool shouldUninit = SUCCEEDED (init);

    ComRef<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED (CoCreateInstance (__uuidof (MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                     __uuidof (IMMDeviceEnumerator),
                                     reinterpret_cast<void**> (enumerator.resetAndGetPointerAddress())))
        && enumerator)
    {
        ComRef<IMMDeviceCollection> endpoints;
        UINT endpointCount = 0;
        if (SUCCEEDED (enumerator->EnumAudioEndpoints (eRender, DEVICE_STATE_ACTIVE,
                                                       endpoints.resetAndGetPointerAddress()))
            && endpoints && SUCCEEDED (endpoints->GetCount (&endpointCount)))
        {
            const DWORD ownPid = GetCurrentProcessId();
            for (UINT e = 0; e < endpointCount; ++e)
            {
                ComRef<IMMDevice> endpoint;
                if (FAILED (endpoints->Item (e, endpoint.resetAndGetPointerAddress())) || ! endpoint)
                    continue;
                ComRef<IAudioSessionManager2> manager;
                if (FAILED (endpoint->Activate (__uuidof (IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                                reinterpret_cast<void**> (manager.resetAndGetPointerAddress())))
                    || ! manager)
                    continue;
                ComRef<IAudioSessionEnumerator> sessions;
                int sessionCount = 0;
                if (FAILED (manager->GetSessionEnumerator (sessions.resetAndGetPointerAddress()))
                    || ! sessions || FAILED (sessions->GetCount (&sessionCount)))
                    continue;
                for (int i = 0; i < sessionCount; ++i)
                {
                    ComRef<IAudioSessionControl> control;
                    if (FAILED (sessions->GetSession (i, control.resetAndGetPointerAddress())) || ! control)
                        continue;
                    ComRef<IAudioSessionControl2> control2;
                    if (FAILED (control->QueryInterface (__uuidof (IAudioSessionControl2),
                                reinterpret_cast<void**> (control2.resetAndGetPointerAddress())))
                        || ! control2)
                        continue;
                    if (control2->IsSystemSoundsSession() == S_OK)
                        continue;
                    DWORD pid = 0;
                    if (FAILED (control2->GetProcessId (&pid)) || pid == 0 || pid == ownPid)
                        continue;
                    HANDLE process = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                    if (process == nullptr)
                        continue;
                    wchar_t path[MAX_PATH] = {};
                    DWORD pathLen = MAX_PATH;
                    FILETIME created {}, exited {}, kernel {}, user {};
                    const bool named = QueryFullProcessImageNameW (process, 0, path, &pathLen) != 0;
                    const bool timed = GetProcessTimes (process, &created, &exited, &kernel, &user) != 0;
                    CloseHandle (process);
                    if (! named)
                        continue;
                    AppSession app;
                    app.pid = pid;
                    app.exeName = juce::File (juce::String (path)).getFileName();
                    app.createdAt = timed ? fileTimeToTicks (created) : 0;
                    if (app.exeName.isNotEmpty())
                        found.push_back (app);
                }
            }
        }
    }

    if (shouldUninit)
        CoUninitialize();
    return found;
}

// Completion handler for ActivateAudioInterfaceAsync. It owns the event the
// opener waits on, and is agile so Windows can complete it on its own thread.
class ActivateHandler final : public IActivateAudioInterfaceCompletionHandler,
                              public IAgileObject
{
public:
    ActivateHandler() : event_ (CreateEvent (nullptr, TRUE, FALSE, nullptr)) {}
    ActivateHandler (const ActivateHandler&) = delete;
    ActivateHandler& operator= (const ActivateHandler&) = delete;

    bool waitFor (DWORD timeoutMs) const
    {
        return event_ != nullptr && WaitForSingleObject (event_, timeoutMs) == WAIT_OBJECT_0;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG) ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const long left = --refs_;
        if (left == 0)
        {
            if (event_ != nullptr)
                CloseHandle (event_);
            delete this;
        }
        return (ULONG) left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface (REFIID riid, void** out) override
    {
        if (out == nullptr)
            return E_POINTER;
        if (riid == __uuidof (IUnknown) || riid == __uuidof (IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*> (this);
        else if (riid == __uuidof (IAgileObject))
            *out = static_cast<IAgileObject*> (this);
        else
        {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted (IActivateAudioInterfaceAsyncOperation*) override
    {
        if (event_ != nullptr)
            SetEvent (event_);
        return S_OK;
    }

private:
    ~ActivateHandler() = default;
    std::atomic<long> refs_ { 1 };
    HANDLE event_ = nullptr;
};

// Opens an IAudioClient that captures one process tree, whatever endpoint the
// process plays to. Needs Windows 10 build 20348 or later.
HRESULT activateProcessLoopback (DWORD pid, ComRef<IAudioClient>& client)
{
    AUDIOCLIENT_ACTIVATION_PARAMS params {};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT activation {};
    activation.vt = VT_BLOB;
    activation.blob.cbSize = sizeof (params);
    activation.blob.pBlobData = reinterpret_cast<BYTE*> (&params);

    auto* handler = new ActivateHandler();
    IActivateAudioInterfaceAsyncOperation* operation = nullptr;
    HRESULT hr = ActivateAudioInterfaceAsync (VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                                              __uuidof (IAudioClient), &activation,
                                              handler, &operation);
    if (SUCCEEDED (hr))
    {
        if (! handler->waitFor (5000))
        {
            hr = HRESULT_FROM_WIN32 (WAIT_TIMEOUT);
        }
        else
        {
            HRESULT activateResult = E_FAIL;
            IUnknown* unknown = nullptr;
            hr = operation->GetActivateResult (&activateResult, &unknown);
            if (SUCCEEDED (hr))
                hr = activateResult;
            if (SUCCEEDED (hr) && unknown != nullptr)
                hr = unknown->QueryInterface (__uuidof (IAudioClient),
                        reinterpret_cast<void**> (client.resetAndGetPointerAddress()));
            if (unknown != nullptr)
                unknown->Release();
        }
    }
    if (operation != nullptr)
        operation->Release();
    handler->Release();
    return hr;
}

// Among the running processes with this executable name, the oldest is the
// root of the tree (a browser's audio runs in a child of the main process), so
// capturing its tree takes every helper process too.
DWORD findAppRootPid (const juce::String& exeName)
{
    DWORD pid = 0;
    ULONGLONG oldest = 0;
    for (const auto& app : enumerateAppSessions())
    {
        if (! app.exeName.equalsIgnoreCase (exeName))
            continue;
        if (pid == 0 || app.createdAt < oldest)
        {
            pid = app.pid;
            oldest = app.createdAt;
        }
    }
    return pid;
}
} // namespace

// Reader owns the pumping thread only. The IAudioClient/IAudioCaptureClient
// belong to the device (opened in open(), released in close()) and stay alive
// across start/stop, so the thread never AddRefs: it uses the raw pointers
// while running and stop() joins before close() can release them.
class WasapiLoopbackDevice::Reader
{
public:
    Reader() = default;
    ~Reader() { stopThread(); }

    bool startThread (IAudioClient* client, IAudioCaptureClient* capture,
                      HANDLE eventHandle, WasapiLoopbackDevice* owner,
                      int numChannels, int blockSize, int srcChannels,
                      int srcTag, int srcBits)
    {
        stopThread();
        client_ = client;
        capture_ = capture;
        event_ = eventHandle;
        owner_ = owner;
        numChannels_ = numChannels;
        blockSize_ = blockSize;
        srcChannels_ = srcChannels;
        srcTag_ = srcTag;
        srcBits_ = srcBits;
        pending_ = 0;
        exit_.store (false, std::memory_order_release);
        planar_.assign ((size_t) juce::jmax (1, numChannels_), {});
        for (auto& ch : planar_)
            ch.assign ((size_t) juce::jmax (1, blockSize_ * 2), 0.0f);
        inputPtrs_.assign ((size_t) juce::jmax (1, numChannels_), nullptr);
        try
        {
            thread_ = std::thread ([this] { run(); });
        }
        catch (...)
        {
            return false;
        }
        running_.store (true, std::memory_order_release);
        return true;
    }

    void stopThread()
    {
        if (! running_.load (std::memory_order_acquire))
            return;
        exit_.store (true, std::memory_order_release);
        if (event_ != nullptr)
            SetEvent (event_);
        if (thread_.joinable())
            thread_.join();
        running_.store (false, std::memory_order_release);
        client_ = nullptr;
        capture_ = nullptr;
        event_ = nullptr;
    }

    bool isRunning() const { return running_.load (std::memory_order_acquire); }

private:
    void run()
    {
        const auto init = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
        const bool shouldUninit = SUCCEEDED (init);
        if (client_ != nullptr)
            client_->Start();
        for (;;)
        {
            const DWORD wait = event_ != nullptr
                ? WaitForSingleObject (event_, 2000) : WAIT_TIMEOUT;
            juce::ignoreUnused (wait);
            if (exit_.load (std::memory_order_acquire))
                break;
            if (capture_ != nullptr && owner_ != nullptr)
                pumpOnce();
            if (exit_.load (std::memory_order_acquire))
                break;
        }
        if (client_ != nullptr)
            client_->Stop();
        if (shouldUninit)
            CoUninitialize();
    }

    void pumpOnce() noexcept
    {
        try
        {
            UINT32 packets = 0;
            if (FAILED (capture_->GetNextPacketSize (&packets)))
                return;
            while (packets > 0)
            {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED (capture_->GetBuffer (&data, &frames, &flags, nullptr, nullptr)))
                    return;
                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0
                    || data == nullptr;
                appendPacket (silent ? nullptr : data, (int) frames);
                capture_->ReleaseBuffer (frames);
                if (exit_.load (std::memory_order_acquire))
                    return;
                if (FAILED (capture_->GetNextPacketSize (&packets)))
                    return;
            }
        }
        catch (...)
        {
        }
    }

    void appendPacket (const BYTE* data, int frames) noexcept
    {
        int consumed = 0;
        while (consumed < frames)
        {
            const int room = blockSize_ - pending_;
            const int take = juce::jmin (room, frames - consumed);
            if (take <= 0)
            {
                fireBlock();
                continue;
            }
            if (data == nullptr)
            {
                for (int ch = 0; ch < numChannels_; ++ch)
                    std::memset (planar_[(size_t) ch].data() + pending_, 0,
                                 sizeof (float) * (size_t) take);
            }
            else
            {
                writeSamples (data, consumed, pending_, take);
            }
            pending_ += take;
            consumed += take;
            if (pending_ >= blockSize_)
                fireBlock();
        }
    }

    void writeSamples (const BYTE* data, int srcOffset, int dstOffset, int count) noexcept
    {
        const int kept = juce::jmin (numChannels_, 2);
        for (int i = 0; i < count; ++i)
        {
            float s0 = 0.0f, s1 = 0.0f;
            readFrame (data, srcOffset + i, s0, s1);
            if (kept > 0)
                planar_[0].data()[dstOffset + i] = s0;
            if (kept > 1)
                planar_[1].data()[dstOffset + i] = (srcChannels_ > 1 ? s1 : s0);
        }
    }

    void readFrame (const BYTE* data, int frame, float& s0, float& s1) const noexcept
    {
        wasapiloopback::decodeFrame (data, frame, srcChannels_, srcTag_, srcBits_, s0, s1);
    }

    void fireBlock() noexcept
    {
        if (pending_ <= 0 || owner_ == nullptr)
        {
            pending_ = 0;
            return;
        }
        for (int ch = 0; ch < numChannels_; ++ch)
            inputPtrs_[(size_t) ch] = planar_[(size_t) ch].data();
        owner_->fireCallback (inputPtrs_.data(), numChannels_);
        pending_ = 0;
    }

    std::thread thread_;
    std::atomic<bool> exit_ { false };
    std::atomic<bool> running_ { false };
    IAudioClient* client_ = nullptr;
    IAudioCaptureClient* capture_ = nullptr;
    HANDLE event_ = nullptr;
    WasapiLoopbackDevice* owner_ = nullptr;
    int numChannels_ = 0;
    int blockSize_ = 0;
    int srcChannels_ = 0;
    int srcTag_ = 0;
    int srcBits_ = 0;
    int pending_ = 0;
    std::vector<std::vector<float>> planar_;
    std::vector<const float*> inputPtrs_;
};

struct WasapiLoopbackDevice::Handles
{
    ComRef<IAudioClient> client;
    ComRef<IAudioCaptureClient> capture;
    HANDLE event = nullptr;
    REFERENCE_TIME streamLatency = 0;
    int srcChannels = 0;
    int srcTag = 0;
    int srcBits = 0;
    void releaseClients()
    {
        client.resetAndGetPointerAddress();
        capture.resetAndGetPointerAddress();
        event = nullptr;
        srcChannels = 0;
        srcTag = 0;
        srcBits = 0;
        streamLatency = 0;
    }
};

WasapiLoopbackDevice::WasapiLoopbackDevice (const juce::String& deviceName)
    : juce::AudioIODevice (deviceName, "WASAPI Loopback"),
      h_ (std::make_unique<Handles>()),
      targetExe_ (juce::String (wasapiloopback::appExeFromName (deviceName.toStdString())))
{
}

WasapiLoopbackDevice::~WasapiLoopbackDevice()
{
    close();
}

juce::StringArray WasapiLoopbackDevice::getOutputChannelNames()
{
    return {}; // capture-only: outputs are cleared
}

juce::StringArray WasapiLoopbackDevice::getInputChannelNames()
{
    const int n = openFlag_.load (std::memory_order_acquire)
        ? numCaptureChannels_ : 2;
    juce::StringArray names;
    for (int i = 0; i < n; ++i)
        names.add ("Loopback " + juce::String (i + 1));
    return names;
}

juce::Array<double> WasapiLoopbackDevice::getAvailableSampleRates()
{
    return { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 };
}

juce::Array<int> WasapiLoopbackDevice::getAvailableBufferSizes()
{
    return { 64, 128, 256, 512, 1024, 2048 };
}

int WasapiLoopbackDevice::getDefaultBufferSize()
{
    return 480;
}

juce::String WasapiLoopbackDevice::open (const juce::BigInteger& inputChannels,
                                         const juce::BigInteger& outputChannels,
                                         double sampleRate, int bufferSizeSamples)
{
    juce::ignoreUnused (outputChannels);
    const juce::ScopedLock sl (stateLock_);
    close();
    lastError_.clear();

    if (sampleRate <= 0.0 || bufferSizeSamples <= 0)
    {
        lastError_ = "Invalid sample rate or buffer size.";
        return lastError_;
    }

    int requested = 0;
    for (int i = 0; i < 64; ++i)
        if (inputChannels[i]) ++requested;
    if (requested <= 0)
        requested = 2;

    const auto init = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
    const bool shouldUninit = SUCCEEDED (init);

    juce::String error;
    auto& h = *h_;
    h.releaseClients();

    const bool appCapture = targetExe_.isNotEmpty();
    HRESULT hr = S_OK;
    ComRef<IMMDevice> endpoint;
    int mixChannels = 2;

    if (! appCapture)
    {
        ComRef<IMMDeviceEnumerator> enumerator;
        hr = CoCreateInstance (__uuidof (MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                               __uuidof (IMMDeviceEnumerator),
                               reinterpret_cast<void**> (enumerator.resetAndGetPointerAddress()));
        if (FAILED (hr) || ! enumerator)
        {
            error = hresultMessage ("No default render endpoint", hr);
        }

        if (error.isEmpty())
        {
            hr = enumerator->GetDefaultAudioEndpoint (eRender, eMultimedia,
                                                     endpoint.resetAndGetPointerAddress());
            if (FAILED (hr) || ! endpoint)
                error = hresultMessage ("No default render endpoint", hr);
        }

        WAVEFORMATEX* mix = nullptr;
        if (error.isEmpty())
        {
            ComRef<IAudioClient> probe;
            hr = endpoint->Activate (__uuidof (IAudioClient), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void**> (probe.resetAndGetPointerAddress()));
            if (FAILED (hr) || ! probe)
            {
                error = hresultMessage ("Audio client unavailable", hr);
            }
            else
            {
                hr = probe->GetMixFormat (&mix);
                if (FAILED (hr) || mix == nullptr)
                    error = hresultMessage ("Mix format unavailable", hr);
            }
        }

        mixChannels = (mix != nullptr) ? (int) mix->nChannels : 2;
        if (mix != nullptr)
            CoTaskMemFree (mix);
    }

    const int numChannels = juce::jmin (2, juce::jmax (1, juce::jmin (requested, mixChannels)));

    WAVEFORMATEXTENSIBLE wanted {};
    std::memset (&wanted, 0, sizeof (wanted));
    wanted.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wanted.Format.nChannels = (WORD) numChannels;
    wanted.Format.nSamplesPerSec = (DWORD) std::lround (sampleRate);
    wanted.Format.wBitsPerSample = 32;
    wanted.Format.nBlockAlign = (WORD) (numChannels * 4);
    wanted.Format.nAvgBytesPerSec = wanted.Format.nSamplesPerSec * wanted.Format.nBlockAlign;
    wanted.Format.cbSize = (WORD) (sizeof (WAVEFORMATEXTENSIBLE) - sizeof (WAVEFORMATEX));
    wanted.Samples.wValidBitsPerSample = 32;
    wanted.dwChannelMask = (numChannels > 1) ? 3 : 4;
    wanted.SubFormat = { 0x00000003, 0x0000, 0x0010,
                         { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

    if (error.isEmpty())
    {
        if (appCapture)
        {
            // The app is matched by executable name each time the device
            // opens, so a restarted app is found again. The audio client comes
            // from the process-loopback virtual device, not an endpoint.
            const DWORD pid = findAppRootPid (targetExe_);
            if (pid == 0)
            {
                error = targetExe_ + " is not playing audio.";
            }
            else
            {
                hr = activateProcessLoopback (pid, h.client);
                if (FAILED (hr) || ! h.client)
                    error = hresultMessage ("Per-app capture unavailable (needs Windows 11)", hr);
            }
        }
        else
        {
            hr = endpoint->Activate (__uuidof (IAudioClient), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void**> (h.client.resetAndGetPointerAddress()));
            if (FAILED (hr) || ! h.client)
                error = hresultMessage ("Audio client unavailable", hr);
        }
    }

    if (error.isEmpty())
    {
        const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK
            | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        hr = h.client->Initialize (AUDCLNT_SHAREMODE_SHARED, flags,
                                   0, 0, &wanted.Format, nullptr);
        if (FAILED (hr))
        {
            error = hresultMessage (appCapture ? "App capture init failed"
                                               : "Loopback shared-mode init failed", hr);
        }
        else
        {
            h.event = CreateEvent (nullptr, FALSE, FALSE, nullptr);
            if (h.event == nullptr)
                error = "Loopback event unavailable.";
            else if (FAILED (hr = h.client->SetEventHandle (h.event)))
                error = hresultMessage ("Loopback event rejected", hr);
            else if (FAILED (hr = h.client->GetService (__uuidof (IAudioCaptureClient),
                                    reinterpret_cast<void**> (h.capture.resetAndGetPointerAddress())))
                     || ! h.capture)
                error = hresultMessage ("Capture client unavailable", hr);
            else if (FAILED (hr = h.client->GetStreamLatency (&h.streamLatency)))
            {
                // Process-loopback clients may not report a latency; treat it
                // as zero rather than failing an otherwise working stream.
                if (appCapture)
                    h.streamLatency = 0;
                else
                    error = hresultMessage ("Stream latency unavailable", hr);
            }
        }
    }

    // The client was initialized with `wanted` (float32 at numChannels), and
    // AUTOCONVERTPCM delivers packets in exactly that format. GetMixFormat
    // describes the endpoint, not our stream: on a 5.1/7.1 endpoint its
    // channel count made the pump step past each packet.
    if (error.isEmpty())
    {
        h.srcChannels = numChannels;
        h.srcTag = 3; // IEEE float, the SubFormat asked for above
        h.srcBits = 32;
    }

    if (shouldUninit)
        CoUninitialize();

    if (error.isNotEmpty())
    {
        if (h.event != nullptr)
        {
            CloseHandle (h.event);
            h.event = nullptr;
        }
        h.releaseClients();
        lastError_ = error;
        return lastError_;
    }

    numCaptureChannels_ = numChannels;
    bufferSizeSamples_ = bufferSizeSamples;
    sampleRate_ = sampleRate;
    const double latencySec = (double) h.streamLatency / 10000000.0;
    inputLatencySamples_ = (int) std::lround (latencySec * sampleRate) + bufferSizeSamples;
    openFlag_.store (true, std::memory_order_release);
    return {};
}

void WasapiLoopbackDevice::close()
{
    const juce::ScopedLock sl (stateLock_);
    stop();
    auto& h = *h_;
    if (h.event != nullptr)
    {
        CloseHandle (h.event);
        h.event = nullptr;
    }
    h.releaseClients();
    openFlag_.store (false, std::memory_order_release);
    bufferSizeSamples_ = 0;
    sampleRate_ = 0.0;
    inputLatencySamples_ = 0;
}

bool WasapiLoopbackDevice::isOpen()
{
    return openFlag_.load (std::memory_order_acquire);
}

void WasapiLoopbackDevice::start (juce::AudioIODeviceCallback* callback)
{
    const juce::ScopedLock sl (stateLock_);
    if (callback_ == callback && isPlaying())
        return;
    stop();
    if (! openFlag_.load (std::memory_order_acquire))
    {
        lastError_ = "Device is not open.";
        return;
    }
    if (callback == nullptr)
    {
        lastError_ = "No callback.";
        return;
    }
    auto& h = *h_;
    if (h.client.get() == nullptr || h.capture.get() == nullptr || h.event == nullptr)
    {
        lastError_ = "Device is not open.";
        return;
    }
    callback_ = callback;
    callback_->audioDeviceAboutToStart (this);
    if (reader_ == nullptr)
        reader_ = std::make_unique<Reader>();
    const bool ok = reader_->startThread (h.client.get(), h.capture.get(), h.event, this,
                                          numCaptureChannels_, bufferSizeSamples_,
                                          h.srcChannels, h.srcTag, h.srcBits);
    if (! ok)
    {
        callback_ = nullptr;
        lastError_ = "Loopback thread failed to start.";
        return;
    }
    playingFlag_.store (true, std::memory_order_release);
}

void WasapiLoopbackDevice::stop()
{
    if (reader_ != nullptr)
        reader_->stopThread();
    if (callback_ != nullptr)
    {
        callback_->audioDeviceStopped();
        callback_ = nullptr;
    }
    playingFlag_.store (false, std::memory_order_release);
}

bool WasapiLoopbackDevice::isPlaying()
{
    return playingFlag_.load (std::memory_order_acquire)
        && reader_ != nullptr && reader_->isRunning();
}

juce::String WasapiLoopbackDevice::getLastError()
{
    const juce::ScopedLock sl (stateLock_);
    return lastError_;
}

int WasapiLoopbackDevice::getCurrentBufferSizeSamples()
{
    return bufferSizeSamples_;
}

double WasapiLoopbackDevice::getCurrentSampleRate()
{
    return sampleRate_;
}

int WasapiLoopbackDevice::getCurrentBitDepth()
{
    return 32;
}

juce::BigInteger WasapiLoopbackDevice::getActiveOutputChannels() const
{
    return {}; // capture-only
}

juce::BigInteger WasapiLoopbackDevice::getActiveInputChannels() const
{
    juce::BigInteger active;
    for (int i = 0; i < numCaptureChannels_; ++i)
        active.setBit (i);
    return active;
}

int WasapiLoopbackDevice::getOutputLatencyInSamples()
{
    return 0;
}

int WasapiLoopbackDevice::getInputLatencyInSamples()
{
    return inputLatencySamples_;
}

void WasapiLoopbackDevice::fireCallback (const float* const* inputs, int numInputs) noexcept
{
    auto* cb = callback_; // set/cleared on the message thread, read here
    if (cb == nullptr)
        return;
    try
    {
        juce::AudioIODeviceCallbackContext context {};
        cb->audioDeviceIOCallbackWithContext (inputs, numInputs,
                                             nullptr, 0, bufferSizeSamples_, context);
    }
    catch (...)
    {
    }
}

WasapiLoopbackDeviceType::WasapiLoopbackDeviceType()
    : juce::AudioIODeviceType (kTypeName)
{
}

void WasapiLoopbackDeviceType::scanForDevices()
{
    // One entry per executable that owns an audio session right now. The scan
    // is a COM walk of the render endpoints, so callers that list devices
    // often (the engine's cached snapshot) pay it once per refresh.
    juce::StringArray apps;
    for (const auto& session : enumerateAppSessions())
        apps.addIfNotAlreadyThere (juce::String (wasapiloopback::appDeviceName (
            session.exeName.toStdString())));
    apps.sort (true);
    appDeviceNames_ = apps;
}

juce::StringArray WasapiLoopbackDeviceType::getDeviceNames (bool) const
{
    juce::StringArray names;
    names.add (WasapiLoopbackDevice::kDeviceName);
    names.addArray (appDeviceNames_);
    return names;
}

int WasapiLoopbackDeviceType::getDefaultDeviceIndex (bool) const
{
    return 0;
}

int WasapiLoopbackDeviceType::getIndexOfDevice (juce::AudioIODevice* device, bool) const
{
    if (dynamic_cast<WasapiLoopbackDevice*> (device) == nullptr)
        return -1;
    return getDeviceNames (true).indexOf (device->getName());
}

juce::AudioIODevice* WasapiLoopbackDeviceType::createDevice (const juce::String& outputDeviceName,
                                                            const juce::String& inputDeviceName)
{
    // Output names are ignored on purpose: callers pass one name for both.
    for (const auto& name : { outputDeviceName, inputDeviceName })
        if (wasapiloopback::isLoopbackDeviceName (name.toStdString()))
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

#elif ! defined (PLUGINRACK_HAVE_PIPEWIRE) // no per-app capture backend on this build

// Never instantiated off Windows; defined so the unique_ptrs can destroy.
class WasapiLoopbackDevice::Reader {};
struct WasapiLoopbackDevice::Handles {};

WasapiLoopbackDevice::WasapiLoopbackDevice (const juce::String& deviceName)
    : juce::AudioIODevice (deviceName, "WASAPI Loopback")
{
}
WasapiLoopbackDevice::~WasapiLoopbackDevice() = default;
juce::StringArray WasapiLoopbackDevice::getOutputChannelNames() { return {}; }
juce::StringArray WasapiLoopbackDevice::getInputChannelNames() { return {}; }
juce::Array<double> WasapiLoopbackDevice::getAvailableSampleRates() { return {}; }
juce::Array<int> WasapiLoopbackDevice::getAvailableBufferSizes() { return {}; }
int WasapiLoopbackDevice::getDefaultBufferSize() { return 0; }
juce::String WasapiLoopbackDevice::open (const juce::BigInteger&, const juce::BigInteger&,
                                         double, int)
{
    lastError_ =
#if defined(__linux__)
        "Loopback capture is not supported on this platform.";
#else
        "WASAPI loopback is not supported on this platform.";
#endif
    return lastError_;
}
void WasapiLoopbackDevice::close() {}
bool WasapiLoopbackDevice::isOpen() { return false; }
void WasapiLoopbackDevice::start (juce::AudioIODeviceCallback*) {}
void WasapiLoopbackDevice::stop() {}
bool WasapiLoopbackDevice::isPlaying() { return false; }
juce::String WasapiLoopbackDevice::getLastError() { return lastError_; }
int WasapiLoopbackDevice::getCurrentBufferSizeSamples() { return 0; }
double WasapiLoopbackDevice::getCurrentSampleRate() { return 0.0; }
int WasapiLoopbackDevice::getCurrentBitDepth() { return 0; }
juce::BigInteger WasapiLoopbackDevice::getActiveOutputChannels() const { return {}; }
juce::BigInteger WasapiLoopbackDevice::getActiveInputChannels() const { return {}; }
int WasapiLoopbackDevice::getOutputLatencyInSamples() { return 0; }
int WasapiLoopbackDevice::getInputLatencyInSamples() { return 0; }

WasapiLoopbackDeviceType::WasapiLoopbackDeviceType()
    : juce::AudioIODeviceType (kTypeName)
{
}
void WasapiLoopbackDeviceType::scanForDevices() {}
juce::StringArray WasapiLoopbackDeviceType::getDeviceNames (bool) const { return {}; }
int WasapiLoopbackDeviceType::getDefaultDeviceIndex (bool) const { return -1; }
int WasapiLoopbackDeviceType::getIndexOfDevice (juce::AudioIODevice*, bool) const { return -1; }
juce::AudioIODevice* WasapiLoopbackDeviceType::createDevice (const juce::String&, const juce::String&)
{
    return nullptr;
}

namespace WasapiLoopback {
juce::String registerWith (juce::AudioDeviceManager&)
{
    return {};
}
} // namespace WasapiLoopback

#endif
