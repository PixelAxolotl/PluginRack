#pragma once

#include "AudioEngine.h"

#include <pluginrack/ClockFailover.h>
#include <pluginrack/Scene.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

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

// Helpers the engine's translation units share. They used to sit in the
// anonymous namespace at the top of AudioEngine.cpp; they moved here so the
// scene, device and latency units can call the same code instead of keeping a
// second copy. Everything stays free-standing: no state, no engine member.
//
// The template helpers are defined once in AudioEngineInternal.cpp and
// instantiated there for every strip kind, so this header stays a declaration
// unit and each caller links the same instantiation.
namespace audioengine_detail {

// Device probes can finish in either order. Reserve enough FIFO/ring history
// for a larger negotiated clock block so outputs and inputs can be opened in
// parallel without making startup wait for a second, serialized probe. Shared
// by the scene carry-over and the device openers.
inline constexpr int kProbeRenderBlockFrames = 4096;

// A latency measurement that never hears its impulse gives up after this.
// Shared by render(), which counts the attempts, and the measurement poller.
inline constexpr std::uint32_t kLatencyMeasureTimeoutMs = 3000;

// A removed insert or strip is stopped after stateLock is released:
// closeFloatingEditor must run on the message thread and stopChildHost joins
// the sandbox process, so neither may happen while render() holds the lock.
void retireInsert(AudioEngine::InsertSlot& slot);

template <typename Strip>
void retireStripInserts(Strip& strip);

// Text the audio thread publishes while it renders an insert, so a crash inside
// the plugin names the insert instead of just naming a module offset
// (CrashContext.h).
const char* makeCrashLabel(const juce::String& stripName, std::uint32_t insertId,
                           const juce::String& pluginName, const juce::String& pluginPath);

// Single rename rule for setChannelName/setOutputName: trim first, then refuse
// empty, case-insensitive duplicates within the strip family.
template <typename Strip>
bool isStripNameTaken(const std::vector<std::unique_ptr<Strip>>& strips,
                      std::uint32_t selfId, const juce::String& trimmed);

// A single-client driver reports its own bare wording ("No such device"); the
// engine's own message adds the endpoint after a colon. Both mean the same
// refusal, so the retry predicate has to accept either spelling.
bool isNoSuchDeviceError(const juce::String& message);

// The persisted mode is the type the opener actually selected, not the
// direction.
juce::String deviceModeName(const juce::String& deviceType);

// Writes the probe cap the JUCE patch reads on the opener thread.
void setWasapiProbeCapEnvironment(bool enabled, int channels);

// Resolve a strip's chain into RenderStep lists.
template <typename StripType>
void buildRenderPlan(StripType& strip);

// The unchained-EQ pass, driven by the resolved fallbackSteps.
template <typename StripType>
void runFallbackSteps(StripType& strip, const std::vector<AudioEngine::RenderStep>& steps,
                      float* left, float* right, int frames) noexcept;

// One built-in family re-prepared for the current clock.
template <typename Processor, typename Effect>
void prepareProcessorFamily(std::vector<Processor>& processors,
                            const std::vector<Effect>& effects, double sampleRate);

// Every built-in family a strip owns, prepared together for a new clock.
template <typename StripType>
void prepareStripProcessors(StripType& strip, double sampleRate);

// A chain row is the only thing that runs a built-in, but the row and the
// effect it names live in separate lists, so a row always resolves to an
// effect.
template <typename StripType>
bool ensureEffectForChainItem(StripType& strip, const pluginrack::ChainItem& item);

template <typename StripType>
bool healDanglingChainRows(StripType& strip);

// Picks the class a menu row stood for, falling back to the bundle's first
// class when the id is unknown.
juce::PluginDescription chooseDescription(const juce::Array<juce::PluginDescription>& descriptions,
                                          int pluginUniqueId);

// Advisory capability cache. It never decides whether a device can open; it
// only remembers what a successful probe cost and negotiated.
juce::File deviceCacheFile();

} // namespace audioengine_detail

// The clock-fallback timer and the device-open thread live here because both the
// core unit (its destructor destroys them) and the device unit (it drives them)
// need the complete type.

// Free-running fallback clock. When the hardware clock disappears and no
// other output can take over, this timer keeps calling render() at the last
// live rate so the remaining output FIFOs drain gracefully instead of
// snapping. It is the only render driver while it runs; the device callback
// it replaced is gone.
class AudioEngine::InternalClock final : public juce::HighResolutionTimer {
public:
    explicit InternalClock(AudioEngine& engine) : engine_(engine) {}

    void configure(int blockFrames, double sampleRate) {
        // stopTimer() waits for an in-flight callback, so the cadence and
        // anchor must not change while the timer can still invoke it.
        stopTimer();
        blockFrames_ = juce::jmax(1, blockFrames);
        cadence_.configure(blockFrames_, sampleRate);
        lastTick_ = std::chrono::steady_clock::now();
        startTimer(cadence_.timerIntervalMs());
    }

    void hiResTimerCallback() override {
        // The fallback thread is a render thread too: keep the same FTZ/DAZ
        // guarantee as the device callbacks.
        juce::ScopedNoDenormals noDenormals;
        const auto now = std::chrono::steady_clock::now();
        const double elapsedMs =
            std::chrono::duration<double, std::milli>(now - lastTick_).count();
        lastTick_ = now;
        const int blocks = cadence_.blocksDue(elapsedMs);
        for (int i = 0; i < blocks; ++i) engine_.render(blockFrames_);
    }

private:
    AudioEngine& engine_;
    int blockFrames_ = 256;
    pluginrack::FallbackClock cadence_;
    std::chrono::steady_clock::time_point lastTick_ = std::chrono::steady_clock::now();
};

class AudioEngine::DeviceOpenThread final : public juce::Thread {
public:
    explicit DeviceOpenThread(std::function<void(const std::function<bool()>&)> jobToRun)
        : juce::Thread("PluginRack device opener"), job(std::move(jobToRun)) {}

    void run() override {
       #if JUCE_WINDOWS
        const auto comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
       #endif
        job([this] { return threadShouldExit(); });
       #if JUCE_WINDOWS
        if (SUCCEEDED(comResult)) CoUninitialize();
       #endif
    }

private:
    std::function<void(const std::function<bool()>&)> job;
};

