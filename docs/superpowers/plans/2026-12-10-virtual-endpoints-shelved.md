# Virtual endpoints — shelved

Date: 2026-12-10
Status: shelved by owner. Do not start until explicitly restarted.

Context: `core/include/pluginrack/Types.h` still defines `SourceKind::VirtualInput` and `OutputKind::VirtualOutput`. `core/src/SceneCodec.cpp` round-trips them. `core/src/SceneValidator.cpp` rejects scenes that carry them with a "planned, not implemented" message. Design lives in `docs/superpowers/specs/2026-12-01-virtual-device-kinds.md`.

Decision: leave the enums, encoder branches, and validator rejection exactly as they are. Implementing needs a signed driver plus installer and schema work, which is out of scope for now.

Restart checklist: signed driver plan, installer and signing path, schema version bump, validator clauses for driver-absent machines, clock rules (virtual outputs follow, never own the clock).
