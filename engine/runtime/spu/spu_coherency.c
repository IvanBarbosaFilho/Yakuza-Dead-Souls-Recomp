#include <time.h>
/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store.
 */

#include <stdlib.h>
#include "../../include/ps3emu/log_first.h"   /* PS3_LOG_FIRST */
#include "spu_coherency.h"
#include "../../include/ps3emu/ps3_limits.h"   /* PS3RECOMP_LIMITS: runtime gauges */
#ifndef _WIN32
#include <execinfo.h>
#include <dlfcn.h>
#endif

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * spinlock, same semantics, now shared. _InterlockedExchange is a clang-cl/MSVC
 * intrinsic (no runtime library symbol needed); elsewhere use the C11
 * equivalent, which lowers to the same LL/SC or lock-xchg on every target.
 * ===========================================================================*/
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with
 * a pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time -- and on POSIX, where
 * it lasted longest, it was 10% of all busy CPU in inFamous (T-0015).
 *
 * Striped since T-0015: one global lock for every atomic in the process
 * serialized SPUs and PPU threads working on unrelated lines. Each stripe
 * sits on its own 128-byte host line (Apple silicon's line size), so two
 * stripes never share one. */
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
typedef struct { __declspec(align(128)) volatile long v; volatile long seq; char pad[120]; } ll_stripe;
static ll_stripe g_ll[SPU_LL_STRIPES];
/* After ~1 ms of spinning (six rounds of 4096 pauses) the waiter sleeps instead
 * (upstream ps3recomp 61186bef, MaChInEgUn3, MIT). SwitchToThread only hands the
 * core to a thread queued on this same processor, and Sleep(0) only to one of
 * equal or higher priority -- neither reaches a lower-priority holder that is
 * waiting for a core, which waiters above its priority could keep off the CPU
 * for tens of milliseconds. A normal wait is far under a microsecond and never
 * gets here. SPU_LOCKLINE_SLEEP=0 keeps the plain spin. */
static int s_ll_sleep = -1;
/* PS3_SPU_LL_SPIN_US=<n> (default 50; 0 = the count-based spin below) and
 * PS3_SPU_LL_SLEEP_MS=<m> (default 2): a waiter's yields are paced by the time
 * it has waited, not by a pause count that runs on across every handoff it
 * loses. It spins (PAUSE) until it has waited n us, then yields once per n us,
 * and only after m ms of waiting does it Sleep(1) (the priority-inversion case
 * above). The count-based loop reached its Sleep(1) -- 1-2 ms of a stalled SPU
 * or main thread -- after six rounds of 4096 pauses, a few hundred
 * microseconds on these cores, which a busy line (the SPURS control line under
 * a wake storm, its holders making wake syscalls) can reach without anything
 * being wrong; in the fight profiles the lock-line lock was 1.5-2% of all SPU
 * busy time with a third of it inside the yield. A seqlock reader waiting for
 * a writer to leave (ll_seq_begin) yields on the same clock: it spun without
 * one, so a reader could spin for as long as a writer stayed descheduled. */
static int     s_ll_spin_us = -1;
static int64_t s_ll_spin_qpc, s_ll_sleep_qpc;
static __attribute__((noinline, cold)) int ll_spin_init(void)
{
    const char* e = getenv("PS3_SPU_LL_SPIN_US");
    int us = e ? atoi(e) : 50;
    if (us < 0) us = 0;
    if (us > 100000) us = 100000;
    const char* m = getenv("PS3_SPU_LL_SLEEP_MS");
    int ms = m ? atoi(m) : 2;
    if (ms < 1) ms = 1;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    s_ll_spin_qpc  = (int64_t)us * f.QuadPart / 1000000;
    s_ll_sleep_qpc = (int64_t)ms * f.QuadPart / 1000;
    if (s_ll_spin_qpc < 1) s_ll_spin_qpc = 1;
    if (s_ll_sleep < 0) { const char* z = getenv("SPU_LOCKLINE_SLEEP"); s_ll_sleep = !(z && z[0] == '0'); }
    __atomic_store_n(&s_ll_spin_us, us, __ATOMIC_RELEASE);
    return us;
}
static inline int ll_spin_us(void)
{
    const int v = __atomic_load_n(&s_ll_spin_us, __ATOMIC_ACQUIRE);
    return __builtin_expect(v >= 0, 1) ? v : ll_spin_init();
}
static inline int64_t ll_qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
/* One wait step of the timed spin: `t0` = when the wait began, `next` = the
 * next yield deadline (both QPC ticks). Called every 32 pauses. */
static inline void ll_wait_step(int64_t t0, int64_t* next)
{
    const int64_t now = ll_qpc();
    if (now < *next) return;
    if (s_ll_sleep && now - t0 >= s_ll_sleep_qpc) Sleep(1); else SwitchToThread();
    *next = ll_qpc() + s_ll_spin_qpc;
}
static __attribute__((noinline)) void ll_take_timed(ll_stripe* s)
{
    /* Most waits are a holder's few hundred nanoseconds: no clock for those. */
    for (int k = 0; k < 64; k++) {
        _mm_pause();
        if (!s->v && !_InterlockedExchange(&s->v, 1)) return;
    }
    const int64_t t0 = ll_qpc();
    int64_t next = t0 + s_ll_spin_qpc;
    do {
        while (s->v) {
            for (int k = 0; k < 32; k++) { _mm_pause(); if (!s->v) break; }
            if (s->v) ll_wait_step(t0, &next);
        }
    } while (_InterlockedExchange(&s->v, 1));
}
static void ll_take(ll_stripe* s)
{
    if (__builtin_expect(_InterlockedExchange(&s->v, 1) == 0, 1)) goto got;
    if (ll_spin_us()) { ll_take_timed(s); goto got; }
    {
        unsigned spins = 0, rounds = 0;
        do {
            do {
                _mm_pause();
                if (++spins >= 4096) {
                    spins = 0;
                    if (s_ll_sleep < 0) { const char* e = getenv("SPU_LOCKLINE_SLEEP"); s_ll_sleep = !(e && e[0] == '0'); }
                    if (rounds++ < 6 || !s_ll_sleep) SwitchToThread(); else Sleep(1);
                }
            } while (s->v);
        } while (_InterlockedExchange(&s->v, 1));
    }
got:
    _InterlockedIncrement(&s->seq);                  /* odd: a writer is in */
}
static void ll_drop(ll_stripe* s) { _InterlockedIncrement(&s->seq); _InterlockedExchange(&s->v, 0); }
static __attribute__((noinline)) long ll_seq_wait(ll_stripe* s)
{
    long q;
    if (!ll_spin_us()) {
        while ((q = s->seq) & 1) _mm_pause();
        return q;
    }
    for (int k = 0; k < 64; k++) { _mm_pause(); if (!((q = s->seq) & 1)) return q; }
    const int64_t t0 = ll_qpc();
    int64_t next = t0 + s_ll_spin_qpc;
    for (;;) {
        for (int k = 0; k < 32; k++) { if (!((q = s->seq) & 1)) return q; _mm_pause(); }
        ll_wait_step(t0, &next);
    }
}
static uint32_t ll_seq_begin(ll_stripe* s)
{
    long q = s->seq;
    if (__builtin_expect(q & 1, 0)) q = ll_seq_wait(s);
    MemoryBarrier();
    return (uint32_t)q;
}
static int ll_seq_valid(ll_stripe* s, uint32_t q) { MemoryBarrier(); return (uint32_t)s->seq == q; }
#else
#include <stdatomic.h>
#include <sched.h>
typedef struct { _Alignas(128) atomic_int v; atomic_uint seq; char pad[120]; } ll_stripe;
static ll_stripe g_ll[SPU_LL_STRIPES];
static inline void ll_pause(void)
{
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
static void ll_take(ll_stripe* s)
{
    unsigned spins = 0;
    while (atomic_exchange_explicit(&s->v, 1, memory_order_acquire)) {
        do {
            ll_pause();
            if (++spins >= 4096) { spins = 0; sched_yield(); }
        } while (atomic_load_explicit(&s->v, memory_order_relaxed));
    }
    /* Seqlock writer: odd while held, and the increment ordered before any
     * write the holder makes (Boehm's seqlock pattern). */
    const unsigned q = atomic_load_explicit(&s->seq, memory_order_relaxed);
    atomic_store_explicit(&s->seq, q + 1u, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
}
static void ll_drop(ll_stripe* s)
{
    const unsigned q = atomic_load_explicit(&s->seq, memory_order_relaxed);
    atomic_store_explicit(&s->seq, q + 1u, memory_order_release);
    atomic_store_explicit(&s->v, 0, memory_order_release);
}
static uint32_t ll_seq_begin(ll_stripe* s)
{
    unsigned q;
    while ((q = atomic_load_explicit(&s->seq, memory_order_acquire)) & 1u) ll_pause();
    return q;
}
static int ll_seq_valid(ll_stripe* s, uint32_t q)
{
    atomic_thread_fence(memory_order_acquire);
    return atomic_load_explicit(&s->seq, memory_order_relaxed) == q;
}
#endif

/* Which stripe guards a line: neighbouring lines and lines a power-of-two
 * apart (job lists, per-SPU arrays) spread out. */
static inline unsigned ll_stripe_of(uint32_t ea)
{
    const uint32_t line = ea >> 7;
    return (line ^ (line >> 6) ^ (line >> 12) ^ (line >> 18)) & (SPU_LL_STRIPES - 1u);
}

/* SPU_LL_GLOBAL=1: every transaction takes one single lock -- exactly the
 * global lock this replaced (not all 64 stripes, which costs far more), for
 * an A/B in the same binary. */
static int ll_global(void)
{
    static int on = -1;   /* plain int: __atomic builtins below */
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) { v = getenv("SPU_LL_GLOBAL") ? 1 : 0; __atomic_store_n(&on, v, __ATOMIC_RELAXED); }
    return v;
}

uint64_t spu_lockline_mask_ea(uint32_t ea)
{
    return ll_global() ? ~0ull : 1ull << ll_stripe_of(ea);
}

uint64_t spu_lockline_mask_range(uint32_t ea, uint32_t len)
{
    if (!len) return 0;
    if (ll_global()) return ~0ull;
    const uint32_t first = ea & ~127u, last = (uint32_t)(ea + (len - 1u)) & ~127u;
    if (last - first >= 128u * 4u * SPU_LL_STRIPES) return ~0ull;
    uint64_t m = 0;
    for (uint32_t line = first; ; line += 128u) {
        m |= 1ull << ll_stripe_of(line);
        if (line == last) break;
    }
    return m;
}

static ll_stripe g_ll_single;     /* SPU_LL_GLOBAL: the one lock */
static int ll_global(void);

/* ---------------------------------------------------------------------------
 * PS3_SPU_WAKE_DEFER (default 1; 0 = wake inside the lock as before)
 *
 * A notifier (a PUTLLC/PUTLLUC commit, an SPU DMA PUT, a coherent PPU store)
 * breaks reservations and raises SPU_EVENT_LR with the line's stripe held --
 * that is the guest-visible part and it stays exactly where it was. The HOST
 * wake of a parked SPU thread (WakeAllConditionVariable -> a kernel call, ~1-3
 * us, once per parked SPU) used to run there too, so every SPU woken by the
 * notifier, and every other SPU waiting for the same stripe -- the five SPURS
 * kernels all reserve the one control line the main thread's job kick writes --
 * waited for the notifier's remaining wake syscalls before it could even read
 * the line (a GETLLAR spins while the stripe's sequence is odd). Now the wakes
 * are queued per notifying thread and issued when it drops its last stripe:
 * the line is free again before the first woken SPU gets there.
 *
 * A queued wake goes to the OS only if the SPU thread is in the sleeping part of
 * its wait (spu_context.coh_parked); a running or spinning SPU (PS3_SPU_SPIN_US)
 * sees its event bit by itself, and its notifier -- often the main thread's
 * job kick -- no longer pays a wake call for it. The wake goes through the
 * waiter's lock (spu_ch_wake_sync), which also closes the window between a
 * waiter's readiness test and its sleep. A context
 * on the queue is pinned by coh_wake_ref (spu_coh_unregister waits for zero),
 * because a transient job context may be unregistered and freed as soon as the
 * notifier lets go of the stripes. A notify made without a stripe held (none
 * today) wakes at once, as before.
 * -------------------------------------------------------------------------*/
#define COH_DEFER_MAX 32
typedef struct { int depth, n; spu_context* c[COH_DEFER_MAX]; } coh_defer_t;
#ifdef _WIN32
static __declspec(thread) coh_defer_t t_coh_defer;
#else
static __thread coh_defer_t t_coh_defer;
#endif
static int s_wake_defer = -1;
static __attribute__((noinline, cold)) int wake_defer_init(void)
{
    const char* e = getenv("PS3_SPU_WAKE_DEFER");
    const int on = !(e && e[0] == '0');
    __atomic_store_n(&s_wake_defer, on, __ATOMIC_RELAXED);
    return on;
}
static inline int wake_defer_on(void)
{
    const int v = __atomic_load_n(&s_wake_defer, __ATOMIC_RELAXED);
    return __builtin_expect(v >= 0, 1) ? v : wake_defer_init();
}
static inline void coh_relax(void)
{
#if defined(_MSC_VER)
    _mm_pause();
#else
    ll_pause();
#endif
}
static __attribute__((noinline)) void coh_defer_flush(void)
{
    coh_defer_t* d = &t_coh_defer;
    /* The event raises (under the stripes just dropped) before the reads of
     * coh_parked: the other half of the waiter's store-then-test. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (d->n > 0) {
        spu_context* c = d->c[--d->n];
        /* Only a thread that may be asleep needs the OS: a running or
         * spinning SPU reads its event bit itself (spu_ch_wait). */
        if (__atomic_load_n(&c->coh_parked, __ATOMIC_SEQ_CST)) spu_ch_wake_sync(c);
        __atomic_fetch_sub(&c->coh_wake_ref, 1, __ATOMIC_RELEASE);
    }
}
/* The host wake for a context whose reservation a notifier just broke. */
static inline void coh_wake(spu_context* c)
{
    coh_defer_t* d = &t_coh_defer;
    if (d->depth > 0 && wake_defer_on()) {
        for (int i = 0; i < d->n; i++) if (d->c[i] == c) return;   /* already queued */
        if (d->n < COH_DEFER_MAX) {
            __atomic_fetch_add(&c->coh_wake_ref, 1, __ATOMIC_ACQ_REL);
            d->c[d->n++] = c;
            return;
        }
    }
    spu_ch_wake(c);
}
/* After `ctx` left the registry: no notifier still holds a queued wake for it. */
static void coh_wait_unpinned(spu_context* ctx)
{
    while (__atomic_load_n(&ctx->coh_wake_ref, __ATOMIC_ACQUIRE)) coh_relax();
}

void spu_lockline_lock_mask(uint64_t mask)
{
    if (!mask) return;
    if (ll_global()) ll_take(&g_ll_single);
    else
        while (mask) {                   /* ascending: the deadlock-free order */
            const int i = __builtin_ctzll(mask);
            ll_take(&g_ll[i]);
            mask &= mask - 1u;
        }
    t_coh_defer.depth++;
}

void spu_lockline_unlock_mask(uint64_t mask)
{
    if (!mask) return;
    if (ll_global()) ll_drop(&g_ll_single);
    else
        while (mask) {
            const int i = __builtin_ctzll(mask);
            ll_drop(&g_ll[i]);
            mask &= mask - 1u;
        }
    coh_defer_t* d = &t_coh_defer;
    if (--d->depth <= 0) { d->depth = 0; if (d->n) coh_defer_flush(); }
}

static ll_stripe* ll_for_read(uint32_t ea)
{
    return ll_global() ? &g_ll_single : &g_ll[ll_stripe_of(ea)];
}
uint32_t spu_lockline_read_begin(uint32_t ea)          { return ll_seq_begin(ll_for_read(ea)); }
int      spu_lockline_read_valid(uint32_t ea, uint32_t q) { return ll_seq_valid(ll_for_read(ea), q); }

void spu_lockline_lock(void)   { spu_lockline_lock_mask(~0ull); }
void spu_lockline_unlock(void) { spu_lockline_unlock_mask(~0ull); }

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINE_SHIFT  7                                  /* 128-byte lines */
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

static unsigned char s_coh_bitmap[SPU_COH_BITMAP_SZ];
/* (Dead Souls) PS3_SPU_COH_SPLIT (default 1; =0 off): lines an SPU has ever reserved (GETLLAR), apart from
 * s_coh_bitmap which PPU lwarx marks too. A PPU store to a line only PPU threads reserve (the game's
 * lwmutex owner words, ~62% of the heavy map's ~385k notifies a second) still breaks the other PPU
 * threads' reservations, but skips the SPU notify. Bits are only ever set (a superset). */
static unsigned char s_coh_spu_bitmap[SPU_COH_BITMAP_SZ];
static int s_coh_split = -1;

/* Zero until the first GETLLAR anywhere. Keeps the PPU fast path off the
 * bitmap entirely for a title that runs no SPU code, and keeps every existing
 * test that stores through vm_write* paying one compare against a hot global.
 * Written once, under the lock; read unlocked, where a stale zero costs at most
 * one missed event on the very first reservation of the run. */
/* On a cache line of its own: every PPU store reads it, and a neighbour that is
 * written (a counter, a pointer table) would take that line away from the PPU. */
static struct { int v; char pad[60]; } __attribute__((aligned(64))) s_coh_armed_line;
#define s_coh_armed (s_coh_armed_line.v)
/* The lifted code's inline store fast path (ppu_lifter.py's header) reads
 * the same two objects spu_coh_is_reserved does. */
int* const           g_spu_coh_armed  = &s_coh_armed_line.v;
unsigned char* const g_spu_coh_bitmap = s_coh_bitmap;

/* The lifted code's store page map (PPU_ST_PMAP, ppu-mem 2026-11-10; tools/ppu_fastpath.py):
 * one byte per 4 KB guest page. 1 = the store fast path (filled once by spu_coh_pmap_init,
 * by CAS from 0); bit 1 (2) = a line of the page has been reserved, set by coh_mark_line
 * before the line's bit and before its barrier, never cleared; 4 = a page the TOC folding
 * watches. Anything but exactly 1 sends a store down the old path (range, line bit, store,
 * re-check). All zero until the fill, so before it every store is careful. */
PS3_MV_DEF(__attribute__((aligned(64))) unsigned char, g_ppu_st_pmap, [1u << 20], )   /* (slim split) the game module's copy once bound: ps3_module_vars.h */

void spu_coh_pmap_init(uint32_t lo, uint32_t hi, uint32_t wlo, uint32_t whi)
{
    /* fast: pages wholly at or above lo whose last byte + 7 is still below hi (no fast
     * store of up to 8 bytes can run past the inline range) */
    const uint32_t p0 = (uint32_t)(((uint64_t)lo + 4095u) >> 12);
    const uint32_t p1 = hi > 4096u + 7u ? (hi - 7u) >> 12 : 0u;
    uint32_t nfast = 0, nwatch = 0, nresv = 0;
    for (uint32_t p = p0; p < p1; p++) {
        const uint64_t a = (uint64_t)p << 12;
        const int watched = whi > wlo && a < whi && a + 4096u > wlo;
        unsigned char z = 0;
        if (__atomic_compare_exchange_n(&g_ppu_st_pmap[p], &z, (unsigned char)(watched ? 4u : 1u), 0,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
            watched ? nwatch++ : nfast++;
        else
            nresv++;                       /* a reservation got there first: stays careful */
    }
    fprintf(stderr, "[ppu-mem] store page map: %u fast pages (0x%08X..0x%08X), %u watched, %u reserved first\n",
            nfast, p0 << 12, p1 << 12, nwatch, nresv);
}

/* The SPU contexts that have reserved a line. (limits, 2026-11-09) Was 8, and
 * inFAMOUS 2 runs 7 SPU contexts at once (the SPURS group's 5 + two one-SPU
 * groups): one more -- a transient job context -- and the 9th "will not
 * receive lock-line events", a lost wake-up of the kind that hung the loading
 * screen. Now 32, and the hot walkers stop at the highest slot ever used
 * (s_coh_ctx_hi, raised by CAS like s_ppu_resv_hi), so a pass costs what it
 * did. PS3_COH_CTX_MAX=8 = the old size. */
#define SPU_COH_MAX_CTX 32
static spu_context* s_coh_ctxs[SPU_COH_MAX_CTX];
static int s_coh_ctx_hi;                          /* slots in use are below this */
static int s_coh_ctx_cap = -1;                    /* PS3_COH_CTX_MAX, read once */
static ps3_lim s_lim_coh_ctx = PS3_LIM_INIT("spu_coh_ctx", SPU_COH_MAX_CTX);
static ps3_lim s_lim_coh_ppu = PS3_LIM_INIT("spu_coh_ppu", 256);
#define COH_CTX_HI() __atomic_load_n(&s_coh_ctx_hi, __ATOMIC_ACQUIRE)

unsigned long g_spu_lr_raise = 0;

/* A memory barrier executed on behalf of every thread of the process: when it
 * returns, each thread has passed a full barrier since this call began. The
 * asymmetric half of the store-then-check handshake in VM_WRITE_COH, which
 * keeps the PPU's common store path free of a hardware fence. */
#if defined(_WIN32)
void spu_process_barrier(void) { FlushProcessWriteBuffers(); }
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_state.h>   /* thread_get_register_pointer_values */
void spu_process_barrier(void)
{
    /* Reading a thread's register state forces it to a context-synchronising
     * point. (On ARM64 an mprotect TLB shootdown is broadcast in hardware and
     * does not serialise the other cores, so that trick is not a barrier.) */
    thread_act_array_t th; mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &th, &n) != KERN_SUCCESS) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return;
    }
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        uintptr_t sp, regs[128]; size_t cnt = 128;
        (void)thread_get_register_pointer_values(th[i], &sp, &cnt, regs);
        mach_port_deallocate(mach_task_self(), th[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)th, n * sizeof(th[0]));
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
#elif defined(__linux__)
#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>
void spu_process_barrier(void)
{
    static _Atomic int s_ok = -1;
    if (s_ok < 0)
        s_ok = syscall(__NR_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0) == 0;
    if (!s_ok || syscall(__NR_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) != 0)
        syscall(__NR_membarrier, MEMBARRIER_CMD_GLOBAL, 0, 0);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
#else
void spu_process_barrier(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

static int s_coh_mark_once = -1;
static __attribute__((noinline, cold)) int coh_mark_once_init(void)
{
    const char* e = getenv("PS3_SPU_COH_MARK_ONCE");
    const int on = !(e && e[0] == '0');
    __atomic_store_n(&s_coh_mark_once, on, __ATOMIC_RELAXED);
    return on;
}
static inline int coh_mark_once_on(void)
{
    const int v = __atomic_load_n(&s_coh_mark_once, __ATOMIC_RELAXED);
    return __builtin_expect(v >= 0, 1) ? v : coh_mark_once_init();
}
/* (Kenzan) reservation statistics: the last second each 4 KB page had a line reserved
 * (kz_coh_stats, the "cohstat" command of port/stubs.cpp's watch thread) */
static uint16_t s_kz_page_last[1u << 20];
static volatile uint16_t s_kz_sec;
static void coh_mark_line(uint32_t ea);
unsigned kz_coh_expire(int age_s);
extern uint32_t g_kz_st_plain[1u << 20], g_kz_st_full[1u << 20];
void kz_store_stats(double secs)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    const uint16_t now = (uint16_t)(t.tv_sec & 0xFFFFu);
    unsigned long long tp = 0, tf = 0, sp = 0, sf = 0;
    uint32_t top[12] = {0}; uint32_t topv[12] = {0};
    for (uint32_t p = 0; p < (1u << 20); p++) {
        const uint32_t a = g_kz_st_plain[p], b = g_kz_st_full[p];
        if (!a && !b) continue;
        tp += a; tf += b;
        const int stale = (uint16_t)(now - s_kz_page_last[p]) > 2;
        if (stale) { sp += a; sf += b; }
        const uint32_t v = a + b;
        for (int k = 0; k < 12; k++) if (v > topv[k]) { for (int j = 11; j > k; j--) { topv[j] = topv[j-1]; top[j] = top[j-1]; } topv[k] = v; top[k] = p; break; }
        g_kz_st_plain[p] = g_kz_st_full[p] = 0;
    }
    fprintf(stderr, "[kzstore] %.1fs: careful stores plain %llu/s full %llu/s; on pages no SPU reserved for >2s: plain %llu/s full %llu/s\n",
            secs, (unsigned long long)(tp / secs), (unsigned long long)(tf / secs), (unsigned long long)(sp / secs), (unsigned long long)(sf / secs));
    for (int k = 0; k < 12 && topv[k]; k++)
        fprintf(stderr, "[kzstore]   page %05X000: %u/s (last reserved %us ago)\n", top[k], (unsigned)(topv[k] / secs),
                (unsigned)(uint16_t)(now - s_kz_page_last[top[k]]));
}
void kz_coh_stats(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    const uint16_t now = (uint16_t)(t.tv_sec & 0xFFFFu);
    unsigned marked = 0, r1 = 0, r5 = 0, r30 = 0, fast = 0;
    for (uint32_t p = 0; p < (1u << 20); p++) {
        const unsigned char pm = g_ppu_st_pmap[p];
        if (pm == 1) fast++;
        if (!(pm & 2u)) continue;
        marked++;
        const uint16_t age = (uint16_t)(now - s_kz_page_last[p]);
        if (age <= 1) r1++; if (age <= 5) r5++; if (age <= 30) r30++;
    }
    fprintf(stderr, "[kzcoh] fast pages %u, reserved-marked pages %u: touched in last 1s %u, 5s %u, 30s %u\n",
            fast, marked, r1, r5, r30);
}
static void coh_mark_line(uint32_t ea)
{
    { struct timespec t; static __thread time_t last_s; static __thread uint32_t last_p = ~0u;
      const uint32_t pg = ea >> 12;
      if (pg != last_p) { clock_gettime(
#ifdef CLOCK_MONOTONIC_COARSE
                                  CLOCK_MONOTONIC_COARSE,
#else
                                  CLOCK_MONOTONIC,
#endif
                                  &t); last_p = pg; last_s = t.tv_sec; }
      s_kz_page_last[pg] = (uint16_t)(last_s & 0xFFFFu); }
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    /* Atomic, though the writers hold the lock-line lock: spu_coh_is_reserved
     * reads these with no lock on every PPU store. A line's first reservation
     * is the one moment a PPU store can slip past: its writer checked the bit
     * (still 0), and its unlocked store may land after this SPU's snapshot.
     * The PPU side stores first and re-checks (VM_WRITE_COH); a process-wide
     * barrier here, before the caller snapshots the line, orders the two --
     * every PPU thread either has its store visible to the snapshot or sees
     * the bit on its re-check and breaks the reservation. Bits are never
     * cleared, so the barrier runs once per line, ever. */
    const unsigned char bit = (unsigned char)(1u << (line & 7));
    /* PS3_SPU_COH_MARK_ONCE (default 1; spu3 2026-11-08): a line already marked, with the
     * bitmap armed, needs neither write -- bits are never cleared and armed is set once --
     * and each was a locked write on every GETLLAR to cache lines every PPU store reads
     * (armed, and the bitmap bytes of the SPURS/job-queue lines the PPU itself writes),
     * taking them away from the main thread ~100k times a second. The atomic's own
     * fences (spu_mfc_atomic) still order this GETLLAR. 0 = mark on every reservation. */
    if (__builtin_expect(coh_mark_once_on(), 1) &&
        (__atomic_load_n(&s_coh_bitmap[line >> 3], __ATOMIC_ACQUIRE) & bit) &&
        __atomic_load_n(&s_coh_armed, __ATOMIC_ACQUIRE))
        return;
    /* PPU_ST_PMAP: the page's "reserved line" bit first -- the lifted store fast path reads
     * only that byte, so it has to be set before the barrier below like the line's bit. A
     * marked line has its page marked (this runs before every first bit), so the early
     * return above is right for it too. */
    { unsigned char* pm = &g_ppu_st_pmap[ea >> 12];
      if (!(__atomic_load_n(pm, __ATOMIC_ACQUIRE) & 2u)) __atomic_fetch_or(pm, (unsigned char)2u, __ATOMIC_SEQ_CST); }
    const unsigned char was = __atomic_fetch_or(&s_coh_bitmap[line >> 3], bit, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s_coh_armed, 1, __ATOMIC_SEQ_CST);
    if (!(was & bit)) spu_process_barrier();
}

/* ---------------------------------------------------------------------------
 * PPU reservations (lwarx/ldarx), held to the same rule as an SPU's GETLLAR:
 * the reservation is the whole 128-byte granule, and ANY store to the granule
 * by another agent -- an SPU DMA PUT, PUTLLC or PUTLLUC, another PPU thread's
 * store or store-conditional -- clears it. Comparing values cannot express
 * that (a store of identical bytes still clears a reservation), so a PPU
 * reservation marks its line in the bitmap like an SPU's does, which routes
 * every writer of the line through the notify below, and the notify clears
 * the record. A thread's own plain stores leave its own reservation alone.
 *
 * Records live in this static table, indexed by a per-thread slot claimed on
 * the thread's first lwarx and released at its exit: nothing points into a
 * thread's stack, so a thread that dies without releasing leaks a slot, not
 * a dangling pointer. Every access holds the lock-line lock.
 * -------------------------------------------------------------------------*/
#define SPU_COH_MAX_PPU 256
/* line/valid: written by the owner under the stripe(s) of the line(s) it
 * reserves, cleared by a notifier under the stripe of the line it writes,
 * read by every notifier -- so accessed atomically. used: claimed by CAS. */
/* lv: line (low 32) and valid (bit 32) in one word, cleared by CAS from the
 * exact value a notifier saw -- the same protocol as spu_context.resv_word. */
static struct { uint64_t lv; uint32_t used; uint32_t pad; } s_ppu_resv[SPU_COH_MAX_PPU];
static int s_ppu_resv_hi;                         /* slots in use are below this */
#define PSLOT_LV(i)     __atomic_load_n(&s_ppu_resv[i].lv, __ATOMIC_ACQUIRE)
#define PSLOT_LINE(i)   ((uint32_t)PSLOT_LV(i))
#define PSLOT_VALID(i)  ((int)(PSLOT_LV(i) >> 32))
#ifdef _WIN32
static __declspec(thread) int t_ppu_slot = -1;
#else
static __thread int t_ppu_slot = -1;
#endif

static unsigned char s_ppu_hint[SPU_COH_BITMAP_SZ];   /* lines a PPU thread has ever reserved (never cleared) */
static void ppu_resv_clear(uint32_t line, int except)
{
    /* The writer's half of the Dekker pair in spu_coh_ppu_reserve: the
     * caller has just stored into the line (a PUTLLC/PUTLLUC commit, a DMA
     * PUT, a coherent PPU store), and those stores must be globally visible
     * before the reservation records are read -- otherwise a PPU that
     * published its reservation and then read the line can miss both the
     * store and the break. A release store (RESV_DROP) orders nothing here. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* (Dead Souls, 2026-12-01) a line no PPU thread ever reserved has no record to clear: skip the walk
     * (5.7% of the main thread in the heavy map). spu_coh_ppu_reserve sets the line's hint (seq_cst)
     * before it publishes its record, and this reads it after the fence above: a reserver this test
     * misses comes later in the total order, so its own read of the line sees the caller's store. */
    if (!((__atomic_load_n(&s_ppu_hint[(line >> 7) >> 3], __ATOMIC_ACQUIRE) >> ((line >> 7) & 7)) & 1u)) return;
    const int hi = __atomic_load_n(&s_ppu_resv_hi, __ATOMIC_ACQUIRE);
    for (int i = 0; i < hi; i++) {
        if (i == except) continue;
        uint64_t v = PSLOT_LV(i);
        if ((v >> 32) && (uint32_t)v == line)
            __atomic_compare_exchange_n(&s_ppu_resv[i].lv, &v, v & 0xFFFFFFFFull, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
}

void spu_coh_ppu_reserve(uint32_t ea)
{
    coh_mark_line(ea);
    { const uint32_t ln = ea >> 7; if (!((__atomic_load_n(&s_ppu_hint[ln >> 3], __ATOMIC_RELAXED) >> (ln & 7)) & 1u))
          __atomic_fetch_or(&s_ppu_hint[ln >> 3], (unsigned char)(1u << (ln & 7)), __ATOMIC_SEQ_CST); }
    if (t_ppu_slot < 0) {
        for (int i = 0; i < SPU_COH_MAX_PPU; i++) {
            uint32_t z = 0;
            if (__atomic_compare_exchange_n(&s_ppu_resv[i].used, &z, 1u, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                t_ppu_slot = i;
                int hi = __atomic_load_n(&s_ppu_resv_hi, __ATOMIC_RELAXED);
                while (hi < i + 1 &&
                       !__atomic_compare_exchange_n(&s_ppu_resv_hi, &hi, i + 1, 0,
                                                    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) { }
                if (i + 1 > s_lim_coh_ppu.peak) ps3_lim_set(&s_lim_coh_ppu, i + 1);   /* highest slot */
                break;
            }
        }
        if (t_ppu_slot < 0) {
            ps3_lim_full(&s_lim_coh_ppu, "more than %d PPU threads hold reservations", SPU_COH_MAX_PPU);
            return;
        }
    }
    /* SEQ_CST, not RELEASE: this is one half of a Dekker pair. The PPU
     * publishes "I hold the line" and then READS other words of it; a writer
     * (an SPU PUTLLC) stores into the line and then READS this record to break
     * it (ppu_resv_clear). On x86 a release store is a plain mov that can sit
     * in the store buffer while the PPU's next loads run -- so the SPU finds no
     * reservation to break, the PPU reads the line from before the SPU's
     * commit, and the store-conditional succeeds on stale reads. inFAMOUS 2
     * deadlocked there: libsre's _cellSpursSendSignal read `waiting` as 0 just
     * as the fios decompression task set it, committed `signalled` without the
     * workload signal, and the task slept forever with waiting=signalled=1
     * (taskset 0x47E7E380, wid 3) -- the title never left its loading screen.
     * The matching fence on the writer side is in ppu_resv_clear. */
    __atomic_store_n(&s_ppu_resv[t_ppu_slot].lv, (uint64_t)(ea & ~127u) | (1ull << 32), __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* The line this thread holds a PPU reservation on, or ~0u: a new lwarx elsewhere
 * has to hold that line's stripe as well (spu_coherency.h). */
uint32_t spu_coh_ppu_held_line(void)
{
    if (t_ppu_slot < 0 || !PSLOT_VALID(t_ppu_slot)) return ~0u;
    return PSLOT_LINE(t_ppu_slot);
}

int spu_coh_ppu_holds(uint32_t ea)
{
    return t_ppu_slot >= 0 && PSLOT_VALID(t_ppu_slot) &&
           PSLOT_LINE(t_ppu_slot) == (ea & ~127u);
}

void spu_coh_ppu_drop(void)
{
    if (t_ppu_slot >= 0)
        __atomic_store_n(&s_ppu_resv[t_ppu_slot].lv, PSLOT_LV(t_ppu_slot) & 0xFFFFFFFFull, __ATOMIC_RELEASE);
}

void spu_coh_ppu_thread_exit(void)
{
    if (t_ppu_slot < 0) return;
    spu_lockline_lock();
    __atomic_store_n(&s_ppu_resv[t_ppu_slot].lv, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&s_ppu_resv[t_ppu_slot].used, 0u, __ATOMIC_RELEASE);
    spu_lockline_unlock();
    t_ppu_slot = -1;
}

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    {   /* the SPU's mark first, sequentially consistent: a PPU store either is seen by this
         * GETLLAR's read or sees the mark after its own barrier (ppu_resv_clear) */
        const uint32_t ln = ea >> SPU_COH_LINE_SHIFT;
        const unsigned char b = (unsigned char)(1u << (ln & 7));
        if (!(__atomic_load_n(&s_coh_spu_bitmap[ln >> 3], __ATOMIC_ACQUIRE) & b))
            __atomic_fetch_or(&s_coh_spu_bitmap[ln >> 3], b, __ATOMIC_SEQ_CST);
    }
    coh_mark_line(ea);

    if (!ctx) return;
    /* Already a member anywhere? Look at every slot before taking a free one:
     * stopping at the first free slot re-added a context that sat in a later
     * slot (an earlier context's slot had since been freed), and unregister
     * then removed one copy and left the other pointing at a dead stack. */
    /* Only this context's own thread adds it, so the membership check cannot
     * race another add of the same context; the slot is claimed by CAS because
     * other contexts join under other lines' stripes. */
    const int hi0 = COH_CTX_HI();
    for (int i = 0; i < hi0; i++)
        if (__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE) == ctx) return;
    if (s_coh_ctx_cap < 0) {
        const char* e = getenv("PS3_COH_CTX_MAX");
        const int v = e ? atoi(e) : 0;
        s_lim_coh_ctx.cap = (v > 0 && v < SPU_COH_MAX_CTX) ? v : SPU_COH_MAX_CTX;
        __atomic_store_n(&s_coh_ctx_cap, (int)s_lim_coh_ctx.cap, __ATOMIC_RELEASE);
    }
    for (int i = 0; i < s_coh_ctx_cap; i++) {
        spu_context* none = NULL;
        if (__atomic_compare_exchange_n(&s_coh_ctxs[i], &none, ctx, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            { int hi = __atomic_load_n(&s_coh_ctx_hi, __ATOMIC_RELAXED);
              while (hi < i + 1 &&
                     !__atomic_compare_exchange_n(&s_coh_ctx_hi, &hi, i + 1, 0,
                                                  __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) { }
              int n = 0;
              for (int k = 0; k < s_coh_ctx_cap; k++) n += __atomic_load_n(&s_coh_ctxs[k], __ATOMIC_RELAXED) != NULL;
              ps3_lim_set(&s_lim_coh_ctx, n); }
            /* SPU_COH_LOG=1: name each context as it joins the reserving set,
             * with the host call chain that reserved, so an entry that outlives
             * its context can be traced to the path that skipped unregister. */
#ifndef _WIN32
            { static _Atomic int s_l = -1; if (s_l < 0) s_l = getenv("SPU_COH_LOG") ? 1 : 0;
              if (s_l) {
                  void* bt[8]; int n = backtrace(bt, 8);
                  fprintf(stderr, "[spu-coh] + ctx %p img=%d spu=0x%X slot %d:", (void*)ctx,
                          ctx->image_id, ctx->spu_id, i);
                  for (int k = 1; k < n; k++) { Dl_info di;
                      if (dladdr(bt[k], &di) && di.dli_sname) fprintf(stderr, " %s", di.dli_sname); }
                  fprintf(stderr, "\n"); } }
#endif
            return;
        }
    }
    /* More live SPU contexts than the registry holds. The ones already in it
     * still get their events; this one would silently never wake, so say so. */
    ps3_lim_full(&s_lim_coh_ctx, "more than %d reserving SPU contexts -- spu=0x%X will not "
                 "receive lock-line events", s_coh_ctx_cap, ctx->spu_id);
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before the NULL store would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++)
        if (__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_RELAXED) == ctx)
            __atomic_store_n(&s_coh_ctxs[i], NULL, __ATOMIC_RELEASE);
    spu_lockline_unlock();
    /* PS3_SPU_WAKE_DEFER: a notifier that found ctx before it left (under a
     * stripe this lock waited for) may still be about to wake it. */
    coh_wait_unpinned(ctx);
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (int i = 0; i < SPU_COH_MAX_CTX; i++) {
        uintptr_t c = (uintptr_t)__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_RELAXED);
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, ((spu_context*)c)->image_id);
            __atomic_store_n(&s_coh_ctxs[i], NULL, __ATOMIC_RELEASE);
            spu_lockline_unlock();
            coh_wait_unpinned((spu_context*)c);   /* PS3_SPU_WAKE_DEFER, as in unregister */
            spu_lockline_lock();
        }
    }
    spu_lockline_unlock();
}

int spu_coh_is_reserved(uint32_t addr)
{
    if (!__atomic_load_n(&s_coh_armed, __ATOMIC_ACQUIRE)) return 0;
    uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (__atomic_load_n(&s_coh_bitmap[line >> 3], __ATOMIC_RELAXED) >> (line & 7)) & 1u;
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t line = ea & ~127u;
    ppu_resv_clear(line, -1);
    const int hi = COH_CTX_HI();
    for (int i = 0; i < hi; i++) {
        spu_context* c = __atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE);
        if (!c || (const void*)c == self) continue;
        if (spu_resv_break(c, line)) {
            spu_ev_raise(c, SPU_EVENT_LR);
            /* (2026-11-26) g_spu_lr_raise no longer counted: nobody reads it, and the one global atomic
             * line every reservation break added to bounced between the cores */
            coh_wake(c);
        }
    }
}

static void notify_spus(uint32_t line);
/* (2026-12-01) PS3_SPU_PARK_WATCH_SRC: "ppu" (default) = a watched line wakes a parked SPU only when the PPU
 * wrote it (the job posts the main thread then waits for); "all" = any writer. With "all" every kernel's own
 * workload bookkeeping on SPURS line 0 woke every other parked kernel (a wake storm: +75% CPU in the menu). */
static _Thread_local int t_pw_from_ppu;
static int s_pw_src_all = -1;

void spu_coh_notify_write(uint32_t ea)
{
    ppu_resv_clear(ea & ~127u, -1);
    notify_spus(ea & ~127u);
}

/* (Dead Souls) the split's counts, per thread, summed into the log once a minute: stores that skipped
 * the SPU notify (a line no SPU ever reserved) and stores that notified. */
static unsigned long s_split_skip_tot, s_split_ntf_tot;
static _Thread_local unsigned long t_split_skip, t_split_ntf;
static void split_count(int skipped)
{
    if (skipped) t_split_skip++; else t_split_ntf++;
    if (((t_split_skip + t_split_ntf) & 0xFFFFu) == 0) {          /* flush the thread's counts every 64k */
        __atomic_add_fetch(&s_split_skip_tot, t_split_skip, __ATOMIC_RELAXED);
        __atomic_add_fetch(&s_split_ntf_tot, t_split_ntf, __ATOMIC_RELAXED);
        t_split_skip = t_split_ntf = 0;
        static long long s_last;
#ifdef _WIN32
        const long long now = (long long)(GetTickCount64() / 1000);
#else
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now = (long long)ts.tv_sec;
#endif
        long long last = __atomic_load_n(&s_last, __ATOMIC_RELAXED);
        if (now - last >= 60 && __atomic_compare_exchange_n(&s_last, &last, now, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            const unsigned long sk = __atomic_exchange_n(&s_split_skip_tot, 0ul, __ATOMIC_RELAXED);
            const unsigned long nt = __atomic_exchange_n(&s_split_ntf_tot, 0ul, __ATOMIC_RELAXED);
            if (last) fprintf(stderr, "[coh-split] %lld s: %lu PPU stores skipped the SPU notify (no SPU ever reserved the line), %lu notified (%.0f%% saved)\n",
                              now - last, sk, nt, 100.0 * sk / (double)(sk + nt + 1));
        }
    }
}

/* A store by the current PPU thread: its own reservation survives it.
 * (Dead Souls, 2026-11-27) PS3_SPU_COH_SPLIT: was made default ON, then OFF again (=1 on): the first session
 * with it on had ~10 s stops with SPURS kernels waiting on 0x40297C80's lost-reservation event. It was turned off with
 * the reservation mirror after the 104 s freeze, but it is sound on its own: GETLLAR sets the line's
 * s_coh_spu_bitmap bit with a seq_cst RMW BEFORE it reads the line, and this store tests the bit
 * after ppu_resv_clear's seq_cst fence, so either this test sees the bit (and notifies) or the
 * GETLLAR's read sees this store -- and a read overlapping the store, which holds the line's stripe,
 * fails spu_lockline_read_valid and reads again. The mirror (PS3_SPU_RESV_MIRROR) stays OFF. */
static int s_split_chk_live = -1;   /* the live check switch (-1: DS_SPLIT_CHECK decides) */
void spu_coh_notify_write_from_ppu(uint32_t ea)
{
    ppu_resv_clear(ea & ~127u, t_ppu_slot);          /* its seq_cst fence orders the test below */
    if (__builtin_expect(s_coh_split < 0, 0)) {
        const char* e = getenv("PS3_SPU_COH_SPLIT"); s_coh_split = (e && *e == '1');   /* back to OFF: 10 s SPURS stalls in the first session with it on (2026-11-27) */
        fprintf(stderr, "[coh-split] %s (PS3_SPU_COH_SPLIT)\n", s_coh_split ? "on: PPU stores to lines no SPU ever reserved skip the SPU notify" : "off");
    }
    /* (2026-11-30) live A/B: PS3_SPU_COH_SPLIT_FILE=<file> (run.sh: work/cohsplit_on) -- the split is on while the
     * file exists; PS3_SPU_SPLIT_CHECK_FILE (work/splitcheck_on) the same for DS_SPLIT_CHECK. Looked at every 64k
     * stores and at most every 0.5 s. */
    { static const char *on_path, *chk_path; static _Thread_local unsigned t_n; static _Atomic unsigned long long next_ns;
      if (__builtin_expect(!on_path, 0)) {
          const char* e = getenv("PS3_SPU_COH_SPLIT_FILE"); on_path = e && *e ? e : "";
          e = getenv("PS3_SPU_SPLIT_CHECK_FILE"); chk_path = e && *e ? e : "";
      }
      if (*on_path && !(++t_n & 0xFFFFu)) {
          struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
          const unsigned long long now = (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
          if (now >= next_ns) {
              next_ns = now + 500000000ull;
              FILE* f = fopen(on_path, "r"); const int o = f != NULL; if (f) fclose(f);
              int c = 0; if (*chk_path) { f = fopen(chk_path, "r"); c = f != NULL; if (f) fclose(f); }
              if (o != s_coh_split || c != s_split_chk_live) {
                  s_coh_split = o; s_split_chk_live = c;
                  fprintf(stderr, "[coh-split] live: split %s, check %s\n", o ? "ON" : "off", c ? "ON" : "off");
              }
          }
      } }
    if (s_coh_split) {
        const uint32_t ln = ea >> SPU_COH_LINE_SHIFT;
        if (!((__atomic_load_n(&s_coh_spu_bitmap[ln >> 3], __ATOMIC_ACQUIRE) >> (ln & 7)) & 1u)) {   /* no SPU ever */
            /* DS_SPLIT_CHECK=1: before skipping, look whether some SPU does hold a reservation on the
             * line after all -- the split's 10 s SPURS stops say one can. Such a skip is logged (the
             * first 40, with what the context and both bitmaps say) and the notify sent anyway, so
             * the check never stalls the game: it only tells where the split is wrong. */
            static int s_chk = -1;
            if (s_split_chk_live >= 0) s_chk = s_split_chk_live;
            if (__builtin_expect(s_chk < 0, 0)) { const char* e = getenv("DS_SPLIT_CHECK"); s_chk = (e && *e == '1');
                if (s_chk) fprintf(stderr, "[coh-split] check on (DS_SPLIT_CHECK): a skip a reservation contradicts is logged and notified\n"); }
            int held = 0;
            if (s_chk) {
                const uint32_t line = ea & ~127u;
                const int hi = COH_CTX_HI();
                for (int i = 0; i < hi; i++) {
                    spu_context* c = __atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE);
                    if (!c) continue;
                    const uint64_t v = SPU_RESV_LOAD(c);
                    if ((v >> 32) && ((uint32_t)v & ~127u) == line) {
                        held = 1;
                        static int s_n;
                        if (PS3_LOG_FIRST(s_n, 40))
                            fprintf(stderr, "[coh-split] WRONG SKIP #%d: PPU store 0x%08X, line held by spu ctx %d (img %d, spu %X, pc 0x%05X) resv 0x%016llX; spu-bit %u, coh-bit %u\n",
                                    s_n, ea, i, c->image_id, c->spu_id, (unsigned)(c->pc & SPU_LS_MASK), (unsigned long long)v,
                                    (unsigned)((s_coh_spu_bitmap[ln >> 3] >> (ln & 7)) & 1u), (unsigned)((s_coh_bitmap[ln >> 3] >> (ln & 7)) & 1u));
                    }
                }
            }
            if (!held) { split_count(1); return; }
        }
        split_count(0);
    }
    t_pw_from_ppu = 1;
    notify_spus(ea & ~127u);
    t_pw_from_ppu = 0;
}

/* (Dead Souls) DS_SPURS_STAT=1: the SPURS profiler (phase 1 of the SPURS HLE). A host thread samples
 * every registered SPU context ~1000 times a second and files the sample under the image whose code
 * holds its pc (a resident code slot -- kernel 101, policy modules 102..104, a task, a job -- or the
 * context's own image); every 10 s: each image's share, the hottest (image, pc) pairs, and the lines
 * the PPU's stores notified most (the SPURS control lines the HLE would take over). */
#ifndef _WIN32
#include <pthread.h>
#include <time.h>
#include <unistd.h>
static int s_sst_on = -1;
static unsigned long s_sst_img[512];
enum { SST_PC = 2048, SST_LN = 512 };
static struct { uint32_t key; unsigned long n; } s_sst_pc[SST_PC], s_sst_ln[SST_LN], s_sst_rl[SST_LN];
static unsigned long s_sst_samples, s_sst_notifies, s_sst_parked;
/* every 128-byte line of the 4 GB space an SPU has ever reserved (GETLLAR), one bit each (4 MB, lazily
 * touched): splits ALL the PPU's notifies -- not only the 8 hottest lines -- into lines some SPU
 * waits on and lines only the PPU uses (lwmutex, game data: what an lwmutex HLE would take away) */
static uint8_t s_sst_ever[1u << 22];
static unsigned long s_sst_n_spu, s_sst_n_ppu;
static void sst_bump(void* tab, unsigned cap, uint32_t key)
{
    struct { uint32_t key; unsigned long n; }* t = tab;
    for (unsigned i = (key * 2654435761u) & (cap - 1), k = 0; k < 16; i = (i + 1) & (cap - 1), k++) {
        if (t[i].key == key) { __atomic_add_fetch(&t[i].n, 1ul, __ATOMIC_RELAXED); return; }
        if (!t[i].key) {
            uint32_t z = 0;
            if (__atomic_compare_exchange_n(&t[i].key, &z, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) || t[i].key == key) {
                __atomic_add_fetch(&t[i].n, 1ul, __ATOMIC_RELAXED); return; }
        }
    }
}
static int sst_image_of(const spu_context* c, uint32_t pc)
{
    for (unsigned k = 0; k < SPU_RESIDENT_CODE_SLOTS; k++) {
        const int id = c->resident_code[k].image_id;
        if (id && pc >= c->resident_code[k].lsa && pc < c->resident_code[k].lsa + c->resident_code[k].size) return id;
    }
    return c->image_id;
}
static void sst_print(void)
{
    unsigned long tot = s_sst_samples; if (!tot) return;
    fprintf(stderr, "[spurs-stat] %lu running samples (+%lu asleep in a wait = %.0f%% of SPU time); running, by image:",
            tot, s_sst_parked, 100.0 * s_sst_parked / (double)(tot + s_sst_parked));
    for (int i = 0; i < 512; i++) if (s_sst_img[i] * 200 >= tot) fprintf(stderr, " %d=%.1f%%", i, 100.0 * s_sst_img[i] / tot);
    fprintf(stderr, "\n[spurs-stat] hottest (image:pc):");
    for (int r = 0; r < 12; r++) {
        int best = -1; for (int i = 0; i < SST_PC; i++) if (s_sst_pc[i].n && (best < 0 || s_sst_pc[i].n > s_sst_pc[best].n)) best = i;
        if (best < 0) break;
        fprintf(stderr, " %u:%05X=%.1f%%", s_sst_pc[best].key >> 20, (s_sst_pc[best].key & 0xFFFFF) << 2, 100.0 * s_sst_pc[best].n / tot);
        s_sst_pc[best].n = 0;
    }
    fprintf(stderr, "\n[spurs-stat] notify split: %lu on lines an SPU has reserved, %lu (%.0f%%) on lines no SPU ever reserved",
            s_sst_n_spu, s_sst_n_ppu, 100.0 * s_sst_n_ppu / (double)(s_sst_n_spu + s_sst_n_ppu + 1));
    s_sst_n_spu = s_sst_n_ppu = 0;
    fprintf(stderr, "\n[spurs-stat] %lu PPU notifies; lines:", s_sst_notifies);
    for (int r = 0; r < 8; r++) {
        int best = -1; for (int i = 0; i < SST_LN; i++) if (s_sst_ln[i].n && (best < 0 || s_sst_ln[i].n > s_sst_ln[best].n)) best = i;
        if (best < 0) break;
        unsigned long r = 0;   /* SPU reservations of that line in the same 10 s */
        for (unsigned j = (s_sst_ln[best].key * 2654435761u) & (SST_LN - 1), q = 0; q < 16; j = (j + 1) & (SST_LN - 1), q++)
            if (s_sst_rl[j].key == s_sst_ln[best].key) { r = s_sst_rl[j].n; break; }
        fprintf(stderr, " %08X=%lu(spu-resv %lu)", s_sst_ln[best].key, s_sst_ln[best].n, r);
        s_sst_ln[best].n = 0;
    }
    fprintf(stderr, "\n");
    memset(s_sst_img, 0, sizeof s_sst_img); memset(s_sst_pc, 0, sizeof s_sst_pc); memset(s_sst_ln, 0, sizeof s_sst_ln);
    memset(s_sst_rl, 0, sizeof s_sst_rl);
    s_sst_samples = s_sst_notifies = s_sst_parked = 0;
}
static void* sst_thread(void* arg)
{
    (void)arg;
    unsigned ticks = 0;
    for (;;) {
        struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL);
        const int hi = COH_CTX_HI();
        for (int i = 0; i < hi; i++) {
            const spu_context* c = __atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE);
            if (!c) continue;
            if (__atomic_load_n(&c->coh_parked, __ATOMIC_RELAXED)) { s_sst_parked++; continue; }   /* asleep in a wait */
            const uint32_t pc = (uint32_t)c->pc & SPU_LS_MASK;
            const int img = sst_image_of(c, pc) & 511;
            s_sst_img[img]++; s_sst_samples++;
            sst_bump(s_sst_pc, SST_PC, ((uint32_t)img << 20) | (pc >> 2));
        }
        if (++ticks % 10000 == 0) sst_print();
    }
    return NULL;
}
static inline int sst_on(void)
{
    if (__builtin_expect(s_sst_on < 0, 0)) {
        const char* e = getenv("DS_SPURS_STAT"); int on = e && *e == '1', un = -1;
        if (__atomic_compare_exchange_n(&s_sst_on, &un, on, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && on) {
            pthread_t t; pthread_create(&t, NULL, sst_thread, NULL); pthread_detach(t);
            fprintf(stderr, "[spurs-stat] SPURS profiler on (DS_SPURS_STAT)\n");
        }
    }
    return s_sst_on;
}
#else
static inline int sst_on(void) { return 0; }
static void sst_bump(void* t, unsigned c, uint32_t k) { (void)t; (void)c; (void)k; }
static unsigned long s_sst_notifies; enum { SST_LN = 1 }; static struct { uint32_t key; unsigned long n; } s_sst_ln[1];
static uint8_t s_sst_ever[1]; static unsigned long s_sst_n_spu, s_sst_n_ppu;
#endif

/* (Dead Souls) PS3_SPU_RESV_MIRROR (default 1): every registered context's reservation word, copied
 * into one packed array (s_coh_ctxs order) at the moment the reservation is published (GETLLAR,
 * spu_coh_resv_mirror_set, before its word). A PPU store's notify used to load each context's own
 * resv_word -- one cache line per SPU, each written by its SPU all the time: ~24% of the main thread in
 * the heavy map. Now it reads the packed copies and visits only a context whose copy names this line.
 * A copy is only ever a superset: drops and breaks leave it stale-valid (one extra exact check), and a
 * context without a slot turns the mirror off for good (the full scan, as before). */
static uint64_t s_resv_mirror[SPU_COH_MAX_CTX] __attribute__((aligned(64)));
static int s_mirror_on = -1;          /* -1 unread, 0 off, 1 on */
static _Thread_local spu_context* t_mirror_ctx;
static _Thread_local int t_mirror_slot = -1;
static inline int resv_mirror_on(void)
{
    int v = __atomic_load_n(&s_mirror_on, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char* e = getenv("PS3_SPU_RESV_MIRROR");
        int want = (e && *e == '1'), unread = -1;   /* default OFF (2026-11-27): a lost-wakeup freeze followed it */
        __atomic_compare_exchange_n(&s_mirror_on, &unread, want, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        v = __atomic_load_n(&s_mirror_on, __ATOMIC_ACQUIRE);
    }
    return v;
}
void spu_coh_resv_mirror_set(spu_context* c, uint64_t word)
{
#ifndef _WIN32
    if (__builtin_expect(s_sst_on > 0, 0)) {
        sst_bump(s_sst_rl, SST_LN, (uint32_t)word & ~127u);
        const uint32_t ln = (uint32_t)word >> 7;
        if (!(s_sst_ever[ln >> 3] & (1u << (ln & 7)))) __atomic_or_fetch(&s_sst_ever[ln >> 3], (uint8_t)(1u << (ln & 7)), __ATOMIC_RELAXED);
    }
#endif
    if (!resv_mirror_on()) return;
    int slot = (t_mirror_ctx == c) ? t_mirror_slot : -1;
    if (slot < 0 || __atomic_load_n(&s_coh_ctxs[slot], __ATOMIC_RELAXED) != c) {
        slot = -1;
        const int hi = COH_CTX_HI();
        for (int i = 0; i < hi; i++)
            if (__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE) == c) { slot = i; break; }
        if (slot < 0) {   /* not registered: the notifiers cannot rely on the copies any more */
            __atomic_store_n(&s_mirror_on, 0, __ATOMIC_SEQ_CST);
            static int said; if (!said++) fprintf(stderr, "[spu-coh] reservation mirror off: a context without a slot\n");
            return;
        }
        t_mirror_ctx = c; t_mirror_slot = slot;
    }
    if (__atomic_load_n(&s_resv_mirror[slot], __ATOMIC_RELAXED) != word)   /* same line again: no store */
        __atomic_store_n(&s_resv_mirror[slot], word, __ATOMIC_SEQ_CST);
}

/* (Dead Souls 2026-11-30) the GETLLAR park's watch list. A SPURS kernel idles by polling SEVERAL lines in
 * turn (workload selection, the job chain, ...); the park (spu_channels.c) puts it to sleep after 256 polls that
 * found every one of them unchanged -- but only the LAST line polled is reserved, so a write to one of the
 * others (the PPU posting a job) woke nobody: the kernel slept its full 1 ms, every batch (menu: 104 ms/s of
 * PPU job waits; with the park off 3.2). Now the parked context lists every line it was polling here, and a
 * notify to any of them wakes it. Indexed like s_coh_ctxs; n = 0: not parked / nothing listed.
 * PS3_SPU_PARK_WATCH=0: the old single-line wake. */
#define PW_MAX 8
static uint32_t s_pw_line[SPU_COH_MAX_CTX][PW_MAX];
static int s_pw_n[SPU_COH_MAX_CTX];
static unsigned long s_pw_wakes;
int spu_coh_park_watch(spu_context* ctx, const uint32_t* lines, int n)
{
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) { const char* e = getenv("PS3_SPU_PARK_WATCH"); on = !(e && *e == '0'); }
    if (!on) return -1;
    if (__builtin_expect(s_pw_src_all < 0, 0)) { const char* e = getenv("PS3_SPU_PARK_WATCH_SRC"); s_pw_src_all = e && !strcmp(e, "all"); }
    /* live A/B: the file $PS3_SPU_PARK_WATCH_OFF (run.sh: work/parkwatch_off) present = off; looked at every ~0.5 s */
    { static const char* off_path; static int off_now; static _Atomic unsigned long long next_ns;
      if (!off_path) { const char* e = getenv("PS3_SPU_PARK_WATCH_OFF"); off_path = e && *e ? e : ""; }
      if (*off_path) {
          struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
          const unsigned long long now = (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
          if (now >= next_ns) {
              next_ns = now + 500000000ull;
              FILE* f = fopen(off_path, "r"); const int o = f != NULL; if (f) fclose(f);
              if (o != off_now) { off_now = o; fprintf(stderr, "[park-watch] %s (%s)\n", o ? "OFF" : "ON", off_path); }
          }
          if (off_now) return -1;
      } }
    const int hi = COH_CTX_HI();
    for (int i = 0; i < hi; i++) {
        if (__atomic_load_n(&s_coh_ctxs[i], __ATOMIC_RELAXED) != ctx) continue;
        if (n > PW_MAX) n = PW_MAX;
        for (int k = 0; k < n; k++) s_pw_line[i][k] = lines[k] & ~127u;
        __atomic_store_n(&s_pw_n[i], n, __ATOMIC_SEQ_CST);
        return i;
    }
    return -1;
}
void spu_coh_park_unwatch(int slot)
{
    if (slot >= 0 && slot < SPU_COH_MAX_CTX) __atomic_store_n(&s_pw_n[slot], 0, __ATOMIC_RELEASE);
}
/* DS_WAKESTAT: which watched lines wake parked SPUs (the top 8, by line and SPU) */
static struct { uint32_t line, spu; unsigned long n; } s_pw_top[32];
static void pw_note(uint32_t line, const spu_context* c)
{
    static int st = -1; if (__builtin_expect(st < 0, 0)) st = getenv("DS_WAKESTAT") ? 1 : 0;
    if (!st) return;
    for (int i = 0; i < 32; i++) {
        if (s_pw_top[i].n && (s_pw_top[i].line != line || s_pw_top[i].spu != c->spu_id)) continue;
        s_pw_top[i].line = line; s_pw_top[i].spu = c->spu_id; s_pw_top[i].n++; return;
    }
}
void spu_coh_park_watch_top(void)
{
    for (int k = 0; k < 8; k++) {
        int b = -1;
        for (int i = 0; i < 32; i++) if (s_pw_top[i].n && (b < 0 || s_pw_top[i].n > s_pw_top[b].n)) b = i;
        if (b < 0) break;
        fprintf(stderr, "[ds-wake]   watched line %08X woke spu %X %lu times\n", s_pw_top[b].line, s_pw_top[b].spu, s_pw_top[b].n);
        s_pw_top[b].n = 0;
    }
    memset(s_pw_top, 0, sizeof s_pw_top);
}
unsigned long spu_coh_park_watch_wakes(void) { return __atomic_exchange_n(&s_pw_wakes, 0ul, __ATOMIC_RELAXED); }

static void notify_spus(uint32_t line)
{
    if (__builtin_expect(sst_on() > 0, 0)) {
        s_sst_notifies++; sst_bump(s_sst_ln, SST_LN, line);
        const uint32_t ln = line >> 7;
        if (s_sst_ever[ln >> 3] & (1u << (ln & 7))) s_sst_n_spu++; else s_sst_n_ppu++;
    }
    const int hi = COH_CTX_HI();
    const int mir = resv_mirror_on();
    for (int i = 0; i < hi; i++) {
        if (mir) {
            const uint64_t m = __atomic_load_n(&s_resv_mirror[i], __ATOMIC_ACQUIRE);
            if (!(m >> 32) || ((uint32_t)m & ~127u) != line) continue;
        }
        spu_context* c = __atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE);
        if (!c) continue;
        if (spu_resv_break(c, line)) {        /* lost: PUTLLC must fail */
            spu_ev_raise(c, SPU_EVENT_LR);
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
             * always fails for "no reservation" is useless without knowing who
             * took it away -- a peer SPU, or the PPU committing to the line. */
            { static _Atomic int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((__atomic_add_fetch(&n, 1ull, __ATOMIC_RELAXED) % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            /* (2026-11-26) g_spu_lr_raise no longer counted: nobody reads it, and the one global atomic
             * line every reservation break added to bounced between the cores */
            /* The event_status store has to be visible before the wake. The
             * waiter re-polls its predicate on a timeout as well, so a
             * straggling store costs latency and not the wakeup itself.
             * PS3_SPU_WAKE_DEFER: issued once this thread drops its stripes. */
            coh_wake(c);
        } else if (t_pw_from_ppu || s_pw_src_all > 0) {
            const int pn = __atomic_load_n(&s_pw_n[i], __ATOMIC_ACQUIRE);
            for (int k = 0; k < pn; k++)
                if (s_pw_line[i][k] == line) { __atomic_add_fetch(&s_pw_wakes, 1ul, __ATOMIC_RELAXED); pw_note(line, c); coh_wake(c); break; }
        }
    }
}

/* (Kenzan) Reservation marks that expire. A line's bit (and its page's PPU_ST_PMAP bit 2) was set
 * for good by its first reservation, so one lwarx on a stack word sent every store to that page --
 * the main thread's stack, 0x0FEFF000 -- down the careful path for the rest of the run: 56 million
 * careful stores a second in the festival, 2.4 million of them through the lock and the SPU notify,
 * with no reservation anywhere near. kz_coh_expire clears the marks of pages no line of which has
 * been reserved for age_s seconds and none of which any SPU or PPU reservation holds now. It runs
 * under every lock-line stripe, and every marking (coh_mark_line) and every reservation record is
 * made under its stripe, so no reservation can appear in the page while it clears. A later
 * reservation marks again with its process barrier, exactly as a first one does.
 * KZ_COH_EXPIRE=0 turns it off. Returns the pages it cleared. */
unsigned kz_coh_expire(int age_s)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    const uint16_t now = (uint16_t)(t.tv_sec & 0xFFFFu);
    unsigned cleared = 0;
    spu_lockline_lock();
    uint32_t live[SPU_COH_MAX_CTX + SPU_COH_MAX_PPU]; int nlive = 0;
    const int hi = COH_CTX_HI();
    for (int i = 0; i < hi; i++) {
        spu_context* c = __atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE);
        if (c && SPU_RESV_VALID(c)) live[nlive++] = SPU_RESV_EA(c) >> 12;
    }
    const int phi = __atomic_load_n(&s_ppu_resv_hi, __ATOMIC_ACQUIRE);
    for (int i = 0; i < phi; i++) {
        const uint64_t lv = PSLOT_LV(i);
        if (lv >> 32) live[nlive++] = (uint32_t)lv >> 12;
    }
    for (uint32_t p = 0; p < (1u << 20); p++) {
        unsigned char* pm = &g_ppu_st_pmap[p];
        if (!(__atomic_load_n(pm, __ATOMIC_ACQUIRE) & 2u)) continue;
        if ((uint16_t)(now - s_kz_page_last[p]) <= (uint16_t)age_s) continue;
        int held = 0;
        for (int k = 0; k < nlive && !held; k++) if (live[k] == p) held = 1;
        if (held) continue;
        /* the page's 32 lines are 4 bitmap bytes */
        for (uint32_t b = 0; b < 4; b++) __atomic_store_n(&s_coh_bitmap[(p << 2) + b], (unsigned char)0, __ATOMIC_SEQ_CST);
        __atomic_fetch_and(pm, (unsigned char)~2u, __ATOMIC_SEQ_CST);
        cleared++;
    }
    spu_lockline_unlock();
    return cleared;
}

#ifdef __cplusplus
}
#endif

/* (Dead Souls) the black box: every registered SPU context's state, once per call site and stall -- called
 * by the main thread's job wait (lifted ppu_recomp_001.cpp ds_spin_wait) after ~3 s without the job done.
 * A lost wake-up (the main thread waiting on a job, the SPUs asleep) then shows where each SPU sleeps. */
__attribute__((visibility("default"))) void spu_coh_dump_contexts(const char* why)
{
    fprintf(stderr, "[blackbox] %s: %d context slot(s)\n", why, COH_CTX_HI());
    const int hi = COH_CTX_HI();
    for (int i = 0; i < hi; i++) {
        const spu_context* c = __atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE);
        if (!c) continue;
        const uint64_t rw = SPU_RESV_LOAD((spu_context*)c);
        fprintf(stderr, "[blackbox]  spu %X img %d task %d ovl %d pc 0x%05X lr 0x%05X resv %s 0x%08X ev_status 0x%X ev_mask 0x%X "
                        "parked %ld int_en %d stop %u status 0x%X\n",
                c->spu_id, c->image_id, c->resident_task, c->resident_ovl, (unsigned)c->pc & SPU_LS_MASK,
                c->gpr[0]._u32[0] & SPU_LS_MASK, (rw >> 32) ? "valid" : "none", (uint32_t)rw,
                c->event_status, c->event_mask, c->coh_parked, c->int_enable, c->stop_request, c->status);
    }
}
/* (Dead Souls 2026-12-01) the native job-chain runner borrows the identity (SPU group / id) of a real SPURS SPU
 * context so the events its jobs send reach the same lv2 queue: the registered contexts, read-only. */
int spu_coh_ctx_count(void) { return COH_CTX_HI(); }
spu_context* spu_coh_ctx_at(int i) { return (i >= 0 && i < SPU_COH_MAX_CTX) ? __atomic_load_n(&s_coh_ctxs[i], __ATOMIC_ACQUIRE) : NULL; }
