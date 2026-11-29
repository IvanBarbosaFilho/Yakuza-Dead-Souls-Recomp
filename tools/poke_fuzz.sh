#!/usr/bin/env bash
# poke_fuzz.sh <image> <pc hex> <size hex> <offsets...>: for every offset, the parameter byte set to 0x00 and
# to 0xFF after the GET at that site (tools/poke_test.sh), one boot each; a table of the task's CPU share,
# the bytes it changes on write-back, fps and errors -> work/logs/poke_fuzz.txt (base run first).
D=$(cd "$(dirname "$0")/.." && pwd); IMG=$1 PC=$2 SZ=$3; shift 3
OUT=$D/work/logs/poke_fuzz.txt; : > "$OUT"
bash "$D/tools/poke_test.sh" "" base | tee -a "$OUT"
for o in "$@"; do for v in 0x00 0xFF; do
  bash "$D/tools/poke_test.sh" "$IMG:$PC:$SZ:$o=$v" "o${o}_$v" | tee -a "$OUT"
done; done
echo DONE | tee -a "$OUT"
