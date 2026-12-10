// Task 6 fix-round port of the crash-label pin. The audio path publishes a
// label around every insert render and clears it after, so a crash names the
// insert instead of a module offset. Both halves are observed behaviourally:
// makeCrashLabel builds the text at creation, and a render through the
// device-free harness clears even a stale label left behind.

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <string>
#include <vector>

#include <JuceHeader.h>

#include <pluginrack/Scene.h>

#include "AudioEngineInternal.h"
#include "CrashContext.h"

#include "support/EngineHarness.h"

namespace {

pluginrack::Scene oneChannelScene() {
    pluginrack::Scene scene;
    pluginrack::Channel channel;
    channel.id = 1;
    channel.name = "ch";
    channel.layout = pluginrack::ChannelLayout::Stereo;
    channel.inputChannels = {0, 1};
    scene.channels.push_back(channel);
    pluginrack::Output output;
    output.id = 1;
    output.name = "mains";
    scene.outputs.push_back(output);
    pluginrack::Route route;
    route.channelId = 1;
    route.outputId = 1;
    scene.routes.push_back(route);
    return scene;
}

} // namespace

TEST_CASE("insert creation builds a stable crash label") {
    const char* label = audioengine_detail::makeCrashLabel(
        "Vox", 9, "Scope.vst3", "C:/plugins/Scope.vst3");
    CHECK(std::string(label) == "Vox insert 9 \"Scope.vst3\" [Scope.vst3]");
    // Same text registers once: the audio thread keeps the raw pointer.
    CHECK(audioengine_detail::makeCrashLabel("Vox", 9, "Scope.vst3",
                                            "C:/plugins/Scope.vst3")
          == label);
    // An empty strip name falls back to output, like the output render site.
    CHECK(std::string(audioengine_detail::makeCrashLabel("", 1, "EQ", "eq.dll"))
          == "output insert 1 \"EQ\" [eq.dll]");
}

TEST_CASE("every insert render clears the published label") {
    EngineHarness harness(oneChannelScene(), 64);
    harness.addSideChainProbe(1, pluginrack::SideChainSource::Channel, 1,
                              pluginrack::SideChainTap::PreInsert);
    // A label left behind (a previous render, or a fault mid-block) must
    // not survive this render: the set/clear pair runs around each insert.
    crash_context::setCurrentRender("stale label");
    std::vector<std::array<std::vector<float>, 2>> inputs(1);
    inputs[0][0] = {0.25f};
    inputs[0][1] = {0.125f};
    harness.renderBlock(inputs);
    CHECK(crash_context::currentRender().empty());
}
