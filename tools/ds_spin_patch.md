Hand patch in the lifted PPU code (lift/recompiled60/ppu_recomp_001.cpp, func_000C5FAC, guest 0xC647C):
the main thread's busy-wait on a job's busy word. Helper ds_spin_wait/ds_spin_done inserted after the
includes; calls at loc_000C647C (done) and loc_000C64A0 (wait). Original saved as
scratchpad ppu_recomp_001.cpp.orig (2026-11-27). A relift of recompiled60 drops it: re-apply.
Env: DS_SPIN=0 off; DS_SPIN_PAUSE/YIELD (iterations, 512/4096); DS_SPIN_SLEEP_US (20); DS_SPIN_STAT=1.
