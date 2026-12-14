# Second-window controller: manual two-window check

Plan Task 4, Step 3 (`docs/superpowers/plans/2026-12-14-second-window-tablet-controller.md`).
Needs Windows with the app built via `tools/build-and-copy.ps1`, at least one input and one output device, and a few channels with an insert or two. Takes about 15 minutes. "Main" is the normal window, "Controller" is the second window (Window menu, or the toolbar Controller button).

Automated cover: `pluginrack_tests "[second-window],[second-window-sync],[second-window-guard],[second-window-pin],[second-window-racks-only],[second-window-peer]"` pins the decision rules (pin, racks-only, peer fan-out, save guards). It cannot see real windows, so everything below is what is left.

Mark each line Pass / Fail and note anything odd.

## A. Open, close, lifecycle
1. Open the controller. Title ends "Controller (not-main)". [ ]
2. Click Controller again, or use the Window menu entry. No second window appears; the existing one is focused. [ ]
3. Close the controller. Audio keeps running and meters keep moving in main. Main's open insert editor is untouched. [ ]
4. Reopen it. It returns at its last position and size. [ ]
5. With the controller open, close main. The whole app quits. [ ]
6. With close-to-tray on, closing the controller does not tray; closing main does tray as before. [ ]

## B. Peer sync (both directions, repeat each step from the other window)
1. Drag a fader in one window. The other follows within about a second, and the audio changes once. [ ]
2. Drag the same fader in both windows alternately. Last write wins, no jump or flicker, and the windows agree afterwards. [ ]
3. Mute, solo, pan and trim: each shows on the other window. [ ]
4. Hold a fader in one window while moving it in the other. The held fader is not yanked from under the mouse; it converges after release. [ ]
5. Type a value into a gain box in one window while the other window moves it. The typed text is not overwritten mid-edit. [ ]
6. Rack header (gain, trim, pan, mute, solo) follows too, not just mixer strips. [ ]
7. Add and remove an insert; reorder inserts. Both windows update and no editor closes on the window you did not touch. [ ]
8. Add, remove and rename a channel or output strip on the I/O page. No crash on the other window (this was the 14 Dec freed-channel crash). [ ]
9. Recall a scene from the controller. Both windows update, and the selector and dirty marker agree. [ ]
10. Selection and current view stay local: picking a channel or tab in the controller does not change the view in main. [ ]

## C. Save guards on the controller
1. Save and Snapshot buttons are disabled. [ ]
2. In the Saves view (if reachable), rename, delete, set-default, duplicate and move scene all refuse with "Scenes save on the main window." and no file changes. [ ]
3. Loading a whole save refuses on the controller; scene recall works. [ ]
4. Make changes and wait for autosave. `last.json` is written once per interval, by main only. [ ]

## D. Pin (controller rack)
1. In main Mixer, click channel 1; controller rack follows. [ ]
2. Right-click the controller rack name: menu offers "Pin rack to this channel" and "Rename...". Pin it. Header shows "- pinned". [ ]
3. In main, click channel 2, then 3. The controller rack stays on channel 1. [ ]
4. In main, double-click a strip or an insert. In normal mode the controller still stays pinned. [ ]
5. Right-click the name again: "Unpin rack". Header loses "- pinned", and the next main pick is followed. [ ]
6. Pin, then click the controller's own channel selector or a strip on the already-selected channel. Pin releases and the header suffix disappears immediately. [ ]
7. Pin, then delete that channel in main. The controller falls back to another channel with no pin and no stuck "- pinned" on an empty page. [ ]
8. Right-click on the main window's rack name only renames (no pin menu). [ ]

## E. Racks-only mode
1. Right-click the controller's Racks tab. The tab fills blue, the other tabs hide, tooltip says right-click to release. [ ]
2. Main's Racks tab is disabled with the "Racks live on the controller" note. If main was on Racks, it moves to Mixer. [ ]
3. In main Mixer or I/O, double-click a strip. The controller rack opens that channel; main stays put. [ ]
4. Double-click a VST insert in main. The controller rack opens and docks that editor. [ ]
5. With the controller pinned to channel 1, the same double-click still retargets it (explicit open beats pin), while a plain click in main does not. [ ]
6. The in-rack Mixer button is hidden and mute/solo fill its row. [ ]
7. Right-click the Racks tab again. Tabs return, main's Racks tab unlocks, the Mixer button is back. [ ]
8. Turn racks-only on, then close the controller. Main's Racks tab is usable again. [ ]
9. Turn it on, close and reopen the controller. It starts in normal mode with Racks not doubly claimed. [ ]

## F. Exclusivity
1. Main on Racks: the controller's Racks tab is locked. [ ]
2. Open the controller while main is on Racks. The controller starts on Mixer, not Racks. [ ]
3. Mixer, I/O and Patches can show in both windows at once. [ ]

Record the date, build, and any failing line numbers in the PR description.
