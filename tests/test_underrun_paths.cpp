// Static regression proof for the audio-callback underrun fixes. The code
// under test (DeviceStream.cpp, AudioEngine.cpp) needs JUCE device objects
// that cannot be instantiated in the core test binary, so these assertions
// pin the invariants that keep the audio threads starvation-free and
// allocation-free: deep-enough FIFOs, silence priming, no heap work in
// render(), and a clock reopen that never stops feeding the other outputs.

#include <catch2/catch_test_macros.hpp>

#include "DeviceOpenGate.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace {

std::string readSource(const char* relativePath) {
    const std::string path = std::string(PLUGINRACK_SOURCE_DIR) + "/" + relativePath;
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        FAIL("cannot open " << path);
    }
    std::ostringstream contents;
    contents << in.rdbuf();
    return contents.str();
}

// Extract the body of a function definition: the text between the first '{'
// after `signature` and its matching '}'. The targeted sources keep braces
// out of string literals and comments, so plain depth counting is enough.
std::string functionBody(const std::string& source, const std::string& signature) {
    const auto start = source.find(signature);
    if (start == std::string::npos) {
        FAIL("missing definition: " << signature);
    }
    const auto brace = source.find('{', start);
    if (brace == std::string::npos) {
        FAIL("missing body for: " << signature);
    }
    int depth = 0;
    for (auto i = brace; i < source.size(); ++i) {
        if (source[i] == '{') ++depth;
        if (source[i] == '}') {
            --depth;
            if (depth == 0) {
                return source.substr(brace, i - brace + 1);
            }
        }
    }
    FAIL("unbalanced braces in: " << signature);
    return {};
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

// The engine is split across translation units, so the pins read the whole set
// instead of one file name. A file that is not there yet is skipped, which lets
// a pin be written before the split lands.
std::string readAudioEngineSource() {
    std::string combined;
    for (const char* relative : {"app/src/AudioEngine.cpp",
                                 "app/src/AudioEngineInternal.cpp",
                                 "app/src/AudioEngineScene.cpp",
                                 "app/src/AudioEngineDevices.cpp",
                                 "app/src/AudioEngineLatency.cpp"}) {
        std::ifstream in(std::string(PLUGINRACK_SOURCE_DIR) + "/" + relative,
                         std::ios::binary);
        if (!in.is_open()) {
            continue;
        }
        std::ostringstream contents;
        contents << in.rdbuf();
        combined += contents.str();
        combined += '\n';
    }
    if (combined.empty()) {
        FAIL("cannot open any AudioEngine source under " << PLUGINRACK_SOURCE_DIR);
    }
    return combined;
}

int countOccurrences(const std::string& haystack, const std::string& needle) {
    int count = 0;
    for (auto pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size())) {
        ++count;
    }
    return count;
}

// The restore commit has two shapes (whole rig and per strip) behind one
// dispatcher. Both have to keep the same invariants, so the pins below read
// both bodies rather than the few lines of the dispatcher.
std::string restoreCommitBodies(const std::string& engineSource) {
    return functionBody(engineSource,
                        "juce::String AudioEngine::commitSceneRestoreWholeRig")
           + functionBody(engineSource,
                          "juce::String AudioEngine::commitSceneRestorePerStrip");
}

} // namespace

TEST_CASE("OutputPlayback FIFO holds eight device buffers and starts primed",
          "[underrun]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto body = functionBody(source, "OutputPlayback::open");
    const auto header = readSource("app/src/DeviceStream.h");
    // Depth: the requested target plus two spare blocks, capped so a large
    // buffer cannot balloon, and never smaller than the target. Four blocks
    // is the default; the startup clock asks for one because it renders and
    // drains in the same callback.
    CHECK(contains(header, "int targetFillBlocks = 4"));
    CHECK(contains(header, "int primeBlocks = -1"));
    CHECK(contains(body, "const int targetFrames = bufferSize * juce::jmax(0, targetFillBlocks)"));
    CHECK(contains(body, "bufferSize * 8"));
    CHECK(contains(body, "65536"));
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "(isClock && isOpeningDevices())"));
    // Prime before the device callback can read, so a delayed first render
    // cannot expose an empty FIFO.
    const auto prime = body.find("capacity - bufferSize");
    const auto callback = body.find("addAudioCallback");
    CHECK(prime != std::string::npos);
    CHECK(callback != std::string::npos);
    CHECK(prime < callback);
}

TEST_CASE("OutputPlayback never publishes a partial FIFO block", "[underrun]") {
    const auto body = functionBody(readSource("app/src/DeviceStream.cpp"),
                                   "void OutputPlayback::push");
    CHECK(contains(body, "fifo->getFreeSpace() < frames"));
    CHECK(contains(body, "return"));
}

TEST_CASE("OutputPlayback fades short reads instead of repeating a block",
          "[underrun]") {
    const auto body = functionBody(
        readSource("app/src/DeviceStream.cpp"),
        "void OutputPlayback::audioDeviceIOCallbackWithContext");
    // The shortfall fades to silence and the next block fades back in; a
    // repeated block would step at both seams.
    CHECK(contains(body, "deviceFadeInRemaining = kDeclickSamples"));
    CHECK(contains(body, "last * fadeOutGain("));
    CHECK(contains(body, "out[i] *= fadeInGain("));
    CHECK_FALSE(contains(body, "lastOutputBlock"));
    // Low watermarks count one event per starvation episode, not per block.
    CHECK(contains(body, "if (!lowWatermarkActive)"));
    CHECK(contains(body, "outputLowWatermarks.fetch_add"));
}

TEST_CASE("InputCapture ring buffer gets the same depth clamp", "[underrun]") {
    const auto body = functionBody(readSource("app/src/DeviceStream.cpp"),
                                   "InputCapture::open");
    // The ring is sized from the larger of the input device buffer and the
    // output render block, so mismatched buffer settings cannot starve it.
    CHECK(contains(body, "capacityUnit * 4"));
    CHECK(contains(body, "65536"));
    // Read delay is configurable (1 or 2 blocks); the plan owns that
    // arithmetic and the ring must still clamp.
    CHECK(contains(body, "delayPlan_.open(deviceBufferSize, renderBlockFrames, planConfig)"));
    CHECK(contains(body, "planConfig.readDelayBlocks = juce::jmax(1, readDelayBlocks)"));
    CHECK(contains(body, "readCursor.prepare"));
}

TEST_CASE("input read delay ignores the probe capacity reserve", "[underrun][latency]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto body = functionBody(source, "juce::String InputCapture::open");
    // The reserve for an unfinished clock probe may only grow the ring. It must
    // not reach the delay unit, or it is added to every input as real latency.
    CHECK(contains(body, "capacityUnit = juce::jmax(blockFrames, capacityReserveFrames)"));
    // The delay comes from the plan, which is fed the device buffer and the
    // render block only — the reserve never reaches it.
    CHECK(contains(body, "delayPlan_.open(deviceBufferSize, renderBlockFrames, planConfig)"));
    CHECK_FALSE(contains(body, "delayPlan_.open(capacityUnit"));

    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "renderBlockFrames = currentBufferSize"));
    CHECK(contains(engine,
                   "capacityReserveFrames = juce::jmax(currentBufferSize, "
                   "kProbeRenderBlockFrames)"));
}

TEST_CASE("input read delay is owned by one bounded controller", "[underrun][latency]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto body = functionBody(source, "bool InputCapture::pull");
    // The delay decision lives in DelayTargetController: it grows on a real
    // starvation and gives the margin back slowly, clamped to the ring. The
    // pull path must not grow the delay itself, or repeated underruns during a
    // device reload could accumulate without bound.
    CHECK(contains(body, "delayTarget_.onBlock("));
    CHECK(contains(body, "readCursor.setTargetDelay(nextDelay)"));
    CHECK_FALSE(contains(body, "currentDelay <= baseDelay"));
    const auto open = functionBody(source, "juce::String InputCapture::open");
    CHECK(contains(open, "delayPlan_.open(deviceBufferSize, renderBlockFrames, planConfig)"));
    CHECK(contains(open, "readCursor.prepare(capacity, delay, 0.005)"));
    // The delay is settled on the final render block, not on whatever the open
    // happened to see.
    CHECK(contains(body, "delayTarget_.onBlock(currentDelay, starved, window.overrun,"));
    CHECK(contains(source, "void InputCapture::applyRenderBlockFrames"));
    CHECK(contains(body, "const bool starved = window.underrun && primedEnough && settledIn"));
    CHECK_FALSE(contains(body, "window.available) - currentDelay"));

    const auto engine = readAudioEngineSource();
    CHECK(contains(functionBody(engine,
                                "void AudioEngine::prepareToPlayImpl(int maxBlockFrames, bool openInputs)"),
                   "applyRenderBlockFrames(maxBlockFrames_)"));
}

TEST_CASE("low-latency input backs off only after a real starvation", "[underrun][latency]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto body = functionBody(source, "bool InputCapture::pull");
    // The first one-block pull is allowed to prime without becoming a false
    // glitch; later starvation adds margin and keeps the cursor continuous.
    CHECK(contains(body, "written >= targetDelay + static_cast<std::uint64_t>(frames)"));
    CHECK(contains(body, "const bool starved = window.underrun && primedEnough"));
    CHECK(contains(body, "const int nextDelay"));
    CHECK(contains(body, "readCursor.setTargetDelay(nextDelay)"));
}

TEST_CASE("output FIFO follows the clock block and corrects independent clocks", "[underrun][latency]") {
    const auto header = readSource("app/src/DeviceStream.h");
    const auto device = readSource("app/src/DeviceStream.cpp");
    const auto open = functionBody(device, "OutputPlayback::open");
    const auto callback = functionBody(
        device, "void OutputPlayback::audioDeviceIOCallbackWithContext");
    CHECK(contains(header, "int renderBlockFrames = 0"));
    CHECK(contains(header, "double resamplePhase_ = 0.0"));
    CHECK(contains(open, "renderBlockFrames_ * 2"));
    CHECK(contains(callback, "kMaxDriftCorrection"));
    CHECK(contains(callback, "fifo->prepareToRead(sourceFrames"));
    CHECK(contains(callback, "fifo->finishedRead(consumeFrames)"));
    CHECK(contains(callback, "!rendered && targetFill > 0"));
    CHECK(contains(callback, "resamplePhase_"));
    CHECK(contains(callback, "exactRead"));
}

TEST_CASE("InputCapture publishes lock-free and counts real underruns",
          "[underrun][telemetry]") {
    const auto cpp = readSource("app/src/DeviceStream.cpp");
    const auto writer = functionBody(
        cpp, "void InputCapture::audioDeviceIOCallbackWithContext");
    CHECK(contains(writer, "totalWritten.store"));
    CHECK(contains(writer, "std::memory_order_release"));
    // No spinlock on the capture path: a busy UI must never make the device
    // callback drop input.
    CHECK_FALSE(contains(writer, "SpinLock"));

    const auto reader = functionBody(cpp, "bool InputCapture::pull");
    CHECK(contains(reader, "totalWritten.load"));
    CHECK(contains(reader, "std::memory_order_acquire"));
    CHECK(contains(reader, "readCursor.nextBlock"));
    CHECK(contains(reader, "inputUnderruns.fetch_add"));
    CHECK(contains(reader, "inputDroppedFrames.fetch_add"));
    CHECK(contains(reader, "fadeInEpoch_"));
}

TEST_CASE("AudioEngine::render never allocates on the audio thread", "[underrun][rt]") {
    const auto body = functionBody(readAudioEngineSource(),
                                   "void AudioEngine::render(int frames)");
    // The heap-allocating silence buffers are gone; the remaining
    // AudioBuffer<float> uses are non-owning views over preallocated data.
    CHECK_FALSE(contains(body, "AudioBuffer<float> silence"));
    CHECK_FALSE(contains(body, "(2, frames)"));
    // Both silent-output paths still exist and route through the
    // published playback snapshot instead of allocating a buffer.
    CHECK(countOccurrences(body, "pushSilenceToOutputs(frames)") >= 1);
    CHECK(contains(body, "pushSilenceToOutputsLocked(frames)"));
    // Preserved semantics: oversized blocks are silenced and skipped without
    // touching plugins; lock loss is not counted as an oversized block.
    CHECK(contains(body, "pluginrack::AudioTelemetry::flagOversized"));
    CHECK(contains(body, "pushSilenceToOutputsLocked(frames)"));
    CHECK(contains(body, "lock.isLocked()"));
    CHECK(contains(body, "renderMisses_.fetch_add"));
}

TEST_CASE("render-miss silence path is lock-free on published outputs",
          "[underrun][rt]") {
    // This path runs exactly when the message thread holds stateLock, so it
    // must not take it again or it would silently feed nothing and let the
    // output FIFO starve.
    const auto cpp = readAudioEngineSource();
    const auto helper = functionBody(
        cpp, "void AudioEngine::pushSilenceToOutputs(int frames)");
    CHECK_FALSE(contains(helper, "stateLock"));
    CHECK_FALSE(contains(helper, "ScopedTryLock"));
    CHECK_FALSE(contains(helper, "ScopedLock"));
    CHECK(contains(helper, "renderOutputs_"));
    CHECK(contains(helper, "pushSilence"));

    const auto publish = functionBody(
        cpp, "void AudioEngine::publishRenderOutputsLocked()");
    CHECK(contains(publish, "memory_order_release"));
    CHECK(contains(publish, "output->output.get()"));
}

TEST_CASE("render waits briefly for the state lock before dropping a block",
          "[underrun][rt]") {
    const auto cpp = readAudioEngineSource();
    const auto guard = functionBody(cpp, "struct BriefTryLock");
    CHECK(contains(guard, "tryEnter"));
    CHECK(contains(guard, "juce::Thread::yield"));
    const auto render = functionBody(cpp, "void AudioEngine::render(int frames)");
    CHECK(contains(render, "BriefTryLock lock(stateLock, "));
    CHECK(contains(render, "renderMisses_.fetch_add"));
}

TEST_CASE("plugin prepare and release run outside the state lock",
          "[underrun][rt]") {
    // Holding stateLock across a VST3 prepareToPlay is the longest known
    // render-miss source (device reopen / scene restore).
    const auto cpp = readAudioEngineSource();
    const auto prepare = functionBody(
        cpp, "void AudioEngine::prepareToPlayImpl(int maxBlockFrames, bool openInputs)");
    CHECK_FALSE(contains(prepare, "insert->pluginHost.prepareToPlay"));
    CHECK(contains(prepare, "std::vector<PluginHost*> hosts"));
    CHECK(contains(prepare, "host->prepareToPlay"));
    // A render-block change must also resize the capture rings.
    CHECK(contains(prepare, "if (openInputs) prepareInputs()"));

    const auto release = functionBody(cpp, "void AudioEngine::releaseResources()");
    CHECK_FALSE(contains(release, "insert->pluginHost.releaseResources"));
    CHECK(contains(release, "host->releaseResources"));
}

TEST_CASE("prepareToPlay re-prepares every built-in processor family",
          "[underrun][latency]") {
    // A sample-rate change used to touch only the EQ: limiter lookahead,
    // multiband crossovers and the denoiser FFT kept their old-rate tables.
    // Every family must be prepared for the new clock, on all three strip
    // kinds, through one shared helper.
    const auto cpp = readAudioEngineSource();
    const auto prepare = functionBody(
        cpp, "void AudioEngine::prepareToPlayImpl(int maxBlockFrames, bool openInputs)");
    CHECK(contains(prepare, "prepareStripProcessors(*channel, prepareRate)"));
    CHECK(contains(prepare, "prepareStripProcessors(*output, prepareRate)"));
    CHECK(contains(prepare, "prepareStripProcessors(*bus, prepareRate)"));
    CHECK_FALSE(contains(prepare, "channel->eq.prepare(currentSampleRate"));

    const auto helper = functionBody(
        cpp, "void prepareStripProcessors(StripType& strip, double sampleRate)");
    CHECK(contains(helper, "strip.eq.prepare(sampleRate)"));
    CHECK(contains(helper, "prepareProcessorFamily"));
    for (const auto* processors : { "effectProcessors", "multibandProcessors",
                                    "deEsserProcessors", "limiterProcessors",
                                    "feedbackSuppressorProcessors",
                                    "spectralDenoiserProcessors" }) {
        INFO(processors);
        CHECK(contains(helper, processors));
    }

    // Both paths of the family helper keep prepare/setEffect in order, so
    // cached tables are recomputed for the new rate and re-synced.
    const auto family = functionBody(
        cpp, "void prepareProcessorFamily(std::vector<Processor>& processors,");
    CHECK(contains(family, "processors[i].prepare(sampleRate);"));
    CHECK(contains(family, "processors[i].setEffect(effects[i]);"));
    CHECK(contains(family, "processor.prepare(sampleRate);"));
    CHECK(contains(family, "processor.setEffect(effect);"));
}

TEST_CASE("taps and latency rules cover the paths render actually runs",
          "[underrun][latency]") {
    const auto cpp = readAudioEngineSource();
    const auto header = readSource("app/src/AudioEngine.h");

    // EQWindow's Pre mode reads the input side, so both chain copies must
    // write the pre ring before the EQ processes, not only the post ring
    // after it.
    for (const auto* preWrite : { "channel->eqTap.writeTap(false", "strip->eqTap.writeTap(false" }) {
        INFO(preWrite);
        CHECK(contains(cpp, preWrite));
    }
    const auto channelPre = cpp.find("channel->eqTap.writeTap(false");
    const auto channelRun = cpp.find("channel->eq.process(", channelPre);
    REQUIRE(channelPre != std::string::npos);
    CHECK(channelRun != std::string::npos);
    CHECK(channelPre < channelRun);
    const auto stripPre = cpp.find("strip->eqTap.writeTap(false");
    const auto stripRun = cpp.find("strip->eq.process(", stripPre);
    REQUIRE(stripPre != std::string::npos);
    CHECK(stripRun != std::string::npos);
    CHECK(stripPre < stripRun);

    // A built-in runs only from its chain row: an effect with no row never
    // reaches the render plan, so a removed row cannot leave a hidden
    // processor (or its latency) in the path.
    CHECK(contains(cpp, "void buildRenderPlan(StripType& strip)"));
    CHECK_FALSE(contains(cpp, "appendUnchained"));
    const auto fallback = functionBody(cpp, "void runFallbackSteps");
    // The unchained EQ is the one remaining fallback: its own bypass flag
    // engages it, and without an Eq row it closes the strip.
    CHECK(contains(fallback, "pluginrack::ChainItemType::Eq"));
    CHECK(contains(fallback, "strip.eq.process("));
    CHECK_FALSE(contains(fallback, "strip.effectProcessors"));
    CHECK_FALSE(contains(fallback, "strip.limiterProcessors"));
    CHECK_FALSE(contains(fallback, "strip.spectralDenoiserProcessors"));
    CHECK(contains(cpp, "runFallbackSteps(*channel, channel->fallbackSteps"));
    CHECK(contains(cpp, "runFallbackSteps(*strip, strip->fallbackSteps"));
    const auto chainLatency = functionBody(header, "static int chainLatencySamples");
    CHECK(contains(chainLatency, "chainItemLatencySamples(strip, item, sampleRate)"));
    CHECK_FALSE(contains(chainLatency, "limiterEffects"));
    CHECK_FALSE(contains(chainLatency, "spectralDenoiserEffects"));
    CHECK(contains(chainLatency, "eqLatencySamples"));

    // The EQ delay line runs from an Eq chain row or, without a row, from the
    // fallback pass that closes render's effect loop, so the report bills it
    // either way and leaves the bypass test to eqLatencySamples.
    const auto eqHelper = functionBody(cpp, "int stripEqLatencySamples");
    CHECK(contains(eqHelper, "pluginrack::eqLatencySamples(true, strip.eqBypassed.get()"));
    CHECK(!contains(eqHelper, "if (!inChain) return 0;"));
    // The plan appends the EQ only when the chain has no Eq row, and the
    // fallback keeps the row path's tap order: pre, process, post.
    CHECK(contains(cpp, "if (!strip.hasEqInChain) {"));
    CHECK(contains(fallback, "case pluginrack::ChainItemType::Eq:"));
    const auto channelFallback = fallback.find("case pluginrack::ChainItemType::Eq:");
    REQUIRE(channelFallback != std::string::npos);
    const auto channelFallbackPre = fallback.find("strip.eqTap.writeTap(false", channelFallback);
    const auto channelFallbackRun = fallback.find("strip.eq.process(", channelFallback);
    const auto channelFallbackPost = fallback.find("strip.eqTap.writeTap(true", channelFallback);
    REQUIRE(channelFallbackPre != std::string::npos);
    REQUIRE(channelFallbackRun != std::string::npos);
    REQUIRE(channelFallbackPost != std::string::npos);
    CHECK(channelFallbackPre < channelFallbackRun);
    CHECK(channelFallbackRun < channelFallbackPost);
    // The unchained EQ stays gated by the strip bypass flag, as the row path
    // used to gate it through hasEqRow.
    CHECK(contains(fallback, "if (!strip.eqBypassed.get()) {"));

    // A staged restore can land on a new clock; the six built-in families
    // must be re-prepared there exactly as in prepareToPlayImpl. F07 moved
    // that work into prepareRestoreStrips, which runs before the lock; the
    // commit only re-runs it when the live format changed meanwhile.
    const auto prepare = functionBody(cpp, "void AudioEngine::prepareRestoreStrips");
    CHECK(contains(prepare, "prepareStripProcessors(*channel, rate)"));
    CHECK(contains(prepare, "prepareStripProcessors(*output, rate)"));
    CHECK(contains(prepare, "prepareStripProcessors(*bus, rate)"));
    const auto commit = restoreCommitBodies(cpp);
    CHECK(contains(commit, "prepareRestoreStrips(job"));
    const auto prepareCall = commit.find("prepareRestoreStrips(job");
    const auto lockCall = commit.find("const juce::ScopedLock lock(stateLock)", prepareCall);
    REQUIRE(prepareCall != std::string::npos);
    REQUIRE(lockCall != std::string::npos);
    CHECK(prepareCall < lockCall);
}

