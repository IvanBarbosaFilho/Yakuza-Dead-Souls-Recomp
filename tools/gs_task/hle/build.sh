#!/usr/bin/env bash
# the oracle test, compiled like the module's SPU code (tools/build_module.py linux_flags, group spu)
set -e
H=$(cd "$(dirname "$0")" && pwd); E=$H/../../../engine
clang -std=gnu17 -O2 -march=x86-64-v3 -fno-strict-aliasing -fwrapv -ffp-contract=off -w \
  -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1 -DSPU_USE_DISPATCH_MT \
  -I"$E/runtime/spu" -I"$E/include" -I"$E/runtime/ppu" -I"$E/runtime/memory" -I"$E/runtime/syscalls" \
  -I"$E/runtime/prx" -I"$E/runtime/platform" \
  -c "$H/region_cmd.c" -o "$H/region_cmd.o" -O${REGION_O:-0} -fno-slp-vectorize -fno-vectorize
clang -std=gnu17 -O2 -march=x86-64-v3 -fno-strict-aliasing -fwrapv -ffp-contract=off -w \
  -DSPU_LS_FASTPATH=1 -DSPU_FLOAT_RZ_ONLY=1 -DSPU_USE_DISPATCH_MT \
  -I"$E/runtime/spu" -I"$E/include" -I"$E/runtime/ppu" -I"$E/runtime/memory" -I"$E/runtime/syscalls" \
  -I"$E/runtime/prx" -I"$E/runtime/platform" \
  "$H/gs_hle.c" "$H"/leaf_*.c "$H/hle_test.c" "$H/region_cmd.o" -o "$H/hle_test" "$@"
