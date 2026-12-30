// The patch map: what a dropped cable does to a connection, and which cards
// stay open. Driven through the canvas' mouse handlers, without a window.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "PatchesView.h"
#include "support/EngineHarness.h"

namespace {

pluginrack::Scene patchScene() {
    pluginrack::Scene scene;
    for (std::uint32_t id : {1u, 2u}) {
        pluginrack::Channel channel;
        channel.id = id;
        channel.name = "ch" + std::to_string(id);
        channel.layout = pluginrack::ChannelLayout::Mono;
        channel.inputChannels = {0};
        scene.channels.push_back(channel);
    }
    for (std::uint32_t id : {1u, 2u}) {
        pluginrack::Output output;
        output.id = id;
        output.name = "A" + std::to_string(id);
        scene.outputs.push_back(output);
    }
    return scene;
}

struct Patchbay {
    juce::ScopedJuceInitialiser_GUI gui;
    EngineHarness harness{patchScene()};
    AudioEngine& engine = harness.engine();
    PatchesView view{engine};
    juce::Component* canvas = nullptr;

    Patchbay() {
        view.setSize(1200, 800);
        for (auto* child : view.getChildren())
            if (auto* viewport = dynamic_cast<juce::Viewport*>(child))
                canvas = viewport->getViewedComponent();
        REQUIRE(canvas != nullptr);
        view.rebuild();
    }

    juce::MouseEvent event(juce::Point<int> at) {
        const auto now = juce::Time::getCurrentTime();
        const auto pos = at.toFloat();
        return {juce::Desktop::getInstance().getMainMouseSource(), pos,
                juce::ModifierKeys(juce::ModifierKeys::leftButtonModifier),
                juce::MouseInputSource::defaultPressure, 0.0f, 0.0f, 0.0f, 0.0f,
                canvas, canvas, now, pos, now, 1, false};
    }

    void drag(juce::Point<int> from, juce::Point<int> to) {
        canvas->mouseDown(event(from));
        canvas->mouseUp(event(to));
    }
    void click(juce::Point<int> at) { drag(at, at); }

    // Where the layout puts things. Cards are 210 wide, rows 64 apart.
    int side() const { return theme::ui::kSectionGap; }
    static int rowY(int row) { return 8 + 64 * row; }
    static int socketY(int cardTop, int socket) {
        return cardTop + 30 + theme::ui::kRowGap + 30 * socket + 15;
    }
    juce::Point<int> inputPort(int row) const { return {side() + 220, rowY(row) + 18}; }
    juce::Point<int> inputHeader(int row) const { return {side() + 40, rowY(row) + 10}; }
    juce::Point<int> output(int row) const {
        return {canvas->getWidth() - side() - 105, rowY(row) + 18};
    }
    int busLeft() const { return (canvas->getWidth() - 210) / 2; }
    // Collapsed buses start half a row down.
    juce::Point<int> busBody(int top) const { return {busLeft() + 105, top + 18}; }
    juce::Point<int> busPort(int top) const { return {busLeft() + 220, top + 18}; }
    juce::Point<int> busSocket(int top, int socket) const {
        return {busLeft() + 220, socketY(top, socket)};
    }
};

template <typename Sends, typename Match>
auto& only(const Sends& sends, Match match) {
    for (const auto& send : sends)
        if (match(*send)) return *send;
    throw std::runtime_error("no such connection");
}

constexpr auto kInput = pluginrack::Tap::Kind::Input;

} // namespace

TEST_CASE("moving an input's cable to another tap keeps its level") {
    Patchbay bay;
    bay.drag(bay.inputPort(0), bay.output(0));
    REQUIRE(bay.engine.getSendGainL(1, 1) == 0.0f);
    bay.engine.setSendGainL(1, 1, -12.0f);
    bay.engine.setSendGainR(1, 1, -18.0f);

    bay.click(bay.inputHeader(0));
    const juce::Point<int> inputSocket{bay.side() + 220, Patchbay::socketY(8, 0)};
    bay.drag(inputSocket, bay.output(0));

    CHECK(bay.engine.getSendTap(1, 1).kind == kInput);
    CHECK(bay.engine.getSendGainL(1, 1) == -12.0f);
    CHECK(bay.engine.getSendGainR(1, 1) == -18.0f);

    // A cable taken off and put back starts at unity.
    bay.engine.removeSend(1, 1);
    bay.view.rebuild();
    bay.drag(inputSocket, bay.output(0));
    CHECK(bay.engine.getSendGainL(1, 1) == 0.0f);
    CHECK(bay.engine.getSendGainR(1, 1) == 0.0f);
}

