/* gs_dma_native.c -- the gs_task (spu_0003) with instant DMA: its own lifted code runs as always (main
 * loop, dispatcher, workers), but its DMA functions are native entries (SPU_NATIVE_FILE) that do the
 * transfer at once through the engine's DMA path (the same copy, coherence and RSX notification) and
 * mark the slot complete (state 3). A state that waits for its DMA finds it done on its next pass; the
 * tag poll 0x6248 and the wait 0x7C00 have nothing left to do. tools/gs_task/hle validated these
 * functions against the fight oracle. DS_GS_DMA=0: off. */
#include "../spu_0003_at_0126A580/spu_recomp.h"
#include "spu_helpers.h"
#include "spu_dma.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sched.h>
#include "spu_coherency.h"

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

/* one transfer as legal DMA pieces (the task's 0xB540 split): naturally aligned small pieces up to a
 * 16-byte boundary, then whole lines, 16 KB at most each */
static int s_xfer_whole = -1;
static int xfer_whole(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size, int put);
static void xfer(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size, int put)
{
    if (__builtin_expect(s_xfer_whole < 0, 0)) { const char* e = getenv("DS_GS_XFER"); s_xfer_whole = !(e && *e == '0'); }
    if (s_xfer_whole && xfer_whole(c, lsa, ea, size, put)) return;
    const uint32_t cmd = put ? 0x20u : 0x40u;
    lsa &= SPU_LS_MASK;
    if (((lsa ^ ea) & 15u) && size) {
        static int n_; if (n_++ < 4) fprintf(stderr, "[gs-dma] misaligned transfer lsa 0x%05X ea 0x%08X size %u\n", lsa, ea, size);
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
/* the whole transfer in one pass: mfc_do_transfer_lean's steps (spu_dma.h) once for the range instead of
 * once per legal piece -- the committed-memory check, the GET copy and its overlay note, the PUT copy
 * with the lock-line coherence of every 128-byte line it touches, and one call of the PUT hook (the RSX
 * FIFO watcher, gcm_note_spu_put) for the range. DS_GS_XFER=0: the pieces through the lean path. */
static int xfer_whole(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size, int put)
{
    lsa &= SPU_LS_MASK;
    if (!size) return 1;
    if (lsa + size > SPU_LS_SIZE || !mfc_ea_range_committed(ea, size)) return 0;     /* the lean path decides */
    uint8_t* ls_ptr = &c->ls[lsa];
    uint8_t* ea_ptr = vm_base + ea;
    if (!put) {
        spu_get_copy(ls_ptr, (const uint8_t*)ea_ptr, size);
        SPU_EDGE_VP_AFTER_GET(ls_ptr, size);
        { extern void spu_overlay_note_get(spu_context*, uint32_t, const uint8_t*, uint32_t);
          spu_overlay_note_get(c, ea, (const uint8_t*)ls_ptr, size); }
        return 1;
    }
    if (ea < 0x10000u) return 0;
    extern int  spu_coh_is_reserved(uint32_t);
    extern void spu_coh_notify_write_except(uint32_t, const void*);
    const uint32_t a0 = ea & ~127u, a1 = (ea + size - 1u) & ~127u;
    int span_reserved = 0;
    for (uint32_t a = a0; ; a += 128u) { if (spu_coh_is_reserved(a)) { span_reserved = 1; break; } if (a == a1) break; }
    if (span_reserved) {
        const uint64_t llm = spu_lockline_mask_range(ea, size);
        spu_lockline_lock_mask(llm);
        spu_put_copy(ea, ea_ptr, ls_ptr, size);
        for (uint32_t a = a0; ; a += 128u) { if (spu_coh_is_reserved(a)) spu_coh_notify_write_except(a, c); if (a == a1) break; }
        spu_lockline_unlock_mask(llm);
    } else {
        spu_put_copy(ea, ea_ptr, ls_ptr, size);
        for (uint32_t a = a0; ; a += 128u) {
            if (spu_coh_is_reserved(a)) {
                const uint64_t llm = spu_lockline_mask_ea(a);
                spu_lockline_lock_mask(llm); spu_coh_notify_write_except(a, c); spu_lockline_unlock_mask(llm);
            }
            if (a == a1) break;
        }
    }
    { extern void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
      if (g_spu_put_hook) g_spu_put_hook(ea, size); }
    return 1;
}

static inline void slot_done(spu_context* c, uint32_t slot) { if (slot & SPU_LS_MASK) slsw(c, slot, 3); }

/* the DMA functions' arguments: r3 pool, r4 slot, r5 local store, r6 guest address, r7 size; they
 * return r3 unchanged (the pool) */
static int n_get(spu_context* c) { xfer(c, RG(c, 5), RG(c, 6), RG(c, 7), 0); slot_done(c, RG(c, 4)); return 1; }
static int n_put(spu_context* c) { xfer(c, RG(c, 5), RG(c, 6), RG(c, 7), 1); slot_done(c, RG(c, 4)); return 1; }
static void getl(spu_context* c, uint32_t lsa, uint32_t list, uint32_t n, uint32_t slot)
{
    uint32_t dest = lsa & SPU_LS_MASK;           /* the engine's mfc_run_list walk */
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t sz = lsw(c, list + 8u * i) & 0x7FFFu, ea = lsw(c, list + 8u * i + 4);
        if (!sz) continue;
        xfer(c, (dest & ~15u) | (ea & 15u), ea, sz, 0);
        dest = (dest & ~15u) + ((sz + 15u) & ~15u);
    }
    slot_done(c, slot);
}
static int n_getl_slot(spu_context* c) { getl(c, RG(c, 5), (RG(c, 4) + 16u) & SPU_LS_MASK, RG(c, 6), RG(c, 4)); return 1; }
static int n_getl(spu_context* c)      { getl(c, RG(c, 5), RG(c, 6) & SPU_LS_MASK, RG(c, 7), RG(c, 4)); return 1; }
static int n_none(spu_context* c)      { (void)c; return 1; }   /* nothing is ever in flight */

/* ---- local-store helpers of the task (pure: no channel, no DMA), native. Each was read instruction by
 * instruction: the result in r3 and the bytes written are the SPU code's (the callers use r3 only).
 * 0x0B250 memcpy(r3 dst, r4 src, r5 n) -> dst; quads with byte masks, so exactly n bytes, any alignment.
 * 0x0B3D8 memset(r3 dst, r4 byte, r5 n) -> dst.
 * 0x06CD8 memcmp(r3 a, r4 b, r5 n) -> 1 / -1 at the first unsigned byte that differs, 0 if none. */
static inline uint8_t* lsp(spu_context* c, uint32_t a) { return SPU_LS_BASE(c) + (a & SPU_LS_MASK); }
static inline int ls_span_ok(uint32_t a, uint32_t n) { return (a & SPU_LS_MASK) + n <= SPU_LS_SIZE; }
static int n_memcpy(spu_context* c)
{
    const uint32_t d = RG(c, 3), s_ = RG(c, 4), n = RG(c, 5);
    if (!ls_span_ok(d, n) || !ls_span_ok(s_, n)) return 0;          /* wraps the local store: the SPU code */
    memmove(lsp(c, d), lsp(c, s_), n);
    return 1;                                                         /* r3 = dst, unchanged */
}
static int n_memset(spu_context* c)
{
    const uint32_t d = RG(c, 3), n = RG(c, 5);
    if (!ls_span_ok(d, n)) return 0;
    memset(lsp(c, d), (int)(RG(c, 4) & 0xFFu), n);
    return 1;
}
static int n_memcmp(spu_context* c)
{
    const uint32_t a = RG(c, 3), b = RG(c, 4), n = RG(c, 5);
    if (!ls_span_ok(a, n) || !ls_span_ok(b, n)) return 0;
    const int r = memcmp(lsp(c, a), lsp(c, b), n);
    c->gpr[3] = spu_link(r > 0 ? 1u : r < 0 ? 0xFFFFFFFFu : 0u);
    return 1;
}

/* ---- 0x04F00, the dispatcher, native. For every worker in the list (pool+0xE0, count at pool+0xC0, read
 * again each turn -- a method may add one): r80 = the worker, r81 = pool + 4k, call method_call 0x03C78
 * (lifted: the method itself runs as the task's code); then a worker whose word 0 has bit 31 set is done
 * (the bit cleared, the worker on the frame's done list), else on its active list. Each done worker goes
 * through 0x03BF0 and back on the free stack (pool + 272 + 4 * (12 - count) ...); the active list becomes
 * the worker list. The frame (r1 - 256: saved r80..r87, r0, r1 and the two lists) and every local-store
 * write are the SPU code's, so a strict replay compares it exactly; r3 at the end is what it leaves.
 * DS_GS_DISP=0: off. */
extern void spu_0003_at_0126A580_spu_func_00003C78(spu_context*);
extern void spu_0003_at_0126A580_spu_func_00003BF0(spu_context*);
#define GS_CALL(c, link, fn) do { (c)->gpr[0] = spu_link(link); const int32_t _si = (int32_t)(c)->image_id; \
        (c)->host_depth++; fn(c); spu_drain_call((c), (link)); (c)->host_depth--; spu_img_restore((c), _si); } while (0)
