#pragma once

// Pure window-role policy for the optional second window (tablet controller).
// No JUCE dependency so the core suite pins it: the UI shell in Main.cpp and
// the fan-out in MainComponent.cpp implement what these predicates decide.
namespace second_window {

// True only for the main window. The controller window passes false.
inline bool isMainWindow(bool isMain) noexcept {
  return isMain;
}

// Opening the controller is idempotent: allowed only when none is open.
inline bool canOpenSecond(bool alreadyOpen) noexcept {
  return !alreadyOpen;
}

// Scene/save writes (save, snapshot, store/rename/delete scene, default
// scene, load-save) are main-only. Recall stays enabled on both windows.
inline bool canWriteFrom(bool isMain) noexcept {
  return isMain;
}

// Autosave (pollSceneChanges/autosaveIfChanged) runs on the main
// MainComponent timer only, so last.json has a single writer.
inline bool canAutosaveFrom(bool isMain) noexcept {
  return isMain;
}

// Full save loads reopen devices and replace the rig's identity, so they
// are main-only like writes. Scene recall (mix-only, devices carried from
// the live rig) stays enabled on both windows.
inline bool canLoadSaveFrom(bool isMain) noexcept {
  return isMain;
}

// Structure changes (mix, routes, strips, scenes, transport, device health)
// fan out to both windows; selection, focused insert and current view stay
// local to each window's own views.
inline bool shouldFanOutStructure() noexcept {
  return true;
}

inline bool shouldMirrorSelection() noexcept {
  return false;
}

// ---- Controller pin, racks-only mode and peer-sync rules -------------------
// Pure decisions behind RackView / MainComponent so the core suite can pin
// them without JUCE. The UI code calls these; it holds no second copy.

// Right-click pin on the controller rack: locks it to one channel so the main
// window's mirrored picks stop retargeting it.
struct RackPin {
  bool enabled = false; // controller racks only
  bool pinned = false;

  // Right-click gesture. Needs pinning enabled and a selected channel.
  // Returns true when the state flipped (caller refreshes the header).
  bool toggle(bool hasSelection) noexcept {
    if (!enabled || !hasSelection) return false;
    pinned = !pinned;
    return true;
  }
  // Any local navigation takes over, even a click on the already-selected
  // channel. Returns true when a pin was released (header suffix is stale).
  bool onLocalSelect() noexcept {
    const bool was = pinned;
    pinned = false;
    return was;
  }
  // The pinned strip was removed and selection fell back to another one.
  void onFallback() noexcept { pinned = false; }
  // Header backstop: pinned to a channel the engine no longer knows.
  void onChannelMissing() noexcept { pinned = false; }
  // Main-window picks are not allowed to retarget a pinned rack.
  bool blocksMirroredPick() const noexcept { return pinned; }
};

// Main window picks a channel: the controller rack follows unless pinned.
inline bool shouldFollowMirroredPick(bool hasPeer, bool peerPinned) noexcept {
  return hasPeer && !peerPinned;
}

// Racks renders in one window at a time.
inline bool racksConflict(bool controllerOnRack, bool mainOnRack) noexcept {
  return controllerOnRack && mainOnRack;
}

// Racks-only mode: the main window has no Racks view.
inline bool mainMayShowRacks(bool racksOnly) noexcept { return !racksOnly; }

// Racks-only mode: a main-side double-click / dock jump opens on the
// controller's rack (an explicit open overrides a pin).
inline bool shouldRedirectRackJump(bool racksOnly, bool hasPeer) noexcept {
  return racksOnly && hasPeer;
}

// In-rack "Mixer" jump hides in racks-only mode (it would leave Racks).
inline bool mixerJumpVisible(bool hasChain, bool racksOnly) noexcept {
  return hasChain && !racksOnly;
}

// Peer fan-out: skipped without a peer, and while already refreshing on
// behalf of the peer (stops the call bouncing back).
inline bool shouldFanOutToPeer(bool hasPeer, bool refreshingPeer) noexcept {
  return hasPeer && !refreshingPeer;
}

// 4 Hz control convergence leaves a control being dragged or typed into alone.
inline bool shouldFollowEngineValue(bool mouseDown, bool textEditing) noexcept {
  return !mouseDown && !textEditing;
}

} // namespace second_window
