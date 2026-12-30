#pragma once

#include <cstddef>
#include <vector>

// Decides what the rack does next with the isolated editor docked in its bay.
//
// Pure rules, no JUCE, so the core suite pins them. RackView::syncRemoteEditor
// is the only caller and the only code that starts, shows or gives up on an
// isolated editor. Starting, tab changes, panels, layouts and the timer used to
// carry their own copy of these rules, and every copy disagreed about whether
// the editor was loading, loaded or on screen.
namespace remote_editor {

enum class Action {
    none,    // nothing to do now
    hide,    // take the window off a rack that is no longer on screen
    start,   // launch the editor process
    wait,    // loading: poll it and say so
    show,    // place it in the bay and reveal it
    blocked, // its plugin's audio is stalled; try again when that heals
    giveUp   // tell the user; only an explicit pick tries again
};

// What this rack has tried since the user picked the editor. Reset by every
// explicit pick, never by a timer or a layout.
struct DockState {
    bool startTried = false;
    bool restartTried = false;
    bool wasShown = false;
    bool failed = false; // the running editor refused to be shown
};

struct Inputs {
    bool visible = false;      // the rack is on screen and no panel owns the bay
    bool starting = false;     // the process exists but cannot take commands yet
    bool ready = false;        // loaded, state restored, alive
    bool shownHere = false;    // revealed, and by this rack
    bool bayMoved = false;     // the bay differs from the last show
    bool refitDue = false;     // the plugin resized itself and the refit is due
    bool audioStalled = false; // the plugin's audio process stopped answering
};

inline Action decide(const DockState& dock, const Inputs& now) noexcept {
    if (!now.visible) return now.shownHere ? Action::hide : Action::none;
    if (dock.failed) return Action::giveUp;
    if (now.starting) return Action::wait;
    if (now.ready)
        return !now.shownHere || now.bayMoved || now.refitDue ? Action::show : Action::none;
    if (now.audioStalled) return Action::blocked;
    // One load per pick, plus one restart for an editor that did work before.
    const bool spent = dock.wasShown ? dock.restartTried : dock.startTried;
    return spent ? Action::giveUp : Action::start;
}

inline void noteStart(DockState& dock) noexcept {
    (dock.wasShown ? dock.restartTried : dock.startTried) = true;
}

// Which warm editor to stop so that at most `limit` remain, or -1 for none.
// `inChain` lists the warm editors oldest first and says which belong to the
// strip on screen. Editors of other strips go first; one of this strip goes
// only with `evictChain`.
inline int warmHostToRetire(const std::vector<bool>& inChain, std::size_t limit,
                            bool evictChain) noexcept {
    if (inChain.size() <= limit) return -1;
    for (std::size_t i = 0; i < inChain.size(); ++i)
        if (!inChain[i]) return static_cast<int>(i);
    return evictChain ? 0 : -1;
}

} // namespace remote_editor