TEST_CASE("an item tap pushes and bills the same chain row", "[underrun][latency]") {
    const auto cpp = readAudioEngineSource();
    const auto scene = readSource("core/include/pluginrack/Scene.h");

    // One identity rule for Tap::Kind::Item, keyed by the row's (id, type):
    // every built-in family mints its own id 1, so one strip can hold a Gate
    // (Dynamics) and a Feedback Suppressor row that are both id 1.
    CHECK(contains(scene, "row.id == item.id && row.type == item.type"));
    CHECK(contains(scene, "if (!tap.hasItemType) return firstChainItemIndex(chain, tap.itemId);"));
    CHECK(contains(scene,
                   "return firstChainItemIndex(chain, ChainItem{tap.itemType, tap.itemId});"));

    // Latency bills the chain up to and including that row...
    const auto latency = functionBody(cpp, "int AudioEngine::tapLatencySamples");
    CHECK(contains(latency, "pluginrack::firstChainItemIndex(channel.chain, tap)"));
    CHECK(contains(latency, "for (int i = 0; i <= index; ++i)"));

    // ...and the plan marks the row that owns the tap; render pushes only when
    // that step owns it, with the row's type so a sibling family's identical id
    // cannot steal the ring.
    const auto plan = functionBody(cpp, "void buildRenderPlan");
    CHECK(contains(plan, "pluginrack::firstChainItemIndex(strip.chain, rowTap)"));
    CHECK(contains(plan, "rowTap.itemType = item.type;"));
    CHECK(contains(plan, "step.tapOwned ="));
    const auto render = functionBody(cpp, "void AudioEngine::render");
    const auto guard = render.find("if (step.tapOwned) {");
    const auto push = render.find("pluginrack::Tap stepTap;");
    REQUIRE(guard != std::string::npos);
    REQUIRE(push != std::string::npos);
    CHECK(guard < push);
    CHECK(contains(render, "stepTap.itemType = step.type;"));
    CHECK(countOccurrences(render, "pluginrack::Tap stepTap;") == 1);

    // The offline renderer follows the same rule: every row publishes under its
    // (id, type) key, and only the owner of a duplicate pushes.
    const auto mixer = readSource("core/src/MixerEngine.cpp");
    CHECK(contains(mixer, "pluginrack::firstChainItemIndex(source.chain, item)"));
    CHECK(contains(mixer, "itemTapKey(item.type, item.id)"));
    CHECK(contains(mixer, "step.tapOwned"));

    // ...and it runs the EQ the way live render does: inside the step loop, so
    // the Eq row is the only trigger and the tap after it sees post-EQ audio.
    const auto processStrip = functionBody(mixer, "void MixerEngine::processStrip");
    const auto stepLoop = processStrip.find("for (const Step& step : strip.steps)");
    const auto eqRun = processStrip.find("strip.eq.process(left, right, frames);");
    REQUIRE(stepLoop != std::string::npos);
    REQUIRE(eqRun != std::string::npos);
    CHECK(stepLoop < eqRun);
    CHECK(contains(processStrip, "case ChainItemType::Eq:"));
}

TEST_CASE("patches latency labels come from the engine's one rule table",
          "[underrun][latency]") {
    const auto patches = readSource("app/src/PatchesView.cpp");
    const auto cpp = readAudioEngineSource();

    // The badge reads the cumulative latency at the socket, not a residual:
    // Input is 0, the row that adds a delay shows the new total, and Output
    // shows the strip total. The engine stays the only source of the numbers.
    CHECK_FALSE(contains(patches, "PatchesView::channelLatency"));
    CHECK_FALSE(contains(patches, "PatchesView::tapLatency"));
    CHECK_FALSE(contains(patches, "pluginrack::kSpectralDenoiserLatencySamples"));
    CHECK_FALSE(contains(patches, "audioEngine.stripLatencySamples"));
    CHECK(contains(patches, "audioEngine.stripTapLatencySamples(*ch, socket.tap)"));
    CHECK(contains(patches, "juce::String(ms, 1) + \" ms\""));

    // The tap accessor is the same Item resolution render compensates with, so
    // the cumulative readout stays in step with what the engine actually
    // delays. The strip accessor still wraps the one chainLatencySamples table.
    const auto stripLatency =
        functionBody(cpp, "int AudioEngine::stripLatencySamples(const Channel& strip)");
    CHECK(contains(stripLatency, "chainLatencySamples(strip,"));
    const auto tapLatency =
        functionBody(cpp, "int AudioEngine::stripTapLatencySamples(const Channel& channel,");
    CHECK(contains(tapLatency, "tapLatencySamples("));
}

TEST_CASE("a chain row always resolves to an effect", "[underrun][chain]") {
    const auto cpp = readAudioEngineSource();

    // The row is what runs and bills a built-in; a row with no effect is a
    // dead card. Load and row insertion both restore the family default.
    CHECK(contains(cpp, "bool ensureEffectForChainItem"));
    CHECK(contains(cpp, "bool healDanglingChainRows"));
    CHECK(contains(cpp, "makeDefaultSpectralDenoiserEffect(item.id)"));

    // Load heals every restored strip kind before commit rebuilds the plans.
    CHECK(contains(cpp, "healDanglingChainRows(*channel)"));
    CHECK(contains(cpp, "healDanglingChainRows(*output)"));
    CHECK(contains(cpp, "healDanglingChainRows(*bus)"));

    const auto ensureChannel = functionBody(cpp, "void AudioEngine::ensureChannelChainItem");
    CHECK(contains(ensureChannel, "ensureEffectForChainItem(*channel, item)"));
    const auto ensureOutput = functionBody(cpp, "void AudioEngine::ensureOutputChainItem");
    CHECK(contains(ensureOutput, "ensureEffectForChainItem(*output, item)"));
}

TEST_CASE("a built-in panel owns the editor bay until its card goes",
          "[underrun][ui]") {
    const auto rack = readSource("app/src/RackView.cpp");
    const auto editor = functionBody(rack, "void RackView::refreshEditor");

    // Opening a panel is followed by a rebuild so the new card appears; that
    // rebuild must not close the panel it just created.
    REQUIRE(editor.find("focusedEffectWindow != nullptr") != std::string::npos);
    CHECK(contains(editor, "if (!backed)"));
    CHECK(contains(editor, "closeEffectWindows();"));

    // A panel is backed by its chain row, not the effect vector: removing a
    // card only erases the row and marks the effect bypassed.
    CHECK(contains(editor, "hasRow(pluginrack::ChainItemType::Multiband)"));
    CHECK(contains(editor, "hasRow(pluginrack::ChainItemType::Limiter)"));

    // Selection changes close the panel first, so it cannot follow the user
    // onto another strip.
    CHECK(contains(rack, "closeEffectWindows();"));

    // A selection the engine re-made closes every panel, not just the EQ:
    // they all edit the strip that was on screen.
    const auto selection = functionBody(rack, "void RackView::ensureSelection");
    CHECK(contains(selection, "closeEffectWindows();"));
    CHECK(contains(selection, "closeEqWindow();"));
    CHECK(contains(selection, "closeDynamicsWindow();"));

    // Those closes mute taps on currentChannel()/currentOutput(), so they must
    // run while the old strip is still selected: the selectedId assignment
    // comes after them, never before.
    const auto closeIdx = selection.find("closeEffectWindows();");
    const auto assignIdx = selection.find("selectedId = ");
    REQUIRE(closeIdx != std::string::npos);
    REQUIRE(assignIdx != std::string::npos);
    CHECK(closeIdx < assignIdx);

    // The Dynamics panel takes the bay from a plugin-backed panel too: the
    // close sits before the reuse check so the reuse and the fresh-open paths
    // both clear the other panel, its FFT timer and its armed analyzer tap.
    const auto dynamics = functionBody(rack, "void RackView::focusDynamics");
    CHECK(contains(dynamics, "closeEffectWindows();"));
}

TEST_CASE("latency tuning options reach the device opens",
          "[underrun][latency]") {
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "AudioEngine::setLatencyOption"));
    CHECK(contains(engine, "useLowLatencyInput ? 1 : 2"));
    CHECK(contains(engine, "minimalClockFifo_.load"));
    CHECK(contains(engine, "lowLatencyOutputs_.load"));
    CHECK(contains(engine, "preferExclusive_.load"));
    CHECK(contains(engine, "fullDuplexInput_.load"));
    const auto device = readSource("app/src/DeviceStream.cpp");
    CHECK(contains(device, "delayPlan_.open(deviceBufferSize, renderBlockFrames, planConfig)"));
    CHECK(contains(device, "preferExclusive"));
    // The probe order is policy-driven so the clock can reach ASIO first while
    // captures and extra outputs stay shareable.
    CHECK(contains(device, "pluginrack::deviceTypeOrder(role, preferExclusive, asioAvailable())"));
    CHECK(contains(device, "pluginrack::StreamRole::Input"));
    CHECK_FALSE(contains(device, "juce::StringArray typeOrder { kTypeShared"));
    CHECK(contains(device, "typeSetup.setAttribute(\"deviceType\", chosenTypeName)"));
    CHECK_FALSE(contains(device, "manager.setCurrentAudioDeviceType(typeName, false)"));
    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "LowLatencyInput"));
    CHECK(contains(settings, "MinimalClockFifo"));
    CHECK(contains(settings, "showDeviceBuffer"));
}

TEST_CASE("device startup overlaps probes and opens every stream once", "[underrun][latency]") {
    const auto engine = readAudioEngineSource();
    const auto openPass = functionBody(
        engine, "juce::String AudioEngine::openAllDevicesPass");
    CHECK(contains(openPass, "launchOutputs(openRate, outputProbes)"));
    CHECK(contains(openPass, "launchInputs(openRate, forceInputs, inputProbes)"));
    CHECK(contains(openPass, "setChannelInputDeviceImpl(request.id, request.name, force, rate,"));
    // Every probe is bounded by its own deadline, and a probe that committed
    // to an install is joined (its driver open is bounded inside the probe).
    CHECK(contains(openPass, "settleProbes(outputProbes"));
    CHECK(contains(openPass, "kDeviceOpenTimeoutMs"));
    CHECK_FALSE(contains(openPass, "helper.join"));
    CHECK_FALSE(contains(openPass, "thread.detach"));
    // No rollback wave, no second rate pass: exactly one attempt per stream.
    CHECK_FALSE(contains(openPass, "retryInputs"));
    CHECK_FALSE(contains(openPass, "clockOpened"));
    const auto strips = functionBody(engine, "void AudioEngine::openStripsDevicesNow");
    CHECK(countOccurrences(strips, "openAllDevicesPass(") == 1);
    // The clock is the first output in the strip list, not the lowest id.
    CHECK(contains(openPass, "strip list defines the engine rate"));
    CHECK_FALSE(contains(openPass, "std::sort(outputsWanted"));
    // The reload pins that choice for the reclaim tick.
    CHECK(contains(openPass, "preferredClockOutputId = clockOutputId"));
    CHECK(contains(engine, "currentBufferSize = newBuf"));
    CHECK(contains(engine, "kProbeRenderBlockFrames"));
}

TEST_CASE("failing devices are silenced and named in the progress text",
          "[underrun][latency]") {
    const auto engine = readAudioEngineSource();
    const auto pass = functionBody(engine, "juce::String AudioEngine::openAllDevicesPass");
    // Each endpoint reports the endpoint it is opening: both launchers, plus
    // the one clock retry for a single-client driver.
    CHECK(countOccurrences(pass, "beginDeviceOpen(probe->status)") == 2);
    CHECK(countOccurrences(pass, "endDeviceOpen(probe->status)") == 2);
    CHECK(countOccurrences(pass, "beginDeviceOpen(status)") == 1);
    CHECK(countOccurrences(pass, "endDeviceOpen(status)") == 1);
    const auto engine2 = readAudioEngineSource();
    const auto status = functionBody(engine2, "juce::String AudioEngine::getDeviceOpenStatus");
    CHECK(contains(status, "endpoints in parallel"));
    CHECK(contains(status, " more)"));
    // A slow endpoint keeps its label on screen and shows how long it has run.
    CHECK(contains(status, "getMillisecondCounter"));
    CHECK(contains(status, " s)"));
    // A refusal is reported against the strip and endpoint it belongs to, and
    // a refused clock explains why nothing plays.
    CHECK(contains(pass, "outputsWanted[i].label"));
    CHECK(contains(pass, "inputsWanted[i].label"));
    CHECK(contains(pass, "could not be opened as the clock"));
}

TEST_CASE("a stuck device open times out instead of stalling the pass",
          "[underrun][devices]") {
    const auto engine = readAudioEngineSource();
    const auto header = readSource("app/src/AudioEngine.h");
    CHECK(contains(header, "kDeviceOpenTimeoutMs = 20000"));
    CHECK(contains(header, "struct DeviceOpenResult"));
    CHECK(contains(header, "getLastDeviceOpenResults"));
    // cancel() and beginInstall() are CAS on the same single state, so they
    // are mutually exclusive: a cancelled probe can never reach the mutation.
    const auto gate = readSource("app/src/DeviceOpenGate.h");
    CHECK(contains(gate, "class DeviceOpenGate"));
    CHECK(contains(gate, "compare_exchange_strong(expected, State::Cancelled)"));
    CHECK(contains(gate, "compare_exchange_strong(expected, State::Installing)"));
    const auto deadline = functionBody(header, "class DeviceOpenDeadline");
    CHECK(contains(deadline, "gate_.cancel()"));
    CHECK(contains(deadline, "gate_.beginInstall()"));

    const auto pass = functionBody(engine, "juce::String AudioEngine::openAllDevicesPass");
    // A probe past its deadline is cancelled and joined; the driver open is
    // bounded inside the probe, so the join cannot outlive the pass and no
    // detached worker can commit routing afterwards.
    CHECK(contains(pass, "probe.deadline->cancel()"));
    CHECK(contains(pass, "probe.thread.join()"));
    CHECK_FALSE(contains(pass, "probe.thread.detach()"));
    CHECK(contains(pass, "device: open timeout"));
    CHECK(contains(pass, "lastDeviceOpenResults_ = std::move(summary)"));
    CHECK_FALSE(contains(pass, "helper.join"));

    // The open itself is bounded by the shared deadline and checks it before
    // it publishes anything, so a cancelled opener cannot install into a rig
    // that moved on. The replaced stream is closed on the same bounded helper,
    // so joining a probe that won the install gate cannot wait on the message
    // thread.
    const auto output = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    CHECK(contains(output, "runBoundedOpen("));
    CHECK(contains(output, "deadline->remainingMs()"));
    CHECK(contains(output, "deadline->markTimedOut()"));
    CHECK(contains(output, "deadline->beginInstall()"));
    CHECK_FALSE(contains(output, "deadline->cancelled()"));
    CHECK(contains(output, "Timed out after"));
    CHECK(contains(output, "(*prevHolder)->close()"));
    CHECK(output.find("(*prevHolder)->close()") > output.find("runBoundedOpen("));
    CHECK(output.find("(*prevHolder)->close()") < output.find("playback.open("));
    const auto input = functionBody(engine, "juce::String AudioEngine::setChannelInputDeviceImpl");
    CHECK(contains(input, "runBoundedOpen("));
    CHECK(contains(input, "deadline->remainingMs()"));
    CHECK(contains(input, "deadline->markTimedOut()"));
    CHECK(contains(input, "deadline->beginInstall()"));
    CHECK_FALSE(contains(input, "deadline->cancelled()"));
    CHECK(contains(input, "Timed out after"));
    CHECK(contains(input, "previousCapture->close()"));
    CHECK(input.find("previousCapture->close()") > input.find("runBoundedOpen("));
    CHECK(input.find("previousCapture->close()") < input.find("capture->open("));
    // The last references to a retired stream are dropped off the probe
    // thread: a destructor here would run close() and wait on the message
    // thread, making the supervisor's join unbounded.
    CHECK(contains(input, "previousCapture.reset()"));
    CHECK(input.find("previousCapture.reset()") > input.find("previousCapture->close()"));
    CHECK(contains(input, "releaseOffProbeThreadAfter"));
    CHECK(contains(output, "releaseOffProbeThreadAfter"));

    // Settings reports what happened to each endpoint, including the timeout.
    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "getLastDeviceOpenResults"));
    CHECK(contains(settings, "body.addAndMakeVisible(lastOpenLabel)"));
    CHECK(contains(settings, "Last open:"));
}

TEST_CASE("cancel and beginInstall cannot both win the device open gate",
          "[underrun][devices][gate]") {
    for (int run = 0; run < 500; ++run) {
        pluginrack::DeviceOpenGate gate;
        std::atomic<bool> go{false};
        std::atomic<int> installWins{0};
        std::atomic<int> cancelWins{0};
        std::thread installer([&] {
            while (!go.load(std::memory_order_acquire)) {}
            if (gate.beginInstall()) installWins.fetch_add(1, std::memory_order_relaxed);
        });
        std::thread supervisor([&] {
            while (!go.load(std::memory_order_acquire)) {}
            if (gate.cancel()) cancelWins.fetch_add(1, std::memory_order_relaxed);
        });
        go.store(true, std::memory_order_release);
        installer.join();
        supervisor.join();

        // Exactly one of them owns the decision; the loser cannot move it.
        CHECK(installWins.load() + cancelWins.load() == 1);
        if (cancelWins.load() == 1) {
            CHECK(gate.timedOut());
            CHECK_FALSE(gate.beginInstall());
            CHECK(gate.state() == pluginrack::DeviceOpenGate::State::Cancelled);
        } else {
            CHECK_FALSE(gate.timedOut());
            CHECK_FALSE(gate.cancel());
            CHECK(gate.state() == pluginrack::DeviceOpenGate::State::Installing);
        }
    }

    // A refusal after a cancel never overwrites it: the supervisor's timeout
    // stays the reported outcome.
    pluginrack::DeviceOpenGate cancelled;
    CHECK(cancelled.cancel());
    cancelled.fail();
    cancelled.finish();
    CHECK(cancelled.state() == pluginrack::DeviceOpenGate::State::Cancelled);

    // A refusal after the install gate is terminal; finish lands in Done.
    pluginrack::DeviceOpenGate refused;
    CHECK(refused.beginInstall());
    refused.fail();
    CHECK(refused.state() == pluginrack::DeviceOpenGate::State::Failed);
    pluginrack::DeviceOpenGate done;
    CHECK(done.beginInstall());
    done.finish();
    CHECK(done.state() == pluginrack::DeviceOpenGate::State::Done);
}

TEST_CASE("capture pruning never closes a device under the state lock",
          "[underrun][devices][deadlock]") {
    const auto header = readSource("app/src/AudioEngine.h");
    CHECK(contains(header,
                   "pruneUnusedCaptures(std::vector<std::shared_ptr<InputCapture>>& retired)"));

    const auto engine = readAudioEngineSource();
    const auto prune = functionBody(engine, "void AudioEngine::pruneUnusedCaptures");
    // The last reference moves to the caller; the map erase itself must not
    // destroy the capture, because InputCapture::close() waits on the message
    // thread while the caller holds stateLock.
    CHECK(contains(prune, "retired.push_back(std::move(it->second.capture))"));
    CHECK(contains(prune, "inputCaptures_.erase(it)"));
    CHECK_FALSE(contains(prune, "capture->close()"));

    // No call site may prune without a retirement list, or the destructor
    // would run under stateLock again.
    CHECK_FALSE(contains(engine, "pruneUnusedCaptures();"));
    CHECK(countOccurrences(engine, "pruneUnusedCaptures(retiredCaptures)") >= 5);

    // The duplex output path erases the capture map directly; it has to keep
    // that reference alive until the lock is released too.
    const auto output = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    CHECK(contains(output, "duplexRetiredCaptures.push_back"));
    CHECK(contains(output, "std::move(it->second.capture)"));
}

TEST_CASE("each device is opened with one device type and no retry",
          "[underrun][latency]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto preferred = functionBody(source, "juce::String openWithPreferredType");
    // One initialise() call: picking the type is a name lookup, never a probe.
    CHECK(countOccurrences(preferred, "manager.initialise(") == 1);
    CHECK_FALSE(contains(source, "openWithWildcardSearch"));
    // A missing endpoint fails immediately instead of falling back to the
    // system default and reporting success.
    CHECK(contains(preferred, "No such device: "));
    CHECK(contains(preferred, "manager.closeAudioDevice()"));
}

