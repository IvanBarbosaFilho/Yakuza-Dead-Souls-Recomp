/* Native SPU jobs (2026-12-01): SPURS job binaries translated whole into C functions by
 * tools/portmap/spujob2c.py (the translations are derived from the game and live in the game module, which
 * registers them here by the job binary's address). A native job runs with its local store as a plain array,
 * laid out from its descriptor the way the SPURS job kernel lays it out; its transfers are copies between that
 * array and guest memory, done when issued; the SPU float mode (round toward zero, denormals as zero) is set
 * around it. No SPU, no MFC, no SPURS.
 *
 * DS_NATIVE_SHADOW=1: every job of a registered binary that the emulated chain runs is ALSO run natively first,
 * with its writes captured instead of applied; after the real job, the captures are compared with guest memory.
 * Per binary every 5 s: identical / differing / native errors (the check before the native jobs replace the
 * emulated ones). Uses the engine-only job hooks (g_spu_jobrec_learn), not g_spu_jobrec_mode. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <immintrin.h>
#ifdef _WIN32
#include "../platform/ds_pthread_win.h"   /* threads, condition variables, posix_memalign */
#else
#include <pthread.h>
#endif
#include "spu_context.h"
#include "spu_helpers.h"
#include "spu_dma.h"
#include "../memory/vm.h"

void spu_wrch(spu_context* ctx, uint32_t channel, u128 value);   /* spu_channels.c: the full channel paths */
u128 spu_rdch(spu_context* ctx, uint32_t channel);
typedef int (*njob_fn)(spu_context*, uint8_t*);
static int s_live_on; static uint32_t s_live_mask; static void nj_live_init(void);
static struct { uint32_t bin; njob_fn fn; const char* name; } s_nj[16];
static int s_nn;

void spu_njob_register(uint32_t bin, void* fn, const char* name)
{
    if (s_nn < 16) { s_nj[s_nn].bin = bin; s_nj[s_nn].fn = (njob_fn)fn; s_nj[s_nn].name = name; s_nn++; }
    fprintf(stderr, "[njob] native %s for job binary %08X\n", name, bin);
}
static int nj_find(uint32_t bin)
{
    for (int i = 0; i < s_nn; i++) if (s_nj[i].bin == bin) return i;
    return -1;
}

static inline uint32_t nbe(uint32_t ea) { uint32_t v; memcpy(&v, vm_base + ea, 4); return __builtin_bswap32(v); }
static inline void lwbe(uint8_t* p, uint32_t v) { v = __builtin_bswap32(v); memcpy(p, &v, 4); }

/* ---- capture (shadow) mode: the writes a native job makes, kept instead of applied ---- */
#define NJ_CAP_N 512
#define NJ_CAP_B (512u << 10)
static _Thread_local int t_cap;
static _Thread_local uint32_t t_cap_n, t_cap_used, t_cap_over, t_cap_events;
static _Thread_local struct { uint32_t ea, len, off; uint8_t atomic; } t_cap_e[NJ_CAP_N];
static _Thread_local uint8_t* t_cap_buf;
static void cap_put(uint32_t ea, const uint8_t* src, uint32_t len, int atomic)
{
    if (atomic) for (uint32_t k = 0; k < t_cap_n; k++)          /* a lock line again: its last value counts */
        if (t_cap_e[k].atomic && t_cap_e[k].ea == ea) { memcpy(t_cap_buf + t_cap_e[k].off, src, len); return; }
    if (t_cap_n >= NJ_CAP_N || t_cap_used + len > NJ_CAP_B) { t_cap_over++; return; }
    t_cap_e[t_cap_n].ea = ea; t_cap_e[t_cap_n].len = len; t_cap_e[t_cap_n].off = t_cap_used; t_cap_e[t_cap_n].atomic = (uint8_t)atomic;
    memcpy(t_cap_buf + t_cap_used, src, len); t_cap_used += len; t_cap_n++;
}
/* what the native job read (for a case file when it differs): the descriptor, inputs, caches, every GET */
#define NJ_RD_N 4096
#define NJ_RD_B (2u << 20)
static _Thread_local uint32_t t_rd_n, t_rd_used;
static _Thread_local struct { uint32_t ea, len, off; } t_rd_e[NJ_RD_N];
static _Thread_local uint8_t* t_rd_buf;
static void rd_note(uint32_t ea, const uint8_t* src, uint32_t len)
{
    if (!t_cap || !t_rd_buf || t_rd_n >= NJ_RD_N || t_rd_used + len > NJ_RD_B) return;
    for (uint32_t k = 0; k < t_rd_n; k++) if (t_rd_e[k].ea == ea && t_rd_e[k].len == len) return;   /* the first read counts */
    t_rd_e[t_rd_n].ea = ea; t_rd_e[t_rd_n].len = len; t_rd_e[t_rd_n].off = t_rd_used;
    memcpy(t_rd_buf + t_rd_used, src, len); t_rd_used += len; t_rd_n++;
}
static int cap_line(uint32_t ea, uint8_t* dst)                  /* a lock line the job wrote earlier: its copy */
{
    for (uint32_t k = t_cap_n; k-- > 0;)
        if (t_cap_e[k].atomic && t_cap_e[k].ea == ea) { memcpy(dst, t_cap_buf + t_cap_e[k].off, 128); return 1; }
    return 0;
}

