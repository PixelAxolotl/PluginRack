# Virtual input and output endpoint kinds

Status: **pending — designed, not implemented.**
Date: 2026-12-01
Tracked as §1.1 of `../plans/2026-11-30-repo-audit.md`.

## Where the code stands

`core/include/pluginrack/Types.h` defines `SourceKind::VirtualInput` and
`OutputKind::VirtualOutput`. `core/src/SceneCodec.cpp` round-trips both.
`core/src/SceneValidator.cpp` rejects any scene that carries either, with
"virtual endpoints are planned but not implemented yet", and
`tests/test_scene_validator.cpp` pins that rejection.

So the schema can express something the product cannot do. Every scene that
tries it fails to load, deliberately.

## Why they are not simply deleted

PluginRack replaces Voicemeeter, whose core promise is feeding other
applications: an output that another app records from, and an input that another
app plays into. Today that works only through a third-party virtual cable, which
the README documents. A first-party endpoint is the real feature, and the enum
values are the hook it will hang on.

Deleting them would mean re-introducing a schema change later and dealing with
saves written in the meantime. Keeping them costs one rejection branch and one
clear error message.

## What implementing it would require

1. **A capture endpoint.** A virtual input is a device other applications *play
   into*. That is a WDM/ASIO driver supplied with the installer (a signed kernel
   or user-mode audio driver), not something the JUCE app can create at runtime
   by itself. `WasapiLoopbackCapture.cpp` is the closest existing code and is a
   different thing: it taps the *default playback endpoint* from the host side
   and never appears as a device to other applications.
2. **A playback endpoint.** A virtual output is a device other applications
   *record from*. Same driver, the other direction.
3. **Installer and signing.** Shipping a driver needs an installer, signing, and
   an uninstall path. That is the same undecided distribution model PRODUCT.md
   lists as open.
4. **Schema work.** `kSchemaVersion` bump, defaults for the new fields, and
   validator clauses that accept the kinds only when the driver is present. A
   scene carrying a virtual endpoint should load on a machine without the
   driver, with the device reported as missing, not rejected outright.
5. **Clock rules.** A virtual output must be explicit about whether it can own
   the clock. The safe answer is no: it follows, like loopback capture.

## Decision

Until a signed driver ships, the enum values stay, the encoder keeps
round-tripping them, and the validator keeps rejecting scenes that use them,
with a message that says the feature is planned rather than broken. The README
states the third-party-cable workaround so the capability is not simply absent
from the user's view.

Revisit when distribution is decided; at that point this design names the work
in order.
