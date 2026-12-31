#!/bin/bash
# Usage: test/device/run.sh <seconds> [ENV=VALUE ...]
# Starts the deployed game (GAME=<id>, default gta4-us) on the device (log: <device dir>/logs/test.log; the player's own log
# is never touched), waits <seconds>, runs $PRESHOT on the device, takes a screenshot to
# build/device-shot.ppm and stops the game.
#   REPLAY=<name>   input recording from test/replays
#   SETUP=<name>    setup from test/setups, run at gameplay start before the replay
set -euo pipefail
. "$(dirname "$0")/common.sh"
SECS=$1; shift
require_idle
install_helpers
EXTRA="RELIBERTY_LIVE_DIR=$LIVE"
if [ -n "${REPLAY:-}" ]; then
    scp -q "$ROOT/test/replays/${REPLAY%.txt}.txt" "$DEV:$DIR/replays/"
    EXTRA="$EXTRA RELIBERTY_INPUT_REPLAY=$DIR/replays/${REPLAY%.txt}.txt"
fi
if [ -n "${SETUP:-}" ]; then
    scp -q "$ROOT/test/setups/${SETUP%.txt}.txt" "$ROOT/test/locations.txt" "$DEV:$DIR/replays/"
    EXTRA="$EXTRA RELIBERTY_SETUP=$DIR/replays/${SETUP%.txt}.txt RELIBERTY_LOCATIONS=$DIR/replays/locations.txt"
fi
ENVSETUP="E=()"
[ -n "${RELIBERTY_DEVICE_ENV:-}" ] && ENVSETUP="mapfile -d '' E < '$RELIBERTY_DEVICE_ENV'"
dev "pkill -9 -x '$GAMES'; cd '$DIR' && $ENVSETUP; \
    setsid -f env -i \"\${E[@]}\" $EXTRA $* setarch -R ./$EXE > logs/test.log 2>&1; \
    sleep $SECS; ${PRESHOT:-true}; bin/reliberty-shot.sh '$LIVE' '$DIR/logs/shot.ppm'; pkill -9 -x '$GAMES'; true"
mkdir -p "$ROOT/build"
scp -q "$DEV:$DIR/logs/shot.ppm" "$ROOT/build/device-shot.ppm" 2>/dev/null && echo "screenshot: build/device-shot.ppm"
dev "grep 'swap #\|\[Crash\] signal\|Game files' '$DIR/logs/test.log' | tail -3 | cut -c1-300"
