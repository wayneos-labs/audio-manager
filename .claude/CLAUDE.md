# audio-manager

Modern TUI audio mixer for Ubuntu that handles all PC sound settings. Sibling of `../bluetooth-manager` — keep the same stack, structure, UI look, keys, tray mode and code style; reuse its code where possible.

## Features (all of them)
- System: default output/input, master volume (>100% boost), mute, balance / per-channel volume, live peak meters
- Per app: playback + recording streams — volume, mute, balance, move to another device, remember per app
- Devices: sinks, sources, monitors; card profiles (e.g. A2DP/HFP, HDMI, analog), ports (speaker/headphone/mic jack), hotplug auto-switch
- PipeWire settings: sample rate, quantum/latency (`pw-metadata`), virtual devices: combined sink, loopback, noise suppression / echo cancel, equalizer (filter-chain)
- Event/notification sound volume; profiles/presets save+restore

## Stack
- C17, CMake (CLion project)
- Audio: libpulse async API on pipewire-pulse (`libpulse-dev`, `libpulse-mainloop-glib` → GLib loop), `pa_context_subscribe` for events, peak-detect streams for meters — no `pactl` output parsing; `pw-metadata`/`pw-dump` only for PipeWire-only settings (rate, quantum)
- UI: notcurses (`libnotcurses-dev`) · Event loop: GLib main loop
- `--tray` background mode + `gnome-shell-extension/`, like bluetooth-manager

## Target system
Ubuntu 24.04, PipeWire 1.0.5

## Build
cmake -B build && cmake --build build
./build/audio-manager            # TUI;  --tray for background indicator

## Layout (src/)
- `audio.c` libpulse model (context, subscribe, per-kind entry lists, auto-reconnect)
- `preset.c` presets in `~/.config/audio-manager/presets.ini` (defaults, device volume/mute/balance/port, card profiles; profiles first, rest after 1.5 s)
- `smart.c` automation shared by TUI and tray (hotplug auto-switch, per-app memory, default for new virtual devices)
- `tray.c` `--tray` background mode (pauses automation while TUI owns `…UI` bus name, no meters) · D-Bus iface `io.github.audio_manager.Tray` used by `gnome-shell-extension/` (own mixer icon `audio-manager[-muted]-symbolic`, left/right/middle click, scroll = volume)
- System sounds = playback pseudo-entry `AU_EVENT_INDEX` backed by ext-stream-restore `sink-input-by-media-role:event`; pipewire-pulse returns stale data right after a write → re-read after 300 ms
- `wp.c` aliases → WirePlumber 0.4 Lua rules (`~/.config/wireplumber/{main,bluetooth}.lua.d/51-audio-manager.lua`); `wp_restart()` restarts wireplumber and re-sets the previous defaults (a WP restart can pick other ones)
- `eq.c` 10-band EQ: filter-chain conf in `~/.config/pipewire/filter-chain.conf.d/` run by `filter-chain.service` (restart only affects filters); live gains via one serialized `pw-cli set-param am_eq Props` with all bands (parallel calls raced); own streams `am_*` hidden; changes while filter-chain restarts are re-sent when the EQ sink appears (`eq_sink_ready` from smart.c); graph = L/R band chains (bL*/bR*) → swh-plugins `fast_lookahead_limiter_1913` (LADSPA, optional dep, installed)
- `pw.c` virtual devices persisted as `pulse.cmd` in `~/.config/pipewire/pipewire-pulse.conf.d/50-audio-manager.conf`; PipeWire clock settings: runtime via `pw-metadata -n settings` (force-rate / force-quantum) + persisted in `~/.config/pipewire/pipewire.conf.d/50-audio-manager.conf` (validate with `pw-config merge context.properties`)
- `ui.c` notcurses rendering + modals, views: Playback · Recording · Outputs · Inputs · Cards · `main.c` keys, menus, loop · `config.c` ini

## Notes
- Reference project: `../bluetooth-manager` (read its `.claude/CLAUDE.md`, `src/`, README first).
- Config: `~/.config/audio-manager/config.ini` · log: `~/.local/state/audio-manager/events.log`
- Aliases: `[aliases]` in config.ini, applied in audio.c `set_label()` (e->desc keeps the device's own name); `au_relabel()` after changes.
- Per-app memory: `[app play:<app id>]` groups in config.ini; WirePlumber also restores stream volumes on its own.
- Meters: PEAK_DETECT record streams (own source-outputs hidden). pipewire-pulse 1.0.5 bug: if a monitored app stream vanishes while its meter is being created, the server sends an extra message and libpulse drops the connection → per-stream meters wait until the stream stayed 1 s on its output (`placed`), and meters still CREATING are never freed (orphaned until answered). On PipeWire a sink's `monitor_source` = sink index. Null-sink monitors deliver no data here — test meters on real devices.
- notcurses 3.0.7: lone Esc arrives as Alt+next key (see bluetooth-manager `main.c`).
- New deps need approval. Keep audio logic separable from UI.