/* ---- the transfers ---- */
/* live mode (a native job run on the real SPU context in place of the emulated one): every transfer, lock-line
 * operation and channel write goes through the engine's own MFC on that context -- DMA, coherence, reservations,
 * events exactly as the emulated job's -- only the instructions in between are native */
static _Thread_local int t_live;
uint32_t spu_njob_mfc(spu_context* ctx, uint8_t* vm, uint32_t cmd, uint32_t lsa, uint32_t eah, uint32_t eal, uint32_t size, uint32_t tag)
{
    if (t_live) {
        /* plain transfers: reads straight from guest memory, writes through the engine's transfer core (its
         * coherence and GCM bookkeeping), without the channel-by-channel MFC; lock-line commands and the rest
         * below, through the full channel path */
        const uint32_t k = cmd & 0xFFu;
        const int get = (k & 0xF0u) == 0x40u, put = (k & 0xF0u) == 0x20u;
        if (get || put) {
            uint8_t* ls = ctx->ls;
            const uint32_t l0 = lsa & 0x3FFFFu;
            if (k & 4u) {
                uint32_t dst = l0;
                for (uint32_t i = 0, el = eal & 0x3FFF8u; i < size / 8; i++, el += 8) {
                    uint32_t w0, w1; memcpy(&w0, ls + el, 4); memcpy(&w1, ls + el + 4, 4);
                    const uint32_t sz = __builtin_bswap32(w0) & 0x7FFFu, ea = __builtin_bswap32(w1);
                    if (sz) {
                        const uint32_t l = (dst & ~15u) | (ea & 15u);
                        if (get) memcpy(ls + l, vm_base + ea, sz); else mfc_do_transfer(ctx, l, ea, sz, k & ~4u);
                        dst = (dst & ~15u) + ((sz + 15u) & ~15u);
                    }
                }
            } else if (size) {
                if (get) memcpy(ls + l0, vm_base + eal, size); else mfc_do_transfer(ctx, l0, eal, size, k);
            }
            return 0;
        }
        u128 v; memset(&v, 0, sizeof v);
        v._u32[0] = lsa;  spu_wrch(ctx, 16, v);
        v._u32[0] = eah;  spu_wrch(ctx, 17, v);
        v._u32[0] = eal;  spu_wrch(ctx, 18, v);
        v._u32[0] = size; spu_wrch(ctx, 19, v);
        v._u32[0] = tag;  spu_wrch(ctx, 20, v);
        v._u32[0] = cmd;  spu_wrch(ctx, 21, v);
        const uint32_t c = cmd & 0xFFu;
        if (c == 0xD0 || c == 0xB4 || c == 0xB0 || c == 0xB8) return spu_rdch(ctx, 27)._u32[0];   /* its atomic status */
        return 0;
    }
    (void)eah; (void)tag;
    uint8_t* ls = ctx->ls;
    lsa &= 0x3FFFFu;
    const uint32_t c = cmd & 0xFFu;
    if ((c & 0xF0u) == 0x40u || (c & 0xF0u) == 0x20u) {        /* GET* / PUT* (list forms: bit 2) */
        const int get = (c & 0xF0u) == 0x40u;
        if (c & 4u) {
            uint32_t dst = lsa;
            for (uint32_t i = 0, el = eal & 0x3FFF8u; i < size / 8; i++, el += 8) {
                uint32_t w0, w1; memcpy(&w0, ls + el, 4); memcpy(&w1, ls + el + 4, 4);
                const uint32_t sz = __builtin_bswap32(w0) & 0x7FFFu, ea = __builtin_bswap32(w1);
                if (sz) {
                    const uint32_t l = (dst & ~15u) | (ea & 15u);
                    if (get) { rd_note(ea, vm + ea, sz); memcpy(ls + l, vm + ea, sz); }
                    else if (t_cap) cap_put(ea, ls + l, sz, 0);
                    else memcpy(vm + ea, ls + l, sz);
                    dst = (dst & ~15u) + ((sz + 15u) & ~15u);
                }
            }
        } else if (size) {
            if (get) { rd_note(eal, vm + eal, size); memcpy(ls + lsa, vm + eal, size); }
            else if (t_cap) cap_put(eal, ls + lsa, size, 0);
            else memcpy(vm + eal, ls + lsa, size);
        }
        return 0;
    }
    const uint32_t le = eal & ~127u, ll = lsa & ~127u;
    switch (c) {
    case 0xD0:                                                  /* GETLLAR */
        if (!(t_cap && cap_line(le, ls + ll))) { rd_note(le, vm + le, 128); memcpy(ls + ll, vm + le, 128); }
        return 4;
    case 0xB4: case 0xB0: case 0xB8:                            /* PUTLLC / PUTLLUC / PUTQLLUC */
        if (t_cap) cap_put(le, ls + ll, 128, 1);
        else memcpy(vm + le, ls + ll, 128);                     /* (the live form is not wired yet) */
        return c == 0xB4 ? 0 : 2;
    case 0xC0: case 0xC8: case 0xCC: return 0;                  /* barrier, eieio, sync */
    default: { static int n; if (n++ < 8) fprintf(stderr, "[njob] MFC command 0x%X not handled\n", c); return 0; }
    }
}
void spu_njob_out(spu_context* ctx, uint8_t* vm, uint32_t ch, uint32_t v)
{
    (void)vm;
    if (t_live) { u128 x; memset(&x, 0, sizeof x); x._u32[0] = v; spu_wrch(ctx, ch, x); return; }   /* the event, as the SPU sends it */
    t_cap_events++;
}
uint32_t spu_njob_in(spu_context* ctx, uint8_t* vm, uint32_t ch)
{
    (void)vm;
    if (t_live) return spu_rdch(ctx, ch)._u32[0];
    return 0;
}

