#!/usr/bin/env bash
# bench.sh -- the standard A/B runner. Boots the game WITHOUT a window (PS3RECOMP_VK_WINDOW=0, nothing on
# the screen), N times, and measures each run over the window [warmup, seconds-2]:
#   CPU   the game process's CPU (100% = one core), from /proc/<pid>/stat
#   fps   guest flips per second ([kzflips] lines)
#   errs  50 ms semaphore give-ups, unlifted SPU code, branches to LS 0, SPU spin warnings
# and, with -p, a perf profile summed by category (tools/perf_by_category.py, work/funcmap.tsv).
#
#   tools/bench.sh [-n runs] [-t seconds] [-w warmup] [-p] [-f frames_dir] [-l label] [VAR=VALUE ...]
#
# VAR=VALUE pairs are the variant (e.g. PS3_SPU_LLAR_PARK=0). -f dumps a frame every 60 to
# frames_dir/fNNNNN.ppm (tools/framediff.py compares two such folders; a dump slows the run: not a perf run).
# Logs and profiles: work/bench/<label>-<i>.{err,perf}. One game at a time: a lock in work/bench.
# Prints one line per run and the mean / spread; -o file appends a TSV row per run.
set -u
D=$(cd "$(dirname "$0")/.." && pwd)
N=3 T=45 W=25 PROF=0 FR="" LABEL="" OUT=""
while getopts "n:t:w:pf:l:o:" o; do case $o in
  n) N=$OPTARG;; t) T=$OPTARG;; w) W=$OPTARG;; p) PROF=1;; f) FR=$OPTARG;; l) LABEL=$OPTARG;; o) OUT=$OPTARG;; *) exit 2;; esac; done
shift $((OPTIND - 1))
VARS=("$@")
[ -z "$LABEL" ] && LABEL=$( [ ${#VARS[@]} -gt 0 ] && echo "${VARS[*]}" | tr ' =/' '_-_' || echo base )
B=$D/work/bench; mkdir -p "$B"
exec 9>"$B/.lock"; flock -n 9 || { echo "bench.sh: another bench is running" >&2; exit 1; }
CLK=$(getconf CLK_TCK); M=$((T - 2 - W)); [ $M -lt 4 ] && { echo "bench.sh: -t must exceed -w by 6 s or more" >&2; exit 2; }
cpus=(); fpss=()
[ -n "$FR" ] && { mkdir -p "$FR"; FR=$(cd "$FR" && pwd); }
for i in $(seq 1 "$N"); do
  pre=$(pgrep -f "deadsouls-lle/work/build/KenzanRecomp" | tr '\n' ' ')
  ( sleep "$W"
    P=""; for p in $(pgrep -f "deadsouls-lle/work/build/KenzanRecomp"); do case " $pre " in *" $p "*) ;; *) P=$p;; esac; done
    [ -z "$P" ] && { echo -1 > "$B/.cpu"; exit 0; }
    a=$(awk '{print $14+$15}' /proc/$P/stat 2>/dev/null)
    if [ $PROF = 1 ]; then nix-shell -p perf --run "perf record -F 499 -p $P -o $B/$LABEL-$i.perf -- sleep $M" >/dev/null 2>&1
    else sleep "$M"; fi
    b=$(awk '{print $14+$15}' /proc/$P/stat 2>/dev/null)
    echo $(( (b - a) * 100 / M / CLK )) > "$B/.cpu" ) &
  ( cd "$D" && env PS3RECOMP_VK_WINDOW=0 KZ_FPS=${KZ_FPS:-60} KZ_TIMEOUT="$T" \
        ${FR:+PS3RECOMP_VK_DUMP=$FR/f%05u.ppm PS3RECOMP_VK_DUMP_EVERY=60} "${VARS[@]}" ./run.sh >/dev/null 2>&1 )
  wait
  cp "$D/work/logs/last_test_err.txt" "$B/$LABEL-$i.err"
  L=$B/$LABEL-$i.err
  cpu=$(cat "$B/.cpu")
  fps=$(grep -o "kzflips\] [0-9]* s flips=[0-9]*" "$L" | awk -v w="$W" -v e="$((T - 2))" '{split($4,a,"="); s=$2+0; f=a[2]+0; if (s==w) f0=f; if (s==e) f1=f} END{if (f1>f0) printf "%.1f", (f1-f0)/(e-w); else print -1}')
  errs="gaveup=$(grep -c 'gave up' "$L") unlifted=$(grep -c 'unlifted LS' "$L") ls0=$(grep -c 'branch to LS 0' "$L") spin=$(grep -c 'spu-spin' "$L")"
  echo "$LABEL run $i: CPU ${cpu}%  fps ${fps}  ${errs}"
  [ -n "$OUT" ] && printf "%s\t%d\t%s\t%s\t%s\n" "$LABEL" "$i" "$cpu" "$fps" "$errs" >> "$OUT"
  cpus+=("$cpu"); fpss+=("$fps")
  if [ $PROF = 1 ] && [ -f "$B/$LABEL-$i.perf" ]; then
    nix-shell -p perf python3 --run "python3 '$D/tools/perf_by_category.py' '$D/work/funcmap.tsv' '$B/$LABEL-$i.perf'" 2>/dev/null \
      | sed -n '/^all threads:/,$p' | head -9 | sed 's/^/    /'
  fi
done
printf '%s\n' "${cpus[@]}" | awk -v l="$LABEL" '{s+=$1; q+=$1*$1; n++} END{m=s/n; v=q/n-m*m; if (v<0) v=0; printf "%s: CPU mean %.0f%% (+-%.0f) over %d run(s)", l, m, sqrt(v), n}'
printf '%s\n' "${fpss[@]}" | awk '{s+=$1; n++} END{printf ", fps mean %.1f\n", s/n}'
