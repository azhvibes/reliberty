#!/bin/bash
# Starts a build with runs already in its logs folder and checks which are left, for the values of
# KeepLogs (docs/debugging.md "Logs and crash reports").
#
# Usage: test/desktop/log-test.sh
#   BIN=<binary>   the game (default: build/linux-x64-dev/dist/reliberty-gta4-us); *.exe runs under Wine
#   JOBS=<n>       runs at the same time (default 3)
#   WAIT=<s>       seconds a run lasts (default 3; about 15 under Wine)
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export ROOT BIN="${BIN:-$ROOT/build/linux-x64-dev/dist/reliberty-gta4-us}" WAIT="${WAIT:-3}"

check() {
    local name=$1 keep=$2 before=$3 old=$4 new=$5 run="$ROOT/build/run-logs-$1" i left made
    rm -rf "$run/logs" "$run/config.toml"
    mkdir -p "$run/logs/my-own-folder" "$run/logs/20260101-notes"
    for i in $(seq -f %02g 1 "$before"); do
        mkdir "$run/logs/202601$i-120000-gta4-us"
        echo x > "$run/logs/202601$i-120000-gta4-us/log.txt"
    done
    echo x > "$run/logs/20260101-120000-gta4-us/crash.txt" # goes like the others
    [ "$keep" = default ] || printf '[System]\nKeepLogs = %s\n' "$keep" > "$run/config.toml"
    RUN_NAME="logs-$name" "$ROOT/test/desktop/run-headless.sh" "$WAIT" "$run/shot.ppm" > "$run.out" 2>&1
    left="$(cd "$run/logs" && ls -d 202601??-120000-gta4-us 2>/dev/null)"
    made="$(cd "$run/logs" && ls -d 20*-gta4-us | grep -vc '^202601..-120000')"
    # The newest ones are the ones to stay.
    if [ "$left" != "$(seq -f %02g 1 "$before" | tail -n "$old" | sed 's/.*/202601&-120000-gta4-us/')" ] || [ "$made" != "$new" ]; then
        echo "FAIL $name: $(wc -w <<< "$left") old and $made new, not the newest $old and $new (see $run/logs)"; return 1
    fi
    [ -d "$run/logs/my-own-folder" ] && [ -d "$run/logs/20260101-notes" ] || { echo "FAIL $name: removed a folder that is no run"; return 1; }
    echo "ok   $name: $before before, $old kept, $new new"
}
export -f check
# name, KeepLogs, runs before, of these left, new
xargs -P "${JOBS:-3}" -L1 bash -c 'check "$@"' _ <<'CASES'
above default 12 9 1
full default 10 9 1
below default 9 9 1
five 5 12 4 1
all -1 12 12 1
off 0 12 12 0
CASES
