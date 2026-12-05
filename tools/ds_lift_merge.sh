#!/usr/bin/env bash
# (Dead Souls) Carry a lifter-side change into a hand-edited lift.
#
#     ds_lift_merge.sh <raw> <raw-changed> <recompiled> <out>      (out must not exist)
#
# <raw> and <raw-changed> are two lifts of the same EBOOT with the same lifter and switches that differ
# only by the change (e.g. lift/ds30/lift_cheats.sh: the cheats' PPU_PATCH_FILE / PPU_HOOK_FILE slots).
# <recompiled> is the lift the module is built from (lift/recompiled60 or 30), with its hand edits.
# Every file that differs between the two raw lifts is merged three ways into <out> (git merge-file:
# base <raw>, ours <recompiled>, theirs <raw-changed>), so the hand edits stay where the change does not
# touch them. Files the change leaves alone are copied as they are. Exit 1 on a conflict (the conflicted
# files keep git's markers and are listed: fix them by hand) or a file layout that differs.
set -u
raw=$1 rawc=$2 rec=$3 out=$4
[ -e "$out" ] && { echo "$out exists"; exit 2; }
for d in "$raw" "$rawc" "$rec"; do [ -d "$d" ] || { echo "no $d"; exit 2; }; done
bad=0
a=$(cd "$raw" && ls *.cpp *.h 2>/dev/null | sort); b=$(cd "$rawc" && ls *.cpp *.h 2>/dev/null | sort)
if [ "$a" != "$b" ]; then echo "the two raw lifts have different files:"; diff <(echo "$a") <(echo "$b"); exit 1; fi
cp -a --reflink=auto "$rec" "$out"
rm -rf "$out"/*.before_* "$out"/backup* 2>/dev/null
n=0
for f in $b; do
  cmp -s "$raw/$f" "$rawc/$f" && continue
  [ -f "$out/$f" ] || { echo "  $f: not in $rec"; bad=1; continue; }
  git merge-file -q -L recompiled -L raw -L changed "$out/$f" "$raw/$f" "$rawc/$f"
  r=$?
  if [ $r -ne 0 ]; then echo "  CONFLICT ($r) in $f"; bad=1; else echo "  merged $f"; fi
  n=$((n + 1))
done
echo "$n file(s) changed -> $out"
exit $bad