TEST_CASE("settings apply fails safe and reloads single devices",
          "[underrun][latency]") {
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "AudioEngine::applyDeviceSettings"));
    // No "restore the previous settings and try again" second pass.
    CHECK_FALSE(contains(engine, "restored the previous ones"));
    CHECK(contains(engine, "AudioEngine::reloadAllDevicesAsync"));
    CHECK(contains(engine, "AudioEngine::reloadDeviceAsync"));
    CHECK(contains(engine, "forceReopen"));
    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "Settings pending - Apply to activate"));
    CHECK(contains(settings, "applyDeviceSettings"));
    const auto header = readSource("app/src/SettingsView.h");
    CHECK(contains(header, "Reload All Audio Devices"));
    CHECK(contains(header, "Auto-reload checked devices on error"));
    CHECK(contains(header, "reloadDeviceToggles"));
    CHECK(contains(header, "autoReloadToggle"));
    CHECK(contains(engine, "AudioEngine::reloadDevicesAsync"));
    // One attempt per device: a busy or failing endpoint is reported and left
    // silent instead of being retried after a pause.
    const auto reload = functionBody(engine, "void AudioEngine::reloadDevicesAsync");
    CHECK_FALSE(contains(reload, "attempt <"));
    CHECK_FALSE(contains(reload, "juce::Thread::sleep(400)"));
    CHECK(contains(reload, "beginDeviceOpen(status)"));
}

TEST_CASE("clock reopen keeps feeding other outputs until the new clock runs",
          "[underrun]") {
    const auto body = functionBody(readAudioEngineSource(),
                                   "juce::String AudioEngine::setOutputDeviceImpl");
    // The old clock keeps rendering until the hand-off: the replacement is
    // opened on the bounded helper, and the old stream is retired after it.
    const auto open = body.find("playback.open(");
    REQUIRE(open != std::string::npos);
    const auto stopOld = body.find("(*prevHolder)->setRenderActive(false)");
    REQUIRE(stopOld != std::string::npos);
    CHECK(stopOld > open);
    // The incoming clock starts inactive and is activated with the hand-off,
    // so no second render hook runs while the old clock still feeds.
    CHECK(contains(body, "newPlayback->setRenderActive(false)"));
    CHECK(contains(body, "setRenderActive(true)"));
}

TEST_CASE("buffer-size requests must match the device buffer",
          "[underrun][buffer]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto preferred = functionBody(source, "juce::String openWithPreferredType");
    CHECK(contains(preferred, "getAvailableBufferSizes()"));
    CHECK(contains(preferred, "The device does not support"));
    CHECK(contains(preferred, "manager.closeAudioDevice()"));
    // The old exact-match requirement is gone for drivers that negotiate a
    // supported size different from the ask (M-Audio Duo 480 vs 32).
    CHECK_FALSE(contains(preferred,
                         "device->getCurrentBufferSizeSamples() != requestedBufferSize) {"));
}

TEST_CASE("applying devices releases a reused ASIO client before reopening", "[latency][duplex]") {
    const auto engine = readAudioEngineSource();
    const auto pass = functionBody(engine, "juce::String AudioEngine::openAllDevicesPass");
    // The old behavior: outputs and inputs raced for a single-client ASIO
    // driver in parallel, so Apply could hit "No such device" while Force
    // ASIO (which opens the clock synchronously first) worked.
    // The fix: clock (outputs) open before inputs, and prior playback is
    // closed before the new open.
    const auto out = pass.find("launchOutputs(");
    const auto in = pass.find("launchInputs(");
    REQUIRE(out != std::string::npos);
    REQUIRE(in != std::string::npos);
    CHECK(out < in);
    // Not just launched in order: on the serialized path the clock's callback
    // must be live before any input opens, or the input thread can still win
    // the single-client race.
    const auto serialIn = pass.find("if (serializeForClock && !shouldExit())");
    const auto clockJoin = pass.find("settleProbes(outputProbes, outputResults, summary)");
    REQUIRE(serialIn != std::string::npos);
    REQUIRE(clockJoin != std::string::npos);
    CHECK(clockJoin < serialIn);
    // Inputs on the clock device must be released too, not left holding the
    // endpoint while the clock fronts the join.
    CHECK(contains(pass, "releaseDeviceInputsForClock"));
    // The prior playback must be closed before the new open or the driver
    // refuses the second client and Apply reports "No such device". Both run
    // on the bounded helper, so the probe's join never waits on the close.
    const auto open = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    const auto closeIdx = open.find("(*prevHolder)->close()");
    const auto openIdx = open.find("playback.open(");
    REQUIRE(closeIdx != std::string::npos);
    REQUIRE(openIdx != std::string::npos);
    CHECK(closeIdx < openIdx);
    CHECK(closeIdx > open.find("runBoundedOpen("));
    // ASIO's single-client driver keeps refusing CoCreateInstance for a while
    // after the previous stream closes (JUCE only releases it on destruction).
    // The clock is therefore retried, bounded, before any input launches — the
    // recovery Force ASIO performs by hand.
    const auto retryIdx = pass.find("for (int attempt = 2;");
    const auto inputIdx = pass.find("if (serializeForClock && !shouldExit())");
    REQUIRE(retryIdx != std::string::npos);
    REQUIRE(inputIdx != std::string::npos);
    CHECK(retryIdx < inputIdx);
    // A short ladder is enough now that a still-refused clock is reopened on
    // the message thread below; the ladder only wins when the driver releases
    // within a couple of short waits.
    CHECK(contains(pass, "kClockOpenAttempts"));
    CHECK(contains(pass, "\"No such device\""));
    CHECK(contains(engine, "constexpr int kClockOpenAttempts = 2"));
    CHECK(contains(engine, "constexpr int kClockRetryDelayMs = 150"));
    // A single-client ASIO driver also refuses forever while the open runs on a
    // throwaway worker apartment. Force ASIO works because it opens on the
    // message thread, so a still-refused clock is reopened there — and that
    // wait must be interruptible so quitting cannot deadlock the opener.
    CHECK(contains(pass, "existsAndIsCurrentThread"));
    CHECK(contains(pass, "MessageManager::callAsync"));
    CHECK_FALSE(contains(pass, "MessageManager::callSync"));
    CHECK(contains(pass, "state->done.wait(100)"));
    CHECK(contains(pass, "if (shouldExit()) break;"));
    CHECK(contains(pass, "prepareAliveToken_"));
}

TEST_CASE("input and output buffer sizes are independently configurable",
          "[underrun][buffer]") {
    const auto header = readSource("app/src/AudioEngine.h");
    const auto cpp = readAudioEngineSource();
    CHECK(contains(header, "setInputBufferSize"));
    CHECK(contains(header, "setOutputBufferSize"));
    CHECK(contains(cpp, "requestedInputBufferSize_"));
    CHECK(contains(cpp, "requestedOutputBufferSize_"));
}

TEST_CASE("scene restore starts inserts on the child") {
    const auto file = readSource("app/src/AudioEngineScene.cpp");
    const auto body = functionBody(file, "bool AudioEngine::loadNextPendingInsert");
    CHECK(contains(body, "startChildInsert"));
    CHECK(contains(body, "getChildProcessDsp"));
    CHECK(contains(body, "loading"));
    const auto blocking = functionBody(file, "bool AudioEngine::loadNextPendingInsertBlocking");
    CHECK(contains(blocking, "startChildInsert"));
    CHECK(contains(blocking, "adoptPreparedChildHost"));
    CHECK(contains(blocking, "prepareToPlay"));
    CHECK_FALSE(contains(body, "loadPlugin"));
    CHECK_FALSE(contains(body, "callAsync"));
    CHECK_FALSE(contains(body, "[this"));
    CHECK_FALSE(contains(body, ", this"));
}

TEST_CASE("scene restore loads plugins before the device handoff",
          "[plugin][restore]") {
    const auto cpp = readAudioEngineSource();
    const auto prepare = functionBody(cpp, "juce::String AudioEngine::prepareSceneRestore");
    const auto load = functionBody(cpp, "bool AudioEngine::loadNextPendingInsertBlocking");
    const auto commit = restoreCommitBodies(cpp);
    // Building queues every insert with its saved state; only the staged
    // loader instantiates them, and the commit never loads a plugin itself.
    CHECK(contains(prepare, "savedInsert.pluginState"));
    CHECK(contains(prepare, "pending.push_back"));
    CHECK(contains(load, "loadPlugin"));
    CHECK(contains(load, "load.pluginState"));
    CHECK(contains(load, "startChildInsert"));
    CHECK(!contains(commit, "loadPlugin"));
    // Devices are opened only after every queued plugin was committed.
    CHECK(contains(commit, "openStripsDevicesAsync()"));
}

TEST_CASE("the synchronous restore drains the staged queue", "[plugin][restore]") {
    const auto body = functionBody(readAudioEngineSource(),
                                   "juce::String AudioEngine::restoreScene");
    CHECK(contains(body, "prepareSceneRestore"));
    CHECK(contains(body, "loadNextPendingInsertBlocking"));
    CHECK(contains(body, "commitSceneRestore"));
}

TEST_CASE("the staged restore keeps the message loop free", "[plugin][restore]") {
    const auto cpp = readAudioEngineSource();
    const auto begin = functionBody(cpp, "juce::String AudioEngine::beginSceneRestore");
    CHECK(contains(begin, "restoreActive_.store(true"));
    CHECK(contains(begin, "startTimer(1)"));
    // One insert per timer turn, then the same commit the blocking path uses.
    const auto tick = functionBody(cpp, "void AudioEngine::timerCallback");
    CHECK(contains(tick, "loadNextPendingInsert"));
    CHECK(contains(tick, "commitSceneRestore"));
    CHECK(contains(tick, "finished(errors)"));
    // Shutdown mid-restore must not leak a timer or a half-built rig.
    const auto destructor = functionBody(cpp, "AudioEngine::~AudioEngine");
    CHECK(contains(destructor, "abortSceneRestore"));
}

TEST_CASE("scene save captures the live plugin state", "[plugin][restore]") {
    const auto body = functionBody(readAudioEngineSource(),
                                   "pluginrack::Scene AudioEngine::makeScene");
    CHECK(contains(body, "captureState"));
    CHECK(contains(body, "childHostEnabled"));
    CHECK(contains(body, "pluginStateStale"));
    CHECK(contains(body, "pluginStateUnavailable"));
    CHECK(contains(body, "pluginStateCapturedAtMs"));
    CHECK(contains(body, "pluginState"));

    // An empty but successful child fetch is not a timeout: only an error
    // may produce the stale/unavailable fallback.
    const auto capture = functionBody(
        readSource("app/src/PluginHost.cpp"),
        "PluginHost::StateCapture PluginHost::captureState");
    CHECK(contains(capture, "if (childError.isEmpty())"));
    CHECK(contains(capture, "kNoStateReply"));
}

TEST_CASE("control calls bound the lock wait as well as the reply") {
    // A resync worker can hold controlLock_ inside a 5 s setState. The save
    // budget must also cover the wait for that lock.
    const auto call = functionBody(readSource("app/src/PluginProcessHost.cpp"),
                                   "bool PluginProcessHost::controlCall");
    CHECK(contains(call, "tryEnter"));
    CHECK(contains(call, "control channel is busy"));
    CHECK(contains(call, "deadline"));
}

TEST_CASE("scene save captures state with the bounded path") {
    const auto body = functionBody(readSource("app/src/AudioEngineScene.cpp"),
                                   "pluginrack::Scene AudioEngine::makeScene");
    CHECK(contains(body, "captureState(captureTimeout())"));
    CHECK(contains(body, "childHostEnabled"));
    CHECK(contains(body, "pluginStateStale"));
    CHECK(contains(body, "pluginStateUnavailable"));
    CHECK(contains(body, "pluginStateCapturedAtMs"));
    CHECK(contains(body, "kSceneCaptureBudgetMs"));
}

TEST_CASE("manual save marks bounded plugin captures") {
    // Explicit saves fill the heavy state after the cheap scene copy. They
    // must use the same stale/unavailable markers as makeScene, and include
    // child-only slots, or a timeout is saved as a fresh state.
    const auto body = functionBody(readAudioEngineSource(),
                                   "void AudioEngine::captureScenePluginStates");
    CHECK(contains(body, "captureState"));
    CHECK(contains(body, "childHostEnabled"));
    CHECK(contains(body, "pluginStateStale"));
    CHECK(contains(body, "pluginStateUnavailable"));
    CHECK(contains(body, "pluginStateCapturedAtMs"));
    CHECK_FALSE(contains(body, "getStateAsBase64"));
}

TEST_CASE("views read device strings through the locked snapshot", "[underrun][thread]") {
    // The device opener assigns the strip device name/error Strings on its
    // worker thread. Copying them from the message thread without stateLock
    // reads a torn StringHolder pointer and faults inside String::operator=.
    const auto channelStrip = readSource("app/src/ChannelStrip.cpp");
    const auto refresh = functionBody(channelStrip, "void ChannelStrip::refreshInput");
    CHECK(contains(refresh, "audioEngine.getChannelDeviceState(channel.id)"));
    CHECK_FALSE(contains(refresh, "setDeviceName(channel.inputDeviceName)"));
    CHECK_FALSE(contains(refresh, "setError(channel.inputError)"));

    const auto mixer = readSource("app/src/MixerComponent.cpp");
    const auto outputRefresh =
        functionBody(mixer, "void MixerComponent::OutputStrip::refresh()");
    CHECK(contains(outputRefresh, "audioEngine.getOutputDeviceState(output.id)"));
    CHECK_FALSE(contains(outputRefresh, "setDeviceName(output.outputDeviceName)"));

    const auto engine = readAudioEngineSource();
    const auto clock = functionBody(engine, "juce::String AudioEngine::getClockDescription");
    CHECK(contains(clock, "const juce::ScopedLock lock(stateLock)"));
    CHECK_FALSE(contains(clock, "getActiveDeviceType"));

    const auto main = readSource("app/src/MainComponent.cpp");
    CHECK(contains(main, "audioEngine.getDeviceErrors()"));
    CHECK_FALSE(contains(main, "c->inputError"));
}

TEST_CASE("an already-open input is reused or released before reopening",
          "[underrun][thread]") {
    const auto engine = readAudioEngineSource();
    const auto body =
        functionBody(engine, "juce::String AudioEngine::setChannelInputDeviceImpl");
    // Reuse compares the ring the capture was sized for, not the clock block
    // that was still unknown when it opened: an exact block match reopens a
    // device this process already holds, the driver refuses the second client,
    // and the user sees an error next to working audio.
    CHECK(contains(body, "it->second.renderBlockFrames >= capacityReserveFrames"));
    CHECK_FALSE(contains(body, "it->second.renderBlockFrames >= currentBufferSize"));
    // Any real reopen releases the endpoint first, on the same bounded helper
    // as the open, so the probe's join cannot wait on the message thread.
    const auto close = body.find("previousCapture->close()");
    const auto open = body.find("capture->open(");
    REQUIRE(close != std::string::npos);
    REQUIRE(open != std::string::npos);
    CHECK(close < open);
    CHECK(close > body.find("runBoundedOpen("));
}

TEST_CASE("adding a VST scans in a child process and creates on the message thread",
          "[plugin][ui]") {
    const auto engine = readAudioEngineSource();
    const auto add = functionBody(engine, "void AudioEngine::addPluginAsync");
    // The scan runs in a child process (seconds of enumeration, and a plugin
    // that faults there must not take the app down), so it is safe on a worker.
    CHECK(contains(add, "juce::Thread::launch"));
    CHECK(contains(add, "PluginHost::scanFile"));
    CHECK(contains(add, "MessageManager::callAsync"));
    // Creating the instance stays on the message thread: JUCE creates plugins
    // there, and loading the DLL on one thread and using it on another faults
    // inside some VST3s (Native Instruments' Raum and Replika). Calling
    // createPluginInstance from a worker does not help: JUCE posts the work back
    // to the message thread and waits, so the UI still freezes.
    CHECK(contains(add, "PluginHost::instantiate"));
    CHECK_FALSE(contains(add, "PluginHost::loadFromFile"));
    const auto post = add.find("juce::MessageManager::callAsync");
    const auto create = add.find("PluginHost::instantiate(");
    const auto adopt = add.find("insert->pluginHost.adopt(loaded)");
    REQUIRE(post != std::string::npos);
    REQUIRE(create != std::string::npos);
    REQUIRE(adopt != std::string::npos);
    CHECK(post < create);
    CHECK(create < adopt);

    const auto addOutput = functionBody(engine, "void AudioEngine::addOutputPluginAsync");
    CHECK(contains(addOutput, "juce::Thread::launch"));
    CHECK(contains(addOutput, "PluginHost::scanFile"));
    CHECK(contains(addOutput, "PluginHost::instantiate"));
    CHECK_FALSE(contains(addOutput, "PluginHost::loadFromFile"));

    // The child process is this executable with --scan-plugin, and the scan
    // itself only runs there.
    const auto host = readSource("app/src/PluginHost.cpp");
    CHECK(contains(host, "juce::ChildProcess"));
    CHECK(contains(host, "pluginHostIpc::kScanSwitch"));
    CHECK(contains(host, "PluginHost::scanFileInProcess"));
    CHECK(contains(host, "sharedFormatLock()"));
    CHECK(contains(host, "pluginprepare::prepareInstance(*plugin, preparedRate, preparedBlock)"));
    // A restore must never configure a VST3 at 0 Hz / 0 frames.
    CHECK(contains(host, "if (sampleRate <= 0.0) sampleRate = 48000.0"));
    // And a render must never hand a plugin fewer channels than its buses.
    CHECK(contains(host, "if (pluginInputs > channels)"));
    CHECK(contains(host, "compositeChannels >= pluginInputs"));

    const auto rack = readSource("app/src/RackView.cpp");
    const auto insert = functionBody(rack, "juce::String RackView::insertPlugin");
    CHECK(contains(insert, "addPluginAsync"));
    CHECK(contains(insert, "addOutputPluginAsync"));
    CHECK_FALSE(contains(insert, "audioEngine.addPlugin("));
}

TEST_CASE("crashes are logged with a backtrace", "[crash]") {
    const auto main = readSource("app/src/Main.cpp");
    CHECK(contains(main, "setApplicationCrashHandler"));
    CHECK(contains(main, "getStackBacktrace"));
    CHECK(contains(main, "crash-"));
    CHECK(contains(main, "setCurrentLogger"));
    const auto cmake = readSource("app/CMakeLists.txt");
    CHECK(contains(cmake, "/Zi"));
    CHECK(contains(cmake, "target_link_options(pluginrack_app PRIVATE /DEBUG)"));
}

TEST_CASE("scene save captures plugin state outside the audio lock", "[underrun][rt]") {
    // render() only yields a few times for stateLock before it pushes silence,
    // so makeScene must not run plugin code while holding it.
    const auto cpp = readAudioEngineSource();
    const auto save = functionBody(cpp, "pluginrack::Scene AudioEngine::makeScene");
    const auto lockStart = save.find("const juce::ScopedLock lock(stateLock)");
    REQUIRE(lockStart != std::string::npos);
    // The settings block is the last thing copied under the lock; everything
    // after it (the plugin state capture) runs unlocked.
    const auto lockEnd = save.find("scene.audio = getDeviceSettings();");
    REQUIRE(lockEnd != std::string::npos);
    const auto capture = save.find("captureState");
    REQUIRE(capture != std::string::npos);
    CHECK(capture > lockEnd);
}

TEST_CASE("removing the last channel is refused instead of losing the session",
          "[app][session]") {
    const auto cpp = readAudioEngineSource();
    // A refusal needs a message, so the signature returns one like removeOutput.
    CHECK(contains(cpp, "juce::String AudioEngine::removeChannel"));
    const auto remove = functionBody(cpp, "juce::String AudioEngine::removeChannel");
    CHECK(contains(remove, "isOpeningDevices()"));
    CHECK(contains(remove, "Audio devices are still starting up"));
    CHECK(contains(remove, "channels.size() <= 1"));
    CHECK(contains(remove, "At least one channel is required"));

    // ...and the strip has to show it, like the output strip does.
    const auto mixer = readSource("app/src/MixerComponent.cpp");
    const auto strips = functionBody(mixer, "void MixerComponent::rebuildChannelStrips");
    CHECK(contains(strips, "removeChannel(id)"));
    CHECK(contains(strips, "showMessageBoxAsync"));
}

TEST_CASE("exit autosave never swallows a failed save", "[app][session]") {
    // shutdown() terminates the process right after this call, so the error is
    // logged and left for the next launch instead of being dropped.
    const auto mainComponent = readSource("app/src/MainComponent.cpp");
    const auto exitSave = functionBody(mainComponent, "void MainComponent::saveSceneOnExit");
    CHECK(contains(exitSave, "SceneBridge::saveDocumentLast"));
    CHECK(contains(exitSave, "isNotEmpty()"));
    CHECK(contains(exitSave, "writeSaveFailureNote"));

    const auto bridge = readSource("app/src/SceneBridge.cpp");
    CHECK(contains(bridge, "SceneBridge::writeSaveFailureNote"));
    CHECK(contains(bridge, "SceneBridge::takeSaveFailureNote"));
    const auto startup = functionBody(mainComponent, "void MainComponent::startNormalSession");
    CHECK(contains(startup, "takeSaveFailureNote"));
}

TEST_CASE("a headless recall probe waits for an idle rig and never opens a modal",
          "[app][session]") {
    // The probe used to start inside the window where a load has set
    // sceneLoading_ but the engine has not yet reported a restore, so it hit
    // "A scene is already loading." and the alert wedged the run with the
    // process still alive.
    const auto cpp = readSource("app/src/MainComponent.cpp");
    const auto probe = functionBody(cpp, "void MainComponent::startRecallProbeIfRequested");
    CHECK(contains(probe, "sceneLoading_"));
    CHECK(contains(probe, "isSceneRestoreActive()"));
    CHECK(contains(probe, "isOpeningDevices()"));

    // A headless run has nobody to dismiss an alert.
    CHECK(contains(cpp, "headlessProbe_ = probeIndex"));
    const auto showError = functionBody(cpp, "void MainComponent::showError");
    CHECK(contains(showError, "headlessProbe_"));
    CHECK(contains(showError, "writeToLog"));
}