static int n_dispatch(spu_context* c)
{
    const u128 r0 = c->gpr[0], r1 = c->gpr[1];
    u128 sv[8]; for (int i = 0; i < 8; i++) sv[i] = c->gpr[80 + i];
    const uint32_t pool = RG(c, 3) & SPU_LS_MASK, sp0 = RG(c, 1) & SPU_LS_MASK;
    /* the frame, as the prologue writes it */
    spu_ls_write128(c, sp0 - 0x20, sv[1]); spu_ls_write128(c, sp0 - 0x30, sv[2]); spu_ls_write128(c, sp0 - 0x40, sv[3]);
    spu_ls_write128(c, sp0 - 0x50, sv[4]); spu_ls_write128(c, sp0 - 0x60, sv[5]); spu_ls_write128(c, sp0 - 0x70, sv[6]);
    spu_ls_write128(c, sp0 - 0x80, sv[7]); spu_ls_write128(c, sp0 + 0x10, r0);  spu_ls_write128(c, sp0 - 0x10, sv[0]);
    spu_ls_write128(c, sp0 - 0x100, r1);
    const u128 sp = spu_ai(r1, -256);
    const uint32_t f = sp0 - 256;
    c->gpr[1] = sp;
    const u128 r3in = c->gpr[3];
    c->gpr[84] = r3in;
    uint32_t act = f + 32, done = f + 80, ndone = 0, nact = 0;
    for (uint32_t k = 0; k < lsw(c, pool + 0xC0); k++) {
        const uint32_t w = lsw(c, pool + 0xE0 + 4 * k);
        /* the registers as the SPU loop has them, every lane (the methods save them whole on their frames) */
        const u128 r81 = spu_ai(r3in, (int32_t)(4 * k));
        c->gpr[81] = r81;
        c->gpr[82] = spu_ai(sp, (int32_t)(80 + 4 * ndone)); c->gpr[83] = spu_ai(sp, (int32_t)(32 + 4 * nact));
        c->gpr[85] = spu_il((int32_t)k); c->gpr[86] = spu_il((int32_t)ndone); c->gpr[87] = spu_il((int32_t)nact);
        c->gpr[80] = spu_rotqby(spu_ls_read128(c, r81._u32[0] + 0xE0), r81);
        c->gpr[3] = c->gpr[80];
        (void)w;
        GS_CALL(c, 0x4F60u, spu_0003_at_0126A580_spu_func_00003C78);
        const uint32_t f0 = lsw(c, w);
        if ((int32_t)f0 < 0) { slsw(c, w, f0 & 0x7FFFFFFFu); slsw(c, done, w); done += 4; ndone++; }
        else { slsw(c, act, w); act += 4; nact++; }
    }
    const uint32_t cnt = lsw(c, pool + 0xC0);
    const u128 q_cnt = spu_ls_read128(c, pool + 0xC0);
    const u128 r81d = spu_a(c->gpr[84], spu_ai(spu_shli(spu_sfi(q_cnt, 12), 2), 272));
    for (uint32_t i = 0; i < ndone; i++) {
        const uint32_t w = lsw(c, f + 80 + 4 * i);
        const u128 r82 = spu_il((int32_t)(4 * i)), r4 = spu_ai(sp, 80);
        c->gpr[81] = spu_ai(r81d, (int32_t)(4 * (i + 1)));
        c->gpr[82] = spu_ai(r82, 4); c->gpr[83] = spu_il((int32_t)(i + 1));
        c->gpr[85] = spu_rotqby(spu_ls_read128(c, r82._u32[0] + r4._u32[0]), spu_a(r82, r4));
        c->gpr[3] = c->gpr[85];
        GS_CALL(c, 0x5008u, spu_0003_at_0126A580_spu_func_00003BF0);
        slsw(c, pool + 272 + 4 * (12 - cnt) + 4 * i, w);
    }
    for (uint32_t i = 0; i < nact; i++) slsw(c, pool + 0xE0 + 4 * i, lsw(c, f + 32 + 4 * i));
    slsw(c, pool + 0xC0, nact);
    /* the epilogue: r3 as the done loop leaves it (r82 + r1 + 80 in every lane), the rest restored */
    c->gpr[3] = spu_a(spu_il((int32_t)(4 * ndone)), spu_ai(sp, 80));
    for (int i = 0; i < 8; i++) c->gpr[80 + i] = sv[i];
    c->gpr[0] = r0; c->gpr[1] = r1;
    return 1;
}

