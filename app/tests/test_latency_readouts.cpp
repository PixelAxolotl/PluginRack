// The latency and glitch readouts, and the buffer search that is steered by them.

#include <catch2/catch_test_macros.hpp>

#include <thread>

#include <JuceHeader.h>

#include "AudioEngine.h"

namespace {

constexpr int kFrames = 64;

// Keeps one render block inside the engine for as long as this object lives, or
// for holdMs. A heavy plugin chain occupies the engine the same way for most of
// every block.
class RunningRender {
public:
    explicit RunningRender(AudioEngine& target, int holdMs = 5000) : engine(target) {
        engine.setTestInputFeed([this, holdMs](AudioEngine::Channel&, int) {
            entered.signal();
            release.wait(holdMs);
        });
        thread = std::thread([this] { engine.render(kFrames); });
        entered.wait(5000);
    }
    ~RunningRender() {
        release.signal();
        thread.join();
        engine.setTestInputFeed({});
    }

private:
    AudioEngine& engine;
    juce::WaitableEvent entered{true};
    juce::WaitableEvent release{true};
    std::thread thread;
};

} // namespace

TEST_CASE("readouts wait for a running render instead of reading zeros") {
    AudioEngine engine;
    engine.prepareToPlay(kFrames);
    {
        const RunningRender running(engine);
        engine.render(kFrames); // the engine is taken: one counted miss
    }

    const RunningRender running(engine, 30);
    CHECK(engine.getFifoDiagnostics().renderMisses == 1);
    CHECK(engine.getSupportSnapshot().channels == 1);
}