TEST_CASE("scenes are validated after loading, not only before saving", "[app][scene]") {
    const auto bridge = readSource("app/src/SceneBridge.cpp");
    const auto helper = functionBody(bridge, "std::optional<pluginrack::SceneDocument> loadValidatedDocument");
    CHECK(contains(helper, "pluginrack::validateDocument"));
    const auto sceneHelper = functionBody(bridge, "std::optional<pluginrack::Scene> loadValidatedScene");
    CHECK(contains(sceneHelper, "loadValidatedDocument"));
    const auto load = functionBody(
        bridge, "std::optional<pluginrack::Scene> SceneBridge::load(const juce::File& file");
    CHECK(contains(load, "loadValidatedScene"));
    const auto last = functionBody(bridge, "std::optional<pluginrack::Scene> SceneBridge::loadLast");
    CHECK(contains(last, "loadValidatedScene"));
}

TEST_CASE("scene and plugin inputs are bounded before native code runs", "[app][security]") {
    const auto bridge = readSource("app/src/SceneBridge.cpp");
    const auto helper = functionBody(bridge, "std::optional<pluginrack::SceneDocument> loadValidatedDocument");
    CHECK(contains(bridge, "fileSize > pluginrack::kMaxSceneDocumentBytes"));
    CHECK(contains(bridge, "kMaxSceneDocumentBytes"));
    CHECK(contains(helper, "loadFileAsString"));

    const auto host = readSource("app/src/PluginHost.cpp");
    CHECK(contains(host, "kMaxPluginStateBase64Chars"));
    CHECK(contains(host, "INT_MAX"));
}

TEST_CASE("save names reject Windows device names and excessive lengths", "[app][security]") {
    const auto bridge = readSource("app/src/SceneBridge.cpp");
    CHECK(contains(bridge, "kMaxSaveNameLength"));
    CHECK(contains(bridge, "startsWith(\"com\")"));
    CHECK(contains(bridge, "startsWith(\"lpt\")"));
}

TEST_CASE("fetched dependencies are pinned to commit hashes", "[app][security]") {
    // PR-04: a moving Git tag can silently change the build. Fetched deps pin
    // to an exact 40-char SHA instead.
    for (const char* path : {"core/CMakeLists.txt", "tests/CMakeLists.txt"}) {
        const auto text = readSource(path);
        CHECK_FALSE(contains(text, "GIT_TAG v"));
        bool hasSha = false;
        for (auto pos = text.find("GIT_TAG "); pos != std::string::npos;
             pos = text.find("GIT_TAG ", pos + 1)) {
            const auto shaStart = pos + 8;
            if (shaStart + 40 <= text.size()) {
                const auto sha = text.substr(shaStart, 40);
                bool hex = true;
                for (const char c : sha) {
                    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                        hex = false;
                    }
                }
                if (hex) {
                    hasSha = true;
                }
            }
        }
        CHECK(hasSha);
    }
}

TEST_CASE("plugin discovery and child scanning are bounded", "[plugin][security]") {
    const auto library = readSource("app/src/PluginLibrary.cpp");
    CHECK(contains(library, "kMaxScanBundles"));
    CHECK(contains(library, "kMaxScanDepth"));
    CHECK(contains(library, "isSymbolicLink"));

    const auto host = readSource("app/src/PluginHost.cpp");
    const auto scan = functionBody(host, "juce::Array<juce::PluginDescription> PluginHost::scanFile");
    CHECK(contains(scan, "StringArray"));
    CHECK_FALSE(contains(scan, "getFullPathName().quoted()"));
    CHECK(contains(scan, "Network plugin paths are not supported"));
    // PR-02: the child scanner must be bounded in time and output, and must
    // fail closed (never fall back to scanning in the main app).
    CHECK(contains(scan, "kScanTimeoutMs"));
    CHECK(contains(scan, "kMaxScanOutputBytes"));
    CHECK(contains(scan, "child.kill()"));
    CHECK(contains(scan, "waitForProcessToFinish"));
    CHECK_FALSE(contains(scan, "scanFileInProcess(file, error)"));
}

TEST_CASE("the picked class inside a bundle reaches the loader", "[plugin][ui]") {
    const auto cpp = readAudioEngineSource();
    const auto choose = functionBody(cpp, "juce::PluginDescription chooseDescription");
    CHECK(contains(choose, "description.uniqueId == pluginUniqueId"));

    for (const char* signature : {"void AudioEngine::addPluginAsync",
                                  "void AudioEngine::addOutputPluginAsync"}) {
        const auto add = functionBody(cpp, signature);
        CHECK(contains(add, "pluginUniqueId"));
        CHECK(contains(add, "chooseDescription"));
        CHECK_FALSE(contains(add, "descriptions.getReference(0)"));
    }

    // Scene restore reopens the same class the slot was created from.
    const auto host = readSource("app/src/PluginHost.cpp");
    const auto load = functionBody(host, "PluginHost::LoadedPlugin PluginHost::loadFromFile");
    CHECK(contains(load, "description.uniqueId == pluginUniqueId"));
}

TEST_CASE("new inserts start on the child") {
    // A fresh insert must never build an app-side instance on the child path:
    // the worker starts the child (including the blocking format handshake)
    // and the message thread only publishes it.
    const auto engine = readAudioEngineSource();
    const auto engineHeader = readSource("app/src/AudioEngine.h");
    // The handshake helper is static: the worker must never dereference the
    // engine, which may be destroyed while the worker runs.
    CHECK(contains(engineHeader, "static bool startChildInsert"));
    const auto startBody = functionBody(engine, "bool AudioEngine::startChildInsert");
    CHECK(contains(startBody, "->prepare("));
    CHECK(contains(startBody, "latencySamples(100)"));
    CHECK(contains(startBody, "killAndReap()"));
    // The prepared adoption publishes without blocking: no state push, no
    // format publish, no latency query on the message thread.
    const auto host = readSource("app/src/PluginHost.cpp");
    const auto prepared = functionBody(host, "bool PluginHost::adoptPreparedChildHost");
    CHECK(contains(prepared, "publishPreparedChildHost("));
    CHECK_FALSE(contains(prepared, "setState("));
    CHECK_FALSE(contains(prepared, "->prepare("));
    CHECK_FALSE(contains(prepared, "latencySamples("));
    // A rejected child is reaped, not leaked: the dead-child branch kills it,
    // and a dropped insert's destructor stops the host.
    CHECK(contains(prepared, "killAndReap()"));
    for (const char* signature : {"void AudioEngine::addPluginAsync",
                                  "void AudioEngine::addOutputPluginAsync"}) {
        const auto body = functionBody(engine, signature);
        CHECK(contains(body, "startChildInsert"));
        CHECK(contains(body, "adoptPreparedChildHost"));
        CHECK(contains(body, "getChildProcessDsp"));
        // Startup and the format handshake run on the worker (before the
        // hop), adoption on the message thread (after it). The child never
        // takes the message-thread instance path, so loadChildHost is gone
        // here and exactly one instantiate remains: the --in-process-dsp
        // branch. The call sites (not the comments naming them) order the
        // handoff.
        const auto post = body.find("MessageManager::callAsync");
        const auto start = body.find("AudioEngine::startChildInsert(");
        const auto adopt = body.find("adoptPreparedChildHost(std::move(child)");
        REQUIRE(post != std::string::npos);
        REQUIRE(start != std::string::npos);
        REQUIRE(adopt != std::string::npos);
        CHECK(start < post);
        CHECK(post < adopt);
        CHECK_FALSE(contains(body, "loadChildHost"));
        CHECK(countOccurrences(body, "PluginHost::instantiate") == 1);
        // The worker captures no `this` and checks the alive token before
        // scanning, before starting, after the handshake, and on the message
        // thread before touching the engine.
        CHECK_FALSE(contains(body, "launch([this"));
        CHECK(countOccurrences(body, "if (!alive->load(") >= 3);
        // The format snapshot is taken under the first lock and verified
        // under the install lock; a moved clock refuses the install (the
        // message callback reaches the engine through `self`, so either
        // qualification matches).
        CHECK(contains(body, "rate = currentSampleRate;"));
        CHECK(contains(body, "block = currentBufferSize;"));
        CHECK(contains(body, "currentSampleRate != rate"));
        CHECK(contains(body, "currentBufferSize != block"));
        CHECK(contains(body, "The audio format changed while the plugin was loading. Please try again."));
        // Dry-slot shape: metadata (path/name/class) is set outside the
        // child-null branch and the install push is outside it too, so a
        // failed child still installs a dry Reload-able slot. The adoption
        // branch (with its brace) is the anchor: the early alive-check reaps
        // with no brace.
        const auto meta = body.find("insert->pluginPath = file.getFullPathName();");
        const auto branch = body.find("if (child != nullptr) {");
        const auto push = body.find("push_back(std::move(insert))");
        REQUIRE(meta != std::string::npos);
        REQUIRE(branch != std::string::npos);
        REQUIRE(push != std::string::npos);
        CHECK(meta < branch);
        CHECK(push > branch);
        // A failed child keeps latency 0: the store only runs on adoption
        // success (the slot default is 0), and an installed-dry slot reports
        // that it was installed instead of reading as an add failure.
        CHECK(contains(body, "but its audio engine could not start ("));
    }
}

TEST_CASE("the plugin menu refreshes when the scan finishes", "[plugin][ui]") {
    const auto menu = readSource("app/src/PluginMenu.cpp");
    const auto refresh = functionBody(menu, "class ScanRefresh final : public juce::ChangeListener");
    CHECK(contains(refresh, "addChangeListener"));
    CHECK(contains(refresh, "isScanning()"));
    CHECK(contains(refresh, "showAddPluginMenu"));
    // The menu row must carry the class, not just the bundle path.
    CHECK(contains(menu, "description.uniqueId"));
}

TEST_CASE("reset to defaults restores the dynamics rows and the chain", "[app][ui]") {
    const auto mainComponent = readSource("app/src/MainComponent.cpp");
    CHECK(contains(mainComponent, "setChannelEffects(c->id, pluginrack::defaultDynamicsEffects())"));
    CHECK(contains(mainComponent, "setChannelChain(c->id, AudioEngine::defaultChain())"));
    CHECK(contains(mainComponent, "setOutputEffects(outputId, pluginrack::defaultDynamicsEffects())"));
    CHECK(contains(mainComponent, "setOutputChain(outputId, AudioEngine::defaultChain())"));
    CHECK(contains(mainComponent, "Strip names, device assignments and watched streams are kept"));
}

TEST_CASE("the clock callback records render telemetry without locking",
          "[latency][telemetry]") {
    const auto cpp = readAudioEngineSource();
    const auto render = functionBody(cpp, "void AudioEngine::render(int frames)");
    CHECK(contains(render, "std::chrono::steady_clock::now()"));
    // Every exit path that the user can hear must leave a record, or the p99
    // would describe a filtered subset of callbacks.
    CHECK(contains(render, "pluginrack::AudioTelemetry::flagRenderMiss"));
    CHECK(contains(render, "pluginrack::AudioTelemetry::flagOversized"));
    CHECK(contains(render, "recordRenderTelemetry(frames, elapsedNanos(), renderFlags, clockFillFrames)"));
    // Deadline-aware slicing and the insert scrubber are both part of the
    // callback now; neither may allocate or take a lock.
    CHECK(contains(render, "pluginrack::planSlices(frames, slicingEnabled ? 4 : 1)"));
    CHECK(contains(render, "pluginrack::deadlineExceededMs"));
    CHECK(contains(render, "pluginrack::scrubNonFinite"));
    CHECK(contains(render, "pluginrack::AudioTelemetry::flagPartialRender"));
    CHECK(contains(render, "pluginrack::AudioTelemetry::flagNonFiniteScrub"));

    const auto record = functionBody(cpp, "void AudioEngine::recordRenderTelemetry");
    CHECK(contains(record, "renderTelemetry_.push(sample)"));
    CHECK_FALSE(contains(record, "ScopedLock"));
    CHECK_FALSE(contains(record, "new "));

    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "audioEngine.getRenderTelemetry()"));
    CHECK(contains(settings, "render.renderWorstOverBlockPercent"));
}

TEST_CASE("the guided low-latency search only moves through the settings path",
          "[latency][profile]") {
    const auto cpp = readAudioEngineSource();
    const auto tick = functionBody(cpp, "AudioEngine::LatencyProfileState AudioEngine::tickLatencyProfile");
    // Every step is an ordinary Apply, so a refused buffer still restores the
    // previous one through the existing safety net.
    CHECK(contains(tick, "applyDeviceSettings(settings)"));
    CHECK(contains(tick, "latencyProfile_.onApplied("));
    CHECK(contains(tick, "takeDeviceOpenErrors()"));
    CHECK(contains(tick, "pluginrack::LatencyProfile::Action::Revert"));

    const auto start = functionBody(cpp, "void AudioEngine::startLatencyProfile");
    CHECK(contains(start, "latencyProfile_.start("));

    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "audioEngine.isLatencyProfileActive()"));
    CHECK(contains(settings, "audioEngine.startLatencyProfile()"));
    CHECK(contains(settings, "audioEngine.cancelLatencyProfile()"));
    CHECK(contains(settings, "audioEngine.tickLatencyProfile()"));
}

TEST_CASE("a non-clock output keeps the monitor FIFO depth", "[latency][outputs]") {
    const auto cpp = readAudioEngineSource();
    const auto open = functionBody(cpp, "juce::String AudioEngine::setOutputDeviceImpl");
    CHECK(contains(open, "lowLatencyOutputs_.load(std::memory_order_relaxed) ? 2 : 4"));
    // The retired stream-output class no longer deepens any output.
    CHECK_FALSE(contains(open, "streamOutput"));
    const auto scene = readSource("core/include/pluginrack/Scene.h");
    CHECK_FALSE(contains(scene, "bool streamOutput"));
    const auto codec = readSource("core/src/SceneCodec.cpp");
    CHECK_FALSE(contains(codec, "j.value(\"streamOutput\""));
}

TEST_CASE("audio callbacks register with MMCSS and disable denormals",
          "[latency][rt]") {
    const auto device = readSource("app/src/DeviceStream.cpp");
    const auto input = functionBody(device, "void InputCapture::audioDeviceIOCallbackWithContext");
    const auto output = functionBody(device, "void OutputPlayback::audioDeviceIOCallbackWithContext");
    for (const auto& body : {input, output}) {
        CHECK(contains(body, "realtime::registerProAudioThread()"));
        CHECK(contains(body, "juce::ScopedNoDenormals"));
    }
    const auto helper = readSource("app/src/RealtimeThread.h");
    CHECK(contains(helper, "AvSetMmThreadCharacteristicsW"));
    CHECK(contains(helper, "thread_local Registration"));
}

TEST_CASE("the clock FIFO is trimmed to its running depth after the hand-off",
          "[underrun][latency]") {
    const auto device = readSource("app/src/DeviceStream.cpp");
    const auto header = readSource("app/src/DeviceStream.h");
    CHECK(contains(header, "void setTargetFillBlocks(int blocks)"));
    CHECK(contains(header, "std::atomic<bool> trimToTarget"));
    const auto setter = functionBody(device, "void OutputPlayback::setTargetFillBlocks");
    CHECK(contains(setter, "targetFillFrames.store(wanted"));
    CHECK(contains(setter, "trimToTarget.store(true"));

    // The trim must happen on the device callback (the only consumer) before
    // the new block is pushed, so no second thread ever touches the FIFO.
    const auto callback =
        functionBody(device, "void OutputPlayback::audioDeviceIOCallbackWithContext");
    CHECK(contains(callback, "trimToTarget.exchange(false"));
    const auto trim = callback.find("trimToTarget.exchange");
    const auto push = callback.find("renderHook(numSamples)");
    CHECK(trim != std::string::npos);
    CHECK(push != std::string::npos);
    CHECK(trim < push);

    // A synchronous open primes four blocks; the hand-off is where that
    // latency is given back — to zero, because the block pushed in a callback
    // is the block that same callback plays.
    const auto engine = readAudioEngineSource();
    const auto open = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    const auto handoff = open.find("out->output = std::move(*playbackHolder);");
    REQUIRE(handoff != std::string::npos);
    const auto settle = open.find("setTargetFillBlocks(0)", handoff);
    const auto activate = open.find("setRenderActive(true)", handoff);
    REQUIRE(settle != std::string::npos);
    REQUIRE(activate != std::string::npos);
    CHECK(settle < activate);
}

TEST_CASE("an ASIO open failure explains the single-client rule", "[latency][devices]") {
    const auto device = readSource("app/src/DeviceStream.cpp");
    const auto open = functionBody(device, "juce::String openWithPreferredType");
    // The most common ASIO failure is a second client on a driver that only
    // accepts one; the raw driver error does not say that.
    CHECK(contains(open, "pluginrack::deviceBackendOf(chosenTypeName.toStdString()) == pluginrack::DeviceBackend::Asio"));
    CHECK(contains(open, "ASIO interfaces accept one client"));
    // ASIO must still be reachable end to end.
    CHECK(contains(device, "createAudioIODeviceType_ASIO"));
    CHECK(contains(device, "pluginrack::deviceTypeOrder(role, preferExclusive, asioAvailable())"));
}

TEST_CASE("the duplex clock carries its captures in one callback", "[latency][duplex]") {
    const auto device = readSource("app/src/DeviceStream.cpp");
    const auto header = readSource("app/src/DeviceStream.h");

    // One driver client, both directions.
    CHECK(contains(header, "int duplexInputChannels = 0"));
    const auto openWithType = functionBody(device, "juce::String openWithPreferredType");
    CHECK(contains(openWithType, "if (duplexInputChannels > 0)"));
    CHECK(contains(openWithType, "wantInput = true"));

    // Capture is handed to the engine before it renders, and the callback
    // returns without touching the FIFO.
    const auto callback =
        functionBody(device, "void OutputPlayback::audioDeviceIOCallbackWithContext");
    const auto feed = callback.find("duplexInputHook(inputChannelData, numInputChannels)");
    const auto render = callback.find("renderHook(numSamples)");
    const auto earlyReturn = callback.find("fillFrames.store(0, std::memory_order_relaxed)");
    REQUIRE(feed != std::string::npos);
    REQUIRE(render != std::string::npos);
    REQUIRE(earlyReturn != std::string::npos);
    CHECK(feed < render);
    CHECK(render < earlyReturn);
    // The render result is already in the device buffer: clearing it after the
    // hook would erase the audio.
    CHECK(contains(callback, "if (!rendered) {"));

    // push() writes straight through instead of queueing.
    const auto push = functionBody(device, "void OutputPlayback::push");
    CHECK(contains(push, "if (duplex_.load(std::memory_order_relaxed))"));
    CHECK(contains(push, "currentOutputChannels[ch]"));
    CHECK(contains(push, "std::memcpy(dst, src.getReadPointer(srcCh)"));

    // Engine: no second client, and the channel reads the callback's buffers.
    const auto engine = readAudioEngineSource();
    const auto inputOpen = functionBody(engine, "juce::String AudioEngine::setChannelInputDeviceImpl");
    CHECK(contains(inputOpen, "duplexActive_.load(std::memory_order_acquire)"));
    CHECK(contains(inputOpen, "deviceName == duplexDeviceName_"));
    CHECK(contains(inputOpen, "c->duplexInput = true"));
    // A capture already holding the endpoint must be released before the
    // duplex open, or a single-client driver refuses it.
    const auto clockOpen = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    CHECK(contains(clockOpen, "if (c->inputDeviceName == deviceName) c->input.reset();"));
    CHECK(contains(clockOpen, "inputCaptures_.erase(it)"));
    const auto renderBody = functionBody(engine, "void AudioEngine::render(int frames)");
    CHECK(contains(renderBody, "if (channel->duplexInput.get())"));
    CHECK(contains(renderBody, "pullDuplexInput(*channel, frames)"));
    const auto pull = functionBody(engine, "void AudioEngine::pullDuplexInput");
    CHECK(contains(pull, "duplexInputBuffers_[source]"));
    CHECK(contains(pull, "channel.inputChannels"));
}

TEST_CASE("a refused duplex open falls back to the split path", "[latency][duplex]") {
    const auto engine = readAudioEngineSource();
    const auto open = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    const auto fallback = open.find("if (openErr.isNotEmpty() && usedDuplex > 0)");
    REQUIRE(fallback != std::string::npos);
    // Exactly one retry, and it is the output-only variant.
    const auto retry = open.find("0);", fallback);
    CHECK(retry != std::string::npos);
    CHECK(contains(open, "Falling back keeps the clock alive"));
}

