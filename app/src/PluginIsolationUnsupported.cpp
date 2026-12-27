// Non-Windows stand-in for the out-of-process plugin editor host.
//
// The DSP child (PluginProcessHost / RestrictedHost) is portable, but the
// editor child (PluginUiHost) embeds the plugin's window into the app's window
// by HWND and has no X11/Wayland counterpart yet. PluginUiHostClient therefore
// compiles but refuses to start: every start()/beginStart() fails, so editors
// open in the app process. Nothing here may pretend a child exists.
#include "PluginUiHostClient.h"

namespace {
const char* const kUnsupported =
    "plugin process isolation is not available on this platform yet";
}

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
