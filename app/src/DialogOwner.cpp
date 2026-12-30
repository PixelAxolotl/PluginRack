#include "DialogOwner.h"

namespace dialogs {

#if JUCE_LINUX
namespace {

juce::DocumentWindow* appWindow() {
    const auto usable = [](juce::TopLevelWindow* w) -> juce::DocumentWindow* {
        auto* doc = dynamic_cast<juce::DocumentWindow*>(w);
        return doc != nullptr && doc->isShowing() && doc->isOnDesktop() ? doc : nullptr;
    };
    if (auto* active = usable(juce::TopLevelWindow::getActiveTopLevelWindow())) return active;
    for (int i = 0; i < juce::TopLevelWindow::getNumTopLevelWindows(); ++i)
        if (auto* w = usable(juce::TopLevelWindow::getTopLevelWindow(i))) return w;
    return nullptr;
}

// Holds the pop-up as a native child window of the app: always above it, and
// above an embedded plugin editor. The pop-up cannot be that window itself,
// because TopLevelWindow turns itself back into a free one. Deletes itself with
// the pop-up.
class PopupHost final : public juce::Component, private juce::ComponentListener {
public:
    PopupHost(juce::AlertWindow& alert, juce::DocumentWindow& owner)
        : alert_(alert), owner_(&owner) {
        setOpaque(true);
        addChildComponent(alert);
        fitToAlert();
        addToDesktop(0, owner.getPeer()->getNativeHandle());
        alert.addComponentListener(this);
    }
    ~PopupHost() override { alert_.removeComponentListener(this); }

    void paint(juce::Graphics& g) override {
        g.fillAll(alert_.findColour(juce::AlertWindow::backgroundColourId));
    }

private:
    void fitToAlert() {
        alert_.setTopLeftPosition(0, 0);
        const auto area = owner_ != nullptr ? owner_->getLocalBounds() : getBounds();
        setBounds(alert_.getLocalBounds().withCentre(area.getCentre()));
    }
    void componentMovedOrResized(juce::Component&, bool, bool wasResized) override {
        if (wasResized) fitToAlert();
    }
    void componentVisibilityChanged(juce::Component&) override {
        setVisible(alert_.isVisible());
    }
    void componentBeingDeleted(juce::Component&) override { delete this; }

    juce::AlertWindow& alert_;
    juce::Component::SafePointer<juce::DocumentWindow> owner_;
};

} // namespace

void attachToAppWindow(juce::AlertWindow& alert) {
    auto* owner = appWindow();
    if (owner != nullptr && owner->getPeer() != nullptr) new PopupHost(alert, *owner);
}
#else
void attachToAppWindow(juce::AlertWindow&) {}
#endif

} // namespace dialogs