TEST_CASE("the audio backend is visible on the strips and in the budget",
          "[latency][ui]") {
    const auto helper = readSource("app/src/DeviceBackend.h");
    CHECK(contains(helper, "pluginrack::deviceBackendTag("));
    CHECK(contains(helper, "pluginrack::deviceBackendOf("));
    CHECK(contains(helper, "deviceBackendIsAsio"));

    // Per-strip tag: the device line must name the backend, not only the device.
    const auto control = readSource("app/src/DeviceControl.cpp");
    CHECK(contains(control, "deviceBackendTag(backendType)"));
    CHECK(contains(control, "deviceBackendIsAsio(backendType)"));
    const auto controlHeader = readSource("app/src/DeviceControl.h");
    CHECK(contains(controlHeader, "void setBackendType("));

    // Every strip that shows a device must also set its backend.
    for (const char* path : {"app/src/ChannelStrip.cpp", "app/src/MixerComponent.cpp"}) {
        const auto cpp = readSource(path);
        CHECK(contains(cpp, "setBackendType(deviceState.deviceType)"));
        CHECK(contains(cpp, "setDeviceName(deviceState.deviceName)"));
    }

    // The engine exposes it and the Settings clock line prints it.
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "getActiveDeviceType()"));
    CHECK(contains(engine, "deviceBackendTag(o->outputDeviceType)"));
    const auto budget = readSource("app/src/LatencyBudgetView.h");
    CHECK(contains(budget, "deviceBackendTag(report_.clockDeviceType)"));
}

TEST_CASE("the clock output is marked with a blue strip dot", "[latency][ui]") {
    const auto controlHeader = readSource("app/src/DeviceControl.h");
    CHECK(contains(controlHeader, "void setClock("));

    // The strip dot turns blue only for the output that owns the clock.
    const auto control = readSource("app/src/DeviceControl.cpp");
    CHECK(contains(control, "isClock) dot = theme::blue()"));

    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "bool AudioEngine::isClockOutput"));

    // Every output strip refresh re-reads the role, and a device choice
    // refreshes the other strips so the dot moves with the clock.
    const auto mixer = readSource("app/src/MixerComponent.cpp");
    CHECK(contains(mixer, "deviceControl.setClock(audioEngine.isClockOutput(output.id))"));
    CHECK(contains(mixer, "s->onDeviceChanged = [this] {"));
}

TEST_CASE("Force ASIO picks the interface and reports what it did", "[latency][asio]") {
    const auto engine = readAudioEngineSource();
    const auto force = functionBody(engine, "juce::String AudioEngine::forceAsio");
    // It must never guess: no ASIO driver, no clock, or no convincing name all
    // end in an explanation instead of a random device switch.
    CHECK(contains(force, "if (asio.isEmpty())"));
    CHECK(contains(force, "if (clockId == 0)"));
    CHECK(contains(force, "if (match.empty())"));
    CHECK(contains(force, "bestAsioDeviceMatch"));
    // Arming duplex must not start an async device job: setOutputDevice refuses
    // to run while one is in flight, which left the clock on WASAPI.
    CHECK(contains(force, "applySettingsValues(settings)"));
    CHECK_FALSE(contains(force, "applyDeviceSettings(settings)"));
    // The capture strips follow the clock, or duplex never engages. The
    // previous assignments are kept because setOutputDevice only rolls back
    // what it retargets itself, and these strips are already on the new name.
    CHECK(contains(force, "retargetInputsToClockDevice(target, &previous)"));
    const auto retarget = force.find("retargetInputsToClockDevice(target, &previous)");
    const auto moveClock = force.find("setOutputDevice(clockId, target)");
    REQUIRE(retarget != std::string::npos);
    REQUIRE(moveClock != std::string::npos);
    CHECK(retarget < moveClock);
    CHECK(contains(force, "ASIO refused: "));
    // A refused clock restores the captures moved above.
    CHECK(contains(force, "if (!previous.empty())"));
    CHECK(contains(force, "c->duplexInput = false"));

    // The same adoption must happen when the clock is picked in the device
    // menu, not only from the button.
    const auto setOutput = functionBody(engine, "juce::String AudioEngine::setOutputDevice(");
    CHECK(contains(setOutput, "if (isClock && fullDuplexInput_.load(std::memory_order_relaxed))"));
    CHECK(contains(setOutput, "retargetInputsToClockDevice(deviceName, &previous)"));
    // A refused clock must put the captures back, or those strips stay flagged
    // duplex with nothing feeding them.
    CHECK(contains(setOutput, "if (!error.isEmpty() && retargeted > 0)"));
    CHECK(contains(setOutput, "c->duplexInput = false"));
    CHECK(contains(setOutput, "prepareInputs()"));
    const auto adopt = functionBody(engine, "int AudioEngine::retargetInputsToClockDevice");
    CHECK(contains(adopt, "inputsToRetargetForClock("));
    CHECK(contains(adopt, "c->duplexInput = true"));
    CHECK(contains(adopt, "c->input.reset()"));

    const auto enumeration = readSource("app/src/DeviceStream.cpp");
    CHECK(contains(enumeration, "juce::StringArray asioDevices()"));
    CHECK(contains(enumeration, "createAudioIODeviceType_ASIO"));

    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "audioEngine.forceAsio()"));
    CHECK(contains(settings, "forceAsioButton.setEnabled"));
    CHECK(contains(settings, "No ASIO driver installed"));
}

TEST_CASE("an Auto input buffer follows the clock instead of the driver's mood",
          "[latency][input]") {
    const auto engine = readAudioEngineSource();
    const auto open = functionBody(engine, "juce::String AudioEngine::setChannelInputDeviceImpl");
    // Auto must resolve to the render block, and a device that refuses that
    // size must fall back to its own default rather than leaving the strip
    // silent.
    CHECK(contains(open, "pluginrack::inputBufferRequest(requestedInputBufferSize_.load(), renderBlockFrames)"));
    CHECK(contains(open, "err, bufferRequest,"));
    CHECK(contains(open, "autoBuffer && bufferRequest > 0"));
    CHECK(contains(open, "err, 0,"));

    const auto policy = readSource("core/include/pluginrack/InputBufferPolicy.h");
    CHECK(contains(policy, "requestedBufferSize > 0 ? requestedBufferSize"));
}

TEST_CASE("an Auto output buffer settles on the device minimum and keeps it",
          "[latency][output]") {
    const auto device = readSource("app/src/DeviceStream.cpp");
    const auto open = functionBody(device, "juce::String openWithPreferredType");
    // Auto must not leave the driver free to change the period between launches.
    CHECK(contains(open, "cachedBufferFor(selectedDeviceName)"));
    CHECK(contains(open, "pluginrack::smallestSupportedBufferSize(available, current, 0)"));
    CHECK(contains(open, "manager.setAudioDeviceSetup(liveSetup, true)"));
    CHECK(contains(open, "rememberBufferFor(selectedDeviceName"));
    // A refused size keeps the opened stream rather than failing the strip.
    CHECK(contains(open, "if (setupError.isEmpty())"));

    const auto policy = readSource("core/include/pluginrack/OutputBufferPolicy.h");
    CHECK(contains(policy, "if (requestedBufferSize > 0) return requestedBufferSize"));
    CHECK(contains(policy, "smallest == 0 || size < smallest"));
}

TEST_CASE("device teardown and reopen happen on the message thread",
          "[devices][threading]") {
    // A WASAPI device reopens itself from the message thread when the endpoint
    // format changes. Deleting it from a device worker at the same time is
    // what crashed the app, so every close and reopen is marshalled.
    const auto device = readSource("app/src/DeviceStream.cpp");
    const auto header = readSource("app/src/DeviceStream.h");
    CHECK(contains(header, "void runOnMessageThreadAndWait"));
    CHECK(contains(header, "void setMessageThreadJoining"));

    const auto captureClose = functionBody(device, "void InputCapture::close()");
    CHECK(contains(captureClose, "DeviceThreading::runOnMessageThreadAndWait"));
    CHECK(contains(captureClose, "manager.closeAudioDevice()"));

    const auto playbackClose = functionBody(device, "void OutputPlayback::close()");
    CHECK(contains(playbackClose, "DeviceThreading::runOnMessageThreadAndWait"));
    CHECK(contains(playbackClose, "manager.closeAudioDevice()"));

    const auto open = functionBody(device, "juce::String openWithPreferredType");
    CHECK(countOccurrences(open, "DeviceThreading::runOnMessageThreadAndWait") == 3);
    CHECK(contains(open, "setupError = manager.setAudioDeviceSetup(liveSetup, true)"));
    CHECK(contains(open, "if (setupError.isEmpty())"));
    CHECK(countOccurrences(device, "DeviceThreading::runOnMessageThreadAndWait(") == 7);
    // 3 in openWithPreferredType, 1 each in the two close()s, and 1 each in
    // the two in-place applyBufferSize() restarts (P6).

    // Quitting must not block the message thread on a worker that is waiting
    // for that same thread to run its close.
    const auto engine = readAudioEngineSource();
    const auto stop = functionBody(engine, "void AudioEngine::stopDeviceOpenThread()");
    CHECK(contains(stop, "DeviceThreading::setMessageThreadJoining(true)"));
    CHECK(contains(stop, "DeviceThreading::setMessageThreadJoining(false)"));
}

TEST_CASE("the budget says when capture and playback are different devices",
          "[latency][duplex]") {
    const auto engine = readAudioEngineSource();
    const auto report = functionBody(engine, "AudioEngine::LatencyReport AudioEngine::getLatencyReport");
    CHECK(contains(report, "report.separateClocks"));
    CHECK(contains(report, "!inputChannel->duplexInput.get()"));
    const auto header = readSource("app/src/AudioEngine.h");
    CHECK(contains(header, "bool separateClocks"));

    // ...and the panel explains what the read delay is for.
    const auto view = readSource("app/src/LatencyBudgetView.h");
    CHECK(contains(view, "report_.separateClocks"));
    CHECK(contains(view, "bridges two clocks"));

    // The button can move the clock onto the input's driver, which is the only
    // way to drop that delay.
    const auto force = functionBody(engine, "juce::String AudioEngine::forceAsio");
    CHECK(contains(force, "asioClockFromInputs(inputNames, names)"));
    CHECK(contains(force, "Clock moved onto "));
    CHECK(contains(force, "different devices"));
}

TEST_CASE("input menus are sized by the device, not a fixed 16", "[app][ui]") {
    for (const char* path : {"app/src/RackView.cpp", "app/src/ChannelStrip.cpp"}) {
        const auto cpp = readSource(path);
        CHECK_FALSE(contains(cpp, "juce::jlimit(1, 16"));
        CHECK_FALSE(contains(cpp, "for (int i = 1; i <= 16; ++i)"));
        CHECK(contains(cpp, "rebuildInputCombos"));
        CHECK(contains(cpp, "deviceState.availableInputs"));
    }
}

TEST_CASE("latency report splits every stage and reports the unexplained part",
          "[latency][ui]") {
    const auto cpp = readAudioEngineSource();
    const auto report = functionBody(cpp, "AudioEngine::LatencyReport AudioEngine::getLatencyReport");
    // The capture and playback totals each fold a queue into the driver figure;
    // the budget has to show them apart or the user cannot tell which stage to
    // shrink.
    CHECK(contains(report, "inputReadDelaySamples = inputChannel->input->getReadDelaySamples()"));
    CHECK(contains(report, "report.inputFifoDelayMs ="));
    CHECK(contains(report, "report.inputDeviceLatencyMs ="));
    CHECK(contains(report, "report.outputBufferMs ="));
    CHECK(contains(report, "report.outputDeviceLatencyMs ="));
    CHECK(contains(report, "clockTargetFillFrames = output->output->getTargetFillFrames()"));
    CHECK(contains(report, "report.unexpectedMs = report.measuredValid"));

    const auto header = readSource("app/src/AudioEngine.h");
    for (const char* field : {"inputDeviceLatencyMs", "inputFifoDelayMs", "outputDeviceLatencyMs",
                              "outputBufferMs", "unexpectedMs", "inputReadDelayFrames",
                              "clockFillFrames", "clockTargetFillFrames"}) {
        CHECK(contains(header, field));
    }

    // Settings must render the per-stage view, not only the single estimate.
    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "budgetView.setReport(report)"));
    CHECK(contains(settings, "LatencyBudgetView::preferredHeight()"));
    const auto view = readSource("app/src/LatencyBudgetView.h");
    CHECK(contains(view, "Predicted"));
    CHECK(contains(view, "Unexplained"));
    CHECK(contains(view, "report_.unexpectedMs"));
}

TEST_CASE("a duplex open names the endpoint for output as well as input", "[latency][duplex]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto open = functionBody(source, "juce::String openWithPreferredType");
    // The duplex branch flips wantInput to true, so an open that names only the
    // input endpoint silently leaves the ASIO device without output channels
    // (M-Audio Duo: clock streams but nothing is audible).
    CHECK(contains(open, "setup.outputDeviceName = selectedDeviceName"));
    CHECK(contains(open, "typeSetup.setAttribute(\"audioOutputDeviceName\", selectedDeviceName)"));
}

TEST_CASE("a driver negotiated buffer is accepted when it is supported", "[latency][duplex]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto open = functionBody(source, "juce::String openWithPreferredType");
    // The M-Audio Duo reports its preferred block (480) even when asked for 32.
    // Requiring an exact match errored Apply; Force ASIO sidestepped it. Keep
    // the device when the driver negotiated a supported size instead.
    CHECK(contains(open, "getAvailableBufferSizes()"));
    CHECK(contains(open, "The device does not support"));
    // The old strict check `device->getCurrentBufferSizeSamples() != requestedBufferSize`
    // must be gone for duplex; the new check supports negotiated sizes.
    CHECK_FALSE(contains(open,
                         "device->getCurrentBufferSizeSamples() != requestedBufferSize) {"));
}

TEST_CASE("clock loss promotes or falls back instead of ending the session",
          "[clock][failover]") {
    const auto engine = readAudioEngineSource();
    // The policy is the tested core helper; the engine only applies it.
    CHECK(contains(engine, "pluginrack::chooseClockFailover"));
    CHECK(contains(engine, "AudioEngine::handleClockLoss"));
    CHECK(contains(engine, "AudioEngine::startInternalClock"));
    CHECK(contains(engine, "Clock promoted to"));
    // A promoted output with a different driver buffer must re-prepare the
    // engine, or render() rejects every callback as oversized.
    const auto loss = functionBody(engine, "void AudioEngine::handleClockLoss");
    CHECK(contains(loss, "prepareToPlayImpl(promotedBuffer, true)"));
    CHECK(contains(loss, "duplexActive_.store(false"));

    const auto refresh = functionBody(engine, "bool AudioEngine::refreshDeviceAvailability");
    CHECK(contains(refresh, "clockLost"));
    CHECK(contains(refresh, "handleClockLoss()"));
    CHECK(contains(refresh, "clockFailoverActive_"));

    // A clock can vanish without a name to look up ("System Default") or with
    // an error already on the strip, so the driver's own stopped callback and
    // the callback heartbeat are the reliable signals.
    const auto health = functionBody(engine, "bool AudioEngine::checkClockHealth");
    CHECK(contains(health, "isCallbackStalled"));
    CHECK(contains(health, "isDeviceStopped"));
    CHECK(contains(health, "handleClockLoss()"));
    CHECK(contains(readSource("app/src/MainComponent.cpp"), "checkClockHealth()"));
    const auto stream = readSource("app/src/DeviceStream.cpp");
    CHECK(contains(stream, "lastCallbackMs.store"));
    CHECK(contains(stream, "deviceStopped_.store"));

    // A successful open gives the clock back and stops the fallback timer.
    const auto open = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    CHECK(contains(open, "clockFailoverActive_ = false"));
    CHECK(contains(open, "stopInternalClock()"));

    // A recovered first output reclaims the clock from a promoted output or
    // the internal timer, at the same rate only.
    const auto reclaim = functionBody(engine, "bool AudioEngine::maybeReclaimClock");
    CHECK(contains(reclaim, "isOpeningDevices()"));
    CHECK(contains(reclaim, "getAvailableOutputDevices()"));
    CHECK(contains(reclaim, "pluginrack::canReclaimClock"));
    CHECK(contains(reclaim, "reloadDevicesAsync"));
    CHECK(contains(reclaim, "setRenderActive(false)"));
    CHECK(contains(reclaim, "setRenderActive(true)"));
    CHECK(contains(reclaim, "publishRenderOutputsLocked()"));
    CHECK(contains(reclaim, "stopInternalClock()"));
    CHECK(contains(reclaim, "isSilentDeviceName(output->outputDeviceName)"));
    // The preferred clock is pinned by the last reload, so a cosmetic reorder
    // does not hand it over; first non-silent is only the fallback.
    CHECK(contains(reclaim, "output->id == preferredClockOutputId"));
    CHECK(contains(reclaim, "preferredClockOutputId = preferred->id"));
    CHECK_FALSE(contains(reclaim, "output->id < preferred->id"));
    CHECK(contains(reclaim, "prepareToPlayImpl(reclaimedBuffer, true)"));
    CHECK(contains(reclaim, "reclaimGate_.shouldAttempt"));
    CHECK(contains(reclaim, "getCallbackCount()"));
    CHECK_FALSE(contains(reclaim, "setRenderHook"));  // immutable, set at open()
    CHECK(contains(reclaim, "device.quiet = true"));
    CHECK(contains(reclaim, "Clock reclaimed by"));
    CHECK(contains(readSource("app/src/MainComponent.cpp"), "maybeReclaimClock()"));
    // The hook is installed once, before open() starts the callback, and the
    // role moves only through the renderActive atomic.
    const auto openBody = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    CHECK(contains(openBody, "newPlayback->setRenderHook"));
    CHECK(contains(openBody, "newPlayback->setRenderActive(false)"));
    // A background retry must not pop the device-error dialog on every try.
    const auto reload = functionBody(engine, "void AudioEngine::reloadDevicesAsync");
    CHECK(contains(reload, "!device.quiet"));
}

TEST_CASE("stream health drives the bounded auto-reload path", "[latency][health]") {
    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "audioEngine.getChannelHealth(device.stripId)"));
    CHECK(contains(settings, "audioEngine.getOutputHealth(device.stripId)"));
    CHECK(contains(settings, "health != pluginrack::StreamHealth::Green"));
    // The existing backoff is reused: three rounds, five seconds apart.
    CHECK(contains(settings, "kMaxAutoReloadRounds"));
    CHECK(contains(settings, "kAutoReloadCooldownMs"));

    const auto device = readSource("app/src/DeviceStream.cpp");
    CHECK(contains(device, "health_.onBlock"));
    const auto header = readSource("app/src/DeviceStream.h");
    CHECK(contains(header, "pluginrack::StreamHealthTracker health_"));
    CHECK(contains(header, "healthState()"));
}

TEST_CASE("device capabilities are cached after a successful open", "[device][cache]") {
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "device-cache.json"));
    CHECK(contains(engine, "deviceCache_.loadFromFile"));
    CHECK(contains(engine, "deviceCache_.saveToFile"));
    CHECK(contains(engine, "recordDeviceCapabilities"));
    CHECK(contains(engine, "lastGoodUnixMs"));
    // The cache is advisory: the opener records only after a real open.
    CHECK(contains(engine, "if (openErr.isEmpty())"));
}

TEST_CASE("every device open logs its endpoint and probe time", "[device][cache]") {
    const auto engine = readAudioEngineSource();
    for (const char* signature : {"juce::String AudioEngine::setChannelInputDeviceImpl",
                                  "juce::String AudioEngine::setOutputDeviceImpl"}) {
        const auto body = functionBody(engine, signature);
        CHECK(contains(body, "device: open endpoint="));
        CHECK(contains(body, "probe_ms="));
        CHECK(contains(body, "cached="));
        CHECK(contains(body, "cachedCap"));
    }
}

TEST_CASE("the clock retry ladder is one short retry", "[device][latency]") {
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "constexpr int kClockOpenAttempts = 2;"));
    CHECK(contains(engine, "constexpr int kClockRetryDelayMs = 150;"));
}

TEST_CASE("WASAPI opens inputs in parallel while an ASIO clock stays serialized",
          "[latency][devices]") {
    const auto engine = readAudioEngineSource();
    const auto pass = functionBody(engine, "juce::String AudioEngine::openAllDevicesPass");
    // The gate: any ASIO output, a default that may resolve to ASIO, or an
    // input capturing from the clock endpoint still joins the outputs before
    // any input opens.
    CHECK(contains(pass, "bool serializeForClock = false;"));
    CHECK(contains(pass, "const bool anyAsioOutput = std::any_of("));
    CHECK(contains(pass, "asioNames.contains(request.name)"));
    CHECK(contains(pass, "const bool defaultMayBeAsio ="));
    CHECK(contains(pass, "isSystemDefaultName(clockName)"));
    CHECK(contains(pass, "serializeForClock = anyAsioOutput || defaultMayBeAsio || inputSharesClock"));
    // The parallel launch is inside the gate and before the clock join.
    const auto parallelGate = pass.find("if (!serializeForClock) {");
    const auto parallelLaunch = pass.find("launchInputs(openRate, forceInputs, inputProbes)");
    const auto clockJoin = pass.find("settleProbes(outputProbes, outputResults, summary)");
    REQUIRE(parallelGate != std::string::npos);
    REQUIRE(parallelLaunch != std::string::npos);
    REQUIRE(clockJoin != std::string::npos);
    CHECK(parallelGate < parallelLaunch);
    CHECK(parallelLaunch < clockJoin);
    // Two call sites: the parallel branch and the serialized branch.
    CHECK(countOccurrences(pass, "launchInputs(openRate, forceInputs, inputProbes)") == 2);
    const auto serialGate = pass.find("if (serializeForClock && !shouldExit()) {");
    const auto serialLaunch = pass.find("launchInputs(openRate, forceInputs, inputProbes)",
                                        parallelLaunch + 1);
    REQUIRE(serialGate != std::string::npos);
    REQUIRE(serialLaunch != std::string::npos);
    CHECK(serialGate < serialLaunch);
}