/* ---- a job's local store from its descriptor (the kernel's layout, as spu_jobrec.c nc_env) ---- */
#define NJ_IO  0xE400u
#define NJ_STK 0x30000u
#define NJ_DSC 0x3F700u
#define NJ_RET 0x00100u
static int nj_env(spu_context* c, uint32_t dea)
{
    uint8_t* ls = c->ls;
    const uint32_t bea = nbe(dea + 4), w2 = nbe(dea + 8), bsz = (w2 >> 16) * 16u, dl = w2 & 0xFFFFu, nl = dl / 8u;
    const uint32_t cl = nbe(dea + 0x24), nc = cl / 8u, stk = nbe(dea + 0x1C);
    const uint32_t stack_sz = (stk >> 16) ? (stk >> 16) * 16u : 0x2000u, scr_sz = (stk & 0xFFFFu) * 16u;
    uint32_t dsz = (0x30u + dl + cl + 15u) & ~15u; if (dsz < 0x80u) dsz = 0x80u;
    if (!bsz || 0x4C00u + bsz > 0x3F400u || (dl & 7u) || (cl & 7u) || nc > 5 || NJ_DSC + dsz > 0x40000u) return 0;
    uint32_t io_sz = 0;
    for (uint32_t k = 0; k < nl; k++) { const uint32_t sz = nbe(dea + 0x30 + 8 * k); if (sz > 0x20000u) return 0; io_sz += (sz + 15u) & ~15u; }
    const uint32_t io_cap = nbe(dea + 0x14) > io_sz ? nbe(dea + 0x14) : io_sz, out = nbe(dea + 0x18);
    uint32_t csum = 0;
    for (uint32_t j = 0; j < nc; j++) csum += (nbe(dea + 0x30 + dl + 8 * j) + 0x7Fu) & ~0x7Fu;
    uint32_t io, cache, stack; int kl = 0;
    if (0x4C00u + bsz <= NJ_IO && stack_sz == 0x2000u && !scr_sz && ((NJ_IO + io_cap + out + 0x7Fu) & ~0x7Fu) + csum <= NJ_STK) {
        io = NJ_IO; cache = (NJ_IO + io_cap + out + 0x7Fu) & ~0x7Fu; stack = NJ_STK;
    } else {
        #define K1(x) (((x) + 0x3FFu) & ~0x3FFu)
        io = K1(0x4C00u + bsz); cache = io + K1(io_cap + out);
        uint32_t cs = 0; for (uint32_t j = 0; j < nc; j++) cs += K1(nbe(dea + 0x30 + dl + 8 * j));
        stack = cache + cs;
        #undef K1
        if (stack + scr_sz + stack_sz > 0x3F400u) return 0;
        kl = 1;
    }
    memcpy(ls + 0x4C00u, vm_base + bea, bsz);                  /* the binary, pristine: its data and tables */
    memset(ls + 0x4940u, 0, 0x40);
    lwbe(ls + 0x4940u, io);
    for (uint32_t j = 0; j < nc; j++) {
        const uint32_t csz = nbe(dea + 0x30 + dl + 8 * j), cea = nbe(dea + 0x34 + dl + 8 * j);
        lwbe(ls + 0x4944u + 4 * j, cache);
        if (csz && cea >= 0x10000u) { rd_note(cea, vm_base + cea, csz); memcpy(ls + cache, vm_base + cea, csz); }
        cache = kl ? ((cache + csz + 0x3FFu) & ~0x3FFu) : ((cache + csz + 0x7Fu) & ~0x7Fu);
    }
    lwbe(ls + 0x4958u, (nl << 16) | nc);
    lwbe(ls + 0x4960u, stack); lwbe(ls + 0x496Cu, dea); lwbe(ls + 0x4974u, 0x80);
    rd_note(dea, vm_base + dea, dsz);
    memcpy(ls + NJ_DSC, vm_base + dea, dsz);
    for (uint32_t k = 0, o = 0; k < nl; k++) {
        const uint32_t sz = nbe(dea + 0x30 + 8 * k), ea = nbe(dea + 0x34 + 8 * k);
        if (sz && ea >= 0x10000u) { rd_note(ea, vm_base + ea, sz); memcpy(ls + io + o, vm_base + ea, sz); }
        o += (sz + 15u) & ~15u;
    }
    const uint32_t r1 = kl ? stack + scr_sz + stack_sz - 0x30u : stack + stack_sz - 0x30u;
    if (kl) { lwbe(ls + r1, r1 + 0x20u); lwbe(ls + r1 + 4, stack_sz - 0x10u); lwbe(ls + r1 + 8, scr_sz + stack_sz + 0x20u); lwbe(ls + r1 + 12, 0x20u); }
    memset(c->gpr, 0, sizeof c->gpr);
    for (int k = 0; k < 4; k++) { c->gpr[0]._u32[k] = NJ_RET; c->gpr[5]._u32[k] = 0xFFFFFFFFu; }
    c->gpr[1]._u32[0] = r1; c->gpr[3]._u32[0] = 0x4940u; c->gpr[4]._u32[0] = NJ_DSC;
    c->gpr[6]._u32[0] = NJ_DSC + 0x28u; c->gpr[7]._u32[0] = 0x13001300u;
    c->code_base = 0x4C00u;
    return 1;
}
static spu_context* nj_ctx(void)
{
    static _Thread_local spu_context* c;
    if (!c) { void* p = NULL; if (posix_memalign(&p, 128, sizeof *c)) return NULL; c = (spu_context*)p; memset(c, 0, sizeof *c); c->ls = c->ls_store; }
    return c;
}
/* run a native job: 0 = done, <0 = no native / no layout, else the job's error/abort code */
static int nj_run(int i, uint32_t dea)
{
    spu_context* c = nj_ctx(); if (!c) return -3;
    if (!nj_env(c, dea)) return -2;
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(csr | 0xE040u);                                  /* RZ + FTZ + DAZ: the SPU's single precision */
    const int r = s_nj[i].fn(c, vm_base);
    _mm_setcsr(csr);
    return r;
}

