#include <catch2/catch_test_macros.hpp>

#include "RemoteEditorPolicy.h"

#include <vector>

using remote_editor::Action;
using remote_editor::decide;
using remote_editor::DockState;
using remote_editor::Inputs;
using remote_editor::noteStart;
using remote_editor::warmHostToRetire;

namespace {

Inputs onScreen() {
    Inputs now;
    now.visible = true;
    return now;
}

Inputs loadedAndShown() {
    auto now = onScreen();
    now.ready = true;
    now.shownHere = true;
    return now;
}

} // namespace

TEST_CASE("a cold editor starts, loads and is then shown", "[remote-editor]") {
    DockState dock;
    auto now = onScreen();
    CHECK(decide(dock, now) == Action::start);
    noteStart(dock);

    now.starting = true;
    CHECK(decide(dock, now) == Action::wait);

    now.starting = false;
    now.ready = true;
    CHECK(decide(dock, now) == Action::show);

    now.shownHere = true;
    dock.wasShown = true;
    CHECK(decide(dock, now) == Action::none);
}

TEST_CASE("a warm editor is shown without a start", "[remote-editor]") {
    auto now = onScreen();
    now.ready = true;
    CHECK(decide(DockState{}, now) == Action::show);
}

TEST_CASE("a hidden rack never starts or shows an editor", "[remote-editor]") {
    Inputs now;
    CHECK(decide(DockState{}, now) == Action::none);
    now.starting = true;
    CHECK(decide(DockState{}, now) == Action::none);
    now.starting = false;
    now.ready = true;
    CHECK(decide(DockState{}, now) == Action::none);
    now.shownHere = true;
    CHECK(decide(DockState{}, now) == Action::hide);
}

// The blank bay: an editor parked behind a panel or another tab kept its old
// rectangle, so an unchanged bay read as "already positioned".
TEST_CASE("an editor that was hidden is shown again in an unchanged bay", "[remote-editor]") {
    DockState dock;
    dock.wasShown = true;
    auto now = loadedAndShown();
    now.shownHere = false;
    now.bayMoved = false;
    CHECK(decide(dock, now) == Action::show);
}

TEST_CASE("a moved bay or a plugin resize refits the editor", "[remote-editor]") {
    DockState dock;
    dock.wasShown = true;
    auto now = loadedAndShown();
    CHECK(decide(dock, now) == Action::none);
    now.bayMoved = true;
    CHECK(decide(dock, now) == Action::show);
    now.bayMoved = false;
    now.refitDue = true;
    CHECK(decide(dock, now) == Action::show);
}

TEST_CASE("a failed first load is not retried until the user asks", "[remote-editor]") {
    DockState dock;
    noteStart(dock);
    CHECK(decide(dock, onScreen()) == Action::giveUp);
    CHECK(decide(DockState{}, onScreen()) == Action::start);
}

// An editor that crashes every time it is shown used to restart forever.
TEST_CASE("a crashing editor gets one automatic restart", "[remote-editor]") {
    DockState dock;
    noteStart(dock);
    dock.wasShown = true;
    CHECK(decide(dock, onScreen()) == Action::start);
    noteStart(dock);
    CHECK(decide(dock, onScreen()) == Action::giveUp);
}

TEST_CASE("an editor that refuses to show is not asked every tick", "[remote-editor]") {
    DockState dock;
    dock.failed = true;
    auto now = onScreen();
    now.ready = true;
    CHECK(decide(dock, now) == Action::giveUp);
}

TEST_CASE("no editor starts while its plugin audio is stalled", "[remote-editor]") {
    auto now = onScreen();
    now.audioStalled = true;
    CHECK(decide(DockState{}, now) == Action::blocked);
    now.audioStalled = false;
    CHECK(decide(DockState{}, now) == Action::start);
}

TEST_CASE("warm editors of other strips make room for this strip", "[remote-editor]") {
    // Oldest first. True = belongs to the strip on screen.
    CHECK(warmHostToRetire({false, false, false}, 3, false) == -1);
    CHECK(warmHostToRetire({false, false, false}, 2, false) == 0);
    CHECK(warmHostToRetire({true, false, false}, 2, false) == 1);
    // Preloading never evicts an editor of the same strip...
    CHECK(warmHostToRetire({true, true, true}, 2, false) == -1);
    // ...but the memory budget always wins in the end.
    CHECK(warmHostToRetire({true, true, true}, 2, true) == 0);
    CHECK(warmHostToRetire({}, 0, true) == -1);
}
