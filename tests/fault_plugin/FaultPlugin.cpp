#include <JuceHeader.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

// Deliberately faulty VST3 used by the child-DSP containment tests. It passes
// audio at half gain until the trigger block, then either faults the audio
// callback or wedges it. The parent must keep rendering and play the insert dry.
//
// Mode comes from PLUGINRACK_TEST_FAULT, inherited by the child host process:
//   crash       - raise an access violation inside processBlock
//   hang        - block the audio callback for 10 s
//   hang-load   - block plugin instance configuration for 10 s, after the scan
//                 has already succeeded (scans do not call setBusesLayout)
//   editor_crash - raise an access violation inside createEditor
//   editor_hang  - block createEditor forever on a condition that never fires
//   slow_editor  - take 2.5 s to create the editor and 0.8 s to restore a
//                  state, like a heavy plugin on a busy machine; never faults
//   sidechain    - copy the key bus (inputs 2/3) to the outputs, never fault
//   latency      - pass audio, then raise the reported latency at the trigger
//                  block, so the app must realign compensation without a reload
// The editor modes only ever run inside the UI host process: the app never
// instantiates this plugin's editor in-process for a child slot.
// Trigger block comes from PLUGINRACK_TEST_FAULT_AT (default 20).
namespace {

juce::String faultMode() {
    return juce::SystemStats::getEnvironmentVariable("PLUGINRACK_TEST_FAULT", {});
}

int triggerBlock() {
    const auto text = juce::SystemStats::getEnvironmentVariable("PLUGINRACK_TEST_FAULT_AT", {});
    const int value = text.getIntValue();
    return value > 0 ? value : 20;
}

void raiseFault() {
#if JUCE_WINDOWS
    ::RaiseException(0xC0000005u, EXCEPTION_NONCONTINUABLE, 0, nullptr);
#else
    std::abort();
#endif
}

} // namespace

class FaultPlugin final : public juce::AudioProcessor {
public:
    FaultPlugin()
        : juce::AudioProcessor(BusesProperties()
                                   .withInput("Input", juce::AudioChannelSet::stereo(), true)
                                   .withInput("Sidechain", juce::AudioChannelSet::stereo(), false)
                                   .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
          mode(faultMode()),
          triggerAt(triggerBlock()) {
        // Stable parameter 0 for the metadata tests. Never read by the DSP:
        // the audio output and fault modes are unchanged by its value.
        gainParam = new juce::AudioParameterFloat ("gain", "Gain", 0.0f, 1.0f, 0.5f);
        addParameter (gainParam);
        // Bulk metadata probe: enough long-named parameters that the child's
        // parameter reply exceeds one 1 MiB control payload and must be
        // chunked. Off for every other fault mode.
        if (juce::SystemStats::getEnvironmentVariable("PLUGINRACK_TEST_MANY_PARAMS", {}) == "1") {
            const auto glyph = juce::String::fromUTF8("\xF0\x9F\x8E\x9B");
            const auto longName = juce::String::repeatedString(glyph, 128);
            for (int i = 1; i < 2040; ++i)
                addParameter(new juce::AudioParameterFloat("bulk" + juce::String(i),
                                                           longName, 0.0f, 1.0f, 0.5f));
        }
        // hang-load: a plugin that scans cleanly (enumeration does not create an
        // instance) but stalls when the Add path creates one. The Add path must
        // keep the message thread free meanwhile.
        if (mode == "hang-load") std::this_thread::sleep_for(std::chrono::seconds(10));
    }

    void prepareToPlay(double, int) override {}
    void releaseResources() override {}

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override {
        if (layouts.getMainInputChannelSet() != juce::AudioChannelSet::stereo()
            || layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
            return false;
        // The auxiliary side-chain input is either disabled or stereo; any
        // other width is refused so the host never hands the DSP a layout it
        // did not agree to.
        for (int bus = 1; bus < layouts.inputBuses.size(); ++bus) {
            const auto set = layouts.getChannelSet(true, bus);
            if (!set.isDisabled() && set != juce::AudioChannelSet::stereo()) return false;
        }
        return true;
    }

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override {
        // Side-chain key probe: copy the key bus straight to the outputs so
        // the parent can check the key crossed the process boundary. Runs
        // before the trigger counter and never faults.
        if (mode == "sidechain") {
            const int frames = buffer.getNumSamples();
            if (buffer.getNumChannels() >= 4) {
                for (int i = 0; i < frames; ++i) {
                    buffer.setSample(0, i, buffer.getSample(2, i));
                    buffer.setSample(1, i, buffer.getSample(3, i));
                }
            }
            return;
        }
        if (mode == "latency") {
            // Live latency probe: pass audio at half gain, then raise the
            // reported latency once at the trigger block. JUCE's
            // setLatencySamples notifies the host, so the child's
            // getLatencySamples() changes and the app must realign
            // compensation without a reload.
            applyGain(buffer);
            if (++blocks == triggerAt) setLatencySamples(kLatencyAfterTrigger);
            return;
        }
        if (fired) return;

        if (++blocks < triggerAt) {
            applyGain(buffer);
            return;
        }

        fired = true;
        if (mode == "crash") {
            raiseFault();
            return;
        }
        if (mode == "hang") {
            std::this_thread::sleep_for(std::chrono::seconds(10));
            return;
        }
        // Unknown or empty mode: stay healthy, half gain, so the test fails
        // loudly on its dry-output assertion instead of hanging.
        applyGain(buffer);
    }

    juce::AudioProcessorEditor* createEditor() override {
        // UI-host-only fault modes: the editor constructor runs on the UI
        // host's thread, so editor_crash kills that process and editor_hang
        // wedges its startup before hostReady is ever published. The app must
        // notice the dead/wedged host, reap it, and stay alive.
        if (mode == "editor_crash") {
            raiseFault();
            return nullptr;
        }
        if (mode == "editor_hang") {
            static std::mutex hangMutex;
            static std::condition_variable hangCondition;
            std::unique_lock<std::mutex> hangLock(hangMutex);
            hangCondition.wait(hangLock);
            return nullptr;
        }
        if (mode == "slow_editor") juce::Thread::sleep(2500);
        return new juce::GenericAudioProcessorEditor(*this);
    }
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "PluginRack Fault"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& state) override {
        if (mode == "slow_state") {
            juce::Thread::sleep(800);
            state.append("ok", 2);
        }
        if (mode == "slow_editor") state = lastState;
    }
    void setStateInformation(const void* data, int size) override {
        if (mode != "slow_editor") return;
        juce::Thread::sleep(800);
        lastState.replaceAll(data, static_cast<std::size_t>(size));
    }

private:
    static void applyGain(juce::AudioBuffer<float>& buffer) {
        buffer.applyGain(0.5f);
    }

    // Latency the "latency" mode reports after the trigger block. Fixed and
    // non-zero so the diagnostic can tell "no report" from "report changed".
    static constexpr int kLatencyAfterTrigger = 64;

    juce::String mode;
    juce::MemoryBlock lastState; // what "slow_editor" was last restored to
    int triggerAt = 20;
    int blocks = 0;
    bool fired = false;
    juce::AudioParameterFloat* gainParam = nullptr;
};

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
    return new FaultPlugin();
}