/* 0x06350, the command ring poll: a GETLLAR of the next ring line (the word at pool+0x1C) into LS 0x37780,
 * whose status 0x06550 reads on the next turn of the main loop. The task only reads the line (it never
 * PUTLLCs it), so here it is copied as the engine's GETLLAR copies it -- a seqlock read against the
 * lock-line writers, the locked copy if it keeps getting torn -- but without a reservation: the PPU's
 * stores to the ring then owe this SPU no coherence notice. The engine parks a GETLLAR spinning on an
 * unchanged line until a store breaks its reservation; with no reservation: a line unchanged for 1 ms
 * of polling sleeps 20 us a turn, before that the turn only yields. (A count of unchanged reads was wrong:
 * the task re-reads the line the PPU is still filling many times a frame, and slept on each -- 17 fps.)
 * DS_GS_RING=0: off. */
static int n_ring_poll(spu_context* c)
{
    static __thread uint8_t last[128];
    static __thread uint64_t same_since;          /* when the line stopped changing (ns), 0 = it just changed */
    const uint32_t pool = RG(c, 3) & SPU_LS_MASK;
    const uint32_t ea = lsw(c, pool + 0x1C) & ~127u;
    uint8_t* ls = SPU_LS_BASE(c) + 0x37780u;
    const uint8_t* mem = vm_base + ea;
    for (unsigned tries = 0;; tries++) {
        if (tries > 64) {
            const uint64_t llm = spu_lockline_mask_ea(ea);
            spu_lockline_lock_mask(llm);
            memcpy(ls, mem, 128);
            spu_lockline_unlock_mask(llm);
            break;
        }
        const uint32_t q = spu_lockline_read_begin(ea);
        memcpy(ls, mem, 128);
        if (spu_lockline_read_valid(ea, q)) break;
    }
    c->atomic_stat = 4;                        /* GETLLAR complete, as the engine reports it */
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    const uint64_t ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
    if (!memcmp(last, ls, 128)) {
        if (!same_since) same_since = ns;
        else if (ns - same_since > 1000000ull) { const struct timespec ts = { 0, 20000 }; nanosleep(&ts, NULL); }
        else sched_yield();
    } else { same_since = 0; memcpy(last, ls, 128); }
    c->gpr[3] = spu_link(0);                   /* the function returns 0 */
    return 1;
}

