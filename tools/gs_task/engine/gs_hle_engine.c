/* gs_hle_engine.c -- the gs_task (spu_0003) HLE inside the game module (tools/gs_task/hle validated it
 * against the fight oracle: 58,118 of 58,127 commands).
 *
 * The task's main loop hands each command to 0x079B0, which takes a worker; the dispatcher 0x04F00 then
 * runs the workers' states over many passes, each waiting for its DMA. Here 0x079B0 is a native entry
 * that runs the command to its end at once, on the task's own context and local store: the handler and
 * the state methods are the task's own code (region_cmd.c, translated by tools/gs_task/gsnative.py), but
 * its DMA functions are native -- the transfer is done immediately through the engine's DMA path (the
 * same copy, coherence and RSX notification) and the slot marked complete, so no state ever waits.
 * When it returns the worker is back on the free stack and the main loop's dispatcher finds nothing.
 * DS_GS_HLE=0: off (the task runs as lifted). */
#include "../spu_0003_at_0126A580/spu_recomp.h"
#include "spu_helpers.h"
#include "spu_dma.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int gs_cmd_region(spu_context* ctx, uint32_t entry);
int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));

static inline uint32_t lsw(spu_context* c, uint32_t a)
{
    const uint8_t* p = SPU_LS_BASE(c) + (a & 0x3FFFCu);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void slsw(spu_context* c, uint32_t a, uint32_t v)
{
    uint8_t* p = SPU_LS_BASE(c) + (a & 0x3FFFCu);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
#define RG(c, n) ((c)->gpr[n]._u32[0])

/* one transfer as legal DMA pieces (the task's 0xB540 does the same split): small naturally aligned
 * pieces up to a 16-byte boundary, then whole lines up to 16 KB at a time */
static void xfer(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size, int put)
{
    const uint32_t cmd = put ? 0x20u : 0x40u;
    lsa &= SPU_LS_MASK;
    if (((lsa ^ ea) & 15u) && size) {
        static int n_; if (n_++ < 4) fprintf(stderr, "[gs-hle] misaligned transfer lsa 0x%05X ea 0x%08X size %u\n", lsa, ea, size);
    }
    while (size) {
        uint32_t n;
        if ((ea & 15u) || size < 16) {
            n = 8;
            while (n > 1 && ((ea & (n - 1)) || n > size || ((ea & 15u) + n) > 16)) n >>= 1;
        } else {
            n = size & ~15u;
            if (n > 0x4000u) n = 0x4000u;
        }
        mfc_do_transfer_lean(c, lsa, ea, n, cmd);
        lsa += n; ea += n; size -= n;
    }
}
static inline void slot_done(spu_context* c, uint32_t slot) { if (slot & SPU_LS_MASK) slsw(c, slot, 3); }

/* the DMA functions: r3 pool, r4 slot, r5 local store, r6 guest address, r7 size */
void gsh_nop(spu_context* c) { (void)c; }
void gsh_get(spu_context* c) { xfer(c, RG(c, 5), RG(c, 6), RG(c, 7), 0); slot_done(c, RG(c, 4)); }
void gsh_put(spu_context* c) { xfer(c, RG(c, 5), RG(c, 6), RG(c, 7), 1); slot_done(c, RG(c, 4)); }
void gsh_put_any(spu_context* c) { gsh_put(c); }
/* list GETs, walked like the engine's mfc_run_list: an element lands at the destination's line with its
 * address's low 4 bits; the destination then moves on by whole lines */
static void getl(spu_context* c, uint32_t lsa, uint32_t list, uint32_t n, uint32_t slot)
{
    uint32_t dest = lsa & SPU_LS_MASK;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t sz = lsw(c, list + 8u * i) & 0x7FFFu, ea = lsw(c, list + 8u * i + 4);
        if (!sz) continue;
        xfer(c, (dest & ~15u) | (ea & 15u), ea, sz, 0);
        dest = (dest & ~15u) + ((sz + 15u) & ~15u);
    }
    slot_done(c, slot);
}
void gsh_getl_slot(spu_context* c) { getl(c, RG(c, 5), (RG(c, 4) + 16u) & SPU_LS_MASK, RG(c, 6), RG(c, 4)); }
void gsh_getl(spu_context* c)      { getl(c, RG(c, 5), RG(c, 6) & SPU_LS_MASK, RG(c, 7), RG(c, 4)); }

/* ---- the entry */
static void call(spu_context* c, uint32_t entry, uint32_t r3, uint32_t r4, u128 sp)
{
    c->gpr[0] = spu_link(0x3FFF0u);           /* a link no code of the task contains: the region returns there */
    c->gpr[1] = sp;
    c->gpr[3] = spu_link(r3);
    c->gpr[4] = spu_link(r4);
    gs_cmd_region(c, entry);
}
static uint64_t s_cmds, s_passes, s_left;
static int gs_hle_79B0(spu_context* c)
{
    const u128 r0 = c->gpr[0], r1 = c->gpr[1];
    const uint32_t pool = RG(c, 3) & SPU_LS_MASK, cmd = RG(c, 4) & SPU_LS_MASK;
    call(c, 0x79B0u, pool, cmd, r1);
    int i = 0;
    for (; i < 64 && lsw(c, pool + 0xC0); i++) {
        call(c, 0x6200u, pool, 0, r1);         /* the main loop's order: finish DMAs, recycle, dispatch */
        call(c, 0x6990u, pool, 0, r1);
        call(c, 0x4F00u, pool, 0, r1);
    }
    call(c, 0x6200u, pool, 0, r1);
    call(c, 0x6990u, pool, 0, r1);
    s_cmds++; s_passes += (uint64_t)i;
    if (lsw(c, pool + 0xC0)) {
        s_left++;
        static int n_; if (n_++ < 8) fprintf(stderr, "[gs-hle] command %u: %u worker(s) still running after %d passes\n",
                                             lsw(c, cmd), lsw(c, pool + 0xC0), i);
    }
    if ((s_cmds & ((1u << 20) - 1)) == 0)
        fprintf(stderr, "[gs-hle] %llu commands, %.2f dispatcher passes each, %llu left running\n",
                (unsigned long long)s_cmds, (double)s_passes / (double)s_cmds, (unsigned long long)s_left);
    c->gpr[0] = r0; c->gpr[1] = r1;
    return 1;                                  /* the caller returns as 0x079B0 would (SPU_RET to r0) */
}

__attribute__((constructor)) static void gs_hle_register(void)
{
    const char* e = getenv("DS_GS_HLE");
    if (e && *e == '0') return;
    spu_native_register(4, 0x79B0, gs_hle_79B0);
    fprintf(stderr, "[gs-hle] gs_task commands run natively at 0x079B0 (DS_GS_HLE=0: off)\n");
}