/* ---- the real job's writes, captured as it makes them (spu_jobrec.c's DMA and atomic hooks call
 * spu_njob_real_put while this thread runs the real job of a shadowed one): compared write for write with
 * the native job's, so nothing done to guest memory after the job (the PPU reusing a descriptor) counts ---- */
static _Thread_local spu_context* t_real_ctx;
static _Thread_local uint32_t t_real_n, t_real_used, t_real_over;
static _Thread_local struct { uint32_t ea, len, off; uint8_t atomic; } t_real_e[NJ_CAP_N];
static _Thread_local uint8_t* t_real_buf;
void spu_njob_real_put(spu_context* c, uint32_t ea, const uint8_t* src, uint32_t len, int atomic)
{
    if (c != t_real_ctx) return;
    if (atomic) for (uint32_t k = 0; k < t_real_n; k++)
        if (t_real_e[k].atomic && t_real_e[k].ea == ea) { memcpy(t_real_buf + t_real_e[k].off, src, len); return; }
    if (t_real_n >= NJ_CAP_N || t_real_used + len > NJ_CAP_B) { t_real_over++; return; }
    t_real_e[t_real_n].ea = ea; t_real_e[t_real_n].len = len; t_real_e[t_real_n].off = t_real_used; t_real_e[t_real_n].atomic = (uint8_t)atomic;
    memcpy(t_real_buf + t_real_used, src, len); t_real_used += len; t_real_n++;
}
int spu_njob_watching(spu_context* c) { return c == t_real_ctx; }

/* ---- the shadow check ---- */
static int s_ns_on = -1;
static _Atomic unsigned long s_ns_ok[16], s_ns_bad[16], s_ns_err[16], s_ns_atom_bad[16];
static _Thread_local int t_ns_i = -1, t_ns_rc;
static _Thread_local uint32_t t_ns_dea;
/* a differing job as a case file (native/mkcases.py format: the bench replays it): memory before = what the native
 * job read; expected = guest memory, after the real job, over what the native job wrote */
