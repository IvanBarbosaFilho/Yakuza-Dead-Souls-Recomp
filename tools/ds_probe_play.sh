#!/usr/bin/env bash
# (Dead Souls) One-command probe session for the player: starts the sampler, runs the game (run.sh) with
# DS_CHEATS_PROBE=1, and when the game closes keeps the log + function map beside the samples and writes
# the report. In the game, press F7 at each moment to look at (e.g. when a QTE prompt appears).
#
#     nix-shell -p perf python3 --run tools/ds_probe_play.sh
set -u
D=$(cd "$(dirname "$0")/.." && pwd)
cd "$D"
stamp=$(date +%Y%m%d-%H%M%S)
OUT=$D/work/probe/$stamp
mkdir -p "$OUT"
rm -f work/logs/probe_funcmap.txt
DS_PROBE_CALLGRAPH=${DS_PROBE_CALLGRAPH:-0} bash tools/ds_probe_session.sh "$OUT" > "$OUT/session.txt" 2>&1 &
sp=$!
# env -u IN_NIX_SHELL: run.sh must enter its own shell.nix (SDL2, Vulkan...), not this perf/python one
# the instrumented module (build_module.py --pgo gen, work/build/m60pgo): F7 also writes the call counters
PGO=work/build/m60pgo/libInfamous2Game.so
if [ -f "$PGO" ] && [ "${KZ_FPS:-60}" = 60 ]; then
  export PS3_GAME_MODULE=$D/$PGO LLVM_PROFILE_FILE=$OUT/cur.profraw; echo "instrumented module: call counters at each F7"; fi
DS_CHEATS_PROBE=1 env -u IN_NIX_SHELL ./run.sh "$@"
sleep 3
# the probe hooks' own records (cheats.cpp) and the game's log: kept even without perf samples
cp work/logs/last_run_err.txt "$OUT/game_err.txt" 2>/dev/null
for b in work/logs/probe_*.bin work/logs/probe_ent.txt work/logs/probe_ped.txt work/logs/probe_lod.txt; do [ -f "$b" ] && mv "$b" "$OUT/"; done
if ! ls "$OUT"/perf-*.data >/dev/null 2>&1; then kill $sp 2>/dev/null; echo "no perf samples (perf missing, or the game did not start): probe logs kept in $OUT"; exit 1; fi
wait $sp
cp work/logs/probe_funcmap.txt "$OUT/" 2>/dev/null || echo "no function map (F7 was never pressed?)"
data=$(ls "$OUT"/perf-*.data 2>/dev/null | head -1)
if [ -n "$data" ] && [ -f "$OUT/probe_funcmap.txt" ]; then
  python3 -I tools/ds_probe_report.py "$data" "$OUT/game_err.txt" "$OUT/probe_funcmap.txt" > "$OUT/report.txt" 2>&1
  echo "report: $OUT/report.txt"
fi
echo "probe session saved in $OUT"
