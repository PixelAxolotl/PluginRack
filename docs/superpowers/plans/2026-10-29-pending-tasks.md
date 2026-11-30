# PluginRack Pending Tasks (superseded)

**Status: superseded on 2026-12-01. Kept for history only. Do not act on this file.**

The task list of record is
[`2026-11-30-repo-audit.md`](2026-11-30-repo-audit.md), with the live status in
[`../HANDOFF.md`](../HANDOFF.md).

Everything this file listed has shipped:

- **Make channels renamable** — done. `ChannelStrip` opens a rename dialog on a
  double-click and the name round-trips through the scene codec (restored as
  Tier 2 item 7.16 of the 2026-11-28 audit).
- **Rack UI Tasks 2–7** — done. Rack, Mixer, I/O, Saves, Settings and Patches
  are real, wired views (`AppView` in `app/src/MainComponent.h`); the
  `PlaceholderView` shells and the routing component are gone.
