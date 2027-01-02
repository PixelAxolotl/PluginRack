# Performance backlog

Open opportunities found while chasing UI freezes and slow paths. Each entry
says what it would buy and what it costs, so it can be judged later instead of
re-discovered.

Done so far: the 20 s message-thread clock reopen, the 4 Hz autosave retry
loop, the editor-start sleep loop, device-menu driver scans, the per-view
window-capture join, the editor-creation lock window, the 1 ms scene restore
timer, parallel child loading during scene restore (three at once), and the
safety-net capture that ran in one block on the message thread.

## Open

### Per-plugin 30 Hz timers
`app/src/PluginHost.cpp` starts one message-thread timer per child-hosted
plugin (`timerCallback` drains parameter rings and checks IPC state).
Each stops itself once its plugin has no child and no editor, and a tick is
cheap, but the count grows with the rack. One engine-level timer iterating the
hosts would be leaner. Not done: it means changing `PluginHost`'s lifecycle for
no measured gain.

### Latency change rebuilds plans under the audio lock
`AudioEngine::pollPluginLatencyChanges` (`app/src/AudioEngineLatency.cpp`) runs
on the 250 ms timer. When a plugin reports a new latency it rebuilds every render
plan under `stateLock`, which the audio thread needs. Child slots no longer make
a control call here; in-process slots still refresh on the message thread. Rare
by design. A fix would publish the plan swap in one short lock window.

### Playback refresh I/O on the UI thread
`AudioEngine::refreshPlaybackSources` (`app/src/AudioEnginePlayback.cpp`)
runs on the 250 ms timer and checks recorded-track files, opening players when
needed. Cheap when idle, but file I/O on the message thread on a slow or
network drive. Move it to a worker if it ever shows up in a stall.

### Device enumeration TTL
The enumeration snapshot expires after 5 s (`kCacheTtlMs` in `app/src/DeviceStream.cpp`).
UI callers now use the cached getters, but engine paths still rescan
synchronously when stale. A longer TTL or device-change notifications from
JUCE would remove those scans too.

### Tap delay rings are sized for the maximum delay
Every strip output, tap point and bus ring is prepared at
`kMaxTapDelaySamples + block + 2` (`app/src/AudioEngine.cpp`), about 130 KB per
ring at 256 frames, whether or not anything reads it delayed.

## From the 2026-12-10 code review

Still true on 2027-01-02:

- Telemetry sorts the window each tick instead of using a histogram, and bumps
  its sequence with a locked instruction.
- The device cache writes the whole file per open.
- `WavWriter` writes two bytes at a time.
- Scene diff finds routes by linear search.
- Child blocks are interleaved by hand instead of `interleaveSamples`; plugin
  default folders are rebuilt per menu.
- Endpoint-format code is duplicated between `DeviceStream.cpp` and
  `WindowsEndpointFormat.cpp`; an open waits by polling every 50 ms.
- Output mono fold uses per-sample accessors.
- The offline renderer does not disable denormals.
- The core tests build as one target.

Not checked: the other offline-mixer, loopback, render-copy, rack-cleanup and
per-effect ideas (`03-O1` to `03-O4`, `05-O1`, `07-O1`, `08-O2`, `09-O2`,
`09-O3`, `10-O1` to `10-O3`, `01-O1` to `01-O5`, `02-O1` to `02-O4`). The
per-effect processors were largely rewritten for speed after the review.