TEST_CASE("the cached mode is bypassed only for an explicit device apply",
          "[device][cache]") {
    const auto engine = readAudioEngineSource();
    const auto apply = functionBody(engine, "void AudioEngine::applyDeviceSettings");
    CHECK(contains(apply, "modeCacheBypass_.store(true"));
    const auto reload = functionBody(engine, "void AudioEngine::reloadDevicesAsync");
    CHECK(contains(reload, "modeCacheBypass_.store(true"));
    CHECK(contains(reload, "modeCacheBypass_.store(false"));
    const auto pass = functionBody(engine, "void AudioEngine::openStripsDevicesNow");
    CHECK(contains(pass, "modeCacheBypass_.store(false"));
}

TEST_CASE("ASIO enumeration is serialized and never erases a known list",
          "[device][latency]") {
    const auto source = readSource("app/src/DeviceStream.cpp");
    const auto body = functionBody(source, "juce::StringArray asioDevices");
    const auto lock = body.find("const juce::ScopedLock sl(lock);");
    const auto scan = body.find("scanForDevices");
    REQUIRE(lock != std::string::npos);
    REQUIRE(scan != std::string::npos);
    // The lock must cover the scan: two ASIOInit calls can overlap and fail,
    // and an empty list would un-serialize an ASIO clock in the opener.
    CHECK(lock < scan);
    CHECK(contains(body, "if (names.isEmpty() && !cached.isEmpty())"));
}

TEST_CASE("a cached shared mode skips the exclusive probe", "[device][cache]") {
    const auto engine = readAudioEngineSource();
    const auto output = functionBody(engine, "juce::String AudioEngine::setOutputDeviceImpl");
    CHECK(contains(output, "cachedSharedMode"));
    CHECK(contains(output, "preferExclusive = false;"));
    // Only an output-side record may suppress the output's exclusive probe.
    CHECK(contains(output, "cachedCap->outputChannels > 0"));

    // The cache records the mode the opener actually selected, not the
    // direction: "input"/"output" made the field useless to the opener.
    const auto record = functionBody(engine, "void AudioEngine::recordDeviceCapabilities");
    CHECK(contains(record, "capabilities.mode ="));
    CHECK(contains(record, "mode.toStdString()"));
    CHECK_FALSE(contains(record, "\"input\" : \"output\""));

    const auto mode = functionBody(engine, "juce::String deviceModeName");
    CHECK(contains(mode, "pluginrack::deviceModeId("));
    CHECK(contains(mode, "pluginrack::deviceBackendOf("));
}

TEST_CASE("scene v6 hardening switches are opt-in and persisted",
          "[scene][settings]") {
    const auto codec = readSource("core/src/SceneCodec.cpp");
    CHECK(contains(codec, "\"slicedRender\""));
    CHECK(contains(codec, "\"nonFiniteScrub\""));
    CHECK(contains(codec, "\"healthReload\""));
    CHECK(contains(codec, "if (schemaVersion < 6)"));

    const auto header = readSource("core/include/pluginrack/Scene.h");
    CHECK(contains(header, "bool slicedRender = false"));
    CHECK(contains(header, "double healthPinnedToEdgeMs = 5000.0"));

    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "slicedRender_.load(std::memory_order_relaxed)"));
    CHECK(contains(engine, "nonFiniteScrub_.load(std::memory_order_relaxed)"));
    const auto save = functionBody(engine, "pluginrack::Scene AudioEngine::makeScene");
    CHECK(contains(save, "scene.audio = getDeviceSettings();"));
    const auto restore =
        functionBody(engine, "juce::String AudioEngine::prepareSceneRestore");
    CHECK(contains(restore, "applySettingsValues(*scene.audio);"));

    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "slicedRenderToggle"));
    CHECK(contains(settings, "scrubToggle"));
    CHECK(contains(settings, "healthReloadToggle"));
    CHECK(contains(settings, "healthSensitivityCombo"));
    CHECK(contains(settings, "getHealthReloadDevices()"));
}

TEST_CASE("the wasapi probe cap reaches the juce backend", "[device][probe]") {
    const auto engine = readAudioEngineSource();
    const auto scene = readSource("core/include/pluginrack/Scene.h");
    CHECK(contains(scene, "bool wasapiProbeCapEnabled = false"));
    CHECK(contains(scene, "int wasapiProbeCapChannels = 8"));
    const auto header = readSource("app/src/AudioEngine.h");
    CHECK(contains(header, "wasapiProbeCapEnabled_"));
    CHECK(contains(header, "wasapiProbeCapChannels_"));

    const auto env = functionBody(engine, "void setWasapiProbeCapEnvironment");
    CHECK(contains(env, "PLUGINRACK_WASAPI_MAX_PROBE_CHANNELS"));
    CHECK(contains(env, "pluginrack::wasapiProbeCapValue("));
    CHECK(contains(env, "_putenv_s("));

    const auto constructor = functionBody(engine, "AudioEngine::AudioEngine");
    CHECK(contains(constructor, "setWasapiProbeCapEnvironment("));

    const auto apply = functionBody(engine, "void AudioEngine::applySettingsValues");
    CHECK(contains(apply, "wasapiProbeCapEnabled_.store("));
    CHECK(contains(apply, "wasapiProbeCapChannels_.store("));
    CHECK(contains(apply, "setWasapiProbeCapEnvironment("));

    const auto get = functionBody(engine, "AudioEngine::DeviceSettings AudioEngine::getDeviceSettings");
    CHECK(contains(get, "wasapiProbeCapEnabled_.load()"));
    CHECK(contains(get, "wasapiProbeCapChannels_.load()"));

    const auto save = functionBody(engine, "pluginrack::Scene AudioEngine::makeScene");
    CHECK(contains(save, "scene.audio = getDeviceSettings();"));
}
TEST_CASE("settings exposes the wasapi probe cap", "[device][probe][ui]") {
    const auto header = readSource("app/src/SettingsView.h");
    CHECK(contains(header, "probeCapToggle"));
    CHECK(contains(header, "probeCapChannels"));
    CHECK(contains(header, "Cap WASAPI channel probe"));

    const auto settings = readSource("app/src/SettingsView.cpp");
    CHECK(contains(settings, "about a third"));
    CHECK(contains(settings, "Windows default"));
    CHECK(contains(settings, "probeCapChannels.setRange(2.0, 64.0, 1.0)"));
    CHECK(contains(settings, "staged_.wasapiProbeCapEnabled"));
    CHECK(contains(settings, "staged_.wasapiProbeCapChannels"));
    CHECK(contains(settings, "probeCapToggle.setEnabled(!busy)"));
    CHECK(contains(settings, "probeCapChannels.setEnabled(!busy"));
    CHECK(contains(settings, "dirty_ = !(staged_ == applied);"));
}
TEST_CASE("the juce probe cap patch is shipped and applied", "[device][probe][build]") {
    const auto patch = readSource("tools/juce-patches/0001-wasapi-probe-cap.patch");
    CHECK(contains(patch, "PLUGINRACK_WASAPI_MAX_PROBE_CHANNELS"));
    CHECK(contains(patch, "highestChannelToQuery"));
    CHECK(contains(patch, "queryMaxNumChannels"));

    const auto cmake = readSource("CMakeLists.txt");
    CHECK(contains(cmake, "apply-wasapi-probe-cap.cmake"));
    CHECK(contains(cmake, "PLUGINRACK_PATCH_JUCE_WASAPI_PROBE"));

    const auto script = readSource("tools/juce-patches/apply-wasapi-probe-cap.cmake");
    CHECK(contains(script, "apply --check --reverse"));
    CHECK(contains(script, "does not apply"));

    const auto build = readSource("tools/build-and-copy.ps1");
    CHECK(contains(build, "apply-wasapi-probe-cap.cmake"));
}
TEST_CASE("scene swaps release plugin editors before their processors", "[app][ui][crash]") {
    const auto rack = readSource("app/src/RackView.cpp");
    const auto release = functionBody(rack, "void RackView::releaseEditorsNow");
    CHECK(contains(release, "destroyDockEditor"));
    CHECK_FALSE(contains(release, "destroyEditorWhenIdle"));

    const auto mainHeader = readSource("app/src/MainComponent.h");
    const auto router = functionBody(mainHeader, "void releaseDockedEditor()");
    CHECK(contains(router, "releaseEditorsNow"));

    const auto apply = functionBody(readSource("app/src/MainComponent.cpp"),
                                    "juce::String MainComponent::applySceneAsync");
    const auto releaseIdx = apply.find("releaseDockedEditor()");
    const auto restoreIdx = apply.find("beginSceneRestore(");
    REQUIRE(releaseIdx != std::string::npos);
    REQUIRE(restoreIdx != std::string::npos);
    CHECK(releaseIdx < restoreIdx);
}
TEST_CASE("a reload detaches the child host before it reaps it", "[app][ipc][audio]") {
    const auto cpp = readAudioEngineSource();
    const auto reload = functionBody(cpp, "bool AudioEngine::reloadInsert");

    // render() holds stateLock across processBlock - the submitBlock/fetchBlock
    // pair - so detaching the child while holding it proves the audio thread is
    // out of that host. Reaping there instead would close the events and unmap
    // the views the block renders through.
    const auto lockIdx = reload.find("const juce::ScopedLock lock(stateLock);");
    const auto detachIdx = reload.find("detachChildHost()");
    const auto reapIdx = reload.find("oldHost->killAndReap();");
    REQUIRE(lockIdx != std::string::npos);
    REQUIRE(detachIdx != std::string::npos);
    REQUIRE(reapIdx != std::string::npos);
    CHECK(lockIdx < detachIdx);
    CHECK(detachIdx < reapIdx);
    // The detach must be the exchange, not a call that kills in place.
    CHECK_FALSE(contains(reload, "pluginHost.stopChildHost();"));

    const auto header = readSource("app/src/PluginHost.h");
    CHECK(contains(header, "std::shared_ptr<PluginProcessHost> detachChildHost();"));
    const auto host = functionBody(readSource("app/src/PluginHost.cpp"),
                                   "std::shared_ptr<PluginProcessHost> PluginHost::detachChildHost");
    CHECK(contains(host, "childHost_.exchange(nullptr"));
}

TEST_CASE("a child slot receives editor parameter edits from the message thread", "[app][ipc][audio]") {
    const auto hostCpp = readSource("app/src/PluginHost.cpp");
    const auto hostHeader = readSource("app/src/PluginHost.h");

    // The listener can run on the plugin's audio thread and the parameter ring
    // is single-producer, so it may only record the edit. Draining it into the
    // ring belongs to the message-thread timer.
    const auto changed = functionBody(hostCpp, "void PluginHost::parameterValueChanged");
    CHECK(contains(changed, "paramMirror_.markDirty(parameterIndex, newValue);"));
    CHECK_FALSE(contains(changed, "setParameter("));
    CHECK_FALSE(contains(changed, "setChildParameter("));

    const auto timer = functionBody(hostCpp, "void PluginHost::timerCallback()");
    CHECK(contains(timer, "pushPendingChildParameters();"));
    CHECK(contains(timer, "paramGapCount()"));
    CHECK(contains(timer, "scheduleParamResync();"));

    const auto push = functionBody(hostCpp, "void PluginHost::pushPendingChildParameters()");
    CHECK(contains(push, "paramMirror_.drain("));
    CHECK(contains(push, "setChildParameter(index, value)"));

    // Publishing a child arms forwarding, and the state push that runs first
    // already contains every edit made so far. Both adoption paths share the
    // publication half, so the pin reads it there.
    const auto publish = functionBody(hostCpp, "void PluginHost::publishPreparedChildHost");
    const auto publishIdx = publish.find("childHost_.store(");
    const auto armIdx = publish.find("startChildParamForwarding();");
    REQUIRE(publishIdx != std::string::npos);
    REQUIRE(armIdx != std::string::npos);
    CHECK(publishIdx < armIdx);
    const auto adopt = functionBody(hostCpp, "bool PluginHost::adoptChildHost");
    CHECK(contains(adopt, "publishPreparedChildHost("));
    const auto preparedAdopt = functionBody(hostCpp, "bool PluginHost::adoptPreparedChildHost");
    CHECK(contains(preparedAdopt, "publishPreparedChildHost("));

    // Arming happens on the worker that finished the handshake; a JUCE timer
    // must be started on the message thread.
    const auto start = functionBody(hostCpp, "void PluginHost::startChildParamForwarding()");
    CHECK(contains(start, "juce::MessageManager::callAsync"));
    CHECK(contains(start, "paramMirror_.setArmed(true);"));

    // Teardown paths stop feeding the ring.
    CHECK(contains(functionBody(hostCpp, "void PluginHost::stopChildHost"),
                   "stopChildParamForwarding();"));
    CHECK(contains(functionBody(hostCpp, "std::shared_ptr<PluginProcessHost> PluginHost::detachChildHost"),
                   "stopChildParamForwarding();"));

    // A gap the child counted is polled, not only noticed on the next push.
    CHECK(contains(readSource("app/src/PluginProcessHost.h"), "std::uint64_t paramGapCount() const;"));
    CHECK(contains(readSource("app/src/PluginProcessHost.cpp"), "paramGapCount.load("));

    const auto mirror = readSource("app/src/PluginParamMirror.h");
    CHECK(contains(mirror, "void markDirty(int index, float value) noexcept"));
    CHECK(contains(mirror, "std::size_t drain(Sink&& sink)"));
    CHECK(contains(hostHeader, "#include \"PluginParamMirror.h\""));
}

TEST_CASE("a short miss run does not bury a child slot as crashed", "[app][ipc][audio]") {
    const auto hostCpp = readSource("app/src/PluginHost.cpp");
    const auto hostHeader = readSource("app/src/PluginHost.h");

    // Three consecutive missed blocks is 10-30 ms of wall time. One scheduling
    // hiccup (a page fault, an autosave, a plugin state push) used to latch
    // every child insert as "Plugin crashed (0x103)" for the rest of the
    // session - 0x103 is STILL_ACTIVE, i.e. the process was alive and only the
    // fetch missed its deadline. The latch needs a run that spans a second.
    CHECK(contains(hostHeader, "static constexpr int kChildMissLatchMs = 1000;"));
    CHECK(contains(hostHeader, "std::atomic<int> childMissRunMs_{0};"));
    CHECK(contains(hostHeader, "std::atomic<int> childRetryCountdown_{0};"));

    const auto miss = functionBody(hostCpp, "void PluginHost::noteChildMiss()");
    CHECK(contains(miss, "childMissRunMs_.fetch_add(blockMs"));
    CHECK(contains(miss, "if (runMs >= kChildMissLatchMs)"));
    CHECK(contains(miss, "childRetryCountdown_.store("));

    // A latched slot keeps rendering dry, but probes again about once a second,
    // and a healthy block clears the latch so the insert heals on its own.
    const auto block = functionBody(
        hostCpp, "void PluginHost::processBlock(juce::AudioBuffer<float>& buffer, bool bypassed,");
    CHECK(contains(block, "const auto countdown = childRetryCountdown_.load("));
    CHECK(contains(block, "childMissRunMs_.store(0, std::memory_order_relaxed);"));
    CHECK(contains(block, "childFailed_.store(false, std::memory_order_release);"));

    // Recovery keeps parameter forwarding alive: the timer only stops for a
    // child that is gone, not for a slot that is merely latched.
    const auto timer = functionBody(hostCpp, "void PluginHost::timerCallback()");
    CHECK(contains(timer, "if (childFailed_.load(std::memory_order_acquire)) {"));
}

TEST_CASE("a crash offers the newest autosave once on the next launch", "[app][session]") {
    const auto shutdown = functionBody(readSource("app/src/Main.cpp"),
                                       "void shutdown() override");
    // The marker is written after the exit autosave and immediately before
    // the process ends: a crash or kill skips it by definition. The last
    // occurrence is the real exit; earlier ones are the crash handler.
    const auto saveIdx = shutdown.find("saveSceneOnExit()");
    const auto markerIdx = shutdown.find("writeCleanExitMarker()");
    const auto exitIdx = shutdown.rfind("TerminateProcess");
    REQUIRE(saveIdx != std::string::npos);
    REQUIRE(markerIdx != std::string::npos);
    REQUIRE(exitIdx != std::string::npos);
    CHECK(saveIdx < markerIdx);
    CHECK(markerIdx < exitIdx);

    const auto bridgeHeader = readSource("app/src/SceneBridge.h");
    CHECK(contains(bridgeHeader, "hasUncleanAutosave"));
    CHECK(contains(bridgeHeader, "writeCleanExitMarker"));
    const auto bridge = readSource("app/src/SceneBridge.cpp");
    CHECK(contains(bridge, "clean-exit.txt"));
    CHECK(contains(bridge, "SceneBridge::hasUncleanAutosave"));

    // Startup asks non-blocking and reuses the staged restore; answering
    // either way rewrites the marker so the prompt fires once per crash.
    const auto startup = readSource("app/src/MainComponent.cpp");
    CHECK(contains(startup, "hasUncleanAutosave"));
    CHECK(contains(startup, "closed unexpectedly"));
    CHECK(contains(startup, "showOkCancelBox"));
    CHECK(contains(startup, "restoreCrashedSession"));
    CHECK(contains(startup, "applySceneAsync"));
    CHECK(contains(startup, "writeCleanExitMarker"));
}

TEST_CASE("a strip fader follows a colour change made after it was built", "[app][ui]") {
    const auto channelCpp = readSource("app/src/ChannelStrip.cpp");
    const auto mixerCpp = readSource("app/src/MixerComponent.cpp");

    // The accent bar paints from the live hue, so deriving the fader colour once
    // in the constructor left it in the old colour after a rename that changed
    // the hue - an orange strip with a blue fader. Both strips now re-derive it
    // through refreshColour(), which is a no-op until the hue actually moves.
    const auto channelColour = functionBody(channelCpp, "void ChannelStrip::refreshColour()");
    CHECK(contains(channelColour, "if (channel.colourHue == appliedHue) return;"));
    CHECK(contains(channelColour, "theme::stripColour(appliedHue)"));
    CHECK(contains(channelColour, "juce::Slider::thumbColourId, accent"));
    CHECK(contains(channelColour, "juce::Slider::trackColourId, accent"));

    const auto outputColour = functionBody(mixerCpp, "void MixerComponent::OutputStrip::refreshColour()");
    CHECK(contains(outputColour, "if (output.colourHue == appliedHue) return;"));
    CHECK(contains(outputColour, "theme::stripColour(appliedHue)"));
    CHECK(contains(outputColour, "juce::Slider::thumbColourId, accent"));

    // Every path that can change the hue re-derives: the strip's own rename
    // dialog, the board's refresh of device state, and a rack-side rename,
    // which reaches the mixer through the router's view refresh.
    CHECK(contains(channelCpp, "safe->refreshColour();"));
    CHECK(contains(mixerCpp, "safe->refreshColour();"));
    CHECK(contains(functionBody(channelCpp, "void ChannelStrip::refreshInput()"), "refreshColour();"));
    CHECK(contains(functionBody(mixerCpp, "void MixerComponent::OutputStrip::refresh()"),
                   "refreshColour();"));
    CHECK(contains(readSource("app/src/MainComponent.cpp"),
                   "mixerView.refreshStrips();"));

    // Constructors must not capture the hue directly any more.
    const auto channelCtor = functionBody(channelCpp, "ChannelStrip::ChannelStrip(");
    CHECK(contains(channelCtor, "refreshColour();"));
    CHECK_FALSE(contains(channelCtor, "setColour(juce::Slider::thumbColourId, channelAccent)"));
    const auto outputCtor = functionBody(mixerCpp, "MixerComponent::OutputStrip::OutputStrip(");
    CHECK(contains(outputCtor, "refreshColour();"));
    CHECK_FALSE(contains(outputCtor, "setColour(juce::Slider::thumbColourId, outputAccent)"));
}

TEST_CASE("a scene restore carries matching streams instead of reopening them", "[app][audio]") {
    const auto engine = readAudioEngineSource();
    const auto commit = restoreCommitBodies(engine);

    // The commit hands the old strips to the carry-over and only closes what
    // it retires: an unchanged rig keeps its devices, FIFOs and render hooks,
    // so the switch costs no 3-12 s reopen silence.
    CHECK(contains(commit, "carryOverSceneDevicesLocked(oldOutputs, oldChannels, oldPlaybacks);"));
    CHECK_FALSE(contains(commit, "clockOutputId = 0;"));
    CHECK_FALSE(contains(commit, "retiredOutputs_"));

    // The helper only matches the same device at the same open format: name,
    // layout, rate, channel count and buffer size all gate the carry, and a
    // remapped capture reopens (correctness over speed) instead of feeding
    // the wrong physical inputs.
    const auto carry = functionBody(engine, "AudioEngine::carryOverSceneDevicesLocked");
    CHECK(contains(carry, "getSampleRate() != liveRate"));
    CHECK(contains(carry, "getNumDeviceOutputChannels()"));
    CHECK(contains(carry, "getBufferSize()"));
    CHECK(contains(carry, "clockOutputId = carriedClockId"));
    CHECK(contains(carry, "setRenderActive(true)"));
    CHECK(contains(carry, "requestedBufferSize"));
    CHECK(contains(carry, "renderBlockFrames"));
    CHECK(contains(carry, "correctness over"));
    // Retired streams still take the old deferred-close path.
    CHECK(contains(carry, "oldPlaybacks.push_back(p.playback.get())"));

    // The background opener must not reopen a carried stream: it returns early
    // when the strip already runs at the wanted format, and only an explicit
    // Reload or buffer-size change forces the probe again.
    const auto opener = functionBody(engine, "AudioEngine::setOutputDeviceImpl");
    CHECK(contains(opener, "if (!forceReopen)"));
    CHECK(contains(opener, "forceReopen"));
    // The pass that follows the commit keeps a carried live clock instead of
    // re-pinning the role to the first strip and reopening a working device.
    const auto pass = functionBody(engine, "AudioEngine::openAllDevicesPass");
    CHECK(contains(pass, "carriedClockAlive"));
    CHECK(contains(pass, "clockRequestIdx"));
}

