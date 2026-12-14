# Second Window Tablet Controller — Spec

Date: 2026-12-14
Status: locked (grilling confirmed)

## Goal

Optional second top-level window that behaves like an X32/Wing rack tablet controller: full mirror of the desktop views plus live meters, controlling the same live session. Main window keeps the only audio device. Second window never opens audio.

## Locked decisions

- Both windows free to show any view, both start with own current view. Either racks-locked or free start is allowed because both are free.
- Both windows edit everything, changes sync both ways, last write wins on same-control conflict.
- Exception: scenes are recall-only from second window. Save, Snapshot, store/rename/duplicate/move/delete scene, set-default, and load-save are main-only. Second window's scene selector recalls; its save/snapshot controls are disabled with tooltip.
- Main owns audio. Second window is marked not-main (title suffix + badge), never calls `setRenderActive` / `open` / device restore, reads meters/transport from the same `AudioEngine`.
- Lifecycle is dependent: second closes alone, main close ends app (no audio migration). Close-to-tray keeps current main behavior; second never trays.
- Open via Window menu plus toolbar pop-out button. Window positions remembered in `PropertiesFile`. Single window stays default.
- Implementation is in-process: one process, one `AudioEngine`, second `DocumentWindow` with its own `ViewRouter` + `MixerComponent` + views sharing the same engine reference. No second process, no IPC, no `InterprocessConnection`.
- Sync scope: mix, routes, strips, scenes, transport, device health sync. Selection, focused insert, and current view stay local per window. Meter tickers run per view (existing `MeterTicker` per view pattern).

## Non-goals

- No network tablet, no separate compact strip layout in v1. Second window reuses the same desktop views.
- No peer failover of audio. No second clock election.
- No multi-process sync, no file-watch merge for `scenes/*.json`. Autosave stays main-only.

## Acceptance

- With second window open, moving a fader/mute/solo/pan/trim/send in either window appears in the other without rebuild glitches or closed editors on the untouched window.
- With second window open, only main shows audio-device ownership; closing main quits; closing second keeps audio.
- Second window cannot overwrite a save or scene; attempting shows disabled control, never a write.
