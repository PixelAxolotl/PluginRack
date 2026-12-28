// The touch slider and the side-chain level keep running after their page was
// left and shown again. A peer that exists only in memory makes the components
// count as showing, so nothing reaches the screen.

#include <catch2/catch_test_macros.hpp>

#include <JuceHeader.h>

#include "SideChainBar.h"
#include "SliderTouch.h"
#include "TouchSlideBar.h"
#include "support/EngineHarness.h"

namespace {

class MemoryPeer final : public juce::ComponentPeer {
public:
    MemoryPeer(juce::Component& component, int flags, int& repaintCount)
        : juce::ComponentPeer(component, flags), repaints(repaintCount) {}

    void* getNativeHandle() const override { return nullptr; }
    void setVisible(bool) override {}
    void setTitle(const juce::String&) override {}
    void setBounds(const juce::Rectangle<int>&, bool) override {}
    juce::Rectangle<int> getBounds() const override { return component.getBounds(); }
    juce::Point<float> localToGlobal(juce::Point<float> p) override { return p; }
    juce::Point<float> globalToLocal(juce::Point<float> p) override { return p; }
    using juce::ComponentPeer::localToGlobal;
    using juce::ComponentPeer::globalToLocal;
    void setMinimised(bool) override {}
    bool isMinimised() const override { return false; }
    bool isShowing() const override { return true; }
    void setFullScreen(bool) override {}
    bool isFullScreen() const override { return false; }
    void setIcon(const juce::Image&) override {}
    bool contains(juce::Point<int>, bool) const override { return false; }
    OptionalBorderSize getFrameSizeIfPresent() const override { return {}; }
    juce::BorderSize<int> getFrameSize() const override { return {}; }
    bool setAlwaysOnTop(bool) override { return true; }
    void toFront(bool) override {}
    void toBehind(juce::ComponentPeer*) override {}
    bool isFocused() const override { return false; }
    void grabFocus() override {}
    void repaint(const juce::Rectangle<int>&) override { ++repaints; }
    void performAnyPendingRepaintsNow() override {}
    void setAlpha(float) override {}
    juce::StringArray getAvailableRenderingEngines() override { return {}; }
    void textInputRequired(juce::Point<int>, juce::TextInputTarget&) override {}

private:
    int& repaints;
};

// A main window with one page on it, hidden and shown the way the tabs do it.
struct Window final : juce::Component {
    int repaints = 0;
    juce::Component page;

    Window() {
        setSize(800, 600);
        page.setBounds(getLocalBounds());
        addAndMakeVisible(page);
        setVisible(true);
    }
    ~Window() override { removeFromDesktop(); }

    juce::ComponentPeer* createNewPeer(int style, void*) override {
        return new MemoryPeer(*this, style, repaints);
    }
    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override {
        return createIgnoredAccessibilityHandler(*this);
    }
};

void pump() { juce::MessageManager::getInstance()->runDispatchLoopUntil(300); }

} // namespace

TEST_CASE("the touch slider follows its knob again when its page returns") {
    juce::ScopedJuceInitialiser_GUI gui;
    double knob = 0.25;
    int reads = 0;
    slider_touch::Dial dial;
    dial.name = "Gain";
    dial.getProportion = [&] { ++reads; return knob; };
    dial.setProportion = [&](double p) { knob = p; };
    dial.getText = [&] { return juce::String(knob, 2); };
    slider_touch::recordDial(dial);
    struct Forget { ~Forget() { slider_touch::clear(); } } forget;

    Window window;
    TouchSlideBar bar;
    bar.setBounds(0, 0, 60, 400);
    window.page.addAndMakeVisible(bar);
    window.addToDesktop(0);
    REQUIRE(bar.isShowing());

    const auto follows = [&] {
        pump();
        window.repaints = 0;
        knob = knob > 0.5 ? 0.25 : 0.75;
        pump();
        return window.repaints > 0;
    };
    // Already true for a bar that was there before the window opened.
    CHECK(follows());

    // The bar's own hiding and showing starts it too.
    bar.setVisible(false);
    bar.setVisible(true);
    CHECK(follows());

    window.page.setVisible(false);
    reads = 0;
    pump();
    CHECK(reads == 0);
    window.page.setVisible(true);
    CHECK(follows());
}

TEST_CASE("the side-chain level runs again when its page returns") {
    juce::ScopedJuceInitialiser_GUI gui;
    pluginrack::Scene scene;
    for (std::uint32_t id : {1u, 2u}) {
        pluginrack::Channel channel;
        channel.id = id;
        channel.name = "ch" + std::to_string(id);
        channel.layout = pluginrack::ChannelLayout::Mono;
        channel.inputChannels = {0};
        scene.channels.push_back(channel);
    }
    EngineHarness harness(scene, 256);
    const auto insertId = harness.addSideChainProbe(
        1, pluginrack::SideChainSource::Channel, 2, pluginrack::SideChainTap::PreInsert);
    REQUIRE(insertId != 0);
    const auto feed = [&](float level) {
        harness.renderBlock({{std::vector<float>(256, 0.0f), std::vector<float>(256, 0.0f)},
                             {std::vector<float>(256, level), std::vector<float>(256, level)}});
    };

    Window window;
    SideChainBar bar(harness.engine());
    bar.setBounds(0, 0, 700, SideChainBar::kHeight);
    window.page.addAndMakeVisible(bar);
    window.addToDesktop(0);
    feed(0.5f);
    bar.setTarget(harness.engine().getChannels()[0]->inserts[0].get(),
                  SideChainBar::OwnerKind::Channel, 1);

    const auto level = [&bar] {
        for (auto* child : bar.getChildren())
            if (auto* label = dynamic_cast<juce::Label*>(child))
                if (label->getText().startsWith("Key ")) return label->getText();
        return juce::String();
    };
    REQUIRE(level() == "Key -6.0 dB");

    window.page.setVisible(false);
    // Stopped at once, not at the next tick.
    CHECK(level() == "Key -inf");
    feed(1.0f);
    pump();
    CHECK(level() == "Key -inf");

    window.page.setVisible(true);
    pump();
    CHECK(level() == "Key 0.0 dB");
}
