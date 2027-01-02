# Product

<!-- impeccable:product-schema 1 -->

## Platform

desktop

Windows 10/11 x64, with an experimental Linux x64 build and macOS kept possible by
the architecture. This is a native JUCE application, not a web surface, so no web or mobile design
language applies.

## Users

Content creators and streamers replacing Voicemeeter. They run a live session —
usually stream or recording in progress — and need hardware inputs, system
playback and other applications routed through their own processing without the
routing model getting in the way.

## Product Purpose

PluginRack is a Voicemeeter-class audio mixer where every input can carry the
user's own VST plugins. It exists because Voicemeeter-style routing otherwise
locks users to a fixed set of built-in effects and a fixed channel layout.

Success is a live VST3 chain hosted in the routing path with low latency: the
user's own plugins, in their own order, on any input, without the mixer
introducing glitches or forcing a restart of the session.

## Positioning

The routing model a Voicemeeter user already knows (many-to-many sends with an
independent level per channel→output cell), combined with genuine VST3 hosting
and an open-ended channel count. A fixed-effect router cannot truthfully copy it,
and a DAW does not offer this routing surface.

## Operating Context

- Windows desktop application, keyboard and mouse, used during live sessions
  where an interruption is audible.
- The engine runs one device clock for the whole app: one sample rate and buffer
  size, negotiated against the devices.
- Sources include hardware capture devices, system loopback, and any third-party
  virtual cable the user picks as a normal device; the scene model reserves
  virtual endpoint kinds but rejects them until a driver ships with the app.
- Sessions are worked on as scenes: channel names, gains, pan, mute/solo, EQ,
  compressor/gate, insert plugin state, routing sends and device choices, saved
  and reloaded as JSON.
- Latency is measured from inside the app (round-trip measurement) and reported
  to the user.
- Repository carries its own spec and status notes under `docs/`; the build and
  test commands live in `docs/superpowers/HANDOFF.md` and in the README.

## Capabilities and Constraints

Confirmed by the implementation and its design spec:

- Seven views, wired and in use: Racks, Mixer, Patches, I/O, Saves, Record and Settings
  (`AppView` in `app/src/MainComponent.h`). There is no separate Routing view.
- Per-strip insert chain of up to 64 VST3 slots, hosted in restricted child
  processes by default (with an `--in-process-dsp` debug fallback), ordered with
  built-in effects.
- Channel processing: six-band EQ with delay, a compressor and a gate, plus
  Multiband Comp, De-esser, and Limiter. The compressor and the gate share one
  `Dynamics` editor and are drawn as one `Dynamics` card with a bypass switch
  each; EQ, Multiband, De-esser, and Limiter keep their own cards with live
  preview thumbnails.
- Mixer controls: input trim, gain, pan, mute, solo, peak metering.
- Many-to-many routing edited per strip: each channel→output cell is a send
  with its own level. Outputs can be added and removed at runtime.
- Mono and stereo channels; mono is upmixed to stereo for processing.
- VST3 only. The host interface follows JUCE's AudioPluginInstance, so a VST2
  build would slot in, but the shipped build has VST2 hosting disabled.
- Real-time constraints are binding: the audio thread must not allocate, and UI
  work must never cost audio. Meter, analyzer and graph meters read from
  lock-free taps.

Terminology in use: `strip`, `insert`, built-in FX (EQ, Dynamics,
Multiband Comp, De-esser, Limiter), `output`, `scene`, `saves`.

Distribution: free software under AGPL-3.0, with Windows installer and portable
packages built by `tools/packaging/` and the release workflow.

Undecided, and not to be invented:

- Pricing.
- If or when a macOS build ships, and when Linux stops being experimental.

## Evidence on Hand

- `docs/superpowers/specs/2026-10-28-pluginrack-design.md` — approved design
  specification: problem, MVP scope, routing model.
- `docs/superpowers/HANDOFF.md` — current status, open items and build commands.
- `docs/superpowers/plans/2026-11-30-repo-audit.md` — the list of open
  work.
- No marketing copy, screenshots, testimonials, benchmarks or brand assets exist
  in the repository. Do not fabricate any.

## Product Principles

1. **Routing is the product.** The Voicemeeter routing model — many-to-many,
   per-cell send level, open-ended inputs and outputs — is the reason the app
   exists; every screen serves it.
2. **The user's plugins are the effects.** Built-in processing is housekeeping
   around a VST3 chain, never a substitute for what the user loaded.
3. **Live means live.** A session is running while it is being edited: no
   blocking work in the audio path, no UI action that interrupts sound.
4. **One session, fully recalled.** Scenes must bring back exactly what was set,
   including plugin state and routing, because losing a live setup is the worst
   failure the product can have.
5. **Power without a manual.** A Voicemeeter user should recognise the mixer
   immediately; depth is added beneath familiar controls, not by inventing a new
   vocabulary.
