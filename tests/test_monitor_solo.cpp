#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <string>
#include <vector>

#include "pluginrack/MixerEngine.h"
#include "pluginrack/SceneDocument.h"
#include "pluginrack/SceneCodec.h"
#include "pluginrack/SceneValidator.h"

namespace {

using namespace pluginrack;
constexpr float kPan = 0.70710678f;

// ch1 (0.5 input, -6 dB fader) and ch2 (0.25 input, 0 dB), both routed to
// out1 (main) and out2 (monitor).
Scene makeMonitorScene(SoloMode mode, bool afl) {
    Scene scene;
    scene.schemaVersion = 1;
    scene.name = "monitor";
    scene.soloMode = mode;
    scene.listenAfterFader = afl;
    for (std::uint32_t id = 1; id <= 2; ++id) {
        Channel c;
        c.id = id;
        c.name = "ch" + std::to_string(id);
        c.layout = ChannelLayout::Mono;
        c.gainDb = id == 1 ? -6.0206f : 0.0f;
        scene.channels.push_back(c);
        Output o;
        o.id = id;
        o.name = "out" + std::to_string(id);
        o.monitor = id == 2;
        scene.outputs.push_back(o);
    }
    for (std::uint32_t ch = 1; ch <= 2; ++ch) {
        for (std::uint32_t out = 1; out <= 2; ++out) {
            Route r;
            r.channelId = ch;
            r.outputId = out;
            scene.routes.push_back(r);
        }
    }
    return scene;
}

struct Result { float main = 0.0f; float mon = 0.0f; };

Result renderOnce(const Scene& scene) {
    MixerEngine engine;
    std::string error;
    REQUIRE(engine.prepare(scene, 64, &error));
    std::vector<float> in1(64, 0.5f), in2(64, 0.25f);
    float* p1[1] = {in1.data()};
    float* p2[1] = {in2.data()};
    const AudioBlock inputs[2] = {{p1, 1, 64}, {p2, 1, 64}};
    std::vector<float> l1(64), r1(64), l2(64), r2(64);
    float* o1[2] = {l1.data(), r1.data()};
    float* o2[2] = {l2.data(), r2.data()};
    AudioBlock outputs[2] = {{o1, 2, 64}, {o2, 2, 64}};
    engine.render(inputs, outputs);
    return {l1[0], l2[0]};
}

} // namespace

TEST_CASE("solo-in-place still mutes non-soloed channels on every output") {
    Scene scene = makeMonitorScene(SoloMode::SoloInPlace, false);
    scene.channels[1].soloed = true;
    const Result r = renderOnce(scene);
    REQUIRE(r.main == Catch::Approx(0.25f * kPan));
    REQUIRE(r.mon == Catch::Approx(0.25f * kPan));
}

TEST_CASE("listen solo leaves the main output untouched") {
    Scene scene = makeMonitorScene(SoloMode::Listen, false);
    scene.channels[1].soloed = true;
    const Result r = renderOnce(scene);
    REQUIRE(r.main == Catch::Approx((0.25f + 0.25f) * kPan));
}

TEST_CASE("PFL monitor ignores the channel fader, AFL applies it") {
    Scene pfl = makeMonitorScene(SoloMode::Listen, false);
    pfl.channels[0].soloed = true;
    // Pre-fader: 0.5 input, no fader, no pan law.
    REQUIRE(renderOnce(pfl).mon == Catch::Approx(0.5f));
    Scene afl = makeMonitorScene(SoloMode::Listen, true);
    afl.channels[0].soloed = true;
    REQUIRE(renderOnce(afl).mon == Catch::Approx(0.25f * kPan));
}

TEST_CASE("listen solo sums several soloed channels on the monitor") {
    Scene scene = makeMonitorScene(SoloMode::Listen, true);
    scene.channels[0].soloed = true;
    scene.channels[1].soloed = true;
    REQUIRE(renderOnce(scene).mon == Catch::Approx((0.25f + 0.25f) * kPan));
}

TEST_CASE("listen mode with nothing soloed leaves the monitor on its mix") {
    Scene scene = makeMonitorScene(SoloMode::Listen, false);
    const Result r = renderOnce(scene);
    REQUIRE(r.mon == Catch::Approx(r.main));
    REQUIRE(r.mon == Catch::Approx((0.25f + 0.25f) * kPan));
}

TEST_CASE("monitor output fader and mute still apply to the solo feed") {
    Scene scene = makeMonitorScene(SoloMode::Listen, false);
    scene.channels[0].soloed = true;
    scene.outputs[1].muted = true;
    REQUIRE(renderOnce(scene).mon == Catch::Approx(0.0f));
    scene.outputs[1].muted = false;
    scene.outputs[1].gainDb = -6.0206f;
    REQUIRE(renderOnce(scene).mon == Catch::Approx(0.25f).margin(1e-3));
}

TEST_CASE("listen mode without a monitor output falls back to solo-in-place") {
    Scene scene = makeMonitorScene(SoloMode::Listen, false);
    scene.outputs[1].monitor = false;
    scene.channels[1].soloed = true;
    REQUIRE(renderOnce(scene).main == Catch::Approx(0.25f * kPan));
}

TEST_CASE("monitor solo fields round-trip and old scenes load unchanged") {
    Scene scene = makeMonitorScene(SoloMode::Listen, true);
    const SceneLoadResult loaded = fromJson(toJson(scene));
    REQUIRE(loaded.scene.has_value());
    REQUIRE(loaded.scene->soloMode == SoloMode::Listen);
    REQUIRE(loaded.scene->listenAfterFader);
    REQUIRE(loaded.scene->outputs[1].monitor);
    REQUIRE_FALSE(loaded.scene->outputs[0].monitor);

    // Default scene emits no new keys, and a scene without them loads as defaults.
    Scene plain = makeMonitorScene(SoloMode::SoloInPlace, false);
    plain.outputs[1].monitor = false;
    const std::string json = toJson(plain);
    REQUIRE(json.find("soloMode") == std::string::npos);
    REQUIRE(json.find("\"monitor\":") == std::string::npos);
    const SceneLoadResult old = fromJson(json);
    REQUIRE(old.scene.has_value());
    REQUIRE(old.scene->soloMode == SoloMode::SoloInPlace);
    REQUIRE_FALSE(old.scene->listenAfterFader);
    REQUIRE_FALSE(old.scene->outputs[1].monitor);
}

TEST_CASE("validator allows at most one monitor output") {
    Scene scene = makeMonitorScene(SoloMode::Listen, false);
    for (const SceneError& e : validate(scene)) {
        REQUIRE(e.message.find("monitor") == std::string::npos);
    }
    scene.outputs[0].monitor = true;
    bool found = false;
    for (const SceneError& e : validate(scene)) {
        found = found || e.message.find("monitor outputs") != std::string::npos;
    }
    REQUIRE(found);
}

TEST_CASE("recalling a snapshot without a monitor keeps the live one") {
    const Scene session = makeMonitorScene(SoloMode::Listen, false);
    Scene older = session;
    older.outputs[1].monitor = false;
    const Scene kept = applySceneMix(session, older);
    CHECK(kept.outputs[1].monitor);
    Scene other = session;
    other.outputs[0].monitor = true;
    other.outputs[1].monitor = false;
    const Scene moved = applySceneMix(session, other);
    CHECK(moved.outputs[0].monitor);
    CHECK_FALSE(moved.outputs[1].monitor);
}
