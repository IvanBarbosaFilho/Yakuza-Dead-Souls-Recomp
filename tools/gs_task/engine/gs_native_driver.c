/* gs_native_driver.c -- the gs_task (spu_0003) command interpreter in the game module, native.
 *
 * The task's main loop (0x07B00) hands every command it takes from its ring to 0x079B0, which starts a
 * worker; the dispatcher then runs the workers' state machines over many passes, each waiting for its
 * DMA. Here 0x079B0 is a native entry:
 *   - the command types written by hand (tools/gs_task/hle/gs_hle.c, validated byte for byte against
 *     the fight oracle: 3, 4, 5, 6, 8, 13, 14, 16 -- 98% of the commands) run at once, their output
 *     going to guest memory through the SPU's PUT protocol (coherence, the RSX hook);
 *   - the others (7, 9, 10, 17, 127 ...) run the task's own code to their end: the lifted 0x079B0, then
 *     the main loop's recycle / dispatch passes until the worker is done (the task's DMA is immediate:
 *     gs_dma_native.c), so every command is finished, in order, before the next one starts.
 * Type 5's ring copies use the task's own allocator (pool +0xD0 cursor, 9 MB ring, 0x04CE0) and its
 * IO offset (0x04D38).
 * DS_GS_NATIVE=0: off (the lifted 0x079B0 runs as before). DS_GS_NATIVE_STAT=1: counts every 10 s. */
#include "../spu_0003_at_0126A580/spu_recomp.h"
#include "spu_helpers.h"
#include "spu_dma.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define GS_HLE_ENGINE 1
#include "gs_hle.h"
#include "gs_hle.c"
#include "leaf_080D0.c"
#include "leaf_07D68.c"

int spu_native_register(int image_id, uint32_t addr, int (*fn)(spu_context*));
extern uint8_t* vm_base;

#define GS_CALL(c, link, fn) do { (c)->gpr[0] = spu_link(link); const int32_t _si = (int32_t)(c)->image_id; \
        (c)->host_depth++; fn(c); spu_drain_call((c), (link)); (c)->host_depth--; spu_img_restore((c), _si); } while (0)
#define DRV_POOL 0x0BC90u

