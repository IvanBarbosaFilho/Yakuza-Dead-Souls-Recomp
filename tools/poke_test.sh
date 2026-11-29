#!/usr/bin/env bash
# poke_test.sh "<DS_TASK_POKE value or empty>" <label>: boot to the menu, profile 10 s of it, print the
# share of the given symbols (an experiment harness for task parameters: tools/... DS_TASK_POKE).
D=$(cd "$(dirname "$0")/.." && pwd); SP=${SP:-/tmp}; POKE=$1; LABEL=$2; SYMS=${SYMS:-spu_0005_at_01274200}
cd "$D"
( sleep 32; P=$(pgrep -f "work/build/KenzanRecomp" -n); [ -n "$P" ] && nix-shell -p perf --run "perf record -F 499 -p $P -o $SP/poke_$LABEL.perf -- sleep 10" >/dev/null 2>&1 ) &
env ${POKE:+DS_TASK_POKE=$POKE} DS_TASK_PUTSTAT=${PUTSTAT:-6} KZ_FPS=60 KZ_TIMEOUT=46 ./run.sh >/dev/null 2>&1; wait
L=work/logs/last_test_err.txt
pct=$(nix-shell -p perf --run "perf report -i $SP/poke_$LABEL.perf --no-children --sort sym --stdio 2>/dev/null" | grep -v '^#' | awk -v s="$SYMS" '$0 ~ s {gsub("%","",$1); t+=$1} END{printf "%.1f", t}')
chg=$(grep "task-put" $L | tail -3 | awk '{s+=$(NF-2)} END{printf "%d", NR? s/NR : -1}')
echo "$LABEL: ${SYMS} = ${pct}% of samples | changed ${chg} KB/s | fps $(grep kzflips $L | tail -6 | awk '{split($4,a,"="); if(NR>1) printf "%d ", a[2]-pa; pa=a[2]}')| errs $(grep -c 'gave up\|unlifted LS\|branch to LS 0' $L) $(grep -m1 task-poke $L)"
