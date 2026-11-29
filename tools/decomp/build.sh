#!/usr/bin/env bash
# build.sh <bench name> -- the bench with the module's flags for lifted PPU code (tools/build_module.py)
set -e
H=$(cd "$(dirname "$0")" && pwd); E=$H/../../engine; R=/mnt/SSD/PS3/deadsouls/work/port60/recompiled
inc="-I$R -I$E/include -I$E/runtime/ppu -I$E/runtime/spu -I$E/runtime/memory -I$E/runtime/syscalls -I$E/runtime/prx -I$E/runtime/platform -I$E/libs/video"
nix-shell -p clang --run "clang++ -x c++ -std=gnu++20 -O2 -DNDEBUG -fno-strict-aliasing -fwrapv -w -ffp-contract=off -march=x86-64-v3 -fno-stack-protector -DPS3RECOMP_RSX_VULKAN -DPS3_GAME_MODULE=1 $inc -I$H $H/$1.cpp -o $H/$1 $H/stub_vm.cpp"