static _Atomic int s_ns_dumped[16];
static void ns_dump(int i)
{
    static const char* dir; if (!dir) { const char* e = getenv("DS_NATIVE_SHADOW_DUMP"); dir = e && *e ? e : ""; }
    if (!*dir || s_ns_dumped[i] >= 20) return;
    const int k0 = s_ns_dumped[i]++;
    char path[512]; snprintf(path, sizeof path, "%s/%s_%02d_%08X.case", dir, s_nj[i].name, k0, t_ns_dea);
    FILE* f = fopen(path, "wb"); if (!f) return;
    const uint32_t kind = nbe(t_ns_dea + 0x10);
    uint32_t h[5] = { 1, t_ns_dea, kind, t_rd_n, t_real_n };
    fwrite("DSJC", 1, 4, f); fwrite(h, 4, 5, f);
    for (uint32_t k = 0; k < t_rd_n; k++) { fwrite(&t_rd_e[k].ea, 4, 1, f); fwrite(&t_rd_e[k].len, 4, 1, f); fwrite(t_rd_buf + t_rd_e[k].off, 1, t_rd_e[k].len, f); }
    for (uint32_t k = 0; k < t_real_n; k++) { fwrite(&t_real_e[k].ea, 4, 1, f); fwrite(&t_real_e[k].len, 4, 1, f); fwrite(&t_real_e[k].atomic, 1, 1, f);
                                             fwrite(t_real_buf + t_real_e[k].off, 1, t_real_e[k].len, f); }
    fclose(f);
}
int spu_njob_shadow_on(void)
{
    if (__builtin_expect(s_ns_on < 0, 0)) { const char* e = getenv("DS_NATIVE_SHADOW"); s_ns_on = e && *e == '1'; }
    return s_ns_on && s_nn > 0;
}
/* at the entry of a real job (ctx: the SPU about to run it): run the native one, captured. 1 = compare later */
static _Atomic unsigned long s_pr_ok[16]; static _Atomic int s_pr_fail[16]; static int s_promoted_new;
int spu_njob_promoted_take(void) { return __atomic_exchange_n(&s_promoted_new, 0, __ATOMIC_ACQ_REL); }
int spu_njob_registered(uint32_t bea) { return nj_find(bea) >= 0; }
static _Thread_local int t_ns_probation;
int spu_njob_shadow_run(spu_context* real)
{
    const int full = spu_njob_shadow_on();
    nj_live_init();
    if (!full && !s_live_on) return 0;
    uint32_t w; memcpy(&w, real->ls + 0x4940u + 0x2C, 4);
    const uint32_t dea = __builtin_bswap32(w);
    if (dea < 0x10000u) return 0;
    const int i = nj_find(nbe(dea + 4));
    if (i < 0) return 0;
    /* live mode: the natives not in the live set yet are checked on probation (no DS_NATIVE_SHADOW needed) */
    t_ns_probation = !full;
    if (!full && ((s_live_mask & (1u << i)) || s_pr_fail[i])) return 0;
    if (!t_cap_buf) t_cap_buf = (uint8_t*)malloc(NJ_CAP_B);
    if (!t_rd_buf) t_rd_buf = (uint8_t*)malloc(NJ_RD_B);
    t_cap = 1; t_cap_n = t_cap_used = t_cap_over = t_cap_events = 0; t_rd_n = t_rd_used = 0;
    { uint32_t d2; memcpy(&d2, real->ls + 0x4940u + 0x2C, 4); t_ns_dea = __builtin_bswap32(d2); }
    /* the shadow starts from the REAL job's state: a copy of its local store (the kernel's layout, and the job
     * binary's data as earlier jobs of that binary left it: jobs keep state there between runs) and registers */
    const uint32_t base = real->pc & SPU_LS_MASK;
    if (base + 16 <= SPU_LS_SIZE && !memcmp(real->ls + base, vm_base + nbe(dea + 4), 16)) {
        spu_context* c = nj_ctx();
        if (!c) { t_cap = 0; return 0; }
        memcpy(c->ls, real->ls, SPU_LS_SIZE);
        memcpy(c->gpr, real->gpr, sizeof c->gpr);
        c->code_base = base;
        rd_note(dea, vm_base + dea, 0x80);
        const unsigned csr = _mm_getcsr();
        _mm_setcsr(csr | 0xE040u);
        t_ns_rc = s_nj[i].fn(c, vm_base);
        _mm_setcsr(csr);
    } else {
        t_ns_rc = nj_run(i, dea);   /* the binary elsewhere: from the descriptor */
    }
    t_cap = 0; t_ns_i = i;
    if (!t_real_buf) t_real_buf = (uint8_t*)malloc(NJ_CAP_B);
    t_real_ctx = real; t_real_n = t_real_used = t_real_over = 0;
    return 1;
}
/* after the real job: the captures against guest memory */
void spu_njob_shadow_compare(void)
{
    const int i = t_ns_i; t_ns_i = -1;
    if (i < 0) return;
    if (t_ns_rc != 0) {
        s_ns_err[i]++;
        if (t_ns_probation && !s_pr_fail[i]) { s_pr_fail[i] = 1; fprintf(stderr, "[njob] %s FAILED its check (native error 0x%X): it stays emulated\n", s_nj[i].name, t_ns_rc); }
        static _Atomic int n; if (n++ < 8) fprintf(stderr, "[njob-shadow] %s: native ended with 0x%X\n", s_nj[i].name, t_ns_rc);
    } else {
        int bad = 0, abad = 0;
        t_real_ctx = NULL;
        /* write for write: the same transfers, in the same order, with the same bytes (a lock line: its last value) */
        if (t_real_n != t_cap_n) {
            bad = 1;
            static _Atomic int nlc[16]; if (nlc[i]++ < 4) fprintf(stderr, "[njob-shadow] %s: %u writes native, %u real (desc %08X kind %u)\n",
                                                             s_nj[i].name, t_cap_n, t_real_n, t_ns_dea, nbe(t_ns_dea + 0x10));
        }
        for (uint32_t k = 0; k < t_cap_n && k < t_real_n; k++) {
            const int same = t_cap_e[k].ea == t_real_e[k].ea && t_cap_e[k].len == t_real_e[k].len &&
                             !memcmp(t_real_buf + t_real_e[k].off, t_cap_buf + t_cap_e[k].off, t_cap_e[k].len);
            if (same) continue;
            if (t_cap_e[k].atomic) { abad = 1; continue; }
            bad = 1;
            static _Atomic int nlog[16]; if (nlog[i]++ < 4) {
                uint32_t q = 0; const uint32_t ln = t_cap_e[k].len < t_real_e[k].len ? t_cap_e[k].len : t_real_e[k].len;
                while (q < ln && t_real_buf[t_real_e[k].off + q] == t_cap_buf[t_cap_e[k].off + q]) q++;
                fprintf(stderr, "[njob-shadow] %s: write %u/%u native %08X+%X real %08X+%X differs at +%X (real %02X native %02X) desc %08X kind %u\n",
                        s_nj[i].name, k + 1, t_cap_n, t_cap_e[k].ea, t_cap_e[k].len, t_real_e[k].ea, t_real_e[k].len, q,
                        q < ln ? t_real_buf[t_real_e[k].off + q] : 0, q < ln ? t_cap_buf[t_cap_e[k].off + q] : 0, t_ns_dea, nbe(t_ns_dea + 0x10));
            }
        }
        if (t_real_over) bad = 1;
        if (!t_cap_n || t_cap_over) bad = 1;
        if (bad) { s_ns_bad[i]++; ns_dump(i); } else s_ns_ok[i]++;
        if (t_ns_probation && !(s_live_mask & (1u << i)) && !s_pr_fail[i]) {
            static unsigned pass_n; if (!pass_n) { const char* e = getenv("DS_NATIVE_JOBS_PASS"); pass_n = e && atoi(e) > 0 ? (unsigned)atoi(e) : 2000u; }
            if (bad) {
                s_pr_fail[i] = 1;
                fprintf(stderr, "[njob] %s FAILED its check after %lu identical runs: it stays emulated\n", s_nj[i].name, (unsigned long)s_pr_ok[i]);
            } else if (++s_pr_ok[i] >= pass_n) {
                __atomic_or_fetch(&s_live_mask, 1u << i, __ATOMIC_ACQ_REL);
                s_promoted_new = 1;
                fprintf(stderr, "[njob] %s PASSED its check (%lu identical runs, none differing): it runs natively from now on\n", s_nj[i].name, (unsigned long)s_pr_ok[i]);
            }
        }
        if (abad) s_ns_atom_bad[i]++;
    }
    extern unsigned long long ps3_ms_now(void);
    static unsigned long long t0; const unsigned long long now = ps3_ms_now(); unsigned long long was = t0;
    if (!was) { t0 = now; return; }
    if (now - was >= 5000 && __atomic_compare_exchange_n(&t0, &was, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        char b[800]; int o = snprintf(b, sizeof b, "[njob-shadow] 5 s:");
        for (int j = 0; j < s_nn; j++) {
            const unsigned long ok = s_ns_ok[j], bd = s_ns_bad[j], er = s_ns_err[j], ab = s_ns_atom_bad[j];
            if (ok + bd + er) o += snprintf(b + o, sizeof b - o, " %s %lu identical %lu differ %lu error%s;", s_nj[j].name, ok, bd, er,
                                            ab ? " (shared lines moved)" : "");
            s_ns_ok[j] = s_ns_bad[j] = s_ns_err[j] = s_ns_atom_bad[j] = 0;
        }
        fprintf(stderr, "%s\n", b);
    }
}

/* ---- live mode (DS_NATIVE_JOBS=1; DS_NATIVE_JOBS_LIST = names, default the heavy-map-verified dsja,dsje,dsjb) ----
 * at a job's entry on the real SPU (the kernel has prepared the local store and the registers), the native
 * function runs on that very context in place of the emulated code: same local store, same registers in and
 * out, the engine's MFC for all I/O. 1 = the job ran natively (the caller continues at the job's return). */
static int s_live_on = -1; static uint32_t s_live_mask;   /* (declared above) */
static void nj_live_init(void)
{
    if (__builtin_expect(s_live_on >= 0, 1)) return;
    const char* e = getenv("DS_NATIVE_JOBS"); const int on = e && *e == '1';
    const char* l = getenv("DS_NATIVE_JOBS_LIST"); if (!l || !*l) l = "dsja,dsje,dsjb";
    for (int i = 0; i < s_nn; i++) if (strstr(l, s_nj[i].name)) s_live_mask |= 1u << i;
    if (on) fprintf(stderr, "[njob] LIVE: native jobs run in place of the emulated ones: %s (the others are checked as they run, and join once they match)\n", l);
    s_live_on = on;
}
static _Atomic unsigned long s_live_n[16], s_live_err[16];
int spu_njob_live_run(spu_context* real, uint32_t entry_pc)
{
    nj_live_init();
    if (!s_live_on) return 0;
    uint32_t w; memcpy(&w, real->ls + 0x4940u + 0x2C, 4);
    const uint32_t dea = __builtin_bswap32(w);
    if (dea < 0x10000u) return 0;
    const uint32_t bea = nbe(dea + 4);
    const int i = nj_find(bea);
    if (i < 0 || !(s_live_mask & (1u << i))) return 0;
    /* the binary must sit at the entry (offset 0): its head there */
    const uint32_t base = entry_pc & SPU_LS_MASK;
    if (base + 16 > SPU_LS_SIZE || memcmp(real->ls + base, vm_base + bea, 16)) return 0;
    const uint32_t cb = real->code_base;
    real->code_base = base;
    t_live = 1;
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(csr | 0xE040u);
    const int r = s_nj[i].fn(real, vm_base);
    _mm_setcsr(csr);
    t_live = 0;
    real->code_base = cb;
    s_live_n[i]++;
    if (r) { s_live_err[i]++; static _Atomic int n; if (n++ < 8) fprintf(stderr, "[njob] LIVE %s: job %08X ended with 0x%X\n", s_nj[i].name, dea, r); }
    extern unsigned long long ps3_ms_now(void);
    static unsigned long long t0; const unsigned long long now = ps3_ms_now(); unsigned long long was = t0;
    if (!was) t0 = now;
    else if (now - was >= 5000 && __atomic_compare_exchange_n(&t0, &was, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        char b[600]; int o = snprintf(b, sizeof b, "[njob] LIVE 5 s:");
        for (int j = 0; j < s_nn; j++) if (s_live_n[j]) { o += snprintf(b + o, sizeof b - o, " %s %lu (%lu errors);", s_nj[j].name, (unsigned long)s_live_n[j], (unsigned long)s_live_err[j]); s_live_n[j] = s_live_err[j] = 0; }
        fprintf(stderr, "%s\n", b);
    }
    return 1;
}

/* ---- the chain runner's workers (spu_jobrec.c nc_run_job): a job whose binary has a native function, on the
 * worker's context the runner prepared (binary resident since its last load, the kernel's layout, registers),
 * I/O through the engine's MFC on that context. -1 = no native for this binary (or not allowed: the live list) ---- */
int spu_njob_exec(spu_context* c, uint32_t bea)
{
    nj_live_init();
    const int i = nj_find(bea);
    if (i < 0 || !(s_live_mask & (1u << i))) return -1;
    t_live = 1;
    /* the job's image identity while it runs, so the engine's registered natives for it (hand-written routines
     * the generated code offers at their entries) match this worker */
    static const uint32_t img_bin[6] = { 0x01254500u, 0x01275A00u, 0x01241400u, 0x01252680u, 0x0125DA80u, 0x01265180u };
    const int img0 = c->image_id;
    for (int k = 0; k < 6; k++) if (img_bin[k] == bea) c->image_id = 161 + k;
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(csr | 0xE040u);
    const int r = s_nj[i].fn(c, vm_base);
    _mm_setcsr(csr);
    c->image_id = img0;
    t_live = 0;
    return r;
}
int spu_njob_has(uint32_t bea) { const int i = nj_find(bea); return i >= 0 && (s_live_mask & (1u << i)); }

/* ---- DS_GS_PEEK=1 (diagnostic): every 500 ms, the gs command ring's head in guest memory and the gs_task's ring
 * state (LS 0xBC90 + 0x10..0x2F) on whichever SPU context runs it (its code at 0x3000 = the EBOOT image 0x0126A580) */
#include <unistd.h>
extern int spu_coh_ctx_count(void);
extern spu_context* spu_coh_ctx_at(int i);
static void* gs_peek_main(void* arg)
{
    (void)arg;
    for (;;) {
        usleep(500000);
        uint32_t ring = 0;
        for (int i = 0; i < spu_coh_ctx_count(); i++) {
            spu_context* c = spu_coh_ctx_at(i);
            if (!c) continue;
            int is_gs = c->resident_task == 4;
            for (unsigned k = 0; k < SPU_RESIDENT_CODE_SLOTS && !is_gs; k++) is_gs = c->resident_code[k].image_id == 4;
            if (!is_gs) continue;
            char b[300]; int o = snprintf(b, sizeof b, "[gs-peek] SPU %X pool+0x10..:", c->spu_id);
            for (int k = 0; k < 8; k++) { uint32_t w; memcpy(&w, c->ls + 0xBC90u + 0x10u + 4u * k, 4); w = __builtin_bswap32(w); o += snprintf(b + o, sizeof b - o, " %08X", w); if (k == 3) ring = w; }
            fprintf(stderr, "%s\n", b);
        }
        const uint32_t base = ring ? (ring & ~127u) : 0x42000080u;
        char b[400]; int o = snprintf(b, sizeof b, "[gs-peek] ring at %08X:", base);
        for (int k = 0; k < 8; k++) { uint32_t w; memcpy(&w, vm_base + base + 32u * k, 4); o += snprintf(b + o, sizeof b - o, " %08X", __builtin_bswap32(w)); }
        fprintf(stderr, "%s\n", b);
    }
    return NULL;
}
__attribute__((constructor)) static void gs_peek_init(void)
{
    const char* e = getenv("DS_GS_PEEK");
    if (e && *e == '1') { pthread_t th; if (pthread_create(&th, NULL, gs_peek_main, NULL) == 0) pthread_detach(th); }
}


/* ---- (Dead Souls, 2026-12-02) portable time and sleep for the game module's hand-written code (the module
 * gets no clock_gettime / nanosleep / sched_yield / prctl on Windows: only the engine's exports) ---- */
#ifdef _WIN32
unsigned long long ds_us_now(void)
{
    static LARGE_INTEGER f; LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (unsigned long long)(c.QuadPart / f.QuadPart) * 1000000ull + (unsigned long long)(c.QuadPart % f.QuadPart) * 1000000ull / (unsigned long long)f.QuadPart;
}
#include "../platform/host_place.h"
void ds_nc_kick(void);                 /* spu_jobrec.c: end the chain interpreter's nap at a JTS */
/* a PPU thread that yields or sleeps here is in a job wait (0xC647C and its copies): the interpreter must be
 * awake to run the job it waits for (spu_jobrec.c nc_jts_nap) */
static void ds_ppu_waits(void)
{
    const int r = ps3_host_place_role();
    if (r == PS3_PLACE_MAIN || r == PS3_PLACE_PPU) ds_nc_kick();
}
void ds_yield(void) { ds_ppu_waits(); SwitchToThread(); }
int ps3w_idle_sleep_ns(uint64_t ns);   /* runtime/platform/win32_posix_min.c */
void ds_sleep_us(unsigned us)
{   /* below a millisecond: yield until it passed (Windows sleeps whole ticks) */
    ds_ppu_waits();
    if (us >= 1000u) { Sleep(us / 1000u); return; }
    ps3w_idle_sleep_ns((uint64_t)us * 1000ull);   /* spins, or sleeps for real once the thread is idle (win32_posix_min.c) */
}
void ds_timer_slack_1us(void) { }
#else
#include <time.h>
#include <sched.h>
#include <sys/prctl.h>
unsigned long long ds_us_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned long long)t.tv_sec * 1000000ull + (unsigned long long)t.tv_nsec / 1000ull; }
void ds_yield(void) { sched_yield(); }
void ds_sleep_us(unsigned us) { const struct timespec ts = { (time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L }; nanosleep(&ts, NULL); }
void ds_timer_slack_1us(void) { prctl(PR_SET_TIMERSLACK, 1000UL, 0, 0, 0); }
#endif
