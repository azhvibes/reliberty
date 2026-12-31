#!/bin/bash
# Runs a reliberty build headless on this machine (a virtual KWin Wayland session: no window on
# the desktop, no sound), takes a screenshot after <seconds> and stops.
#
# Usage: test/desktop/run-headless.sh <seconds> <screenshot.ppm> [ENV=VALUE ...]
#   GAME=<id>          gta4-us (default) or eflc-us, or launcher: the launcher with the games named in
#                      INSTALLED="gta4-us eflc-us" (default: all that are built) beside it, each found
#                      through its gamefiles-<id>. <name>=<id> installs a build under another name
#                      (INSTALLED="gta4-us gta4-eu=gta4-us")
#   BIN=<binary>       default: build/linux-x64-dev/dist/reliberty-$GAME. A Windows build (*.exe) runs
#                      under Wine, in the same private session, with a prefix of its own
#                      (build/run-x64/wine) and tools/wine/alias.c preloaded (docs/building.md)
#   REPLAY=<name|file> input recording from test/replays (e.g. walk-out2)
#   SETUP=<name|file>  setup from test/setups run at gameplay start, before the replay
#                      (e.g. dukes-night-rain)
#   PRESHOT="cmd"      run before the final screenshot (e.g. test/desktop/shot.sh extra shots)
#   PROFILE=<dir>      profile to copy (save/ and profile_settings.bin; EFLC: save-eflc/ and
#                      profile_settings-eflc.bin, which may be missing), default test/profile;
#                      e.g. PROFILE=~/.local/share/reliberty to start from your own latest save
#   SIZE=<w>x<h>       screen size, default 1280x720
#   ARGS="..."         more options for the game (ARGS="--episode tlad")
#   RUN_NAME=<name>    a run directory of its own, build/run-<name>, so that a few runs with
#                      different names can go at the same time
#   INTRO=1            keep the legal screen and logos (the build runs with --skip-intro otherwise)
#
# The game runs in build/run-x64/ (portable mode) with a copy of the profile, so your own
# configuration and saves are never touched. The log goes to build/run-x64/reliberty.log, debug
# triggers and outputs to build/run-x64/live (RELIBERTY_LIVE_DIR). Named places for the live file
# `teleport` come from test/locations.txt (RELIBERTY_LOCATIONS). test/desktop/screen.sh (e.g. in
# PRESHOT) takes screenshots of the screen as shown, imgui overlays such as the cheats menu
# included; shot.sh takes the game's frame only.
#
# KWin and everything it starts run in a session of their own: a private D-Bus, runtime directory
# and KDE configuration. On the desktop's bus and runtime directory, the virtual KWin took over
# the desktop's global shortcuts (Alt+Tab stopped working once it exited), and the portals a test
# session starts mounted their own document portal over $XDG_RUNTIME_DIR/doc and unmounted it on
# exit (Flatpak apps, and links opened in a Flatpak browser, failed until a restart).
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if [ -z "${RELIBERTY_TEST_SESSION:-}" ]; then
    # Short path: KWin's Wayland socket goes here (sun_path is 108 bytes).
    XRD="$(mktemp -d "${TMPDIR:-/tmp}/reliberty-test.XXXXXX")" || exit 1
    mkdir -p "$XRD/config" "$XRD/data" "$XRD/state"
    env -u WAYLAND_DISPLAY -u DISPLAY RELIBERTY_TEST_SESSION="$XRD" XDG_RUNTIME_DIR="$XRD" \
        XDG_CONFIG_HOME="$XRD/config" XDG_DATA_HOME="$XRD/data" XDG_STATE_HOME="$XRD/state" \
        dbus-run-session -- "${BASH_SOURCE[0]}" "$@" 2> >(grep -v "^$\|^dbus-daemon\|portal" >&2)
    status=$?
    # Services the private bus started can outlive it for a moment; the document portal among them
    # has a FUSE mount in $XRD. Unmount it and never recurse into another file system.
    fusermount3 -u -z "$XRD/doc" 2>/dev/null
    rm -rf --one-file-system "$XRD" 2>/dev/null
    exit $status
fi
SECS=$1; SHOT="$(realpath -m "$2")"; shift 2
GAME_ID="${GAME:-gta4-us}"
DIST="$ROOT/build/linux-x64-dev/dist"
[ "$GAME_ID" = launcher ] && BIN="${BIN:-$DIST/reliberty}"
BIN="${BIN:-$DIST/reliberty-$GAME_ID}"
EXT=""; case "$BIN" in *.exe) EXT=.exe ;; esac
[ "$GAME_ID" != launcher ] || DIST="$(dirname "$(realpath "$BIN")")"
RUN="$ROOT/build/run-${RUN_NAME:-x64}"
LOG="$RUN/reliberty.log"

