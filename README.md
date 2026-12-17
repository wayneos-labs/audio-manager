# audio-manager

Interactive terminal audio mixer for Ubuntu. Talks to PipeWire through libpulse and handles system-wide and per-app sound settings in one place: volumes, devices, ports, card profiles, virtual devices and PipeWire clock settings.

## Features

- **Five views** (`Tab`, `Shift+Tab`, `1`–`5` or click a header tab): Playback (apps), Recording (apps), Outputs, Inputs, Cards. Lists update live; the default device is marked `●` and sorted first.
- **Volume & mute**: `+`/`-` in 5% steps up to 150% (bars span 0–150%, the dashed part is above 100%), `m` mutes, mouse wheel over a volume bar changes it. Per-channel volumes and dB are shown in the details.
- **Balance** (`<`/`>`): shift left/right in 10% steps, center from the menu.
- **System sounds**: the first Playback entry sets the volume and mute of alert and notification sounds (the same setting as GNOME's "Alert sounds").
- **Per-channel volume**: the details panel has a slider per channel (front left/right, surround, LFE, …); `c` picks one channel for `+`/`-`.
- **Mouse sliders**: click or drag the volume bars (list and details) and the balance track (details) to set them.
- **Live level meters** for every output, input and app (peak detection, -60…0 dB, a white tip marks the 1.5 s peak hold).
- **Devices**: set the default output/input (`d`), move an app to another device (`d` on an app; recording apps can also record from a monitor, i.e. what an output plays), switch ports such as speakers/headphones (`p`) and card profiles such as analog/HDMI/A2DP/HFP (`p` in Cards).
- **Renaming** (`n`): give outputs, inputs and cards your own names ("Speakers" instead of "Built-in Audio Analog Stereo"); an empty name restores the device's own. ALSA and Bluetooth devices are renamed for GNOME and every other app too (WirePlumber rule; applied by restarting WirePlumber now or at next login).
- **Equalizer** (`e`): a 10-band EQ (31 Hz–16 kHz, ±12 dB) as an "Equalizer" output that plays into the output you pick; presets (bass/treble boost, vocal, loudness, …), bands set by dragging or `[`/`]` + `+`/`-` while the Equalizer output is selected, and a look-ahead limiter (−1 dB ceiling) so boosts don't clip. Survives restarts.
- **Bluetooth codecs**: pick SBC, AAC, LDAC, aptX, … for a Bluetooth card (`Enter` in Cards → *Bluetooth codec…*); the details show the active one.
- **Presets** (`P`): save the default devices, every device's volume, mute, balance and port and every card's profile under a name; apply one from the TUI or the tray menu.
- **Per-app memory**: an app's last volume, mute, balance and device are restored when it starts playing or recording again.
- **Hotplug auto-switch**: newly plugged-in hardware (USB, Bluetooth, HDMI) becomes the default.
- **Virtual devices** (`v`): combined output (all outputs at once), loopback (hear an input on an output), noise-suppressed microphone (WebRTC echo cancellation + noise suppression). They are kept across PipeWire restarts.
- **PipeWire settings** (`o`): fix the sample rate (44.1–192 kHz) and buffer size / latency (quantum), applied immediately and kept across restarts.

## Install a release

Ubuntu 24.04: download the `.deb` from [Releases](https://github.com/wayneos-labs/audio-manager/releases) and install it with apt, which also installs the required packages:

```sh
sudo apt install ./audio-manager_*_amd64.deb
```

Each release also has a `.tar.gz` for `/usr/local` (`sudo tar -xzf audio-manager-*-ubuntu24.04-amd64.tar.gz -C /usr/local`). It installs no dependencies.

## Requirements

Ubuntu 24.04 (or similar) with PipeWire (pipewire-pulse) or PulseAudio.

```sh
sudo apt install build-essential cmake pkg-config libglib2.0-dev libnotcurses-core-dev \
                 libpulse-dev pipewire-bin
```

`pipewire-bin` provides `pw-metadata`, used for the sample rate and buffer size settings. The equalizer's limiter needs `swh-plugins` (optional; without it the EQ runs without limiter).

## Build & install

```sh
cmake -B build
cmake --build build
./build/audio-manager          # run from the build directory
sudo cmake --install build     # installs to /usr/local (binary, app-drawer entry, icon, shell extension)
cmake --install build --prefix ~/.local   # or just for your user, no sudo
```

## Usage

```sh
audio-manager
```

Use a terminal of at least 72×20 with UTF-8 and true color for the intended look.

See [Keyboard shortcuts](#keyboard-shortcuts) for the full list; `?` shows them inside the app.

**Mouse**: click selects, right-click opens the entry menu. Click or drag a volume bar (list rows and details) or the balance track (details) to set it; the wheel over them steps it. Elsewhere the wheel moves through the list, and scrolls the details and the event log when over them. Scrollbars on the right edge of list, details and log can be clicked and dragged. Footer shortcuts, the view tabs in the header and the list title are clickable; clickable elements highlight on hover. In menus, hovering selects and clicking chooses; clicking outside closes. Use Shift+drag to select text.

## Top-bar indicator (background mode)

```sh
audio-manager --tray
```

or start **Audio Manager** from the app drawer (installed as `share/applications/audio-manager.desktop`). It runs in the background; the top-bar icon comes from the bundled GNOME Shell extension `audio-manager@wayneos-labs.github.io`:

- **Left-click**: opens the terminal UI (gnome-terminal, or `x-terminal-emulator`); if it is open but behind other windows, brings it to the front; if it is already in front, closes it.
- **Right-click menu**: open the UI, mute switches for the default output and microphone, pick the default output and input, apply a preset, quit.
- **Middle-click**: mute / unmute the default output. **Scroll**: its volume.
- **Icon**: mixer faders, dimmed while the default output is muted.
- Automation (hotplug auto-switch, per-app memory) keeps running in the background. It pauses while the terminal UI is open so nothing happens twice.
- Starting it again (e.g. from the app drawer) just opens the terminal UI.

The extension is installed with the program. Enable it once and reload GNOME Shell (X11: Alt+F2, `r`, Enter; Wayland: log out and in):

```sh
gnome-extensions enable audio-manager@wayneos-labs.github.io
```

The extension finds the terminal window by its title ("Audio Manager"), which the terminal UI sets on start.

## Keyboard shortcuts

### Anywhere

| Key | Action |
|---|---|
| `↑`/`↓` or `k`/`j` | Previous / next entry |
| `PgUp`/`PgDn` | Up / down 10 entries |
| `Home`/`g` · `End`/`G` | First / last entry |
| `J` / `K` | Scroll the details down / up |
| `Tab` / `Shift+Tab` | Next / previous view |
| `1` `2` `3` `4` `5` | Playback · Recording · Outputs · Inputs · Cards |
| `/` | Search by name |
| `Esc` | Clear the search |
| `e` | Equalizer menu: on/off, preset, limiter (ceiling, release), output it plays into |
| `v` | Virtual devices: combined output, loopback, noise-suppressed mic; remove or forget them |
| `P` | Presets: apply, save current setup, delete |
| `o` | Settings: auto-switch, per-app memory, sample rate, buffer size |
| `?` | Help |
| `q`, `Ctrl+C`, `Ctrl+Q` | Quit |

### Selected entry

| Key | Action |
|---|---|
| `Enter` / `Space` | Entry menu (everything below, plus "Volume 100%", "Center balance", "Bluetooth codec…") |
| `+` `=` `→` / `-` `←` | Volume up / down in 5% steps (0–150%) |
| `m` | Mute / unmute |
| `<` `,` / `>` `.` | Balance left / right in 10% steps |
| `c` | Pick one channel for `+`/`-` (cycles through the channels, then back to all) |
| `d` | Output/input: make it the default · app: move it to another output/input |
| `p` | Output/input: switch port · card: switch profile |
| `n` | Rename an output, input or card (empty name = remove the alias) |

### Equalizer output selected

| Key | Action |
|---|---|
| `[` / `]` | Pick the previous / next band (past the last one: back to volume) |
| `+` / `-` | Raise / lower the picked band by 1 dB (±12 dB) |

### Menus and prompts

| Key | Action |
|---|---|
| `↑`/`↓`, `k`/`j`, `Tab` | Move in a menu |
| `Home` / `End` | First / last item |
| `Enter` or `1`–`9` | Choose |
| `q`, `Esc`, `←`, `Backspace` | Close the menu without choosing |
| `Enter` / `Esc` | Confirm / cancel a text prompt (search, rename, preset name) |

A single `Esc` only takes effect together with the next key press (a notcurses 3.0.7 limitation); `q` or `←` close menus immediately.

### Mouse

| Action | Effect |
|---|---|
| Click | Select an entry; choose a menu item |
| Right-click | Entry menu |
| Click / drag a volume, channel, balance or band bar | Set it |
| Wheel over a bar | Step it (volume 5%, balance 10%, band 1 dB) |
| Wheel over the list | Move the selection |
| Wheel over details or the event log | Scroll them |
| Click / drag a scrollbar (right edge of list, details, log) | Jump / scroll there |
| Click a view tab, the list title or a footer shortcut | Same as its key |
| Click outside a menu | Close it |
| `Shift`+drag | Select text (terminal) |

### Top-bar icon

| Action | Effect |
|---|---|
| Left click | Open the terminal UI, raise it, or close it when it is in front |
| Right click | Menu: outputs, inputs, mute switches, equalizer, presets, quit |
| Middle click | Mute / unmute the default output |
| Scroll | Default output volume |

## Configuration

Settings (`o`) are saved to `~/.config/audio-manager/config.ini`:

| Setting | Default |
|---|---|
| Switch to newly plugged-in devices | on |
| Remember volume and device per app | on |

Device names you chose are stored in the same file under `[aliases]` and, for ALSA/Bluetooth devices, as WirePlumber rules in `~/.config/wireplumber/{main,bluetooth}.lua.d/51-audio-manager.lua` (WirePlumber 0.4). The equalizer is `~/.config/audio-manager/equalizer.ini` plus `~/.config/pipewire/filter-chain.conf.d/50-audio-manager-eq.conf`, run by `filter-chain.service` (enabled when you switch the EQ on). Per-app memory is stored in the same file as `[app play:<app>]` / `[app rec:<app>]` groups. Presets live in `~/.config/audio-manager/presets.ini`; devices missing when a preset is applied are skipped and reported.

Sample rate and buffer size are applied to the running PipeWire right away and saved to `~/.config/pipewire/pipewire.conf.d/50-audio-manager.conf` (`default.clock.rate`, `default.clock.allowed-rates`, `default.clock.quantum`), which PipeWire reads when it starts. Choosing *Auto* removes them; delete the file to undo everything. Virtual devices created here are saved as `pulse.cmd` entries in `~/.config/pipewire/pipewire-pulse.conf.d/50-audio-manager.conf`, which pipewire-pulse runs when it starts; removing one in the app removes its entry, and deleting the file forgets them all.

Events shown in the log pane are also written to `~/.local/state/audio-manager/events.log` (rotated to `events.log.1` above 1 MiB).

## Notes

- Apps are identified by their application id, falling back to the process binary or name.
- WirePlumber restores stream volumes on its own as well; per-app memory additionally restores the device and balance.
- Internal streams of virtual devices and level-meter streams (of this app and pavucontrol) are hidden from the lists.
- Auto-switch only applies to newly plugged-in hardware (its card must have just appeared): switching a card profile or a Bluetooth A2DP↔HFP flip does not steal the default, nor do devices reappearing after a PipeWire restart. Virtual sinks created by other tools are left alone. A newly created combined output or noise-suppressed mic becomes the default right away.