TEST_CASE("a mapping edit reopens captures on the worker, once per split", "[app][audio]") {
    const auto engine = readAudioEngineSource();
    // The three UI setters change channel state and queue the reopen: an
    // inline driver open on the message thread is what froze the window.
    for (const auto* setter : {"void AudioEngine::setChannelLayout",
                               "void AudioEngine::setChannelInputChannels",
                               "void AudioEngine::setChannelMapping"}) {
        const auto body = functionBody(engine, setter);
        CHECK(contains(body, "reopenInputsAsync();"));
        CHECK_FALSE(contains(body, "reassignChannelInputDevice("));
        CHECK_FALSE(contains(body, "setChannelInputDeviceImpl("));
    }
    // The worker pass is the one place that opens; a mapping edit that lands
    // while a job runs is replayed after it instead of being dropped.
    const auto reopen = functionBody(engine, "void AudioEngine::reopenInputsAsync");
    CHECK(contains(reopen, "prepareInputs();"));
    CHECK(contains(reopen, "inputsReopenPending_.store(true"));
    const auto now = functionBody(engine, "void AudioEngine::openStripsDevicesNow");
    CHECK(contains(now, "inputsReopenPending_.exchange(false"));

    // A mono split names the device on every new strip without opening it,
    // then queues one pass for the whole split: N strips, one device open.
    const auto strip = readSource("app/src/ChannelStrip.cpp");
    const auto split = functionBody(strip, "void ChannelStrip::splitIntoMonoChannels");
    CHECK(contains(split, "assignChannelInputDevice("));
    CHECK(contains(split, "reopenInputsAsync();"));
    CHECK_FALSE(contains(split, "setChannelInputDevice("));
    CHECK(contains(split, "chans.size() <= before"));
}

TEST_CASE("the eq slope picker writes 48 for its top item", "[app][ui]") {
    // The combo IDs are 1, 2, 3 but the engine values are 12, 24, 48: a plain
    // 12 * id wrote 36, the validator rejected it and the combo snapped back
    // to 12 on the next refresh (24 worked because 12 * 2 happens to be 24).
    const auto source = readSource("app/src/EQWindow.cpp");
    CHECK(contains(source, "slopeCombo.addItem(\"48 dB/oct\", 3)"));
    CHECK(contains(source, "id == 3 ? 48 : 12 * id"));
    CHECK(contains(source, "slopeDbPerOct == 48 ? 3"));

    // A slope the validator rejects used to poison the live scene: every
    // autosave then failed, so nothing was written. The engine setters keep
    // the values legal instead of trusting the UI.
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "snapEqBandSlopes(channel->eqBands);"));
    CHECK(contains(engine, "snapEqBandSlopes(output->eqBands);"));
}

TEST_CASE("a refused rename does not retitle the strip") {
    // The setters keep the old name when a rename is empty, duplicate or too
    // long. Titling from the request left the strip showing a name the scene
    // never had, so both strips title from the engine state.
    const auto strip = readSource("app/src/ChannelStrip.cpp");
    CHECK(contains(strip, "setTitle(safe->channel.name);"));
    const auto mixer = readSource("app/src/MixerComponent.cpp");
    CHECK(contains(mixer, "setTitle(safe->output.name);"));
}

TEST_CASE("the engine refuses strips past the scene caps") {
    // Adding more outputs than the validator accepts made every autosave fail
    // with "scene has 40 outputs, expected at most 32". Engine and validator
    // now share the caps, and the add buttons stop at them.
    const auto limits = readSource("core/include/pluginrack/SceneLimits.h");
    CHECK(contains(limits, "inline constexpr std::size_t kMaxOutputs = 32;"));
    CHECK(contains(limits, "inline constexpr std::size_t kMaxChannels = 64;"));
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "channels.size() >= pluginrack::kMaxChannels"));
    CHECK(contains(engine, "outputs.size() >= pluginrack::kMaxOutputs"));
    const auto validator = readSource("core/src/SceneValidator.cpp");
    CHECK(contains(validator, "pluginrack::kMaxOutputs"));
    CHECK(contains(validator, "pluginrack::kMaxChannels"));
}

TEST_CASE("the autosave reads its backup before legacy aliases") {
    const auto bridge = readSource("app/src/SceneBridge.cpp");
    const auto backup = bridge.find("last.json.bak");
    const auto legacy = bridge.find("autosave.json");
    CHECK(backup != std::string::npos);
    CHECK(legacy != std::string::npos);
    CHECK(backup < legacy);
    CHECK(contains(bridge, "if (loadValidatedDocument(file, existingError, true).has_value())"));
}

TEST_CASE("value recall passes the EQ bypassed polarity") {
    // makeScene stores eqEnabled, while the setter takes bypassed. Passing
    // eqEnabled directly inverted every EQ on a value-only recall.
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "setChannelEqBypassed(channel->id, !wanted->eqEnabled)"));
    CHECK(contains(engine, "setOutputEqBypassed(output->id, !wanted->eqEnabled)"));
    const auto main = readSource("app/src/MainComponent.cpp");
    CHECK(contains(main, "audioEngine.applySceneValues(target, current)"));
}

TEST_CASE("a refused rename keeps the dialog open with its reason") {
    // The dialog used to close on any OK, so an empty or duplicate name just
    // made the rename vanish. The apply callback returns the reason and the
    // dialog stays open on the same text.
    const auto dialog = readSource("app/src/StripDialog.cpp");
    CHECK(contains(dialog, "errorText = onApply ? onApply(newName, pickedHue)"));
    CHECK(contains(dialog, "if (errorText.isNotEmpty()) {"));
    CHECK(contains(dialog, "nameEditor.selectAll();"));
    const auto engine = readAudioEngineSource();
    CHECK(contains(engine, "juce::String AudioEngine::renameChannel"));
    CHECK(contains(engine, "juce::String AudioEngine::renameOutput"));
    CHECK(contains(engine, "That name is already used."));
    CHECK(contains(engine, "Enter a name."));
}

TEST_CASE("a per-strip recall swaps each rebuilt channel on its own", "[underrun]") {
    const auto engine = readAudioEngineSource();

    // The dispatcher only takes the per-strip path for a recall (audio must
    // keep running) that leaves the strip graph alone; anything else is the
    // wholesale swap's job.
    const auto dispatch = functionBody(engine, "juce::String AudioEngine::commitSceneRestore");
    CHECK(contains(dispatch, "keepClockRunning"));
    CHECK(contains(dispatch, "getStagedRecall()"));
    CHECK(contains(dispatch, "stagedRecallGraphMatches()"));
    CHECK(dispatch.find("stagedRecallGraphMatches()")
          < dispatch.find("commitSceneRestoreWholeRig()"));

    // Same ids, same order, or the guard refuses.
    const auto guard = functionBody(engine, "bool AudioEngine::stagedRecallGraphMatches");
    CHECK(contains(guard, "job.channelIds.size() != channels.size()"));
    CHECK(contains(guard, "channels[i]->id != job.channelIds[i]"));
    CHECK(contains(guard, "outputs[i]->id != job.outputIds[i]"));
    CHECK(contains(guard, "buses[i]->id != job.busIds[i]"));

    // One channel swaps at a time: pointer change, plan rebuild, publish, and
    // only then the old strip's teardown outside the lock.
    const auto perStrip =
        functionBody(engine, "juce::String AudioEngine::commitSceneRestorePerStrip");
    const auto swap = perStrip.find("previous = std::move(*slot);");
    const auto plan = perStrip.find("rebuildRenderPlan(**slot, swapRate);");
    REQUIRE(swap != std::string::npos);
    REQUIRE(plan != std::string::npos);
    const auto publish = perStrip.find("publishRenderOutputsLocked();", plan);
    REQUIRE(publish != std::string::npos);
    CHECK(swap < plan);
    CHECK(plan < publish);
    const auto teardown = perStrip.find("previous.reset();", publish);
    REQUIRE(teardown != std::string::npos);
    CHECK(publish < teardown);
    // The rebuilt strips wait in a queue, so the live rig keeps playing the old
    // chain in that slot until its turn.
    CHECK(contains(perStrip, "pendingSwaps"));
    CHECK(contains(perStrip, "if (rebuilt) pendingSwaps.push_back(std::move(rebuilt));"));
}

TEST_CASE("strips share one meter clock instead of a timer each", "[underrun]") {
    // A timer in every meter woke the message thread once per strip at 30 Hz;
    // a full rig meant thousands of firings a second for one visual refresh.
    // The view's MeterTicker owns the only clock now, and a meter must never
    // start one of its own.
    const auto meterHeader = readSource("app/src/LevelMeter.h");
    const auto meterSource = readSource("app/src/LevelMeter.cpp");
    CHECK_FALSE(contains(meterHeader, "juce::Timer"));
    CHECK_FALSE(contains(meterSource, "startTimerHz"));
    CHECK_FALSE(contains(meterSource, "timerCallback"));
    CHECK(contains(meterHeader, "MeterTicker& ticker"));
    CHECK(contains(meterSource, "ticker.add(*this)"));
    CHECK(contains(meterSource, "ticker.remove(*this)"));

    const auto ticker = readSource("app/src/MeterTicker.cpp");
    CHECK(contains(ticker, "startTimerHz(30)"));
    CHECK(contains(ticker, "isTimerRunning()"));
    // The clock stops when the last meter unregisters, so a hidden view costs
    // nothing until it is shown again.
    CHECK(contains(ticker, "if (meters.empty())"));

    // Both owners of strips pass the ticker down instead of letting a strip
    // construct a meter without one.
    const auto mixer = readSource("app/src/MixerComponent.cpp");
    CHECK(contains(mixer, "new ChannelStrip(meterTicker, *ch, audioEngine)"));
    CHECK(contains(mixer, "new OutputStrip(meterTicker, *out, audioEngine)"));
    CHECK(contains(mixer, "new OutputStrip(meterTicker, *bus, audioEngine, true)"));
}

TEST_CASE("side-chained inserts stay on the child renderer") {
    const auto engine = readSource("app/src/AudioEngine.cpp");
    const auto setSideChain = functionBody(engine, "void AudioEngine::setPluginSideChain");
    CHECK_FALSE(contains(setSideChain, "demoteToInProcess"));
    const auto setOutputSideChain =
        functionBody(engine, "void AudioEngine::setOutputPluginSideChain");
    CHECK_FALSE(contains(setOutputSideChain, "demoteToInProcess"));

    const auto scene = readSource("app/src/AudioEngineScene.cpp");
    CHECK_FALSE(contains(scene, "external side-chain is not sent to a child host"));

    CHECK_FALSE(contains(engine, "cannot receive the external key"));
    CHECK_FALSE(contains(engine, "external side-chain is not sent to a child host"));

    // reloadInsert must relaunch keyed slots from the detached child's state,
    // never from the stale in-process instance, and only reap after fetching.
    const auto reload = functionBody(engine, "bool AudioEngine::reloadInsert");
    CHECK(contains(reload, "oldHost->getState"));
    const auto getPos = reload.find("oldHost->getState");
    const auto killPos = reload.find("killAndReap", getPos);
    REQUIRE(getPos != std::string::npos);
    REQUIRE(killPos != std::string::npos);
    CHECK(getPos < killPos);
    CHECK_FALSE(contains(reload, "sideChainSource !="));
}

TEST_CASE("the child key bus is always stereo") {
    // The IPC key bus carries two channels. Activating a wider aux bus would
    // make the plugin read inputs the child never sends.
    const auto host = readSource("app/src/PluginHost.cpp");
    const auto instantiate = functionBody(
        host, "PluginHost::LoadedPlugin PluginHost::instantiate");
    CHECK(contains(instantiate,
                   "layout.inputBuses.getReference(bus) = "
                   "juce::AudioChannelSet::stereo();"));
    CHECK_FALSE(contains(instantiate, "target.size() >= 2 ? target"));
}

TEST_CASE("the ui host prepares the editor instance before creating it") {
    const auto uiHost = readSource("app/src/PluginUiHost.cpp");
    const auto run = functionBody(uiHost, "int PluginUiHost::run");
    // The instance renders through a PluginHost adopted at the probe format
    // before the editor is created.
    const auto prepare = run.find("audioHost->adopt(loaded)");
    const auto editor = run.find("createEditorAndMakeActive()");
    REQUIRE(prepare != std::string::npos);
    REQUIRE(editor != std::string::npos);
    // Some real editors divide by a prepared rate or buffer size as soon as
    // their message loop starts (Waveform Compressor: 0xC0000094).
    CHECK(prepare < editor);
}

TEST_CASE("the rack uses the remote editor path") {
    const auto rack = readSource("app/src/RackView.cpp");
    const auto host = readSource("app/src/PluginHost.cpp");
    CHECK(contains(rack, "showEditorInBay"));
    CHECK(contains(rack, "hasRemoteEditor"));
    CHECK(contains(rack, "hideEditorInBay"));
    CHECK(contains(rack, "stopUiHost"));
    CHECK(contains(host, "PluginUiHostClient"));
}

TEST_CASE("a remote editor is fitted to the bay instead of stretched into it") {
    const auto rack = readSource("app/src/RackView.cpp");
    const auto fit = functionBody(rack, "juce::Rectangle<int> RackView::remoteEditorClientRect");
    REQUIRE(!fit.empty());
    CHECK(contains(fit, "remoteEditorWidth()"));
    CHECK(contains(fit, "remoteEditorHeight()"));
    // Scale up or down to the bay, keeping the plugin's aspect ratio.
    CHECK(contains(fit, "const auto fit = juce::jmin(fitW, fitH)"));
    CHECK_FALSE(contains(fit, "float fit = 1.0f"));
    CHECK(contains(fit, "physicalW * fit"));
    CHECK(contains(fit, "physicalH * fit"));
    // Both dock paths go through the fit: the first show and later resizes.
    const auto refresh = functionBody(rack, "void RackView::refreshEditor");
    CHECK(contains(refresh, "remoteEditorClientRect(bounds)"));
    const auto resized = functionBody(rack, "void RackView::resized");
    CHECK(contains(resized, "remoteEditorClientRect(bounds)"));
}

TEST_CASE("a remote slot switch stops the previous host and never retries a failed start") {
    const auto rack = readSource("app/src/RackView.cpp");
    const auto refresh = functionBody(rack, "void RackView::refreshEditor");
    // Remote A -> remote B must stop A's host before docking the next one: a
    // foreign window the bay no longer owns would otherwise stay visible over
    // the new slot. The same switch covers a new focus with no editor or an
    // in-process editor, since it runs before either branch.
    CHECK(contains(refresh, "previousHost != nextHost"));
    CHECK(contains(refresh, "previousHost->stopUiHost()"));
    // resized() only re-sends show while the host runs: after a failed start
    // lastRemoteBayBounds is empty, and without the guard every layout would
    // retry the 5 s blocking start instead of keeping the placeholder.
    const auto resized = functionBody(rack, "void RackView::resized");
    CHECK(contains(resized, "remoteEditorRunning()"));

    // The guard itself: true only with a live client.
    const auto host = readSource("app/src/PluginHost.cpp");
    CHECK(contains(host, "bool PluginHost::remoteEditorRunning() const"));
    CHECK(contains(host, "uiClient_ != nullptr && uiClient_->isAlive()"));
}

TEST_CASE("a wedged UI host command retires the client process") {
    const auto client = readSource("app/src/PluginUiHostClient.cpp");
    // A command timeout or child death must not leave the client "alive" with
    // an outstanding request: kill the child, then tear everything down.
    CHECK(contains(client, "void PluginUiHostClient::abort()"));
    CHECK(countOccurrences(client, "abort();") >= 8);
    // Physical client pixels cross the channel now: the logical-screen plus
    // ScreenToClient mix is gone and the parameter names say so.
    CHECK(contains(client, "int clientX, int clientY"));
    CHECK_FALSE(contains(client, "ScreenToClient"));

    // The bay converts with the peer: global-to-local, then scaled.
    const auto rack = readSource("app/src/RackView.cpp");
    CHECK(contains(rack, "remoteBayClientRect"));
    CHECK(contains(rack, "globalToLocal"));
    CHECK(contains(rack, "getPlatformScaleFactor"));

    // The startup embed hides the editor before publishing ready: the first
    // show (SWP_SHOWWINDOW) is what reveals it, not the (0,0) embed. Check
    // offsets inside run() so a comment elsewhere in the file cannot pass.
    const auto uiHost = readSource("app/src/PluginUiHost.cpp");
    const auto run = functionBody(uiHost, "int PluginUiHost::run");
    const auto hidePos = run.find("::ShowWindow(editorHwnd, SW_HIDE)");
    const auto readyPos = run.find("kUiReadyLoaded");
    REQUIRE(hidePos != std::string::npos);
    REQUIRE(readyPos != std::string::npos);
    CHECK(hidePos < readyPos);
}

TEST_CASE("the app relays isolated editor parameter edits") {
    // The UI host side: a parameter listener pushes editor edits into the
    // toApp ring, and the message-thread timer drains toHost edits into the
    // instance. The drain must stay on the message thread with every other
    // plugin call.
    const auto uiHost = readSource("app/src/PluginUiHost.cpp");
    CHECK(contains(uiHost, "AudioProcessorParameter::Listener"));
    CHECK(contains(uiHost, "toApp"));
    CHECK(contains(uiHost, "toHost"));
    CHECK(contains(uiHost, "setValueNotifyingHost"));

    // The app client side: push one way, drain the other, and ask for state.
    const auto client = readSource("app/src/PluginUiHostClient.cpp");
    CHECK(contains(client, "PluginUiHostClient::drainParameterEdits"));
    CHECK(contains(client, "PluginUiHostClient::pushParameterToHost"));
    CHECK(contains(client, "PluginUiHostClient::stateAsBase64"));
    CHECK(contains(client, "UiOp::getState"));

    // The DSP side: the message-thread timer drains the UI host edits before
    // the dead-child early return (setChildParameter tolerates a missing
    // child). The sink feeds the child and the rack knob, but it must never
    // echo the editor's own change back with pushParameterToHost.
    const auto host = readSource("app/src/PluginHost.cpp");
    const auto timer = functionBody(host, "void PluginHost::timerCallback");
    CHECK(contains(timer, "drainParameterEdits"));
    CHECK(contains(timer, "setChildParameter"));
    CHECK_FALSE(contains(timer, "pushParameterToHost("));

    // The rack side: remote slots build their touch-strip dials from the
    // child's parameter metadata, not from an in-process instance.
    const auto watcher = readSource("app/src/PluginKnobWatcher.cpp");
    CHECK(contains(watcher, "PluginKnobWatcher::setRemote"));
    CHECK(contains(watcher, "PluginKnobWatcher::setRemoteValue"));
    const auto rack = readSource("app/src/RackView.cpp");
    CHECK(contains(rack, "setRemote"));
    CHECK(contains(rack, "requestParameterInfo"));

    // Gesture binding: the 4-arg drain forwards kParamFlagGestureActive and
    // kParamFlagGestureEnd, the observer carries both, and the rack binds the
    // strip on grab and releases it on gesture end.
    CHECK(contains(client, "bool PluginUiHostClient::drainParameterEdits"));
    CHECK(contains(client, "bool gestureStart, bool gestureEnd"));
    CHECK(contains(client, "kParamFlagGestureActive"));
    CHECK(contains(client, "kParamFlagGestureEnd"));
    CHECK(contains(client, "paramSeqGapped"));
    CHECK(contains(client, "paramRingLostMessages"));
    CHECK(contains(client, "paramGapCount.fetch_add"));
    CHECK(contains(host, "void PluginHost::setRemoteParameterObserver"));
    CHECK(contains(host, "std::function<void(int, float, bool gestureStart, bool gestureEnd)>"));
    CHECK(contains(rack, "gestureStart"));
    CHECK(contains(rack, "gestureEnd"));
    CHECK(contains(rack, "setRemoteValue(index, value, gestureStart, gestureEnd)"));
    // Release path: a gesture end clears the held knob in the watcher so the
    // next editor grab can bind a new parameter; ordinary value changes do
    // not clear it. A lost gesture end is repaired by the reset observer,
    // which the timer calls on a UI gap before the resync.
    CHECK(contains(watcher, "gestureEnd"));
    CHECK(contains(watcher, "gestureIndex = -1"));
    CHECK(contains(watcher, "resetRemoteGesture"));
    CHECK(contains(host, "void PluginHost::setRemoteGestureResetObserver"));
    CHECK(contains(host, "remoteGestureResetObserver_"));
    CHECK(contains(rack, "setRemoteGestureResetObserver"));
    // Resync source: the isolated editor's state wins when the UI host is
    // alive; the in-process instance is only the fallback.
    const auto resync = functionBody(host, "juce::String PluginHost::editorStateAsBase64");
    CHECK(contains(resync, "stateAsBase64"));
    CHECK(contains(resync, "uiState.isNotEmpty"));
    // A successful rack push forgets any older parked value for that index.
    const auto push = functionBody(host, "bool PluginHost::pushParameterToHost");
    CHECK(contains(push, "pendingUiHostParams_.erase"));

    // UI-side loss repair: the timer resyncs on a toApp gap (not only a DSP
    // gap) and retries refused rack edits while the UI host is alive. The
    // timer stays alive while the UI host is: a dead DSP child alone stops
    // neither the editor drain nor the retry.
    CHECK(contains(timer, "uiParamGap"));
    CHECK(contains(timer, "if (uiParamGap)"));
    CHECK(contains(timer, "retryPendingUiHostParameters"));
    CHECK(contains(timer, "remoteGestureResetObserver_"));
    CHECK(contains(timer, "uiClient_ == nullptr || !uiClient_->isAlive()"));
    const auto retry = functionBody(host, "void PluginHost::retryPendingUiHostParameters");
    CHECK(contains(retry, "pendingUiHostParams_"));
    CHECK(contains(retry, "pushParameterToHost"));
    CHECK(contains(push, "pendingUiHostParams_"));

    // Single entry point for remote rack edits: the strip callback reaches the
    // child only through the UI host, so the app drain stays the only child
    // writer and a resync blob cannot disagree with the child ring. A fresh
    // host flushes edits parked while it was down.
    const auto arm = functionBody(rack, "void RackView::armRemoteKnobWatcher");
    CHECK(contains(arm, "pushParameterToHost(index, value)"));
    CHECK_FALSE(contains(arm, "setChildParameter"));
    const auto starter = functionBody(host, "bool PluginHost::startUiHost");
    CHECK(contains(starter, "retryPendingUiHostParameters"));

    // Metadata is fetched once per plugin, not once per dock refresh. The
    // cache is generation-guarded: a reload that lands mid-fetch refuses to
    // publish stale metadata.
    const auto meta = functionBody(host, "bool PluginHost::requestParameterInfo");
    CHECK(contains(meta, "parameterInfoLoaded_"));
    CHECK(contains(meta, "parameterInfoGeneration_"));
    CHECK(contains(meta, "fetchGeneration"));
    CHECK(contains(host, "void PluginHost::invalidateParameterInfoCache"));
    // The UI host listener serialises concurrent plugin callbacks into the
    // single-producer ring.
    CHECK(contains(uiHost, "pushLock"));
}

