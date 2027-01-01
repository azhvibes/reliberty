<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/logo/reliberty-logo-dark.svg">
    <img src="docs/logo/reliberty-logo-light.svg" width="600" alt="reliberty">
  </picture>
</p>

A native PC port of **Grand Theft Auto IV** (Xbox 360) for **Linux** (x86_64 and arm64) and
**Windows** (x64), made by static recompilation: the game's PowerPC code is translated ahead of
time to C++ and its Xenos GPU shaders to SPIR-V, and the console's kernel, GPU and audio hardware
are reimplemented around them. It renders with Vulkan, from handhelds (Retroid Pocket 6, Adreno 740)
to desktop GPUs at 4K.

reliberty contains **no game code or data**. You build the game yourself from your own copy of the
Xbox 360 disc; [reliberty-builder](#getting-started) does that in a few minutes.

## Status

The game is playable: it boots, plays, loads and writes saves, and runs at its full 60 fps on
desktop GPUs. Rendering matches the console closely, with modern options on top (higher
resolutions, anti-aliasing, filtered shadows).

Known limits:

- 60 fps is the ceiling: the game's audio thread paces the simulation
  ([engine notes](docs/engine-notes.md#frame-rate-locked-to-60-2026-11-27)).
- Only the US disc version of GTA IV is supported, without title updates.
- [Episodes from Liberty City](docs/episodes.md) (US disc) is experimental: both episodes start and
  can be played, but they have had little testing.
- Release bundles exist for Linux x64 and Windows x64; on Linux arm64, build from source.

## Features

**Graphics**

- Render resolution from the console's 1280x720 up to 3840x2160, any window size and aspect ratio
  (16:9 with bars, or stretched), sharp or smooth scaling.
- Anti-aliasing: the game's own edge blend fed from scene depth, temporal anti-aliasing, or both.
- Filtered (soft-edged) sun shadows, with a shadow map that follows the render resolution.
- Anisotropic filtering up to 16x.
- The console's display gamma and tone mapping, as on a TV.
- VSync, triple buffering and frame pacing locked to the display; 30 or 60 fps limit; FPS counter.
- No shader compile stutter on repeat: pipelines the game has used are recorded and compiled at
  startup on worker threads.

**Controls**

- Controllers through SDL3, with the console's layouts.
- Keyboard and mouse: 1:1 mouse look and freely rebindable keys and buttons for every action.
- Native gyro aiming for controllers with a gyro (DualSense, DualShock 4, Switch Pro, ...), with the
  stick for big turns; the sniper scope's mouse and gyro sensitivity follow the zoom.
- Button prompts in the game's texts for the device in use: Xbox or PlayStation buttons, or the keys
  and mouse buttons as you have bound them. They follow the last key or pad button pressed (mouse
  movement does not count, so a gyro that acts as a mouse keeps the pad's), or can be fixed to one kind.

**Launcher**

- [One window for all installed games](docs/launcher.md): GTA IV, The Lost and Damned and The Ballad of
  Gay Tony, each started directly. With one game installed it stays out of the way.

**In the game**

- **PC settings**, in the launcher and under **Pause > Game**: a full-screen menu for everything above
  (tabs Graphics, Keyboard, Mouse & gyro, General), usable with a pad, keyboard or mouse. Changes apply
  at once and are saved, for all games or only for the one being played.
- **Pause > Game > Exit to Linux / Windows**; closing the window or SIGTERM exit just as cleanly, and
  a save being written is allowed to finish first.
- Skip the legal screen and logos at boot (about 16 s faster to the game).
- An optional [cheats menu](#cheats-menu): teleport bookmarks, god mode, wanted level, time and
  weather, weapons, vehicles.
- Adjustable menu size for small screens.
- Portable mode: settings and saves next to the game instead of the user folder.

**For players and developers**

- [reliberty-builder](docs/builder.md): a small window that checks your game files and builds the
  game on your machine with a bundled compiler; nothing else to install.
- Everything builds in containers with one LLVM toolchain, for every target from one Linux host.
- Development builds come with traces, frame captures, input recording and replay, and live
  switches ([docs/debugging.md](docs/debugging.md)).

## Getting started

You need your own copy of GTA IV or Episodes from Liberty City for the Xbox 360: the contents of the
disc (extract the ISO of a copy you own, e.g. with `extract-xiso`). See [`gamefiles/README.md`](gamefiles/README.md) for the
layout.

### With reliberty-builder (Linux x64, Windows x64)

1. Download reliberty-builder for your system from the
   [releases](https://github.com/azhvibes/reliberty/releases): one file,
   `reliberty-builder-<version>-linux-x86_64.AppImage` or `…-windows-x64.exe`.
2. Start it. On Linux, make the AppImage executable first (`chmod +x`, or in the file's
   properties). On Windows, the first start unpacks it (a few seconds), and the file is not
   signed, so SmartScreen may ask: "More info", then "Run anyway".
3. Drop the folder with the game files onto the window, or pick it with **Choose folder…** (one folder
   per game, if you have both), and choose an install folder, then **Build**. Each game takes about 2-3 minutes on a recent 8-core machine and needs
   about 3 GB (plus the game files, if you copy them).
4. **Play**.

Linux needs glibc 2.38 or newer, Windows needs Windows 10 1903 or newer, and both a Vulkan 1.2
GPU. The command line does the same: `reliberty-builder-….AppImage --cli`, or on Windows
`reliberty-builder-cli.exe` in the unpacked folder. Details:
[docs/builder.md](docs/builder.md).

The install folder has the launcher, `reliberty`, and an executable per game, `reliberty-gta4-us` and
`reliberty-eflc-us`, which also start by themselves. Updating an older install: see
[docs/builder.md](docs/builder.md#updating-an-older-install).

The built game contains code recompiled from your `default.xex`, so it is for you only: don't
share the install folder.

### From source

Needs only `podman`; everything else runs in a container.

```
git clone --recursive https://github.com/azhvibes/reliberty.git && cd reliberty
# put your game files into gamefiles/ first (or gamefiles-gta4-us/ and gamefiles-eflc-us/)
tools/build/build.sh linux-x64-prod
```

| Preset | For |
|---|---|
| `linux-x64-prod`, `linux-arm64-prod`, `windows-x64-prod` | playing: optimised, debug tools compiled out |
| `linux-x64-dev`, `linux-arm64-dev`, `windows-x64-dev` | development: debug info, traces, captures, live switches |

The games are `build/<preset>/dist/reliberty-<game>` (`.exe` for Windows), the launcher `reliberty`. `--bundle` builds an
engine bundle for reliberty-builder instead. See [docs/building.md](docs/building.md).

## Running

The game files are looked up in `--gamefiles <folder>`, `$RELIBERTY_GAMEFILES`, then
`gamefiles-<game>/` and `gamefiles/` next to the executable and in the saves folder
([details](gamefiles/README.md)). Settings are shared by the games, except those a game was given of its
own (`config-<game>.toml` next to `config.toml`). Episodes from Liberty City keeps its saves in
`save-eflc/` instead of `save/`.

| | Linux | Windows |
|---|---|---|
| Settings (`config.toml`) | `~/.config/reliberty/` | `%APPDATA%\reliberty\` |
| Saves, bookmarks | `~/.local/share/reliberty/` | `%LOCALAPPDATA%\reliberty\` |
| Logs, crash reports | `~/.local/share/reliberty/logs/` | `%LOCALAPPDATA%\reliberty\logs\` |

A `portable.txt` next to the executable keeps them all in that folder instead.

**Reporting a problem:** every run leaves a folder with the log and, after a crash, a crash report. It is
named after the date, time and game, for example:

- Linux: `~/.local/share/reliberty/logs/20270102-001401-gta4-us/`
- Windows: `C:\Users\<you>\AppData\Local\reliberty\logs\20270102-001401-gta4-us\`

After a crash, **Open the report's folder** in the window that appears takes you there. Otherwise, on
Windows press Win+R and enter `%LOCALAPPDATA%\reliberty\logs` (`AppData` is hidden in Explorer); on Linux
open `~/.local/share/reliberty/logs` in the file manager. Put the folder of the run that went wrong in a
zip file and attach it to your [issue](https://github.com/azhvibes/reliberty/issues). Nothing is sent by
itself; [what is in it](docs/debugging.md#logs-and-crash-reports). The last 10 runs are kept; **Keep logs**
in PC settings > General changes that or turns logs off.

`--skip-intro` (or **Skip intro** in PC settings > General, `SkipIntro = true` under `[System]`)
goes straight from the start to loading the save. `--episode tlad` or `--episode tbogt` starts
`reliberty-eflc-us` with that episode's latest save, or a new game, without asking for the episode; the
launcher does this.

Most settings are in the PC settings menu. A few more are only in `config.toml`:

| Setting | Default | |
|---|---|---|
| `[Graphics] ExposureScale` | `1.0` | extra tone-mapping exposure divisor; 1 renders as the console |
| `[Graphics] DisplayGammaRamp` | `true` | apply the gamma ramp the game programs for the TV, as on the console |
| `[Graphics] DisplayGammaType` | `2` | the TV the game is told about: 1 sRGB, 2 BT.709 (HDTV), 3 power 2.22 |
| `[Graphics] AdrenoGmemRendering` | `false` | let Turnip use tiled (GMEM) rendering; direct rendering is faster here |
| `[Video] TripleBuffering` | `Auto` | `On`, `Off` or `Auto` |
| `[Gyro] GyroStickSpeed` | `3` | how much faster the stick turns the aiming camera while gyro aim is on |
| `[System] ShowConsole` | `false` | a console window for the log (Windows) |

## Cheats menu

An optional menu for testing and for fun, drawn over the game. It is off by default: turn it on
in **PC settings > General** (or `CheatsMenu = true` under `[Cheats]`). Then **F5** (changeable in the
same place) opens and closes it during play. While it is open the game keeps running but gets no
input: the menu takes the mouse, keyboard (arrows, Enter, Esc) and pad (D-pad or left stick, A to
select, LB/RB for the tabs, B or Back to close).

| Tab | |
|---|---|
| Teleport | save the current position as a bookmark, go back to one, delete it |
| Misc | god mode, wanted level (up, down, locked, or never), time of day (stopped or running), weather |
| Weapons | max ammo, infinite ammo, equip any weapon |
| Vehicles | spawn any vehicle (and get in), indestructible cars |

Toggles are off again at every start. Cheats can break missions (a teleport can fail one) and
forced time or weather can end up in a save, so keep a save without them.

Bookmarks are named after the date and time they were saved (`2026-12-01 14:05`) and kept in
`bookmarks.txt` in the saves folder, one per line: the name, a tab, then x, y, z, heading and the
view angle. To report a problem at a place, quote the bookmark's line.

## Documentation

| | |
|---|---|
| [docs/building.md](docs/building.md) | toolchain, presets, containers, what the build generates |
| [docs/builder.md](docs/builder.md) | engine bundles and reliberty-builder |
| [docs/launcher.md](docs/launcher.md) | the launcher, settings per game |
| [docs/episodes.md](docs/episodes.md) | Episodes from Liberty City: what differs from GTA IV |
| [docs/debugging.md](docs/debugging.md) | debug switches, live triggers, captures, frame dumps |
| [docs/engine-notes.md](docs/engine-notes.md) | what was found inside the game and the console, and why the code looks the way it does |
| [test/README.md](test/README.md) | headless runs, input replays, device tests |
| [docs/workflow.md](docs/workflow.md) | how to contribute: issues, branches, pull requests, testing |

## Credits

reliberty started from [LibertyRecomp](https://github.com/OZORDI/LibertyRecomp), which builds on
hedge-dev's [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) and
[XenosRecomp](https://github.com/hedge-dev/XenosRecomp) and the UnleashedRecomp and MarathonRecomp
projects. [Xenia](https://xenia.jp) was the reference for much of the console's hardware.
Third-party components and their licenses are listed in [NOTICE](NOTICE).

## License

GPL-3.0, see [COPYING](COPYING). Grand Theft Auto IV is a trademark of Take-Two Interactive; this
project is not affiliated with or endorsed by Take-Two Interactive or Rockstar Games.
