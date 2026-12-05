#!/usr/bin/env bash
# (Dead Souls) A probe session: wait for the game (KenzanRecomp) to start, sample it with perf until it
# exits, keep the samples beside the game's log. Read-only: it opens no window and sends no input.
#
#     tools/ds_probe_session.sh [out dir]      (default work/probe)
#
# The player starts the game with DS_CHEATS_PROBE=1 (e.g. DS_CHEATS_PROBE=1 ./DeadSouls-x86_64.AppImage)
# and presses F7 at the moments to look at; tools/ds_probe_report.py turns samples + marks into the
# game's functions. Samples are stamped with CLOCK_MONOTONIC (-k mono), the clock the marks use.
set -u
D=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:-$D/work/probe}
mkdir -p "$OUT"
PERF=${PERF:-$(command -v perf || true)}
[ -n "$PERF" ] || { echo "no perf (run inside: nix-shell -p linuxPackages.perf)"; exit 1; }
echo "waiting for the game..."
while :; do
  pid=$(pgrep -f "(usr/bin|work/build)/KenzanRecomp " | head -1)   # the AppImage runs it through its ld-linux
  [ -n "$pid" ] && break
  sleep 2
done
stamp=$(date +%Y%m%d-%H%M%S)
echo "game pid $pid: recording to $OUT/perf-$stamp.data until it exits"
nice -n 5 "$PERF" record -e cpu-clock -F 1999 -k mono -p "$pid" -o "$OUT/perf-$stamp.data" >"$OUT/perf-$stamp.log" 2>&1
echo "done: $OUT/perf-$stamp.data"
