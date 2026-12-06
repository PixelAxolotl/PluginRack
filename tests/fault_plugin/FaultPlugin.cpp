#include <JuceHeader.h>

#include <chrono>
#include <cmath>
#include <thread>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

// Deliberately faulty VST3 used by the child-DSP containment tests. It passes
// audio at half gain until the trigger block, then either faults the audio
// callback or wedges it. The parent must keep rendering and play the insert dry.
//
// Mode comes from PLUGINRACK_TEST_FAULT, inherited by the child host process:
//   crash     - raise an access violation inside processBlock
//   hang      - block the audio callback for 10 s
//   hang-load - block plugin instance configuration for 10 s, after the scan
//               has already succeeded (scans do not call setBusesLayout)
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
                                   .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
          mode(faultMode()),
          triggerAt(triggerBlock()) {
        // hang-load: a plugin that scans cleanly (enumeration does not create an
        // instance) but stalls when the Add path creates one. The Add path must
        // keep the message thread free meanwhile.
        if (mode == "hang-load") std::this_thread::sleep_for(std::chrono::seconds(10));
    }

    void prepareToPlay(double, int) override {}
    void releaseResources() override {}

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override {
        return layouts.getMainInputChannelSet() == juce::AudioChannelSet::stereo()
               && layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override {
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

    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return false; }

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

    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}

private:
    static void applyGain(juce::AudioBuffer<float>& buffer) {
        buffer.applyGain(0.5f);
    }

    juce::String mode;
    int triggerAt = 20;
    int blocks = 0;
    bool fired = false;
};

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
    return new FaultPlugin();
}
