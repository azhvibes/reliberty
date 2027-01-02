#!/bin/bash
# Crashes a dev build in every way the live file `crash` knows and checks the reports it leaves
# (docs/debugging.md "Logs and crash reports").
#
# Usage: test/desktop/crash-test.sh [kind ...]     default: segv null-call abort throw stack
#   BIN=<binary>   the launcher, with the games beside it (default: build/linux-x64-dev/dist/reliberty);
#                  a Windows build (*.exe) runs under Wine
#   JOBS=<n>       runs at the same time (default 2: each needs ~2 GB)
#   WAIT=<s>       seconds before the crash (default 10)
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export BIN="${BIN:-$ROOT/build/linux-x64-dev/dist/reliberty}" WAIT="${WAIT:-10}"
export ROOT

crash() {
    local kind=$1 run="$ROOT/build/run-crash-$1" report want
    ulimit -c 0
    if [[ $kind == stack && $BIN == *.exe ]]; then
        echo "skip stack: Wine ends the thread without calling any handler; needs real Windows"; return 0
    fi
    rm -rf "$run/logs" "$run/window.txt"
    GAME=launcher INSTALLED=gta4-us RUN_NAME="crash-$kind" SCREEN=1 \
        PRESHOT="echo $kind > live/crash; sleep 8; pgrep -af -- '[-]-crash-report.*run-crash-$kind' > window.txt || true; \"$ROOT/test/desktop/screen.sh\" window.png" \
        "$ROOT/test/desktop/run-headless.sh" "$WAIT" "$run/shot.ppm" > "$run.out" 2>&1
    report="$(ls -d "$run"/logs/*/crash.txt 2>/dev/null | tail -1)"
    [ -n "$report" ] || { echo "FAIL $kind: no crash.txt in $run/logs"; return 1; }
    case $kind in
        segv) want='PollTest' ;;
        null-call) want='0x000000000000 (no module)' ;;
        abort) want='PollTest' ;;
        throw) want='uncaught exception: test of the crash report' ;;
        stack) want='Overflow' ;;
    esac
    # Who called the wrong address is what matters there.
    [ "$kind" != null-call ] || grep -q 'PollTest' "$report" || { echo "FAIL $kind: no caller in $report"; return 1; }
    for text in "$want" 'Call stack:' 'Guest registers:\|Not a guest thread'; do
        grep -q -- "$text" "$report" || { echo "FAIL $kind: no \"$text\" in $report"; return 1; }
    done
    [ -s "$run/window.txt" ] || { echo "FAIL $kind: no crash window (see $run/window.png)"; return 1; }
    # Its compositor is gone: the crash window has to go too.
    for i in $(seq 15); do pgrep -f "^$run/reliberty --crash-report" > /dev/null || break; sleep 1; done
    if pkill -9 -f "^$run/reliberty --crash-report"; then echo "FAIL $kind: the crash window outlived its display"; return 1; fi
    grep -q 'GPU: ' "$(dirname "$report")/log.txt" || { echo "FAIL $kind: no GPU in the log"; return 1; }
    grep -q "Crash test: $kind, the last line" "$(dirname "$report")/log.txt" || { echo "FAIL $kind: the log lost the lines before the crash"; return 1; }
    if grep -qi -- "$HOME" "$(dirname "$report")"/*.txt; then echo "FAIL $kind: the home folder is in the texts"; return 1; fi
    echo "ok   $kind: $report"
}
export -f crash
[ $# -gt 0 ] || set -- segv null-call abort throw stack
printf '%s\n' "$@" | xargs -P "${JOBS:-2}" -I{} bash -c 'crash {}'