# Every name the games go by: reliberty (before they had their ids) and reliberty-<id>, which the
# kernel cuts to 15 characters ("reliberty-gta4-"). Not reliberty-builder.
GAMES='reliberty(\.exe)?|reliberty-(gta4|eflc)-.*'
if [ -n "${RUN_NAME:-}" ]; then
    # Beside other named runs of this checkout, but not beside anything else.
    for pid in $(pgrep -x "$GAMES"); do
        case "$(readlink "/proc/$pid/exe")" in
            "$RUN"/*) echo "the run $RUN_NAME is still going." >&2; exit 1 ;;
            "$ROOT"/build/run-*) ;;
            *) echo "reliberty is already running (yours?); not touching it." >&2; exit 1 ;;
        esac
    done
else
    if pgrep -x "$GAMES" >/dev/null && [ "${FORCE:-0}" != 1 ]; then
        echo "reliberty is already running (yours?); not touching it. FORCE=1 stops it." >&2
        exit 1
    fi
    pkill -9 -x "$GAMES" 2>/dev/null; pkill -f 'kwin_wayland.*--virtual.*reliberty-test' 2>/dev/null; sleep 0.5
fi
mkdir -p "$RUN"
EXE="$(basename "$BIN")"
GAME_CMD=("./$EXE")
case "$BIN" in
    *.exe)
        cp "$BIN" "$RUN/$EXE"
        [ "$RUN/libreliberty_alias.so" -nt "$ROOT/tools/wine/alias.c" ] ||
            gcc -shared -fPIC -O2 -o "$RUN/libreliberty_alias.so" "$ROOT/tools/wine/alias.c" || exit 1
        export WINEPREFIX="$RUN/wine" WINEDEBUG=-all
        # setarch -R: the address alias.c publishes must also hold in a game the launcher starts.
        GAME_CMD=(env LD_PRELOAD="$RUN/libreliberty_alias.so" setarch -R wine "./$EXE") ;;
    *) cp "$BIN" "$RUN/$EXE" ;;
esac
if [ "$GAME_ID" = launcher ]; then
    rm -f "$RUN"/reliberty-* "$RUN"/gamefiles*
    for game in ${INSTALLED-$(cd "$DIST" && ls reliberty-*-* | sed 's/^reliberty-//; s/\.exe$//')}; do
        built="${game#*=}" name="${game%%=*}"
        # Not links: a game keeps its settings beside its real file.
        cp --reflink=auto "$DIST/reliberty-$built$EXT" "$RUN/reliberty-$name$EXT"
        ln -s "$(realpath "$DIST/gamefiles-$built")" "$RUN/gamefiles-$name"
    done
fi
touch "$RUN/portable.txt"
PROFILE="${PROFILE:-$ROOT/test/profile}"
SUFFIX=""; case "$GAME_ID" in eflc-*) SUFFIX=-eflc ;; esac
rm -rf "$RUN/save$SUFFIX" "$RUN/profile_settings$SUFFIX.bin"
[ ! -d "$PROFILE/save$SUFFIX" ] || cp -r "$PROFILE/save$SUFFIX" "$RUN/"
[ ! -f "$PROFILE/profile_settings$SUFFIX.bin" ] || cp "$PROFILE/profile_settings$SUFFIX.bin" "$RUN/"
export RELIBERTY_LIVE_DIR="$RUN/live"
rm -rf "$RELIBERTY_LIVE_DIR" && mkdir -p "$RELIBERTY_LIVE_DIR"

REPLAY_ENV=()
if [ -n "${REPLAY:-}" ]; then
    replay="$REPLAY"; [ -f "$replay" ] || replay="$ROOT/test/replays/${REPLAY%.txt}.txt"
    REPLAY_ENV=(RELIBERTY_INPUT_REPLAY="$replay")
fi
if [ -n "${SETUP:-}" ]; then
    setup="$SETUP"; [ -f "$setup" ] || setup="$ROOT/test/setups/${SETUP%.txt}.txt"
    REPLAY_ENV+=(RELIBERTY_SETUP="$(realpath "$setup")")
fi

# The game's files: gamefiles-<id>, or a gamefiles folder with that game.
if [ -z "${RELIBERTY_GAMEFILES:-}" ]; then
    RELIBERTY_GAMEFILES="$ROOT/gamefiles-$GAME_ID"
    [ -e "$RELIBERTY_GAMEFILES/default.xex" ] || RELIBERTY_GAMEFILES="$ROOT/gamefiles"
fi
[ "$GAME_ID" != launcher ] || RELIBERTY_GAMEFILES="" # each game its own

cd "$RUN"
SIZE="${SIZE:-1280x720}"
# No lock screen: it follows the desktop's session, and would cover the screen in SCREEN=1 shots.
# A new Wine prefix takes a while: made before the timed run, still in this private session.
[ -z "${WINEPREFIX:-}" ] || [ -d "$WINEPREFIX/drive_c" ] || env -u DISPLAY -u WAYLAND_DISPLAY wineboot -i > "$RUN/wineboot.log" 2>&1
kwin_wayland --no-lockscreen --virtual --width "${SIZE%x*}" --height "${SIZE#*x}" --socket reliberty-test > "$RUN/kwin.log" 2>&1 &
KWIN=$!
sleep 1.5
env -u DISPLAY WAYLAND_DISPLAY=reliberty-test SDL_VIDEODRIVER=wayland SDL_AUDIODRIVER=dummy \
    RELIBERTY_GAMEFILES="$RELIBERTY_GAMEFILES" \
    RELIBERTY_LOCATIONS="${RELIBERTY_LOCATIONS:-$ROOT/test/locations.txt}" \
    "${REPLAY_ENV[@]}" "$@" "${GAME_CMD[@]}" $([ "${INTRO:-0}" = 1 ] || echo --skip-intro) ${ARGS:-} > "$LOG" 2>&1 &
GAME=$!
sleep "$SECS"
eval "${PRESHOT:-true}"
"$ROOT/test/desktop/shot.sh" "$SHOT"
kill -9 $GAME 2>/dev/null; [ -z "${WINEPREFIX:-}" ] || wineserver -k 2>/dev/null
kill $KWIN 2>/dev/null; sleep 0.5; kill -9 $KWIN 2>/dev/null
grep "swap #\|\[Crash\] signal\|Game files: " "$LOG" | tail -3 | cut -c1-300
