#!/usr/bin/env bash
# Runs Yakuza: Dead Souls (BLUS-30826) on the LLE engine (Linux/Vulkan).
#   ./run.sh                 play          KZ_TIMEOUT=40 ./run.sh   debug run, killed after 40 s
# Logs: work/logs/last_run_{out,err}.txt. Extra env vars pass through.
set -u
D=$(cd "$(dirname "$0")" && pwd)
# (2026-12-02) the in-game menu's settings (F2: $XDG_CONFIG_HOME/deadsouls-port/settings.ini) are the base: a key
# set there becomes this run's value unless the environment already sets it -- the defaults below
# (${VAR:-default}) used to win over the menu (RENDER_SCALE stayed 1080p whatever the player chose).
_ini=${XDG_CONFIG_HOME:-$HOME/.config}/deadsouls-port/settings.ini
if [ -f "$_ini" ]; then
  while IFS='=' read -r _k _v; do
    case "$_k" in ''|'#'*|*[!A-Za-z0-9_]*) continue ;; esac
    [ -z "${!_k+x}" ] && { export "$_k=$_v"; _ini_keys="${_ini_keys:-} $_k"; }
  done < "$_ini"
fi
unset _ini _k _v
W=$D/work
BIN=${KZ_EXE:-$W/build/KenzanRecomp}
# KZ_ASAN=1: the AddressSanitizer engine (work/build-asan), to catch the boot-time heap corruption
# ("malloc(): unaligned tcache chunk"). SDL3 preloaded: sdl2-compat cannot dlopen it under ASan.
if [ -n "${KZ_ASAN:-}" ]; then BIN=$W/build-asan/KenzanRecomp; export LD_PRELOAD=/nix/store/9jr57qbn2jjcsryx36dga15ny3x6nc2a-sdl3-3.4.10-lib/lib/libSDL3.so.0
  export LD_LIBRARY_PATH=$(cat "$W/asan_ldpath.txt")${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
  export ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:detect_odr_violation=0:verify_asan_link_order=0; fi
EBOOT=$W/EBOOT.elf; export PS3_VFS_ROOT=${PS3_VFS_ROOT:-$D/game}
# kenzan.ini (the launcher's settings; the in-game menu's Frame rate writes fps= there): its fps
# is the default when KZ_FPS is not given
export KZ_INI=$D/deadsouls.ini
if [ -z "${KZ_FPS:-}" ] && [ -f "$KZ_INI" ]; then KZ_FPS=$(sed -n 's/^fps=\([0-9]*\).*/\1/p' "$KZ_INI" | tail -1); fi
# pedestrians= (the launcher's Performance page; the game's F2 menu changes it live): normal / reduced / minimal
if [ -z "${DS_PEDESTRIANS:-}" ] && [ -f "$KZ_INI" ]; then DS_PEDESTRIANS=$(sed -n 's/^pedestrians=\([a-z]*\).*/\1/p' "$KZ_INI" | tail -1); fi
export DS_PEDESTRIANS=${DS_PEDESTRIANS:-reduced}   # (2026-12-06) the launcher's default too
export KZ_FPS=${KZ_FPS:-60}   # (2026-11-27) 60, as documented below: with no ini setting it fell to 30
# the controls (input.toml: the launcher's Controls tab and the in-game F2 > Controls both edit it)
export PS3_INPUT_MAP=${PS3_INPUT_MAP-$D/input.toml}
# KZ_FPS=60 (default): the community 60 FPS patch (RPCS3 patch.yml "Framerate - Core: 60 FPS", Pakundo)
# applied to the EBOOT (tools/apply_rpcs3_patch.py -> work/EBOOT_60.elf) and lifted into its own module.
# KZ_FPS=30: the game as shipped.
# KZ_FPS=120: the patch's "Framerate - Core: 120 FPS" (EBOOT_120.elf, its own module), the vblank at 120 Hz.
#   120 everywhere outside the festival; the festival drops to ~40 (main thread: PPU<->SPU store coherence).
if [ "${KZ_FPS:-60}" = 120 ] && [ -f "$W/EBOOT_120.elf" ] && [ -f "$W/build/libInfamous2Game_120.so" ]; then
  EBOOT=$W/EBOOT_120.elf; export PS3_VFS_ROOT=${PS3_VFS_ROOT:-$D/game} KZ_VBLANK_HZ=${KZ_VBLANK_HZ:-120}
  export PS3_GAME_MODULE=${PS3_GAME_MODULE:-$W/build/libInfamous2Game_120.so}
elif [ "${KZ_FPS:-60}" = 60 ] && [ -f "$W/EBOOT_60.elf" ] && [ -f "$W/build/libInfamous2Game_60.so" ]; then
  EBOOT=$W/EBOOT_60.elf; export PS3_VFS_ROOT=${PS3_VFS_ROOT:-$D/game}
  export PS3_GAME_MODULE=${PS3_GAME_MODULE:-$W/build/libInfamous2Game_60.so}
fi
mkdir -p "$W/hdd0" "$W/hdd1" "$W/no_flash" "$W/logs"
rm -rf "$W/hdd1/cache"
export PS3_TITLE="Yakuza: Dead Souls (ps3recomp LLE)"
export PS3_HDD0_ROOT=$W/hdd0 PS3_HDD1_ROOT=$W/hdd1 PS3_DEV_FLASH=$W/no_flash PS3_NP_STRICT_OFFLINE=1
export PS3_GAME_MODULE=${PS3_GAME_MODULE:-$W/build/libInfamous2Game.so}
# (2026-12-01) native job-chain runner (DS_NATIVE_CHAIN=1): while the chain is emulated the shadow executor
# checks job shapes the runner has not verified; verified ones are kept in work/nchain_shapes.txt
# DS_NATIVE_SHADOW=1: differing native jobs saved as bench cases in work/njob_cases
# (2026-12-01) default ON: native chain + native jobs (heavy map held 60). DS_NATIVE_CHAIN=0 DS_NATIVE_JOBS=0: emulated.
# The native gs_task froze twice on 2026-12-01 (credit lost in its ring queue; --regs mem regen, since reverted); now default, see below.
export DS_NATIVE_CHAIN=${DS_NATIVE_CHAIN:-1} DS_NATIVE_JOBS=${DS_NATIVE_JOBS:-1}
# (2026-12-01) renderer port: the native draw emitter (0x00EABA74) and the gs task's hole blocks as direct records,
# both checked in the heavy map (0 = off)
export DS_PXN_DRAW=${DS_PXN_DRAW:-1} PXN_GS_BLOCK=${PXN_GS_BLOCK:-1}
# (2026-12-01) the gs_task as a native thread (zz_nt_gs: torn-line guard, idle sleeps); heavy map 60 fps, main thread
# 81 -> 71% (no SPU coherence on its ring). DS_GS_TASK_NATIVE=0: the emulated SPU task
export DS_GS_TASK_NATIVE=${DS_GS_TASK_NATIVE:-1}
# (2026-12-01) renderer port, step 2: calls per 5 s of the gfx layer draw functions ([pxd] lines), passively
export DS_PXD_CENSUS=${DS_PXD_CENSUS:-0} DS_GFX_CENSUS=${DS_GFX_CENSUS:-0} DS_GS_TYPE_STAT=${DS_GS_TYPE_STAT:-0}   # (off: ~3-5% of the main thread at 6000 draws/frame)
# the draw engine's delta counters ([delta] lines: draws/frame, what each draw had to recompute and why)
export PS3RECOMP_ENG_DELTA_STATS=${PS3RECOMP_ENG_DELTA_STATS:-1}
# shader program misses/hits every 600 frames ([progstats]): what a direct shader identity would save
export PS3RECOMP_ENG_PROG_STATS=${PS3RECOMP_ENG_PROG_STATS:-0}   # (off: ~4% of the draw engine in crowds)
if [ "${DS_NATIVE_SHADOW:-0}" = 1 ]; then mkdir -p "$W/njob_cases"; export DS_NATIVE_SHADOW_DUMP=${DS_NATIVE_SHADOW_DUMP:-$W/njob_cases}; fi
if [ "${DS_NATIVE_CHAIN:-0}" = 1 ]; then
  export DS_NATIVE_CHAIN_SHAPES_FILE=${DS_NATIVE_CHAIN_SHAPES_FILE:-$W/nchain_shapes.txt}
fi
# Kenzan GPU sync (engine/libs/video/cellGcmSys.c "(Kenzan)"): the flip-sequence semaphore 3 nobody releases.
export GCM_SEMA_ACQUIRE=${GCM_SEMA_ACQUIRE:-1} GCM_SEMA_ACQUIRE_MS=${GCM_SEMA_ACQUIRE_MS:-50}
# Rumble off: with it on, 2 of 2 boots died in malloc ("unaligned tcache chunk", heap corrupted before the
# first present; 2026-11-22), none with it off. PS3_RUMBLE=1 turns it on (cellPad.c rumble path to check).
export PS3_RUMBLE=${PS3_RUMBLE:-0}
export GCM_NO_TITLE_RECYCLE=${GCM_NO_TITLE_RECYCLE:-1}
# (Dead Souls) a self-JUMP park waits for its patch as the hardware does (the SPU-built command
# blocks of a cutscene load took longer than the 50 ms default; the resync dropped their fences).
export GCM_PARK_GRACE_MS=${GCM_PARK_GRACE_MS:-600000}
# (Dead Souls) crowds: the NV3089 blits copied every GPU render target back to guest memory, each
# a synchronous GPU wait on the RSX thread (half its time where crowds dropped the game to 20 fps);
# nothing visible needs them (user-checked 2026-11-25). PS3RECOMP_ENG_WRITEBACK=3 = the engine default.
export PS3RECOMP_ENG_WRITEBACK=${PS3RECOMP_ENG_WRITEBACK:-0}
# (Dead Souls) Vulkan command recording on a worker thread (vk_threaded_rec.h, ported to Linux
# 2026-11-27): the driver's share of the RSX thread moves off it. Heavy map 53 -> 56.4 fps.
export PS3RECOMP_VK_THREADED=${PS3RECOMP_VK_THREADED:-1}
# (Dead Souls) the RSX on two threads (rsx_split.c, ported to Linux 2026-11-27): FIFO walk + dispatch on
# one, the draw engine on another. Crowded fight 51.6 -> 54.9 fps; walker 30%, engine 40% of a core.
# 2026-11-28: off by default at the user's request (PS3_RSX_SPLIT=1 ./run.sh turns it back on)
export PS3_RSX_SPLIT=${PS3_RSX_SPLIT:-1}   # 2026-12-01: back on (heavy map: engine 70% + walker 32% instead of one thread at 88%)
# (Dead Souls) which SPU last wrote a corrupt command-ring word, printed with "FIFO JUMP to unmapped IO" --
# the FIFO-corruption hunt (2026-11-27). Off by default since the corruption was fixed (recycle park
# rule): perf showed it at ~1.6% of the gs_task thread (a note and a clock read per SPU PUT). The engine
# tests the variable's PRESENCE, so DS_FIFO_WRITERS=1 ./run.sh turns it back on.
[ -n "${DS_FIFO_WRITERS:-}" ] && export DS_FIFO_WRITERS
# (Dead Souls) the fragment-program memo sized for this game (engine default 8, tuned on inFAMOUS 2):
# the heavy map binds well over 64 programs a frame; 8 -> 64 took its program lookups 4.3 -> 1.0 ms a frame
export PS3RECOMP_ENG_FP_MEMO=${PS3RECOMP_ENG_FP_MEMO:-2048}   # (2026-12-01) heavy map: ~1460 bindings a frame
# (Dead Souls) the game's own MLAA (Edge Post, SPU image 6): with the write-back off the frame never
# reaches guest memory, so the SPUs anti-aliased a stale image and the GPU never read the result
# (checked 2026-11-27: its writes painted magenta never showed; frames bit-identical with it off).
# Off by default -- the backend's SMAA (PS3RECOMP_AA=smaa) is the anti-aliasing on screen -- by
# zeroing byte 0x22 of each Edge Post stage the task fetches (LS 0x3170, 0x40 bytes): the stages
# then have no work, the job protocol is untouched. CPU in the menu 208% -> 145%, 5 min stable.
# DS_GAME_MLAA=1 runs it again (for an A/B, or with PS3RECOMP_ENG_WRITEBACK=3).
if [ "${DS_GAME_MLAA:-0}" != 1 ] && [ -z "${DS_TASK_POKE:-}" ]; then
  export DS_TASK_POKE=6:3170:40:0x22=0x00
  # and the RSX copies of the frame into and out of the MLAA buffer: 4 x 3 MB a frame for nothing
  export DS_SKIP_MLAA_BLITS=${DS_SKIP_MLAA_BLITS:-1}
fi
# menus presented ~600 fps (nothing paces them): present at most 60 a second (the game runs at 30)
# (Dead Souls, 2026-11-27) ONE 60 Hz clock: the flip completes when the frame is presented
# (GCM_FLIP_IMMEDIATE=1) and the host frame cap is off -- the guest flip limiter (PS3_FLIP_LIMIT, one
# flip per vblank) is the pace. With both clocks a frame a little over 16.7 ms waited for the next beat
# (heavy map ~55 fps); with one: 60 locked there. GCM_FLIP_IMMEDIATE=0 PS3RECOMP_FPS_CAP=60 = before.
export GCM_FLIP_IMMEDIATE=${GCM_FLIP_IMMEDIATE:-1}
# (2026-12-01) host cap OFF by default: at 65 it held the second of two back-to-back flips ~14 ms (heavy map,
# native jobs: frames alternating 13/27 ms, 52 fps); the guest flip limiter already paces at 60 (menu: 60/s either way)
# 2026-12-01: cap 0 froze once (gs_task native spinning on yields); back to 65, now with one frame of credit
# (PS3RECOMP_FPS_CAP_CREDIT, rsx_vulkan_backend.c vk_frame_limit) so a frame after a late one is not held
export PS3RECOMP_FPS_CAP=${PS3RECOMP_FPS_CAP:-65}
# (Dead Souls) the game's own pace: at most one flip per vblank (engine cellGcmSys.c PS3_FLIP_LIMIT,
# what RPCS3's frame limiter does; without it light scenes ran up to 118 flips/s at 2x speed), and
# the vblank at 60 Hz exactly (the default 16 ms tick is 62.5 Hz: everything 4% fast)
export PS3_FLIP_LIMIT=${PS3_FLIP_LIMIT:-1} KZ_VBLANK_HZ=${KZ_VBLANK_HZ:-60}
# Flip semaphore (label 0x30) freed and label 1 cleared at the vblank after the present (cellGcmSys.c
# KZ_FLIPSEMA / KZ_VSYNC), as the display does: the title paces itself, no 50 ms give-up per frame.
# (The menu blinking with them was the engine presenting "buffer 7": rsx_draw_engine.c sink_flip.)
export KZ_FLIPSEMA=${KZ_FLIPSEMA:-1} KZ_VSYNC=${KZ_VSYNC:-1}
# inFAMOUS 2 enhancement defaults that are not Kenzan's: shadow maps at the PS3 size (2x = the engine default).
export PS3RECOMP_SHADOW_RES=${PS3RECOMP_SHADOW_RES:-1}
# Black spots on characters: the shadow-mask pass (fp fafb66cb1802b231, 780 draws) re-draws the scene with
# a depth-equal test and another vertex program; FMA contraction made its depth differ by ULPs, the test
# failed in random pixels and the mask read "shadowed" there. NoContraction in every vertex program fixes it.
export PS3RECOMP_VP_PRECISE=${PS3RECOMP_VP_PRECISE:-1}
# Internal resolution 1080p (1.5x of the PS3's 720p), the user's monitor; 720p/1440p/4k also take.
export PS3RECOMP_RENDER_SCALE=${PS3RECOMP_RENDER_SCALE:-1080p}
# Live knobs: edit work/toggles.txt while the game runs (NAME=value per line, re-read every 250 ms).
export PS3_TOGGLE_FILE=${PS3_TOGGLE_FILE:-$W/toggles.txt}
# The inFAMOUS 2 native job rewrites, by job number: not Kenzan's jobs.
export PS3_NATIVE_JOBS=${PS3_NATIVE_JOBS:-0} PS3_NATIVE_CULL=${PS3_NATIVE_CULL:-0} PS3_NATIVE_ANIM=${PS3_NATIVE_ANIM:-0}
# touch work/bt_now while the game is frozen: every thread prints its stack to the log
# (diag, off) KZ_WATCH_EA=<hex EA>: hardware write watch on a main-stack slot (stubs.cpp); traps on every write
# (diag, off) SPU_PUT_RANGE=<lo>,<hi>: log SPU DMA writes into that range
export KZ_FLIPMARK=${KZ_FLIPMARK:-1}
export KZ_BT_TRIGGER=${KZ_BT_TRIGGER:-$W/bt_now}
# touch work/fplog_now: the next frame's fragment programs are listed in the log ([kzfp])
export KZ_FPLOG_TRIGGER=${KZ_FPLOG_TRIGGER:-$W/fplog_now}
# touch work/shdump_now: the next frame's shadow map and shadow mask are saved in work/shdump
export KZ_SHDUMP_TRIGGER=${KZ_SHDUMP_TRIGGER:-$W/shdump_now} KZ_SHDUMP_DIR=${KZ_SHDUMP_DIR:-$W/shdump}
# echo <fp hex> > work/vpcap_now (or KZ_VPCAP_FP=<fp>): the next draw's vertex program inputs, for tools/rsx_vp_ref.py
export KZ_VPCAP_TRIGGER=${KZ_VPCAP_TRIGGER:-$W/vpcap_now} KZ_VPCAP_DIR=${KZ_VPCAP_DIR:-$W/vpcap}
# touch work/step_now: the next frame stepped draw by draw (work/step/NN_DDDD_target.ppm + NN_index.txt)
# echo "pad" > work/kzwatchr_now: who reads the pad buttons (8 s of [kzbt] lines; tools/kz_symbolize.py)
export KZ_WATCHR_TRIGGER=${KZ_WATCHR_TRIGGER:-$W/kzwatchr_now}
export KZ_STEP_TRIGGER=${KZ_STEP_TRIGGER:-$W/step_now} KZ_STEP_DIR=${KZ_STEP_DIR:-$W/step}
# (diag) [kzshmap]: blits, depth targets and draws touching the shadow maps' memory
# export KZ_SHMAP_LOG=1
export PS3RECOMP_VK_WINDOW=${PS3RECOMP_VK_WINDOW:-1} PS3RECOMP_VK_GUEST_PROGRAMS=1   # PS3RECOMP_VK_WINDOW=0: no window (tests run in the background)
export PS3RECOMP_SPIRV_CACHE=${PS3RECOMP_SPIRV_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/deadsouls-lle/spirv}
mkdir -p "$PS3RECOMP_SPIRV_CACHE"
# (2026-11-30) whole-pipeline timeline for a play session: with work/ftrace_armed present (and not a test run) the
# frame tracer (PS3_FTRACE) is armed but off; touch work/ftrace_go to record 10 s; written at exit to work/logs/ftrace_<time>.txt
if [ -f "$W/ftrace_armed" ] && [ -z "${KZ_TIMEOUT:-}" ] && [ -z "${PS3_FTRACE:-}" ]; then
  export PS3_FTRACE=0:40:$W/logs/ftrace_$(date +%Y%m%d-%H%M%S).txt PS3_FTRACE_TRIGGER=$W/ftrace_go; rm -f "$W/ftrace_go"
fi
# (2026-12-01) live A/B of the dsja hand natives (occlusion 0x0FD8, camera test 0x1588): work/dsjahand_off present = off
export DS_DSJA_HAND_OFF_FILE=${DS_DSJA_HAND_OFF_FILE-$W/dsjahand_off}
# (2026-11-30) live A/B of the gs command block store (func_00E99380 hand patch): work/cmdblock_off present = off
export DS_CMDBLOCK_OFF_FILE=${DS_CMDBLOCK_OFF_FILE-$W/cmdblock_off}
# (2026-11-30) live A/B of the PPU->SPU notify split (spu_coherency.c): work/cohsplit_on present = split on,
# work/splitcheck_on present = DS_SPLIT_CHECK on (logs a skip a live reservation contradicts, and notifies anyway)
export PS3_SPU_COH_SPLIT_FILE=${PS3_SPU_COH_SPLIT_FILE-$W/cohsplit_on} PS3_SPU_SPLIT_CHECK_FILE=${PS3_SPU_SPLIT_CHECK_FILE-$W/splitcheck_on}
# (2026-11-30) live A/B of the GETLLAR park watch (spu_coherency.c): touch work/parkwatch_off = off, rm = on
export PS3_SPU_PARK_WATCH_OFF=${PS3_SPU_PARK_WATCH_OFF-$W/parkwatch_off}   # (2026-11-30) the file is present by default: OFF (heavy map A/B: +2..6 fps for +1 core)
# (2026-12-03) the same as a plain setting, for the packaged game (defaults.env drops paths): with the file
# there the watch is off, the configuration every long session ran with; the bundles had it ON and the SPURS
# kernels slept through a job post on the player's Windows (main thread waiting on an SPU job, 5 kernels parked)
[ -f "$PS3_SPU_PARK_WATCH_OFF" ] && export PS3_SPU_PARK_WATCH=${PS3_SPU_PARK_WATCH:-0}
# (2026-11-30) dsja job capture for a play session: with work/jobrec_armed present (and not a test run) the
# recorder is ARMED but off; touch work/jobrec_go to record ~6 s of dsja jobs (a few seconds of slowdown),
# into work/jobrec_play/<time>. Off again by itself; the game is unchanged otherwise.
if [ -f "$W/jobrec_armed" ] && [ -z "${KZ_TIMEOUT:-}" ] && [ -z "${PS3_JOBREC:-}" ]; then
  export PS3_JOBREC=$W/jobrec_play/$(date +%Y%m%d-%H%M%S) PS3_JOBREC_DS=1 PS3_JOBREC_MOD=${PS3_JOBREC_MOD:-161}
  export PS3_JOBREC_MAX=${PS3_JOBREC_MAX:-4000} PS3_JOBREC_TRIGGER=$W/jobrec_go; rm -f "$W/jobrec_go"; mkdir -p "$W/jobrec_play"
fi
[ -n "${KZ_TIMEOUT:-}" ] && export PS3_STDIO_UNBUFFERED=${PS3_STDIO_UNBUFFERED:-1}
# the menu's own keys go back to the game as its settings.ini (the same values): left in the environment, the
# in-game menu would mark every one of them "set by the environment"
for _k in ${_ini_keys:-}; do unset "$_k"; done; unset _k _ini_keys
# KZ_PRINT_ENV=1: print this run's settings (every exported variable) and stop -- the packaging turns them into
# the bundle's defaults.env, so the packaged game runs exactly as ./run.sh does
if [ -n "${KZ_PRINT_ENV:-}" ]; then env; exit 0; fi
run() { if [ -n "${KZ_TIMEOUT:-}" ]; then timeout -s KILL "$KZ_TIMEOUT" "$BIN" "$EBOOT"; else "$BIN" "$EBOOT"; fi; }
cd "$W"
# Test runs (KZ_TIMEOUT) log to last_test_*: a player session may be open and writing last_run_*.
LOG=last_run; [ -n "${KZ_TIMEOUT:-}" ] && LOG=last_test; export LOG
if [ -n "${IN_NIX_SHELL:-}" ]; then run >"$W/logs/${LOG}_out.txt" 2>"$W/logs/${LOG}_err.txt"
else export -f run; export BIN EBOOT KZ_TIMEOUT W
  # nix-shell's own messages (downloads, errors) go to logs/nix_shell.txt: a failure there used to be silent
  nix-shell "$D/../shell.nix" --run 'run >"$W/logs/${LOG}_out.txt" 2>"$W/logs/${LOG}_err.txt"' 2>"$W/logs/nix_shell.txt"
  ns=$?; if [ $ns -ne 0 ] && grep -qi 'error' "$W/logs/nix_shell.txt"; then
    echo "nix-shell failed (exit $ns), the game did not start:"; grep -i -m5 'error' "$W/logs/nix_shell.txt"; fi; fi
echo "exit=$?  logs: $W/logs/${LOG}_{out,err}.txt"
# A session without KZ_TIMEOUT (a player's run) keeps its own copy: later test runs overwrite last_run_*.
if [ -z "${KZ_TIMEOUT:-}" ]; then
  ts=$(date +%Y%m%d-%H%M%S); mkdir -p "$W/logs/player"
  cp "$W/logs/last_run_err.txt" "$W/logs/player/$ts-err.txt"; cp "$W/logs/last_run_out.txt" "$W/logs/player/$ts-out.txt"
  echo "player logs: $W/logs/player/$ts-{out,err}.txt"
fi