TEST_CASE("removing an insert stops its UI host", "[app][ipc][ui]") {
    // Slot teardown must not orphan the editor process: both remove paths
    // stop the UI host after the unlink (outside stateLock, which the 5 s
    // start wait and the close/kill below must never hold), and the shared
    // strip retire covers removeChannel/removeOutput/removeBus.
    const auto engine = readAudioEngineSource();
    const auto remove = functionBody(engine, "void AudioEngine::removePlugin");
    CHECK(contains(remove, "stopUiHost"));
    const auto removeOutput =
        functionBody(engine, "void AudioEngine::removeOutputPlugin");
    CHECK(contains(removeOutput, "stopUiHost"));
    const auto retire =
        functionBody(readSource("app/src/AudioEngineInternal.cpp"),
                     "void retireInsert(AudioEngine::InsertSlot& slot)");
    CHECK(contains(retire, "stopUiHost"));

    // stopUiHost itself: idempotent, bumps a generation so a start that was
    // already pending cannot install its client afterwards. The client object
    // outlives the stop (the audio thread holds a stable pointer to it), so
    // the stop only closes it instead of moving it away.
    const auto hostCpp = readSource("app/src/PluginHost.cpp");
    const auto stop = functionBody(hostCpp, "void PluginHost::stopUiHost");
    CHECK(contains(stop, "uiGeneration_.fetch_add"));
    CHECK_FALSE(contains(stop, "std::move(uiClient_)"));
    CHECK(contains(stop, "uiClient_->close()"));
    const auto starter = functionBody(hostCpp, "bool PluginHost::startUiHost");
    CHECK(contains(starter, "uiGeneration_.load"));
    CHECK(contains(readSource("app/src/PluginHost.h"), "uiGeneration_"));
    // The generation must be sampled after the initial stop: stopping bumps
    // it, so sampling first would make every start look superseded.
    const auto stopAt = starter.find("stopUiHost()");
    const auto generationAt = starter.find("uiGeneration_.load");
    CHECK(stopAt != std::string::npos);
    CHECK(generationAt != std::string::npos);
    CHECK(stopAt < generationAt);
    // Pending strip edits survive an editor close so the next start can
    // flush them; plugin load paths clear them explicitly instead.
    CHECK_FALSE(contains(stop, "pendingUiHostParams_.clear"));

    // A latched DSP child (noteChildMiss on the audio thread) retires the
    // editor from the message-thread timer, never from the audio thread: the
    // foreign window dies with its process, so the bay must not keep it.
    const auto timer = functionBody(hostCpp, "void PluginHost::timerCallback");
    CHECK(contains(timer, "childFailed_.load"));
    CHECK(contains(timer, "stopUiHost"));

    // The client notices a dead host without a command round trip: a watcher
    // polls the child, marks the client dead within ~100 ms and clears the
    // cached editor window handle on that path.
    const auto client = readSource("app/src/PluginUiHostClient.cpp");
    CHECK(contains(client, "watchThread_"));
    CHECK(contains(client, "alive_.store(false"));
    CHECK(contains(client, "cachedEditorHwndValue_.store(0"));

    // The rack closes the bay when the remote editor is gone instead of
    // leaving the last foreign frame or an empty holder on screen.
    const auto rack = readSource("app/src/RackView.cpp");
    const auto resized = functionBody(rack, "void RackView::resized");
    CHECK(contains(resized, "Editor unavailable"));

    // The fault plugin faults from its editor, which only ever runs inside
    // the UI host: crash raises immediately, hang waits on a condition that
    // is never notified.
    const auto fault = readSource("tests/fault_plugin/FaultPlugin.cpp");
    CHECK(contains(fault, "editor_crash"));
    CHECK(contains(fault, "editor_hang"));
    CHECK(contains(fault, "hangCondition.wait"));
}

TEST_CASE("hiding the rack hides its remote editor") {
    // A remote editor is parented to the main window, not to editorHolder, so
    // the JUCE visibility of RackView does not reach it. Switching tabs must
    // hide and re-show it explicitly.
    const auto rack = readSource("app/src/RackView.cpp");
    const auto changed = functionBody(rack, "void RackView::visibilityChanged");
    CHECK(contains(changed, "if (isVisible()) showDockedEditor()"));
    CHECK(contains(changed, "else hideDockedEditor()"));
}

TEST_CASE("the default editor path is remote") {
    const auto host = readSource("app/src/PluginHost.cpp");
    const auto show = functionBody(host, "void PluginHost::showEditor");
    CHECK(contains(show, "if (hasRemoteEditor()) return"));
    const auto dock = functionBody(host, "juce::AudioProcessorEditor* PluginHost::createEditorForDock");
    CHECK(contains(dock, "if (hasRemoteEditor()) return nullptr"));
}

TEST_CASE("a child slot never builds an in-process editor") {
    const auto host = readSource("app/src/PluginHost.cpp");
    // showEditor: the remote gate runs before the legacy in-process body, so
    // the floating window path is unreachable for a child slot. Diagnostic
    // probes have no child host and still reach the legacy body.
    const auto show = functionBody(host, "void PluginHost::showEditor");
    const auto showGate = show.find("hasRemoteEditor");
    const auto legacyBody = show.find("hasPlugin");
    REQUIRE(showGate != std::string::npos);
    REQUIRE(legacyBody != std::string::npos);
    CHECK(showGate < legacyBody);
    // createEditorForDock: a child slot gets null before any editor is
    // created; the rack already branches to the remote bay on
    // hasRemoteEditor, so this guards stale callers.
    const auto dock = functionBody(host, "juce::AudioProcessorEditor* PluginHost::createEditorForDock");
    const auto dockGate = dock.find("hasRemoteEditor");
    const auto create = dock.find("createEditorAndMakeActive");
    REQUIRE(dockGate != std::string::npos);
    REQUIRE(create != std::string::npos);
    CHECK(dockGate < create);
    // editorStateAsBase64: a child slot returns the UI host answer even when
    // empty and never substitutes the in-process blob.
    const auto resync = functionBody(host, "juce::String PluginHost::editorStateAsBase64");
    CHECK(contains(resync, "hasRemoteEditor"));
    CHECK_FALSE(contains(resync, "getStateAsBase64"));
    // The fallback warning names the app process so the risk is explicit.
    const auto main = readSource("app/src/MainComponent.cpp");
    CHECK(contains(main, "app process"));
}

TEST_CASE("the child render tap publishes before submitBlock") {
    const auto source = readSource("app/src/PluginHost.cpp");
    const auto body = functionBody(source,
        "void PluginHost::processBlock(juce::AudioBuffer<float>& buffer, bool bypassed,");
    const auto tap = body.find("publishAudio(childScratch_");
    REQUIRE(tap != std::string::npos);
    CHECK(tap < body.find("submitBlock("));
}

TEST_CASE("the ui host client survives stopUiHost") {
    const auto source = readSource("app/src/PluginHost.cpp");
    const auto stop = functionBody(source, "void PluginHost::stopUiHost()");
    CHECK_FALSE(contains(stop, "std::move(uiClient_)"));
    CHECK(contains(stop, "uiClient_->close()"));
}

TEST_CASE("the ui host render worker locks state commands") {
    const auto source = readSource("app/src/PluginUiHost.cpp");
    CHECK(contains(source, "class UiAudioWorker"));
    CHECK(contains(source, "state.renderLock"));
    CHECK(contains(source, "uiAudioRead"));
    CHECK(contains(source, "audioBlocksProcessed"));
    CHECK(contains(source, "chunkFrames"));
    CHECK(contains(source, "stopAudioWorker(state)"));
    CHECK(contains(source, "TerminateProcess"));
    const auto body = functionBody(source, "void serviceUiCommand(UiHostState& state)");
    CHECK(contains(body, "case pluginHostIpc::UiOp::setState"));
    CHECK(contains(body, "ScopedLock lock(state.renderLock)"));
}

TEST_CASE("the ui host re-prepares only when the format grows") {
    const auto source = readSource("app/src/PluginUiHost.cpp");
    CHECK(contains(source, "rate != preparedRate"));
    CHECK(contains(source, "blockSize > preparedBlockSize"));
}

TEST_CASE("the ui host client gates and drains audio writers") {
    const auto source = readSource("app/src/PluginUiHostClient.cpp");
    CHECK(contains(source, "audioOpen_.load"));
    CHECK(contains(source, "audioWriters_.fetch_add"));
    CHECK(contains(source, "audioWriters_.fetch_sub"));
    CHECK(contains(source, "uiAudioWrite"));
    // Unmapping must wait for every writer, not give up after a deadline.
    CHECK(contains(source, "while (audioWriters_.load"));
    CHECK_FALSE(contains(source, "for (int i = 0; i < 50"));
}

TEST_CASE("a spent child budget still renders the slot instead of playing dry",
          "[underrun]") {
    const auto host = readSource("app/src/PluginHost.cpp");
    const auto body = functionBody(
        host, "void PluginHost::processBlock(juce::AudioBuffer<float>& buffer, bool bypassed,");
    // The shared block budget may be spent before a late slot waits: the slot
    // still gets a brief floor wait instead of playing dry, so it keeps
    // contributing instead of clicking out.
    CHECK(contains(readSource("app/src/PluginHost.h"), "kChildBudgetFloorMs = 1"));
    CHECK(contains(body, "kChildBudgetFloorMs"));
    CHECK(body.find("kChildBudgetFloorMs") < body.find("fetchBlock(view, waitMs)"));
    CHECK_FALSE(contains(body, "waitMs <= 0"));
    // Continuity across the boundary: the child path repeats the last wet
    // block on a brief miss (submit and fetch alike) and remembers it on a
    // hit, so the fix itself cannot click. The repeat is bounded to a short
    // miss run; longer runs fall through to the old dry path instead of
    // looping one frozen block for the whole latch window.
    const auto fetchPos = body.find("fetchBlock(view, waitMs)");
    REQUIRE(fetchPos != std::string::npos);
    const auto fetchReturn = body.find("return;", fetchPos);
    REQUIRE(fetchReturn != std::string::npos);
    const auto fetchMiss = body.substr(fetchPos, fetchReturn - fetchPos);
    CHECK(contains(fetchMiss, "lastWet_"));
    CHECK(contains(fetchMiss, "childConsecutiveMisses_"));
    const auto submitPos = body.find("submitBlock(childScratch_");
    REQUIRE(submitPos != std::string::npos);
    const auto submitReturn = body.find("return;", submitPos);
    REQUIRE(submitReturn != std::string::npos);
    const auto submitMiss = body.substr(submitPos, submitReturn - submitPos);
    CHECK(contains(submitMiss, "lastWet_"));
    CHECK(contains(submitMiss, "childConsecutiveMisses_"));
    // Crossfade from the last wet boundary sample instead of looping the whole
    // previous block, and crossfade back into wet on recovery.
    CHECK(contains(fetchMiss, "lastWetFrames_ - 1"));
    CHECK(contains(submitMiss, "lastWetFrames_ - 1"));
    CHECK(contains(body, "const bool recovering ="));
}

TEST_CASE("child DSP host runs with Pro Audio MMCSS, no EcoQoS throttling, and FTZ/DAZ",
          "[underrun][rt]") {
    const auto child = readSource("app/src/RestrictedHost.cpp");
    const auto run = functionBody(child, "int RestrictedHost::runHost");
    CHECK(contains(run, "realtime::disableProcessPowerThrottling()"));
    CHECK(contains(run, "realtime::registerProAudioThread()"));
    CHECK(contains(run, "juce::ScopedNoDenormals"));

    const auto helper = readSource("app/src/RealtimeThread.h");
    CHECK(contains(helper, "ProcessPowerThrottling"));
    CHECK(contains(helper, "timeBeginPeriod(1)"));
}

TEST_CASE("child-only prepareToPlay preserves child latency and marks prepared",
          "[underrun][latency]") {
    const auto host = readSource("app/src/PluginHost.cpp");
    const auto prep = functionBody(host, "void PluginHost::prepareToPlay");
    CHECK(contains(prep, "else if (host != nullptr)"));
    CHECK(contains(prep, "if (host != nullptr)"));
    CHECK(contains(prep, "if (childLatency >= 0)"));

    const auto pub = functionBody(host, "void PluginHost::publishPreparedChildHost");
    CHECK(contains(pub, "prepared = true;"));
}

TEST_CASE("render skips side-chain key pointers when no side-chain is active",
          "[underrun][ipc]") {
    const auto render = functionBody(readAudioEngineSource(), "void AudioEngine::render(int frames)");
    CHECK(countOccurrences(render, "const bool hasSideChain =") >= 2);
    CHECK(contains(render, "hasSideChain ? count : 0"));
}

TEST_CASE("render submits independent child inserts in parallel per stage",
          "[underrun][ipc][rt]") {
    const auto render = functionBody(readAudioEngineSource(), "void AudioEngine::render(int frames)");
    CHECK(contains(render, "submitChildBlock("));
    CHECK(contains(render, "finishChildBlock("));
    CHECK(contains(render, "processOutputStage(buses)"));
    CHECK(contains(render, "processOutputStage(outputs)"));

    const auto host = readSource("app/src/PluginHost.cpp");
    const auto budget = functionBody(host, "void PluginHost::beginChildBlockBudget");
    CHECK(contains(budget, "blockMs * 0.75"));
}

TEST_CASE("no temporary pop probe remains in the shipped sources", "[underrun]") {
    for (const char* path : {"app/src/PluginHost.cpp", "app/src/PluginHost.h",
                             "app/src/AudioEngine.h", "app/src/SettingsView.cpp"}) {
        INFO(path);
        CHECK_FALSE(contains(readSource(path), "[DEBUG-pop]"));
    }
    CHECK_FALSE(contains(readAudioEngineSource(), "[DEBUG-pop]"));
    CHECK_FALSE(contains(readAudioEngineSource(), "childBudgetExhaustions"));
    // No counter, getter, or display survives the probe's removal.
    for (const char* path : {"app/src/PluginHost.cpp", "app/src/PluginHost.h",
                             "app/src/AudioEngine.h", "app/src/SettingsView.cpp"}) {
        INFO(path);
        CHECK_FALSE(contains(readSource(path), "childBudgetExhaustions"));
    }
    // Full sweep: no debug tag in any app source, not just the files above.
    const std::string appDir = std::string(PLUGINRACK_SOURCE_DIR) + "/app/src";
    for (const auto& entry : std::filesystem::recursive_directory_iterator(appDir)) {
        if (!entry.is_regular_file()) continue;
        const auto ext = entry.path().extension().string();
        if (ext != ".cpp" && ext != ".h") continue;
        std::ifstream in(entry.path(), std::ios::binary);
        REQUIRE(in.is_open());
        std::ostringstream contents;
        contents << in.rdbuf();
        INFO(entry.path().string());
        CHECK_FALSE(contains(contents.str(), "[DEBUG-pop]"));
        CHECK_FALSE(contains(contents.str(), "[DEBUG-stage]"));
    }
}

TEST_CASE("the slim render stage diagnostics stay wired to Settings", "[underrun]") {
    // The permanent diagnostics publish every render's five stages; Settings
    // is the only consumer and its line carries no debug tag (proved by the
    // sweep above).
    const auto header = readSource("app/src/AudioEngine.h");
    const auto engine = readAudioEngineSource();
    const auto latency = readSource("app/src/AudioEngineLatency.cpp");
    const auto settings = readSource("app/src/SettingsView.cpp");

    CHECK(contains(header, "struct RenderStageSample {"));
    CHECK(contains(header, "std::uint64_t inputNs = 0;"));
    CHECK(contains(header, "std::uint64_t childNs = 0;"));
    CHECK(contains(header, "std::uint64_t dspNs = 0;"));
    CHECK(contains(header, "std::uint64_t mixNs = 0;"));
    CHECK(contains(header, "std::uint64_t otherNs = 0;"));
    CHECK(contains(header, "std::uint64_t sampleMs = 0;"));
    CHECK(contains(header, "std::atomic<std::uint64_t> stagePeakTotalNs_{0};"));
    CHECK(contains(header, "std::atomic<std::uint64_t> stageSampleMs_{0};"));
    CHECK(contains(header, "RenderStageSample consumeRenderStageDiagnostics();"));

    // Every render publishes its whole sample; the peak total is stored last
    // as the commit mark the read side checks around the five loads.
    CHECK(contains(engine, "pluginrack::deadlineExceededMs("));
    CHECK(contains(engine, "pluginrack::deadlineBudgetMs(frames, currentSampleRate, 0.8)"));
    CHECK(contains(engine, "PluginHost::childWaitNanosThisBlock()"));
    CHECK(contains(engine, "stageSampleMs_.store("));
    CHECK(contains(engine, "stagePeakTotalNs_.store("));
    CHECK(contains(latency, "stagePeakTotalNs_.load(std::memory_order_relaxed)"));  // read-side coherence check

    // The consume path resets the hold so each render shows once, and it
    // is the only writer of zero across the five fields and the timestamp.
    CHECK(contains(latency, "consumeRenderStageDiagnostics"));
    CHECK(contains(latency, "stageInputNs_.store(0"));
    CHECK(contains(latency, "stageChildNs_.store(0"));
    CHECK(contains(latency, "stageDspNs_.store(0"));
    CHECK(contains(latency, "stageMixNs_.store(0"));
    CHECK(contains(latency, "stageOtherNs_.store(0"));
    CHECK(contains(latency, "stageSampleMs_.store(0"));
    CHECK(contains(latency, "stagePeakTotalNs_.store(0"));
    const auto getter =
        functionBody(latency, "AudioEngine::FifoDiagnostics AudioEngine::getFifoDiagnostics");
    CHECK_FALSE(contains(getter, "stageInputNs_"));

    // Settings renders the line from the consume, not from getFifoDiagnostics.
    CHECK(contains(settings, "consumeRenderStageDiagnostics"));
    CHECK(contains(settings, "Stages ms (in/child/dsp/mix/other)"));
    CHECK_FALSE(contains(settings, "fifo.stageInputNs"));
}

TEST_CASE("stage line shows the latest sample and stays aligned", "[underrun]") {
    const auto view = readSource("app/src/SettingsView.cpp");
    CHECK(contains(view, "Stages ms (in/child/dsp/mix/other)"));
    CHECK(contains(view, "lastSlowStages"));
    // The row always carries its age; a view that has never seen a render
    // shows no row at all rather than invented zeros.
    CHECK(contains(view, "s ago"));
    CHECK(contains(view, "if (lastSlowStagesAtMs_ > 0)"));
    CHECK(contains(view, "lastSlowStagesAtMs_ = stages.sampleMs"));
    // The age is shown on every refresh, including the first tick after a
    // hidden page missed the publish, so a stale sample cannot pass as current.
    CHECK_FALSE(contains(view, "if (!stageSlow)"));
    // Each status line gets its own row, so the stage data starts on the shared
    // inset instead of trailing the counters text, and the fixed card slot has
    // room for all three rows.
    CHECK(contains(view, "issueLines.add(stageLine)"));
    CHECK_FALSE(contains(view, "countedIssues + \"   -   \" + stageLine"));
    CHECK(contains(view, "constexpr int kStatusLines = 3"));
    // The wrapped rows are trimmed by the same text inset the juce::Label stat
    // rows use for their CLOCK/LATENCY/BUFFER captions.
    CHECK(contains(view, "textInset"));
    CHECK(contains(view, "withTrimmedLeft(textInset)"));
}
