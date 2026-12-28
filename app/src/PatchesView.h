#pragma once

#include <JuceHeader.h>

#include <set>

#include "AudioEngine.h"
#include "PageHeader.h"
#include "SafetyStatus.h"
#include "Theme.h"

// Patches tab: inputs down the left, buses in the middle, outputs down the
// right, and a dashed curved cable for every active send (gain above -60 dB).
// An input expands into a card listing every tap point (Input, each chain
// item, Output); dragging from a socket onto a bus or output creates that
// connection at its tap. Right-clicking a cable removes it.
class PatchesView final : public juce::Component {
public:
    explicit PatchesView(AudioEngine& engine);

    void resized() override;
    void paint(juce::Graphics& g) override;
    void lookAndFeelChanged() override;
    void rebuild();
    void refreshWarnings(const pluginrack::SafetyWarnings& warnings);

    // Fired after a cable drop or deletion commits to the engine, so the
    // host can refresh mirrored views (the peer window's patch map goes
    // stale otherwise: this view rebuilds only itself).
    std::function<void()> onPatchesChanged;

    // Cable clearance: how far the S-curve's handles dip to clear the cards
    // between its ports. Whole boxes count as no-go; only the 24px around
    // each port is excused, so the curve can leave its own card.
    float cableBow(juce::Point<float> from, juce::Point<float> to) const;
    // Handle placement for the sweep: sources exit right, landings enter
    // from the left — except a landing on a right-edge port, which is
    // entered from the right instead of threaded through its own card.
    void cableHandles(juce::Point<float> from, juce::Point<float> to,
                      float* c1x, float* c2x) const;

private:
    // Selection state. id = 0 means nothing selected; the id is the
    // stable Node id so rebuild() cannot retarget the selection.
    struct Selection {
        enum class Kind { Input, Bus, Output };
        Kind kind = Kind::Input;
        std::uint32_t id = 0;
    };

    struct Socket {
        pluginrack::Tap tap;
        juce::Point<int> pos;
        juce::String label;
    };

    struct Node {
        std::uint32_t id = 0;
        juce::String name;
        float hue = 0.0f;
        juce::Point<int> port;   // right-edge socket
        juce::Point<int> portIn; // left-edge socket (buses only)
        juce::Rectangle<int> box;
        std::vector<Socket> sockets;
        // Per-row landing pads on the left edge (buses and outputs only):
        // dropping a cable here sets the patch's destTap to that row.
        // Outputs share their sockets' positions; buses mirror them left.
        std::vector<Socket> destSockets;
        bool expanded = false;
    };

    // Scrollable canvas: the header stays fixed while rows scroll.
    class PatchCanvas final : public juce::Component {
    public:
        explicit PatchCanvas(PatchesView& ownerIn) : owner(ownerIn) {}
        void paint(juce::Graphics& g) override { owner.paintCanvas(g); }
        void mouseDown(const juce::MouseEvent& e) override { owner.canvasMouseDown(e); }
        void mouseDrag(const juce::MouseEvent& e) override { owner.canvasMouseDrag(e); }
        void mouseUp(const juce::MouseEvent& e) override { owner.canvasMouseUp(e); }

    private:
        PatchesView& owner;
    };

    // Viewport that re-runs the keep-in-view check on scroll: scrolling can
    // bring the nudged card's home back into view (or take it out again).
    class PatchViewport final : public juce::Viewport {
    public:
        explicit PatchViewport(PatchesView& ownerIn) : owner(ownerIn) {}
        void visibleAreaChanged(const juce::Rectangle<int>&) override;

    private:
        PatchesView& owner;
    };

    struct Cable {
        enum class Kind { InputToOutput, InputToBus, BusToOutput, BusToBus };
        Kind kind = Kind::InputToOutput;
        int from = 0;
        int to = 0;
        pluginrack::Tap tap;
        // Landing row on the destination strip (Input = the legacy sum).
        pluginrack::Tap destTap;
        juce::Colour colour;
    };

    void paintCanvas(juce::Graphics& g);
    void canvasMouseDown(const juce::MouseEvent& e);
    void canvasMouseDrag(const juce::MouseEvent& e);
    void canvasMouseUp(const juce::MouseEvent& e);
    void paintInputCard(juce::Graphics& g, const Node& node, bool selected,
                        Selection::Kind column, bool dimmed);
    void paintDestSockets(juce::Graphics& g, const Node& node, bool dimmed);
    juce::Point<int> sourcePoint(const Cable& cable) const;
    juce::Point<int> socketPoint(const Node& node, const pluginrack::Tap& tap) const;
    juce::Point<int> destPoint(const Cable& cable) const;
    juce::Point<int> destSocketPoint(const Node& node, const pluginrack::Tap& tap) const;
    // One resolver for the preview magnet, the drop, and the painted
    // endpoint: the tap a pointer position lands and the anchor the cable
    // paints from. Outputs claim before buses (as the drop always has); the
    // magnet, the commit, and the paint can never disagree again. A collapsed
    // card always anchors its input edge — even a right-port drop lands the
    // legacy sum and paints from the left.
    struct DropTarget {
        bool valid = false;
        bool toBus = false;
        int index = -1;
        pluginrack::Tap destTap{pluginrack::Tap::Kind::Input};
        juce::Point<int> anchor;
    };
    DropTarget resolveDropTarget(juce::Point<int> pos, bool fromBus,
                                std::uint32_t sourceId) const;
    void deleteCable(const Cable& cable);
    void updateStatusText();
    void updateLayout();
    int selectedIndex() const;

    AudioEngine& audioEngine;
    PageHeader header{"Patches"};
    SafetyWarningBar warningBar;
    PatchViewport canvasViewport{*this};
    PatchCanvas canvasContent{*this};
    std::vector<Node> inputs;
    std::vector<Node> buses;
    std::vector<Node> outputs;
    std::vector<Cable> cables;
    Selection selection;
    // Any number of cards can be open at once, one set per column. Members
    // are strip ids, so a card stays with its strip when the column changes;
    // rebuild() drops the ids that are gone.
    std::set<std::uint32_t> expandedInputs;
    std::set<std::uint32_t> expandedBuses;
    std::set<std::uint32_t> expandedOutputs;
    bool dragging = false;
    bool dragFromBus = false;
    int dragIndex = -1;
    int dragSocket = -1;
    juce::Point<int> dragPos;
    // Where each bus was dropped (canvas x/y of its top-left edge). Patches
    // is a canvas, so a bus stays where it is put — overlapping allowed.
    std::map<std::uint32_t, int> busY;
    std::map<std::uint32_t, int> busX;
    bool draggingBus = false;
    int dragBusIndex = -1;
    int dragBusGrabOffset = 0;
    int dragBusGrabOffsetX = 0;
    // The last-touched bus: the only card the keep-in-view nudge may shift.
    // Display-only — busX/busY keep the home spot, so collapse, scroll-back
    // or resize restores it for free.
    std::uint32_t keepVisibleBusId = 0;
    // Clamps a bus left edge into the middle-50% band; parks at center when
    // the canvas is too narrow for a band.
    int clampedBusX(int x) const;
    // A bus press becomes a move only past a few px (Q3-A): a plain click
    // keeps click behavior instead of microscrolling the card.
    bool dragBusMoved = false;
    juce::Point<int> dragBusPressPos;
    // Re-entry guard: setSize can toggle the scrollbar, which fires
    // visibleAreaChanged synchronously back into updateLayout. The nested
    // call returns immediately; the outer pass finishes with final sizes.
    bool inUpdateLayout = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PatchesView)
};
