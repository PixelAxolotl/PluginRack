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

} // namespace second_window
