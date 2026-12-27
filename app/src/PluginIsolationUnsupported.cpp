// Non-Windows stand-ins for the plugin crash-isolation layer.
//
// On Windows a VST3 runs in a restricted child process (PluginProcessHost,
// RestrictedHost) with its editor in a second one (PluginUiHost /
// PluginUiHostClient), joined by named shared memory and events. That transport
// has no POSIX implementation yet, so on Linux and macOS these classes compile
// but refuse to start: every start()/beginStart() fails, which makes the host
// fall back to running plugins in the app process (the same path as
// --in-process-dsp). Nothing here may pretend a child exists.
#include "PluginProcessHost.h"
#include "PluginUiHostClient.h"

namespace {
const char* const kUnsupported =
    "plugin process isolation is not available on this platform yet";
}

// ---------------------------------------------------------------- PluginProcessHost

PluginProcessHost::PluginProcessHost() = default;
PluginProcessHost::~PluginProcessHost() = default;

bool PluginProcessHost::start(const juce::File&, int, double, int, juce::String& error) {
    error = kUnsupported;
    return false;
}
bool PluginProcessHost::waitReady(int, juce::String& error) {
    error = kUnsupported;
    return false;
}
bool PluginProcessHost::setState(const juce::String&, int, juce::String& error, std::uint64_t) {
    error = kUnsupported;
    return false;
}
juce::String PluginProcessHost::getState(int, juce::String& error) {
    error = kUnsupported;
    return {};
}
bool PluginProcessHost::prepare(double, int, int, juce::String& error) {
    error = kUnsupported;
    return false;
}
int PluginProcessHost::latencySamples(int) { return 0; }
bool PluginProcessHost::getParameters(int, juce::String&, juce::String& error) {
    error = kUnsupported;
    return false;
}
bool PluginProcessHost::submitBlock(const juce::AudioBuffer<float>&, int, double, int,
                                    const float*, const float*, int) {
    return false;
}
bool PluginProcessHost::fetchBlock(juce::AudioBuffer<float>&, int) { return false; }
PluginProcessHost::ParameterPushResult PluginProcessHost::setParameter(std::uint32_t, float,
                                                                      std::uint32_t) {
    return {};
}
bool PluginProcessHost::isAlive() const { return false; }
bool PluginProcessHost::isDead() const { return true; }
int PluginProcessHost::exitCode() const { return -1; }
int PluginProcessHost::childProcessId() const { return 0; }
juce::String PluginProcessHost::lastKnownState() const { return {}; }
std::int64_t PluginProcessHost::lastKnownStateAtMs() const { return 0; }
std::uint64_t PluginProcessHost::paramProducerSeq() const { return 0; }
std::uint64_t PluginProcessHost::paramGapCount() const { return 0; }
juce::String PluginProcessHost::outputAfterExit() { return {}; }
void PluginProcessHost::killAndReap() {}

// ---------------------------------------------------------------- PluginUiHostClient

std::atomic<bool> PluginUiHostClient::keepWarmAudio_{false};

PluginUiHostClient::~PluginUiHostClient() = default;

void PluginUiHostClient::setKeepWarmAudioEnabled(bool enabled) { keepWarmAudio_.store(enabled); }
bool PluginUiHostClient::keepWarmAudioEnabled() { return keepWarmAudio_.load(); }

bool PluginUiHostClient::start(const juce::File&, int, const juce::String&, const juce::String&,
                               void*, int, juce::String& error) {
    error = kUnsupported;
    return false;
}
bool PluginUiHostClient::beginStart(const juce::File&, int, const juce::String&,
                                    const juce::String&, void*, int, juce::String& error) {
    error = kUnsupported;
    return false;
}
int PluginUiHostClient::pollStart(juce::String& error) {
    error = kUnsupported;
    return -1;
}
bool PluginUiHostClient::show(void*, int, int, int, int, juce::String& error) {
    error = kUnsupported;
    return false;
}
bool PluginUiHostClient::prepare(void*, int, int, int, int, juce::String& error) {
    error = kUnsupported;
    return false;
}
bool PluginUiHostClient::hide(juce::String& error) {
    error = kUnsupported;
    return false;
}
bool PluginUiHostClient::pushParameterToHost(int, float) { return false; }
bool PluginUiHostClient::drainParameterEdits(
    const std::function<void(int, float, bool, bool, const juce::String&)>&) {
    return false;
}
void PluginUiHostClient::drainParameterEdits(const std::function<void(int, float)>&) {}
juce::String PluginUiHostClient::stateAsBase64(int, juce::String& error) {
    error = kUnsupported;
    return {};
}
bool PluginUiHostClient::stateReplyReady() const { return false; }
void PluginUiHostClient::publishAudio(const juce::AudioBuffer<float>&, int, double, int) noexcept {}
std::uint64_t PluginUiHostClient::audioBlocksProcessed() const noexcept { return 0; }
void PluginUiHostClient::close() {}
bool PluginUiHostClient::isAlive() const { return false; }
void* PluginUiHostClient::editorHwnd() const { return nullptr; }
int PluginUiHostClient::editorWidth() const { return 0; }
int PluginUiHostClient::editorHeight() const { return 0; }
int PluginUiHostClient::processId() const { return 0; }
std::uint64_t PluginUiHostClient::gateStrips() const { return 0; }
std::uint64_t PluginUiHostClient::gateRegates() const { return 0; }
std::uint64_t PluginUiHostClient::gateReentrant() const { return 0; }
