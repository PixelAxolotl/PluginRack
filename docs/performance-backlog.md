# Performance backlog

Open opportunities found while chasing UI freezes and slow paths. Each entry
says what it would buy and what it costs, so it can be judged later instead of
re-discovered.

Done so far: the 20 s message-thread clock reopen, the 4 Hz autosave retry
loop, the editor-start sleep loop, device-menu driver scans, the per-view
window-capture join, the editor-creation lock window, and the 1 ms scene
restore timer.

## Open

### Per-plugin 30 Hz timers
`app/src/PluginHost.cpp:630` starts one message-thread timer per child-hosted
plugin (`timerCallback` at `:641` drains parameter rings and checks IPC state).
Each stops itself once its plugin has no child and no editor, and a tick is
cheap, but the count grows with the rack. One engine-level timer iterating the
hosts would be leaner. Not done: it means changing `PluginHost`'s lifecycle for
no measured gain.

### Latency poll can block on child IPC
`AudioEngine::pollPluginLatencyChanges` (`app/src/AudioEngineLatency.cpp:421`)
runs on the 250 ms timer. When a plugin reports a new latency it does a bounded
child control call on the message thread, then rebuilds every render plan under
`stateLock` (which the audio thread needs). Rare by design. A fix would batch
the queries on a worker and publish the plan swap in one short lock window.

### Parallel child hosts during scene restore
`AudioEngineScene.cpp` loads one plugin per timer turn. The child processes are
independent, so starting two or three at once (capped) would cut a large
scene's load time from sum to max. In the 2026-12-22 log six plugins took
1.4 s, with one plugin alone at 870 ms. Not done: the staged handshake
(`restoreJob_->loading`) is single-slot and carefully ordered; making it a small
pool is a real restructure and needs a test that measures it.

### Deep safety-net capture
`MainComponent::checkFullSceneSafetyNet` runs a full plugin-state capture every
tenth 30 s pass (5 minutes) on the message thread - up to the 2 s capture
budget. It could use the same staged capture as autosave now does, at the cost
of one more in-flight state.

### Playback refresh I/O on the UI thread
`AudioEngine::refreshPlaybackSources` (`app/src/AudioEnginePlayback.cpp:293`)
runs on the 250 ms timer and checks recorded-track files, opening players when
needed. Cheap when idle, but file I/O on the message thread on a slow or
network drive. Move it to a worker if it ever shows up in a stall.

### Device enumeration TTL
The enumeration snapshot expires after 5 s (`app/src/DeviceStream.cpp:760`).
UI callers now use the cached getters, but engine paths still rescan
synchronously when stale. A longer TTL or device-change notifications from
JUCE would remove those scans too.