TEST_CASE("moving a cable to or from a bus keeps its level") {
    Patchbay bay;
    const auto first = bay.engine.addBus("one");
    const auto second = bay.engine.addBus("two");
    bay.view.rebuild();

    bay.drag(bay.inputPort(0), bay.busBody(40));
    bay.drag(bay.busPort(40), bay.output(0));
    bay.drag(bay.busPort(40), bay.busBody(104));
    bay.engine.setBusSend(1, first, -12.0f, -18.0f);
    bay.engine.setBusRoute(first, 1, -6.0f, -9.0f);
    // One side switched off still counts as a live connection.
    bay.engine.setBusBusSend(first, second, AudioEngine::kSendOffDb, -3.0f);
    bay.view.rebuild();

    const auto send = [&]() -> auto& {
        return only(bay.engine.getBusSends(), [&](const auto& s) { return s.busId == first; });
    };
    const auto route = [&]() -> auto& {
        return only(bay.engine.getBusRoutes(), [&](const auto& s) { return s.busId == first; });
    };
    const auto busSend = [&]() -> auto& {
        return only(bay.engine.getBusBusSends(),
                    [&](const auto& s) { return s.fromBusId == first; });
    };

    bay.click(bay.inputHeader(0));
    bay.drag({bay.side() + 220, Patchbay::socketY(8, 0)}, bay.busBody(40));
    CHECK(send().tap.kind == kInput);
    CHECK(send().sendGainDbL.get() == -12.0f);
    CHECK(send().sendGainDbR.get() == -18.0f);

    bay.click(bay.busBody(40));
    bay.drag(bay.busSocket(40, 0), bay.output(0));
    CHECK(route().tap.kind == kInput);
    CHECK(route().sendGainDbL.get() == -6.0f);
    CHECK(route().sendGainDbR.get() == -9.0f);

    // The open card pushes the second bus down below itself.
    const int pushedTop = 40 + 30 + 2 * theme::ui::kRowGap + 2 * 30 + 8;
    bay.drag(bay.busSocket(40, 0), bay.busBody(pushedTop));
    CHECK(busSend().tap.kind == kInput);
    CHECK(busSend().sendGainDbL.get() == AudioEngine::kSendOffDb);
    CHECK(busSend().sendGainDbR.get() == -3.0f);

    bay.engine.setBusBusSend(first, second, AudioEngine::kSendOffDb, AudioEngine::kSendOffDb);
    bay.view.rebuild();
    bay.drag(bay.busSocket(40, 0), bay.busBody(pushedTop));
    CHECK(busSend().sendGainDbL.get() == 0.0f);
    CHECK(busSend().sendGainDbR.get() == 0.0f);
}

TEST_CASE("an input's card stays with its strip when the strips move") {
    Patchbay bay;
    bay.click(bay.inputHeader(1)); // ch2
    bay.engine.moveChannel(2, 0);
    bay.view.rebuild();

    // Only an open card has an Input socket to drag from.
    const juce::Point<int> topSocket{bay.side() + 220, Patchbay::socketY(8, 0)};
    bay.drag(topSocket, bay.output(0));
    CHECK(bay.engine.getSendTap(2, 1).kind == kInput);
    CHECK(bay.engine.getSendGainL(2, 1) == 0.0f);

    REQUIRE(bay.engine.removeChannel(1).isEmpty());
    bay.view.rebuild();
    bay.engine.removeSend(2, 1);
    bay.view.rebuild();
    bay.drag(topSocket, bay.output(0));
    CHECK(bay.engine.getSendGainL(2, 1) == 0.0f);
}

TEST_CASE("a bus card stays with its bus and is forgotten with it") {
    Patchbay bay;
    const auto first = bay.engine.addBus("one");
    const auto second = bay.engine.addBus("two");
    bay.view.rebuild();
    bay.click(bay.busBody(104)); // the second one
    bay.engine.removeBus(first);
    bay.view.rebuild();

    // It has moved up a row, still open.
    bay.drag(bay.busSocket(40, 0), bay.output(0));
    CHECK(bay.engine.getBusRouteTap(second, 1).kind == kInput);
    CHECK(bay.engine.getBusRoutes().size() == 1);

    // A scene that brings the same id back does not bring the card back open.
    auto scene = patchScene();
    pluginrack::Bus bus;
    bus.id = second;
    bus.name = "two";
    bay.engine.removeBus(second);
    bay.view.rebuild();
    scene.buses.push_back(bus);
    REQUIRE(bay.engine.restoreScene(scene, false).isEmpty());
    bay.view.rebuild();
    bay.drag(bay.busSocket(40, 0), bay.output(0));
    CHECK(bay.engine.getBusRoutes().empty());
}

TEST_CASE("an output's card stays with its strip when the strips move") {
    Patchbay bay;
    bay.click(bay.output(1)); // A2
    bay.engine.moveOutput(2, 0);
    bay.view.rebuild();

    // Only an open card has an Output row to land on.
    const int left = bay.canvas->getWidth() - bay.side() - 210;
    const juce::Point<int> outputRow{left - 10, Patchbay::socketY(8, 1)};
    bay.drag(bay.inputPort(0), outputRow);
    CHECK(bay.engine.getSendDestTap(1, 2).kind == pluginrack::Tap::Kind::Output);
    CHECK(bay.engine.getSendGainL(1, 2) == 0.0f);
}
