# divan

A couch UI for **Lutris runners + RetroArch + internet radio**, built for an Xbox
controller on a TV and a minimal memory/CPU footprint.

One C file (`src/main.c`, ~1,200 lines) on SDL2 + sqlite3 +
vendored stb_image. No daemon, no Electron, no web view. Idle CPU is
~zero — the event loop sleeps and only renders while an animation
settles. Coverart is decoded once, downscaled to tile size, and held
in a 64-texture LRU cache.

## What it shows

- **Recent / Favorites / RetroArch / All Games** rail, then your
  Lutris categories and platforms (3+ games), LB/RB to switch.
- Games come straight from Lutris' `pga.db`; coverart from
  `~/.local/share/lutris/coverart/` (banner/icon fallback).
- **RetroArch** category reads `content_history.lpl` directly and
  launches `retroarch -L <core> <content>`, borrowing coverart from a
  same-named Lutris game when one exists (pairs well with
  [lutris-retroarch-history](https://github.com/sefuwunder/lutris-retroarch-history)).
- Focused game shows platform, year, runner, and hours played.
- **Radio** rail entry from an imported .m3u playlist, with playlist
  groups as a genre sidebar inside the section — see below.

## Launching

- **Linux runner** games exec directly from their Lutris YAML
  (`exe`/`args`/`working_dir`) — no Lutris process in between.
- **Other runners** (wine, libretro, …) go through
  `lutris lutris:rungameid/<id>` so Lutris sets up its runner.
- divan hides while the game runs and comes back when it exits.

## Internet radio

Import any .m3u playlist: set it on the setup screen (Back / F1 /
`--setup`), as `radio_playlist=` in config, or with `--radio FILE`.
With none set, divan tries `~/.config/divan/radio.m3u`,
`~/gaming-radio.m3u`, `~/Music/gaming-radio.m3u`, `~/radio.m3u`.
`group-title` attributes become genres in a sidebar inside the Radio
section (Left from the first column focuses it, Up/Down picks a
genre, Right/A returns to the grid), in playlist order. Each station gets generated tile graphics —
deterministic gradient, equalizer bars, initials, group band — or a
`tvg-logo` image when the playlist names one. Local logo files load
directly; http(s) logos are fetched with **curl** in the background
(max 4 at a time) into `~/.cache/divan/logos/` and swap in when they
land, so the tile shows immediately and the logo appears when ready.
`radio_logos=0` in config disables fetching.

Playback is **mpv** (`mpv_bin=` in config), controlled over its IPC
socket: A plays/pauses the focused station, B stops playback before
going back, LT/RT volume, Space pause/resume, +/- volume. A
now-playing bar shows station, stream title, and volume. Radio
keeps playing when a game launches — stop it with B before you go in
if you want game audio only. Station favorites persist in
`~/.config/divan/favorites.txt`. `./divan --selftest-radio` exercises
mpv spawn/IPC/stop headlessly.

## Onboarding

First run (or whenever `pga.db` isn't where divan expects) opens a
setup screen: Lutris data/config directories, RetroArch directory,
and both binaries, each with a live found/not-found check. Flatpak
and Snap locations are auto-detected and pre-filled. Edit any field
with the on-screen keyboard (A edit, X backspace, Y case, B done) or
a real keyboard; Y saves to `~/.config/divan/config.ini`. Reopen any
time with the pad's Back button, F1, or `--setup`.

## Controls (Xbox pad; keyboard mirrors)

| Pad | Key | Action |
|---|---|---|
| D-pad / left stick | Arrows | Move |
| A | Enter | Play (radio: play/pause station) |
| B | Esc | Back / clear search / quit (stops radio first) |
| LT / RT | - / + | Radio volume |
| — | Space | Radio pause/resume |
| LB / RB | Tab / Shift-Tab | Category |
| X | F | Favorite (writes back to `pga.db`; on older Lutris schemas without a `favorite` column, and for RetroArch-history games, persists in `~/.config/divan/favorites.txt`) |
| Y | S or / | Search (on-screen keyboard; X = backspace) |
| Start | Q | Quit |
| Back | F1 | Setup / directories |

## Build & run

```sh
sudo apt install libsdl2-dev libsqlite3-dev
make
./divan              # fullscreen
./divan --windowed
make install         # ~/.local/bin/divan + desktop entry
make test            # fixture DB + headless smoke run
```

## Config

`~/.config/divan/config.ini`, all optional:

```ini
fullscreen=1
tile_w=220
font=/path/to/font.ttf
retroarch_bin=retroarch
lutris_bin=lutris
radio_playlist=~/gaming-radio.m3u
mpv_bin=mpv
radio_logos=1
lutris_data=~/.local/share/lutris
lutris_config=~/.config/lutris
retroarch_dir=~/.config/retroarch
```

Paths also honour `XDG_DATA_HOME` / `XDG_CONFIG_HOME`, and
`--lutris-data`, `--lutris-config`, `--retroarch-dir`, `--radio` flags.
`--dump` prints the library it found; `--screenshot file.bmp` renders
one frame (used for the preview below).

## Sky background

An animated sky sits behind the grid: twinkling stars with slow
drift and occasional shooting stars, sky colours that follow the
local time of day (dawn/day/dusk/night), and live weather
conditions — clouds by cover, rain, snow, fog, thunder flashes —
from Open-Meteo (keyless, fetched with curl, cached 30 min;
location from `weather_lat`/`weather_lon` in config or one
IP-geolocation lookup). Toggle each in the setup screen (Back/F1)
or in `~/.config/divan/config.ini`: `stars=`, `sky_realtime=`,
`weather=`.
