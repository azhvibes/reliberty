# Tests

Dev builds only (they use the debug switches and live files, see docs/debugging.md).

## Input recordings (`replays/`)

Gamepad recordings made with `RELIBERTY_INPUT_RECORD`, replayed with `REPLAY=<name>`. They are
timed from the start of gameplay and begin in Niko's apartment with the save in `profile/`
(your own save data, gitignored).

| Replay | What it does |
|---|---|
| `walk-out2` | walks from the apartment through the corridor onto the street |
| `walk-rot4` | the same with camera turns outside (shadows, traffic) |
| `walk-spin` | walks out, then spins the camera at full stick (motion blur tone map) |
| `phone` | opens the phone (d-pad up) a few seconds in |
| `walk-rot3`, `walk-rot5` | variations of `walk-rot4` |
| `indoor-light-pop` | slow camera pans towards the kitchen of the South Bohan safehouse (save SGTA412; `VSync = false` in the run config, the virtual display otherwise pins 20 fps). Issue #15 check: with `RELIBERTY_XENOS_LUM_PROBE=1` no `lum dip` line after the loading fade |
| `balcony-box` | end of the apartment in "Portrait of a Killer" (save SGTA403; `PROFILE=` a profile with it): walks onto the balcony and swings the camera away from the big green box and back, several times. Issue #32: with `RELIBERTY_XENOS_DRAW_DIFF=1` every swing back shows one frame with ~2200 new draws and then late batches for ~0.75 s (the game streaming the models in again) |
| `mirror` | Playboy X's penthouse (save SGTA403, after his mission; `PROFILE=` a profile with it): walks into the left room and turns the camera to the mirror. Issue #28 check: `CAPTURE_AT=12` shows the room in the mirror, not grey bricks |

## Desktop (`desktop/`)

```
REPLAY=walk-out2 test/desktop/run-headless.sh 22 build/corridor.ppm
```

`GAME=eflc-us` runs Episodes from Liberty City instead of GTA IV (`GAME=gta4-us`, the default):
its binary `reliberty-eflc-us`, its game files and its saves. `ARGS="--episode tbogt"` adds options.
`GAME=launcher` runs the launcher with the games that are built installed beside it.

`RUN_NAME=<name>` gives a run a directory of its own (`build/run-<name>`), so a few runs with different
names can go at the same time.

Runs the build in a virtual KWin Wayland session (no window, no sound) in `build/run-x64/`, in
portable mode with a copy of `profile/`, and takes a screenshot after the given seconds.
The build runs with `--skip-intro` (no legal screen and logos); `INTRO=1` keeps them.
`PRESHOT="..."` runs commands first, in `build/run-x64/` (e.g. `test/desktop/shot.sh` for more screenshots, or writing
live files to `build/run-x64/live/`).
Named places for the live file `teleport` are in `locations.txt` (`docs/debugging.md`); e.g.
`PRESHOT="echo dukes_expressway > live/teleport; sleep 8"`.
`SIZE=1920x1080` sets the screen size (default 1280x720). `shot.sh` saves the game's frame only;
for the screen as shown, imgui overlays such as the cheats menu included, take shots with
`test/desktop/screen.sh <out.png>` in `PRESHOT` (e.g. after `echo "open vehicles" >
build/run-x64/live/cheat`).

`test/desktop/crash-test.sh` crashes a dev build in five ways (`segv`, `null-call`, `abort`, `throw`,
`stack`), each in a run of its own, and checks the log and crash report it leaves and that the crash
window closes with its display. `BIN=<launcher>.exe WAIT=30` does the same with a Windows build under Wine.
Wine calls no handler after a stack overflow, so `stack` is skipped there: check it on real Windows.

`test/desktop/log-test.sh` starts a build with old runs in its `logs` folder and checks which of them are
left for the values of `KeepLogs`.

The virtual KWin runs in a session of its own (private D-Bus, `XDG_RUNTIME_DIR` under `/tmp`,
KDE configuration), so it does not touch the desktop: on the desktop's bus it took over the
global shortcuts (Alt+Tab), and its portals unmounted the desktop's document portal
(`/run/user/<uid>/doc`, which Flatpak apps need). If that happened before this fix,
`systemctl --user restart xdg-document-portal.service` brings the mount back; the shortcuts need
a new login.

## Setups (`setups/`)

`SETUP=<name>` (desktop and device scripts) runs `setups/<name>.txt` when gameplay starts, before
the replay: teleport, time of day, weather, cars and peds (`spawn_car`, `spawn_ped`) and any
script command, so a repro needs no save of its own (`docs/debugging.md`, switch `SETUP`). The replay and `CAPTURE_AT` count from the end of
the setup.

| Setup | What it does |
|---|---|
| `dukes-night-rain` | Dukes Expressway at 22:30 (frozen) in the rain, no wanted level |
| `road-corner` | On foot at the street corner where far roads stipple (14:50, extrasunny, frozen) |

```
SETUP=dukes-night-rain REPLAY=walk-out2 test/desktop/run-headless.sh 30 build/dukes.ppm
```

Gameplay starts about 9-10 s into a headless run (25-35 s with `INTRO=1`) and a setup takes a few seconds (5 s for the
one above), so leave room for both before the screenshot.

## Device (`device/`)

For a handheld reached over ssh. Settings go in `test/device/device.conf` (gitignored):

```
RELIBERTY_DEVICE=user@host
RELIBERTY_DEVICE_DIR=/home/user/Projects/reliberty   # working folder on the device (not /tmp)
RELIBERTY_DEVICE_ENV=/home/user/Projects/reliberty/session.env   # optional, see below
```

| Script | |
|---|---|
| `deploy.sh [preset]` | copy `build/<preset>/dist/reliberty-<game>` to the device (keeps `reliberty-<game>.prev`). `GAME=<id>` picks the game for every script here, default `gta4-us` |
| `run.sh <seconds>` | start the game there (`REPLAY=` works), screenshot to `build/device-shot.ppm`, stop |
| `faults.sh [seconds]` | GPU page faults the kernel logged in that time (Turnip/msm; read-only) |

The scripts refuse to stop or replace a game someone is playing unless `FORCE=1`.
`session.env` is the NUL-separated environment of a game started from the device's own UI
(e.g. `cp /proc/<pid>/environ`), so test runs start inside the same gamescope session.
