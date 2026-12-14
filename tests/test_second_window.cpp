#include <catch2/catch_test_macros.hpp>

#include "SecondWindowPolicy.h"

TEST_CASE("second window is not-main and single-open", "[second-window]") {
  CHECK(second_window::isMainWindow(true) == true);
  CHECK(second_window::isMainWindow(false) == false);
  CHECK(second_window::canOpenSecond(/*alreadyOpen=*/false) == true);
  CHECK(second_window::canOpenSecond(/*alreadyOpen=*/true) == false);
}

TEST_CASE("selection stays local, structure fans out", "[second-window-sync]") {
  CHECK(second_window::shouldFanOutStructure() == true);
  CHECK(second_window::shouldMirrorSelection() == false);
}

TEST_CASE("controller cannot overwrite saves", "[second-window-guard]") {
  CHECK(second_window::canWriteFrom(true) == true);
  CHECK(second_window::canWriteFrom(false) == false);
  CHECK(second_window::canAutosaveFrom(true) == true);
  CHECK(second_window::canAutosaveFrom(false) == false);
}

TEST_CASE("controller cannot load saves", "[second-window-guard]") {
  CHECK(second_window::canLoadSaveFrom(true) == true);
  CHECK(second_window::canLoadSaveFrom(false) == false);
}

// ---- Right-click pin on the controller rack --------------------------------

TEST_CASE("pin toggles only when enabled and a channel is selected", "[second-window-pin]") {
  second_window::RackPin main; // pinning disabled: main-window racks
  CHECK_FALSE(main.toggle(true));
  CHECK_FALSE(main.pinned);

  second_window::RackPin pin;
  pin.enabled = true;
  CHECK_FALSE(pin.toggle(/*hasSelection=*/false));
  CHECK_FALSE(pin.pinned);
  CHECK(pin.toggle(true));
  CHECK(pin.pinned);
  CHECK(pin.toggle(true)); // second right-click releases
  CHECK_FALSE(pin.pinned);
}

TEST_CASE("pinned rack blocks the main window's mirrored picks", "[second-window-pin]") {
  second_window::RackPin pin;
  pin.enabled = true;
  CHECK(second_window::shouldFollowMirroredPick(true, pin.blocksMirroredPick()));
  pin.toggle(true);
  CHECK_FALSE(second_window::shouldFollowMirroredPick(true, pin.blocksMirroredPick()));
  CHECK_FALSE(second_window::shouldFollowMirroredPick(false, false)); // no peer
}

TEST_CASE("local navigation releases the pin, even on the same channel", "[second-window-pin]") {
  second_window::RackPin pin;
  pin.enabled = true;
  pin.toggle(true);
  CHECK(pin.onLocalSelect()); // true: header must drop the stale "- pinned"
  CHECK_FALSE(pin.pinned);
  CHECK_FALSE(pin.onLocalSelect()); // nothing to refresh when not pinned
}

TEST_CASE("pin does not survive the strip being removed", "[second-window-pin]") {
  second_window::RackPin pin;
  pin.enabled = true;
  pin.toggle(true);
  pin.onFallback();
  CHECK_FALSE(pin.pinned);

  pin.toggle(true);
  pin.onChannelMissing();
  CHECK_FALSE(pin.pinned);
  CHECK(pin.enabled); // pinning itself stays available
}

// ---- Racks-only mode -------------------------------------------------------

TEST_CASE("racks-only: main window loses Racks, controller keeps it", "[second-window-racks-only]") {
  CHECK(second_window::mainMayShowRacks(false));
  CHECK_FALSE(second_window::mainMayShowRacks(true));
}

TEST_CASE("racks-only: main-side rack jumps redirect to the controller", "[second-window-racks-only]") {
  CHECK(second_window::shouldRedirectRackJump(true, true));
  CHECK_FALSE(second_window::shouldRedirectRackJump(false, true)); // normal mode
  CHECK_FALSE(second_window::shouldRedirectRackJump(true, false)); // controller closed
}

TEST_CASE("racks-only: in-rack Mixer jump is hidden", "[second-window-racks-only]") {
  CHECK(second_window::mixerJumpVisible(true, false));
  CHECK_FALSE(second_window::mixerJumpVisible(true, true));
  CHECK_FALSE(second_window::mixerJumpVisible(false, false)); // no chain
}

TEST_CASE("racks is exclusive: only both-on-Racks conflicts", "[second-window-racks-only]") {
  CHECK(second_window::racksConflict(true, true));
  CHECK_FALSE(second_window::racksConflict(true, false));
  CHECK_FALSE(second_window::racksConflict(false, true));
  CHECK_FALSE(second_window::racksConflict(false, false));
}

TEST_CASE("racks-only never produces a Racks conflict", "[second-window-racks-only]") {
  // Main asks for Racks in every way it can; racks-only mode bumps it off.
  const bool mainOnRacks = true && second_window::mainMayShowRacks(/*racksOnly=*/true);
  CHECK_FALSE(mainOnRacks);
  CHECK_FALSE(second_window::racksConflict(/*controllerOnRack=*/true, mainOnRacks));
}

TEST_CASE("pin beats passive follow but not an explicit racks-only jump", "[second-window-racks-only]") {
  second_window::RackPin pin;
  pin.enabled = true;
  pin.toggle(true);
  // Passive mirrored pick: blocked by the pin.
  CHECK_FALSE(second_window::shouldFollowMirroredPick(true, pin.blocksMirroredPick()));
  // Explicit main-side jump: redirect is decided without consulting the pin.
  CHECK(second_window::shouldRedirectRackJump(true, true));
}

// ---- Peer sync -------------------------------------------------------------

TEST_CASE("peer fan-out needs a peer and does not bounce back", "[second-window-peer]") {
  CHECK_FALSE(second_window::shouldFanOutToPeer(false, false)); // single window
  CHECK(second_window::shouldFanOutToPeer(true, false));
  CHECK_FALSE(second_window::shouldFanOutToPeer(true, true)); // peer-initiated refresh
}

TEST_CASE("control convergence leaves dragged or typed controls alone", "[second-window-peer]") {
  CHECK(second_window::shouldFollowEngineValue(false, false));
  CHECK_FALSE(second_window::shouldFollowEngineValue(true, false));
  CHECK_FALSE(second_window::shouldFollowEngineValue(false, true));
  CHECK_FALSE(second_window::shouldFollowEngineValue(true, true));
}

TEST_CASE("peer refresh round trip terminates after one hop", "[second-window-peer]") {
  // Model of refreshViews -> peer->refreshViewsFromPeer -> refreshViews:
  // the guard flag set by the peer stops the second hop.
  int hops = 0;
  struct Win { bool refreshing = false; };
  Win a, b;
  auto refresh = [&](auto& self, Win& me, Win& other) -> void {
    ++hops;
    if (second_window::shouldFanOutToPeer(true, me.refreshing)) {
      other.refreshing = true;
      self(self, other, me);
      other.refreshing = false;
    }
  };
  refresh(refresh, a, b);
  CHECK(hops == 2);
}
