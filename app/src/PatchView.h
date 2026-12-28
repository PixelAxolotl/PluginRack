#pragma once

// It follows the Patches tab (PatchesView): cards with sockets,
// dashed curved cables, drag from a socket onto a card, right-click a cable
// to remove it.

#include <JuceHeader.h>

#include <cstdint>
#include <functional>
#include <vector>

#include <map>

#include "AudioEngine.h"
#include "DiskScan.h"
#include "Theme.h"

// What the Playback page needs to know from a take's folder.
struct PatchTakeContents {
    juce::File folder;
    bool exists = false;
    juce::Array<juce::File> files;
    juce::StringArray titles;                  // one per file
    std::map<juce::String, juce::File> played; // channel's file -> its track
    juce::String signature;                    // changes when the folder does
};

// The Record tab's patch bay. Two pages:
//   Record     strips -> "Record into take": drag a strip onto the recorder to
//              arm it; click its file row to rename the file it records to.
//   Playback   the files of one take -> channels: drag a file onto a channel
//              to play it there; removing the cable brings the live input back.
// Nothing is stored here: arm flags, record names (saved with the scene) and a
// channel's playback file all live in the engine.
class PatchView final : public juce::Component, private juce::Timer {
public:
    explicit PatchView(AudioEngine& engine);
    ~PatchView() override;

    // Opens the Playback page on a take (the host shows this view first).
    void showPlayback(const juce::File& takeFolder);
    // Shows what has changed; the timer calls it while the view is showing.
    void catchUp();
    // Fired when the user closes the bay with its own Close button.
    std::function<void()> onClose;

    void resized() override;
    void paint(juce::Graphics& g) override;
    void visibilityChanged() override;
    void lookAndFeelChanged() override;

private:
    enum class Page { Record, Playback };

    struct Card {
        juce::String title;
        juce::String subtitle;
        float hue = 0.0f;
        bool useHue = true;
        bool connected = false;
        std::uint32_t id = 0;
        pluginrack::RecordSourceKind kind = pluginrack::RecordSourceKind::Channel;
        juce::String recordName; // Record page: the strip's current patch name
        juce::File file;         // Playback page: the take file
        juce::Rectangle<int> box;
        juce::Point<int> port;    // right-edge socket (left column)
        juce::Point<int> landing; // left-edge socket (right column)
    };
    struct Cable {
        int from = 0; // index in leftCards
        int to = 0;   // index in rightCards
    };

    class Canvas final : public juce::Component {
    public:
        explicit Canvas(PatchView& ownerIn) : owner(ownerIn) {}
        void paint(juce::Graphics& g) override { owner.paintCanvas(g); }
        void mouseDown(const juce::MouseEvent& e) override { owner.canvasMouseDown(e); }
        void mouseDrag(const juce::MouseEvent& e) override { owner.canvasMouseDrag(e); }
        void mouseUp(const juce::MouseEvent& e) override { owner.canvasMouseUp(e); }

    private:
        PatchView& owner;
    };

    void timerCallback() override;
    void rebuild();
    void updateLayout();
    void setPage(Page newPage);
    juce::String computeSignature() const;
    void readTake();
    juce::Array<juce::File> listTakes(const PatchTakeContents& contents) const;
    void paintCanvas(juce::Graphics& g);
    void paintCard(juce::Graphics& g, const Card& card, bool leftColumn);
    void canvasMouseDown(const juce::MouseEvent& e);
    void canvasMouseDrag(const juce::MouseEvent& e);
    void canvasMouseUp(const juce::MouseEvent& e);
    void removeCable(const Cable& cable);
    void commitDrop(int fromIndex, juce::Point<int> pos);
    void promptRecordName(const Card& card);
    juce::Point<float> cableStart(const Cable& cable) const;
    juce::Point<float> cableEnd(const Cable& cable) const;

    AudioEngine& audioEngine;

    Page page = Page::Record;
    juce::TextButton recordPageButton{"Record"};
    juce::TextButton playbackPageButton{"Playback"};
    juce::TextButton closeButton{"Close"};
    juce::ComboBox takeCombo;
    juce::Label hintLabel;
    juce::Viewport viewport;
    Canvas canvas{*this};

    juce::Array<juce::File> takes;
    juce::File selectedTake;
    std::vector<Card> leftCards;
    std::vector<Card> rightCards;
    std::vector<Cable> cables;
    juce::Rectangle<int> leftCaption;
    juce::Rectangle<int> rightCaption;
    juce::Rectangle<int> recorderPanel;
    juce::String leftCaptionText;
    juce::String rightCaptionText;
    juce::String emptyText;
    juce::String signature;
    juce::String takeSignature;
    int takePollTicks = 0;
    bool resting = false; // ticks passed while nothing was showing
    DiskScan<PatchTakeContents> takeScan;

    bool dragging = false;
    int dragIndex = -1;
    juce::Point<int> dragPos;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PatchView)
};