__attribute__((constructor)) static void gs_dma_register(void)
{
    const char* e = getenv("DS_GS_DMA");
    const int dma_on = !(e && *e == '0');
    static const struct { uint32_t a; int (*f)(spu_context*); } t[] = {
        { 0x5F98, n_get }, { 0x5F28, n_put }, { 0x5EB8, n_put }, { 0x6A30, n_put }, { 0x6668, n_put },
        { 0x5CF8, n_getl_slot }, { 0x5AE0, n_getl }, { 0x6248, n_none }, { 0x7C00, n_none },
    };
    if (dma_on) for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) spu_native_register(4, t[i].a, t[i].f);
    { const char* g = getenv("DS_GS_DISP");
      if (!(g && *g == '0')) { spu_native_register(4, 0x4F00, n_dispatch);
                               fprintf(stderr, "[gs-dma] gs_task dispatcher native (DS_GS_DISP=0: off)\n"); } }
    { const char* h = getenv("DS_GS_LSFN");
      if (!(h && *h == '0')) {
          spu_native_register(4, 0xB250, n_memcpy); spu_native_register(4, 0xB3D8, n_memset); spu_native_register(4, 0x6CD8, n_memcmp);
          fprintf(stderr, "[gs-dma] gs_task memcpy/memset/memcmp native (DS_GS_LSFN=0: off)\n"); } }
    { const char* r = getenv("DS_GS_RING");                /* opt-in: without the reservation the PPU's wake-up is lost (17 fps, 2026-11-28) */
      if (r && *r == '1') { spu_native_register(4, 0x6350, n_ring_poll);
                               fprintf(stderr, "[gs-dma] gs_task ring poll without a reservation (DS_GS_RING=1)\n"); } }
    if (dma_on) fprintf(stderr, "[gs-dma] gs_task DMA is immediate: %u native entries (DS_GS_DMA=0: off)\n", (unsigned)(sizeof t / sizeof t[0]));
}
