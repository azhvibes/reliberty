#!/bin/bash
# Usage: [GAME=eflc-us] test/device/deploy.sh [preset]   (default gta4-us, linux-arm64-dev)
# Copies build/<preset>/dist/reliberty-<game> to the device (the previous binary is kept as
# reliberty-<game>.prev).
set -euo pipefail
. "$(dirname "$0")/common.sh"
PRESET="${1:-linux-arm64-dev}"
BIN="$ROOT/build/$PRESET/dist/$EXE"
[ -f "$BIN" ] || { echo "No $BIN; build it with tools/build/build.sh $PRESET" >&2; exit 1; }
require_idle
scp -q "$BIN" "$DEV:$DIR/$EXE.new"
dev "cd '$DIR' && { [ -f $EXE ] && cp -f $EXE $EXE.prev; true; } && mv -f $EXE.new $EXE && md5sum $EXE"
install_helpers
