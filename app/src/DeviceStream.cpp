#include "DeviceStream.h"

#include "AppPaths.h"
#include "DeviceNames.h"
#include "RealtimeThread.h"
#include "WasapiLoopbackCapture.h"
#include "WindowsEndpointFormat.h"

#include <pluginrack/DeviceTypePolicy.h>
#include <pluginrack/OutputBufferPolicy.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>
#include <utility>

#if JUCE_WINDOWS
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <objbase.h>
#include <propidl.h>
#endif

#if JUCE_LINUX && JUCE_JACK
#include "BackendLogGate.h"
#include <cstdio>
#include <dlfcn.h>
#endif

namespace {
// Every declick ramp the streams apply is this length, so the fade in, the
// fade out and the resume ramp stay in step.
constexpr int kDeclickSamples = 64;

// Ramp gain at step (0-based) of length samples, rising from near silence to
// near unity. Both ends stop one step short of 0 and 1 so a block boundary
// never starts or ends on a hard sample.
float fadeInGain(int step, int length) {
    return (float)(step + 1) / (float)(length + 1);
}

float fadeOutGain(int step, int length) {
    return 1.0f - fadeInGain(step, length);
}

// The stream whose callback is rendering on this thread right now.
thread_local const OutputPlayback* renderingStream = nullptr;

// Reads the first `count` samples of a cursor window out of its ring. Off the
// sample grid it draws a cubic curve through four samples: a straight line
// between two dulls the treble for as long as clock drift is being corrected.
void readWindow(const float* ring, int capacity,
                const pluginrack::CaptureReadCursor::Window& window,
                std::uint64_t written, int count, float* out) {
    if (count <= 0) return;
    const int startIndex = static_cast<int>(window.start % capacity);
    if (window.ratio == 1.0 && window.fraction == 0.0) {
        const int first = juce::jmin(count, capacity - startIndex);
        std::memcpy(out, ring + startIndex, sizeof(float) * static_cast<std::size_t>(first));
        std::memcpy(out + first, ring, sizeof(float) * static_cast<std::size_t>(count - first));
        return;
    }
    // Neighbours outside the written samples repeat the last one inside: the
    // producer may be filling the slot behind the newest sample right now.
    const auto newest = static_cast<int>(static_cast<std::int64_t>(written) - 1 - window.start);
    const int oldest = window.start > 0 ? -1 : 0;
    const auto at = [&](int offset) {
        int index = startIndex + juce::jlimit(oldest, newest, offset);
        if (index < 0) index += capacity;
        return ring[index < capacity ? index : index - capacity];
    };
    for (int s = 0; s < count; ++s) {
        const double position = window.fraction + s * window.ratio;
        const int base = static_cast<int>(position);
        const float t = static_cast<float>(position - base);
        const float a = at(base - 1), b = at(base), c = at(base + 1), d = at(base + 2);
        out[s] = b + 0.5f * t * (c - a + t * (2.0f * a - 5.0f * b + 4.0f * c - d
                                              + t * (3.0f * (b - c) + d - a)));
    }
}

juce::String formatKhz(double rate) {
    double k = rate / 1000.0;
    if (std::abs(k - std::round(k)) < 0.001) {
        return juce::String((int)std::round(k)) + " kHz";
    }
    return juce::String(k, 1) + " kHz";
}

// Device type names registered by JUCE for the WASAPI modes. Normal shared
// WASAPI is deliberately tried first: the low-latency and exclusive modes are
// useful fallbacks, but forcing either one on every endpoint made the beta
// tuning path driver-dependent and prone to dropouts.
// ASIO (only when this build has JUCE_ASIO) is tried last.
juce::String deviceTypeName(std::string_view name) {
    return juce::String(name.data(), static_cast<int>(name.size()));
}

// Whether this build can reach an ASIO driver at all. Asking the policy to
// order a type we cannot create would just spend a failed probe.
[[maybe_unused]] bool asioAvailable() {
#if JUCE_ASIO
    return true;
#else
    return false;
#endif
}

// Endpoints remember the buffer size they settled on, so a later launch asks for
// it directly. Without this "Auto" let the driver hand back 960 on one launch
// and 480 on the next for the same device, which moved every latency derived
// from the clock period.
juce::CriticalSection bufferCacheLock;
std::map<juce::String, int> bufferCache;

int cachedBufferFor(const juce::String& deviceName) {
    const juce::ScopedLock sl(bufferCacheLock);
    const auto it = bufferCache.find(deviceName);
    // This cache only ever feeds Auto, so a manually negotiated size outside
    // the Auto range (16) must not be handed back to the next Auto open.
    return it != bufferCache.end()
               ? pluginrack::reusableRememberedBufferSize(it->second)
               : 0;
}

void rememberBufferFor(const juce::String& deviceName, int bufferSize) {
    if (deviceName.isEmpty() || !pluginrack::isAutoBufferSize(bufferSize)) return;
    const juce::ScopedLock sl(bufferCacheLock);
    bufferCache[deviceName] = bufferSize;
}

// Cached Windows default render endpoint name: learned during the existing
// device enumeration scan or when an output opens with the default alias.
juce::CriticalSection defaultOutputCacheLock;
juce::String cachedDefaultOutputName;

void rememberDefaultOutputName(const juce::String& deviceName) {
    if (deviceName.isEmpty() || isSystemDefaultName(deviceName)
        || isSilentDeviceName(deviceName)) {
        return;
    }
    const juce::ScopedLock sl(defaultOutputCacheLock);
    cachedDefaultOutputName = deviceName;
}

std::unique_ptr<juce::AudioIODeviceType> createTypeInstance(const juce::String& name) {
    // The loopback capture is a synthetic type, not a backend: it only exists
    // so "System loopback (WASAPI)" can be picked as an input device.
    if (name == WasapiLoopbackDeviceType::kTypeName)
        return std::unique_ptr<juce::AudioIODeviceType>(new WasapiLoopbackDeviceType());
    switch (pluginrack::deviceBackendOf(name.toRawUTF8())) {
        case pluginrack::DeviceBackend::SharedLowLatency:
            return std::unique_ptr<juce::AudioIODeviceType>(
                juce::AudioIODeviceType::createAudioIODeviceType_WASAPI(
                    juce::WASAPIDeviceMode::sharedLowLatency));
        case pluginrack::DeviceBackend::Exclusive:
            return std::unique_ptr<juce::AudioIODeviceType>(
                juce::AudioIODeviceType::createAudioIODeviceType_WASAPI(
                    juce::WASAPIDeviceMode::exclusive));
        case pluginrack::DeviceBackend::Shared:
            return std::unique_ptr<juce::AudioIODeviceType>(
                juce::AudioIODeviceType::createAudioIODeviceType_WASAPI(
                    juce::WASAPIDeviceMode::shared));
        case pluginrack::DeviceBackend::Asio:
            return std::unique_ptr<juce::AudioIODeviceType>(
                juce::AudioIODeviceType::createAudioIODeviceType_ASIO()); // null unless JUCE_ASIO
        case pluginrack::DeviceBackend::Jack:
            return std::unique_ptr<juce::AudioIODeviceType>(
                juce::AudioIODeviceType::createAudioIODeviceType_JACK()); // null unless JUCE_JACK
        case pluginrack::DeviceBackend::Alsa:
            return std::unique_ptr<juce::AudioIODeviceType>(
                juce::AudioIODeviceType::createAudioIODeviceType_ALSA());
        case pluginrack::DeviceBackend::Unknown:
            break;
    }
    return {};
}

#if JUCE_LINUX && JUCE_JACK
namespace linux_jack {
struct Api {
    using SetCallback = void (*)(void (*)(const char*));
    SetCallback setError = nullptr;
    SetCallback setInfo = nullptr;
};

const Api& api() {
    static const Api loaded = [] {
        Api found;
        void* library = dlopen("libjack.so.0", RTLD_LAZY);
        if (library == nullptr) library = dlopen("libjack.so", RTLD_LAZY);
        if (library == nullptr) return found;
        found.setError =
            reinterpret_cast<Api::SetCallback>(dlsym(library, "jack_set_error_function"));
        found.setInfo =
            reinterpret_cast<Api::SetCallback>(dlsym(library, "jack_set_info_function"));
        return found;
    }();
    return loaded;
}

pluginrack::BackendLogGate& gate() {
    static pluginrack::BackendLogGate logGate;
    return logGate;
}

bool& scanSawError() {
    thread_local bool saw = false;
    return saw;
}

void reportMessage(const char* message) {
    if (message == nullptr) return;
    if (gate().shouldLog(message)) std::fprintf(stderr, "%s\n", message);
}

void errorCallback(const char* message) {
    scanSawError() = true;
    reportMessage(message);
}

void infoCallback(const char* message) { reportMessage(message); }

bool installCallbacks() {
    const auto& jack = api();
    if (jack.setError == nullptr) return false;
    jack.setError(errorCallback);
    if (jack.setInfo != nullptr) jack.setInfo(infoCallback);
    return true;
}

void scanForDevices(juce::AudioIODeviceType& type) {
    if (!installCallbacks()) {
        type.scanForDevices();
        return;
    }
    gate().setAvailable(false);
    scanSawError() = false;
    type.scanForDevices();
    gate().setAvailable(!scanSawError());
}
} // namespace linux_jack
#endif

// The backend order for a stream role on this platform: the Windows list of
// WASAPI modes and ASIO there, JACK then ALSA elsewhere.
std::vector<std::string_view> platformTypeOrder(pluginrack::StreamRole role,
                                                bool preferExclusive) {
#if JUCE_WINDOWS
    return pluginrack::deviceTypeOrder(role, preferExclusive, asioAvailable());
#else
    juce::ignoreUnused(role, preferExclusive);
    return pluginrack::posixDeviceTypeOrder();
#endif
}

// Returns the type of this name registered with the manager, creating and
// adding it via AudioDeviceManager::addAudioDeviceType when it is missing.
// Null when the platform cannot provide it (e.g. WASAPI off Windows).
juce::AudioIODeviceType* ensureTypeRegistered(juce::AudioDeviceManager& manager,
                                              const juce::String& typeName) {
    for (auto* type : manager.getAvailableDeviceTypes())
        if (type->getTypeName() == typeName)
            return type;
    auto fresh = createTypeInstance(typeName);
    if (fresh == nullptr)
        return nullptr;
    auto* raw = fresh.get();
    manager.addAudioDeviceType(std::move(fresh));
#if JUCE_LINUX && JUCE_JACK
    if (typeName == deviceTypeName(pluginrack::DeviceTypeNames::jack))
        linux_jack::scanForDevices(*raw);
    else
#endif
        raw->scanForDevices(); // the manager only scanned the types it had before
    return raw;
}

#if JUCE_WINDOWS
// Process-wide record of Windows endpoint default formats this process
// rewrote, keyed by endpoint id: the format as seen before the first rewrite.
// First touch wins, so a second request never stores an already-changed value
// as the original. The PolicyConfig access below mirrors
// WindowsEndpointFormat.cpp (same Vista-era interface and member order);
// only the read path and the record live here, next to the code that decides
// a rewrite is needed.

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

private:
    ComClass* p = nullptr;
};