static inline uint32_t dlsw(spu_context* c, uint32_t a)
{
    const uint8_t* p = SPU_LS_BASE(c) + (a & 0x3FFFCu);
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static inline void dslsw(spu_context* c, uint32_t a, uint32_t v)
{
    uint8_t* p = SPU_LS_BASE(c) + (a & 0x3FFFCu);
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* the SPU's PUT (spu_dma.h mfc_do_transfer_lean), from a host buffer: the copy, the notify of every
 * reserved line it touches (under their stripes), then the engine's PUT hook */
extern int  spu_coh_is_reserved(uint32_t);
extern void spu_coh_notify_write_except(uint32_t, const void*);
extern uint64_t spu_lockline_mask_ea(uint32_t);
extern uint64_t spu_lockline_mask_range(uint32_t, uint32_t);
extern void spu_lockline_lock_mask(uint64_t);
extern void spu_lockline_unlock_mask(uint64_t);
extern void (*g_spu_put_hook)(uint32_t ea, uint32_t size);
static void drv_put(gs_hle* h, uint32_t ea, const void* src, uint32_t n)
{
    spu_context* c = (spu_context*)h->put_user;
    uint8_t* g = vm_base + ea;
    const uint32_t a0 = ea & ~127u, a1 = (ea + n - 1u) & ~127u;
    int reserved = 0;
    for (uint32_t a = a0; ; a += 128u) { if (spu_coh_is_reserved(a)) { reserved = 1; break; } if (a == a1) break; }
    if (reserved) {
        const uint64_t llm = spu_lockline_mask_range(ea, n);
        spu_lockline_lock_mask(llm);
        spu_put_copy(ea, g, src, n);
        for (uint32_t a = a0; ; a += 128u) { if (spu_coh_is_reserved(a)) spu_coh_notify_write_except(a, c); if (a == a1) break; }
        spu_lockline_unlock_mask(llm);
    } else spu_put_copy(ea, g, src, n);
    if (g_spu_put_hook) g_spu_put_hook(ea, n);
}

/* 0x04CE0 + 0x04D38: a ring copy of `size` bytes -- the cursor (LS 0xBD60) moves down by the size
 * rounded to 128, and starts over 9 MB above the base (0xBD58) when it would pass it; the RSX's
 * offset = cursor - base + the base's IO offset (0xBD5C) */
static uint32_t drv_ring(gs_hle* h, uint32_t size, uint32_t* io_arg)
{
    spu_context* c = (spu_context*)h->put_user;
    const uint32_t cur = dlsw(c, DRV_POOL + 0xD0), base = dlsw(c, DRV_POOL + 0xC8);
    uint32_t nc = (cur - size) & ~127u;
    if (base > nc) nc = base - ((size + 127u) & ~127u) + 0x900000u;
    dslsw(c, DRV_POOL + 0xD0, nc);
    *io_arg = nc - dlsw(c, 0xBD58u) + dlsw(c, 0xBD5Cu);
    return nc;
}

/* DS_GS_NATIVE_CHECK=13,14 (types without local-store side effects): the task's code runs the command, then
 * the native output is compared with what it wrote; each difference is logged with the command */
static uint32_t s_check;
static unsigned long s_chk_n, s_chk_bad;
static const uint8_t* s_chk_cmd;
static void chk_put(gs_hle* h, uint32_t ea, const void* src, uint32_t n)
{
    (void)h;
    const uint8_t* m = vm_base + ea; const uint8_t* q = (const uint8_t*)src;
    uint32_t i = 0; while (i < n && m[i] == q[i]) i++;
    if (i == n) return;
    if (s_chk_bad++ < 40) {
        fprintf(stderr, "[gs-native] CHECK type %u differs at %08X+%u (of %u): task", s_chk_cmd[3], ea, i, n);
        for (uint32_t k = i & ~3u; k < n && k < (i & ~3u) + 24; k += 4) fprintf(stderr, " %02X%02X%02X%02X", m[k], m[k+1], m[k+2], m[k+3]);
        fprintf(stderr, " | native");
        for (uint32_t k = i & ~3u; k < n && k < (i & ~3u) + 24; k += 4) fprintf(stderr, " %02X%02X%02X%02X", q[k], q[k+1], q[k+2], q[k+3]);
        fprintf(stderr, " | cmd");
        for (int k = 0; k < 32; k += 4) fprintf(stderr, " %02X%02X%02X%02X", s_chk_cmd[k], s_chk_cmd[k+1], s_chk_cmd[k+2], s_chk_cmd[k+3]);
        fprintf(stderr, "\n");
    }
}
static gs_hle s_drv;
static spu_context* s_priv;            /* type 3's private context */
static int s_on = -1, s_stat;
static uint32_t s_mask = (1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 8) | (1u << 13) | (1u << 14) | (1u << 16);
static __thread int t_lifted;          /* the generic path's own call of the lifted 0x079B0 */
static unsigned long s_n_native, s_n_generic, s_n_left, s_passes;
static unsigned long s_scan_fast, s_scan_slow;   /* 0x6200 / 0x6990 idle scans, native */
static uint64_t s_ns_native, s_ns_generic;
static uint64_t drv_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

/* the task's own code for a command, to its end */
static int cmd_generic(gs_hle* h, const uint8_t* cmd)
{
    (void)cmd;
    spu_context* c = (spu_context*)h->put_user;
    const u128 r3 = c->gpr[3], r4 = c->gpr[4];
    t_lifted = 1;
    GS_CALL(c, 0x7BB0u, spu_0003_at_0126A580_spu_func_000079B0);
    t_lifted = 0;
    int i = 0;
    for (; i < 64 && dlsw(c, DRV_POOL + 0xC0); i++) {
        c->gpr[3] = spu_link(DRV_POOL); GS_CALL(c, 0x7B2Cu, spu_0003_at_0126A580_spu_func_00006200);
        c->gpr[3] = spu_link(DRV_POOL); GS_CALL(c, 0x7B34u, spu_0003_at_0126A580_spu_func_00006990);
        c->gpr[3] = spu_link(DRV_POOL); GS_CALL(c, 0x7BC8u, spu_0003_at_0126A580_spu_func_00004F00);
    }
    c->gpr[3] = spu_link(DRV_POOL); GS_CALL(c, 0x7B2Cu, spu_0003_at_0126A580_spu_func_00006200);
    c->gpr[3] = spu_link(DRV_POOL); GS_CALL(c, 0x7B34u, spu_0003_at_0126A580_spu_func_00006990);
    s_passes += (unsigned long)i;
    if (dlsw(c, DRV_POOL + 0xC0)) {
        s_n_left++;
        static int n_; if (n_++ < 8) fprintf(stderr, "[gs-native] command %u: %u worker(s) still running after %d passes\n",
                                             cmd[3], dlsw(c, DRV_POOL + 0xC0), i);
    }
    c->gpr[3] = r3; c->gpr[4] = r4;
    return 1;
}

static int drv_79B0(spu_context* c)
{
    if (t_lifted) return 0;                       /* the generic path's call: the lifted body */
    if (__builtin_expect(!s_priv, 0)) {           /* type 3's private context: a copy of the task's local store */
        s_priv = (spu_context*)aligned_alloc(128, (sizeof(spu_context) + 127) & ~(size_t)127);
        memset(s_priv, 0, sizeof(spu_context));
        s_priv->ls = s_priv->ls_store;
        memcpy(SPU_LS_BASE(s_priv), SPU_LS_BASE(c), SPU_LS_SIZE);
        s_priv->image_id = c->image_id;
    }
    const u128 r0 = c->gpr[0], r1 = c->gpr[1];
    const uint32_t cmdp = RG(c, 4) & 0x3FFF0u;
    uint8_t cmd[32];
    memcpy(cmd, SPU_LS_BASE(c) + cmdp, 32);
    gs_hle* h = &s_drv;
    h->mem = vm_base; h->ls = SPU_LS_BASE(c); h->sctx = s_priv;
    h->put = drv_put; h->put_user = c; h->ring_alloc = drv_ring;
    const uint64_t t0 = s_stat ? drv_ns() : 0;
    const uint32_t ty = (uint32_t)cmd[0] << 24 | (uint32_t)cmd[1] << 16 | (uint32_t)cmd[2] << 8 | cmd[3];
    const int native = ty < 32 && (s_mask >> ty & 1u);
    if (native) { gs_hle_cmd(h, cmd); s_n_native++; }
    else if (ty < 32 && (s_check >> ty & 1u)) {
        cmd_generic(h, cmd); s_n_generic++;
        gs_hle hc = *h; hc.put = chk_put; s_chk_cmd = cmd; s_chk_n++;
        gs_hle_cmd(&hc, cmd);
        h->vp_inputs = hc.vp_inputs;
        if ((s_chk_n & 0xFFFFF) == 0) fprintf(stderr, "[gs-native] check: %lu commands, %lu differ\n", s_chk_n, s_chk_bad);
    }
    else {
        /* type 16 by the task's code: the vertex program's input mask still feeds the native type 13 */
        if (ty == 16) h->vp_inputs = (uint32_t)cmd[16] << 24 | (uint32_t)cmd[17] << 16 | (uint32_t)cmd[18] << 8 | cmd[19];
        cmd_generic(h, cmd); s_n_generic++;
    }
    if (s_stat) {
        const uint64_t t1 = drv_ns();
        if (native) s_ns_native += t1 - t0; else s_ns_generic += t1 - t0;
        static uint64_t last; if (!last) last = t1;
        if (t1 - last > 10000000000ull) {
            fprintf(stderr, "[gs-native] 10 s: %lu native (%.2f us each), %lu by the task's code (%.2f us, %.1f passes), %lu left running, type 5 fallbacks %u, scans idle %lu / busy %lu\n",
                    s_n_native, s_n_native ? s_ns_native / 1e3 / s_n_native : 0.0, s_n_generic,
                    s_n_generic ? s_ns_generic / 1e3 / s_n_generic : 0.0, s_n_generic ? (double)s_passes / s_n_generic : 0.0,
                    s_n_left, s_t5_fallback, s_scan_fast, s_scan_slow); s_scan_fast = s_scan_slow = 0;
            s_n_native = s_n_generic = s_n_left = s_passes = 0; s_ns_native = s_ns_generic = 0; last = t1;
        }
    }
    c->gpr[0] = r0; c->gpr[1] = r1;
    return 1;                                     /* returns to the main loop as 0x079B0 would */
}

/* 0x06200 / 0x06990, the main loop's per-command scans: each calls 0x061D0 / 0x06958 on every entry, which
 * returns at once when the entry's state (+8) is 0 -- 4 entries of 44 bytes at LS 0x1C900, the 7
 * microcode slots of 40 at 0x26A00 (unused by the native type 5). All idle: return as they would (r3 =
 * the last entry, the loop's own registers restored by its epilogue); else the task's code. */
static int scan_idle(spu_context* c, uint32_t base, uint32_t stride, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) if (dlsw(c, base + stride * i + 8)) { s_scan_slow++; return 0; }
    c->gpr[3] = spu_link(base + stride * (n - 1));
    s_scan_fast++;
    return 1;
}
static int drv_6200(spu_context* c) { return scan_idle(c, 0x1C900u, 44u, 4u); }
static int drv_6990(spu_context* c) { return scan_idle(c, 0x26A00u, 40u, 7u); }
static int s_scan_on;

__attribute__((constructor)) static void gs_native_register(void)
{
    const char* e = getenv("DS_GS_NATIVE");
    s_on = !(e && *e == '0');
    const char* st = getenv("DS_GS_NATIVE_STAT"); s_stat = st && *st == '1';
    if (!s_on) { fprintf(stderr, "[gs-native] off (DS_GS_NATIVE=0)\n"); return; }
    { const char* t = getenv("DS_GS_NATIVE_CHECK");
      if (t && *t) { for (const char* q = t; *q; ) { char* end; long v = strtol(q, &end, 10);
                         if (end == q) { q++; continue; } if (v == 6 || v == 13 || v == 14 || v == 16) s_check |= 1u << v; q = end; }
                     s_mask &= ~s_check;
                     fprintf(stderr, "[gs-native] check mode: types 0x%08X run by the task's code and compared with the native output\n", s_check); } }
    /* DS_GS_NATIVE_TYPES=3,13,16 (a bisect aid): only these types by hand, the rest by the task's code */
    { const char* t = getenv("DS_GS_NATIVE_TYPES");
      if (t && *t) { uint32_t m = 0; for (const char* q = t; *q; ) { char* end; long v = strtol(q, &end, 10);
                         if (end == q) { q++; continue; } if (v >= 0 && v < 32) m |= 1u << v; q = end; }
                     s_mask = m & s_mask; fprintf(stderr, "[gs-native] types by hand: mask 0x%08X (DS_GS_NATIVE_TYPES=%s)\n", s_mask, t); } }
    spu_native_register(4, 0x79B0, drv_79B0);
    { const char* q = getenv("DS_GS_SCAN"); s_scan_on = !(q && *q == '0');
      if (s_scan_on) { spu_native_register(4, 0x6200, drv_6200); spu_native_register(4, 0x6990, drv_6990);
                       fprintf(stderr, "[gs-native] the main loop's idle scans 0x6200 / 0x6990 native (DS_GS_SCAN=0: off)\n"); } }
    fprintf(stderr, "[gs-native] gs_task commands native at 0x079B0: 3 4 5 6 8 13 14 16 by hand, the rest by the task's code to their end (DS_GS_NATIVE=0: off)\n");
}