GUID makeFormatGuid (unsigned long a, unsigned short b, unsigned short c,
                     const unsigned char (&tail)[8])
{
    GUID g {};
    g.Data1 = a; g.Data2 = b; g.Data3 = c;
    for (int i = 0; i < 8; ++i) g.Data4[i] = tail[i];
    return g;
}

// PKEY_Device_FriendlyName: the value JUCE names its WASAPI endpoints with.
PROPERTYKEY formatFriendlyNameKey()
{
    PROPERTYKEY key {};
    key.fmtid = makeFormatGuid (0xa45c254e, 0xdf1c, 0x4efd,
                                { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 });
    key.pid = 14;
    return key;
}

GUID formatPolicyConfigVistaClassId()
{
    return makeFormatGuid (0x294935ce, 0xf637, 0x4e7c,
                           { 0xa4, 0x1b, 0xab, 0x25, 0x54, 0x60, 0xb8, 0x62 });
}

GUID formatPolicyConfigVistaInterfaceId()
{
    return makeFormatGuid (0x568b9108, 0x44bf, 0x40b4,
                           { 0x90, 0x06, 0x86, 0xaf, 0xe5, 0xb5, 0xa6, 0x20 });
}

// Same declaration as WindowsEndpointFormat.cpp: only the three members used
// here are declared, in the same order, so the vtable layout matches.
struct IPolicyConfigVista : public IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE getMixFormat (PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE getDeviceFormat (PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE setDeviceFormat (PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
};

bool formatLooksLikeAudio (const WAVEFORMATEX* format)
{
    if (format == nullptr)
        return false;

    return format->nChannels > 0 && format->nChannels <= 64
        && format->nSamplesPerSec >= 8000 && format->nSamplesPerSec <= 384000
        && (format->wBitsPerSample == 8 || format->wBitsPerSample == 16
            || format->wBitsPerSample == 24 || format->wBitsPerSample == 32);
}

// The endpoint id is what PolicyConfig keys on; the app only knows the name.
// COM must already be initialized by the caller.
juce::String findFormatEndpointId (bool wantInput, const juce::String& name)
{
    ComRef<IMMDeviceEnumerator> enumerator;
    if (FAILED (CoCreateInstance (__uuidof (MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof (IMMDeviceEnumerator),
                                  reinterpret_cast<void**> (enumerator.resetAndGetPointerAddress()))))
        return {};

    ComRef<IMMDeviceCollection> devices;
    if (FAILED (enumerator->EnumAudioEndpoints (wantInput ? eCapture : eRender,
                                                DEVICE_STATE_ACTIVE,
                                                devices.resetAndGetPointerAddress())))
        return {};

    UINT count = 0;
    if (FAILED (devices->GetCount (&count)))
        return {};

    const auto key = formatFriendlyNameKey();

    for (UINT i = 0; i < count; ++i)
    {
        ComRef<IMMDevice> device;
        if (FAILED (devices->Item (i, device.resetAndGetPointerAddress())))
            continue;

        ComRef<IPropertyStore> store;
        if (FAILED (device->OpenPropertyStore (STGM_READ, store.resetAndGetPointerAddress())))
            continue;

        PROPVARIANT value;
        PropVariantInit (&value);
        const auto read = store->GetValue (key, &value);
        const juce::String friendly (SUCCEEDED (read) && value.vt == VT_LPWSTR && value.pwszVal != nullptr
                                         ? juce::String (value.pwszVal)
                                         : juce::String());
        PropVariantClear (&value);

        if (friendly.isEmpty() || friendly != name)
            continue;

        LPWSTR id = nullptr;
        if (SUCCEEDED (device->GetId (&id)) && id != nullptr)
        {
            const juce::String result (id);
            CoTaskMemFree (id);
            return result;
        }
    }

    return {};
}

// COM must already be initialized by the caller.
bool readFormatEndpointFormat (const juce::String& endpointId, WAVEFORMATEXTENSIBLE& out)
{
    ComRef<IPolicyConfigVista> policy;
    if (FAILED (CoCreateInstance (formatPolicyConfigVistaClassId(), nullptr, CLSCTX_ALL,
                                  formatPolicyConfigVistaInterfaceId(),
                                  reinterpret_cast<void**> (policy.resetAndGetPointerAddress())))
        || ! policy)
        return false;

    const auto idText = endpointId.toWideCharPointer();
    WAVEFORMATEX* current = nullptr;
    const bool ok = SUCCEEDED (policy->getDeviceFormat (idText, 0, &current))
                 && formatLooksLikeAudio (current);
    if (ok)
    {
        const auto extra = static_cast<size_t> (current->cbSize);
        const auto maxExtra = sizeof (WAVEFORMATEXTENSIBLE) - sizeof (WAVEFORMATEX);
        std::memset (&out, 0, sizeof (out));
        std::memcpy (&out, current, sizeof (WAVEFORMATEX) + juce::jmin (extra, maxExtra));
    }
    if (current != nullptr) CoTaskMemFree (current);
    return ok;
}

juce::CriticalSection originalFormatsLock;
std::map<juce::String, WAVEFORMATEXTENSIBLE> originalFormats;

juce::File originalFormatsJournal()
{
    return appPaths::file ("endpoint-formats.journal");
}

juce::String formatToHex (const WAVEFORMATEXTENSIBLE& format)
{
    const auto extra = static_cast<size_t> (format.Format.cbSize);
    const auto maxExtra = sizeof (WAVEFORMATEXTENSIBLE) - sizeof (WAVEFORMATEX);
    const auto size = sizeof (WAVEFORMATEX) + juce::jmin (extra, maxExtra);
    const auto* bytes = reinterpret_cast<const unsigned char*> (&format);
    juce::String hex;
    hex.preallocateBytes (static_cast<size_t> (size) * 2);
    for (size_t i = 0; i < size; ++i)
        hex += juce::String::toHexString (static_cast<int> (bytes[i])).paddedLeft ('0', 2);
    return hex;
}

bool formatFromHex (const juce::String& text, WAVEFORMATEXTENSIBLE& out)
{
    if (text.length() < static_cast<int> (sizeof (WAVEFORMATEX)) * 2
        || text.length() % 2 != 0)
        return false;
    const auto size = static_cast<size_t> (text.length() / 2);
    juce::MemoryBlock bytes (size);
    auto* target = static_cast<unsigned char*> (bytes.getData());
    const auto nibble = [] (juce_wchar c) -> int
    {
        if (c >= '0' && c <= '9') return static_cast<int> (c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<int> (c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return static_cast<int> (c - 'A' + 10);
        return -1;
    };
    for (size_t i = 0; i < size; ++i)
    {
        const auto high = nibble (text[static_cast<int> (i) * 2]);
        const auto low = nibble (text[static_cast<int> (i) * 2 + 1]);
        if (high < 0 || low < 0)
            return false;
        target[i] = static_cast<unsigned char> ((high << 4) | low);
    }
    std::memset (&out, 0, sizeof (out));
    std::memcpy (&out, bytes.getData(), juce::jmin (bytes.getSize(), sizeof (out)));
    return formatLooksLikeAudio (&out.Format);
}

// The journal is the only record that survives a crash: the in-memory map dies
// with the process, and TerminateProcess skips every destructor.
void loadFormatJournalLocked()
{
    const auto file = originalFormatsJournal();
    if (! file.existsAsFile())
        return;
    const auto lines = juce::StringArray::fromLines (file.loadFileAsString());
    for (int i = 0; i + 1 < lines.size(); i += 2)
    {
        const auto& idLine = lines[i];
        const auto& formatLine = lines[i + 1];
        if (! idLine.startsWith ("ID ") || ! formatLine.startsWith ("FMT "))
            continue;
        const auto id = idLine.fromFirstOccurrenceOf ("ID ", false, false);
        WAVEFORMATEXTENSIBLE format {};
        if (id.isNotEmpty() && formatFromHex (formatLine.fromFirstOccurrenceOf ("FMT ", false, false),
                                              format)
            && originalFormats.find (id) == originalFormats.end())
            originalFormats[id] = format;
    }
}

void writeFormatJournalLocked()
{
    juce::String text;
    for (const auto& [id, format] : originalFormats)
        text += "ID " + id + "\nFMT " + formatToHex (format) + "\n";
    const auto file = originalFormatsJournal();
    if (text.isEmpty())
        file.deleteFile();
    else
        juce::ignoreUnused (file.replaceWithText (text));
}

// Records the endpoint's current default format the first time this process
// is about to change it. Records nothing when the endpoint is unknown, when
// its format cannot be read, or when it already matches wantedRate (the write
// below is then a no-op too, mirroring setDefaultSampleRate's 1 Hz tolerance).
void noteOriginalFormatOnce (const juce::String& endpointName, bool wantInput, double wantedRate)
{
    if (endpointName.isEmpty() || wantedRate <= 0.0)
        return;

    // The caller may already hold COM on this thread, so a changed-mode
    // result is not a failure; only a successful init needs the matching
    // uninit.
    const auto init = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
    const bool shouldUninit = SUCCEEDED (init);

    const auto endpointId = findFormatEndpointId (wantInput, endpointName);
    if (endpointId.isNotEmpty())
    {
        const juce::ScopedLock sl (originalFormatsLock);
        if (originalFormats.find (endpointId) == originalFormats.end())
        {
            WAVEFORMATEXTENSIBLE current {};
            if (readFormatEndpointFormat (endpointId, current)
                && std::abs (static_cast<double> (current.Format.nSamplesPerSec) - wantedRate) >= 1.0)
            {
                originalFormats[endpointId] = current;
                // Written before the rewrite below, so a crash between the
                // system change and this process's exit still has a record.
                writeFormatJournalLocked();
            }
        }
    }

    if (shouldUninit)
        CoUninitialize();
}

// Writes every recorded original back through PolicyConfig. Never throws:
// teardown paths call this, and a failing restore must not take the shutdown
// down with it.
void restoreOriginalFormatsImpl() noexcept
{
    try
    {
        std::map<juce::String, WAVEFORMATEXTENSIBLE> pending;
        {
            const juce::ScopedLock sl (originalFormatsLock);
            loadFormatJournalLocked();
            originalFormats.swap (pending);
        }
        if (pending.empty())
            return;

        const auto init = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
        const bool shouldUninit = SUCCEEDED (init);
        std::map<juce::String, WAVEFORMATEXTENSIBLE> failed;
        {
            ComRef<IPolicyConfigVista> policy;
            if (SUCCEEDED (CoCreateInstance (formatPolicyConfigVistaClassId(), nullptr, CLSCTX_ALL,
                                             formatPolicyConfigVistaInterfaceId(),
                                             reinterpret_cast<void**> (policy.resetAndGetPointerAddress())))
                && policy)
            {
                for (const auto& [endpointId, saved] : pending)
                {
                    const auto idText = endpointId.toWideCharPointer();
                    WAVEFORMATEXTENSIBLE restore = saved;
                    const auto result = policy->setDeviceFormat (idText, &restore.Format,
                                                                 &restore.Format);
                    if (FAILED (result))
                        failed[endpointId] = saved;
                    juce::Logger::writeToLog ("device: restore endpoint format id=\""
                        + endpointId + "\" rate=" + juce::String ((int) saved.Format.nSamplesPerSec)
                        + (SUCCEEDED (result) ? " ok" : " failed"));
                }
            }
            else
            {
                // No PolicyConfig right now (for example the device service is
                // still starting): keep every entry for the next launch.
                failed = pending;
                juce::Logger::writeToLog ("device: restore endpoint formats skipped"
                                          " (policy config unavailable)");
            }
        }
        {
            const juce::ScopedLock sl (originalFormatsLock);
            originalFormats = std::move (failed);
            writeFormatJournalLocked();
        }
        if (shouldUninit)
            CoUninitialize();
    }
    catch (...)
    {
    }
}
#endif

// Opens preferredDeviceName (empty = system default) once, in the first device
// type that actually carries it, passing the full AudioDeviceSetup with the
// name explicit instead of relying on a wildcard match. The type is selected
// through AudioDeviceManager's setup XML so JUCE opens the requested endpoint
// directly; setCurrentAudioDeviceType would first open the system default,
// sleep 1.5 seconds, close it, and only then open the requested endpoint.
// There is deliberately no fallback chain and no retry: one attempt, then the
// caller reports the error and leaves the strip silent. On success returns the
// selected type name; on failure returns empty and sets errorOut.
juce::String openWithPreferredType(juce::AudioDeviceManager& manager,
                                   const juce::String& preferredDeviceName,
                                   bool wantInput,
                                   int numInputChannels,
                                   int numOutputChannels,
                                   double engineSampleRate,
                                   int requestedBufferSize,
                                   juce::String& errorOut,
                                   bool preferExclusive,
                                   pluginrack::StreamRole role,
                                   int duplexInputChannels,
                                   const juce::String& preferredBackendHint = {}) {
    if (duplexInputChannels > 0) {
        wantInput = true;
        numInputChannels = juce::jmax(1, duplexInputChannels);
    }
    // Only name lookups happen here (no driver probe). The first type that
    // carries the endpoint is the single attempt we make: every extra type is
    // another full WASAPI probe, and a startup that keeps failing for a minute
    // is worse than a strip that goes silent with a clear error.
    // The order itself comes from the shared policy so the clock can reach ASIO
    // first while captures and extra outputs stay on shareable types.
    juce::String effectiveHint = preferredBackendHint;
    if (effectiveHint.isEmpty() && preferredDeviceName.isNotEmpty()) {
        const auto policyOrder = platformTypeOrder(role, preferExclusive);
        effectiveHint = DeviceEnumeration::preferredTypeFor(wantInput, preferredDeviceName, policyOrder);
    }
    const auto hintStd = effectiveHint.toStdString();
    juce::StringArray typeOrder;
    for (const auto name : pluginrack::applyTypeHint(platformTypeOrder(role, preferExclusive),
                                                     hintStd))
        typeOrder.add(deviceTypeName(name));
    // The synthetic loopback type is only reachable by its own device names
    // (the system tap or an "App audio: ..." tap): no backend order can select
    // it, and those names are unique.
    if (wantInput && wasapiloopback::isLoopbackDeviceName(preferredDeviceName.toStdString()))
        typeOrder.insert(0, WasapiLoopbackDeviceType::kTypeName);

    juce::AudioIODeviceType* chosenType = nullptr;
    juce::String chosenTypeName;
    juce::StringArray chosenDeviceNames;
    for (const auto& typeName : typeOrder) {
        auto* type = ensureTypeRegistered(manager, typeName);
        if (type == nullptr)
            continue; // platform without this type (or ASIO built without JUCE_ASIO)
        // The per-app loopback list changes as apps start and stop, so the
        // registered instance is rescanned before each lookup.
        if (typeName == WasapiLoopbackDeviceType::kTypeName)
            type->scanForDevices();
        auto deviceNames = type->getDeviceNames(wantInput);
        const bool hasDevice = preferredDeviceName.isEmpty()
                                   ? !deviceNames.isEmpty()
                                   : deviceNames.contains(preferredDeviceName);
        if (!hasDevice) continue;
        chosenType = type;
        chosenTypeName = typeName;
        chosenDeviceNames = std::move(deviceNames);
        break;
    }

    if (chosenType == nullptr) {
        errorOut = preferredDeviceName.isEmpty()
                       ? juce::String("No audio device is available.")
                       : "No such device: " + preferredDeviceName;
        return {};
    }

    // Resolve the default to its actual endpoint name before building the XML.
    // An empty name in AudioDeviceSetup means "let the manager pick a default",
    // but the XML path treats two empty names as "no device".
    juce::String selectedDeviceName = preferredDeviceName;
    if (selectedDeviceName.isEmpty()) {
        const int defaultIndex = chosenType->getDefaultDeviceIndex(wantInput);
        if (defaultIndex < 0 || defaultIndex >= chosenDeviceNames.size()) {
            errorOut = "No audio device is available.";
            return {};
        }
        selectedDeviceName = chosenDeviceNames[defaultIndex];
        if (!wantInput) rememberDefaultOutputName(selectedDeviceName);
    }

    juce::AudioDeviceManager::AudioDeviceSetup setup;
    if (duplexInputChannels > 0) {
        // Duplex: ASIO uses one device name for both directions, so name it
        // as the output as well (a missing output name opens the device with
        // no output channels and the clock goes silently deaf).
        setup.inputDeviceName = selectedDeviceName;
        setup.outputDeviceName = selectedDeviceName;
    } else if (wantInput) {
        setup.inputDeviceName = selectedDeviceName;
    } else {
        setup.outputDeviceName = selectedDeviceName;
    }
    if (requestedBufferSize >= 0) {
        setup.sampleRate = engineSampleRate; // 0 = driver default
        // Auto asks for the size this endpoint accepted last time; 0 on a first
        // run lets the driver open, and the block below settles on its minimum.
        setup.bufferSize = requestedBufferSize > 0 ? requestedBufferSize
                                                   : cachedBufferFor(selectedDeviceName);
    }
    juce::XmlElement typeSetup("DEVICESETUP");
    typeSetup.setAttribute("deviceType", chosenTypeName);
    if (duplexInputChannels > 0) {
        typeSetup.setAttribute("audioInputDeviceName", selectedDeviceName);
        typeSetup.setAttribute("audioOutputDeviceName", selectedDeviceName);
    } else if (wantInput) {
        typeSetup.setAttribute("audioInputDeviceName", selectedDeviceName);
    } else {
        typeSetup.setAttribute("audioOutputDeviceName", selectedDeviceName);
    }
    auto err = manager.initialise(numInputChannels, numOutputChannels, &typeSetup, false,
                                  selectedDeviceName, &setup);
    auto* device = err.isEmpty() ? manager.getCurrentAudioDevice() : nullptr;
    if (err.isEmpty() && device == nullptr)
        err = "Could not open " + selectedDeviceName + ".";

    // Auto means "the lowest this endpoint supports", not "whatever the driver
    // felt like today". Settle on it now and remember it for the next launch.
    if (err.isEmpty() && requestedBufferSize <= 0) {
        std::vector<int> available;
        for (const int size : device->getAvailableBufferSizes()) available.push_back(size);
        const int current = device->getCurrentBufferSizeSamples();
        const int wanted = pluginrack::smallestSupportedBufferSize(available, current, 0);
        if (wanted > 0 && wanted != current) {
            auto liveSetup = manager.getAudioDeviceSetup();
            liveSetup.bufferSize = wanted;
            // A device may advertise a size it then refuses; keeping the opened
            // stream is better than failing the whole strip over a few ms.
            // Reopening replaces the WASAPI device, so it belongs on the
            // message thread with the device's own async reopen.
            juce::String setupError;
            DeviceThreading::runOnMessageThreadAndWait([&] {
                setupError = manager.setAudioDeviceSetup(liveSetup, true);
            });
            if (setupError.isEmpty()) {
                device = manager.getCurrentAudioDevice();
            }
        }
        if (device != nullptr) {
            rememberBufferFor(selectedDeviceName, device->getCurrentBufferSizeSamples());
        }
    }
    if (err.isEmpty() && requestedBufferSize > 0) {
        const int actual = device->getCurrentBufferSizeSamples();
        // Drivers (M-Audio Duo) negotiate their preferred block (480) even when
        // 32 was asked. Accept it when the negotiated size is one the driver
        // actually supports; only a size the driver never advertised is an error.
        const auto available = device->getAvailableBufferSizes();
        bool supported = false;
        for (const int size : available) if (size == actual) { supported = true; break; }
        if (actual != requestedBufferSize && !supported && !available.isEmpty()) {
            err = "The device does not support a " + juce::String(requestedBufferSize)
                + "-sample buffer.";
        } else if (actual != requestedBufferSize) {
            // Negotiated a supported size different from the ask: keep it.
            if (device != nullptr)
                rememberBufferFor(selectedDeviceName, actual);
        }
    }
    // Shared-mode Windows Audio is locked to the endpoint's default format: the
    // driver lists only that rate and AudioDeviceManager clamps any request to
    // it, so retrying the same rate never helps. Rewrite the endpoint's format
    // once, then reopen; a refusal falls through to the caller's error.
    if (err.isEmpty() && engineSampleRate > 0.0 && device != nullptr
        && std::abs (device->getCurrentSampleRate() - engineSampleRate) > 0.5)
    {
#if JUCE_WINDOWS
        // Record the endpoint's current default before the rewrite below, so
        // the process can put it back at shutdown. First touch wins and an
        // already-matching endpoint records nothing.
        noteOriginalFormatOnce (selectedDeviceName, wantInput, engineSampleRate);
#endif
        const auto formatErr = pluginrack::endpointformat::setDefaultSampleRate (
            selectedDeviceName, wantInput, engineSampleRate);

        juce::Logger::writeToLog ("device: format endpoint=\"" + selectedDeviceName
            + "\" rate=" + juce::String (engineSampleRate, 0)
            + " err=" + (formatErr.isEmpty() ? juce::String ("none") : formatErr));

        if (formatErr.isEmpty())
        {
            DeviceThreading::runOnMessageThreadAndWait([&] { manager.closeAudioDevice(); });
            err = manager.initialise (numInputChannels, numOutputChannels, &typeSetup, false,
                                      selectedDeviceName, &setup);
            device = err.isEmpty() ? manager.getCurrentAudioDevice() : nullptr;
            if (err.isEmpty() && device == nullptr)
                err = "Could not open " + selectedDeviceName + ".";
        }

        if (err.isEmpty() && device != nullptr
            && std::abs (device->getCurrentSampleRate() - engineSampleRate) > 0.5)
        {
            err = "Needs " + formatKhz (engineSampleRate) + " (device is "
                + formatKhz (device->getCurrentSampleRate()) + ")"
                + (formatErr.isEmpty() ? juce::String (" - the endpoint refused the format change")
                                       : " - " + formatErr);
        }
    }
    if (err.isNotEmpty()) {
        DeviceThreading::runOnMessageThreadAndWait([&] { manager.closeAudioDevice(); });
        if (pluginrack::deviceBackendOf(chosenTypeName.toStdString()) == pluginrack::DeviceBackend::Asio) {
            // ASIO drivers are single-client. Once the clock holds the
            // interface, any second PluginRack stream (or another application)
            // asking for it fails, and the raw driver error never says why.
            err += "\nASIO interfaces accept one client: close the other "
                   "stream or application using this interface, or give this "
                   "stream its Windows Audio device instead.";
        }
        errorOut = err;
        return {};
    }
    return chosenTypeName;
}
}

namespace DeviceStream {
void restoreOriginalEndpointFormats() noexcept
{
#if JUCE_WINDOWS
    restoreOriginalFormatsImpl();
#endif
}
} // namespace DeviceStream

namespace DeviceThreading {
namespace {
std::atomic<bool> messageThreadIsJoining{false};

struct PendingCall {
    std::function<void()> fn;
    // Whoever wins this runs fn; every other side leaves it alone, so the
    // close happens exactly once.
    std::atomic<bool> claimed{false};
    juce::WaitableEvent finished{false};

    void runIfUnclaimed() {
        if (claimed.exchange(true)) return;
        fn();
        finished.signal();
    }
};

juce::CriticalSection pendingLock;
std::vector<std::shared_ptr<PendingCall>> pendingCalls;
}

void setMessageThreadJoining(bool joining) {
    messageThreadIsJoining.store(joining, std::memory_order_seq_cst);
}

void runOnMessageThreadAndWait(const std::function<void()>& fn) {
    if (!fn) return;

    // Already there, or there is no message loop to hand the work to (unit
    // tests, headless tools, shutdown): run where we are.
    if (juce::MessageManager::existsAndIsCurrentThread()
        || messageThreadIsJoining.load(std::memory_order_acquire)
        || juce::MessageManager::getInstanceWithoutCreating() == nullptr) {
        fn();
        return;
    }

    auto call = std::make_shared<PendingCall>();
    call->fn = fn;
    {
        const juce::ScopedLock lock(pendingLock);
        pendingCalls.push_back(call);
    }
    juce::MessageManager::callAsync([call] { call->runIfUnclaimed(); });

    for (;;) {
        if (call->finished.wait(50)) break;
        // The message thread is blocked joining a device worker and cannot
        // dispatch this. Closing here is the lesser evil: it is not inside the
        // device's own reopen callback, and the queued call is now a no-op.
        if (messageThreadIsJoining.load(std::memory_order_acquire))
            call->runIfUnclaimed();
    }
    const juce::ScopedLock lock(pendingLock);
    std::erase(pendingCalls, call);
}

void serviceMessageThreadCalls() {
    if (!juce::MessageManager::existsAndIsCurrentThread()) return;
    std::vector<std::shared_ptr<PendingCall>> calls;
    {
        const juce::ScopedLock lock(pendingLock);
        calls = pendingCalls;
    }
    for (const auto& call : calls) call->runIfUnclaimed();
}
}

namespace DeviceEnumeration {
namespace {
constexpr juce::int64 kCacheTtlMs = 5000;

// What one backend offers.
struct BackendDevices {
    juce::StringArray inputs;
    juce::StringArray outputs;
    juce::String defaultOutput;
    bool valid = false;
};

struct EnumerationSnapshot {
    BackendDevices asioBackend;
    std::uint64_t asioStamp = 0; // see asioRegistryStamp()
    juce::StringArray inputs;
    juce::StringArray outputs;
    juce::StringArray asio;
    std::map<juce::String, juce::StringArray> inputBackendsByName;
    std::map<juce::String, juce::StringArray> outputBackendsByName;
    juce::String defaultOutput;
    juce::int64 timeMs = 0;
    bool valid = false;
};

// The lock is held across the scan on purpose: two ASIOInit calls on the same
// driver can overlap and fail, and an empty result reads as "no ASIO" to the
// device opener (which must serialize an ASIO clock). The message-thread timer
// and the opener worker share this single-pass snapshot.
juce::CriticalSection snapshotLock;
EnumerationSnapshot snapshot;
// Copy of the last finished scan. Its lock is never held across a scan.
juce::CriticalSection publishedLock;
EnumerationSnapshot published;
std::atomic<bool> refreshQueued{false};

#if JUCE_ASIO
// Changes when an ASIO driver is installed or removed, 0 when unknown. JUCE looks
// every driver up by walking all registered COM classes. That takes hundreds of
// milliseconds of processor time, far too much for a list that is refreshed every
// few seconds.
std::uint64_t asioRegistryStamp() {
#if JUCE_WINDOWS
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"software\\asio", 0, KEY_READ, &key) != ERROR_SUCCESS)
        return 0;
    FILETIME changed{};
    const auto result = RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                         nullptr, nullptr, nullptr, nullptr, &changed);
    RegCloseKey(key);
    if (result != ERROR_SUCCESS) return 0;
    return (static_cast<std::uint64_t>(changed.dwHighDateTime) << 32) | changed.dwLowDateTime;
#else
    return 0; // Linux builds define JUCE_ASIO as well, without a driver to find
#endif
}
#endif

const EnumerationSnapshot& ensureSnapshotLocked() {
    const auto now = juce::Time::currentTimeMillis();
    if (snapshot.valid && (now - snapshot.timeMs) < kCacheTtlMs) {
        return snapshot;
    }

    EnumerationSnapshot next;
    juce::OwnedArray<juce::AudioIODeviceType> types;
#if JUCE_LINUX
    // A temporary AudioDeviceManager attaches its MIDI list connection off
    // the message thread and asserts on every scan; Linux only needs its types.
    if (auto* asio = juce::AudioIODeviceType::createAudioIODeviceType_ASIO()) types.add(asio);
    if (auto* alsa = juce::AudioIODeviceType::createAudioIODeviceType_ALSA()) types.add(alsa);
    if (auto* jack = juce::AudioIODeviceType::createAudioIODeviceType_JACK()) types.add(jack);
#else
    StreamDeviceManager manager;
    manager.juce::AudioDeviceManager::createAudioDeviceTypes(types);
#endif

#if JUCE_ASIO
    bool sawAsio = false;
    const auto asioTypeName = deviceTypeName(pluginrack::DeviceTypeNames::asio);
#endif

    BackendDevices wasapi;
    for (auto* type : types) {
        const auto typeName = type->getTypeName();
        const bool sharedType = typeName == deviceTypeName(pluginrack::DeviceTypeNames::shared);
        const bool lowLatencyType =
            typeName == deviceTypeName(pluginrack::DeviceTypeNames::sharedLowLatency);
        // Windows Audio lists the same endpoints in each of its modes.
        const bool wasapiType = sharedType || lowLatencyType
            || typeName == deviceTypeName(pluginrack::DeviceTypeNames::exclusive);

        BackendDevices found;
        if (wasapiType && wasapi.valid) found = wasapi;
#if JUCE_ASIO
        if (typeName == asioTypeName) {
            next.asioStamp = asioRegistryStamp();
            if (next.asioStamp != 0 && next.asioStamp == snapshot.asioStamp
                && !snapshot.asioBackend.outputs.isEmpty())
                found = snapshot.asioBackend;
        }
#endif
        if (!found.valid) {
#if JUCE_LINUX && JUCE_JACK
            if (typeName == deviceTypeName(pluginrack::DeviceTypeNames::jack))
                linux_jack::scanForDevices(*type);
            else
#endif
                type->scanForDevices();
            found.inputs = type->getDeviceNames(true);
            found.outputs = type->getDeviceNames(false);
            // WASAPI lists the Windows default render endpoint first.
            found.defaultOutput = found.outputs[type->getDefaultDeviceIndex(false)];
            found.valid = true;
        }
        if (wasapiType) wasapi = found;

        for (const auto& name : found.inputs) {
            if (!next.inputs.contains(name)) next.inputs.add(name);
            next.inputBackendsByName[name].addIfNotAlreadyThere(typeName);
        }
        for (const auto& name : found.outputs) {
            if (!next.outputs.contains(name)) next.outputs.add(name);
            next.outputBackendsByName[name].addIfNotAlreadyThere(typeName);
        }
        if ((sharedType || lowLatencyType) && (sharedType || next.defaultOutput.isEmpty()))
            next.defaultOutput = found.defaultOutput;

#if JUCE_ASIO
        if (typeName == asioTypeName) {
            sawAsio = true;
            next.asioBackend = found;
            for (const auto& name : found.outputs.isEmpty() ? found.inputs : found.outputs) {
                if (!next.asio.contains(name)) next.asio.add(name);
            }
        }
#endif
    }

#if JUCE_ASIO
    if (!sawAsio) {
        if (auto type = std::unique_ptr<juce::AudioIODeviceType>(
                juce::AudioIODeviceType::createAudioIODeviceType_ASIO())) {
            type->scanForDevices();
            const auto asioInputs = type->getDeviceNames(true);
            const auto asioOutputs = type->getDeviceNames(false);
            for (const auto& name : asioInputs) {
                next.inputBackendsByName[name].addIfNotAlreadyThere(asioTypeName);
            }
            for (const auto& name : asioOutputs) {
                next.outputBackendsByName[name].addIfNotAlreadyThere(asioTypeName);
            }
            const auto& asioNames = asioOutputs.isEmpty() ? asioInputs : asioOutputs;
            for (const auto& name : asioNames) {
                if (!next.asio.contains(name)) next.asio.add(name);
            }
        }
    }
    next.asio.sort(true);
    // A transient scan failure must not erase a known-good list: the opener
    // serializes ASIO clocks, so a wrong "no ASIO" is the costly direction.
    if (next.asio.isEmpty() && !snapshot.asio.isEmpty()) {
        next.asio = snapshot.asio;
    }
#endif

    // Capture-only loopback is offered next to the real endpoints; it is not
    // a backend the manager knows about, so the list adds it explicitly for
    // inputs only (WasapiLoopbackDeviceType::getDeviceNames ignores its flag).
    {
        WasapiLoopbackDeviceType loopbackType;
        loopbackType.scanForDevices();
        const auto loopbackTypeName = loopbackType.getTypeName();
        for (const auto& name : loopbackType.getDeviceNames(true)) {
            if (!next.inputs.contains(name)) next.inputs.add(name);
            next.inputBackendsByName[name].addIfNotAlreadyThere(loopbackTypeName);
        }
    }

    next.inputs.sort(true);
    next.outputs.sort(true);
    next.timeMs = now;
    next.valid = true;
    snapshot = std::move(next);
    if (snapshot.defaultOutput.isNotEmpty()) rememberDefaultOutputName(snapshot.defaultOutput);
    {
        const juce::ScopedLock sl(publishedLock);
        published = snapshot;
    }
    return snapshot;
}

EnumerationSnapshot scanNow() {
    const juce::ScopedLock sl(snapshotLock);
    return ensureSnapshotLocked();
}

// A driver scan can take seconds, or hang on a device that is half gone, so the
// message thread gets the last finished scan and a fresh one runs behind it.
// Only before the first scan does it scan itself, and only if nobody else is.
EnumerationSnapshot currentSnapshot() {
    if (!juce::MessageManager::existsAndIsCurrentThread()) return scanNow();

    EnumerationSnapshot last;
    {
        const juce::ScopedLock sl(publishedLock);
        last = published;
    }
    if (!last.valid) {
        const juce::ScopedTryLock sl(snapshotLock);
        return sl.isLocked() ? ensureSnapshotLocked() : last;
    }
    if (juce::Time::currentTimeMillis() - last.timeMs >= kCacheTtlMs) {
        refreshInBackground();
    }
    return last;
}
} // namespace

// Coalesced: a driver scan on the message thread is what made device menus
// stall, and one running scan answers everybody.
void refreshInBackground() {
    if (refreshQueued.exchange(true)) return;
    juce::Thread::launch([] {
       #if JUCE_WINDOWS
        const auto comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
       #endif
        scanNow();
        refreshQueued.store(false);
       #if JUCE_WINDOWS
        if (SUCCEEDED(comResult)) CoUninitialize();
       #endif
    });
}

juce::StringArray inputs() {
    return currentSnapshot().inputs;
}

juce::StringArray outputs() {
    return currentSnapshot().outputs;
}

juce::StringArray asioDevices() {
#if JUCE_ASIO
    return currentSnapshot().asio;
#else
    return {};
#endif
}

juce::String defaultOutputNameCached() {
    const juce::ScopedLock sl(defaultOutputCacheLock);
    return cachedDefaultOutputName;
}

juce::String preferredTypeFor(bool wantInput,
                              const juce::String& deviceName,
                              const std::vector<std::string_view>& policyOrder) {
    if (deviceName.isEmpty() || policyOrder.empty()) return {};
    const juce::ScopedLock sl(publishedLock);
    if (!published.valid) return {};
    const auto& map = wantInput ? published.inputBackendsByName : published.outputBackendsByName;
    const auto it = map.find(deviceName);
    if (it == map.end()) return {};

    std::vector<std::string_view> reported;
    reported.reserve(static_cast<std::size_t>(it->second.size()));
    for (const auto& typeName : it->second) {
        reported.emplace_back(typeName.toRawUTF8());
    }
    const auto selected = pluginrack::selectPreferredBackend(policyOrder, reported);
    return selected.empty() ? juce::String() : deviceTypeName(selected);
}
}

// ---------- InputCapture ----------

InputCapture::InputCapture() = default;

InputCapture::~InputCapture() {
    // The endpoint default is restored once on exit (Main.cpp shutdown), not
    // here: another stream may still be running on the same shared endpoint,
    // and putting the old rate back under it would stall it.
    close();
}

juce::String InputCapture::open(const juce::String& preferredDeviceName,
                               double engineSampleRate,
                               int numChannelsNeeded,
                               juce::String& errorOut,
                               int requestedBufferSize,
                               int renderBlockFrames,
                               int readDelayBlocks,
                               bool preferExclusive,
                               int capacityReserveFrames,
                               const juce::String& preferredBackendHint) {
    if (std::exchange(everOpened_, true)) close();
    {
        const juce::SpinLock::ScopedLockType lock(textLock);
        inputError.clear();
    }

    const int numInputChannels = juce::jmax(2, numChannelsNeeded);
    // One attempt in the preferred device type (shared, or exclusive when it
    // was explicitly enabled). A refusal is reported, never retried.
    const auto activeType = openWithPreferredType(manager, preferredDeviceName, /*wantInput*/ true,
                                                  numInputChannels, 0,
                                                  engineSampleRate, requestedBufferSize, errorOut,
                                                  preferExclusive, pluginrack::StreamRole::Input,
                                                  0, preferredBackendHint);
    {
        const juce::SpinLock::ScopedLockType lock(textLock);
        activeDeviceType_ = activeType;
    }
    if (activeType.isEmpty()) {
        return errorOut;
    }
    pausesInSilence_ = activeType == WasapiLoopbackDeviceType::kTypeName;

    auto* dev = manager.getCurrentAudioDevice();
    if (dev == nullptr) {
        const auto msg = juce::String("Could not open input device.");
        errorOut = msg;
        close();
        return msg;
    }

    const double actual = dev->getCurrentSampleRate();
    if (engineSampleRate > 0.0 && std::abs(actual - engineSampleRate) > 0.5) {
        const auto msg = "Needs " + formatKhz(engineSampleRate) + " (device is " + formatKhz(actual) + ")";
        errorOut = msg;
        close();
        return msg;
    }

    sampleRate.store(actual, std::memory_order_relaxed);
    deviceInputLatency.store(dev->getInputLatencyInSamples(), std::memory_order_relaxed);
    int openedBuffer = dev->getCurrentBufferSizeSamples();
    if (openedBuffer <= 0) openedBuffer = 256;
    deviceBufferSize.store(openedBuffer, std::memory_order_relaxed);

    // Keep every physical input the device actually provides. Requested
    // indexes it does not have are reported via getInputError() and stay
    // silent — never remapped onto input 0.
    const int availableInputs = (int) dev->getInputChannelNames().size();
    availableInputCount_.store(availableInputs < 1 ? 1 : availableInputs, std::memory_order_relaxed);
    inputChannelCount_ = (numInputChannels < availableInputs) ? numInputChannels : availableInputs;
    if (inputChannelCount_ < 1) inputChannelCount_ = 1;
    if (inputChannelCount_ < numChannelsNeeded) {
        juce::StringArray missing;
        for (int i = inputChannelCount_ + 1; i <= numChannelsNeeded; ++i) missing.add(juce::String(i));
        const auto message = "Missing input" + (numChannelsNeeded - inputChannelCount_ > 1 ? juce::String("s ") : juce::String(" "))
                     + missing.joinIntoString(", ");
        const juce::SpinLock::ScopedLockType lock(textLock);
        inputError = message;
        inputUnavailable_.store(true, std::memory_order_relaxed);
    }

    prepareRing(renderBlockFrames, readDelayBlocks, capacityReserveFrames);
    manager.addAudioCallback(this);
    return {};
}

void InputCapture::openForTest(double rate, int inputs, int deviceBlock, int renderBlockFrames,
                               int readDelayBlocks, bool pausesInSilence) {
    pausesInSilence_ = pausesInSilence;
    sampleRate.store(rate, std::memory_order_relaxed);
    deviceBufferSize.store(deviceBlock, std::memory_order_relaxed);
    inputChannelCount_ = inputs;
    prepareRing(renderBlockFrames, readDelayBlocks, 4096);
}

void InputCapture::prepareRing(int renderBlockFrames, int readDelayBlocks,
                               int capacityReserveFrames) {
    const int openedBuffer = deviceBufferSize.load(std::memory_order_relaxed);
    // The render consumes this capture in output-clock blocks, which may be
    // larger than the input device's own buffer (independent input/output
    // buffer settings). Size the history for the larger of the two so a
    // 32-sample input feeding a 4096-sample render block still has a full
    // window to read.
    const int blockFrames = inputRingBlockFrames(openedBuffer, renderBlockFrames);
    // The reserve only sizes the ring. Keeping it out of blockFrames matters:
    // the read delay below is derived from blockFrames, so a reserve sized for
    // a probe that has not finished yet would become ~85 ms of real latency.
    capacity = inputRingCapacity(blockFrames, capacityReserveFrames);
    storage.setSize(inputChannelCount_, capacity);
    storage.clear();
    writePos = 0;
    totalWritten.store(0, std::memory_order_relaxed);

    // Read delay absorbs callback phase jitter and gives the drift correction
    // room to work without an audible block repeat. Low-latency mode uses one
    // block instead of two.
    const int maxDelay = juce::jmax(0, capacity - blockFrames - 2);
    // The plan owns the arithmetic: it settles on one block plus a small
    // headroom (the minimum CaptureReadCursor can serve) and is re-settled when
    // the clock's real render block arrives.
    pluginrack::InputDelayPlan::Config planConfig;
    planConfig.readDelayBlocks = juce::jmax(1, readDelayBlocks);
    readDelayBlocks_ = planConfig.readDelayBlocks;
    delayPlan_.open(openedBuffer, renderBlockFrames, planConfig);
    const int delay = juce::jlimit(0, maxDelay, delayPlan_.delay());
    readDelaySamples.store(delay, std::memory_order_relaxed);
    initialReadDelay_.store(delay, std::memory_order_relaxed);
    readCursor.prepare(capacity, delay, 0.005);
    readCursor.setLevelSwing(delayPlan_.swing());
    pluginrack::DelayTargetController::Config targetConfig;
    targetConfig.blockFrames = juce::jmax(1, delayPlan_.blockFrames());
    targetConfig.minDelaySamples = delayPlan_.floor();
    // Hard ceiling: eight blocks is already a sick device.
    targetConfig.maxDelaySamples = juce::jmin(maxDelay, delayPlan_.blockFrames() * 8);
    delayTarget_.configure(targetConfig);
    delayTarget_.reset(delay);
    playedFrames_ = 0;
    gapFrames_ = -1;
    blockEnd_.assign(static_cast<std::size_t>(inputChannelCount_), 0.0f);
    previousBlockEnd_ = blockEnd_;
    lastUnderrunEpoch_ = 0;
    fadeInEpoch_ = 0;
    latencySamples.store(deviceInputLatency.load(std::memory_order_relaxed) + delay,
                         std::memory_order_relaxed);
    inputOverruns.store(0, std::memory_order_relaxed);
    inputUnderruns.store(0, std::memory_order_relaxed);
    inputDroppedFrames.store(0, std::memory_order_relaxed);
}

void InputCapture::close() {
    // The manager deletes its WASAPI device here, and that device may have an
    // async reopen pending on the message thread. Do both on one thread.
    DeviceThreading::runOnMessageThreadAndWait([this] {
        manager.removeAudioCallback(this);
        manager.closeAudioDevice();
    });
    storage.setSize(0, 0, false, true, false);
    sampleRate.store(0.0, std::memory_order_relaxed);
    {
        const juce::SpinLock::ScopedLockType lock(textLock);
        activeDeviceType_.clear();
    }
    deviceInputLatency.store(0, std::memory_order_relaxed);
    deviceBufferSize.store(0, std::memory_order_relaxed);
    inputChannelCount_ = 0;
    availableInputCount_.store(0, std::memory_order_relaxed);
    inputUnavailable_.store(false, std::memory_order_relaxed);
    writePos = 0;
    totalWritten.store(0, std::memory_order_relaxed);
    capacity = 0;
    readCursor.reset();
    lastUnderrunEpoch_ = 0;
    fadeInEpoch_ = 0;
    readDelaySamples.store(0, std::memory_order_relaxed);
    initialReadDelay_.store(0, std::memory_order_relaxed);
    latencySamples.store(0, std::memory_order_relaxed);
}

void InputCapture::applyRenderBlockFrames(int blockFrames) {
    if (capacity <= 0 || blockFrames <= 0) return;
    const int current = readDelaySamples.load(std::memory_order_relaxed);
    const auto maxDelay = juce::jmax(0, capacity - blockFrames - 2);
    int delay = delayPlan_.applyRenderBlock(blockFrames);
    readCursor.setLevelSwing(delayPlan_.swing());
    // A starvation already told us this device needs more than the minimum.
    // Re-settling would give that safety back and glitch again.
    if (inputUnderruns.load(std::memory_order_relaxed) != 0) delay = juce::jmax(delay, current);
    delay = juce::jlimit(0, maxDelay, delay);
    if (delay == current) return;

    readDelaySamples.store(delay, std::memory_order_relaxed);
    readCursor.setTargetDelay(delay);

    pluginrack::DelayTargetController::Config config = delayTarget_.config();
    config.blockFrames = delayPlan_.blockFrames();
    config.minDelaySamples = delayPlan_.floor();
    config.maxDelaySamples = juce::jmin(maxDelay, delayPlan_.blockFrames() * 8);
    delayTarget_.configure(config);
    delayTarget_.reset(delay);
}

juce::String InputCapture::applyBufferSize(int newSize) {
    if (newSize <= 0) return "Invalid buffer size.";
    int current = 0;
    if (testDriverStub_.has_value()) {
        current = testDriverStub_->current;
    } else {
        auto* dev = manager.getCurrentAudioDevice();
        if (dev == nullptr) return "No input device is open.";
        current = dev->getCurrentBufferSizeSamples();
    }
    if (newSize == current) return {};
    if (newSize > current) {
        juce::Logger::writeToLog("device: in-place input buffer refused (grows "
            + juce::String(current) + " -> " + juce::String(newSize) + ")");
        return "The new buffer is larger than the running one.";
    }
    int actual = 0;
    if (testDriverStub_.has_value()) {
        if (testDriverStub_->onRestart) testDriverStub_->onRestart();
        actual = testDriverStub_->afterRestart;
    } else {
        juce::String setupError;
        DeviceThreading::runOnMessageThreadAndWait([&] {
            auto liveSetup = manager.getAudioDeviceSetup();
            liveSetup.bufferSize = newSize;
            setupError = manager.setAudioDeviceSetup(liveSetup, true);
        });
        if (setupError.isNotEmpty()) {
            juce::Logger::writeToLog("device: in-place input buffer refused: " + setupError);
            return setupError;
        }
        auto* restarted = manager.getCurrentAudioDevice();
        actual = restarted != nullptr ? restarted->getCurrentBufferSizeSamples() : 0;
    }
    if (bufferRestartNeedsFullOpen(newSize, actual)) {
        // The driver kept something else (shared-mode endpoints can refuse
        // without an error). Claiming success would wedge the caller: it
        // records the asked size while the device runs another, and every
        // later pass retries. Fall back to the full open, which negotiates
        // properly and reports a real refusal.
        juce::Logger::writeToLog("device: in-place input buffer kept "
            + juce::String(actual) + ", wanted " + juce::String(newSize));
        return "The device kept its current buffer size.";
    }
    // audioDeviceAboutToStart already moved deviceBufferSize/latency onto the
    // new size; the delay plan is re-settled by resettleForBufferSize under
    // stateLock, where the render thread cannot observe it half-done.
    juce::Logger::writeToLog("device: in-place input buffer "
        + juce::String(current) + " -> " + juce::String(actual));
    return {};
}

void InputCapture::resettleForBufferSize(int renderBlockFrames) {
    pluginrack::InputDelayPlan::Config planConfig;
    planConfig.readDelayBlocks = readDelayBlocks_;
    delayPlan_.open(deviceBufferSize.load(std::memory_order_relaxed), renderBlockFrames, planConfig);
    applyRenderBlockFrames(renderBlockFrames);
}

bool InputCapture::pull(juce::AudioBuffer<float>& dest, int frames,
                        const std::vector<int>& physicalChannels,
                        std::uint64_t epoch) {
    if (frames <= 0) return true;

    // dest is sized by the caller: mono mappings need 1 channel, stereo 2.
    const int numDest = juce::jmin(2, (int)physicalChannels.size());
    if (numDest < 1 || dest.getNumChannels() < numDest || dest.getNumSamples() < frames) {
        return false;
    }
    dest.clear(0, frames);

    if (capacity <= 0) {
        latencySamples.store(0, std::memory_order_relaxed);
        return false;
    }

    // The writer never blocks: it fills the ring and then publishes the new
    // high-water mark with release semantics. The cursor reads from a fixed
    // delay behind that mark, so input-device callback jitter cannot repeat
    // or skip a whole block (the old "read the newest frames" behaviour).
    const auto written = totalWritten.load(std::memory_order_acquire);
    const auto window = readCursor.nextBlock(written, frames, epoch);
    const int n = juce::jlimit(0, frames, window.available);

    // Once per render epoch, however many channels share this capture.
    if (window.fresh) {
        // A device starts unevenly. What happens in its first half second says
        // nothing about its health or about the margin the stream needs.
        const double currentRate = sampleRate.load(std::memory_order_relaxed);
        const bool settled = static_cast<double>(playedFrames_) >= 0.5 * currentRate;
        if (n > 0) playedFrames_ += frames;
        bool starved = window.underrun && settled;
        bool missing = n < frames && settled;
        if (pausesInSilence_) {
            // Windows sends no packets while no app plays. A gap is judged when
            // it ends: only a short one was a late packet.
            if (starved) gapFrames_ = 0;
            starved = false;
            missing = false;
            if (gapFrames_ >= 0) {
                if (n < frames) gapFrames_ += frames;
                else starved = std::exchange(gapFrames_, -1) < 0.1 * currentRate;
            }
        }
        if (starved) inputUnderruns.fetch_add(1, std::memory_order_relaxed);
        if (window.overrun) inputOverruns.fetch_add(1, std::memory_order_relaxed);
        if (missing) {
            inputDroppedFrames.fetch_add((std::uint64_t)(frames - n),
                                         std::memory_order_relaxed);
        }
        const double nowMs = static_cast<double>(juce::Time::getMillisecondCounter());
        health_.onBlock(nowMs, starved, (n < frames && !pausesInSilence_) || window.overrun);
        publishedHealth_.store(health_.health(nowMs), std::memory_order_relaxed);

        const int currentDelay = readDelaySamples.load(std::memory_order_relaxed);
        // The cursor clamps `available` to one block whenever it can serve a
        // full window, so it cannot report how much history is left: deriving a
        // fill error from it is always negative and would block every shrink.
        // Calm is therefore "no starvation and no overrun", which is exactly
        // what the controller needs; the cursor already steers clock drift
        // through its read ratio.
        const double blockMs = currentRate > 0.0
                                   ? static_cast<double>(frames) / currentRate * 1000.0
                                   : 0.0;
        const int nextDelay = delayTarget_.onBlock(currentDelay, starved, window.overrun,
                                                   0, blockMs);
        if (nextDelay != currentDelay) {
            readDelaySamples.store(nextDelay, std::memory_order_relaxed);
            readCursor.setTargetDelay(nextDelay);
        }
    }

    // Declick bookkeeping: mark the epoch that ended in a fade-out, then
    // designate the first full epoch after it as the ramp-in epoch. Both the
    // fresh and replayed pulls of that same epoch see the same value.
    if (window.fresh) {
        std::copy(blockEnd_.begin(), blockEnd_.end(), previousBlockEnd_.begin());
        if (n < frames) {
            lastUnderrunEpoch_ = epoch;
        } else if (lastUnderrunEpoch_ != 0 && epoch > lastUnderrunEpoch_) {
            fadeInEpoch_ = epoch;
            lastUnderrunEpoch_ = 0;
        }
    }
    const bool applyFadeIn = n == frames && epoch == fadeInEpoch_;

    latencySamples.store(deviceInputLatency.load(std::memory_order_relaxed) +
                             readDelaySamples.load(std::memory_order_relaxed),
                         std::memory_order_relaxed);

    bool ok = true;
    bool missing = false;

    for (int i = 0; i < numDest; ++i) {
        const int src = physicalChannels[(size_t)i];
        if (src < 0 || src >= inputChannelCount_) {
            // Missing physical inputs leave their dest channel silent
            // (already cleared). Only flip the flag here - error strings are
            // built in open(), never on the audio thread.
            missing = true;
            ok = false;
            continue;
        }
        float* out = dest.getWritePointer(i);
        readWindow(storage.getReadPointer(src), capacity, window, written, n, out);

        // A capture underrun fades the last real sample to silence instead of
        // ending in a hard step (or repeating the previous block), and the
        // next complete block ramps back in. A window that skipped ahead blends
        // over from where the previous one ended.
        const float before = previousBlockEnd_[(size_t)src];
        const int fade = juce::jmin(kDeclickSamples, frames);
        if (n < frames) {
            const float last = n > 0 ? out[n - 1] : before;
            const int gap = frames - n;
            for (int s = 0; s < gap; ++s) {
                out[n + s] = last * fadeOutGain(s, gap);
            }
        } else if (applyFadeIn) {
            for (int s = 0; s < fade; ++s) {
                out[s] *= fadeInGain(s, fade);
            }
        } else if (window.jumped) {
            for (int s = 0; s < fade; ++s) {
                out[s] = before + (out[s] - before) * fadeInGain(s, fade);
            }
        }
        blockEnd_[(size_t)src] = out[frames - 1];

        // Mono (single physical channel): upmix to both L and R so that
        // panning works correctly (50/50 at center).
        if (numDest == 1 && dest.getNumChannels() >= 2) {
            float* outR = dest.getWritePointer(1);
            for (int s = 0; s < frames; ++s) outR[s] = out[s];
        }
    }
    if (missing)
        inputUnavailable_.store(true, std::memory_order_relaxed);

    // Round-trip latency measurement: detect the injected impulse on input.
    if (latencyMeasureActive.load(std::memory_order_relaxed) &&
        !latencyImpulseDetected.load(std::memory_order_relaxed)) {
        for (int i = 0; i < numDest; ++i) {
            for (int s = 0; s < n; ++s) {
                if (std::abs(dest.getSample(i, s)) > 0.9f) {
                    latencyImpulseInputSample.store(
                        (std::uint64_t)(window.start + s),
                        std::memory_order_relaxed);
                    latencyImpulseDetected.store(true, std::memory_order_relaxed);
                    break;
                }
            }
            if (latencyImpulseDetected.load(std::memory_order_relaxed)) break;
        }
    }
    return ok;
}

void InputCapture::audioDeviceIOCallbackWithContext (const float* const* inputChannelData, int numInputChannels, float* const*, int, int numSamples, const juce::AudioIODeviceCallbackContext&) {
    realtime::registerProAudioThread();
    const juce::ScopedNoDenormals noDenormals;
    if (capacity <= 0 || numSamples <= 0) return;
    if (numSamples > capacity) {
        inputDroppedFrames.fetch_add((std::uint64_t) numSamples,
                                     std::memory_order_relaxed);
        return;
    }

    const auto base = totalWritten.load(std::memory_order_relaxed);
    const int first = juce::jmin(numSamples, capacity - writePos);
    // Write to the ring (broadcast to all consumers) before publishing the
    // new total. No lock: the reader only ever consumes data older than the
    // target delay, so the producer is never blocked.
    for (int ch = 0; ch < inputChannelCount_; ++ch) {
        const bool have = numInputChannels > ch && inputChannelData != nullptr &&
                          inputChannelData[ch] != nullptr;
        if (!have)
            inputUnavailable_.store(true, std::memory_order_relaxed); // silence, never remap to input 0
        float* dst = storage.getWritePointer(ch);
        if (have) {
            const float* src = inputChannelData[ch];
            std::memcpy(dst + writePos, src,
                        sizeof(float) * (std::size_t)first);
            if (numSamples > first) {
                std::memcpy(dst, src + first,
                            sizeof(float) * (std::size_t)(numSamples - first));
            }
        } else {
            std::memset(dst + writePos, 0, sizeof(float) * (std::size_t)first);
            if (numSamples > first) {
                std::memset(dst, 0,
                            sizeof(float) * (std::size_t)(numSamples - first));
            }
        }
    }
    writePos = (writePos + numSamples) % capacity;
    totalWritten.store(base + (std::uint64_t) numSamples,
                       std::memory_order_release);
    // Channels beyond what the device provides are not stored (storage sized
    // to inputChannelCount_); they are reported via getInputError() and pull()
    // leaves their destination silent.
    // finishedWrite automatic
}

void InputCapture::audioDeviceAboutToStart(juce::AudioIODevice* device) {
    if (device != nullptr) {
        sampleRate.store(device->getCurrentSampleRate(), std::memory_order_relaxed);
        deviceInputLatency.store(device->getInputLatencyInSamples(), std::memory_order_relaxed);
        int startedBuffer = device->getCurrentBufferSizeSamples();
        if (startedBuffer <= 0) startedBuffer = 256;
        deviceBufferSize.store(startedBuffer, std::memory_order_relaxed);
        latencySamples.store(deviceInputLatency.load(std::memory_order_relaxed) +
                                 readDelaySamples.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
    }
}

void InputCapture::audioDeviceStopped() {
    // Publishing a zero total makes the reader re-prime instead of replaying
    // its last window. The ring contents are stale either way, and the reader
    // owns the cursor, so no lock is needed here.
    writePos = 0;
    totalWritten.store(0, std::memory_order_relaxed);
}

// ---------- OutputPlayback ----------

OutputPlayback::OutputPlayback() = default;

OutputPlayback::~OutputPlayback() {
    // Same as InputCapture: restore happens once on exit, not per stream.
    close();
}

juce::String OutputPlayback::open(const juce::String& preferredDeviceName,
                                  double engineSampleRate,
                                  juce::String& errorOut,
                                  int requestedBufferSize,
                                  int queueBlocks,
                                  bool preferExclusive,
                                  int renderBlockReserve,
                                  pluginrack::StreamRole role,
                                  int duplexInputChannels,
                                  const juce::String& preferredBackendHint) {
    if (std::exchange(everOpened_, true)) close();
    fullyClosed_.store(true, std::memory_order_release);
    closing_.store(false, std::memory_order_relaxed);
    deviceStopped_.store(false, std::memory_order_relaxed);
    lastCallbackMs.store(0, std::memory_order_relaxed);
    callbackCount.store(0, std::memory_order_relaxed);

    // One attempt in the preferred device type (shared, or exclusive when it
    // was explicitly enabled). A refusal is reported, never retried.
    // The pair offset rides along: playing 3/4 needs the device opened with
    // room for four channels, not two.
    auto activeType = openWithPreferredType(manager, preferredDeviceName, /*wantInput*/ false,
                                            0, 2 + pairOffset_,
                                            engineSampleRate, requestedBufferSize, errorOut,
                                            preferExclusive, role,
                                            duplexInputChannels, preferredBackendHint);
    if (activeType.isEmpty() && pairOffset_ > 0) {
        // The endpoint refuses a wider open (a stereo pair in shared mode is
        // the usual case). Fall back to stereo and let the write path play
        // 1/2 instead of leaving the strip silent.
        errorOut.clear();
        activeType = openWithPreferredType(manager, preferredDeviceName, /*wantInput*/ false,
                                           0, 2,
                                           engineSampleRate, requestedBufferSize, errorOut,
                                           preferExclusive, role,
                                           duplexInputChannels, preferredBackendHint);
    }
    {
        const juce::SpinLock::ScopedLockType lock(textLock);
        activeDeviceType_ = activeType;
    }
    if (activeType.isEmpty()) {
        return errorOut;
    }
    auto* dev = manager.getCurrentAudioDevice();
    if (dev == nullptr) {
        const auto msg = juce::String("Could not open output device.");
        errorOut = msg;
        close();
        return msg;
    }

    const double actual = dev->getCurrentSampleRate();
    if (engineSampleRate > 0.0 && std::abs(actual - engineSampleRate) > 0.5) {
        const auto msg = "Needs " + formatKhz(engineSampleRate) + " (device is " + formatKhz(actual) + ")";
        errorOut = msg;
        close();
        return msg;
    }

    sampleRate.store(actual, std::memory_order_relaxed);
    requestedBufferSize_.store(requestedBufferSize, std::memory_order_relaxed);
    duplex_.store(duplexInputChannels > 0, std::memory_order_relaxed);
    if (duplex_.load(std::memory_order_relaxed)) {
        duplexInputChannels_.store(static_cast<int>(dev->getInputChannelNames().size()),
                                   std::memory_order_relaxed);
        deviceInputLatency_.store(dev->getInputLatencyInSamples(), std::memory_order_relaxed);
    }
    int openedBuffer = dev->getCurrentBufferSizeSamples();
    if (openedBuffer <= 0) openedBuffer = 256;
    bufferSize.store(openedBuffer, std::memory_order_relaxed);
    deviceOutputLatency.store(dev->getOutputLatencyInSamples(), std::memory_order_relaxed);
    prepareRing(renderBlockReserve, queueBlocks);
    latencySamples.store(deviceOutputLatency.load(std::memory_order_relaxed) + openedBuffer,
                         std::memory_order_relaxed);

    fullyClosed_.store(false, std::memory_order_release);
    manager.addAudioCallback(this);
    // Seed the watchdog clock: a device that opens but never delivers a
    // callback is treated as dead after the grace period, not as healthy
    // forever just because the endpoint still enumerates.
    lastCallbackMs.store(juce::Time::getMillisecondCounter(), std::memory_order_relaxed);
    return {};
}

void OutputPlayback::openForTest(double rate, int deviceBlock, int renderBlock, int queueBlocks) {
    setTestOpenState(rate, deviceBlock, 2);
    setRenderBlockFrames(renderBlock);
    prepareRing(4096, queueBlocks);
}

void OutputPlayback::prepareRing(int renderBlockReserve, int queueBlocks) {
    queueBlocks_.store(queueBlocks, std::memory_order_relaxed);
    capacity = outputRingCapacity(bufferSize.load(std::memory_order_relaxed), renderBlockReserve,
                                  queueBlocks);
    storage.setSize(2, capacity);
    storage.clear();
    totalWritten_.store(0, std::memory_order_relaxed);
    readCursor_.prepare(capacity, 0);
    ringTail_ = {};
    directTail_ = {};
    queueStale_ = false;
    lowWatermarkActive = false;
    playing_ = Source::nothing;
    fillFrames.store(0, std::memory_order_relaxed);
}

void OutputPlayback::close() {
    closing_.store(true, std::memory_order_relaxed);
    deviceStopped_.store(true, std::memory_order_relaxed);
    lastCallbackMs.store(0, std::memory_order_relaxed);
    // Same reasoning as InputCapture::close(): the device's async reopen and
    // its deletion must not run on two threads.
    DeviceThreading::runOnMessageThreadAndWait([this] {
        manager.removeAudioCallback(this);
        manager.closeAudioDevice();
    });
    duplex_.store(false, std::memory_order_relaxed);
    duplexInputChannels_.store(0, std::memory_order_relaxed);
    deviceInputLatency_.store(0, std::memory_order_relaxed);
    duplexInputHook = nullptr;
    {
        // The clock device's render thread may still be inside push() from an
        // in-flight render. Keep close() from pulling the ring out from under
        // it; push() only tries this lock and drops its block when contended.
        const juce::SpinLock::ScopedLockType lock(ringLock_);
        capacity = 0;
        storage.setSize(0, 0, false, true, false);
    }
    sampleRate.store(0.0, std::memory_order_relaxed);
    {
        const juce::SpinLock::ScopedLockType lock(textLock);
        activeDeviceType_.clear();
    }
    deviceOutputLatency.store(0, std::memory_order_relaxed);
    latencySamples.store(0, std::memory_order_relaxed);
    fillFrames.store(0, std::memory_order_relaxed);
    // Last statement: after this the object may be destroyed by another thread.
    fullyClosed_.store(true, std::memory_order_release);
}

juce::String OutputPlayback::applyBufferSize(int newSize) {
    if (newSize <= 0) return "Invalid buffer size.";
    int current = 0;
    if (testDriverStub_.has_value()) {
        current = testDriverStub_->current;
    } else {
        auto* dev = manager.getCurrentAudioDevice();
        if (dev == nullptr) return "No output device is open.";
        current = dev->getCurrentBufferSizeSamples();
    }
    if (newSize == current) {
        requestedBufferSize_.store(newSize, std::memory_order_relaxed);
        return {};
    }
    if (newSize > current) {
        juce::Logger::writeToLog("device: in-place output buffer refused (grows "
            + juce::String(current) + " -> " + juce::String(newSize) + ")");
        return "The new buffer is larger than the running one.";
    }
    int actual = 0;
    if (testDriverStub_.has_value()) {
        if (testDriverStub_->onRestart) testDriverStub_->onRestart();
        actual = testDriverStub_->afterRestart;
    } else {
        juce::String setupError;
        DeviceThreading::runOnMessageThreadAndWait([&] {
            auto liveSetup = manager.getAudioDeviceSetup();
            liveSetup.bufferSize = newSize;
            setupError = manager.setAudioDeviceSetup(liveSetup, true);
        });
        if (setupError.isNotEmpty()) {
            juce::Logger::writeToLog("device: in-place output buffer refused: " + setupError);
            return setupError;
        }
        auto* restarted = manager.getCurrentAudioDevice();
        actual = restarted != nullptr ? restarted->getCurrentBufferSizeSamples() : 0;
    }
    if (bufferRestartNeedsFullOpen(newSize, actual)) {
        // The driver kept something else (shared-mode endpoints can refuse
        // without an error). Claiming success would wedge the caller: it
        // records the asked size while the device runs another, and every
        // later pass retries. Fall back to the full open, which negotiates
        // properly and reports a real refusal.
        juce::Logger::writeToLog("device: in-place output buffer kept "
            + juce::String(actual) + ", wanted " + juce::String(newSize));
        return "The device kept its current buffer size.";
    }
    if (testDriverStub_.has_value()) {
        // audioDeviceAboutToStart normally does this during the restart.
        bufferSize.store(actual, std::memory_order_relaxed);
        latencySamples.store(deviceOutputLatency.load(std::memory_order_relaxed) + actual,
                             std::memory_order_relaxed);
    }
    // audioDeviceAboutToStart already moved bufferSize/latency onto the new
    // size, and the queue depth follows from it. The size of the open before is
    // no longer what this stream was asked for.
    requestedBufferSize_.store(newSize, std::memory_order_relaxed);
    juce::Logger::writeToLog("device: in-place output buffer "
        + juce::String(current) + " -> " + juce::String(actual));
    return {};
}

void OutputPlayback::setFirstChannel(int firstChannel) {
    // Any start channel is legal (the UI offers one per device channel). The
    // write paths bound-check through effectivePairOffset, which falls back to
    // 1/2 when the device opened narrower than the requested pair.
    pairOffset_ = juce::jmax(0, firstChannel);
}

void OutputPlayback::copyBlock(const juce::AudioBuffer<float>* block, int frames,
                               float* const* dest, int size, int start, BlockTail& tail) {
    const int first = juce::jmin(frames, size - start);
    const int fade = juce::jmin(kDeclickSamples, frames);
    for (int ch = 0; ch < 2; ++ch) {
        float* out = dest[ch];
        if (out == nullptr) continue;
        const auto at = [out, first, start](int i) -> float& {
            return out[i < first ? start + i : i - first];
        };
        if (block != nullptr) {
            const float* in = block->getReadPointer(juce::jmin(ch, block->getNumChannels() - 1));
            std::memcpy(out + start, in, sizeof(float) * (std::size_t) first);
            std::memcpy(out, in + first, sizeof(float) * (std::size_t) (frames - first));
            if (tail.silent)
                for (int i = 0; i < fade; ++i) at(i) *= fadeInGain(i, fade);
            tail.last[ch] = at(frames - 1);
        } else {
            for (int i = 0; i < frames; ++i)
                at(i) = i < fade ? tail.last[ch] * fadeOutGain(i, fade) : 0.0f;
            tail.last[ch] = 0.0f;
        }
    }
    tail.silent = block == nullptr;
}

void OutputPlayback::writeBlock(const juce::AudioBuffer<float>* block, int frames) {
    if (frames <= 0) return;

    if (renderingStream == this) {
        const int count = juce::jmin(frames, directFrames_ - directWritten_);
        if (count <= 0) return;
        copyBlock(block, count, directPair_, directFrames_, directWritten_, directTail_);
        directWritten_ += count;
        return;
    }

    const juce::SpinLock::ScopedTryLockType lock(ringLock_);
    if (!lock.isLocked() || frames > capacity) {
        if (block != nullptr)
            outputDroppedFrames.fetch_add((std::uint64_t) frames, std::memory_order_relaxed);
        return;
    }
    // One writer at a time (the lock), one reader (the device callback). The
    // writer never waits for the reader: a device that stopped finds newer audio
    // when it comes back.
    const auto written = totalWritten_.load(std::memory_order_relaxed);
    copyBlock(block, frames, storage.getArrayOfWritePointers(), capacity,
              static_cast<int>(written % static_cast<std::uint64_t>(capacity)), ringTail_);
    totalWritten_.store(written + static_cast<std::uint64_t>(frames), std::memory_order_release);
}

// Plays the next block out of the queue. This device and the clock count time
// differently, so the read speed follows the clock (see CaptureReadCursor).
int OutputPlayback::playQueue(float* const* pair, int numSamples, bool& jumped) {
    const int deviceBlock = juce::jmax(1, bufferSize.load(std::memory_order_relaxed));
    const int rendered = renderBlock_.load(std::memory_order_relaxed);
    const int renderBlock = rendered > 0 ? rendered : deviceBlock;
    const int depth = outputQueueFrames(deviceBlock, renderBlock,
                                        queueBlocks_.load(std::memory_order_relaxed));
    readCursor_.setTargetDelay(depth);
    readCursor_.setLevelSwing(pluginrack::levelSwing(renderBlock, deviceBlock));
    const auto written = totalWritten_.load(std::memory_order_acquire);
    if (std::exchange(queueStale_, false)) readCursor_.restart(written);
    const auto window = readCursor_.nextBlock(written, numSamples, ++readEpoch_);
    const int count = window.available;
    jumped = window.jumped;
    if (count > 0) {
        for (int ch = 0; ch < 2; ++ch)
            if (pair[ch] != nullptr)
                readWindow(storage.getReadPointer(ch), capacity, window, written, count, pair[ch]);
    }
    // Only a queue that ran dry is a dropout. Waiting for the engine to start or
    // to come back says nothing about this device.
    if (window.underrun) {
        outputUnderruns.fetch_add(1, std::memory_order_relaxed);
        outputDroppedFrames.fetch_add((std::uint64_t) (numSamples - count),
                                      std::memory_order_relaxed);
    }

    const int left = count > 0
        ? juce::jmax(0, static_cast<int>(static_cast<double>(static_cast<std::int64_t>(written)
                                                             - window.start)
                                         - window.fraction - count * window.ratio))
        : 0;
    fillFrames.store(left, std::memory_order_relaxed);
    // Count low-watermark events, not every callback spent below the mark: a
    // queue that hovers there would otherwise inflate the counter forever.
    const int spare = pluginrack::worstLevel(depth, renderBlock, deviceBlock) - deviceBlock;
    const bool low = count > 0 && left < spare / 4;
    if (low && !std::exchange(lowWatermarkActive, true))
        outputLowWatermarks.fetch_add(1, std::memory_order_relaxed);
    if (left >= spare) lowWatermarkActive = false;
    updateHealth(window.underrun, low);
    return count;
}

void OutputPlayback::updateHealth(bool dropout, bool low) {
    const double nowMs = static_cast<double>(juce::Time::getMillisecondCounter());
    health_.onBlock(nowMs, dropout, low);
    publishedHealth_.store(health_.health(nowMs), std::memory_order_relaxed);
}

void OutputPlayback::audioDeviceIOCallbackWithContext (const float* const* inputChannelData, int numInputChannels, float* const* outputChannelData, int numOutputChannels, int numSamples, const juce::AudioIODeviceCallbackContext&) {
    realtime::registerProAudioThread();
    const juce::ScopedNoDenormals noDenormals;
    const bool closing = closing_.load(std::memory_order_relaxed);
    const int pairBase = effectivePairOffset(numOutputChannels);
    float* pair[2] = {nullptr, nullptr};
    for (int ch = 0; ch < 2 && !closing && pairBase + ch < numOutputChannels; ++ch)
        pair[ch] = outputChannelData[pairBase + ch];

    if (!closing) {
        lastCallbackMs.store(juce::Time::getMillisecondCounter(), std::memory_order_relaxed);
        callbackCount.fetch_add(1, std::memory_order_relaxed);
        currentNumOutputChannels.store(numOutputChannels, std::memory_order_relaxed);

        Source source = Source::queue;
        bool jumped = false;
        int played = 0;
        if (renderActive.load() && renderHook) {
            // This stream drives the engine: the block it renders now is the
            // block the device plays now, with nothing in between.
            source = Source::render;
            if (duplex_.load(std::memory_order_relaxed) && duplexInputHook)
                duplexInputHook(inputChannelData, numInputChannels);
            directPair_[0] = pair[0];
            directPair_[1] = pair[1];
            directFrames_ = numSamples;
            directWritten_ = 0;
            renderingStream = this;
            renderHook(numSamples);
            renderingStream = nullptr;
            played = directWritten_;
            queueStale_ = true;
            fillFrames.store(0, std::memory_order_relaxed);
            updateHealth(false, false);
        } else {
            played = playQueue(pair, numSamples, jumped);
        }

        const int gap = numSamples - played;
        const int fade = juce::jmin(kDeclickSamples, played);
        const bool joins = source != playing_ || jumped;
        for (int ch = 0; ch < 2; ++ch) {
            float* out = pair[ch];
            if (out == nullptr) continue;
            const float before = lastPlayed_[ch];
            if (joins)
                for (int i = 0; i < fade; ++i)
                    out[i] = before + (out[i] - before) * fadeInGain(i, fade);
            const float last = played > 0 ? out[played - 1] : before;
            for (int i = 0; i < gap; ++i) out[played + i] = last * fadeOutGain(i, gap);
            lastPlayed_[ch] = gap > 0 ? 0.0f : last;
        }
        playing_ = gap > 0 ? Source::nothing : source;
    }

    for (int ch = 0; ch < numOutputChannels; ++ch) {
        float* out = outputChannelData[ch];
        if (out != nullptr && out != pair[0] && out != pair[1])
            juce::FloatVectorOperations::clear(out, numSamples);
    }
}

void OutputPlayback::audioDeviceAboutToStart(juce::AudioIODevice* device) {
    deviceStopped_.store(false, std::memory_order_relaxed);
    queueStale_ = true;
    lastCallbackMs.store(juce::Time::getMillisecondCounter(), std::memory_order_relaxed);
    if (device != nullptr) {
        sampleRate.store(device->getCurrentSampleRate(), std::memory_order_relaxed);
        int startedBuffer = device->getCurrentBufferSizeSamples();
        if (startedBuffer <= 0) startedBuffer = 256;
        bufferSize.store(startedBuffer, std::memory_order_relaxed);
        deviceOutputLatency.store(device->getOutputLatencyInSamples(), std::memory_order_relaxed);
        latencySamples.store(deviceOutputLatency.load(std::memory_order_relaxed) + startedBuffer,
                             std::memory_order_relaxed);
    }
}

void OutputPlayback::audioDeviceStopped() {
    deviceStopped_.store(true, std::memory_order_relaxed);
    lastCallbackMs.store(0, std::memory_order_relaxed);
}
