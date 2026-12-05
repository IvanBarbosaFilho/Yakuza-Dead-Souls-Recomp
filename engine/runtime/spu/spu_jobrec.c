/* SPU job record / replay equivalence checker. See spu_jobrec.h for the modes.
 *
 * The unit of recording is one call of a WWS job module by the job manager
 * (pm_wwsjob, the lifted policy module): its `bisle` at LS 0x3214 branches to
 * the job's entry in the job code buffer (0x4000+, the resident job overlay)
 * with interrupts enabled and the return address 0x3218 in r0, and the job runs
 * until it returns there. Everything in between -- the job, the job-manager API
 * calls it makes, and the job manager's interrupt handler, which runs inside the
 * job whenever a DMA-list stall notification is pending -- is one record.
 *
 * What comes from outside the SPU while it runs is recorded and served back on
 * replay: the values of channel reads and counts that other processors or the
 * host clock feed (event status, signal notification, the decrementer, the
 * inbound mailbox, the outbound mailbox counts), the bytes each DMA GET
 * delivered, and each atomic's outcome. Everything else the runtime computes
 * again from the job's own state, and the result is compared with what it
 * computed in the recording. What the job writes out -- channel writes, DMA PUT
 * bytes, atomics' store data -- is compared as it happens; the final local
 * store, register file and runtime context are compared at the end.
 *
 * Interrupts. The handler's operations form their own stream (ctx->irq_saved is
 * set between the take and its iret); each stream is matched in order on its
 * own, so a build whose lifted code takes the same interrupt at another point of
 * the job (merged chunks have fewer interrupt check points) still lines up
 * operation for operation. */
#include "spu_context.h"
#include "spu_dma.h"
#include "spu_jobrec.h"
#include "ps3emu/ps3_ftrace.h"   /* PS3_FT_SPU_JOB: one span per job call (stats mode) */
#include "../platform/win32_compat.h"
#include "../platform/ds_pthread_win.h"   /* (Windows) the runner's pthread calls */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <unistd.h>   /* usleep: the raw-job trigger thread */
#endif
#ifndef _WIN32
#include <pthread.h>
#endif
#ifndef _WIN32
#include <dirent.h>   /* the replay's directory scan */
#include "../platform/msvc_compat.h"   /* _fseeki64/_ftelli64, _aligned_malloc/_aligned_free */
#endif

/* The path separator in the recording folder's file names. */
#ifdef _WIN32
#define JR_SEP   '\\'
#define JR_SEP_S "\\"
#else
#define JR_SEP   '/'
#define JR_SEP_S "/"
#endif

PS3_MV_DEF(volatile int, g_spu_jobrec_mode, , = 0)
volatile int g_spu_jobrec_learn = 0;
static int s_cs_on;   /* the job census (below) */
static void cs_note(uint32_t bea, uint64_t ns, int native);   /* SPU_JR_HOOKS (spu_jobrec.h): on while the runner learns, i.e. while the chain is emulated */   /* (slim split) the game module's copy once bound: ps3_module_vars.h */

extern void spu_indirect_branch(spu_context* ctx);
extern void spu_drain_call(spu_context* ctx, uint32_t return_pc);
extern int  spu_run_with_halt(void (*entry)(spu_context*), spu_context* ctx);
extern void spu_halt(spu_context* ctx);
extern void spu_mfc_release(spu_context* ctx);
extern void spu_overlay_note_get(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern uint32_t spu_interp_run_until(spu_context* ctx, uint32_t start_lsa, uint32_t stop_lsa);

/* PS3_JOBREPLAY_INTERP=1: replay on the SPU interpreter (spu_interp.c) instead of
 * the lifted code -- a third opinion on the lifter (control flow, register use,
 * merged chunks), which shares only the instruction helpers with it. The
 * interpreter takes no interrupts, so only recordings that took none are run. */
static int s_interp = 0;

/* ------------------------------------------------------------------------- */
/* Recording format                                                          */
/* ------------------------------------------------------------------------- */
#define JR_MAGIC   "PS3JREC1"
#define JR_VERSION 1u
#define JR_MAX_OVL 512

enum { JR_SKIP_RDCH = 1, JR_SKIP_RCHCNT = 2, JR_SKIP_WRCH = 4, JR_SKIP_ATOM = 8, JR_SKIP_STOP = 16 };

enum { EV_RDCH = 1, EV_RCHCNT = 2, EV_WRCH = 3, EV_DMA = 4, EV_ATOM = 5, EV_STOP = 6, EV_IRQ = 7 };
static const char* const s_ev_name[] = { "?", "rdch", "rchcnt", "wrch", "dma", "atomic", "stop", "irq" };

/* One operation. stream: 0 = the job (and the job-manager code it calls),
 * 1 = inside the interrupt handler, 2 = information only (not matched). */
typedef struct jr_ev {
    uint8_t  type, stream;
    uint16_t ch;          /* channel, MFC command or stop code */
    uint32_t a, b, c, d;  /* per type, see the record functions */
    uint32_t len, off;    /* payload in the data blob */
} jr_ev;

/* The runtime context a job starts from / ends with (everything of
 * spu_context that dispatch, the MFC engine or the job can read, except the
 * register file and local store, which are stored beside it). */
typedef struct jr_state {
    uint32_t pc, status, stop_code, spu_id, spu_group_id;
    int32_t  image_id, resident_ovl, resident_task, module_img_a00, policy_mode, park_on_empty_inmbox;
    uint32_t decrementer, srr0, event_status, event_mask, int_enable, irq_saved, irq_resume_pc;
    uint32_t mfc_lsa, mfc_eah, mfc_eal, mfc_size, mfc_tag, mfc_tag_mask, mfc_tag_status, atomic_stat;
    uint32_t code_base, host_depth, sn_defer, drain_ret_pc, irq_frame_set, ls_is_store;
    uint64_t steps, resv_word;
    uint8_t  resv_line[128];
    struct { uint32_t lsa, size, source_ea; int32_t image_id; uint32_t reloc; } resident_code[SPU_RESIDENT_CODE_SLOTS];
    uint32_t list_stall_mask, list_stall_stat;
    uint32_t list_stall_elem_lsa[32], list_stall_remaining[32], list_stall_dest_lsa[32], list_stall_cmd[32];
    uint64_t list_stall_ea_base[32];
    uint32_t rcv_evt[4];
    int32_t  rcv_evt_n, rcv_evt_i;
    uint32_t out_mbox_count, out_intr_mbox_count, mfc_bytes, pad0;
    uint8_t  mfc[1024];
} jr_state;

typedef struct jr_hdr {
    char     magic[8];
    uint32_t version, hdr_size, state_size, ev_size;
    int32_t  ovl;          /* resident job overlay image id (the module) */
    uint32_t entry_pc, ret_pc, seq, spu_id;
    uint32_t n_ev, data_len, n_end_lines;
    uint64_t t_ms;         /* ms since the process started */
    uint64_t dur_ns;       /* host time of the job call while recorded */
    uint32_t n_irq, n_irq_lr, n_get, n_put, n_atom, n_stop;
    uint64_t get_bytes, put_bytes;
    uint32_t reserved[8];
} jr_hdr;

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */
static char     s_dir[1024];
const char* spu_jobrec_dir(void) { return s_dir; }   /* spu_patch.c: spu_patches.txt goes beside the jobs */
static uint32_t s_ret_pc = 0x3218;
/* (Dead Souls) PS3_JOBREC_DS=1: libsre job chains instead of WWS -- a job call is a branch to
 * <base>+0x0/0x2C/0x3C where <base> holds the first 16 bytes of one of the title's raw job
 * modules (the EBOOT EAs below); its id is that module's image (161..166) and the return
 * address is the caller's r0 at the call, not a fixed one. */
static int s_ds;
static _Thread_local uint32_t t_jr_ret;
static int jr_ds_job_at(const spu_context* ctx, uint32_t pc)
{
    static const struct { uint32_t ea; int img; } J[] = {
        { 0x01254500u, 161 }, { 0x01275A00u, 162 }, { 0x01241400u, 163 },
        { 0x01252680u, 164 }, { 0x0125DA80u, 165 }, { 0x01265180u, 166 } };
    static const uint32_t offs[] = { 0x0u, 0x2Cu, 0x3Cu };
    for (unsigned k = 0; k < 3; k++) {
        if (pc < offs[k]) continue;
        const uint32_t b = pc - offs[k];
        if (b + 16 > SPU_LS_SIZE) continue;
        for (unsigned j = 0; j < sizeof J / sizeof J[0]; j++)
            if (!memcmp(ctx->ls + b, vm_base + J[j].ea, 16)) return J[j].img;
    }
    return 0;
}
static long     s_max = 8, s_every = 1;
/* (Dead Souls) PS3_JOBREC_FN=<image id>:<addr hex>[,...]: the unit is one CALL of that lifted function
 * (a SPURS task's work per activation -- gs_task, image 4: 0x7C10), entered through the probe build's
 * function-entry check (spu_probe_kill -> spu_jobrec_fn_call); its id is the image. Implies the DS
 * comparison rules (PS3_JOBREC_DS). */
enum { JR_FN_MAX = 16 };
static struct { int img; uint32_t addr, end, ends[4]; uint32_t link_end; int any_start; } s_fn[JR_FN_MAX];   /* end != 0: a SEGMENT (see spu_jobrec_fn_call); ends: <start>-<e1>/<e2>/... */
static int s_fn_n;
/* (Dead Souls) with only PS3_JOBREC_FN, the global mode is ON only while a call is being recorded:
 * armed, every hook (channels, DMA, atomics, the inline channel paths turned off) cost the SPUs enough
 * to stall the game. g_spu_jobrec_fn_armed lets the probe build's entry check reach spu_jobrec_fn_call. */
volatile int g_spu_jobrec_fn_armed;
static int s_fn_mode;              /* the mode the recording runs with */
/* (Dead Souls) segments that end at the next indirect branch (PS3_JOBREC_FN=<img>:<start>-*): the SPURS
 * task gs_task is a state machine whose dispatcher resumes its generators by indirect branches, so a
 * generator's work is the span from the branch to it to the next one. The indirect-branch hook opens
 * and closes them, during recording and replay alike; no probe build is needed. While recording, the
 * hooks are on only for DS_JOBREC_IB_SECS (default 3) after DS_JOBREC_IB_TRIGGER=<file> appears. */
static int s_fn_ib;
/* DS_JOBREC_IB_PER=<n>: at most n recordings per start address of the "*" segments (default 0 = only the
 * per-module PS3_JOBREC_MAX): every generator gets its share instead of the first calls of the window. */
static int s_ib_per;
static uint16_t s_ib_per_n[SPU_LS_SIZE / 4];
static volatile int s_fn_active;   /* calls being recorded now */
static uint64_t s_after_ms = 0, s_gap_ms = 0;
static uint8_t  s_want[JR_MAX_OVL];      /* 1 = record this overlay id */
static int      s_stat_sec = 10;
static uint64_t s_qpf = 1, s_qpc0 = 0;

static volatile long long s_calls[JR_MAX_OVL], s_ns[JR_MAX_OVL], s_max_ns[JR_MAX_OVL];
static volatile long      s_recorded[JR_MAX_OVL], s_seen[JR_MAX_OVL];
static volatile long long s_last_rec_ms[JR_MAX_OVL];
static volatile long      s_aborted, s_overflow, s_skipped_nested;
static volatile long long s_last_stat_ms;
static volatile long long s_rec_ns;          /* host time spent recording (capture + file) */

static uint64_t jr_qpc(void) { LARGE_INTEGER q; QueryPerformanceCounter(&q); return (uint64_t)q.QuadPart; }
static uint64_t jr_ns(uint64_t d) { return (uint64_t)((double)d * 1e9 / (double)s_qpf); }
static uint64_t jr_ms_now(void) { return (uint64_t)((double)(jr_qpc() - s_qpc0) * 1e3 / (double)s_qpf); }

static int s_ds_raw_any(void)
{
    int w = getenv("PS3_JOBSTAT") != NULL;
    for (int i = 161; i <= 166; i++) w |= s_want[i];
    return w;
}
static void jr_parse_ids(const char* e, uint8_t* set, uint8_t v)
{
    while (e && *e) {
        char* end;
        long id = strtol(e, &end, 0);
        if (end == e) { e++; continue; }
        if (id >= 0 && id < JR_MAX_OVL) set[id] = v;
        e = end;
    }
}

/* ------------------------------------------------------------------------- */
/* (Dead Souls) DS_GSTRACE: the dynamic map of one SPU image                 */
/* ------------------------------------------------------------------------- */
/* DS_GSTRACE=<image id>[:<seconds>] (gs_task = 4, the lifted spu_0003; default 3 s) with
 * DS_GSTRACE_TRIGGER=<file>: when the file appears, every SPU operation made while that image's code
 * is running is written to work/gstrace/<time>.gst for the given seconds, then the hooks go off again:
 * DMA (command, LSA, EA, size and the bytes moved: a GET's source, a PUT's local-store data), channel
 * reads (with the value read) / counts / writes, atomics (with the line), indirect branches (target and
 * link), stops; plus one copy of each SPU's local store and registers the first time it is seen. The
 * hooks are the job recorder's (all off: one load and a branch not taken; on, the lifted code takes
 * the full channel path). tools/gs_task/gstrace.py reads the file. */
#define GST_MAGIC "DSGSTR01"
enum { GST_DMA = 1, GST_RDCH = 2, GST_RCHCNT = 3, GST_WRCH = 4, GST_ATOM = 5, GST_IB = 6, GST_STOP = 7, GST_LS = 8, GST_END = 9, GST_PROBE = 10 };
#pragma pack(push, 1)
typedef struct gst_rec { uint8_t type, spu; uint16_t ch; uint32_t pc, a, b, c, len; uint64_t t_ns; } gst_rec;
#pragma pack(pop)
static int      s_gst_img = -1, s_gst_secs = 3;
static char     s_gst_trig[512];
static FILE*    s_gst_f;
static uint64_t s_gst_t0, s_gst_n[16], s_gst_bytes;
static uint32_t s_gst_seen[64];
static CRITICAL_SECTION s_gst_mx;
static _Thread_local int t_gst_skip;
/* DS_GSTRACE_SNAP=<pc>[,<pc>...][:<max>]: at every indirect branch to one of those addresses (a
 * generator the dispatcher calls), a GST_LS record with ch = 1 -- the whole local store and register
 * file at the call -- at most <max> (default 40) per address and trace: the starting points of an
 * offline replay of that generator (tools/gs_task). */
enum { GST_SNAP_MAX = 16 };
static uint32_t s_gst_snap_pc[GST_SNAP_MAX]; static int s_gst_snap_n, s_gst_snap_max = 40, s_gst_snap_done[GST_SNAP_MAX];
extern uint8_t* vm_base;
static int gst_img_of(const spu_context* c)
{
    const uint32_t pc = c->pc & SPU_LS_MASK;
    for (unsigned k = 0; k < SPU_RESIDENT_CODE_SLOTS; k++) {
        const int id = c->resident_code[k].image_id;
        if (id && pc >= c->resident_code[k].lsa && pc < c->resident_code[k].lsa + c->resident_code[k].size) return id;
    }
    return c->resident_task > 0 ? c->resident_task : c->image_id;
}
static uint64_t gst_ns(void) { return (uint64_t)((jr_qpc() - s_gst_t0) * 1000000000.0 / (double)s_qpf); }
static void gst_write(spu_context* c, int type, uint32_t ch, uint32_t a, uint32_t b, uint32_t cc, const void* data, uint32_t len)
{
    EnterCriticalSection(&s_gst_mx);
    if (s_gst_f) {
        const uint32_t sid = c->spu_id & 63u;
        if (!(s_gst_seen[sid] & 1u)) {   /* this SPU's first record: its local store and registers */
            s_gst_seen[sid] |= 1u;
            gst_rec r = { GST_LS, (uint8_t)c->spu_id, 0, c->pc & SPU_LS_MASK, (uint32_t)gst_img_of(c), 0, 0, SPU_LS_SIZE + 128u * 16u, gst_ns() };
            fwrite(&r, sizeof r, 1, s_gst_f); fwrite(c->ls, 1, SPU_LS_SIZE, s_gst_f); fwrite(c->gpr, 16, 128, s_gst_f);
            s_gst_bytes += sizeof r + r.len;
        }
        if (type == GST_IB)
            for (int k = 0; k < s_gst_snap_n; k++)
                if (a == s_gst_snap_pc[k] && s_gst_snap_done[k] < s_gst_snap_max) {
                    s_gst_snap_done[k]++;
                    gst_rec r = { GST_LS, (uint8_t)c->spu_id, 1, a, (uint32_t)gst_img_of(c), (uint32_t)k, 0, SPU_LS_SIZE + 128u * 16u, gst_ns() };
                    fwrite(&r, sizeof r, 1, s_gst_f); fwrite(c->ls, 1, SPU_LS_SIZE, s_gst_f); fwrite(c->gpr, 16, 128, s_gst_f);
                    s_gst_bytes += sizeof r + r.len; s_gst_n[GST_LS]++;
                }
        gst_rec r = { (uint8_t)type, (uint8_t)c->spu_id, (uint16_t)ch, c->pc & SPU_LS_MASK, a, b, cc, len, gst_ns() };
        fwrite(&r, sizeof r, 1, s_gst_f);
        if (len) fwrite(data, 1, len, s_gst_f);
        s_gst_n[type & 15]++; s_gst_bytes += sizeof r + len;
    }
    LeaveCriticalSection(&s_gst_mx);
}
static inline int gst_mine(spu_context* c)
{
    return (g_spu_jobrec_mode & SPU_JOBREC_TRACE) && !t_gst_skip && s_gst_f && gst_img_of(c) == s_gst_img;
}
static void* gst_thread(void* arg)
{
    (void)arg;
    for (;;) {
        Sleep(200);
        FILE* t = fopen(s_gst_trig, "rb");
        if (!t) continue;
        fclose(t); remove(s_gst_trig);
        char path[700]; CreateDirectoryA("gstrace", NULL);
        snprintf(path, sizeof path, "gstrace" JR_SEP_S "%llu.gst", (unsigned long long)time(NULL));
        FILE* f = fopen(path, "wb");
        if (!f) { fprintf(stderr, "[gstrace] cannot write %s\n", path); continue; }
        setvbuf(f, NULL, _IOFBF, 8u << 20);
        fwrite(GST_MAGIC, 1, 8, f); { uint32_t v[2] = { (uint32_t)s_gst_img, (uint32_t)sizeof(gst_rec) }; fwrite(v, 4, 2, f); }
        EnterCriticalSection(&s_gst_mx);
        s_gst_t0 = jr_qpc(); memset(s_gst_n, 0, sizeof s_gst_n); memset(s_gst_snap_done, 0, sizeof s_gst_snap_done); s_gst_bytes = 0; memset(s_gst_seen, 0, sizeof s_gst_seen);
        s_gst_f = f;
        LeaveCriticalSection(&s_gst_mx);
        __atomic_or_fetch(&g_spu_jobrec_mode, SPU_JOBREC_TRACE, __ATOMIC_SEQ_CST);
        fprintf(stderr, "[gstrace] image %d traced for %d s -> %s\n", s_gst_img, s_gst_secs, path);
        Sleep((DWORD)s_gst_secs * 1000);
        __atomic_and_fetch(&g_spu_jobrec_mode, ~SPU_JOBREC_TRACE, __ATOMIC_SEQ_CST);
        Sleep(50);   /* a hook already past its check finishes its record */
        EnterCriticalSection(&s_gst_mx);
        gst_rec end = { GST_END, 0, 0, 0, 0, 0, 0, 0, gst_ns() }; fwrite(&end, sizeof end, 1, f);
        s_gst_f = NULL; fclose(f);
        fprintf(stderr, "[gstrace] done: %.1f MB; snapshots %llu, dma %llu, rdch %llu, rchcnt %llu, wrch %llu, atomic %llu, ib %llu, stop %llu\n",
                s_gst_bytes / 1e6, (unsigned long long)s_gst_n[GST_LS], (unsigned long long)s_gst_n[GST_DMA], (unsigned long long)s_gst_n[GST_RDCH],
                (unsigned long long)s_gst_n[GST_RCHCNT], (unsigned long long)s_gst_n[GST_WRCH], (unsigned long long)s_gst_n[GST_ATOM],
                (unsigned long long)s_gst_n[GST_IB], (unsigned long long)s_gst_n[GST_STOP]);
        LeaveCriticalSection(&s_gst_mx);
    }
    return NULL;
}
static void* ibseg_thread(void* arg)
{
    const char* trig = (const char*)arg;
    const char* se = getenv("DS_JOBREC_IB_SECS"); const int secs = se && atoi(se) > 0 ? atoi(se) : 3;
    for (;;) {
        Sleep(200);
        FILE* t = fopen(trig, "rb"); if (!t) continue;
        fclose(t); remove(trig);
        fprintf(stderr, "[jobrec] indirect-branch segments: recording for %d s\n", secs);
        __atomic_or_fetch(&g_spu_jobrec_mode, SPU_JOBREC_IBSEG, __ATOMIC_SEQ_CST);
        Sleep((DWORD)secs * 1000);
        __atomic_and_fetch(&g_spu_jobrec_mode, ~SPU_JOBREC_IBSEG, __ATOMIC_SEQ_CST);
        fprintf(stderr, "[jobrec] indirect-branch segments: window closed\n");
    }
    return NULL;
}
static void ibseg_init(void)
{
    static char trig[512];
    const char* e = getenv("DS_JOBREC_IB_TRIGGER");
    if (!s_fn_ib || !e || !*e || !g_spu_jobrec_fn_armed) return;
    snprintf(trig, sizeof trig, "%s", e); remove(trig);
#ifdef _WIN32
    CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)(void*)ibseg_thread, trig, 0, NULL);
#else
    pthread_t th; if (pthread_create(&th, NULL, ibseg_thread, trig) == 0) pthread_detach(th);
#endif
    fprintf(stderr, "[jobrec] indirect-branch segments armed: the window opens when %s appears\n", trig);
}
static void gst_init(void)
{
    const char* e = getenv("DS_GSTRACE"); const char* tr = getenv("DS_GSTRACE_TRIGGER");
    if (!e || !*e || !tr || !*tr) return;
    s_gst_img = atoi(e); const char* c = strchr(e, ':'); if (c) s_gst_secs = atoi(c + 1) > 0 ? atoi(c + 1) : 3;
    snprintf(s_gst_trig, sizeof s_gst_trig, "%s", tr); remove(s_gst_trig);
    if ((e = getenv("DS_GSTRACE_SNAP")) && *e) {
        const char* q = e;
        while (*q && *q != ':' && s_gst_snap_n < GST_SNAP_MAX) {
            char* end; const unsigned long v = strtoul(q, &end, 16);
            if (end == q) break;
            s_gst_snap_pc[s_gst_snap_n++] = (uint32_t)v & SPU_LS_MASK;
            q = end; if (*q == ',') q++;
        }
        if (*q == ':' && atoi(q + 1) > 0) s_gst_snap_max = atoi(q + 1);
        fprintf(stderr, "[gstrace] call snapshots: %d address(es), at most %d each\n", s_gst_snap_n, s_gst_snap_max);
    }
    InitializeCriticalSection(&s_gst_mx);
#ifdef _WIN32
    CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)(void*)gst_thread, NULL, 0, NULL);
#else
    pthread_t th; if (pthread_create(&th, NULL, gst_thread, NULL) == 0) pthread_detach(th);
#endif
    fprintf(stderr, "[gstrace] armed: image %d for %d s when %s appears\n", s_gst_img, s_gst_secs, s_gst_trig);
}

/* (Dead Souls 2026-11-30) PS3_JOBREC_TRIGGER=<file> for raw-job recording (PS3_JOBREC_DS + PS3_JOBREC_MOD):
 * the whole recorder -- every hook, the inline channel paths off -- stays OFF until <file> appears (polled
 * every 200 ms, removed when found), then records for DS_JOBREC_SECS (default 6) or until PS3_JOBREC_MAX
 * jobs per wanted module, and switches itself off again (new recordings stop first; 300 ms later the
 * hooks). The game runs at full speed before and after: armed for a whole play session, a few seconds of
 * slowdown where the player triggers it. */
static volatile int s_rec_closed;
static int s_trig_mode;
static char s_trig_path[1024];
static void* jr_raw_trigger_thread(void* arg)
{
    (void)arg;
    const char* e = getenv("DS_JOBREC_SECS");
    const uint64_t secs = e && atoi(e) > 0 ? (uint64_t)atoi(e) : 6u;
    for (;;) {
        FILE* f = fopen(s_trig_path, "r");
        if (f) { fclose(f); remove(s_trig_path); break; }
        usleep(200000);
    }
    s_after_ms = jr_ms_now();
    fprintf(stderr, "[jobrec] triggered: recording for %llu s (%s)\n", (unsigned long long)secs, s_trig_path);
    g_spu_jobrec_mode = s_trig_mode;
    const uint64_t t0 = jr_ms_now();
    for (;;) {
        usleep(100000);
        int full = s_max > 0;
        for (int i = 0; full && i < JR_MAX_OVL; i++) if (s_want[i] && s_recorded[i] < s_max) full = 0;
        if (full || jr_ms_now() - t0 >= secs * 1000u) break;
    }
    s_rec_closed = 1;
    usleep(300000);
    g_spu_jobrec_mode = 0;
    fprintf(stderr, "[jobrec] recording window closed after %.1f s\n", (jr_ms_now() - t0) / 1000.0);
    return NULL;
}
static int jr_raw_trigger_arm(int mode)
{
    const char* te = getenv("PS3_JOBREC_TRIGGER");
    if (!(te && *te)) return 0;
    snprintf(s_trig_path, sizeof s_trig_path, "%s", te);
    s_trig_mode = mode;
    pthread_t th;
    if (pthread_create(&th, NULL, jr_raw_trigger_thread, NULL) != 0) return 0;
    pthread_detach(th);
    fprintf(stderr, "[jobrec] raw-job recording armed: off until %s appears\n", s_trig_path);
    return 1;
}

__attribute__((constructor)) static void jr_init(void)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_qpf = (uint64_t)f.QuadPart;
    s_qpc0 = jr_qpc();
    const char* rec = getenv("PS3_JOBREC");
    const char* rep = getenv("PS3_JOBREPLAY");
    const char* st  = getenv("PS3_JOBSTAT");
    int mode = 0;
    if (rep && *rep) {
        mode = SPU_JOBREC_REPLAY;
        snprintf(s_dir, sizeof s_dir, "%s", rep);
    } else {
        if (rec && *rec) {
            mode |= SPU_JOBREC_RECORD | SPU_JOBREC_STATS;
            snprintf(s_dir, sizeof s_dir, "%s", rec);
            CreateDirectoryA(s_dir, NULL);
        }
        if (st && *st && *st != '0') mode |= SPU_JOBREC_STATS;
    }
    const char* e;
    if ((e = getenv("PS3_JOBREC_RET")))   s_ret_pc = (uint32_t)strtoul(e, 0, 0) & SPU_LS_MASK;
    if ((e = getenv("PS3_JOBREC_DS")) && *e == '1') s_ds = 1;
    if ((e = getenv("PS3_JOBREC_FN")) && *e) {
        char buf[512]; snprintf(buf, sizeof buf, "%s", e);
        for (char* tok = strtok(buf, ","); tok && s_fn_n < JR_FN_MAX; tok = strtok(NULL, ",")) {
            char* c = strchr(tok, ':'); if (!c) continue;
            char* dash = NULL;
            s_fn[s_fn_n].img = atoi(tok); s_fn[s_fn_n].link_end = 0; s_fn[s_fn_n].any_start = 0;
            if (c[1] == '*') { s_fn[s_fn_n].any_start = 1; s_fn[s_fn_n].addr = 0xFFFFFFFFu; dash = c + 2; }
            else s_fn[s_fn_n].addr = (uint32_t)strtoul(c + 1, &dash, 16);
            s_fn[s_fn_n].end = 0; memset(s_fn[s_fn_n].ends, 0, sizeof s_fn[s_fn_n].ends);
            if (dash && dash[0] == '-' && dash[1] == '@') {      /* (Dead Souls) <start>-@<link>: one dispatcher call: ends at the
                                                                  * next indirect CALL whose link register is <link> */
                s_fn[s_fn_n].link_end = (uint32_t)strtoul(dash + 2, NULL, 16) & SPU_LS_MASK & ~3u;
                s_fn[s_fn_n].ends[0] = 0xFFFFFFFEu; s_fn[s_fn_n].end = 0xFFFFFFFEu; s_fn_ib = 1;
            } else if (dash && dash[0] == '-' && dash[1] == '*') {      /* (Dead Souls) <start>-*: ends at the next indirect branch */
                s_fn[s_fn_n].ends[0] = 0xFFFFFFFFu; s_fn[s_fn_n].end = 0xFFFFFFFFu; s_fn_ib = 1;
            } else if (dash && *dash == '-') {
                char* q = dash + 1;
                for (int j = 0; j < 4 && *q; j++) {
                    s_fn[s_fn_n].ends[j] = (uint32_t)strtoul(q, &q, 16);
                    if (*q == '/') q++; else break;
                }
                s_fn[s_fn_n].end = s_fn[s_fn_n].ends[0];
            }
            if (s_fn[s_fn_n].img > 0 && s_fn[s_fn_n].img < JR_MAX_OVL) { s_want[s_fn[s_fn_n].img] = 1; s_fn_n++; }
        }
        s_ds = 1;
    }
    if ((e = getenv("PS3_JOBREC_MAX")))   s_max = strtol(e, 0, 0);
    if ((e = getenv("DS_JOBREC_IB_PER"))) s_ib_per = atoi(e);
    if ((e = getenv("PS3_JOBREC_EVERY"))) s_every = strtol(e, 0, 0) > 0 ? strtol(e, 0, 0) : 1;
    if ((e = getenv("PS3_JOBREC_AFTER"))) s_after_ms = (uint64_t)(atof(e) * 1000.0);
    if ((e = getenv("PS3_JOBREC_GAP_MS"))) s_gap_ms = (uint64_t)strtoull(e, 0, 0);
    if ((e = getenv("PS3_JOBSTAT_SEC")))  s_stat_sec = atoi(e) > 0 ? atoi(e) : 10;
    /* Module filter: ids of the resident job overlay (jobmods_register.c:
     * spu_begin_image(N) per module). Default every module except the two whose
     * work the port moves to the GPU (PS3RECOMP_ENG_GPU_LIGHT/SSAO replace a
     * function of the light job, 219, and of the SSAO job, 226, with host code
     * that reads guest memory directly -- not through DMA -- so a recording of
     * them cannot hold their inputs). PS3_JOBREC_SKIPMOD="" records them too. */
    if ((e = getenv("PS3_JOBREC_MOD")) && *e) jr_parse_ids(e, s_want, 1);
    else memset(s_want, 1, sizeof s_want);
    e = getenv("PS3_JOBREC_SKIPMOD");
    jr_parse_ids(e ? e : "219,226", s_want, 0);
    /* PS3_JOBREC_FN without PS3_JOBREC_MOD: only the functions' images, not every raw job */
    if (s_fn_n && !((e = getenv("PS3_JOBREC_MOD")) && *e)) {
        memset(s_want, 0, sizeof s_want);
        for (int k = 0; k < s_fn_n; k++) s_want[s_fn[k].img] = 1;
    }
    if (mode & SPU_JOBREC_RECORD)
        fprintf(stderr, "[jobrec] RECORD to %s: max %ld per module, every %ld, after %.1f s, gap %llu ms, ret 0x%X\n",
                s_dir, s_max, s_every, s_after_ms / 1000.0, (unsigned long long)s_gap_ms, s_ret_pc);
    else if (mode & SPU_JOBREC_STATS)
        fprintf(stderr, "[jobrec] STATS: job calls per module every %d s\n", s_stat_sec);
    if (s_fn_n && (mode & SPU_JOBREC_REPLAY)) s_fn_mode = mode;
    if (s_fn_n && (mode & SPU_JOBREC_RECORD) && !s_ds_raw_any()) {
        s_fn_mode = mode; g_spu_jobrec_fn_armed = 1; mode = 0;
        fprintf(stderr, "[jobrec] function recording armed (%d function(s)); hooks on only while recording\n", s_fn_n);
    }
    if ((mode & SPU_JOBREC_RECORD) && !s_fn_n && jr_raw_trigger_arm(mode)) mode = 0;
    { const char* nc = getenv("DS_NATIVE_CHAIN");   /* the runner's shape learning: a cheap job-entry test per branch */
      if (nc && *nc == '1' && !(mode & SPU_JOBREC_REPLAY) && !getenv("DS_NC_NOLEARN")) g_spu_jobrec_learn = 1;
      const char* cs = getenv("DS_JOB_CENSUS");
      s_cs_on = (cs && *cs == '1') || (nc && *nc == '1' && !(cs && *cs == '0'));
      if (s_cs_on && !(mode & SPU_JOBREC_REPLAY)) g_spu_jobrec_learn = 1;
      const char* ns = getenv("DS_NATIVE_SHADOW");   /* the native jobs' check runs at the job entries too */
      if (ns && *ns == '1' && !(mode & SPU_JOBREC_REPLAY)) g_spu_jobrec_learn = 1;
      const char* tcs = getenv("DS_TASK_CENSUS");    /* the task-service census rides the same hooks */
      if (tcs && *tcs == '1' && !(mode & SPU_JOBREC_REPLAY)) g_spu_jobrec_learn = 1;
      const char* nl = getenv("DS_NATIVE_JOBS");     /* ... and the native jobs themselves */
      if (nl && *nl == '1' && !(mode & SPU_JOBREC_REPLAY)) g_spu_jobrec_learn = 1; }
    g_spu_jobrec_mode = mode;
    gst_init();
    ibseg_init();
}

/* ------------------------------------------------------------------------- */
/* Per-thread state                                                          */
/* ------------------------------------------------------------------------- */
typedef struct jr_file {
    uint8_t*      buf;
    size_t        size;
    const jr_hdr* h;
    const jr_state *st0, *st1;
    const u128   *gpr0, *gpr1;
    const uint8_t* ls0;
    const jr_ev*  ev;
    const uint8_t* data;
    const uint8_t* end_lines;   /* n_end_lines x {u32 lsa; u8[16]} */
    uint32_t*     sidx[2];      /* per stream: indices into ev */
    uint32_t      ns[2];
    char          name[260];
} jr_file;

typedef struct jr_tls {
    int          active;      /* a job of `ctx` is being recorded / replayed / timed */
    unsigned     skip;        /* JR_SKIP_*: the recorder's own call of a hooked operation, consumed by its hook */
    uint32_t     depth0;      /* ctx->host_depth at the job call */
    int          recording, replaying;
    spu_context* ctx;
    /* recording */
    jr_ev*   ev;   uint32_t n_ev, cap_ev;
    uint8_t* data; uint32_t n_data, cap_data;
    uint8_t* ls0;
    u128     gpr0[128];
    jr_state st0, st1;
    int      overflow;
    uint32_t n_irq, n_irq_lr, n_get, n_put, n_atom, n_stop;
    uint64_t get_bytes, put_bytes;
    /* replay */
    const jr_file* f;
    uint32_t cur[2];
    int      failed;
    int      done;        /* the job call came back */
    int      guest_locked, native_ran;   /* a guest-memory native (spu_native_replay_begin) took part */
    uint32_t nat_atom;        /* global event index where the native's atomics are looked up from */
    uint64_t prime_ticks;     /* host time spent priming / checking for natives: not the native's own time */
    char     why[1024];
    /* (Dead Souls) PS3_JOBREC_FN segments: the open one's end function and image, its start, when */
    uint32_t seg_end, seg_start; int seg_img; uint64_t seg_ms, seg_q0;
    uint32_t seg_ends[4];                         /* every function whose entry closes it (seg_end = the first) */
    uint32_t seg_last[8]; uint32_t seg_nlast;
    int      seg_entry_skip;                      /* (Dead Souls) replay: the first indirect branch is its own dispatch */
    uint32_t seg_link_end;                        /* (Dead Souls) "-@<link>" segments: the dispatcher's link */
    uint32_t seg_rets[16], seg_nrets, seg_ret_i;  /* (Dead Souls) replay: the return chain at the start (r0, then the
                                                   * links saved in the callers' frames), reached by native returns live */     /* the last function entries inside the open segment */
} jr_tls;

static SPU_THREAD_LOCAL jr_tls* t_jr;

static void jr_seg_close(jr_tls* t);
static jr_tls* jr_tls_get(void)
{
    if (!t_jr) {
        t_jr = (jr_tls*)calloc(1, sizeof(jr_tls));
        t_jr->ls0 = (uint8_t*)malloc(SPU_LS_SIZE);
    }
    return t_jr;
}

static inline jr_tls* jr_on(spu_context* ctx)
{
    jr_tls* t = t_jr;
    return (t && t->active && t->ctx == ctx && (t->recording || t->replaying)) ? t : NULL;
}

/* The operations themselves, with this thread's hooks bypassed: the hooked
 * functions are the only copies, so the hooks cost one load + branch when off. */
extern u128 spu_rdch(spu_context* ctx, uint32_t channel);
extern uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel);
extern void spu_wrch(spu_context* ctx, uint32_t channel, u128 value);
extern void spu_stop(spu_context* ctx);
uint32_t spu_rdch_raw(spu_context* ctx, uint32_t ch)
{
    t_jr->skip |= JR_SKIP_RDCH; const u128 v = spu_rdch(ctx, ch);
    return v._u32[0];
}
uint32_t spu_rchcnt_raw(spu_context* ctx, uint32_t ch)
{
    t_jr->skip |= JR_SKIP_RCHCNT; const uint32_t v = spu_rchcnt(ctx, ch);
    return v;
}
void spu_wrch_raw(spu_context* ctx, uint32_t ch, uint32_t v)
{
    u128 x; memset(&x, 0, sizeof x); x._u32[0] = v;
    t_jr->skip |= JR_SKIP_WRCH; spu_wrch(ctx, ch, x);
}
void spu_stop_raw(spu_context* ctx)
{
    t_jr->skip |= JR_SKIP_STOP; spu_stop(ctx);
}

/* ------------------------------------------------------------------------- */
/* Context state capture / restore                                           */
/* ------------------------------------------------------------------------- */
static void jr_capture(spu_context* c, jr_state* s)
{
    memset(s, 0, sizeof *s);
    s->pc = c->pc; s->status = c->status; s->stop_code = c->stop_code;
    s->spu_id = c->spu_id; s->spu_group_id = c->spu_group_id;
    s->image_id = c->image_id; s->resident_ovl = c->resident_ovl; s->resident_task = c->resident_task;
    s->module_img_a00 = c->module_img_a00; s->policy_mode = c->policy_mode;
    s->park_on_empty_inmbox = c->park_on_empty_inmbox;
    s->decrementer = c->decrementer; s->srr0 = c->srr0;
    s->event_status = spu_ev_get(c); s->event_mask = c->event_mask;
    s->int_enable = c->int_enable; s->irq_saved = (uint32_t)c->irq_saved; s->irq_resume_pc = c->irq_resume_pc;
    s->mfc_lsa = c->mfc_lsa; s->mfc_eah = c->mfc_eah; s->mfc_eal = c->mfc_eal; s->mfc_size = c->mfc_size;
    s->mfc_tag = c->mfc_tag; s->mfc_tag_mask = c->mfc_tag_mask; s->mfc_tag_status = c->mfc_tag_status;
    s->atomic_stat = c->atomic_stat;
    s->code_base = c->code_base; s->host_depth = c->host_depth; s->sn_defer = c->sn_defer;
    s->drain_ret_pc = c->drain_ret_pc; s->irq_frame_set = c->irq_frame != NULL;
    s->ls_is_store = c->ls == c->ls_store;
    s->steps = c->steps; s->resv_word = SPU_RESV_LOAD(c);
    memcpy(s->resv_line, c->resv_line, 128);
    for (int i = 0; i < SPU_RESIDENT_CODE_SLOTS; i++) {
        s->resident_code[i].lsa = c->resident_code[i].lsa;
        s->resident_code[i].size = c->resident_code[i].size;
        s->resident_code[i].source_ea = c->resident_code[i].source_ea;
        s->resident_code[i].image_id = c->resident_code[i].image_id;
        s->resident_code[i].reloc = c->resident_code[i].reloc;
    }
    s->list_stall_mask = c->list_stall_mask; s->list_stall_stat = c->list_stall_stat;
    memcpy(s->list_stall_elem_lsa, c->list_stall_elem_lsa, sizeof s->list_stall_elem_lsa);
    memcpy(s->list_stall_remaining, c->list_stall_remaining, sizeof s->list_stall_remaining);
    memcpy(s->list_stall_dest_lsa, c->list_stall_dest_lsa, sizeof s->list_stall_dest_lsa);
    memcpy(s->list_stall_cmd, c->list_stall_cmd, sizeof s->list_stall_cmd);
    memcpy(s->list_stall_ea_base, c->list_stall_ea_base, sizeof s->list_stall_ea_base);
    memcpy(s->rcv_evt, c->rcv_evt, sizeof s->rcv_evt);
    s->rcv_evt_n = c->rcv_evt_n; s->rcv_evt_i = c->rcv_evt_i;
    s->out_mbox_count = spu_channel_count(&c->ch_out_mbox);
    s->out_intr_mbox_count = spu_channel_count(&c->ch_out_intr_mbox);
    s->mfc_bytes = (uint32_t)sizeof(mfc_engine);
    memcpy(s->mfc, spu_jobrec_mfc_engine(c), sizeof(mfc_engine));
}

static void jr_restore(spu_context* c, const jr_state* s)
{
    c->pc = s->pc; c->status = s->status; c->stop_code = s->stop_code;
    c->spu_id = s->spu_id; c->spu_group_id = s->spu_group_id;
    c->image_id = s->image_id; c->resident_ovl = s->resident_ovl; c->resident_task = s->resident_task;
    c->module_img_a00 = s->module_img_a00; c->policy_mode = s->policy_mode;
    c->park_on_empty_inmbox = s->park_on_empty_inmbox;
    c->decrementer = s->decrementer; c->srr0 = s->srr0;
    c->event_status = s->event_status; c->event_mask = s->event_mask;
    c->int_enable = s->int_enable; c->irq_saved = (int)s->irq_saved; c->irq_resume_pc = s->irq_resume_pc;
    c->mfc_lsa = s->mfc_lsa; c->mfc_eah = s->mfc_eah; c->mfc_eal = s->mfc_eal; c->mfc_size = s->mfc_size;
    c->mfc_tag = s->mfc_tag; c->mfc_tag_mask = s->mfc_tag_mask; c->mfc_tag_status = s->mfc_tag_status;
    c->atomic_stat = s->atomic_stat;
    c->code_base = s->code_base; c->host_depth = s->host_depth; c->sn_defer = s->sn_defer;
    c->drain_ret_pc = s->drain_ret_pc; c->irq_frame = NULL;
    c->steps = s->steps; c->resv_word = s->resv_word;
    memcpy(c->resv_line, s->resv_line, 128);
    for (int i = 0; i < SPU_RESIDENT_CODE_SLOTS; i++) {
        c->resident_code[i].lsa = s->resident_code[i].lsa;
        c->resident_code[i].size = s->resident_code[i].size;
        c->resident_code[i].source_ea = s->resident_code[i].source_ea;
        c->resident_code[i].image_id = s->resident_code[i].image_id;
        c->resident_code[i].reloc = s->resident_code[i].reloc;
    }
    c->list_stall_mask = s->list_stall_mask; c->list_stall_stat = s->list_stall_stat;
    memcpy(c->list_stall_elem_lsa, s->list_stall_elem_lsa, sizeof s->list_stall_elem_lsa);
    memcpy(c->list_stall_remaining, s->list_stall_remaining, sizeof s->list_stall_remaining);
    memcpy(c->list_stall_dest_lsa, s->list_stall_dest_lsa, sizeof s->list_stall_dest_lsa);
    memcpy(c->list_stall_cmd, s->list_stall_cmd, sizeof s->list_stall_cmd);
    memcpy(c->list_stall_ea_base, s->list_stall_ea_base, sizeof s->list_stall_ea_base);
    memcpy(c->rcv_evt, s->rcv_evt, sizeof s->rcv_evt);
    c->rcv_evt_n = s->rcv_evt_n; c->rcv_evt_i = s->rcv_evt_i;
    memcpy(spu_jobrec_mfc_engine(c), s->mfc, sizeof(mfc_engine));
}

/* ------------------------------------------------------------------------- */
/* Recording                                                                 */
/* ------------------------------------------------------------------------- */
#define JR_MAX_DATA (64u << 20)   /* a job that moves more than this is not recorded */

static jr_ev* jr_push(jr_tls* t, int type, uint32_t ch, const void* p, uint32_t len)
{
    if (t->overflow) return NULL;
    if (t->n_ev == t->cap_ev) {
        uint32_t nc = t->cap_ev ? t->cap_ev * 2 : 4096;
        jr_ev* ne = (jr_ev*)realloc(t->ev, (size_t)nc * sizeof(jr_ev));
        if (!ne) { t->overflow = 1; return NULL; }
        t->ev = ne; t->cap_ev = nc;
    }
    if (len) {
        if (t->n_data + len > JR_MAX_DATA) { t->overflow = 1; return NULL; }
        if (t->n_data + len > t->cap_data) {
            uint32_t nc = t->cap_data ? t->cap_data : (1u << 20);
            while (nc < t->n_data + len) nc *= 2;
            uint8_t* nd = (uint8_t*)realloc(t->data, nc);
            if (!nd) { t->overflow = 1; return NULL; }
            t->data = nd; t->cap_data = nc;
        }
        memcpy(t->data + t->n_data, p, len);
    }
    jr_ev* e = &t->ev[t->n_ev++];
    memset(e, 0, sizeof *e);
    e->type = (uint8_t)type;
    e->stream = (uint8_t)(t->ctx->irq_saved ? 1 : 0);
    e->ch = (uint16_t)ch;
    e->len = len; e->off = len ? t->n_data : 0;
    t->n_data += len;
    return e;
}

static void jr_rec_begin(jr_tls* t, spu_context* ctx)
{
    t->n_ev = 0; t->n_data = 0; t->overflow = 0;
    t->n_irq = t->n_irq_lr = t->n_get = t->n_put = t->n_atom = t->n_stop = 0;
    t->get_bytes = t->put_bytes = 0;
    jr_capture(ctx, &t->st0);
    memcpy(t->gpr0, ctx->gpr, sizeof t->gpr0);
    memcpy(t->ls0, ctx->ls, SPU_LS_SIZE);
}

static int jr_write_all(FILE* f, const void* p, size_t n) { return fwrite(p, 1, n, f) == n; }

static void jr_rec_end(jr_tls* t, spu_context* ctx, int ovl, uint32_t entry, uint64_t dur_ns, uint64_t t_ms)
{
    if (t->overflow) { __atomic_add_fetch(&s_overflow, 1, __ATOMIC_RELAXED); return; }
    jr_capture(ctx, &t->st1);
    /* end local store: the 16-byte lines that differ from the start */
    uint32_t n_lines = 0;
    for (uint32_t a = 0; a < SPU_LS_SIZE; a += 16)
        if (memcmp(ctx->ls + a, t->ls0 + a, 16)) n_lines++;
    const long seq = __atomic_fetch_add(&s_recorded[ovl], 1, __ATOMIC_RELAXED);
    char path[1200];
    snprintf(path, sizeof path, "%s" JR_SEP_S "ovl%03d_%05X_%04ld_spu%X.jrec", s_dir, ovl, entry, seq, ctx->spu_id);
    FILE* f = fopen(path, "wb");
    if (!f) { static int _n; if (_n++ < 4) fprintf(stderr, "[jobrec] cannot write %s\n", path); return; }
    setvbuf(f, NULL, _IOFBF, 1 << 20);
    jr_hdr h; memset(&h, 0, sizeof h);
    memcpy(h.magic, JR_MAGIC, 8);
    h.version = JR_VERSION; h.hdr_size = sizeof h; h.state_size = sizeof(jr_state); h.ev_size = sizeof(jr_ev);
    h.ovl = ovl; h.entry_pc = entry; h.ret_pc = t_jr_ret ? t_jr_ret : s_ret_pc; h.seq = (uint32_t)seq; h.spu_id = ctx->spu_id;
    h.n_ev = t->n_ev; h.data_len = t->n_data; h.n_end_lines = n_lines;
    h.t_ms = t_ms; h.dur_ns = dur_ns;
    h.n_irq = t->n_irq; h.n_irq_lr = t->n_irq_lr; h.n_get = t->n_get; h.n_put = t->n_put;
    h.n_atom = t->n_atom; h.n_stop = t->n_stop; h.get_bytes = t->get_bytes; h.put_bytes = t->put_bytes;
    int ok = jr_write_all(f, &h, sizeof h) && jr_write_all(f, &t->st0, sizeof t->st0) &&
             jr_write_all(f, t->gpr0, sizeof t->gpr0) && jr_write_all(f, t->ls0, SPU_LS_SIZE) &&
             jr_write_all(f, t->ev, (size_t)t->n_ev * sizeof(jr_ev)) &&
             (!t->n_data || jr_write_all(f, t->data, t->n_data)) &&
             jr_write_all(f, &t->st1, sizeof t->st1) && jr_write_all(f, ctx->gpr, sizeof t->gpr0);
    for (uint32_t a = 0; ok && a < SPU_LS_SIZE; a += 16)
        if (memcmp(ctx->ls + a, t->ls0 + a, 16))
            ok = jr_write_all(f, &a, 4) && jr_write_all(f, ctx->ls + a, 16);
    ok = ok && jr_write_all(f, "JEND", 4);
    if (fclose(f) != 0) ok = 0;
    if (!ok) { remove(path); fprintf(stderr, "[jobrec] write failed: %s\n", path); }
}

/* ------------------------------------------------------------------------- */
/* Statistics                                                                */
/* ------------------------------------------------------------------------- */
static void jr_stat_print(uint64_t now_ms)
{
    char path[1200];
    FILE* f = NULL;
    if (s_dir[0]) { snprintf(path, sizeof path, "%s" JR_SEP_S "jobstat.tsv", s_dir); f = fopen(path, "w"); }
    long long tot_ns = 0;
    for (int i = 0; i < JR_MAX_OVL; i++) tot_ns += s_ns[i];
    fprintf(stderr, "[jobstat] t=%.1fs job calls since start (ovl calls host_ms share%% avg_us max_us rec):",
            now_ms / 1000.0);
    if (f) fprintf(f, "t_s\t%.1f\nrec_ms\t%.1f\naborted\t%ld\noverflow\t%ld\n"
                      "ovl\tcalls\thost_ms\tshare_pct\tavg_us\tmax_us\trecorded\n",
                   now_ms / 1000.0, s_rec_ns / 1e6, s_aborted, s_overflow);
    for (int i = 0; i < JR_MAX_OVL; i++) {
        if (!s_calls[i]) continue;
        const double ms = s_ns[i] / 1e6, sh = tot_ns ? 100.0 * s_ns[i] / tot_ns : 0;
        const double avg = s_ns[i] / 1e3 / s_calls[i], mx = s_max_ns[i] / 1e3;
        fprintf(stderr, " | %d %lld %.0f %.1f%% %.1f %.0f %ld", i, s_calls[i], ms, sh, avg, mx, s_recorded[i]);
        if (f) fprintf(f, "%d\t%lld\t%.3f\t%.2f\t%.2f\t%.1f\t%ld\n", i, s_calls[i], ms, sh, avg, mx, s_recorded[i]);
    }
    fprintf(stderr, "\n");
    if (f) fclose(f);
}

/* ------------------------------------------------------------------------- */
/* The job call                                                              */
/* ------------------------------------------------------------------------- */
static void jr_call_job(spu_context* ctx, uint32_t ret)
{
    spu_indirect_branch(ctx);     /* the job's entry (this hook passes: t->active) */
    spu_drain_call(ctx, ret);     /* ... and on until it returns to the job manager */
}

static int s_ds_raw_wanted = -1;   /* (Dead Souls) any of the raw job images 161..166 recorded? */
int spu_jobrec_fn_call(spu_context* ctx, int img, uint32_t addr);   /* (Dead Souls) below: the indirect-branch segments call it */

/* (Dead Souls 2026-12-01, the native job-chain runner, step 1) DS_JOBENV_CHECK=1 (with PS3_JOBSTAT=1 PS3_JOBREC_DS=1):
 * at every raw job start, check the rules a native runner would use to BUILD the job's local store from its
 * descriptor alone against the local store the emulated SPURS job chain prepared:
 *   r3 = 0x4940 (the job context), r4 = the descriptor copy, r5 = -1, r6 = r4 + 0x28;
 *   ctx +0x2C = the descriptor's EA and the copy equals guest memory there (0x80 B);
 *   ctx +0x00 = the io buffer: the DMA-list inputs (descriptor +0x30: {size, ea} pairs) packed in order, each
 *              rounded up to 16 B (also tried: no rounding); ctx +0x18 = n_inputs << 16 | has_cache;
 *   ctx +0x04 = the cache buffer: the cache entry (descriptor +0x40/+0x44 when +0x24 == 8) equal to guest memory;
 *   ctx +0x20 = the stack base, r1 = base + 0x1FD0.
 * Counts every 5 s; the first mismatches of each kind in full. */
static uint32_t jr_lsw(const spu_context* c, uint32_t a) { uint32_t v; memcpy(&v, c->ls + (a & SPU_LS_MASK), 4); return __builtin_bswap32(v); }
static void jr_ds_jobenv_check(spu_context* ctx, int img, uint32_t pc)
{
    enum { K_JOBS, K_REGS, K_DESC, K_IN16, K_INPACK, K_INBAD, K_CACHE, K_CACHEBAD, K_CTX18, K_STACK, K_BINOK, K_N };
    static const char* nm[K_N] = { "jobs", "regs bad", "desc ok", "inputs ok (16-aligned)", "inputs ok (packed)", "inputs bad",
                                   "cache ok", "cache bad", "ctx+18 bad", "stack bad", "binary pristine" };
    static _Atomic unsigned long cnt[K_N]; static _Atomic int bad_logged[K_N]; static unsigned long long t0;
    cnt[K_JOBS]++;
    const uint32_t r1 = ctx->gpr[1]._u32[0], r3 = ctx->gpr[3]._u32[0] & SPU_LS_MASK, r4 = ctx->gpr[4]._u32[0] & SPU_LS_MASK;
    const uint32_t r5 = ctx->gpr[5]._u32[0], r6 = ctx->gpr[6]._u32[0] & SPU_LS_MASK;
    #define JE_BAD(k, ...) do { cnt[k]++; if (bad_logged[k] < 5) { bad_logged[k]++; fprintf(stderr, "[jobenv] img %d %s: ", img, nm[k]); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
    if (r3 != 0x4940u || r5 != 0xFFFFFFFFu || r6 != r4 + 0x28u) JE_BAD(K_REGS, "r3 %05X r4 %05X r5 %08X r6 %05X", r3, r4, r5, r6);
    const uint32_t c = r3;
    const uint32_t dea = jr_lsw(ctx, c + 0x2C);
    if (dea >= 0x10000u && !memcmp(ctx->ls + r4, vm_base + dea, 0x80)) cnt[K_DESC]++;
    else JE_BAD(K_DESC, "descriptor copy at %05X != guest %08X", r4, dea);
    const uint32_t nl = (jr_lsw(ctx, r4 + 8) & 0xFFFFu) / 8u, io = jr_lsw(ctx, c) & SPU_LS_MASK;
    int ok16 = 1, okp = 1; uint32_t o16 = 0, op = 0;
    for (uint32_t k = 0; k < nl && k < 8; k++) {
        const uint32_t sz = jr_lsw(ctx, r4 + 0x30 + 8 * k), ea = jr_lsw(ctx, r4 + 0x34 + 8 * k);
        if (!sz || ea < 0x10000u) continue;
        if (io + o16 + sz > SPU_LS_SIZE || memcmp(ctx->ls + io + o16, vm_base + ea, sz)) ok16 = 0;
        if (io + op + sz > SPU_LS_SIZE || memcmp(ctx->ls + io + op, vm_base + ea, sz)) okp = 0;
        o16 += (sz + 15u) & ~15u; op += sz;
    }
    if (ok16) cnt[K_IN16]++;
    if (okp) cnt[K_INPACK]++;
    if (!ok16 && !okp) JE_BAD(K_INBAD, "io %05X n %u first {%X@%08X}", io, nl, jr_lsw(ctx, r4 + 0x30), jr_lsw(ctx, r4 + 0x34));
    const int has_cache = jr_lsw(ctx, r4 + 0x24) == 8u;
    if (has_cache) {
        const uint32_t csz = jr_lsw(ctx, r4 + 0x40), cea = jr_lsw(ctx, r4 + 0x44), cb = jr_lsw(ctx, c + 4) & SPU_LS_MASK;
        if (cb + csz <= SPU_LS_SIZE && cea >= 0x10000u && !memcmp(ctx->ls + cb, vm_base + cea, csz)) cnt[K_CACHE]++;
        else JE_BAD(K_CACHEBAD, "cache buf %05X size %X ea %08X", cb, csz, cea);
    }
    if (jr_lsw(ctx, c + 0x18) != ((nl << 16) | (uint32_t)has_cache)) JE_BAD(K_CTX18, "ctx+18 %08X n %u cache %d", jr_lsw(ctx, c + 0x18), nl, has_cache);
    if (r1 != (jr_lsw(ctx, c + 0x20) + 0x1FD0u)) JE_BAD(K_STACK, "r1 %05X base %05X", r1, jr_lsw(ctx, c + 0x20));
    { const uint32_t bea = jr_lsw(ctx, r4 + 4), bsz = (jr_lsw(ctx, r4 + 8) >> 16) * 16u;
      if (bsz && pc + bsz <= SPU_LS_SIZE && !memcmp(ctx->ls + pc, vm_base + bea, bsz)) cnt[K_BINOK]++; }
    const unsigned long long now = jr_ms_now();
    if (!t0) t0 = now;
    if (now - t0 >= 5000) { t0 = now;
        fprintf(stderr, "[jobenv] 5 s:"); for (int k = 0; k < K_N; k++) fprintf(stderr, " %s %lu%s", nm[k], (unsigned long)cnt[k], k + 1 < K_N ? "," : "\n");
        for (int k = 0; k < K_N; k++) cnt[k] = 0; }
    #undef JE_BAD
}


/* ------------------------------------------------------------------------- */
/* (Dead Souls 2026-12-01) native job-chain runner, step 3: SHADOW mode (DS_SHADOW=1, with PS3_JOBSTAT=1
 * PS3_JOBREC_DS=1). At each raw job start the emulated SPURS is about to run, the same job first runs in a
 * private context built from the descriptor alone (the step-1 rules): pristine binary at 0x4C00 (by DMA, so the
 * overlay bookkeeping registers it), the job context at 0x4940 (the real one's words, with this layout's
 * pointers), the descriptor at 0x3F700, the inputs packed in the io buffer, the cache entry, a stack at 0x30000.
 * Its PUTs go to a scratch list (GETs read guest memory, atomics are faked); after the real job, every scratch PUT
 * is compared with what the real job left in guest memory. "[shadow]" counts every 5 s, first mismatches in full. */
#define SH_IO   0xE400u
#define SH_STK  0x30000u
#define SH_DESC 0x3F700u
static _Thread_local int t_sh_on;
static int s_sh_img;   /* the shadowed job's image (161..166) */
static _Thread_local spu_context* t_sh_ctx;
enum { SH_MAXPUT = 64, SH_BUF = 0x30000 };
static uint32_t t_sh_n, t_sh_used, t_sh_atom, t_sh_over;   /* filled by the shadow worker, read by the game thread */
static uint32_t t_sh_ea[SH_MAXPUT], t_sh_sz[SH_MAXPUT], t_sh_off[SH_MAXPUT];
static uint8_t* t_sh_buf;
static spu_context* s_sh_ctx;   /* the one shadow context (one shadow job at a time, s_sh_mu) */
static uint32_t s_sh_ret;
static pthread_mutex_t s_sh_mu = PTHREAD_MUTEX_INITIALIZER, s_sh_wmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_sh_cv = PTHREAD_COND_INITIALIZER;
static int s_sh_go, s_sh_done;
static _Atomic unsigned long s_sh_jobs, s_sh_ok, s_sh_bad, s_sh_noput, s_sh_atom, s_sh_over, s_sh_skip, s_sh_puts;
static _Atomic int s_sh_logged;
static int jr_sh_dma(spu_context* ctx, uint32_t lsa, uint64_t ea, uint32_t size, uint32_t cmd, int* rc)
{
    if (!mfc_is_put(cmd)) return 0;                       /* GETs: the normal path, from guest memory */
    const uint32_t l = lsa & SPU_LS_MASK, n = size > SPU_LS_SIZE - l ? SPU_LS_SIZE - l : size;
    if (t_sh_n >= SH_MAXPUT || t_sh_used + n > SH_BUF) { t_sh_over++; *rc = 0; return 1; }
    t_sh_ea[t_sh_n] = (uint32_t)ea; t_sh_sz[t_sh_n] = n; t_sh_off[t_sh_n] = t_sh_used;
    memcpy(t_sh_buf + t_sh_used, ctx->ls + l, n);
    t_sh_used += (n + 15u) & ~15u; t_sh_n++;
    *rc = 0;
    return 1;
}
static _Thread_local int t_jr_memcpy;   /* the runner preparing a native job: plain copies (no SPU DMA bookkeeping) */
static void jr_sh_get(spu_context* c, uint32_t lsa, uint32_t ea, uint32_t size)
{
    if (t_jr_memcpy) { memcpy(c->ls + (lsa & SPU_LS_MASK), vm_base + ea, (size + 15u) & ~15u); return; }
    for (uint32_t o = 0; o < size; o += 0x4000u) {
        const uint32_t n = size - o > 0x4000u ? 0x4000u : size - o;
        mfc_do_transfer_raw(c, lsa + o, ea + o, (n + 15u) & ~15u, 0x40);
    }
}
static void jr_sh_entry(spu_context* ctx)
{
    ctx->host_depth = 0;
    jr_call_job(ctx, s_sh_ret);
}
static void* jr_sh_worker(void* arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&s_sh_wmu);
        while (!s_sh_go) pthread_cond_wait(&s_sh_cv, &s_sh_wmu);
        s_sh_go = 0;
        pthread_mutex_unlock(&s_sh_wmu);
        t_sh_on = 1; t_sh_ctx = s_sh_ctx;
        spu_run_with_halt(jr_sh_entry, s_sh_ctx);
        t_sh_on = 0;
        pthread_mutex_lock(&s_sh_wmu); s_sh_done = 1; pthread_cond_broadcast(&s_sh_cv); pthread_mutex_unlock(&s_sh_wmu);
    }
    return NULL;
}
static int jr_sh_worker_start(uint32_t spu_id)
{
    static int started = 0; static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    if (__atomic_load_n(&started, __ATOMIC_ACQUIRE)) return started > 0;
    pthread_mutex_lock(&m);
    if (!started) {
        s_sh_ctx = (spu_context*)_aligned_malloc(sizeof(spu_context), 64);
        spu_context_init(s_sh_ctx, spu_id);
        t_sh_buf = (uint8_t*)malloc(SH_BUF);
        pthread_t th;
        const int ok = s_sh_ctx && t_sh_buf && pthread_create(&th, NULL, jr_sh_worker, NULL) == 0;
        if (ok) pthread_detach(th);
        fprintf(stderr, "[shadow] worker %s\n", ok ? "started" : "FAILED");
        __atomic_store_n(&started, ok ? 1 : -1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&m);
    return started > 0;
}

/* ---- a job's local store from its descriptor alone (shared by the shadow executor and the native runner, so
 * what the shadow verifies is what the runner runs). CellSpursJob header: +0x04 binary EA, +0x08 binary size
 * (16-byte units) | DMA-list bytes, +0x10 use-in/out-buffer, +0x14 in/inout size, +0x18 out size, +0x1C stack |
 * scratch (16-byte units), +0x24 cache-list bytes; the input list at +0x30, the cache list right after it.
 * Context at 0x4940: +0x00 io buffer (inputs packed, 16-aligned), +0x04.. one word per cache buffer, +0x18
 * inputs << 16 | caches, +0x1C scratch (only when the job asks for one), +0x20 stack base, +0x2C descriptor EA,
 * +0x34 0x80. Registers: r1 stack, r3 0x4940, r4 descriptor, r5 -1, r6 descriptor + 0x28, r7 0x13001300.
 * The menu's shapes (one cache, no scratch, default stack) are the verified part; the rest of the rule is the
 * kernel's (libsre_body_2A180 0x2104..0x2330) as read, verified per shape by the shadow before the runner uses it.
 * Returns 0 for a descriptor it cannot lay out. */
#define SH_SCR 0x32000u
static inline uint32_t env_be(uint32_t ea) { uint32_t v; memcpy(&v, vm_base + ea, 4); return __builtin_bswap32(v); }
static int nc_env(spu_context* c, uint32_t dea, uint32_t* bea_out, uint32_t* bsz_out)
{
    const uint32_t bea = env_be(dea + 4), w2 = env_be(dea + 8), bsz = (w2 >> 16) * 16u, dl = w2 & 0xFFFFu, nl = dl / 8u;
    const uint32_t cl = env_be(dea + 0x24), nc = cl / 8u, stk = env_be(dea + 0x1C);
    const uint32_t stack_sz = (stk >> 16) ? (stk >> 16) * 16u : 0x2000u, scr_sz = (stk & 0xFFFFu) * 16u;
    uint32_t dsz = (0x30u + dl + cl + 15u) & ~15u; if (dsz < 0x80u) dsz = 0x80u;
    if (!bsz || 0x4C00u + bsz > 0x3F400u || (dl & 7u) || (cl & 7u) || nc > 5 || SH_DESC + dsz > 0x40000u) return 0;
    uint32_t io_sz = 0;
    for (uint32_t k = 0; k < nl; k++) { const uint32_t sz = env_be(dea + 0x30 + 8 * k); if (sz > 0x20000u) return 0; io_sz += (sz + 15u) & ~15u; }
    const uint32_t io_cap = env_be(dea + 0x14) > io_sz ? env_be(dea + 0x14) : io_sz, out = env_be(dea + 0x18);
    uint32_t csum = 0;
    for (uint32_t j = 0; j < nc; j++) csum += (env_be(dea + 0x30 + dl + 8 * j) + 0x7Fu) & ~0x7Fu;
    /* the layout: the menu-verified fixed one (io 0xE400, caches after, scratch 0x32000, stack 0x30000, 8 KB)
     * when the job fits it; else packed after the binary up to 0x3F400 (io, caches, scratch, stack) */
    uint32_t io, cache, scr, stack; int kernel_layout = 0;
    if (0x4C00u + bsz <= SH_IO && stack_sz == 0x2000u && !scr_sz &&   /* scratch or another stack size: the kernel layout */
        ((SH_IO + io_cap + out + 0x7Fu) & ~0x7Fu) + csum <= SH_STK) {
        io = SH_IO; cache = (SH_IO + io_cap + out + 0x7Fu) & ~0x7Fu; scr = SH_SCR; stack = SH_STK;
        if (stack_sz < 0x2000u) stack = SH_STK + 0x2000u - stack_sz;   /* r1 stays at base + size - 0x30 */
    } else {
        /* the kernel's layout (read from the heavy map's jobs, 2026-12-01): 1 KB blocks after the binary -- the io
         * buffer, each cache buffer, then ONE region with the scratch at its base and the stack above it:
         * ctx+0x20 = the region's base, ctx+0x1C = 0, r1 = base + scratch + stack - 0x30 */
        #define K1(x) (((x) + 0x3FFu) & ~0x3FFu)
        io = K1(0x4C00u + bsz);
        cache = io + K1(io_cap + out);
        uint32_t cs = 0; for (uint32_t j = 0; j < nc; j++) cs += K1(env_be(dea + 0x30 + dl + 8 * j));
        stack = cache + cs; scr = 0;
        #undef K1
        if (stack + scr_sz + stack_sz > 0x3F400u) return 0;
        kernel_layout = 1;
    }
    #define NC_W(a, v) do { const uint32_t _v = __builtin_bswap32((uint32_t)(v)); memcpy(c->ls + (a), &_v, 4); } while (0)
    memset(c->ls + 0x4940u, 0, 0x40);
    NC_W(0x4940u + 0x00, io);
    for (uint32_t j = 0; j < nc; j++) {
        const uint32_t csz = env_be(dea + 0x30 + dl + 8 * j), cea = env_be(dea + 0x34 + dl + 8 * j);
        NC_W(0x4940u + 4 + 4 * j, cache);
        if (csz && cea >= 0x10000u) jr_sh_get(c, cache, cea, csz);
        cache = kernel_layout ? ((cache + csz + 0x3FFu) & ~0x3FFu) : ((cache + csz + 0x7Fu) & ~0x7Fu);
    }
    NC_W(0x4940u + 0x18, (nl << 16) | nc);
    if (scr_sz && !kernel_layout) NC_W(0x4940u + 0x1C, scr);
    NC_W(0x4940u + 0x20, stack); NC_W(0x4940u + 0x2C, dea); NC_W(0x4940u + 0x34, 0x80);
    #undef NC_W
    jr_sh_get(c, SH_DESC, dea, dsz);
    uint32_t o = 0;
    for (uint32_t k = 0; k < nl; k++) {
        const uint32_t sz = env_be(dea + 0x30 + 8 * k), ea = env_be(dea + 0x34 + 8 * k);
        if (sz && ea >= 0x10000u) jr_sh_get(c, io + o, ea, sz);
        o += (sz + 15u) & ~15u;
    }
    memset(c->gpr, 0, sizeof c->gpr);
    for (int k = 0; k < 4; k++) c->gpr[5]._u32[k] = 0xFFFFFFFFu;
    const uint32_t r1 = kernel_layout ? stack + scr_sz + stack_sz - 0x30u : stack + stack_sz - 0x30u;
    if (kernel_layout) {   /* the frame the kernel leaves at r1: back chain, stack size - 16, region size + 32, 32 */
        const uint32_t fr[4] = { __builtin_bswap32(r1 + 0x20u), __builtin_bswap32(stack_sz - 0x10u),
                                 __builtin_bswap32(scr_sz + stack_sz + 0x20u), __builtin_bswap32(0x20u) };
        memcpy(c->ls + r1, fr, 16);
    }
    c->gpr[1]._u32[0] = r1; c->gpr[3]._u32[0] = 0x4940u; c->gpr[4]._u32[0] = SH_DESC;
    c->gpr[6]._u32[0] = SH_DESC + 0x28u; c->gpr[7]._u32[0] = 0x13001300u;
    *bea_out = bea; *bsz_out = bsz;
    return 1;
}

/* the runner's shape bookkeeping (defined with the runner): the shadow learns the shapes it has not verified */
static int nc_learn_want(uint32_t dea);              /* -1: no; else the learning slot */
static void nc_learn_result(int slot, int ok);
static int nc_learn_first(int slot);                 /* 1: no result for this shape yet */
static int s_sh_dead;                                /* a shadow run never came back: no more shadows */
static int s_nc_state;
static uint32_t s_sh_ovl_ea[32]; static uint8_t s_sh_ovl[32][128]; static int s_sh_ovl_cap[32], s_sh_novl;   /* the shadow's own lock lines */
static int s_sh_learn = -1; static uint32_t s_sh_eoff;
static int jr_ds_shadow_run(spu_context* real, int img, uint32_t pc, uint32_t ret)
{
    static int on = -1; if (__builtin_expect(on < 0, 0)) {
        const char* nc = getenv("DS_NATIVE_CHAIN");
        on = getenv("DS_SHADOW") ? 1 : (nc && *nc == '1') ? 2 : 0; }
    if (!on || s_sh_dead) return 0;
    int learn = -1;
    if (on == 2) {   /* with the runner: only while the chain is emulated, only shapes not verified yet */
        if (s_nc_state == 1 || s_nc_state == 2) return 0;
        const uint32_t dea0 = jr_lsw(real, 0x4940u + 0x2C);
        if (dea0 < 0x10000u || (learn = nc_learn_want(dea0)) < 0) return 0;
    }
    s_sh_img = img;
    s_sh_jobs++;
    const uint32_t r4 = real->gpr[4]._u32[0] & SPU_LS_MASK;
    const uint32_t dea = jr_lsw(real, 0x4940u + 0x2C);
    const uint32_t bea = jr_lsw(real, r4 + 4), bsz = (jr_lsw(real, r4 + 8) >> 16) * 16u;
    const uint32_t nl = (jr_lsw(real, r4 + 8) & 0xFFFFu) / 8u, has_cache = jr_lsw(real, r4 + 0x24) == 8u;
    if (real->gpr[3]._u32[0] != 0x4940u || !bsz || 0x4C00u + bsz > 0x3F400u || dea < 0x10000u) { s_sh_skip++; return 0; }
    if (!jr_sh_worker_start(real->spu_id)) { s_sh_skip++; return 0; }
    pthread_mutex_lock(&s_sh_mu);   /* held until jr_ds_shadow_compare */
    spu_context* sh = s_sh_ctx;
    sh->image_id = real->image_id; sh->resident_ovl = real->resident_ovl; sh->resident_task = real->resident_task;
    sh->code_base = 0x4C00u; sh->host_depth = 0; sh->irq_saved = 0; sh->int_enable = 0;
    sh->event_mask = 0; sh->event_status = 0;
    t_sh_n = 0; t_sh_used = 0; t_sh_atom = 0; t_sh_over = 0; s_sh_novl = 0;
    /* the binary, pristine, every job (its runtime initialises itself each time) */
    jr_sh_get(sh, 0x4C00u, bea, bsz);
    for (uint32_t o = 0; o < bsz; o += 0x4000u)   /* the raw DMA skips the overlay bookkeeping: register the code */
        spu_overlay_note_get(sh, bea + o, sh->ls + 0x4C00u + o, bsz - o > 0x4000u ? 0x4000u : bsz - o);
    { uint32_t b2, s2;
      if (!nc_env(sh, dea, &b2, &s2)) { s_sh_skip++; pthread_mutex_unlock(&s_sh_mu); return 0; }
      for (int k = 0; k < 4; k++) sh->gpr[0]._u32[k] = real->gpr[0]._u32[k]; }
    /* the entry relative to where THIS job's binary sits in the real local store (its head matches there:
     * jr_ds_job_at's rule), not to code_base -- a dsjb loaded at 0xE400 while code_base is 0x4C00 */
    uint32_t eoff = 0xFFFFFFFFu;
    { static const uint32_t offs[] = { 0x0u, 0x2Cu, 0x3Cu };
      for (unsigned k = 0; k < 3 && eoff == 0xFFFFFFFFu; k++)
          if (pc >= offs[k] && pc - offs[k] + 16 <= SPU_LS_SIZE && !memcmp(real->ls + pc - offs[k], vm_base + bea, 16)) eoff = offs[k]; }
    if (eoff == 0xFFFFFFFFu) { s_sh_skip++; pthread_mutex_unlock(&s_sh_mu); return 0; }
    s_sh_learn = learn; s_sh_eoff = eoff;
    sh->pc = 0x4C00u + eoff;
    { static unsigned long eo[8][4]; static unsigned long ntot;   /* entry offsets per image: 0, 0x2C, 0x3C, other */
      const uint32_t off = eoff; const int ii = img - 161;
      if (ii >= 0 && ii < 8) eo[ii][off == 0 ? 0 : off == 0x2C ? 1 : off == 0x3C ? 2 : 3]++;
      if (!(++ntot % 20000)) for (int i = 0; i < 6; i++) if (eo[i][0] + eo[i][1] + eo[i][2] + eo[i][3])
          fprintf(stderr, "[shadow] entry offsets img %d: +0 %lu, +2C %lu, +3C %lu, other %lu\n", 161 + i, eo[i][0], eo[i][1], eo[i][2], eo[i][3]); }
    if (learn >= 0 && nc_learn_first(learn)) {   /* a new shape: the real job's environment next to ours */
        char b[1200]; int o = 0;
        o += snprintf(b + o, sizeof b - o, "[nchain-env] desc %08X pc real %05X (entry +%X)  r0 %05X/%05X r1 %05X/%05X r3 %05X r4 %05X/%05X r5 %08X r6 %05X/%05X r7 %08X\n",
                      jr_lsw(real, 0x4940u + 0x2C), pc, eoff, real->gpr[0]._u32[0], sh->gpr[0]._u32[0], real->gpr[1]._u32[0], sh->gpr[1]._u32[0],
                      real->gpr[3]._u32[0], real->gpr[4]._u32[0], sh->gpr[4]._u32[0], real->gpr[5]._u32[0], real->gpr[6]._u32[0], sh->gpr[6]._u32[0], real->gpr[7]._u32[0]);
        o += snprintf(b + o, sizeof b - o, "[nchain-env]   ctx real:"); for (int k = 0; k < 16; k++) o += snprintf(b + o, sizeof b - o, " %08X", jr_lsw(real, 0x4940u + 4 * k));
        o += snprintf(b + o, sizeof b - o, "\n[nchain-env]   ctx ours:"); for (int k = 0; k < 16; k++) o += snprintf(b + o, sizeof b - o, " %08X", jr_lsw(sh, 0x4940u + 4 * k));
        o += snprintf(b + o, sizeof b - o, "\n[nchain-env]   desc:"); for (int k = 0; k < 16; k++) o += snprintf(b + o, sizeof b - o, " %08X", jr_lsw(real, real->gpr[4]._u32[0] + 4 * k));
        o += snprintf(b + o, sizeof b - o, "\n[nchain-env]   r1 frame real:"); for (int k = 0; k < 8; k++) o += snprintf(b + o, sizeof b - o, " %08X", jr_lsw(real, real->gpr[1]._u32[0] + 4 * k));
        fprintf(stderr, "%s\n", b);
    }
    s_sh_ret = ret;
    pthread_mutex_lock(&s_sh_wmu); s_sh_done = 0; s_sh_go = 1; pthread_cond_broadcast(&s_sh_cv);
    {   /* a shadow that does not come back (a job waiting on a counter only real atomics would move): give up */
        struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_nsec += 200 * 1000000L; if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
        while (!s_sh_done) if (pthread_cond_timedwait(&s_sh_cv, &s_sh_wmu, &dl) != 0 && !s_sh_done) break;
    }
    if (!s_sh_done) {
        s_sh_dead = 1;
        pthread_mutex_unlock(&s_sh_wmu);
        if (learn >= 0) nc_learn_result(learn, 0);
        g_spu_jobrec_learn = 0;
        fprintf(stderr, "[shadow] a shadow run (desc %08X) did not finish in 200 ms: given up, no more shadow runs this session\n", dea);
        pthread_mutex_unlock(&s_sh_mu);
        return 0;
    }
    pthread_mutex_unlock(&s_sh_wmu);
    s_sh_atom += t_sh_atom; s_sh_over += t_sh_over;
    return 1;
}
static void jr_ds_shadow_compare(void)
{
    int bad = 0;
    if (!t_sh_n) { s_sh_noput++; bad = 1; }   /* every real job PUTs its descriptor back: no PUT = the shadow failed */
    for (uint32_t k = 0; k < t_sh_n; k++) {
        s_sh_puts++;
        if (memcmp(vm_base + t_sh_ea[k], t_sh_buf + t_sh_off[k], t_sh_sz[k])) {
            bad = 1;
            if (s_sh_logged < 12) { s_sh_logged++;
                uint32_t i = 0; while (i < t_sh_sz[k] && vm_base[t_sh_ea[k] + i] == t_sh_buf[t_sh_off[k] + i]) i++;
                fprintf(stderr, "[shadow] PUT %u/%u to %08X size %X differs at +%X (guest %02X shadow %02X)\n",
                        k + 1, t_sh_n, t_sh_ea[k], t_sh_sz[k], i, vm_base[t_sh_ea[k] + i], t_sh_buf[t_sh_off[k] + i]); }
        }
    }
    if (bad) s_sh_bad++; else s_sh_ok++;
    if (s_sh_learn >= 0) { nc_learn_result(s_sh_learn, !bad && s_sh_eoff == 0); s_sh_learn = -1; }
    static unsigned long long t0; const unsigned long long now = jr_ms_now();
    if (!t0) t0 = now;
    if (now - t0 >= 5000) { t0 = now;
        fprintf(stderr, "[shadow] 5 s: %lu jobs, %lu identical, %lu differ, %lu without PUT, %lu skipped, %lu PUTs, atomics %lu, overflow %lu\n",
                (unsigned long)s_sh_jobs, (unsigned long)s_sh_ok, (unsigned long)s_sh_bad, (unsigned long)s_sh_noput,
                (unsigned long)s_sh_skip, (unsigned long)s_sh_puts, (unsigned long)s_sh_atom, (unsigned long)s_sh_over);
        s_sh_jobs = s_sh_ok = s_sh_bad = s_sh_noput = s_sh_skip = s_sh_puts = s_sh_atom = s_sh_over = 0; }
    pthread_mutex_unlock(&s_sh_mu);
}


/* ========================================================================= */
/* (Dead Souls 2026-12-01) the NATIVE JOB-CHAIN RUNNER (DS_NATIVE_CHAIN=1 at launch).                        */
/* The title's SPURS job chain runs a fixed program each lap: GUARD(g), SYNC/FLUSH/NOP..., JOB x N, JTS. The  */
/* PPU starts a lap by cellSpursJobGuardNotify(g). With the runner on, the lifted libsre JobGuardNotify asks   */
/* ds_chain_guard_notify(g) first: for the chain it has taken over it returns 1 (the original body is skipped, */
/* so the emulated chain stays parked at its GUARD) and runs the lap here instead: SYNC = wait for the jobs   */
/* started so far, FLUSH = the workers reload their binaries, JOB = queue the descriptor, JTS = end of lap.    */
/* Workers (DS_NATIVE_CHAIN_THREADS, default 4) each own an spu_context with the identity (SPU group / id) of  */
/* a real SPURS SPU, build each job's local store from its descriptor alone (the rules the shadow verified:   */
/* binary at 0x4C00 kept resident until a FLUSH, context at 0x4940, descriptor at 0x3F700, inputs packed at    */
/* the io buffer, the cache entry, stack at 0x30000, r1/r3/r4/r5/r6/r7) and run it in their own halt-safe     */
/* loop. The jobs do their real PUTs, atomics and events.                                                     */
/* ========================================================================= */
extern int spu_coh_ctx_count(void);
extern spu_context* spu_coh_ctx_at(int i);
#define NC_RET 0x00100u
#define NC_MAXW 12
#define NC_QN 1024
static int s_nc_on = -1;
static void nc_learn_set(int v) { static int ok = -1; if (ok < 0) ok = !getenv("DS_NC_NOLEARN"); if (ok) g_spu_jobrec_learn = v; }   /* s_nc_state: 0 none yet, 1 running, 2 handing back, -1 emulated */
static uint32_t s_nc_guard, s_nc_prog_hi[96], s_nc_prog_lo[96]; static int s_nc_nprog;
static uint32_t s_nc_gid, s_nc_sid; static int s_nc_img;
static pthread_mutex_t s_nc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_nc_lap_cv = PTHREAD_COND_INITIALIZER, s_nc_q_cv = PTHREAD_COND_INITIALIZER, s_nc_idle_cv = PTHREAD_COND_INITIALIZER;
static unsigned long s_nc_laps_req, s_nc_laps_done;
static uint32_t s_nc_q[NC_QN]; static unsigned s_nc_qh, s_nc_qt, s_nc_inflight, s_nc_flush_gen;
int spu_njob_exec(spu_context* c, uint32_t bea);
int spu_njob_has(uint32_t bea);   /* spu_njobs.c */
static _Atomic unsigned long s_nc_native;
static _Atomic unsigned long s_nc_cpu_ns, s_nc_jobs, s_nc_bad, s_nc_bin_loads, s_nc_job_ns, s_nc_wait_ns;
typedef struct { spu_context* c; uint32_t bin_ea; unsigned gen; } nc_worker;
static nc_worker s_nc_w[NC_MAXW];
static inline uint32_t nc_be(uint32_t ea) { uint32_t v; memcpy(&v, vm_base + ea, 4); return __builtin_bswap32(v); }
static void nc_entry(spu_context* c) { c->host_depth = 0; jr_call_job(c, NC_RET); }
static void nc_run_job(nc_worker* w, uint32_t dea)
{
    spu_context* c = w->c;
    const uint32_t bea = nc_be(dea + 4), bsz = (nc_be(dea + 8) >> 16) * 16u;
    if (!bsz || 0x4C00u + bsz > 0x3F400u) { s_nc_bad++; return; }
    const int native = spu_njob_has(bea);
    t_jr_memcpy = native;
    if (w->bin_ea != bea || w->gen != s_nc_flush_gen) {   /* load the binary (pristine) as SPURS does: after a FLUSH */
        jr_sh_get(c, 0x4C00u, bea, bsz);
        if (!native)   /* a native job never runs this code: no code slot to register */
            for (uint32_t o = 0; o < bsz; o += 0x4000u)
                spu_overlay_note_get(c, bea + o, c->ls + 0x4C00u + o, bsz - o > 0x4000u ? 0x4000u : bsz - o);
        w->bin_ea = bea; w->gen = s_nc_flush_gen; s_nc_bin_loads++;
    }
    { uint32_t b2, s2; if (!nc_env(c, dea, &b2, &s2)) { s_nc_bad++; return; } }
    for (int k = 0; k < 4; k++) c->gpr[0]._u32[k] = NC_RET;
    c->code_base = 0x4C00u; c->pc = 0x4C00u; c->irq_saved = 0; c->int_enable = 0; c->event_mask = 0; c->event_status = 0;
    c->status = SPU_STATUS_RUNNING;
    struct timespec c0, c1; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c0);
    const uint64_t q0 = jr_qpc();
    {   /* a native job (spu_njobs.c, DS_NATIVE_JOBS=1) in place of the emulated SPU code */
        const int nr = spu_njob_exec(c, bea);
        if (nr == -1) spu_run_with_halt(nc_entry, c);
        else { if (nr) { static _Atomic int n_; if (n_++ < 8) fprintf(stderr, "[nchain] native job %08X ended with 0x%X\n", dea, nr); }
               else c->pc = NC_RET; s_nc_native++; }
    }
    { const uint64_t ns = jr_ns(jr_qpc() - q0); s_nc_job_ns += ns; s_nc_jobs++; if (s_cs_on > 0) cs_note(bea, ns, 1); }
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &c1);
    s_nc_cpu_ns += (unsigned long)((c1.tv_sec - c0.tv_sec) * 1000000000L + (c1.tv_nsec - c0.tv_nsec));
    if ((c->pc & SPU_LS_MASK) != NC_RET) {
        s_nc_bad++;
        static _Atomic int n; if (n++ < 8) fprintf(stderr, "[nchain] job %08X (binary %08X) ended at pc %05X status %X\n", dea, bea, (unsigned)(c->pc & SPU_LS_MASK), c->status);
    }
}
/* ---- (Dead Souls, 2026-12-04) the PPU's job wait, native ----
 * The game waits for a job by rereading its busy word (job + 0x10) up to 0x2000000 times (0xC647C and 24
 * inlined copies, lift ppu_recomp_*.cpp): on the PS3 the PPU had a core of its own, here that spin is a host
 * core (the main thread at ~88% at 60 fps) and, with the runner's naps, up to 1.5 ms late. The lifted loop
 * now calls ds_job_wait(busy word's EA) between its checks (tools/ds_jobwait_native.py): the thread really
 * sleeps (WaitOnAddress) until a job of the native chain ends (nc_job_ended), and first wakes the
 * interpreter if it naps at a JTS (ds_nc_kick). Only while the native runner runs the chain (s_nc_state 1);
 * otherwise, and with DS_JOBWAIT_NATIVE=0, it returns 0 and the loop spins as before. A job ended some other
 * way (the emulated kernel after a hand-back) wakes it at the 2 ms timeout at worst. */
void ds_nc_kick(void);                 /* below: ends the interpreter's nap at a JTS */
#ifdef _WIN32
#pragma comment(lib, "synchronization.lib")
static volatile LONG s_nc_done_gen;
static volatile LONG s_jw_n, s_jw_timeout, s_jw_fast;
static volatile LONG s_jw_waiters;   /* PPU threads asleep in ds_job_wait: no wake syscall per job when 0 */
static void nc_job_ended(void)
{
    InterlockedIncrement(&s_nc_done_gen);   /* full barrier: the waiter count below is read after it */
    if (s_jw_waiters) WakeByAddressAll((PVOID)&s_nc_done_gen);
}
int ds_job_wait(uint32_t ea)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DS_JOBWAIT_NATIVE"); on = !(e && *e == '0'); }
    if (!on || s_nc_state != 1 || !vm_base || !ea) return 0;
    const volatile uint32_t* w = (const volatile uint32_t*)(vm_base + ea);
    InterlockedIncrement(&s_jw_waiters);   /* full barrier: counted before the generation is read */
    LONG g = InterlockedCompareExchange(&s_nc_done_gen, 0, 0);   /* before the check: no lost wake */
    if (*w == 0) { InterlockedDecrement(&s_jw_waiters); InterlockedIncrement(&s_jw_fast); return 1; }
    ds_nc_kick();
    InterlockedIncrement(&s_jw_n);
    if (!WaitOnAddress((volatile VOID*)&s_nc_done_gen, &g, sizeof g, 2) && GetLastError() == ERROR_TIMEOUT)
        InterlockedIncrement(&s_jw_timeout);
    InterlockedDecrement(&s_jw_waiters);
    static uint64_t t_last;
    const uint64_t now = jr_qpc();
    if (now - t_last > 5ull * s_qpf) {
        if (t_last) fprintf(stderr, "[jobwait-native] 5 s: %ld sleeps (%ld ended by the 2 ms timeout), %ld found the job done\n",
                            (long)s_jw_n, (long)s_jw_timeout, (long)s_jw_fast);
        t_last = now; s_jw_n = s_jw_timeout = s_jw_fast = 0;
    }
    return 1;
}
#else
static void nc_job_ended(void) { }
int ds_job_wait(uint32_t ea) { (void)ea; return 0; }
#endif
static void* nc_worker_main(void* arg)
{
    nc_worker* w = (nc_worker*)arg;
    for (;;) {
        pthread_mutex_lock(&s_nc_mu);
        while (s_nc_qh == s_nc_qt) pthread_cond_wait(&s_nc_q_cv, &s_nc_mu);
        const uint32_t dea = s_nc_q[s_nc_qh++ % NC_QN];
        pthread_mutex_unlock(&s_nc_mu);
        nc_run_job(w, dea);
        nc_job_ended();                     /* a PPU thread waiting on this job's busy word wakes (ds_job_wait) */
        pthread_mutex_lock(&s_nc_mu);
        if (--s_nc_inflight == 0) pthread_cond_broadcast(&s_nc_idle_cv);
        pthread_mutex_unlock(&s_nc_mu);
    }
    return NULL;
}
static uint32_t s_nc_start, s_nc_chain;
static unsigned long s_nc_greq, s_nc_gpass;   /* guard releases the PPU asked for / the interpreter passed */
static inline uint64_t nc_cmd(uint32_t ea) { uint64_t v; __atomic_load(( uint64_t*)(vm_base + ea), &v, __ATOMIC_ACQUIRE); return __builtin_bswap64(v); }
/* (2026-12-03) where the interpreter is, for the stall report (Windows: the runner stopped after 221 laps at boot):
 * the command it is at, what it waits for (0 none, 1 guard, 2 JTS, 3 SYNC, 4 hand-back) and since when */
static _Atomic uint32_t s_nc_ipc; static _Atomic int s_nc_iph; static _Atomic unsigned long long s_nc_iph_ms;
static inline void nc_phase(uint32_t pc, int ph) { s_nc_ipc = pc; s_nc_iph = ph; s_nc_iph_ms = jr_ms_now(); }
/* (2026-12-03) the last NC_HIST commands the interpreter decoded, for the stall report */
#define NC_HIST 96
typedef struct { uint32_t pc, lap, ms; uint64_t cmd; } nc_hist_t;
static nc_hist_t s_nc_hist[NC_HIST]; static unsigned s_nc_hist_n;
/* the chain interpreter: the SPU job-chain policy's walk of the command list, here. The PPU writes the list as
 * the chain goes: a JTS (or a NEXT to itself) is where the chain waits for the PPU's next command */
/* ---- what the runner runs natively: only the job shapes the shadow executor verified (DS_SHADOW=1, 0 differing
 * out of ~40k jobs in the menu). A shape = binary EA, input-list size, the in/out, out, stack/scratch words and
 * the cache-list size. DS_NATIVE_CHAIN_LEARN=1 prints each new shape; DS_NATIVE_CHAIN_SHAPES adds more as
 * "bin:dmalist:inout:out:stk:cache,..." (hex). Anything else (a new shape, an opcode the runner does not run)
 * hands the chain back to the emulated SPURS at that command, for the rest of the session. */
typedef struct { uint32_t bin, dl, io, out, stk, cache; } nc_shape;
static nc_shape s_nc_ok[64]; static int s_nc_nok = -1;
static nc_shape s_nc_seen[64]; static int s_nc_nseen;
static nc_shape nc_shape_of(uint32_t dea)
{
    nc_shape s = { nc_be(dea + 4), nc_be(dea + 8) & 0xFFFFu, nc_be(dea + 0x10), nc_be(dea + 0x18), nc_be(dea + 0x1C), nc_be(dea + 0x24) };
    return s;
}
static int nc_shape_eq(const nc_shape* a, const nc_shape* b) { return !memcmp(a, b, sizeof *a); }
static int nc_job_ok(uint32_t dea);
/* shapes the shadow is learning: 300 identical runs and none differing verify one (DS_NATIVE_CHAIN_VERIFY_N);
 * verified shapes go to DS_NATIVE_CHAIN_SHAPES_FILE (one per line) and are trusted from the next launch on */
typedef struct { nc_shape s; unsigned ok, bad; int done; } nc_learn_t;
static nc_learn_t s_nc_learn[64]; static int s_nc_nlearn;
static pthread_mutex_t s_nc_lmu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic unsigned long long s_nc_last_unverified_ms;   /* when a job of a shape not verified last ran */
static _Atomic int s_nc_verified_new;
int spu_njob_promoted_take(void);
int spu_njob_registered(uint32_t bea);   /* spu_njobs.c */
static int nc_learn_want(uint32_t dea)
{
    if (nc_job_ok(dea)) return -1;
    s_nc_last_unverified_ms = jr_ms_now();
    if (spu_njob_registered(env_be(dea + 4))) return -1;   /* a native on probation: the native check decides */
    const nc_shape s = nc_shape_of(dea);
    pthread_mutex_lock(&s_nc_lmu);
    int k = 0; for (; k < s_nc_nlearn; k++) if (nc_shape_eq(&s_nc_learn[k].s, &s)) break;
    if (k == s_nc_nlearn) {
        if (s_nc_nlearn == 64) { pthread_mutex_unlock(&s_nc_lmu); return -1; }
        s_nc_learn[k].s = s; s_nc_learn[k].ok = s_nc_learn[k].bad = 0; s_nc_learn[k].done = 0; s_nc_nlearn++;
        fprintf(stderr, "[nchain] new job shape %08X:%X:%X:%X:%X:%X (job %08X): the shadow checks it\n", s.bin, s.dl, s.io, s.out, s.stk, s.cache, dea);
    }
    const int want = !s_nc_learn[k].done;
    pthread_mutex_unlock(&s_nc_lmu);
    return want ? k : -1;
}
static int nc_learn_first(int k) { pthread_mutex_lock(&s_nc_lmu); const int f = !s_nc_learn[k].ok && !s_nc_learn[k].bad; pthread_mutex_unlock(&s_nc_lmu); return f; }
static void nc_learn_result(int k, int ok)
{
    static unsigned vn = 0;
    if (!vn) { const char* e = getenv("DS_NATIVE_CHAIN_VERIFY_N"); vn = e && atoi(e) > 0 ? (unsigned)atoi(e) : 300u; }
    pthread_mutex_lock(&s_nc_lmu);
    nc_learn_t* L = &s_nc_learn[k];
    if (L->done) { pthread_mutex_unlock(&s_nc_lmu); return; }
    if (ok) L->ok++; else L->bad++;
    const nc_shape s = L->s;
    if (L->bad) {
        L->done = -1;
        fprintf(stderr, "[nchain] shape %08X:%X:%X:%X:%X:%X FAILED the shadow check (%u identical, then one differing): stays emulated\n",
                s.bin, s.dl, s.io, s.out, s.stk, s.cache, L->ok);
    } else if (L->ok >= vn) {
        L->done = 1;
        if (s_nc_nok >= 0 && s_nc_nok < 64) { s_nc_ok[s_nc_nok] = s; __atomic_store_n(&s_nc_nok, s_nc_nok + 1, __ATOMIC_RELEASE); }
        const char* f = getenv("DS_NATIVE_CHAIN_SHAPES_FILE");
        if (f) { FILE* fp = fopen(f, "a"); if (fp) { fprintf(fp, "%08X:%X:%X:%X:%X:%X\n", s.bin, s.dl, s.io, s.out, s.stk, s.cache); fclose(fp); } }
        s_nc_verified_new = 1;
        fprintf(stderr, "[nchain] shape %08X:%X:%X:%X:%X:%X VERIFIED by the shadow (%u identical)%s\n",
                s.bin, s.dl, s.io, s.out, s.stk, s.cache, L->ok, f ? ", saved" : "");
    }
    pthread_mutex_unlock(&s_nc_lmu);
}
static int nc_job_ok(uint32_t dea)
{
    if (spu_njob_has(env_be(dea + 4))) return 1;
    if (s_nc_nok < 0) {
        s_nc_nok = 0;
        const char* d = getenv("DS_NATIVE_CHAIN_SHAPES");
        char buf[2048];
        /* the menu's two shapes (shadow-verified 2026-12-01): dsja's 2-input + cache jobs, dsjb's batch-done job.
         * DS_NATIVE_CHAIN_NODEFAULT=1 leaves them out (a test of the hand-back on a shape not verified) */
        const char* nd = getenv("DS_NATIVE_CHAIN_NODEFAULT");
        snprintf(buf, sizeof buf, "%s%s", (nd && *nd == '1') ? "" : "01254500:10:1:0:0:8,01275A00:0:0:0:0:0,", d ? d : "");
        { const char* f = getenv("DS_NATIVE_CHAIN_SHAPES_FILE"); FILE* fp = f ? fopen(f, "r") : NULL;
          if (fp) { char line[128]; size_t used = strlen(buf);
                    while (fgets(line, sizeof line, fp)) { line[strcspn(line, "\r\n")] = 0;
                        if (*line && used + strlen(line) + 2 < sizeof buf) { if (used && buf[used - 1] != ',') buf[used++] = ','; strcpy(buf + used, line); used += strlen(line); } }
                    fclose(fp); } }
        for (char* q = buf; *q && s_nc_nok < 64; ) {
            nc_shape s; unsigned a[6];
            if (sscanf(q, "%x:%x:%x:%x:%x:%x", &a[0], &a[1], &a[2], &a[3], &a[4], &a[5]) != 6) break;
            s.bin = a[0]; s.dl = a[1]; s.io = a[2]; s.out = a[3]; s.stk = a[4]; s.cache = a[5];
            s_nc_ok[s_nc_nok++] = s;
            char* c = strchr(q, ','); if (!c) break; q = c + 1;
        }
    }
    const nc_shape s = nc_shape_of(dea);
    static int learn = -1; if (learn < 0) { const char* l = getenv("DS_NATIVE_CHAIN_LEARN"); learn = l && *l == '1'; }
    if (learn) {
        int k = 0; for (; k < s_nc_nseen; k++) if (nc_shape_eq(&s_nc_seen[k], &s)) break;
        if (k == s_nc_nseen && s_nc_nseen < 64) { s_nc_seen[s_nc_nseen++] = s;
            fprintf(stderr, "[nchain] shape %08X:%X:%X:%X:%X:%X (job %08X)\n", s.bin, s.dl, s.io, s.out, s.stk, s.cache, dea); }
        return 1;
    }
    for (int k = 0; k < s_nc_nok; k++) if (nc_shape_eq(&s_nc_ok[k], &s)) return 1;
    return 0;
}
static uint32_t s_nc_toc;
extern uint64_t ppu_guest_call_ct(uint32_t code, uint32_t toc, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                  uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);
/* hand the chain back to the emulated SPURS at command pc: the jobs started so far finish, the chain object's pc
 * becomes pc, and the title's own JobGuardNotify (run here, on this thread) wakes the parked chain: it resumes at
 * pc. The guard count is then put back so the next GUARD waits for the PPU again, unless the PPU already
 * notified laps the runner had not started yet. */
static pthread_cond_t s_nc_hb_cv = PTHREAD_COND_INITIALIZER;
static pthread_t s_nc_hb_thread;
static int s_nc_noretake;
/* DS_NATIVE_CHAIN_AB=<s>: an A/B in the same spot -- the runner hands the chain back every <s> seconds of native
 * running and takes it again after <s> seconds emulated; the first takeover also starts the frame trace
 * (PS3_FTRACE_TRIGGER, run.sh: work/ftrace_armed), so one trace holds both halves. Log lines mark each switch. */
static int nc_ab_s(void) { static int v = -1; if (v < 0) { const char* e = getenv("DS_NATIVE_CHAIN_AB"); v = e ? atoi(e) : 0; if (v < 0) v = 0; } return v; }
static unsigned long long s_nc_ab_since;
static int s_nc_ab_live;   /* the A/B starts with the first takeover after a native job passed its check (gameplay, not the menu) */
static void nc_hand_back(uint32_t pc, const char* why, uint64_t cmd)
{
    if (!strstr(why, "shape") && !strstr(why, "A/B")) s_nc_noretake = 1;   /* an opcode the runner does not run: stays emulated */
    nc_phase(pc, 4);
    pthread_mutex_lock(&s_nc_mu);
    while (s_nc_inflight) pthread_cond_wait(&s_nc_idle_cv, &s_nc_mu);
    s_nc_hb_thread = pthread_self();
    s_nc_state = 2;                                   /* handing back: the PPU's notifies wait (ds_chain_guard_notify) */
    const unsigned long pending = s_nc_greq - s_nc_gpass;
    pthread_mutex_unlock(&s_nc_mu);
    const uint32_t g = s_nc_guard, one = __builtin_bswap32(1u);
    const int at_guard = pc == s_nc_start;
    uint32_t rc = 0;
    if (at_guard && !pending) {
        /* parked at its GUARD, no lap owed: nothing to do, the PPU's next notify (the title's own) releases it */
    } else {
        /* the chain must run from pc now: its pc, then the title's JobGuardNotify wakes it (count 1 -> 0) */
        __atomic_store_n((uint32_t*)(vm_base + s_nc_chain + 4), __builtin_bswap32(pc), __ATOMIC_SEQ_CST);
        __atomic_store_n((uint32_t*)(vm_base + g), one, __ATOMIC_SEQ_CST);
        rc = (uint32_t)ppu_guest_call_ct(0x301180B0u, s_nc_toc, g, 0, 0, 0, 0, 0, 0, 0);
        /* mid-lap: the next GUARD waits for the PPU again (unless a lap is already owed: at a guard with one owed,
         * that notify was this wake) */
        const unsigned long owed = at_guard ? pending - 1 : pending;
        if (!owed) __atomic_store_n((uint32_t*)(vm_base + g), one, __ATOMIC_SEQ_CST);
        else __atomic_store_n((uint32_t*)(vm_base + g), 0, __ATOMIC_SEQ_CST);
    }
    pthread_mutex_lock(&s_nc_mu);
    s_nc_state = -1;                                  /* every later notify takes the title's own path */
    nc_learn_set(1);
    pthread_cond_broadcast(&s_nc_hb_cv);
    pthread_mutex_unlock(&s_nc_mu);
    fprintf(stderr, "[nchain] HANDED BACK to the emulated chain at %08X (%s: %08X_%08X)%s; notify rc %08X, %lu lap(s) owed%s\n",
            pc, why, (uint32_t)(cmd >> 32), (uint32_t)cmd, at_guard ? " at its guard" : " mid-lap", rc, pending,
            pending > (unsigned long)(at_guard ? 2 : 1) ? " -- more than the guard holds, the chain may run behind" : "");
}

/* (2026-12-02) is a sub-chain (from pc to its RET) all commands and job shapes the runner runs? */
static int s_nc_sub_trust;   /* DS_NC_SUB_TRUST=1 (test): a sub-chain's job shapes not verified do not stop it */
static int nc_sub_ok(uint32_t pc, int depth)
{
    if (depth > 8) return 0;
    for (int steps = 0; steps < 4096; steps++) {
        const uint64_t c = nc_cmd(pc); const uint32_t hi = (uint32_t)(c >> 32), lo = (uint32_t)c;
        if (hi == 0 && lo == 0x77u) return 1;                                        /* RET */
        if (hi == 0 && (lo == 0u || lo == 2u || lo == 0x12u || lo == 5u)) { pc += 8; continue; }
        if (hi == 0 && (lo & 7u) == 3u && lo >= 0x10000u) { if ((lo & ~7u) == pc) return 0; pc = lo & ~7u; continue; }
        if (hi == 0 && (lo & 7u) == 4u && lo >= 0x10000u) { if (!nc_sub_ok(lo & ~7u, depth + 1)) return 0; pc += 8; continue; }
        if (hi == 0 && lo >= 0x10000u && !(lo & 0xFu)) { if (!s_nc_sub_trust && !nc_job_ok(lo)) return 0; pc += 8; continue; }
        if (hi == 0 && (lo & 7u) == 6u && lo >= 0x10000u) {
            const uint32_t jl = lo & ~7u, nj = nc_be(jl), sz = nc_be(jl + 4), ea = nc_be(jl + 12);
            if (!nj || nj > NC_QN / 2 || sz < 0x40 || (sz & 0xF) || ea < 0x10000u || (ea & 0xF)) return 0;
            for (uint32_t i = 0; i < nj && !s_nc_sub_trust; i++) if (!nc_job_ok(ea + i * sz)) return 0;
            pc += 8; continue;
        }
        return 0;                                                                    /* a guard, a wait, anything else */
    }
    return 0;
}

/* (2026-12-03) a sub-chain the runner would not take: print what is in it (the first battle's CALL of 0150EAA0
 * handed back and the title crashed right after, on Linux and Windows alike) */
static void nc_sub_dump(uint32_t pc, int depth)
{
    for (int steps = 0; steps < 48 && depth < 3; steps++, pc += 8) {
        const uint64_t c = nc_cmd(pc); const uint32_t hi = (uint32_t)(c >> 32), lo = (uint32_t)c;
        if (hi == 0 && lo >= 0x10000u && !(lo & 0xFu)) {
            const nc_shape s = nc_shape_of(lo);
            fprintf(stderr, "[nchain]   %*s%08X: JOB %08X shape %08X:%X:%X:%X:%X:%X %s\n", depth * 2, "", pc, lo,
                    s.bin, s.dl, s.io, s.out, s.stk, s.cache, nc_job_ok(lo) ? "ok" : "NOT VERIFIED");
            continue;
        }
        if (hi == 0 && (lo & 7u) == 6u && lo >= 0x10000u) {
            const uint32_t jl = lo & ~7u, nj = nc_be(jl), sz = nc_be(jl + 4), ea = nc_be(jl + 12);
            fprintf(stderr, "[nchain]   %*s%08X: JOBLIST n=%u size=%X ea=%08X\n", depth * 2, "", pc, nj, sz, ea);
            for (uint32_t i = 0; i < nj && i < 16 && sz >= 0x40 && ea >= 0x10000u; i++) {
                const nc_shape s = nc_shape_of(ea + i * sz);
                fprintf(stderr, "[nchain]   %*s  job %08X shape %08X:%X:%X:%X:%X:%X %s\n", depth * 2, "", ea + i * sz,
                        s.bin, s.dl, s.io, s.out, s.stk, s.cache, nc_job_ok(ea + i * sz) ? "ok" : "NOT VERIFIED");
            }
            continue;
        }
        fprintf(stderr, "[nchain]   %*s%08X: %08X_%08X\n", depth * 2, "", pc, hi, lo);
        if (hi == 0 && lo == 0x77u) return;
        if (hi == 0 && (lo & 7u) == 4u && lo >= 0x10000u) nc_sub_dump(lo & ~7u, depth + 1);
        if (hi == 0 && (lo & 7u) == 3u && lo >= 0x10000u) { pc = (lo & ~7u) - 8u; }
    }
}

#ifdef _WIN32
/* (Dead Souls, 2026-12-04) the JTS wait on Windows. The PPU replaces the JTS with this lap's next commands and
 * then waits, spinning, for one of those jobs (the job wait at 0xC647C and its 24 copies). usleep(20) here is
 * a spin below 2 ms of waiting and then the idle timer (ps3w_idle_sleep_ns: 0.5-1.5 ms per nap): a JTS
 * replaced during a nap was seen up to ~1.5 ms late, the main thread spinning all along (title screen: 16-18 ms
 * of job wait a second; 2 with no naps). Now a nap also ends when a PPU thread starts a job wait
 * (ds_nc_kick, from ds_yield / ds_sleep_us on a PPU thread): the runner still sleeps when idle and answers in
 * microseconds when it is needed. DS_NC_KICK=0: the plain usleep(20) (A/B). */
static HANDLE s_nc_kick_ev;                 /* auto-reset: one waiter, the interpreter */
static volatile LONG s_nc_napping;
static int nc_kick_on(void) { static int on = -1; if (on < 0) { const char* e = getenv("DS_NC_KICK"); on = !(e && *e == '0'); } return on; }
void ds_nc_kick(void)
{
    if (s_nc_napping && s_nc_kick_ev) SetEvent(s_nc_kick_ev);
}
static void nc_jts_nap(uint32_t pc, uint64_t c, uint64_t waited_ns)
{
    if (!nc_kick_on()) { usleep(20); return; }
    /* DS_NC_SPIN_US: how long a JTS wait spins (SwitchToThread) before it naps. The PPU kicks the nap as soon as
     * it starts waiting for a job (ds_job_wait / ds_yield / ds_sleep_us), so the spin only buys the microseconds
     * of a wake-up, at the price of a busy core: at the title screen the interpreter spent ~21% of a core,
     * mostly entering and leaving the kernel here. DS_NC_SPIN_US=2000: the spin of before (A/B). */
    static long long spin_ns = -1;
    if (spin_ns < 0) { const char* e = getenv("DS_NC_SPIN_US"); spin_ns = (e && *e) ? atoll(e) * 1000ll : 0ll; }   /* default 0: title screen 1.90 -> 1.73 cores, job wait 3.7 -> 4.2 ms/s */
    if (waited_ns < (uint64_t)spin_ns) {    /* a short wait: spin, as usleep(20) did */
        const uint64_t end = jr_qpc() + (uint64_t)s_qpf / 50000u;   /* 20 us */
        while (jr_qpc() < end) SwitchToThread();
        return;
    }
    static __declspec(thread) HANDLE tm;
    if (!s_nc_kick_ev) s_nc_kick_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!tm) tm = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!s_nc_kick_ev || !tm) { usleep(20); return; }
    LARGE_INTEGER due; due.QuadPart = -5000;   /* 500 us, the same naps as before */
    InterlockedExchange(&s_nc_napping, 1);
    if (nc_cmd(pc) == c && SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE)) {   /* not replaced meanwhile */
        HANDLE hs[2] = { s_nc_kick_ev, tm };
        WaitForMultipleObjects(2, hs, FALSE, INFINITE);
    }
    InterlockedExchange(&s_nc_napping, 0);
}
#else
void ds_nc_kick(void) { }
#endif

static void* nc_interp_main(void* arg)
{
    (void)arg;
    /* the emulated chain first parks at its GUARD (we no longer release it) */
    while (nc_be(s_nc_chain + 4) != s_nc_start) usleep(100);
    fprintf(stderr, "[nchain] emulated chain parked at its guard %08X: native from here\n", s_nc_start);
    if (nc_ab_s() && s_nc_ab_live) {
        static int traced;
        if (!traced++) { const char* tg = getenv("PS3_FTRACE_TRIGGER"); if (tg && *tg) { FILE* f = fopen(tg, "w"); if (f) fclose(f); } }
        fprintf(stderr, "[nchain] A/B: NATIVE from here (%.1f s into the session)\n", jr_ms_now() / 1000.0);
        s_nc_ab_since = jr_ms_now();
    }
    uint32_t pc = s_nc_start;
    /* (2026-12-02) CALL (ea | 4) and RET (0x77), the SPURS job-chain opcodes (CELL_SPURS_JOB_OPCODE_CALL /
     * _RET): a sub-chain and back. Not run before, a CALL handed the chain back to the emulated kernel for
     * good -- and that kernel lost a wake-up 10 minutes later (heavy map freeze at 755 s, 2026-12-02). */
    uint32_t call_stack[16]; unsigned call_sp = 0;
    unsigned trust_sp = 0;   /* DS_NC_SUB_TRUST: inside a sub-chain taken anyway (call depth >= this), no shape checks */
    const char* hb = getenv("DS_NATIVE_CHAIN_HANDBACK_S");     /* test: hand back after this many seconds */
    static int hb_done; const unsigned long long hb_at = (hb && !hb_done++) ? jr_ms_now() + (unsigned long long)(atof(hb) * 1000) : 0;
    /* (2026-12-03) the command list is read a 128-byte line at a time, as the SPURS kernel DMAs it: the commands
     * after a JOB come in with it, before the job runs. Read one command at a time, the end of a lap raced the
     * PPU: the lap-end JOB ran on a worker at once, the PPU saw it done and rewrote the list (JTS in every slot)
     * before the interpreter had read the NEXT after the JOB -- it then waited at a JTS nobody would replace
     * (the Windows boot freeze: "JTS wait" at the slot after the lap-end job). The line is fetched again on
     * entering another line, after a JTS changes and after the GUARD wait. DS_NC_LINE=0: one command at a time. */
    static int line_on = -1; if (line_on < 0) { const char* e = getenv("DS_NC_LINE"); line_on = !(e && *e == '0'); }
    uint32_t lbase = 1u; uint64_t lcmd[16];
    for (;;) {
        uint64_t c;
        if (line_on) {
            if ((pc & ~0x7Fu) != lbase) { lbase = pc & ~0x7Fu; for (unsigned k = 0; k < 16; k++) lcmd[k] = nc_cmd(lbase + 8u * k); }
            c = lcmd[(pc & 0x7Fu) >> 3];
        } else c = nc_cmd(pc);
        const uint32_t hi = (uint32_t)(c >> 32), lo = (uint32_t)c;
        s_nc_ipc = pc;
        {   /* the stall report's history: every command decoded (pc, command, laps passed) */
            const unsigned k = s_nc_hist_n++ % NC_HIST;
            s_nc_hist[k].pc = pc; s_nc_hist[k].cmd = c; s_nc_hist[k].lap = (uint32_t)s_nc_gpass; s_nc_hist[k].ms = (uint32_t)jr_ms_now();
        }
        if (hi == 0 && (lo & 0xFu) == 0xFu && lo >= 0x10000u) {                   /* GUARD */
            if ((lo & ~0xFu) != s_nc_guard) { nc_hand_back(pc, "another guard", c); return NULL; }
            if (hb_at && jr_ms_now() >= hb_at) { nc_hand_back(pc, "test hand-back", c); return NULL; }
            if (nc_ab_s() && s_nc_ab_since && jr_ms_now() - s_nc_ab_since >= (unsigned long long)nc_ab_s() * 1000ull) {
                fprintf(stderr, "[nchain] A/B: EMULATED from here (%.1f s into the session)\n", jr_ms_now() / 1000.0);
                s_nc_ab_since = jr_ms_now();
                nc_hand_back(pc, "A/B switch", c); return NULL;
            }
            nc_phase(pc, 1);
            pthread_mutex_lock(&s_nc_mu);
            while (s_nc_gpass == s_nc_greq) pthread_cond_wait(&s_nc_lap_cv, &s_nc_mu);
            s_nc_gpass++;
            pthread_mutex_unlock(&s_nc_mu);
            nc_phase(pc, 0);
            lbase = 1u;   /* the PPU wrote this lap's commands while the chain waited: fetch the line again */
            pc += 8; continue;
        }
        if ((hi == 8 && lo == 0x12) || (hi == 0 && (lo & 7u) == 3u && (lo & ~7u) == pc)) {   /* JTS / NEXT self: wait */
            nc_phase(pc, 2);
#ifdef _WIN32
            { const uint64_t j0 = jr_qpc();
              while (nc_cmd(pc) == c) nc_jts_nap(pc, c, jr_ns(jr_qpc() - j0)); }
#else
            while (nc_cmd(pc) == c) usleep(20);
#endif
            nc_phase(pc, 0);
            lbase = 1u;   /* the JTS was replaced: fetch the line again (the PPU wrote what follows it first) */
            continue;
        }
        if (hi == 0 && (lo & 7u) == 3u && lo >= 0x10000u) { pc = lo & ~7u; continue; }           /* NEXT */
        if (hi == 0 && (lo == 2u || lo == 0x12u)) {                                               /* SYNC / LWSYNC */
            const uint64_t w0 = jr_qpc();
            nc_phase(pc, 3);
            pthread_mutex_lock(&s_nc_mu);
            while (s_nc_inflight) pthread_cond_wait(&s_nc_idle_cv, &s_nc_mu);
            pthread_mutex_unlock(&s_nc_mu);
            nc_phase(pc, 0);
            s_nc_wait_ns += jr_ns(jr_qpc() - w0);
            pc += 8; continue;
        }
        if (hi == 0 && (lo & 7u) == 4u && lo >= 0x10000u) {                                        /* CALL */
            if (call_sp >= 16u) { nc_hand_back(pc, "call depth", c); return NULL; }
            /* the whole sub-chain must be runnable before it starts: a hand-back INSIDE it would leave the
             * emulated kernel in a sub-chain it never called (its RET then has nowhere to go -- the freeze of
             * 2026-12-02 at 199 s). Not runnable: hand back AT the CALL, so the kernel makes the whole call. */
            if (!nc_sub_ok(lo & ~7u, 0)) {
                static uint32_t dumped[8]; static unsigned ndumped; unsigned d = 0; int first = 0;
                for (; d < ndumped; d++) if (dumped[d] == (lo & ~7u)) break;
                if (d == ndumped && ndumped < 8) {   /* once per sub-chain: it is called every lap */
                    dumped[ndumped++] = lo & ~7u; first = 1;
                    fprintf(stderr, "[nchain] sub-chain at %08X not runnable (CALL at %08X, call depth %u); its commands:\n", lo & ~7u, pc, call_sp);
                    nc_sub_dump(lo & ~7u, 0);
                }
                static int trust = -1; if (trust < 0) { const char* e = getenv("DS_NC_SUB_TRUST"); trust = e && *e == '1'; }
                int run = 0;
                if (trust) { s_nc_sub_trust = 1; run = nc_sub_ok(lo & ~7u, 0); s_nc_sub_trust = 0; }
                if (!run) { nc_hand_back(pc, "sub-chain with a job shape not verified", c); return NULL; }
                if (first) fprintf(stderr, "[nchain] DS_NC_SUB_TRUST: the sub-chain at %08X runs natively anyway\n", lo & ~7u);
                if (!trust_sp) trust_sp = call_sp + 1u;
            }
            call_stack[call_sp++] = pc + 8u; pc = lo & ~7u;
            static int said; if (!said++) fprintf(stderr, "[nchain] CALL of a sub-chain at %08X: run natively\n", pc);
            continue;
        }
        if (hi == 0 && lo == 0x77u) {                                                              /* RET */
            if (!call_sp) { nc_hand_back(pc, "RET with no CALL", c); return NULL; }
            pc = call_stack[--call_sp]; if (call_sp < trust_sp) trust_sp = 0; continue;
        }
        if (hi == 0 && lo == 5u) { s_nc_flush_gen++; pc += 8; continue; }                          /* FLUSH */
        if (hi == 0 && lo == 0u) { pc += 8; continue; }                                            /* NOP */
        if (hi == 0 && lo >= 0x10000u && !(lo & 0xFu)) {                                           /* JOB */
            if (!trust_sp && !nc_job_ok(lo)) { nc_hand_back(pc, "job shape not verified", c); return NULL; }
            pthread_mutex_lock(&s_nc_mu);
            s_nc_q[s_nc_qt++ % NC_QN] = lo; s_nc_inflight++; pthread_cond_signal(&s_nc_q_cv);
            pthread_mutex_unlock(&s_nc_mu);
            pc += 8; continue;
        }
        if (hi == 0 && (lo & 7u) == 6u && lo >= 0x10000u) {                                       /* JOBLIST */
            /* CellSpursJobList: u32 numJobs, u32 sizeOfJob, u64 eaJobList */
            const uint32_t jl = lo & ~7u, nj = nc_be(jl), sz = nc_be(jl + 4), ea = nc_be(jl + 12);
            int ok = nj && nj <= NC_QN / 2 && sz >= 0x40 && !(sz & 0xF) && ea >= 0x10000u && !(ea & 0xF);
            for (uint32_t i = 0; ok && !trust_sp && i < nj; i++) ok = nc_job_ok(ea + i * sz);
            if (!ok) { nc_hand_back(pc, "job list with a shape not verified", c); return NULL; }
            pthread_mutex_lock(&s_nc_mu);
            for (uint32_t i = 0; i < nj; i++) { s_nc_q[s_nc_qt++ % NC_QN] = ea + i * sz; s_nc_inflight++; }
            pthread_cond_broadcast(&s_nc_q_cv);
            pthread_mutex_unlock(&s_nc_mu);
            pc += 8; continue;
        }
        nc_hand_back(pc, "command the runner does not run", c);
        return NULL;
    }
    return NULL;
}
static void* nc_stat_main(void* arg)
{
    (void)arg;
    for (;;) {
        sleep(5);
        fprintf(stderr, "[nchain] 5 s: %lu guard passes, %lu jobs (%lu native; %.1f us avg, %.1f us CPU), %lu bad, %lu binary loads, SYNC waits %.1f ms, in flight %u\n",
                s_nc_gpass, (unsigned long)s_nc_jobs, (unsigned long)s_nc_native, s_nc_jobs ? s_nc_job_ns / 1e3 / s_nc_jobs : 0.0, s_nc_jobs ? s_nc_cpu_ns / 1e3 / s_nc_jobs : 0.0,
                (unsigned long)s_nc_bad, (unsigned long)s_nc_bin_loads, s_nc_wait_ns / 1e6, s_nc_inflight);
        {   /* no job this window while the PPU owes laps: say where the interpreter is (once per spot) */
            pthread_mutex_lock(&s_nc_mu);
            const unsigned long rq = s_nc_greq, ps = s_nc_gpass; const unsigned qh = s_nc_qh, qt = s_nc_qt, inf = s_nc_inflight; const int st = s_nc_state;
            pthread_mutex_unlock(&s_nc_mu);
            static uint32_t said_pc = 1; static int said_ph = -1;
            const uint32_t ipc = s_nc_ipc; const int iph = s_nc_iph;
            if (!s_nc_jobs && st == 1 && rq != ps && (ipc != said_pc || iph != said_ph)) {
                said_pc = ipc; said_ph = iph;
                static const char* const phn[5] = { "running", "guard wait", "JTS wait", "SYNC wait", "hand-back" };
                const uint64_t c = nc_cmd(ipc);
                fprintf(stderr, "[nchain] STALL: interpreter at %08X (cmd %08X_%08X), %s for %.1f s; laps asked %lu passed %lu; queue %u/%u, in flight %u\n",
                        ipc, (uint32_t)(c >> 32), (uint32_t)c, phn[iph >= 0 && iph < 5 ? iph : 0], (jr_ms_now() - s_nc_iph_ms) / 1000.0, rq, ps, qh, qt, inf);
                fprintf(stderr, "[nchain] STALL: program from %08X:", s_nc_start);
                for (uint32_t k = 0; k < 48; k++) { const uint64_t x = nc_cmd(s_nc_start + 8u * k);
                    fprintf(stderr, "%s%08X_%08X", k % 6 ? " " : "\n[nchain]   ", (uint32_t)(x >> 32), (uint32_t)x); }
                fprintf(stderr, "\n");
                {   /* the commands it decoded last, oldest first (the interpreter is parked: the ring is still) */
                    const unsigned n = s_nc_hist_n, m = n < NC_HIST ? n : NC_HIST, now = (uint32_t)jr_ms_now();
                    fprintf(stderr, "[nchain] STALL: the last %u commands decoded (pc cmd lap age-ms):\n", m);
                    for (unsigned i = n - m; i != n; i++) { const nc_hist_t* h = &s_nc_hist[i % NC_HIST];
                        fprintf(stderr, "[nchain]   %08X %08X_%08X lap %u -%u\n", h->pc, (uint32_t)(h->cmd >> 32), (uint32_t)h->cmd, h->lap, now - h->ms); }
                }
            }
        }
        s_nc_jobs = s_nc_bad = s_nc_bin_loads = s_nc_job_ns = s_nc_wait_ns = s_nc_cpu_ns = s_nc_native = 0;
    }
    return NULL;
}
static int nc_start(uint32_t guard)
{
    const uint32_t chain = nc_be(guard + 0xC);
    /* the chain's program starts at a GUARD(g): where the chain is, or before it */
    uint32_t start = 0; const uint32_t cur = nc_be(chain + 4);
    for (uint32_t k = 0; k < 128 && cur >= 8u * k; k++)
        if (nc_cmd(cur - 8u * k) == (uint64_t)(guard | 0xFu)) { start = cur - 8u * k; break; }
    if (!start) { static int d_; if (d_++ < 4) fprintf(stderr, "[nchain] chain %08X pc %08X: no GUARD(%08X) behind it -- not taken over\n", chain, cur, guard); return 0; }
    for (int i = 0; i < spu_coh_ctx_count(); i++) {
        spu_context* r = spu_coh_ctx_at(i);
        if (r && r->spu_group_id) { s_nc_gid = r->spu_group_id; s_nc_sid = r->spu_id; s_nc_img = r->image_id; break; }
    }
    if (!s_nc_gid) { fprintf(stderr, "[nchain] no SPURS SPU context registered yet -- not taken over\n"); return 0; }
    s_nc_guard = guard; s_nc_chain = chain; s_nc_start = start;
    const char* e = getenv("DS_NATIVE_CHAIN_THREADS");
    int nw = e ? atoi(e) : 4; if (nw < 1) nw = 1; if (nw > NC_MAXW) nw = NC_MAXW;
    for (int i = 0; i < nw; i++) {
        spu_context* c = (spu_context*)_aligned_malloc(sizeof(spu_context), 64);
        spu_context_init(c, 0x2100u + (uint32_t)i);   /* its own SPU id (per-SPU engine state must not be shared); the SPURS group for events */
        c->spu_group_id = s_nc_gid; c->image_id = s_nc_img;
        s_nc_w[i].c = c; s_nc_w[i].bin_ea = 0; s_nc_w[i].gen = 0;
        pthread_t th; if (pthread_create(&th, NULL, nc_worker_main, &s_nc_w[i]) == 0) pthread_detach(th);
    }
    pthread_t th;
    if (pthread_create(&th, NULL, nc_interp_main, NULL) == 0) pthread_detach(th);
    if (pthread_create(&th, NULL, nc_stat_main, NULL) == 0) pthread_detach(th);
    nc_learn_set(0);
    fprintf(stderr, "[nchain] taking over job chain %08X (guard %08X, program at %08X); %d workers, SPU group %X id %X\n",
            chain, guard, start, nw, s_nc_gid, s_nc_sid);
    return 1;
}
int ds_chain_guard_notify(uint32_t guard, uint32_t toc)
{
    if (toc) s_nc_toc = toc;
    if (__builtin_expect(s_nc_on < 0, 0)) { const char* e = getenv("DS_NATIVE_CHAIN"); s_nc_on = e && *e == '1'; }
    if (!s_nc_on) return 0;
    if (s_nc_state < 0) {
        /* emulated after a hand-back over a shape: take the chain over again once the shadow verified what showed
         * up and no unverified job ran for 3 s (this notify's lap is then the runner's, like the first takeover) */
        if (spu_njob_promoted_take()) { s_nc_verified_new = 1; s_nc_ab_live = 1; }   /* a native job passed its check */
        if (nc_ab_s() && s_nc_ab_since && jr_ms_now() - s_nc_ab_since >= (unsigned long long)nc_ab_s() * 1000ull) {
            s_nc_verified_new = 1; s_nc_last_unverified_ms = 0;   /* the A/B's emulated half is over */
        }
        if (s_nc_noretake || !s_nc_verified_new || guard != s_nc_guard || jr_ms_now() - s_nc_last_unverified_ms < 3000) return 0;
        pthread_mutex_lock(&s_nc_mu);
        if (s_nc_state < 0 && s_nc_verified_new) {
            s_nc_verified_new = 0; s_nc_greq = s_nc_gpass = 0; s_nc_state = 1;
            pthread_t th; if (pthread_create(&th, NULL, nc_interp_main, NULL) == 0) pthread_detach(th);
            nc_learn_set(0);
            fprintf(stderr, "[nchain] shapes verified: taking the chain over again\n");
        }
        if (s_nc_state != 1) { pthread_mutex_unlock(&s_nc_mu); return 0; }
        s_nc_greq++;
        pthread_cond_broadcast(&s_nc_lap_cv);
        pthread_mutex_unlock(&s_nc_mu);
        return 1;
    }
    if (s_nc_state == 2 && pthread_equal(pthread_self(), s_nc_hb_thread)) return 0;   /* the hand-back's own notify */
    if (s_nc_state == 0) {
        /* (2026-12-03) the takeover waits for the title's 2nd notify: the first lap is the emulated chain's. On
         * Linux and Wine the first notify always came before any SPURS SPU context existed, so the runner took
         * over at the 2nd; on Windows the contexts were up first and it took over at the very first notify,
         * before the emulated kernel had ever run the chain -- it then stopped after 221 laps at boot.
         * DS_NATIVE_CHAIN_FIRST=1 (test): take over at the first notify, waiting for a SPURS context. */
        static int seen;
        static int first = -1; if (first < 0) { const char* e = getenv("DS_NATIVE_CHAIN_FIRST"); first = e && *e == '1'; }
        if (first) { for (int i = 0; i < 4000 && !spu_coh_ctx_count(); i++) usleep(500); }
        else if (++seen < 2) return 0;
        pthread_mutex_lock(&s_nc_mu);
        if (s_nc_state == 0 && nc_start(guard)) s_nc_state = 1;
        pthread_mutex_unlock(&s_nc_mu);
        if (s_nc_state != 1) return 0;
    }
    if (guard != s_nc_guard) return 0;
    pthread_mutex_lock(&s_nc_mu);
    while (s_nc_state == 2) pthread_cond_wait(&s_nc_hb_cv, &s_nc_mu);     /* a hand-back under way */
    if (s_nc_state != 1) { pthread_mutex_unlock(&s_nc_mu); return 0; }   /* handed back */
    s_nc_greq++;
    pthread_cond_broadcast(&s_nc_lap_cv);
    pthread_mutex_unlock(&s_nc_mu);
    return 1;    /* the guard stays armed: the emulated chain parks at it, the interpreter passes it */
}
/* (Dead Souls) DS_NATIVE_CHAIN=1, chain emulated: a job entry (r3 = the context at 0x4940, r4 = a descriptor copy
 * at 0x3F400..0x3F700) of a shape not verified yet runs in the shadow first, then for real, then they are compared.
 * Without PS3_JOBSTAT: its per-branch job-head search stalls the game. -1 = not a job entry this handles. */
static _Thread_local int t_nl_active;
int spu_njob_shadow_on(void);
int spu_njob_live_run(spu_context* real, uint32_t entry_pc);
int spu_njob_shadow_run(spu_context* real);
void spu_njob_shadow_compare(void);   /* spu_njobs.c */
/* (Dead Souls 2026-12-01) the job census (DS_JOB_CENSUS=1, or with DS_NATIVE_CHAIN=1): per job binary, how many
 * jobs ran and their time, emulated (here) or native (the runner's workers); every 5 s. No g_spu_jobrec_mode. */
static const uint32_t s_cs_bin[6] = { 0x01254500u, 0x01275A00u, 0x01241400u, 0x01252680u, 0x0125DA80u, 0x01265180u };
static const char* const s_cs_nm[7] = { "dsja", "dsjb", "dsjc", "dsjd", "dsje", "dsjf", "other" };
static _Atomic unsigned long s_cs_n[7], s_cs_ns[7], s_cs_nat_n[7], s_cs_nat_ns[7];
static void cs_note(uint32_t bea, uint64_t ns, int native)
{
    int k = 0; while (k < 6 && s_cs_bin[k] != bea) k++;
    if (native) { s_cs_nat_n[k]++; s_cs_nat_ns[k] += ns; } else { s_cs_n[k]++; s_cs_ns[k] += ns; }
    static unsigned long long t0; const unsigned long long now = jr_ms_now(); unsigned long long z = 0;
    if (!t0) __atomic_compare_exchange_n(&t0, &z, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    unsigned long long was = t0;
    if (now - was >= 5000 && __atomic_compare_exchange_n(&t0, &was, now, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        char b[900]; int o = snprintf(b, sizeof b, "[census] %.1f s:", (now - was) / 1000.0);
        for (int i = 0; i < 7; i++) {
            const unsigned long n = s_cs_n[i], nn = s_cs_nat_n[i];
            if (!n && !nn) continue;
            o += snprintf(b + o, sizeof b - o, " %s %lu jobs %.1f ms/s (%.1f us)", s_cs_nm[i], n + nn,
                          (s_cs_ns[i] + s_cs_nat_ns[i]) / 1e6 / ((now - was) / 1000.0), (s_cs_ns[i] + s_cs_nat_ns[i]) / 1e3 / (n + nn));
            if (nn) o += snprintf(b + o, sizeof b - o, "[%lu native]", nn);
            o += snprintf(b + o, sizeof b - o, ";");
            s_cs_n[i] = s_cs_ns[i] = s_cs_nat_n[i] = s_cs_nat_ns[i] = 0;
        }
        fprintf(stderr, "%s\n", b);
    }
}
static int nc_learn_hook(spu_context* ctx)
{
    if (ctx->gpr[3]._u32[0] != 0x4940u) return -1;
    const uint32_t r4 = ctx->gpr[4]._u32[0];
    if (r4 < 0x3F400u || r4 > 0x3F700u || (r4 & 0xFFu)) return -1;
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    if (pc < 0x4C00u || t_nl_active || ctx->irq_saved || ctx->tramp_fn) return -1;
    if (!s_cs_on && (s_nc_state == 1 || s_nc_state == 2)) return -1;
    const uint32_t ret = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    t_nl_active = 1;
    const uint32_t dea = jr_lsw(ctx, 0x4940u + 0x2C), bea = dea >= 0x10000u ? env_be(dea + 4) : 0;
    {   /* DS_NATIVE_JOBS=1: the native job in place of the emulated one, on this context */
        const uint64_t q0 = jr_qpc();
        if (spu_njob_live_run(ctx, pc)) {
            if (s_cs_on) cs_note(bea, jr_ns(jr_qpc() - q0), 1);
            ctx->pc = ret;
            t_nl_active = 0;
            return 1;
        }
    }
    const int sh = jr_ds_shadow_run(ctx, 0, pc, ret);
    const int ns = spu_njob_shadow_run(ctx);           /* the native job, its writes captured (DS_NATIVE_SHADOW=1) */
    if (!sh && !ns && !s_cs_on) { t_nl_active = 0; return -1; }
    const uint64_t q0 = jr_qpc();
    jr_call_job(ctx, ret);
    if (s_cs_on) cs_note(bea, jr_ns(jr_qpc() - q0), 0);
    if (sh) jr_ds_shadow_compare();
    if (ns) spu_njob_shadow_compare();
    t_nl_active = 0;
    return 1;
}
/* (Dead Souls 2026-12-01) DS_TASK_CENSUS=1: which SPURS kernel services each task calls -- an indirect branch
 * from a task image (code at 0x3000, identified by its head against the EBOOT's 10 task images) to below 0x3000,
 * the target found in the service table the kernel points at from LS 0x2FB8. Every 10 s: task, entry, count. */
static int s_tc_on = -1;
static const uint32_t s_tc_img[10] = { 0x01266F00u, 0x01268700u, 0x01268E80u, 0x0126A580u, 0x01273300u,
                                       0x01274200u, 0x0127C780u, 0x012A4980u, 0x012CED00u, 0x012D9780u };
static _Atomic unsigned long s_tc_n[10][96], s_tc_other[10];
static void task_census(spu_context* ctx)
{
    const uint32_t pc = ctx->pc & SPU_LS_MASK, link = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    if (pc >= 0x3000u || link < 0x3000u) return;
    int k = 0;
    for (; k < 10; k++) {
        const uint32_t va = s_tc_img[k] + (k == 6 ? 0 : 0);   /* the ELF's first PT_LOAD is its code */
        (void)va;
        if (!memcmp(ctx->ls + 0x3000u, vm_base + s_tc_img[k] + 0x100u, 16)) break;   /* ELF header + phdrs: code at file 0x100 */
    }
    if (k == 10) return;
    const uint32_t tab = jr_lsw(ctx, 0x2FB8u);
    int e = -1;
    if (tab && tab < 0x3FF00u) for (int j = 0; j < 96; j++) if ((jr_lsw(ctx, tab + 4u * j) & SPU_LS_MASK) == pc) { e = j; break; }
    if (e >= 0) s_tc_n[k][e]++; else s_tc_other[k]++;
    static unsigned long long t0; const unsigned long long now = jr_ms_now();
    if (!t0) t0 = now;
    if (now - t0 >= 10000) { t0 = now;
        for (int a = 0; a < 10; a++) {
            char b[700]; int o = 0;
            for (int j = 0; j < 96; j++) if (s_tc_n[a][j]) o += snprintf(b + o, sizeof b - o, " +0x%X:%lu", 4 * j, (unsigned long)s_tc_n[a][j]);
            if (o || s_tc_other[a]) fprintf(stderr, "[task-census] image %d (%08X): table entries%s; other targets %lu\n", a, s_tc_img[a], o ? b : " -", (unsigned long)s_tc_other[a]);
        } }
}
int spu_jobrec_job_call(spu_context* ctx)
{
    if (t_sh_on) return 0;   /* (Dead Souls) the shadow run's own branches */
    if (__builtin_expect(s_tc_on, 0)) { if (s_tc_on < 0) { const char* e = getenv("DS_TASK_CENSUS"); s_tc_on = e && *e == '1'; } if (s_tc_on > 0) task_census(ctx); }
    const int mode = g_spu_jobrec_mode;
    if (g_spu_jobrec_learn) { const int r = nc_learn_hook(ctx); if (r >= 0) return r; }
    if (s_fn_ib && (mode & (SPU_JOBREC_RECORD | SPU_JOBREC_REPLAY | SPU_JOBREC_IBSEG))) {
        /* (Dead Souls) every indirect branch closes an open "-*" segment of this context and may open one */
        const uint32_t tgt = ctx->pc & SPU_LS_MASK & ~3u;
        jr_tls* tr = t_jr;
        if (tr && tr->replaying && tr->ctx == ctx && tr->seg_entry_skip) {
            tr->seg_entry_skip = 0;                  /* the replay's own dispatch of the segment's start */
        } else if (tr && tr->replaying && tr->ctx == ctx && tr->seg_end == 0xFFFFFFFEu &&
                   (ctx->gpr[0]._u32[0] & SPU_LS_MASK & ~3u) == tr->seg_link_end && tgt != tr->seg_link_end) {
            spu_jobrec_fn_call(ctx, tr->seg_img, tgt);   /* a dispatcher call: always the segment's end */
        } else if (tr && tr->replaying && tr->ctx == ctx && tr->seg_end >= 0xFFFFFFFEu && tr->seg_nrets) {
            /* a return the live run made natively (a C return up the callers' frames): the next link of the
             * chain the replay started on, or a later one */
            int hit = -1;
            for (uint32_t j = tr->seg_ret_i; j < tr->seg_nrets; j++) if (tr->seg_rets[j] == tgt) { hit = (int)j; break; }
            if (hit >= 0) tr->seg_ret_i = (uint32_t)hit + 1;
            else for (int k = 0; k < s_fn_n; k++)
                if (s_fn[k].end >= 0xFFFFFFFEu) { spu_jobrec_fn_call(ctx, s_fn[k].img, tgt); break; }
        } else
            for (int k = 0; k < s_fn_n; k++)
                if (s_fn[k].end >= 0xFFFFFFFEu) { spu_jobrec_fn_call(ctx, s_fn[k].img, tgt); break; }
    }
    if (__builtin_expect(mode & SPU_JOBREC_TRACE, 0)) {   /* the branch's target is in pc; its link in r0 */
        const int was = gst_img_of(ctx) == s_gst_img;     /* judged at the target: entering or inside */
        if ((was || gst_mine(ctx)) && s_gst_f && !t_gst_skip) {
            /* payload: r80 (the gs_task dispatcher's current object) and the 64-byte record there, as the
             * call finds it (tools/gs_task/gslife.py follows each object through its states) */
            uint8_t pl[4 + 64];
            const uint32_t o80 = ctx->gpr[80]._u32[0] & SPU_LS_MASK & ~15u;
            memcpy(pl, &o80, 4);
            if (o80 + 64u <= SPU_LS_SIZE) memcpy(pl + 4, ctx->ls + o80, 64); else memset(pl + 4, 0, 64);
            gst_write(ctx, GST_IB, 0, ctx->pc & SPU_LS_MASK, ctx->gpr[0]._u32[0] & SPU_LS_MASK, ctx->gpr[3]._u32[0], pl, sizeof pl);
        }
    }
    if (!(mode & (SPU_JOBREC_RECORD | SPU_JOBREC_STATS))) return 0;
    /* (Dead Souls) only the PS3_JOBREC_FN functions wanted: the job-head search on every indirect
     * branch (up to 18 memcmps, the SPUs' hottest dispatch) slowed them until the game stalled */
    if (s_ds) {
        if (s_ds_raw_wanted < 0) {
            int w = getenv("PS3_JOBSTAT") != NULL;
            for (int i = 161; i <= 166; i++) w |= s_want[i];
            s_ds_raw_wanted = w;
        }
        if (!s_ds_raw_wanted) return 0;
    }
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    uint32_t ret = s_ret_pc;
    int ds_img = 0;
    if (s_ds) {
        ds_img = jr_ds_job_at(ctx, pc);
        if (!ds_img) return 0;
        { static int chk = -1; if (__builtin_expect(chk < 0, 0)) chk = getenv("DS_JOBENV_CHECK") ? 1 : 0;
          if (chk) jr_ds_jobenv_check(ctx, ds_img, pc); }
        /* (Dead Souls) a job of a module not being recorded runs untouched: wrapping every job call
         * for the statistics alone stalled the game for seconds at a time (2026-11-27) */
        if (!s_want[ds_img] && !s_ds_raw_wanted) return 0;
        ret = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
        if (jr_tls_get()->active) return 0;   /* the wrapper's own entry dispatch / a nested branch */
    } else
    if ((ctx->gpr[0]._u32[0] & SPU_LS_MASK) != s_ret_pc || ctx->resident_ovl < 200 ||
        ctx->resident_ovl >= JR_MAX_OVL || pc < 0x4000u)
        return 0;
    /* an iret dispatch (irq_saved until its restore) is never a job call */
    if (ctx->irq_saved || ctx->ls != ctx->ls_store || ctx->tramp_fn) return 0;
    jr_tls* t = jr_tls_get();
    if (t->active) {
        if (t->ctx != ctx) { __atomic_add_fetch(&s_skipped_nested, 1, __ATOMIC_RELAXED); return 0; }
        /* An indirect branch inside the open job (a job may branch through a
         * register before it has changed r0) -- or the wrapper's own entry
         * dispatch. Only a call below the open job's depth means that job was
         * unwound without coming back (halts and restarts also say so through
         * spu_jobrec_unwound). */
        if (ctx->host_depth >= t->depth0) return 0;
        __atomic_add_fetch(&s_aborted, 1, __ATOMIC_RELAXED);
        t->active = 0;
    }
    const int ovl = s_ds ? ds_img : ctx->resident_ovl;
    t_jr_ret = ret;
    const uint64_t now_ms = jr_ms_now();
    int rec = 0;
    if ((mode & SPU_JOBREC_RECORD) && s_want[ovl] && now_ms >= s_after_ms && !s_rec_closed &&
        (s_max <= 0 || s_recorded[ovl] < s_max)) {
        const long n = __atomic_fetch_add(&s_seen[ovl], 1, __ATOMIC_RELAXED);
        if (n % s_every == 0 &&
            (!s_gap_ms || now_ms - (uint64_t)s_last_rec_ms[ovl] >= s_gap_ms || !s_last_rec_ms[ovl])) {
            s_last_rec_ms[ovl] = (long long)now_ms;
            rec = 1;
        }
    }
    t->active = 1; t->ctx = ctx; t->recording = rec; t->replaying = 0; t->depth0 = ctx->host_depth; t->skip = 0;
    uint64_t r0 = 0, r1 = 0;
    if (rec) { r0 = jr_qpc(); jr_rec_begin(t, ctx); r1 = jr_qpc(); }
    const int sh_ran = ds_img ? jr_ds_shadow_run(ctx, ds_img, pc, ret) : 0;
    const uint64_t q0 = jr_qpc();
    jr_call_job(ctx, ret);
    const uint64_t q1 = jr_qpc();
    if (sh_ran) jr_ds_shadow_compare();
    const uint64_t ns = jr_ns(q1 - q0);
    if (PS3_FT_ON() && ns >= ps3_ft_min_ns())   /* PS3_FTRACE + PS3_JOBSTAT: the job timeline */
        ps3_ft_span(PS3_FT_SPU_JOB, ctx->spu_id, (uint32_t)ovl, pc, jr_ns(q0), jr_ns(q1));
    if (rec && t->active) {
        const uint64_t w0 = jr_qpc();
        jr_rec_end(t, ctx, ovl, pc, ns, now_ms);
        __atomic_add_fetch(&s_rec_ns, (long long)jr_ns(jr_qpc() - w0 + (r1 - r0)), __ATOMIC_RELAXED);
    }
    t->active = 0; t->recording = 0;
    __atomic_add_fetch(&s_calls[ovl], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_ns[ovl], (long long)ns, __ATOMIC_RELAXED);
    if ((long long)ns > s_max_ns[ovl]) s_max_ns[ovl] = (long long)ns;
    const long long last = s_last_stat_ms;
    if (now_ms - (uint64_t)last >= (uint64_t)s_stat_sec * 1000u &&
        __atomic_compare_exchange_n(&s_last_stat_ms, (long long*)&last, (long long)now_ms, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        jr_stat_print(now_ms);
    return 1;
}

/* (Dead Souls) PS3_JOBREC_FN: a call of a listed lifted function, from its entry check (probe
 * build). The call is run here -- dispatched from its entry (ctx->pc = addr) and drained until it
 * returns to the caller's link register -- recorded like a job; 1 = done, the entry check returns. */
static __attribute__((noreturn)) void jr_fail(jr_tls* t, const char* fmt, ...);
static void jr_seg_close(jr_tls* t)
{
    t->active = 0; t->recording = 0; t->seg_end = 0;
    if (g_spu_jobrec_fn_armed && __atomic_sub_fetch(&s_fn_active, 1, __ATOMIC_ACQ_REL) == 0)
        __atomic_and_fetch(&g_spu_jobrec_mode, SPU_JOBREC_IBSEG | SPU_JOBREC_TRACE, __ATOMIC_ACQ_REL);   /* the hooks off again (but a window's) */
}

int spu_jobrec_fn_call(spu_context* ctx, int img, uint32_t addr)
{
    const int mode = g_spu_jobrec_fn_armed ? s_fn_mode : g_spu_jobrec_mode;
    if (!s_fn_n) return 0;
    /* (Dead Souls) SEGMENTS, <img>:<start>-<end>: a SPURS task's work from the entry of <start> to the
     * entry of <end> -- the call that gives the SPU back to the kernel, which switches tasks there and
     * resumes this one later on another host stack, so <start> never returns to a wrapper. Nothing is
     * wrapped: <start>'s entry opens the record and the hooks, <end>'s entry closes them, and the task
     * goes on untouched. A replay dispatches <start> and is stopped (spu_halt) at <end>'s entry. */
    { jr_tls* t0 = t_jr;
      if (t0 && t0->active && t0->ctx == ctx && t0->seg_end && img == t0->seg_img) t0->seg_last[t0->seg_nlast++ & 7] = addr;
      if (t0 && t0->active && t0->ctx == ctx && t0->seg_end &&
          (t0->seg_end == 0xFFFFFFFFu ||
           (t0->seg_end == 0xFFFFFFFEu && (ctx->gpr[0]._u32[0] & SPU_LS_MASK & ~3u) == t0->seg_link_end && addr != t0->seg_link_end) ||
           (t0->seg_end != 0xFFFFFFFEu && img == t0->seg_img && (addr == t0->seg_ends[0] || addr == t0->seg_ends[1] || addr == t0->seg_ends[2] || addr == t0->seg_ends[3])))) {
          if (t0->replaying && addr != t0->f->h->ret_pc) jr_fail(t0, "segment ended at 0x%X, recorded at 0x%X", addr, t0->f->h->ret_pc);
          if (t0->replaying) { t0->done = 1; spu_halt(ctx); }                    /* replay: stop here */
          if (t0->recording) {
              t_jr_ret = addr;                                                   /* the replay's stop point */
              const uint64_t ns = jr_ns(jr_qpc() - t0->seg_q0);
              const uint64_t w0 = jr_qpc();
              jr_rec_end(t0, ctx, img, t0->seg_start, ns, t0->seg_ms);
              __atomic_add_fetch(&s_rec_ns, (long long)jr_ns(jr_qpc() - w0), __ATOMIC_RELAXED);
          }
          jr_seg_close(t0);
          return 0;
      } }
    if (!(mode & (SPU_JOBREC_RECORD | SPU_JOBREC_STATS))) return 0;
    int k = 0;
    for (; k < s_fn_n; k++) {
        if (s_fn[k].img != img) continue;
        if (s_fn[k].addr == addr) break;
        if (s_fn[k].any_start && s_fn[k].link_end && (ctx->gpr[0]._u32[0] & SPU_LS_MASK & ~3u) == s_fn[k].link_end &&
            addr != s_fn[k].link_end && gst_img_of(ctx) == img) break;   /* a dispatcher call into the image */
    }
    if (k == s_fn_n) return 0;
    if (ctx->irq_saved || ctx->ls != ctx->ls_store || ctx->tramp_fn) return 0;
    jr_tls* t = jr_tls_get();
    if (t->active) return 0;                  /* the wrapper's own dispatch of the function, or inside another record */
    const int ovl = img;   /* the lifted image (a task runs in the SPURS kernel's context) */
    const uint32_t ret = ctx->gpr[0]._u32[0] & SPU_LS_MASK;
    t_jr_ret = ret;
    const uint64_t now_ms = jr_ms_now();
    /* PS3_JOBREC_TRIGGER=<file>: no recording until that file exists (looked for every 100 ms; removed
     * when found) -- start it from outside with the player where the load is */
    { static int trig = -1; static char tpath[1024]; static uint64_t next_ms;
      if (trig < 0) { const char* te = getenv("PS3_JOBREC_TRIGGER"); trig = te && *te; if (trig) snprintf(tpath, sizeof tpath, "%s", te); }
      if (trig == 1) {
          if (now_ms < next_ms) goto jr_fn_norec;
          next_ms = now_ms + 100;
          FILE* tf = fopen(tpath, "r");
          if (!tf) goto jr_fn_norec;
          fclose(tf); remove(tpath); trig = 2;
          fprintf(stderr, "[jobrec] triggered: recording from now (%s)\n", tpath);
      } }
    int rec = 0;
    if (s_ib_per > 0 && s_fn[k].any_start) {
        uint16_t* c = &s_ib_per_n[(addr & SPU_LS_MASK) >> 2];
        if (*c >= s_ib_per) goto jr_fn_norec;
        (*c)++;
    }
    if ((mode & SPU_JOBREC_RECORD) && now_ms >= s_after_ms && (s_max <= 0 || s_recorded[ovl] < s_max)) {
        const long n = __atomic_fetch_add(&s_seen[ovl], 1, __ATOMIC_RELAXED);
        if (n % s_every == 0 &&
            (!s_gap_ms || now_ms - (uint64_t)s_last_rec_ms[ovl] >= s_gap_ms || !s_last_rec_ms[ovl])) {
            s_last_rec_ms[ovl] = (long long)now_ms;
            rec = 1;
        }
    }
    if (0) { jr_fn_norec: rec = 0; }
    /* a call that is not recorded runs untouched: the wrapper is not free for a SPURS task, which can
     * yield inside the function (the kernel switches tasks under it) -- wrapping every call, armed but
     * not triggered, stalled the game for seconds at a time (7.6 fps) */
    if (!rec) return 0;
    if (s_fn[k].end) {                        /* a segment: open it and let the task run on */
        ctx->pc = addr;                       /* the replay dispatches from here */
        if (g_spu_jobrec_fn_armed && __atomic_add_fetch(&s_fn_active, 1, __ATOMIC_ACQ_REL) == 1)
            __atomic_or_fetch(&g_spu_jobrec_mode, s_fn_mode, __ATOMIC_ACQ_REL);
        t->active = 1; t->ctx = ctx; t->recording = 1; t->replaying = 0; t->depth0 = ctx->host_depth; t->skip = 0;
        t->seg_end = s_fn[k].end; t->seg_img = img; t->seg_start = addr; t->seg_ms = now_ms; t->seg_nlast = 0;
        t->seg_link_end = s_fn[k].link_end;
        memcpy(t->seg_ends, s_fn[k].ends, sizeof t->seg_ends);
        jr_rec_begin(t, ctx);
        t->seg_q0 = jr_qpc();
        { static int n; if (n++ < 6) fprintf(stderr, "[jobrec] segment %d:0x%X opened (spu %X, depth %u, lr 0x%05X)\n", img, addr, ctx->spu_id, ctx->host_depth, ctx->gpr[0]._u32[0] & SPU_LS_MASK); }
        return 0;
    }
    ctx->pc = addr;                           /* the replay dispatches from here, as the wrapper does now */
    if (g_spu_jobrec_fn_armed && __atomic_add_fetch(&s_fn_active, 1, __ATOMIC_ACQ_REL) == 1)
        __atomic_store_n(&g_spu_jobrec_mode, s_fn_mode, __ATOMIC_RELEASE);   /* the hooks on */
    t->active = 1; t->ctx = ctx; t->recording = rec; t->replaying = 0; t->depth0 = ctx->host_depth; t->skip = 0;
    uint64_t r0 = 0, r1 = 0;
    if (rec) { r0 = jr_qpc(); jr_rec_begin(t, ctx); r1 = jr_qpc(); }
    const uint64_t q0 = jr_qpc();
    jr_call_job(ctx, ret);
    const uint64_t ns = jr_ns(jr_qpc() - q0);
    if (rec && t->active) {
        const uint64_t w0 = jr_qpc();
        jr_rec_end(t, ctx, ovl, addr, ns, now_ms);
        __atomic_add_fetch(&s_rec_ns, (long long)jr_ns(jr_qpc() - w0 + (r1 - r0)), __ATOMIC_RELAXED);
    }
    t->active = 0; t->recording = 0;
    if (g_spu_jobrec_fn_armed && __atomic_sub_fetch(&s_fn_active, 1, __ATOMIC_ACQ_REL) == 0)
        __atomic_store_n(&g_spu_jobrec_mode, 0, __ATOMIC_RELEASE);           /* the hooks off again */
    __atomic_add_fetch(&s_calls[ovl], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_ns[ovl], (long long)ns, __ATOMIC_RELAXED);
    if ((long long)ns > s_max_ns[ovl]) s_max_ns[ovl] = (long long)ns;
    return 1;
}

void spu_jobrec_unwound(spu_context* ctx)
{
    jr_tls* t = t_jr;
    if (t && t->active && t->ctx == ctx) {
        t->skip = 0;   /* an unwind out of a bypassed call (a stop that exits) */
        if (t->seg_end && !t->replaying) {    /* (Dead Souls) a segment cut short: dropped, the hooks off */
            { static int n; if (n++ < 6) {
                fprintf(stderr, "[jobrec] segment 0x%X unwound before 0x%X (pc 0x%05X, lr 0x%05X); last entries:", t->seg_start, t->seg_end, ctx->pc & SPU_LS_MASK, ctx->gpr[0]._u32[0] & SPU_LS_MASK);
                for (uint32_t q = t->seg_nlast > 8 ? t->seg_nlast - 8 : 0; q < t->seg_nlast; q++) fprintf(stderr, " 0x%X", t->seg_last[q & 7]);
                fprintf(stderr, "\n"); } }
            __atomic_add_fetch(&s_aborted, 1, __ATOMIC_RELAXED);
            jr_seg_close(t);
            return;
        }
        if (t->recording) __atomic_add_fetch(&s_aborted, 1, __ATOMIC_RELAXED);
        if (!t->replaying) t->active = 0;
    }
}

/* ------------------------------------------------------------------------- */
/* Replay: matching                                                          */
/* ------------------------------------------------------------------------- */
static __attribute__((noreturn)) void jr_fail(jr_tls* t, const char* fmt, ...);

static void jr_vfail(jr_tls* t, const char* fmt, va_list ap)
{
    if (!t->failed) {
        int s = t->ctx->irq_saved ? 1 : 0;
        int n = snprintf(t->why, sizeof t->why, "[stream %d op %u, pc 0x%05X] ", s, t->cur[s],
                         (uint32_t)t->ctx->pc & SPU_LS_MASK);
        vsnprintf(t->why + n, sizeof t->why - (size_t)n, fmt, ap);
        t->failed = 1;
    }
}

static void jr_fail(jr_tls* t, const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt); jr_vfail(t, fmt, ap); va_end(ap);
    t->ctx->status = SPU_STATUS_STOPPED_BY_HALT;
    spu_halt(t->ctx);
    for (;;) abort();   /* spu_halt returns only when no landing pad is armed */
}

/* (Dead Souls) PS3_JOBREPLAY_OUTPUTS=1: a replay judged by what it PRODUCES, not by its operation stream --
 * for a rewrite that no longer speaks the DMA protocol (tools/gs_task/REWRITE_PLAN.md). Guest memory is primed
 * with the recorded GET bytes and atomic lines (spu_native_replay_begin's priming); DMA and the MFC
 * channels execute for real against it; atomics and every channel whose value comes from outside are still
 * served from the recording (the stream skips the protocol events). At the end: the final image of every
 * byte the recording PUT to main memory (or stored by a successful PUTLLC), the local store, the registers. */
static int s_outputs = -1;
static int jr_outputs(void)
{
    if (__builtin_expect(s_outputs < 0, 0)) { const char* e = getenv("PS3_JOBREPLAY_OUTPUTS"); s_outputs = e && *e == '1'; }
    return s_outputs;
}
static int jr_protocol_ev(const jr_ev* e)
{
    if (e->type == EV_DMA) return 1;
    if (e->type == EV_WRCH) return (e->ch >= 16 && e->ch <= 23) || e->ch == 26;            /* MFC_LSA..MFC_WrTagUpdate, ListStallAck */
    if (e->type == EV_RDCH) return e->ch == 24 || e->ch == 25 || e->ch == 27;               /* RdTagStat, RdListStallStat, RdAtomicStat */
    if (e->type == EV_RCHCNT) return e->ch >= 16 && e->ch <= 27;
    return 0;
}
static int jr_protocol_op(int type, uint32_t ch)
{
    jr_ev e; memset(&e, 0, sizeof e); e.type = (uint8_t)type; e.ch = (uint16_t)ch; return jr_protocol_ev(&e);
}
static void jr_skip_protocol(jr_tls* t, int s)
{
    while (t->cur[s] < t->f->ns[s] && jr_protocol_ev(&t->f->ev[t->f->sidx[s][t->cur[s]]])) t->cur[s]++;
}

static const jr_ev* jr_next(jr_tls* t, int type, uint32_t ch)
{
    const int s = t->ctx->irq_saved ? 1 : 0;
    if (t->replaying && jr_outputs()) jr_skip_protocol(t, s);
    if (t->cur[s] >= t->f->ns[s])
        jr_fail(t, "extra %s ch/cmd 0x%X: the recording's stream %d has no more operations",
                s_ev_name[type], ch, s);
    const jr_ev* e = &t->f->ev[t->f->sidx[s][t->cur[s]]];
    if (e->type != type || e->ch != ch)
        jr_fail(t, "operation differs: replay %s 0x%X, recording %s 0x%X (a=0x%X b=0x%X)",
                s_ev_name[type], ch, s_ev_name[e->type < 8 ? e->type : 0], e->ch, e->a, e->b);
    t->cur[s]++;
    return e;
}

/* Channels whose value comes from outside the SPU: served from the recording. */
static int jr_served_rdch(uint32_t ch)
{
    return ch == SPU_RdEventStat || ch == SPU_RdSigNotify1 || ch == SPU_RdSigNotify2 ||
           ch == SPU_RdDec || ch == SPU_RdInMbox;
}
static int jr_served_rchcnt(uint32_t ch)
{
    return ch == SPU_RdEventStat || ch == SPU_RdSigNotify1 || ch == SPU_RdSigNotify2 ||
           ch == SPU_WrOutMbox || ch == SPU_RdInMbox || ch == SPU_WrOutIntrMbox;
}
/* Event bits the SPU raises itself (tag-status update, DMA-list stall-and-notify);
 * the rest (lock-line reservation lost) arrive from other processors. */
#define JR_EV_INTERNAL 0x3u

/* ------------------------------------------------------------------------- */
/* The hooks                                                                 */
/* ------------------------------------------------------------------------- */
int spu_jobrec_rdch(spu_context* ctx, uint32_t ch, uint32_t* out)
{
    { jr_tls* t0 = jr_on(ctx); if (t0 && t0->replaying && jr_outputs() && jr_protocol_op(EV_RDCH, ch)) return 0; }
    if (__builtin_expect(gst_mine(ctx), 0) && !jr_on(ctx)) {
        t_gst_skip = 1; const u128 v = spu_rdch(ctx, ch); t_gst_skip = 0;
        gst_write(ctx, GST_RDCH, ch, v._u32[0], 0, 0, NULL, 0);
        *out = v._u32[0]; return 1;
    }
    jr_tls* t = jr_on(ctx);
    if (!t) return 0;
    if (t->skip & JR_SKIP_RDCH) { t->skip &= ~(unsigned)JR_SKIP_RDCH; return 0; }   /* the recorder's own call */
    if (t->recording) {
        const uint32_t v = spu_rdch_raw(ctx, ch);
        jr_ev* e = jr_push(t, EV_RDCH, ch, NULL, 0);
        if (e) { e->a = v; e->b = spu_ev_get(ctx); }
        *out = v;
        return 1;
    }
    const jr_ev* e = jr_next(t, EV_RDCH, ch);
    if (jr_served_rdch(ch)) {
        if (ch == SPU_RdEventStat) {
            const uint32_t mine = spu_ev_get(ctx);
            if ((mine ^ e->a) & JR_EV_INTERNAL)
                jr_fail(t, "rdch SPU_RdEventStat: own event bits 0x%X, recording 0x%X", mine & JR_EV_INTERNAL,
                        e->a & JR_EV_INTERNAL);
            spu_ev_raise(ctx, e->a & ~JR_EV_INTERNAL);   /* what other processors had raised */
        }
        *out = e->a;
        return 1;
    }
    const uint32_t v = spu_rdch_raw(ctx, ch);
    if (v != e->a) jr_fail(t, "rdch ch%u = 0x%08X, recording 0x%08X", ch, v, e->a);
    *out = v;
    return 1;
}

int spu_jobrec_rchcnt(spu_context* ctx, uint32_t ch, uint32_t* out)
{
    { jr_tls* t0 = jr_on(ctx); if (t0 && t0->replaying && jr_outputs() && jr_protocol_op(EV_RCHCNT, ch)) return 0; }
    if (__builtin_expect(gst_mine(ctx), 0) && !jr_on(ctx)) {
        t_gst_skip = 1; const uint32_t v = spu_rchcnt(ctx, ch); t_gst_skip = 0;
        gst_write(ctx, GST_RCHCNT, ch, v, 0, 0, NULL, 0);
        *out = v; return 1;
    }
    jr_tls* t = jr_on(ctx);
    if (!t) return 0;
    if (t->skip & JR_SKIP_RCHCNT) { t->skip &= ~(unsigned)JR_SKIP_RCHCNT; return 0; }   /* the recorder's own call */
    if (t->recording) {
        const uint32_t v = spu_rchcnt_raw(ctx, ch);
        jr_ev* e = jr_push(t, EV_RCHCNT, ch, NULL, 0);
        if (e) { e->a = v; e->b = spu_ev_get(ctx); }
        *out = v;
        return 1;
    }
    const jr_ev* e = jr_next(t, EV_RCHCNT, ch);
    if (jr_served_rchcnt(ch)) {
        if (ch == SPU_RdEventStat) {
            spu_ev_raise(ctx, e->b & ~JR_EV_INTERNAL);
            const uint32_t mine = (spu_ev_get(ctx) & ctx->event_mask) != 0;
            if (mine != e->a)
                jr_fail(t, "rchcnt SPU_RdEventStat = %u, recording %u (events 0x%X mask 0x%X, recorded events 0x%X)",
                        mine, e->a, spu_ev_get(ctx), ctx->event_mask, e->b);
        }
        *out = e->a;
        return 1;
    }
    const uint32_t v = spu_rchcnt_raw(ctx, ch);
    if (v != e->a) jr_fail(t, "rchcnt ch%u = %u, recording %u", ch, v, e->a);
    *out = v;
    return 1;
}

int spu_jobrec_wrch(spu_context* ctx, uint32_t ch, uint32_t v)
{
    if (__builtin_expect(t_sh_on, 0) && ctx == t_sh_ctx && !(ch >= 16 && ch <= 23)) {   /* shadow: non-DMA channel writes, logged */
        static int n; if (n++ < 40) fprintf(stderr, "[shadow-ch] img %d wrch %u = %08X pc %05X\n", s_sh_img, ch, v, (unsigned)(ctx->pc & SPU_LS_MASK));
        if (ch == 28 || ch == 30) return 1;   /* the out mailboxes (the event to the PPU): swallowed, the real job sends it */
    }
    { jr_tls* t0 = jr_on(ctx); if (t0 && t0->replaying && jr_outputs() && jr_protocol_op(EV_WRCH, ch)) return 0; }
    if (__builtin_expect(gst_mine(ctx), 0)) gst_write(ctx, GST_WRCH, ch, v, 0, 0, NULL, 0);
    jr_tls* t = jr_on(ctx);
    if (!t) return 0;
    if (t->skip & JR_SKIP_WRCH) { t->skip &= ~(unsigned)JR_SKIP_WRCH; return 0; }   /* the recorder's own call */
    if (t->recording) {
        jr_ev* e = jr_push(t, EV_WRCH, ch, NULL, 0);
        if (e) e->a = v;
        spu_wrch_raw(ctx, ch, v);
        return 1;
    }
    const jr_ev* e = jr_next(t, EV_WRCH, ch);
    if (v != e->a) jr_fail(t, "wrch ch%u value 0x%08X, recording 0x%08X", ch, v, e->a);
    /* The interrupt mailbox goes to the PPU (an event queue push): nothing to deliver it to. */
    if (ch != SPU_WrOutIntrMbox) spu_wrch_raw(ctx, ch, v);
    return 1;
}

/* mfc_do_transfer_raw's early outs, so the replay knows whether the recorded
 * transfer reached its copy (and the overlay note that follows a GET's copy). */
static int jr_dma_copies(uint32_t lsa, uint64_t ea, uint32_t size, uint32_t cmd, int rc)
{
    static int s_lax = -1;
    if (s_lax < 0) s_lax = getenv("SPU_DMA_LAX") ? 1 : 0;
    if (rc != 0 || size == 0) return 0;
    if (!s_lax && ((size > 0x4000) || (size >= 16 && (size & 15)) || (((lsa ^ (uint32_t)ea) & 15) != 0) ||
                   (mfc_is_put(cmd) && (uint32_t)ea < 0x10000u)))
        return 0;
    return mfc_is_get(cmd) || mfc_is_put(cmd);
}

int spu_njob_watching(spu_context* c);
void spu_njob_real_put(spu_context* c, uint32_t ea, const uint8_t* src, uint32_t len, int atomic);   /* spu_njobs.c */
int spu_jobrec_dma(spu_context* ctx, uint32_t lsa, uint64_t ea, uint32_t size, uint32_t cmd, int* rc)
{
    if (__builtin_expect(t_sh_on, 0) && ctx == t_sh_ctx) return jr_sh_dma(ctx, lsa, ea, size, cmd, rc);
    if (__builtin_expect(g_spu_jobrec_learn, 0) && ((cmd & 0xF0u) == 0x20u || (cmd & 0xF0u) == 0x30u) && spu_njob_watching(ctx)) {
        const uint32_t l = lsa & SPU_LS_MASK;   /* the real job of a natively shadowed one: its write, as made */
        spu_njob_real_put(ctx, (uint32_t)ea, ctx->ls + l, size > SPU_LS_SIZE - l ? SPU_LS_SIZE - l : size, 0);
    }
    { jr_tls* t0 = jr_on(ctx); if (t0 && t0->replaying && jr_outputs()) return 0; }   /* executes against primed guest memory */
    if (__builtin_expect(gst_mine(ctx), 0)) {
        const uint32_t l = lsa & SPU_LS_MASK, n = size > SPU_LS_SIZE - l ? SPU_LS_SIZE - l : (size > 0x4000u ? 0x4000u : size);
        const int put = (cmd & 0xF0) == 0x20 || (cmd & 0xF0) == 0x30;   /* PUT* (0x2x), PUTR/list puts (0x3x) */
        const int get = (cmd & 0xF0) == 0x40;
        const void* src = put ? (const void*)&ctx->ls[l] : get ? (const void*)(vm_base + (uint32_t)ea) : NULL;
        gst_write(ctx, GST_DMA, cmd, l, (uint32_t)ea, size, src, src ? n : 0);
    }
    jr_tls* t = jr_on(ctx);
    if (!t) return 0;
    const uint32_t l = lsa & SPU_LS_MASK;
    const uint32_t n = size > SPU_LS_SIZE - l ? SPU_LS_SIZE - l : size;
    if (t->recording) {
        jr_ev* e;
        if (mfc_is_put(cmd)) {
            e = jr_push(t, EV_DMA, cmd & 0xFFFF, ctx->ls + l, n);
            *rc = mfc_do_transfer_raw(ctx, lsa, ea, size, cmd);
            t->n_put++; t->put_bytes += n;
        } else {
            *rc = mfc_do_transfer_raw(ctx, lsa, ea, size, cmd);
            const int copied = jr_dma_copies(lsa, ea, size, cmd, *rc);
            e = jr_push(t, EV_DMA, cmd & 0xFFFF, ctx->ls + l, copied ? n : 0);
            t->n_get++; t->get_bytes += n;
        }
        if (e) { e->a = lsa; e->b = (uint32_t)ea; e->c = size; e->d = (uint32_t)*rc; }
        return 1;
    }
    const jr_ev* e = jr_next(t, EV_DMA, cmd & 0xFFFF);
    if (e->a != lsa || e->b != (uint32_t)ea || e->c != size)
        jr_fail(t, "DMA cmd 0x%X request lsa=0x%05X ea=0x%08X size=0x%X, recording lsa=0x%05X ea=0x%08X size=0x%X",
                cmd, lsa, (uint32_t)ea, size, e->a, e->b, e->c);
    *rc = (int)e->d;
    if (mfc_is_put(cmd)) {
        const uint8_t* rec = t->f->data + e->off;
        if (e->len != n) jr_fail(t, "PUT size %u, recording %u", n, e->len);
        for (uint32_t i = 0; i < n; i++)
            if (ctx->ls[l + i] != rec[i])
                jr_fail(t, "PUT ea=0x%08X size=0x%X: byte +0x%X (LS 0x%05X) is %02X, recording %02X",
                        (uint32_t)ea, size, i, l + i, ctx->ls[l + i], rec[i]);
    } else if (e->len) {
        memcpy(ctx->ls + l, t->f->data + e->off, e->len);
        if (mfc_is_get(cmd))
            spu_overlay_note_get(ctx, (uint32_t)ea, ctx->ls + l, size);
    }
    return 1;
}

static int jr_is_atomic(uint32_t cmd)
{
    return cmd == MFC_GETLLAR_CMD || cmd == MFC_PUTLLC_CMD || cmd == MFC_PUTLLUC_CMD || cmd == MFC_PUTQLLUC_CMD;
}

/* payload: LS line before (128), LS line after (128), resv_line after (128), resv_word after (8) */
int spu_jobrec_atomic(spu_context* ctx, uint32_t cmd, int* handled)
{
    if (__builtin_expect(g_spu_jobrec_learn, 0) && (cmd == 0xB4 || cmd == 0xB0 || cmd == 0xB8) && spu_njob_watching(ctx))
        spu_njob_real_put(ctx, ctx->mfc_eal & ~127u, ctx->ls + (ctx->mfc_lsa & SPU_LS_MASK & ~127u), 128, 1);
    if (__builtin_expect(t_sh_on, 0) && ctx == t_sh_ctx) {   /* the shadow: reads pass, writes are faked */
        /* the shadow sees its own lock-line writes (a job taking work items from a shared counter: GETLLAR,
         * +1, PUTLLC, again): a GETLLAR of a line it wrote reads its own copy */
        if (cmd == 0xD0) {
            const uint32_t ea0 = ctx->mfc_eal & ~127u;
            for (int k = 0; k < s_sh_novl; k++) if (s_sh_ovl_ea[k] == ea0) {
                memcpy(ctx->ls + (ctx->mfc_lsa & SPU_LS_MASK & ~127u), s_sh_ovl[k], 128);
                ctx->atomic_stat = 4; *handled = 1; return 1; }
            return 0;
        }
        if (cmd != 0xB4 && cmd != 0xB0 && cmd != 0xB8) return 0;   /* only the lock-line writes are faked: GETLLAR and every other MFC command passing here (list DMA: GETL 0x44, PUTL...) run (2026-12-01: faking GETL failed dsje) */
        t_sh_atom++;
        /* which job, which line, what it would write: the first 40 of each (image, line) pair */
        { static struct { int img; uint32_t line; unsigned n; } seen[32]; static int ns;
          const uint32_t ea = ctx->mfc_eal & ~127u, lsa = ctx->mfc_lsa & SPU_LS_MASK & ~127u;
          int k = 0; for (; k < ns; k++) if (seen[k].img == s_sh_img && seen[k].line == ea) break;
          if (k == ns && ns < 32) { seen[ns].img = s_sh_img; seen[ns].line = ea; seen[ns].n = 0; ns++; }
          if (k < 32 && seen[k].n++ < 6) {
              char d[200]; int o = 0;
              for (int b = 0; b < 128 && o < 180; b += 4) {
                  uint32_t gv, lv; memcpy(&gv, vm_base + ea + b, 4); memcpy(&lv, ctx->ls + lsa + b, 4);
                  if (gv != lv) o += snprintf(d + o, sizeof d - o, " +%02X:%08X->%08X", b, __builtin_bswap32(gv), __builtin_bswap32(lv)); }
              fprintf(stderr, "[shadow-atomic] img %d cmd %02X line %08X pc %05X:%s\n", s_sh_img, cmd, ea, (unsigned)(ctx->pc & SPU_LS_MASK), o ? d : " (no change)");
          } }
        /* the line the job would have committed: compared like a PUT after the real job */
        { const uint32_t ea2 = ctx->mfc_eal & ~127u, lsa2 = ctx->mfc_lsa & SPU_LS_MASK & ~127u;
          int k = 0; for (; k < s_sh_novl; k++) if (s_sh_ovl_ea[k] == ea2) break;
          if (k < s_sh_novl) {   /* the line again: its last value is what is compared */
              memcpy(s_sh_ovl[k], ctx->ls + lsa2, 128);
              if (s_sh_ovl_cap[k] >= 0) memcpy(t_sh_buf + t_sh_off[s_sh_ovl_cap[k]], ctx->ls + lsa2, 128);
          } else if (t_sh_n < SH_MAXPUT && t_sh_used + 128u <= SH_BUF) {
              t_sh_ea[t_sh_n] = ea2; t_sh_sz[t_sh_n] = 128; t_sh_off[t_sh_n] = t_sh_used;
              memcpy(t_sh_buf + t_sh_used, ctx->ls + lsa2, 128); t_sh_used += 128;
              if (s_sh_novl < 32) { s_sh_ovl_ea[s_sh_novl] = ea2; memcpy(s_sh_ovl[s_sh_novl], ctx->ls + lsa2, 128); s_sh_ovl_cap[s_sh_novl] = (int)t_sh_n; s_sh_novl++; }
              t_sh_n++; } }
        ctx->atomic_stat = (cmd == 0xB4) ? 0 : 2; *handled = 1; return 1;
    }
    if (__builtin_expect(gst_mine(ctx), 0)) {
        const uint32_t ea = ctx->mfc_eal & ~127u;
        const int from_ls = cmd != 0xD0;   /* GETLLAR: the line in memory; PUTLLC/PUTLLUC/PUTQLLUC: the LS line */
        gst_write(ctx, GST_ATOM, cmd, ctx->mfc_lsa & SPU_LS_MASK & ~127u, ea, 0,
                  from_ls ? (const void*)&ctx->ls[ctx->mfc_lsa & SPU_LS_MASK & ~127u] : (const void*)(vm_base + ea), 128);
    }
    jr_tls* t = jr_on(ctx);
    if (!t) return 0;
    if (t->skip & JR_SKIP_ATOM) { t->skip &= ~(unsigned)JR_SKIP_ATOM; return 0; }   /* the recorder's own call */
    if (!jr_is_atomic(cmd)) { *handled = 0; return 1; }
    const uint32_t lsa = ctx->mfc_lsa & SPU_LS_MASK & ~127u;
    const uint32_t lin = ctx->mfc_lsa & SPU_LS_MASK;
    const uint32_t ea = ctx->mfc_eal & ~(uint32_t)(MFC_ATOMIC_LINE - 1);
    (void)lsa;
    if (t->recording) {
        uint8_t buf[392];
        memcpy(buf, ctx->ls + lin, 128);
        t->skip |= JR_SKIP_ATOM; *handled = spu_mfc_atomic_raw(ctx, cmd);
        memcpy(buf + 128, ctx->ls + lin, 128);
        memcpy(buf + 256, ctx->resv_line, 128);
        const uint64_t rw = SPU_RESV_LOAD(ctx);
        memcpy(buf + 384, &rw, 8);
        jr_ev* e = jr_push(t, EV_ATOM, cmd, buf, sizeof buf);
        if (e) { e->a = ctx->mfc_lsa; e->b = ea; e->c = ctx->atomic_stat; e->d = (uint32_t)*handled; }
        t->n_atom++;
        return 1;
    }
    const jr_ev* e = jr_next(t, EV_ATOM, cmd);
    if (e->a != ctx->mfc_lsa || e->b != ea)
        jr_fail(t, "atomic 0x%X lsa=0x%05X ea=0x%08X, recording lsa=0x%05X ea=0x%08X", cmd, ctx->mfc_lsa, ea, e->a, e->b);
    const uint8_t* p = t->f->data + e->off;
    if (cmd != MFC_GETLLAR_CMD)
        for (int i = 0; i < 128; i++)
            if (ctx->ls[lin + i] != p[i])
                jr_fail(t, "atomic 0x%X ea=0x%08X store data byte +0x%X is %02X, recording %02X",
                        cmd, ea, i, ctx->ls[lin + i], p[i]);
    memcpy(ctx->ls + lin, p + 128, 128);
    memcpy(ctx->resv_line, p + 256, 128);
    uint64_t rw; memcpy(&rw, p + 384, 8);
    ctx->resv_word = rw;
    ctx->atomic_stat = e->c;
    *handled = (int)e->d;
    return 1;
}

/* payload: status after, rcv_evt[4], rcv_evt_n, rcv_evt_i */
int spu_jobrec_stop(spu_context* ctx)
{
    if (__builtin_expect(t_sh_on, 0) && ctx == t_sh_ctx) {
        static int n; if (n++ < 40) fprintf(stderr, "[shadow-ch] img %d stop %08X pc %05X\n", s_sh_img, ctx->stop_code, (unsigned)(ctx->pc & SPU_LS_MASK)); }
    if (__builtin_expect(gst_mine(ctx), 0)) gst_write(ctx, GST_STOP, ctx->stop_code & 0xFFFF, 0, 0, 0, NULL, 0);
    jr_tls* t = jr_on(ctx);
    if (!t) return 0;
    if (t->skip & JR_SKIP_STOP) { t->skip &= ~(unsigned)JR_SKIP_STOP; return 0; }   /* the recorder's own call */
    if (t->recording) {
        jr_ev* e = jr_push(t, EV_STOP, ctx->stop_code & 0xFFFF, NULL, 0);
        const uint32_t idx = e ? (uint32_t)(e - t->ev) : 0;
        t->n_stop++;
        spu_stop_raw(ctx);   /* may unwind (exit stop): the recording is then abandoned */
        if (e) {
            e = &t->ev[idx];
            e->a = ctx->status;
            e->b = (uint32_t)ctx->rcv_evt_n; e->c = (uint32_t)ctx->rcv_evt_i;
            e->d = ctx->rcv_evt[0];
        }
        return 1;
    }
    const jr_ev* e = jr_next(t, EV_STOP, ctx->stop_code & 0xFFFF);
    if (e->b != (uint32_t)ctx->rcv_evt_n)   /* an lv2 stop that queued a reply: not modelled */
        jr_fail(t, "stop 0x%X queued a mailbox reply in the recording (not replayable)", ctx->stop_code);
    ctx->status = e->a;
    return 1;
}

int spu_jobrec_no_lifted(const spu_context* ctx)
{
    const jr_tls* t = t_jr;
    return s_interp && t && t->active && t->replaying && t->ctx == ctx;
}

void spu_jobrec_irq(spu_context* ctx, uint32_t pending)
{
    jr_tls* t = jr_on(ctx);
    if (!t || !t->recording) return;
    t->n_irq++;
    if (pending & ~JR_EV_INTERNAL) t->n_irq_lr++;
    jr_ev* e = jr_push(t, EV_IRQ, 0, NULL, 0);
    if (e) { e->stream = 2; e->a = ctx->pc; e->b = pending; }
}

/* ------------------------------------------------------------------------- */
/* Replay driver                                                             */
/* ------------------------------------------------------------------------- */
static void jr_file_free(jr_file* f)
{
    free(f->buf); free(f->sidx[0]); free(f->sidx[1]);
    memset(f, 0, sizeof *f);
}

static int jr_file_load(const char* path, jr_file* f, char* err, size_t errn)
{
    memset(f, 0, sizeof *f);
    FILE* fp = fopen(path, "rb");
    if (!fp) { snprintf(err, errn, "cannot open"); return 0; }
    _fseeki64(fp, 0, SEEK_END);
    const long long sz = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
    f->buf = (uint8_t*)malloc((size_t)sz);
    f->size = (size_t)sz;
    const int rd = f->buf && fread(f->buf, 1, (size_t)sz, fp) == (size_t)sz;
    fclose(fp);
    if (!rd) { snprintf(err, errn, "read failed"); return 0; }
    const jr_hdr* h = (const jr_hdr*)f->buf;
    if (sz < (long long)sizeof *h || memcmp(h->magic, JR_MAGIC, 8) || h->version != JR_VERSION ||
        h->hdr_size != sizeof *h || h->state_size != sizeof(jr_state) || h->ev_size != sizeof(jr_ev)) {
        snprintf(err, errn, "not a version-%u recording of this build's layout", JR_VERSION);
        return 0;
    }
    size_t o = sizeof *h;
    f->h = h;
    f->st0 = (const jr_state*)(f->buf + o); o += sizeof(jr_state);
    f->gpr0 = (const u128*)(f->buf + o);    o += 128 * sizeof(u128);
    f->ls0 = f->buf + o;                    o += SPU_LS_SIZE;
    f->ev = (const jr_ev*)(f->buf + o);     o += (size_t)h->n_ev * sizeof(jr_ev);
    f->data = f->buf + o;                   o += h->data_len;
    f->st1 = (const jr_state*)(f->buf + o); o += sizeof(jr_state);
    f->gpr1 = (const u128*)(f->buf + o);    o += 128 * sizeof(u128);
    f->end_lines = f->buf + o;              o += (size_t)h->n_end_lines * 20;
    if (o + 4 != f->size || memcmp(f->buf + o, "JEND", 4)) { snprintf(err, errn, "truncated"); return 0; }
    for (int s = 0; s < 2; s++) f->sidx[s] = (uint32_t*)malloc(((size_t)h->n_ev + 1) * 4);
    for (uint32_t i = 0; i < h->n_ev; i++) {
        const int s = f->ev[i].stream;
        if (s < 2) f->sidx[s][f->ns[s]++] = i;
    }
    const char* b = strrchr(path, JR_SEP);
    snprintf(f->name, sizeof f->name, "%s", b ? b + 1 : path);
    return 1;
}

typedef struct jr_result {
    int  pass;       /* 1 pass, 0 fail, -1 not loadable */
    int  ovl;
    uint32_t entry;
    char name[260];
    char why[1100];
    double us;       /* replay host time */
    double rec_us;   /* recorded job time */
    uint64_t hash;   /* final-state hash (determinism across repeats) */
} jr_result;

static uint64_t jr_fnv(uint64_t h, const void* p, size_t n)
{
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

extern SPU_THREAD_LOCAL unsigned g_spu_native_ran;   /* spu_channels.c: calls a native rewrite took */

/* The end-of-job context fields that must match. */
typedef struct { const char* name; size_t off, size; uint32_t mask; int dispatch; } jr_field;
#define JRF(f, m) { #f, offsetof(jr_state, f), sizeof(((jr_state*)0)->f), m, 0 }
#define JRD(f, m) { #f, offsetof(jr_state, f), sizeof(((jr_state*)0)->f), m, 1 }   /* lifted dispatch state */
static const jr_field s_end_fields[] = {
    JRF(pc, 0xFFFFFFFFu), JRF(status, 0xFFFFFFFFu), JRF(stop_code, 0xFFFFFFFFu),
    JRD(image_id, 0xFFFFFFFFu), JRF(resident_ovl, 0xFFFFFFFFu), JRD(resident_task, 0xFFFFFFFFu),
    JRD(module_img_a00, 0xFFFFFFFFu), JRF(decrementer, 0xFFFFFFFFu), JRF(srr0, 0xFFFFFFFFu),
    JRF(event_status, JR_EV_INTERNAL), JRF(event_mask, 0xFFFFFFFFu), JRF(int_enable, 0xFFFFFFFFu),
    JRF(irq_saved, 0xFFFFFFFFu), JRF(mfc_lsa, 0xFFFFFFFFu), JRF(mfc_eah, 0xFFFFFFFFu), JRF(mfc_eal, 0xFFFFFFFFu),
    JRF(mfc_size, 0xFFFFFFFFu), JRF(mfc_tag, 0xFFFFFFFFu), JRF(mfc_tag_mask, 0xFFFFFFFFu),
    JRF(mfc_tag_status, 0xFFFFFFFFu), JRF(atomic_stat, 0xFFFFFFFFu), JRD(code_base, 0xFFFFFFFFu),
    JRD(host_depth, 0xFFFFFFFFu), JRF(resv_line, 0), JRF(resident_code, 0),
    JRF(list_stall_mask, 0xFFFFFFFFu), JRF(list_stall_stat, 0xFFFFFFFFu), JRF(list_stall_elem_lsa, 0),
    JRF(list_stall_remaining, 0), JRF(list_stall_dest_lsa, 0), JRF(list_stall_cmd, 0),
    JRF(list_stall_ea_base, 0), JRF(rcv_evt_n, 0xFFFFFFFFu), JRF(mfc, 0),
};


/* ------------------------------------------------------------------------- */
/* Natives in the replay (agent/native204)                                   */
/* A native rewrite of a job's main function (work/rewrites/spu) cannot leave the local store as the  */
/* lifted code does (the dead stack frames of its callees, scratch buffers) and it does not issue the  */
/* lifted code's channel operations: it reads the job's inputs from guest memory and PUTs through the  */
/* MFC engine. So, in a replay:                                                                        */
/*  - spu_native_dead_ls(lo, hi): the native declares local-store ranges that are dead after it; the   */
/*    end-of-job local-store compare skips them.                                                       */
/*  - spu_native_replay_begin(ctx): guest memory is primed from the recording (every recorded GET's    */
/*    bytes at its EA, each atomic's line, the PUT targets committed) and held until the job ends.     */
/*  - spu_native_replay_end(ctx, ran): if the native ran, the recorded operations from the point it    */
/*    was entered up to the wrapper's last 32-byte PUT are replaced by checks of its results: every     */
/*    recorded PUT's bytes against guest memory (a 4096-byte command block only up to and including    */
/*    its first JUMP/RETURN word: the RSX never reads past it), every recorded atomic store against     */
/*    the guest line. The recorded stream positions then continue after that point.                    */
/* ------------------------------------------------------------------------- */
extern uint8_t* vm_base;
static SRWLOCK s_guest_lock = SRWLOCK_INIT;
#define JR_DEAD_MAX 512
static SPU_THREAD_LOCAL struct { uint32_t lo, hi; } t_dead[JR_DEAD_MAX];
static SPU_THREAD_LOCAL unsigned t_dead_n;
static SPU_THREAD_LOCAL struct { uint32_t ea, size; } t_primed[4096];
static SPU_THREAD_LOCAL unsigned t_primed_n;
/* 64 KB chunks of guest memory committed for this job's native: what the native may read in a replay */
static SPU_THREAD_LOCAL uint32_t t_chunks[8192];
static SPU_THREAD_LOCAL unsigned t_chunks_n;

void spu_native_dead_ls(uint32_t lo, uint32_t hi)
{
    if (!(g_spu_jobrec_mode & SPU_JOBREC_REPLAY) || t_dead_n >= JR_DEAD_MAX || hi <= lo) return;
    t_dead[t_dead_n].lo = lo & ~15u; t_dead[t_dead_n].hi = (hi + 15u) & ~15u; t_dead_n++;
}

static SPU_THREAD_LOCAL struct { uint32_t lo, hi; } t_adead[JR_DEAD_MAX];   /* PS3_JOBREPLAY_API's pass 2 */
static SPU_THREAD_LOCAL unsigned t_adead_n;
static int jr_ls_dead(uint32_t a)
{
    for (unsigned i = 0; i < t_dead_n; i++) if (a >= t_dead[i].lo && a < t_dead[i].hi) return 1;
    for (unsigned i = 0; i < t_adead_n; i++) if (a >= t_adead[i].lo && a < t_adead[i].hi) return 1;
    return 0;
}

static void jr_commit(uint32_t ea, uint32_t size)
{
    const uint32_t lo = ea & ~0xFFFFu, hi = (ea + size + 0xFFFFu) & ~0xFFFFu;
    VirtualAlloc(vm_base + lo, (SIZE_T)(hi - lo), MEM_COMMIT, PAGE_READWRITE);
    for (uint32_t c = lo >> 16; c < (hi >> 16) && t_chunks_n < 8192; c++) {
        unsigned k = 0; while (k < t_chunks_n && t_chunks[k] != c) k++;
        if (k == t_chunks_n) t_chunks[t_chunks_n++] = c;
    }
    if (t_primed_n < 4096) { t_primed[t_primed_n].ea = ea; t_primed[t_primed_n].size = size; t_primed_n++; }
}


int spu_native_ea_ok(uint32_t ea, uint32_t size)
{
    if (ea < 0x10000u || (uint64_t)ea + size > 0xFFFFFFFFull) return 0;
    jr_tls* t = t_jr;
    if (!t || !t->replaying || !t->guest_locked) return mfc_ea_range_committed(ea, size);   /* in the game: the DMA engine's own guard (commits on demand) */
    for (uint32_t c = ea >> 16; c <= (ea + (size ? size - 1 : 0)) >> 16; c++) {
        int hit = 0;
        for (unsigned i = 0; i < t_chunks_n; i++) if (t_chunks[i] == c) { hit = 1; break; }
        if (!hit) return 0;
    }
    return 1;
}

uint32_t spu_native_atomic_add32(spu_context* ctx, uint32_t ea, uint32_t v)
{
    jr_tls* t = jr_on(ctx);
    if (t && t->replaying && t->guest_locked) {
        /* the recording's own outcome: the first GETLLAR of this line that its PUTLLC then stored */
        const jr_file* f = t->f;
        const uint32_t line = ea & ~127u;
        for (uint32_t i = t->nat_atom; i < f->h->n_ev; i++) {
            const jr_ev* g = &f->ev[i];
            if (g->type != EV_ATOM || g->ch != MFC_GETLLAR_CMD || g->b != line) continue;
            for (uint32_t j = i + 1; j < f->h->n_ev; j++) {
                const jr_ev* p = &f->ev[j];
                if (p->type != EV_ATOM || p->ch != MFC_PUTLLC_CMD || p->b != line) continue;
                if (p->c != 0) break;               /* that attempt failed: the next GETLLAR */
                uint32_t be; memcpy(&be, f->data + g->off + 128 + (ea & 127u), 4);
                const uint32_t old = __builtin_bswap32(be), nw = __builtin_bswap32(old + v);
                memcpy(vm_base + ea, &nw, 4);
                memcpy(ctx->resv_line, f->data + p->off + 256, 128);   /* the reservation state the job's own atomic leaves */
                { uint64_t rw; memcpy(&rw, f->data + p->off + 384, 8); ctx->resv_word = rw; }
                ctx->atomic_stat = p->c;
                t->nat_atom = j + 1;
                return old;
            }
        }
        jr_fail(t, "native atomic add on ea=0x%08X: the recording has no such stored atomic", ea);
    }
    for (;;) {   /* as the job's own 0x190D8: GETLLAR into LS 0x80, add, PUTLLC, again on failure */
        ctx->mfc_lsa = 0x80; ctx->mfc_eal = ea & ~127u;
        spu_mfc_atomic_raw(ctx, MFC_GETLLAR_CMD);
        uint32_t be; memcpy(&be, ctx->ls + 0x80 + (ea & 127u), 4);
        const uint32_t old = __builtin_bswap32(be), nw = __builtin_bswap32(old + v);
        memcpy(ctx->ls + 0x80 + (ea & 127u), &nw, 4);
        spu_mfc_atomic_raw(ctx, MFC_PUTLLC_CMD);
        if (ctx->atomic_stat == 0) return old;
    }
}

int spu_native_replay_begin(spu_context* ctx)
{
    jr_tls* t = jr_on(ctx);
    if (!t || !t->replaying) return 0;
    const uint64_t q0 = jr_qpc();
    if (!t->guest_locked) {
        AcquireSRWLockExclusive(&s_guest_lock); t->guest_locked = 1;
        const jr_file* f = t->f;
        t_dead_n = 0; t_primed_n = 0; t_chunks_n = 0;
        t->nat_atom = t->cur[0] < f->ns[0] ? f->sidx[0][t->cur[0]] : 0;
        for (uint32_t i = f->h->n_ev; i-- > 0; ) {      /* last first: the earliest write wins */
            const jr_ev* e = &f->ev[i];
            if (e->type == EV_DMA && e->len) {
                if (mfc_is_get(e->ch)) { jr_commit(e->b, e->len); memcpy(vm_base + e->b, f->data + e->off, e->len); }
                else if (mfc_is_put(e->ch)) jr_commit(e->b, e->len);
            } else if (e->type == EV_ATOM && e->ch == MFC_GETLLAR_CMD && e->len >= 256) {
                jr_commit(e->b, 128); memcpy(vm_base + e->b, f->data + e->off + 128, 128);
            }
        }
    }
    t->prime_ticks += jr_qpc() - q0;
    return 1;
}

static int jr_is_cmd_end(uint32_t w) { return w == 0x00020000u || (w & 0xE0000003u) == 0x20000000u || (w & 3u) == 2u; }

void spu_native_replay_end(spu_context* ctx, int ran)
{
    jr_tls* t = jr_on(ctx);
    if (!t || !t->replaying || !ran) return;
    const uint64_t q0 = jr_qpc();
    const jr_file* f = t->f;
    t->native_ran = 1;
    /* the wrapper's record PUT = the last 32-byte PUT of stream 0; its channel writes start at the LSA write before it */
    uint32_t rec_pos = f->ns[0];
    for (uint32_t k = f->ns[0]; k-- > t->cur[0]; ) {
        const jr_ev* e = &f->ev[f->sidx[0][k]];
        if (e->type == EV_DMA && mfc_is_put(e->ch) && e->c == 32) { rec_pos = k; break; }
    }
    if (rec_pos == f->ns[0]) jr_fail(t, "native ran but the recording has no 32-byte record PUT after it");
    uint32_t g1 = f->sidx[0][rec_pos];
    for (uint32_t k = rec_pos; k-- > t->cur[0]; ) {
        const jr_ev* e = &f->ev[f->sidx[0][k]];
        if (e->type == EV_WRCH && e->ch == 0x10) { g1 = f->sidx[0][k]; break; }   /* MFC_LSA */
        if (e->type == EV_DMA) break;
    }
    const uint32_t g0 = t->cur[0] < f->ns[0] ? f->sidx[0][t->cur[0]] : g1;
    for (uint32_t i = g0; i < g1; i++) {
        const jr_ev* e = &f->ev[i];
        if (e->type == EV_DMA && mfc_is_put(e->ch) && e->len) {
            const uint8_t* rec = f->data + e->off; const uint8_t* g = vm_base + e->b;
            uint32_t n = e->len;
            if (n == 4096) {   /* a command block: compare through its first JUMP/RETURN word */
                uint32_t k = 0;
                while (k < 4096 && !jr_is_cmd_end(((uint32_t)rec[k] << 24) | ((uint32_t)rec[k + 1] << 16) | ((uint32_t)rec[k + 2] << 8) | rec[k + 3])) k += 4;
                n = k + 4 > 4096 ? 4096 : k + 4;
            }
            if (memcmp(g, rec, n)) {
                uint32_t k = 0; while (g[k] == rec[k]) k++;
                jr_fail(t, "native PUT ea=0x%08X size=0x%X: byte +0x%X is %02X, recording %02X (compared %u bytes)", e->b, e->len, k, g[k], rec[k], n);
            }
        } else if (e->type == EV_ATOM && e->ch == MFC_PUTLLC_CMD && e->c == 0 && e->len >= 128) {
            uint32_t later = 0;     /* only the last successful store to a line is visible */
            for (uint32_t j = i + 1; j < g1; j++) { const jr_ev* x = &f->ev[j]; if (x->type == EV_ATOM && x->ch == MFC_PUTLLC_CMD && x->c == 0 && x->b == e->b) later = 1; }
            if (!later && memcmp(vm_base + e->b, f->data + e->off, 128))
                jr_fail(t, "native atomic store to ea=0x%08X differs from the recording", e->b);
        }
    }
    for (int s = 0; s < 2; s++) {
        uint32_t k = t->cur[s];
        while (k < f->ns[s] && f->sidx[s][k] < g1) k++;
        t->cur[s] = k;
    }
    t->prime_ticks += jr_qpc() - q0;
}

static void jr_guest_release(jr_tls* t)
{
    if (!t->guest_locked) return;
    for (unsigned i = 0; i < t_primed_n; i++) memset(vm_base + t_primed[i].ea, 0, t_primed[i].size);
    t_primed_n = 0; t->guest_locked = 0;
    ReleaseSRWLockExclusive(&s_guest_lock);
}

/* 1 = equal; else describes the first difference into why */
/* ------------------------------------------------------------------------- */
/* PS3_JOBREPLAY_API=native (Track B1, the native job runner): every job is  */
/* replayed twice. Pass 1 is the replay above, with the lifted job manager's */
/* API (image 3) behind a wrapper that notes each call the job makes: where  */
/* it starts and ends in the recorded operations, the job's registers going  */
/* in and r3 coming out. Pass 2 replays the job again with the C API of      */
/* engine/libs/spurs/wws_native.c (image 199) answering the calls: each call */
/* must be the same call with the same registers, its r3 must be what the    */
/* lifted API answered, the recorded operations the lifted API made (the     */
/* next job's claim and loads, kernel polls, its interrupt handler) are      */
/* skipped, and everything the job itself does is checked as in pass 1. At  */
/* the end the job's own state is compared: its local store from 0x4000 on   */
/* (but the API's stack frames and the pages the lifted API loaded for the   */
/* next job), r1, r3, r80..r127, pc, status.                                 */
/* ------------------------------------------------------------------------- */
static int s_api_native;
#define JR_API_N 9
static const uint32_t s_api_pc[JR_API_N] = { 0x1670, 0x2EB0, 0x16E0, 0x1738, 0x1740, 0x1760, 0x1A58, 0x1A78, 0x19F8 };
typedef void (*jr_spu_fn)(spu_context*);
static jr_spu_fn s_api_lifted[JR_API_N];
typedef struct jr_api_call { uint32_t pc, r1; u128 in[4]; uint32_t c0[2], c1[2]; u128 r3; } jr_api_call;
#define JR_API_MAX 128
static SPU_THREAD_LOCAL jr_api_call t_api[JR_API_MAX];
static SPU_THREAD_LOCAL int t_api_n, t_api_i, t_api_pass, t_api_over;
extern jr_spu_fn spu_replace_function(int image_id, uint32_t addr, jr_spu_fn fn);

static void jr_api_wrap(spu_context* ctx)
{
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    int k = 0;
    while (k < JR_API_N && s_api_pc[k] != pc) k++;
    if (k == JR_API_N) abort();
    jr_tls* t = jr_on(ctx);
    jr_api_call* a = NULL;
    if (t && t->replaying && t_api_pass == 1) {
        if (t_api_n < JR_API_MAX) a = &t_api[t_api_n++]; else t_api_over = 1;
    }
    const uint32_t ret = ctx->gpr[0]._u32[0];
    if (a) {
        a->pc = pc; a->r1 = ctx->gpr[1]._u32[0];
        for (int i = 0; i < 4; i++) a->in[i] = ctx->gpr[3 + i];
        a->c0[0] = t->cur[0]; a->c0[1] = t->cur[1];
    }
    s_api_lifted[k](ctx);
    if (ctx->tramp_fn) spu_drain_call(ctx, ret);   /* a transfer the lifted API left pending: finish it here */
    if (a) { a->c1[0] = t->cur[0]; a->c1[1] = t->cur[1]; a->r3 = ctx->gpr[3]; }
}

static void jr_api_install(void)
{
    for (int k = 0; k < JR_API_N; k++) {
        s_api_lifted[k] = spu_replace_function(3, s_api_pc[k], jr_api_wrap);
        if (!s_api_lifted[k]) {
            fprintf(stderr, "[jobreplay] PS3_JOBREPLAY_API=native: the lifted job manager has no function at 0x%X\n", s_api_pc[k]);
            exit(2);
        }
    }
}

static void jr_dead_add(uint32_t lo, uint32_t hi)
{
    if (t_adead_n >= JR_DEAD_MAX || hi <= lo) return;
    t_adead[t_adead_n].lo = lo & ~15u; t_adead[t_adead_n].hi = (hi + 15u) & ~15u; t_adead_n++;
}

/* wws_native.c's API functions, at entry (exit = 0) and before they return (exit = 1) */
void spu_jobrec_api_note(spu_context* ctx, uint32_t api_pc, int exit)
{
    jr_tls* t = jr_on(ctx);
    if (!t || !t->replaying || t_api_pass != 2) return;
    if (!exit) {
        if (t_api_i >= t_api_n) jr_fail(t, "native API: call of 0x%X that the lifted job manager never got", api_pc);
        const jr_api_call* a = &t_api[t_api_i];
        if (a->pc != api_pc) jr_fail(t, "native API: call %d is of 0x%X, the lifted job manager got 0x%X", t_api_i, api_pc, a->pc);
        /* the argument words each call reads (the volatile registers between calls are the API's
         * scratch: the lifted calls leave their link registers in r4/r5) */
        const unsigned args = api_pc == 0x2EB0 ? 0xE : api_pc == 0x16E0 ? 0x3 : api_pc == 0x1740 ? 0x1 : 0;
        for (int i = 0; i < 4; i++)
            if ((args >> i) & 1 && ctx->gpr[3 + i]._u32[0] != a->in[i]._u32[0])
                jr_fail(t, "native API: call %d of 0x%X: r%d = %08X, with the lifted API %08X",
                        t_api_i, api_pc, 3 + i, ctx->gpr[3 + i]._u32[0], a->in[i]._u32[0]);
        /* what the lifted call left that is not the job's: its stack frames, the pages it loaded */
        jr_dead_add(a->r1 > 0x800 ? a->r1 - 0x800 : 0, a->r1 + 0x20);   /* + the caller's link save slot */
        for (int s = 0; s < 2; s++)
            for (uint32_t q = a->c0[s]; q < a->c1[s]; q++) {
                const jr_ev* e = &t->f->ev[t->f->sidx[s][q]];
                if (e->type == EV_DMA && mfc_is_get(e->ch)) jr_dead_add(e->a & SPU_LS_MASK, (e->a & SPU_LS_MASK) + e->c);
            }
        return;
    }
    const jr_api_call* a = &t_api[t_api_i++];
    /* r3 is an answer of GetBufferInfo(s) (the whole quad) and AllocTag (the tag, word 0). FreeTag
     * answers nothing (r3 is whatever the module's command execution left there) and LoadNextJob's r3
     * is the load state after the module's claim of the NEXT job ("none" from the runner, which never
     * claims inside a job): the job continues with the recorded value. */
    const int full = api_pc == 0x2EB0 || api_pc == 0x16E0;
    if (api_pc == 0x1740 || api_pc == 0x1760) ctx->gpr[3] = a->r3;
    if (full ? memcmp(&ctx->gpr[3], &a->r3, 16) != 0 : ctx->gpr[3]._u32[0] != a->r3._u32[0])
        jr_fail(t, "native API: call %d of 0x%X answered r3 = %08X %08X %08X %08X, the lifted API %08X %08X %08X %08X",
                t_api_i - 1, api_pc, ctx->gpr[3]._u32[0], ctx->gpr[3]._u32[1], ctx->gpr[3]._u32[2], ctx->gpr[3]._u32[3],
                a->r3._u32[0], a->r3._u32[1], a->r3._u32[2], a->r3._u32[3]);
    if (!full) ctx->gpr[3] = a->r3;                  /* AllocTag's other words: the mask's unused lanes */
    t->cur[0] = a->c1[0]; t->cur[1] = a->c1[1];     /* the lifted API's own operations: not the job's */
}

static int jr_compare_end(const jr_file* f, spu_context* ctx, const uint8_t* rec_ls, char* why, size_t wn)
{
    jr_state now; jr_capture(ctx, &now);
    const int api2 = t_api_pass == 2;
    for (size_t i = 0; i < sizeof s_end_fields / sizeof s_end_fields[0]; i++) {
        const jr_field* d = &s_end_fields[i];
        if (d->dispatch && (s_interp || s_ds)) continue;   /* (Dead Souls) recorded on the interpreter: the dispatch bookkeeping differs by design */
        if (s_ds && d->off == offsetof(jr_state, resident_code)) continue;   /* (Dead Souls) and the resident slots with it */
        if (api2 && d->off != offsetof(jr_state, pc) && d->off != offsetof(jr_state, status) &&
            d->off != offsetof(jr_state, stop_code) && d->off != offsetof(jr_state, resident_ovl) &&
            d->off != offsetof(jr_state, int_enable) && d->off != offsetof(jr_state, irq_saved)) continue;
        const uint8_t* a = (const uint8_t*)&now + d->off;
        const uint8_t* b = (const uint8_t*)f->st1 + d->off;
        size_t sz = d->size;
        if (d->off == offsetof(jr_state, mfc)) sz = f->st1->mfc_bytes;
        if (d->mask && sz == 4) {
            uint32_t x, y; memcpy(&x, a, 4); memcpy(&y, b, 4);
            if ((x ^ y) & d->mask) {
                snprintf(why, wn, "end context %s = 0x%X, recording 0x%X", d->name, x & d->mask, y & d->mask);
                return 0;
            }
        } else if (memcmp(a, b, sz)) {
            size_t k = 0; while (a[k] == b[k]) k++;
            snprintf(why, wn, "end context %s differs at byte %zu (%02X, recording %02X)", d->name, k, a[k], b[k]);
            return 0;
        }
    }
    /* A native rewrite ran in this job (spu_native_entry): it leaves the volatile
     * registers r2, r4..r79 as the SPU ABI allows (no caller reads them), so only the
     * ABI-visible ones are compared -- the link, the stack pointer, r3, r80..r127. The
     * job's outputs (DMA, channels, atomics) and the local store are compared in full. */
    const int abi_only = g_spu_native_ran != 0 || api2;
    /* (Dead Souls) PS3_JOBREPLAY_DEAD=<file>, lines "0x<target>:r,r,...": registers the demanded-lanes
     * analysis (tools/gs_task/spudemand.py --dispatch-targets) proved dead at that indirect-branch target.
     * A segment that ended at that target leaves them out of the end compare: a raised lift
     * (SPU_RAISE_FILE) may leave a dead temporary's unused lanes different. Everything else, the local
     * store and every operation, is compared in full. */
    static int s_dead_n = -1; static struct { uint32_t pc; uint8_t r[128]; } s_dead[256];
    if (s_dead_n < 0) {
        s_dead_n = 0; const char* e = getenv("PS3_JOBREPLAY_DEAD");
        FILE* df = e && *e ? fopen(e, "r") : NULL; char ln[1024];
        while (df && fgets(ln, sizeof ln, df) && s_dead_n < 256) {
            char* q = NULL; const unsigned long pc = strtoul(ln, &q, 16);
            if (!q || *q != ':') continue;
            memset(s_dead[s_dead_n].r, 0, 128); s_dead[s_dead_n].pc = (uint32_t)pc;
            for (q++; *q && *q != '\n';) { const long r = strtol(q, &q, 10); if (r >= 0 && r < 128) s_dead[s_dead_n].r[r] = 1; if (*q == ',') q++; else break; }
            s_dead_n++;
        }
        if (df) { fclose(df); fprintf(stderr, "[jobreplay] PS3_JOBREPLAY_DEAD: dead registers at %d target(s)\n", s_dead_n); }
    }
    const uint8_t* dead = NULL;
    for (int k = 0; k < s_dead_n; k++) if (s_dead[k].pc == f->h->ret_pc) { dead = s_dead[k].r; break; }
    for (int r = 0; r < 128; r++)
        if (!(abi_only && (r == 2 || (r >= 4 && r < 80))) && !(dead && dead[r]) && memcmp(&ctx->gpr[r], &f->gpr1[r], 16)) {
            int nr = 0; for (int q = 0; q < 128; q++) nr += memcmp(&ctx->gpr[q], &f->gpr1[q], 16) != 0;
            snprintf(why, wn, "end register r%d = %08X %08X %08X %08X, recording %08X %08X %08X %08X (%d registers differ)",
                     r, ctx->gpr[r]._u32[0], ctx->gpr[r]._u32[1], ctx->gpr[r]._u32[2], ctx->gpr[r]._u32[3],
                     f->gpr1[r]._u32[0], f->gpr1[r]._u32[1], f->gpr1[r]._u32[2], f->gpr1[r]._u32[3], nr);
            return 0;
        }
    int ls_diff = 0;
    if (t_dead_n || t_adead_n) {   /* a native ran / the API pass: the ranges declared dead are not compared */
        for (uint32_t a = 0; a < SPU_LS_SIZE && !ls_diff; a += 16)
            if (!jr_ls_dead(a) && memcmp(ctx->ls + a, rec_ls + a, 16)) ls_diff = 1;
    } else ls_diff = memcmp(ctx->ls, rec_ls, SPU_LS_SIZE) != 0;
    if (ls_diff) {
        uint32_t first = 0, lines = 0;
        for (uint32_t a = 0; a < SPU_LS_SIZE; a += 16)
            if (!jr_ls_dead(a) && memcmp(ctx->ls + a, rec_ls + a, 16)) { if (!lines) first = a; lines++; }
        uint32_t k = first; while (ctx->ls[k] == rec_ls[k]) k++;
        int n = snprintf(why, wn, "end local store: %u line(s) differ, first at LS 0x%05X; line 0x%05X replay/recording/start:",
                         lines, k, first);
        for (int row = 0; row < 3 && n < (int)wn - 60; row++) {
            const uint8_t* src = row == 0 ? ctx->ls : row == 1 ? rec_ls : f->ls0;
            n += snprintf(why + n, wn - (size_t)n, " ");
            for (int i = 0; i < 16; i++) n += snprintf(why + n, wn - (size_t)n, "%02X", src[first + i]);
        }
        return 0;
    }
    return 1;
}

static void jr_replay_entry(spu_context* ctx)
{
    jr_tls* t = t_jr;
    /* spu_run_with_halt zeroed these: the job runs at the depth it ran at */
    ctx->host_depth = t->f->st0->host_depth;
    ctx->steps = t->f->st0->steps;
    ctx->drain_ret_pc = t->f->st0->drain_ret_pc;
    if (s_interp) {
        spu_interp_run_until(ctx, ctx->pc, t->f->h->ret_pc);
        if ((ctx->pc & SPU_LS_MASK) != t->f->h->ret_pc || ctx->status != SPU_STATUS_RUNNING) return;
    } else {
        jr_call_job(ctx, t->f->h->ret_pc);
    }
    t->done = 1;
}

/* ------------------------------------------------------------------------- */
/* The native pass (Track B2: native job modules, libs/spurs/wws_njob.h).     */
/* A job module with a native C version (wws_nmod_find) is run a second time */
/* per recording, as the runner runs it in the game: no SPU, no local store. */
/* Its inputs are rebuilt from the recording: the job manager's buffer table */
/* in the start local store names each buffer set's EA and size (a list set: */
/* the list, found at its buffer's end, and its elements' data, gathered at  */
/* the buffer's start); those bytes, every recorded GET and every atomic's   */
/* line are put into guest memory at their EAs. The native may read only     */
/* those ranges. Its PUTs are checked in order against the recorded PUTs      */
/* (EA, size, every byte but the ones it marks as stale local store), its    */
/* atomic adds against the recorded GETLLAR/PUTLLC pairs (old value served,  */
/* the stored value checked); every recorded PUT must be matched.            */
/* PS3_JOBREPLAY_NATIVE=0: no native pass; PS3_JOBREPLAY_NATIVE_REPEAT=<n>:  */
/* run each native n more times for its timing (best of them).               */
/* ------------------------------------------------------------------------- */
#include "../../libs/spurs/wws_njob.h"
static int s_nat_pass = -1, s_nat_repeat = 0;
typedef struct jr_nsvc {
    const jr_file* f;
    struct jr_nrg { uint32_t lo, hi; } *rg; uint32_t nrg, caprg;   /* primed ranges, sorted and merged */
    uint32_t put_i, atom_i;                                   /* stream-0 positions (indices into sidx[0]) */
    uint32_t nput, natom;
    int failed; char why[600];
    int timing;                                               /* a timing repeat: no checks, no failure text */
} jr_nsvc;
static SPU_THREAD_LOCAL jr_nsvc t_nsvc;

static void jr_nfail(jr_nsvc* s, const char* fmt, ...)
{
    if (s->failed || s->timing) { s->failed = 1; return; }
    s->failed = 1;
    va_list ap; va_start(ap, fmt); vsnprintf(s->why, sizeof s->why, fmt, ap); va_end(ap);
}
static void jr_nrange_add(jr_nsvc* s, uint32_t ea, uint32_t size)
{
    if (!size) return;
    if (s->nrg == s->caprg) {
        s->caprg = s->caprg ? 2 * s->caprg : 1024;
        s->rg = (struct jr_nrg*)realloc(s->rg, (size_t)s->caprg * sizeof *s->rg);
    }
    s->rg[s->nrg].lo = ea; s->rg[s->nrg].hi = ea + size; s->nrg++;
}
static int jr_nrange_cmp(const void* a, const void* b)
{
    const uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
    return x < y ? -1 : x > y;
}
static void jr_nrange_merge(jr_nsvc* s)
{
    if (!s->nrg) return;
    qsort(s->rg, s->nrg, sizeof *s->rg, jr_nrange_cmp);
    uint32_t m = 0;
    for (uint32_t i = 1; i < s->nrg; i++) {
        if (s->rg[i].lo <= s->rg[m].hi) { if (s->rg[i].hi > s->rg[m].hi) s->rg[m].hi = s->rg[i].hi; }
        else s->rg[++m] = s->rg[i];
    }
    s->nrg = m + 1;
}
/* guest bytes the recording knows (callers write the earliest last: it wins) */
static void jr_nprime(jr_nsvc* s, uint32_t ea, const uint8_t* src, uint32_t size)
{
    if (!size || ea < 0x10000u || (uint64_t)ea + size > 0xFFFFFFFFull) return;
    jr_commit(ea, size);
    memcpy(vm_base + ea, src, size);
    jr_nrange_add(s, ea, size);
}
static const uint8_t* jr_nread(wws_njob* nj, uint32_t ea, uint32_t size)
{
    jr_nsvc* s = (jr_nsvc*)nj->svc;
    if (!size || (uint64_t)ea + size > 0xFFFFFFFFull) return NULL;
    uint32_t lo = 0, hi = s->nrg;                             /* the last range with lo <= ea */
    while (lo < hi) { const uint32_t mid = (lo + hi) / 2; if (s->rg[mid].lo <= ea) lo = mid + 1; else hi = mid; }
    if (!lo || ea + size > s->rg[lo - 1].hi) return NULL;
    return vm_base + ea;
}
static void jr_nput(wws_njob* nj, uint32_t ea, const uint8_t* src, uint32_t size, const uint8_t* dc)
{
    jr_nsvc* s = (jr_nsvc*)nj->svc;
    const jr_file* f = s->f;
    s->nput++;
    while (s->put_i < f->ns[0]) {
        const jr_ev* e = &f->ev[f->sidx[0][s->put_i]];
        if (e->type == EV_DMA && mfc_is_put(e->ch)) break;
        s->put_i++;
    }
    if (s->put_i >= f->ns[0]) { jr_nfail(s, "native PUT #%u ea=0x%08X size=0x%X: the recording has no more PUTs", s->nput, ea, size); return; }
    const jr_ev* e = &f->ev[f->sidx[0][s->put_i++]];
    if (s->timing) return;
    if (e->b != ea || e->c != size || e->len != size) {
        jr_nfail(s, "native PUT #%u ea=0x%08X size=0x%X, recording ea=0x%08X size=0x%X", s->nput, ea, size, e->b, e->c);
        return;
    }
    const uint8_t* rec = f->data + e->off;
    for (uint32_t i = 0; i < size; i++)
        if (src[i] != rec[i] && !(dc && dc[i])) {
            jr_nfail(s, "native PUT #%u ea=0x%08X size=0x%X: byte +0x%X is %02X, recording %02X", s->nput, ea, size, i, src[i], rec[i]);
            return;
        }
}
static uint32_t jr_natomic(wws_njob* nj, uint32_t ea, uint32_t v)
{
    jr_nsvc* s = (jr_nsvc*)nj->svc;
    const jr_file* f = s->f;
    const uint32_t line = ea & ~127u, o = ea & 127u & ~3u;
    s->natom++;
    for (uint32_t i = s->atom_i; i < f->ns[0]; i++) {
        const jr_ev* g = &f->ev[f->sidx[0][i]];
        if (g->type != EV_ATOM || g->ch != MFC_GETLLAR_CMD || g->b != line) continue;
        for (uint32_t k = i + 1; k < f->ns[0]; k++) {
            const jr_ev* p = &f->ev[f->sidx[0][k]];
            if (p->type != EV_ATOM || p->b != line || p->ch == MFC_GETLLAR_CMD) continue;
            if (p->c != 0) break;                             /* that PUTLLC failed: the next GETLLAR */
            uint32_t be;
            memcpy(&be, f->data + g->off + 128 + o, 4);
            const uint32_t old = __builtin_bswap32(be);
            memcpy(&be, f->data + p->off + o, 4);
            const uint32_t st = __builtin_bswap32(be);
            if (!s->timing && st != old + v)
                jr_nfail(s, "native atomic add #%u on 0x%08X: old 0x%08X + 0x%X, the recording stored 0x%08X", s->natom, ea, old, v, st);
            s->atom_i = k + 1;
            return old;
        }
    }
    jr_nfail(s, "native atomic add #%u on 0x%08X (+0x%X): the recording has no stored atomic on that line", s->natom, ea, v);
    return 0;
}
static uint32_t jr_be32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return __builtin_bswap32(v); }

/* the job's buffers from the job manager's tables in the start local store (wws_native.c's layout:
 * LS_SETS 0xDF0, LS_BUFS 0xEB0, LS_MAP 0x11B0, LS_RUNSLOT 0x12E0, LS_PARAMS 0x1350) */
static int jr_njob_build(const jr_file* f, const wws_nmod* m, wws_njob* nj, jr_nsvc* s, char* why, size_t wn)
{
    const uint8_t* ls = f->ls0;
    const uint32_t L = jr_be32(ls + 0x12E0);
    if (L > 2) { snprintf(why, wn, "no run slot in the start local store (0x%X)", L); return 0; }
    struct { uint32_t dst, lls, ea, size; int list; } st[WWS_NJOB_SETS];
    int nst = 0;
    for (uint32_t set = 0; set < WWS_NJOB_SETS; set++) {
        const uint32_t S = jr_be32(ls + 0xDF0 + L * 64 + set * 4);
        if (!S) continue;
        const uint32_t first = S >> 24, ppb = (S >> 16) & 0xFF, fbi = S & 0xFF;
        const uint32_t p = ls[0x11B0 + fbi];
        if (p == 0xFF) continue;
        const uint32_t e0 = jr_be32(ls + 0xEB0 + (fbi + p) * 8), e1 = jr_be32(ls + 0xEB0 + (fbi + p) * 8 + 4);
        if (!(e0 & 0x08000000u)) continue;
        const uint32_t page = (first + ppb * p) & 0xFF;
        wws_nbuf* b = &nj->buf[set];
        b->used = 1; b->ea = e1 & ~15u; b->size = ((e0 >> 8) & 0x3FFF) << 4;
        b->load = b->ea && b->size; b->list = b->load && (m->list_sets >> set & 1); b->share = (e0 >> 30) & 1;
        b->pages = (uint8_t)ppb; b->nbufs = (uint8_t)((S >> 8) & 0x7F);
        if (!b->load || !set) continue;                       /* set 0: the job code */
        st[nst].dst = page << 10; st[nst].ea = b->ea; st[nst].size = b->size; st[nst].list = b->list;
        st[nst].lls = b->list ? ((page + ppb) << 10) - b->size : 0;   /* the list at the region's end (D & 7 = 0) */
        if (st[nst].dst + (b->list ? 0 : b->size) > SPU_LS_SIZE || st[nst].lls + b->size > SPU_LS_SIZE) {
            snprintf(why, wn, "set %u: buffer outside the local store", set); return 0;
        }
        nst++;
    }
    const uint32_t pp = jr_be32(ls + 0x1350) & SPU_LS_MASK;
    if (pp >= 0xC00 && pp < 0x1000) { nj->params = ls + pp; nj->params_len = 0x1000 - pp > 256 ? 256 : 0x1000 - pp; }
    /* guest memory: every recorded GET and atomic line, the earliest written last; then the staged inputs */
    for (uint32_t i = f->h->n_ev; i-- > 0; ) {
        const jr_ev* e = &f->ev[i];
        if (e->type == EV_DMA && e->len && mfc_is_get(e->ch)) jr_nprime(s, e->b, f->data + e->off, e->len);
        else if (e->type == EV_ATOM && e->ch == MFC_GETLLAR_CMD && e->len >= 256) jr_nprime(s, e->b, f->data + e->off + 128, 128);
    }
    for (int k = 0; k < nst; k++) {
        if (!st[k].list) { jr_nprime(s, st[k].ea, ls + st[k].dst, st[k].size); continue; }
        jr_nprime(s, st[k].ea, ls + st[k].lls, st[k].size);
        uint32_t dest = st[k].dst;                             /* mfc_run_list's local-store walk */
        for (uint32_t o = 0; o + 8 <= st[k].size; o += 8) {
            const uint32_t sz = jr_be32(ls + st[k].lls + o) & 0x7FFF, eal = jr_be32(ls + st[k].lls + o + 4);
            if (!sz) continue;
            const uint32_t tl = (dest & ~15u) | (eal & 15u);
            if (tl + sz > SPU_LS_SIZE) { snprintf(why, wn, "a list element outside the local store"); return 0; }
            jr_nprime(s, eal, ls + tl, sz);
            dest = (dest & ~15u) + ((sz + 15u) & ~15u);
        }
    }
    jr_nrange_merge(s);
    return 1;
}

static volatile long s_nat_n[JR_MAX_OVL], s_nat_ok[JR_MAX_OVL], s_nat_decl[JR_MAX_OVL], s_nat_fail[JR_MAX_OVL];
static volatile uint64_t s_nat_ns[JR_MAX_OVL], s_nat_best_ns[JR_MAX_OVL];
static volatile long s_nat_why[JR_MAX_OVL][32];

/* after pass 1: 1 = pass (or no native for this module), 0 = the native is wrong (r->why) */
static int jr_native_pass(const jr_file* f, jr_result* r)
{
    if (s_nat_pass < 0) {
        const char* e = getenv("PS3_JOBREPLAY_NATIVE");
        s_nat_pass = !(e && *e == '0');
        e = getenv("PS3_JOBREPLAY_NATIVE_REPEAT");
        s_nat_repeat = e ? atoi(e) : 0;
    }
    if (!s_nat_pass || f->h->ovl < 0 || f->h->ovl >= JR_MAX_OVL) return 1;
    const wws_nmod* m = wws_nmod_find(f->h->ovl);
    if (!m) return 1;
    const int o = f->h->ovl;
    jr_nsvc* s = &t_nsvc;
    s->nrg = 0;
    AcquireSRWLockExclusive(&s_guest_lock);
    t_primed_n = 0; t_chunks_n = 0;
    static SPU_THREAD_LOCAL wws_njob nj;
    memset(&nj, 0, sizeof nj);
    nj.module = o; nj.read = jr_nread; nj.put = jr_nput; nj.atomic_add = jr_natomic; nj.svc = s;
    s->f = f; s->put_i = s->atom_i = 0; s->nput = s->natom = 0; s->failed = 0; s->why[0] = 0; s->timing = 0;
    char why[300] = "";
    const int ok = jr_njob_build(f, m, &nj, s, why, sizeof why);
    int ran = 0;
    uint64_t ns = 0, best = ~0ull;
    uint32_t fb = 0;
    if (ok) {
        const wws_njob nj0 = nj;
        const uint64_t q0 = jr_qpc();
        ran = m->run(&nj);
        ns = jr_ns(jr_qpc() - q0); best = ns;
        fb = nj.fallback;
        if (ran == 1 && !s->failed) {
            uint32_t left = 0;                                 /* every recorded PUT matched */
            for (uint32_t i = s->put_i; i < f->ns[0]; i++) {
                const jr_ev* e = &f->ev[f->sidx[0][i]];
                if (e->type == EV_DMA && mfc_is_put(e->ch)) left++;
            }
            if (left) jr_nfail(s, "native made %u PUT(s), the recording has %u more", s->nput, left);
        } else if (ran != 1 && !s->failed && (s->nput || s->natom)) {
            jr_nfail(s, "native declined (reasons 0x%X) after %u PUT(s) / %u atomic(s)", nj.fallback, s->nput, s->natom);
        }
        for (int k = 0; k < s_nat_repeat && ran == 1 && !s->failed; k++) {
            nj = nj0;
            s->put_i = s->atom_i = 0; s->timing = 1;
            const uint64_t q1 = jr_qpc();
            m->run(&nj);
            const uint64_t d = jr_ns(jr_qpc() - q1);
            if (d < best) best = d;
            s->timing = 0; s->failed = 0;
        }
    }
    for (uint32_t i = 0; i < s->nrg; i++) memset(vm_base + s->rg[i].lo, 0, s->rg[i].hi - s->rg[i].lo);
    s->nrg = 0; t_primed_n = 0; t_chunks_n = 0;
    ReleaseSRWLockExclusive(&s_guest_lock);
    __atomic_add_fetch(&s_nat_n[o], 1, __ATOMIC_RELAXED);
    if (!ok || s->failed) {
        __atomic_add_fetch(&s_nat_fail[o], 1, __ATOMIC_RELAXED);
        if (r->pass == 1) {
            r->pass = 0;
            snprintf(r->why, sizeof r->why, "native pass (%s): %s", m->name, ok ? s->why : why);
        }
        return 0;
    }
    if (ran != 1) {
        __atomic_add_fetch(&s_nat_decl[o], 1, __ATOMIC_RELAXED);
        for (int b = 0; b < 32; b++) if (fb >> b & 1) __atomic_add_fetch(&s_nat_why[o][b], 1, __ATOMIC_RELAXED);
        return 1;
    }
    __atomic_add_fetch(&s_nat_ok[o], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_nat_ns[o], ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_nat_best_ns[o], best, __ATOMIC_RELAXED);
    return 1;
}

static volatile long s_native_jobs = 0;   /* replayed jobs in which a native rewrite ran */
static volatile long s_api_jobs = 0;      /* PS3_JOBREPLAY_API=native: jobs whose second pass (the C API) passed */
static int s_break_get = 0;   /* PS3_JOBREPLAY_BREAK=get: corrupt one served GET byte (checker self-test) */

/* A replay that runs away (a broken build looping) is stopped by the
 * watchdog in spu_jobreplay_main: stop_request is checked at trampoline
 * transfers and channel waits. */
typedef struct jr_slot { SRWLOCK lock; spu_context* ctx; uint64_t t0_ms; } jr_slot;

/* PS3_JOBREPLAY_LS_SKIP=<lo>-<hi>[,...] (hex): local-store ranges an outputs replay does not compare (the
 * words a rewrite owns differently: the protocol's own bookkeeping); declared dead like a native's. */
static void jr_outputs_ls_skip(void)
{
    const char* e = getenv("PS3_JOBREPLAY_LS_SKIP");
    for (const char* q = e; q && *q; ) {
        char* end; const unsigned long lo = strtoul(q, &end, 16);
        if (end == q || *end != '-') break;
        const unsigned long hi = strtoul(end + 1, &end, 16);
        spu_native_dead_ls((uint32_t)lo, (uint32_t)hi);
        q = end; if (*q == ',') q++;
    }
}
/* the final image of every main-memory byte the recording wrote -- by a PUT or a successful PUTLLC; the
 * last write of a byte is the one that must be there */
static int jr_outputs_check(const jr_file* f, char* why, size_t wn)
{
    enum { H = 1 << 14 };
    static SPU_THREAD_LOCAL uint32_t key[H]; static SPU_THREAD_LOCAL uint16_t done[H]; static SPU_THREAD_LOCAL uint32_t gen_k[H];
    static SPU_THREAD_LOCAL uint32_t gen = 0; gen++;
    unsigned checked = 0;
    for (uint32_t i = f->h->n_ev; i-- > 0; ) {
        const jr_ev* e = &f->ev[i];
        const uint8_t* rec = NULL; uint32_t ea = 0, n = 0;
        if (e->type == EV_DMA && e->len && mfc_is_put(e->ch)) { rec = f->data + e->off; ea = e->b; n = e->len; }
        else if (e->type == EV_ATOM && e->ch == MFC_PUTLLC_CMD && e->c == 0 && e->len >= 128) { rec = f->data + e->off; ea = e->b & ~127u; n = 128; }
        if (!rec) continue;
        for (uint32_t k = 0; k < n; k++) {
            const uint32_t a = ea + k, line = a >> 4; const unsigned bit = a & 15;
            uint32_t h = (line * 2654435761u) & (H - 1);
            while (gen_k[h] == gen && key[h] != line) h = (h + 1) & (H - 1);
            if (gen_k[h] != gen) { gen_k[h] = gen; key[h] = line; done[h] = 0; }
            if (done[h] & (1u << bit)) continue;        /* a later write of this byte already decided it */
            done[h] |= (uint16_t)(1u << bit);
            checked++;
            if (vm_base[a] != rec[k]) {
                snprintf(why, wn, "outputs: main memory 0x%08X is %02X, the recording wrote %02X (%s of 0x%X bytes at 0x%08X)",
                         a, vm_base[a], rec[k], e->type == EV_DMA ? "PUT" : "PUTLLC", n, ea);
                return 0;
            }
        }
    }
    (void)checked;
    return 1;
}


/* (Dead Souls 2026-12-01, native job-chain runner step 2) PS3_JOBREPLAY_PRISTINE=<raw image file>@<hex EA>: before
 * a replay, a job whose descriptor (r4) names that binary EA gets the PRISTINE image written over its code at
 * code_base -- what a runner that loads a clean binary per job would give it -- instead of the image the
 * emulated SPURS left there (jobs change their image's data area; ~80% start on a used one). With
 * PS3_JOBREPLAY_OUTPUTS=1 the replay then says whether the job's outputs depend on that leftover state. */
static void jr_pristine_binary(spu_context* ctx)
{
    static int st = -1; static uint8_t* img; static long img_n; static uint32_t img_ea; static _Atomic unsigned long n_done;
    if (__builtin_expect(st < 0, 0)) {
        st = 0;
        const char* e = getenv("PS3_JOBREPLAY_PRISTINE");
        if (e && *e) {
            char path[1024]; snprintf(path, sizeof path, "%s", e);
            char* at = strrchr(path, '@');
            if (at) { *at = 0; img_ea = (uint32_t)strtoul(at + 1, 0, 16); }
            FILE* fp = fopen(path, "rb");
            if (fp) { fseek(fp, 0, SEEK_END); img_n = ftell(fp); fseek(fp, 0, SEEK_SET);
                      img = (uint8_t*)malloc((size_t)img_n); if (fread(img, 1, (size_t)img_n, fp) == (size_t)img_n) st = 1; fclose(fp); }
            fprintf(stderr, "[jobreplay] pristine binary %s (%ld B) for EA %08X: %s\n", path, img_n, img_ea, st ? "on" : "FAILED");
        }
    }
    if (!st) return;
    const uint32_t r4 = ctx->gpr[4]._u32[0] & SPU_LS_MASK;
    uint32_t bea, bsz; memcpy(&bea, ctx->ls + r4 + 4, 4); memcpy(&bsz, ctx->ls + r4 + 8, 4);
    bea = __builtin_bswap32(bea); bsz = (__builtin_bswap32(bsz) >> 16) * 16u;
    if (bea != img_ea || !bsz) return;
    if ((long)bsz > img_n) bsz = (uint32_t)img_n;
    const uint32_t cb = ctx->code_base & SPU_LS_MASK;
    if (cb + bsz > SPU_LS_SIZE) return;
    memcpy(ctx->ls + cb, img, bsz);
    n_done++;
}

static void jr_replay_one(const jr_file* f, jr_result* r, uint8_t* rec_ls, jr_slot* slot)
{
    jr_tls* t = jr_tls_get();
    spu_context* ctx = (spu_context*)_aligned_malloc(sizeof(spu_context), 64);
    spu_context_init(ctx, f->h->spu_id);
    jr_restore(ctx, f->st0);
    memcpy(ctx->gpr, f->gpr0, sizeof ctx->gpr);
    memcpy(ctx->ls, f->ls0, SPU_LS_SIZE);
    jr_pristine_binary(ctx);
    t->active = 1; t->ctx = ctx; t->recording = 0; t->replaying = 1; t->skip = 0;
    t->f = f; t->cur[0] = t->cur[1] = 0; t->failed = 0; t->done = 0; t->why[0] = 0;
    t->seg_end = 0; t->seg_entry_skip = 0; t->seg_nrets = 0; t->seg_ret_i = 0;
    for (int k = 0; k < s_fn_n; k++)        /* (Dead Souls) a segment: stopped at its end function's entry */
        if (s_fn[k].end && s_fn[k].img == f->h->ovl && (s_fn[k].addr == f->h->entry_pc || s_fn[k].any_start)) {
            for (int j = 0; j < 4; j++) if (s_fn[k].ends[j] && (s_fn[k].ends[j] == f->h->ret_pc || s_fn[k].ends[j] >= 0xFFFFFFFEu)) {
                t->seg_end = s_fn[k].end; t->seg_img = s_fn[k].img;
                memcpy(t->seg_ends, s_fn[k].ends, sizeof t->seg_ends);
                t->seg_entry_skip = s_fn[k].end >= 0xFFFFFFFEu;
                t->seg_link_end = s_fn[k].link_end;
                if (s_fn[k].end >= 0xFFFFFFFEu) {
                    t->seg_nrets = 0; t->seg_ret_i = 0;
                    t->seg_rets[t->seg_nrets++] = f->gpr0[0]._u32[0] & SPU_LS_MASK & ~3u;
                    uint32_t fr = f->gpr0[1]._u32[0] & SPU_LS_MASK & ~15u;
                    for (int d = 0; d < 15 && fr && fr < SPU_LS_SIZE - 32; d++) {
                        const uint8_t* q = f->ls0 + fr + 16;    /* this frame's link slot (the callee's saved LR) */
                        const uint32_t ln = ((uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]) & SPU_LS_MASK & ~3u;
                        if (ln && t->seg_nrets < 16) t->seg_rets[t->seg_nrets++] = ln;
                        const uint8_t* b = f->ls0 + fr;          /* the back chain */
                        const uint32_t nx = ((uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]) & SPU_LS_MASK & ~15u;
                        if (nx <= fr) break;
                        fr = nx;
                    }
                }
            }
        }
    AcquireSRWLockExclusive(&slot->lock); slot->ctx = ctx; slot->t0_ms = jr_ms_now(); ReleaseSRWLockExclusive(&slot->lock);
    const uint64_t q0 = jr_qpc();
    g_spu_native_ran = 0; t_dead_n = 0; t_primed_n = 0; t->guest_locked = 0; t->native_ran = 0; t->prime_ticks = 0; t->nat_atom = 0;
    t_api_pass = s_api_native ? 1 : 0; t_api_n = 0; t_api_i = 0; t_api_over = 0;
    if (jr_outputs()) { spu_native_replay_begin(ctx); jr_outputs_ls_skip(); }   /* guest memory as the recording saw it */
    const int halted = spu_run_with_halt(jr_replay_entry, ctx);
    if (g_spu_native_ran) __atomic_add_fetch(&s_native_jobs, 1, __ATOMIC_RELAXED);
    AcquireSRWLockExclusive(&slot->lock); slot->ctx = NULL; ReleaseSRWLockExclusive(&slot->lock);
    r->us = jr_ns(jr_qpc() - q0 - t->prime_ticks) / 1e3;
    t->active = 0; t->replaying = 0;
    r->rec_us = f->h->dur_ns / 1e3;
    if (t->failed) {
        r->pass = 0; snprintf(r->why, sizeof r->why, "%s", t->why);
    } else if ((halted && !t->seg_end) || !t->done) {
        r->pass = 0;
        snprintf(r->why, sizeof r->why, "the job did not return (halted=%d stop_request=%u status=0x%X pc=0x%05X)",
                 halted, ctx->stop_request, ctx->status, ctx->pc & SPU_LS_MASK);
    } else if ((jr_outputs() ? (jr_skip_protocol(t, 0), jr_skip_protocol(t, 1), 0) : 0),
               t->cur[0] != f->ns[0] || t->cur[1] != f->ns[1]) {
        r->pass = 0;
        const int s = t->cur[0] != f->ns[0] ? 0 : 1;
        const jr_ev* e = &f->ev[f->sidx[s][t->cur[s]]];
        snprintf(r->why, sizeof r->why, "missing operations: stream %d replayed %u of %u; next recorded %s 0x%X a=0x%X b=0x%X",
                 s, t->cur[s], f->ns[s], s_ev_name[e->type < 8 ? e->type : 0], e->ch, e->a, e->b);
    } else {
        memcpy(rec_ls, f->ls0, SPU_LS_SIZE);
        for (uint32_t i = 0; i < f->h->n_end_lines; i++) {
            uint32_t a; memcpy(&a, f->end_lines + 20 * i, 4);
            memcpy(rec_ls + (a & SPU_LS_MASK & ~15u), f->end_lines + 20 * i + 4, 16);
        }
        r->pass = jr_compare_end(f, ctx, rec_ls, r->why, sizeof r->why);
        if (r->pass == 1 && jr_outputs()) r->pass = jr_outputs_check(f, r->why, sizeof r->why);
    }
    if (s_api_native && r->pass == 1 && t_api_n > 0 && !t_api_over) {
        /* pass 2: the same job with the native runner's API */
        jr_guest_release(t);
        spu_mfc_release(ctx);
        spu_context_init(ctx, f->h->spu_id);
        jr_restore(ctx, f->st0);
        memcpy(ctx->gpr, f->gpr0, sizeof ctx->gpr);
        memcpy(ctx->ls, f->ls0, SPU_LS_SIZE);
        ctx->image_id = 199;                           /* WWS_NATIVE_IMAGE */
        /* the policy module was resident as a code span (image 3 at LS 0xA00): the native API
         * answers those addresses now, as in the runner's contexts */
        for (unsigned k = 0; k < SPU_RESIDENT_CODE_SLOTS; k++)
            if (ctx->resident_code[k].image_id == 3) memset(&ctx->resident_code[k], 0, sizeof ctx->resident_code[k]);
        ctx->ib_gen++;
        t->active = 1; t->ctx = ctx; t->recording = 0; t->replaying = 1; t->skip = 0;
        t->f = f; t->cur[0] = t->cur[1] = 0; t->failed = 0; t->done = 0; t->why[0] = 0;
        g_spu_native_ran = 0; t_dead_n = 0; t_primed_n = 0; t->guest_locked = 0; t->native_ran = 0; t->prime_ticks = 0; t->nat_atom = 0;
        t_adead_n = 0;
        jr_dead_add(0, 0x4000);                        /* the job manager's own local store */
        jr_dead_add(0x3F9B0, SPU_LS_SIZE);             /* its stack frames above the job's (r1 0x3F990 + link slot) */
        for (uint32_t q = 0; q < f->ns[1]; q++) {      /* what its interrupt handler loaded for the next job */
            const jr_ev* e = &f->ev[f->sidx[1][q]];
            if (e->type == EV_DMA && mfc_is_get(e->ch)) jr_dead_add(e->a & SPU_LS_MASK, (e->a & SPU_LS_MASK) + e->c);
        }
        t_api_pass = 2; t_api_i = 0;
        AcquireSRWLockExclusive(&slot->lock); slot->ctx = ctx; slot->t0_ms = jr_ms_now(); ReleaseSRWLockExclusive(&slot->lock);
        const int halted2 = spu_run_with_halt(jr_replay_entry, ctx);
        AcquireSRWLockExclusive(&slot->lock); slot->ctx = NULL; ReleaseSRWLockExclusive(&slot->lock);
        t->active = 0; t->replaying = 0;
        if (t->failed) {
            r->pass = 0; snprintf(r->why, sizeof r->why, "%s", t->why);
        } else if (halted2 || !t->done) {
            r->pass = 0; snprintf(r->why, sizeof r->why, "native API: the job did not return (pc=0x%05X)", ctx->pc & SPU_LS_MASK);
        } else if (t_api_i != t_api_n) {
            r->pass = 0; snprintf(r->why, sizeof r->why, "native API: %d of the lifted API's %d calls made", t_api_i, t_api_n);
        } else if (t->cur[0] != f->ns[0]) {
            r->pass = 0;
            const jr_ev* e = &f->ev[f->sidx[0][t->cur[0]]];
            snprintf(r->why, sizeof r->why, "native API: missing operations: replayed %u of %u; next recorded %s 0x%X a=0x%X b=0x%X",
                     t->cur[0], f->ns[0], s_ev_name[e->type < 8 ? e->type : 0], e->ch, e->a, e->b);
        } else {
            r->pass = jr_compare_end(f, ctx, rec_ls, r->why, sizeof r->why);
            if (!r->pass) {
                char tmp[sizeof r->why]; snprintf(tmp, sizeof tmp, "native API: %s", r->why);
                snprintf(r->why, sizeof r->why, "%s", tmp);
            }
        }
        if (r->pass == 1) __atomic_add_fetch(&s_api_jobs, 1, __ATOMIC_RELAXED);
    }
    t_api_pass = s_api_native ? 1 : 0; t_api_n = 0; t_api_over = 0; t_adead_n = 0;
    uint64_t h = 0xCBF29CE484222325ull;
    h = jr_fnv(h, ctx->gpr, sizeof ctx->gpr); h = jr_fnv(h, ctx->ls, SPU_LS_SIZE);
    h = jr_fnv(h, &r->pass, sizeof r->pass); h = jr_fnv(h, r->why, strlen(r->why));
    r->hash = h;
    jr_guest_release(t);
    t_dead_n = 0;
    spu_mfc_release(ctx);
    _aligned_free(ctx);
}

/* ---- worker pool ---- */
typedef struct {
    char (*paths)[1200];
    int n, repeat;
    jr_result* res;        /* n * repeat */
    volatile long next;
    volatile long done;
    volatile long nslot;
    jr_slot slot[64];
} jr_job_set;

static DWORD WINAPI jr_worker(LPVOID arg)
{
    jr_job_set* js = (jr_job_set*)arg;
    jr_slot* slot = &js->slot[__atomic_fetch_add(&js->nslot, 1, __ATOMIC_RELAXED) & 63];
    uint8_t* rec_ls = (uint8_t*)malloc(SPU_LS_SIZE);
    for (;;) {
        const long i = __atomic_fetch_add(&js->next, 1, __ATOMIC_RELAXED);
        if (i >= js->n) break;
        jr_file f; char err[256];
        if (!jr_file_load(js->paths[i], &f, err, sizeof err)) {
            for (int k = 0; k < js->repeat; k++) {
                jr_result* r = &js->res[(size_t)i * js->repeat + k];
                r->pass = -1; snprintf(r->why, sizeof r->why, "%s", err);
                const char* b = strrchr(js->paths[i], JR_SEP);
                snprintf(r->name, sizeof r->name, "%s", b ? b + 1 : js->paths[i]);
            }
            jr_file_free(&f);
            __atomic_add_fetch(&js->done, 1, __ATOMIC_RELAXED);
            continue;
        }
        if (s_break_get)   /* self-test: flip one bit in the middle of the first GET payload */
            for (uint32_t e = 0; e < f.h->n_ev; e++)
                if (f.ev[e].type == EV_DMA && f.ev[e].len && mfc_is_get(f.ev[e].ch)) {
                    ((uint8_t*)f.data)[f.ev[e].off + f.ev[e].len / 2] ^= 0x01;
                    break;
                }
        for (int k = 0; k < js->repeat; k++) {
            jr_result* r = &js->res[(size_t)i * js->repeat + k];
            r->ovl = f.h->ovl; r->entry = f.h->entry_pc;
            snprintf(r->name, sizeof r->name, "%s", f.name);
            if (s_interp && (f.h->n_irq || f.h->n_stop)) {
                r->pass = -2;
                snprintf(r->why, sizeof r->why, "skipped: %u interrupt(s), %u stop(s) (the interpreter takes no interrupts)",
                         f.h->n_irq, f.h->n_stop);
                continue;
            }
            jr_replay_one(&f, r, rec_ls, slot);
            if (k == 0) jr_native_pass(&f, r);   /* Track B2: the module's native C version, if it has one */
        }
        jr_file_free(&f);
        __atomic_add_fetch(&js->done, 1, __ATOMIC_RELAXED);
    }
    free(rec_ls);
    return 0;
}

static int jr_cmp_path(const void* a, const void* b) { return strcmp((const char*)a, (const char*)b); }

int spu_jobreplay_main(void)
{
    if (!(g_spu_jobrec_mode & SPU_JOBREC_REPLAY)) return -1;
    const char* e;
    int threads = (e = getenv("PS3_JOBREPLAY_THREADS")) ? atoi(e) : 2;
    int repeat = (e = getenv("PS3_JOBREPLAY_REPEAT")) ? atoi(e) : 1;
    const uint64_t timeout_ms = (e = getenv("PS3_JOBREPLAY_TIMEOUT_MS")) ? strtoull(e, 0, 0) : 20000;
    long per_mod = (e = getenv("PS3_JOBREPLAY_MAX")) ? strtol(e, 0, 0) : 0;
    s_break_get = (e = getenv("PS3_JOBREPLAY_BREAK")) && !strcmp(e, "get");
    s_interp = (e = getenv("PS3_JOBREPLAY_INTERP")) && *e == '1';
    s_api_native = (e = getenv("PS3_JOBREPLAY_API")) && !strcmp(e, "native");
    {   /* the native runner's job-manager API (libs/spurs/wws_native.c): recordings the runner made use it */
        extern void wws_native_api_register(void);
        wws_native_api_register();
    }
    if (s_api_native) jr_api_install();
    uint8_t want[JR_MAX_OVL];
    if ((e = getenv("PS3_JOBREPLAY_MOD")) && *e) { memset(want, 0, sizeof want); jr_parse_ids(e, want, 1); }
    else memset(want, 1, sizeof want);
    if (threads < 1) threads = 1;
    if (threads > 64) threads = 64;
    if (repeat < 1) repeat = 1;

    /* the recordings, sorted by name (= module, then sequence) */
#ifdef _WIN32
    char pat[1200]; snprintf(pat, sizeof pat, "%s\\*.jrec", s_dir);
    WIN32_FIND_DATAA fd; HANDLE fh = FindFirstFileA(pat, &fd);
    int cap = 1024, n = 0;
    char (*paths)[1200] = malloc((size_t)cap * sizeof *paths);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (n == cap) { cap *= 2; paths = realloc(paths, (size_t)cap * sizeof *paths); }
            snprintf(paths[n++], 1200, "%s\\%s", s_dir, fd.cFileName);
        } while (FindNextFileA(fh, &fd));
        FindClose(fh);
    }
#else
    /* the folder's files named *.jrec */
    int cap = 1024, n = 0;
    char (*paths)[1200] = malloc((size_t)cap * sizeof *paths);
    DIR* dh = opendir(s_dir);
    if (dh) {
        const struct dirent* de;
        while ((de = readdir(dh)) != NULL) {
            const size_t len = strlen(de->d_name);
            if (len <= 5 || strcmp(de->d_name + len - 5, ".jrec") != 0) continue;
            if (n == cap) { cap *= 2; paths = realloc(paths, (size_t)cap * sizeof *paths); }
            snprintf(paths[n++], 1200, "%s/%s", s_dir, de->d_name);
        }
        closedir(dh);
    }
#endif
    qsort(paths, (size_t)n, sizeof *paths, jr_cmp_path);
    /* module filter + per-module cap, by the ovl id in the file name */
    int m = 0; long per[JR_MAX_OVL]; memset(per, 0, sizeof per);
    for (int i = 0; i < n; i++) {
        const char* b = strrchr(paths[i], JR_SEP); b = b ? b + 1 : paths[i];
        int ovl = (!strncmp(b, "ovl", 3)) ? atoi(b + 3) : 0;
        if (ovl < 0 || ovl >= JR_MAX_OVL || !want[ovl]) continue;
        if (per_mod > 0 && per[ovl] >= per_mod) continue;
        per[ovl]++;
        if (m != i) memcpy(paths[m], paths[i], sizeof *paths);
        m++;
    }
    n = m;
    printf("[jobreplay] %d recording(s) in %s, %d thread(s), %d repeat(s)%s%s%s\n", n, s_dir, threads, repeat,
           s_break_get ? ", BREAK=get (self-test: every replay must fail)" : "",
           s_interp ? ", on the SPU INTERPRETER" : "",
           getenv("SPU_FLOAT_RZ") ? " (SPU_FLOAT_RZ set)" : "");
    fflush(stdout);
    jr_job_set js; memset(&js, 0, sizeof js);
    js.paths = paths; js.n = n; js.repeat = repeat;
    js.res = (jr_result*)calloc((size_t)n * repeat + 1, sizeof(jr_result));
    for (int i = 0; i < 64; i++) InitializeSRWLock(&js.slot[i].lock);
    const uint64_t q0 = jr_qpc();
    HANDLE* th = (HANDLE*)calloc((size_t)threads, sizeof(HANDLE));
    for (int i = 0; i < threads; i++)
        th[i] = CreateThread(NULL, 64u << 20, jr_worker, &js, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    long last = -1;
    uint64_t last_print = 0;
    while (WaitForMultipleObjects((DWORD)threads, th, TRUE, 250) == WAIT_TIMEOUT) {
        const uint64_t now = jr_ms_now();
        for (int i = 0; i < threads; i++) {   /* watchdog */
            jr_slot* sl = &js.slot[i];
            AcquireSRWLockExclusive(&sl->lock);
            if (sl->ctx && now - sl->t0_ms > timeout_ms)
                __atomic_store_n(&sl->ctx->stop_request, 1u, __ATOMIC_RELEASE);
            ReleaseSRWLockExclusive(&sl->lock);
        }
        long d = js.done;
        if (d != last && now - last_print >= 2000) {
            printf("[jobreplay] %ld / %d\n", d, n); fflush(stdout); last = d; last_print = now;
        }
    }
    for (int i = 0; i < threads; i++) CloseHandle(th[i]);
    const double secs = jr_ns(jr_qpc() - q0) / 1e9;

    /* report */
    char rp[1200];
    if ((e = getenv("PS3_JOBREPLAY_REPORT")) && *e) snprintf(rp, sizeof rp, "%s", e);
    else snprintf(rp, sizeof rp, "%s" JR_SEP_S "replay_report.txt", s_dir);
    FILE* out = fopen(rp, "w");
    long np = 0, nf = 0, nbad = 0, ndet = 0, nskip = 0;
    /* best = per recording the fastest of its repeats, averaged over the module's recordings:
     * the speed metric that other load on the machine disturbs least */
    struct { long n, pass, fail, nrec; double us, rec_us, best; int first_fail; uint32_t entry; } mod[JR_MAX_OVL];
    memset(mod, 0, sizeof mod);
    for (int i = 0; i < JR_MAX_OVL; i++) mod[i].first_fail = -1;
    for (int i = 0; i < n; i++) {
        const jr_result* r0 = &js.res[(size_t)i * repeat];
        for (int k = 1; k < repeat; k++)
            if (js.res[(size_t)i * repeat + k].hash != r0->hash || js.res[(size_t)i * repeat + k].pass != r0->pass) ndet++;
        { double b = -1; int o = 0;
          for (int k = 0; k < repeat; k++) {
              const jr_result* r = &js.res[(size_t)i * repeat + k];
              if (r->pass < 0) continue;
              o = r->ovl >= 0 && r->ovl < JR_MAX_OVL ? r->ovl : 0;
              if (b < 0 || r->us < b) b = r->us;
          }
          if (b >= 0) { mod[o].best += b; mod[o].nrec++; } }
        for (int k = 0; k < repeat; k++) {
            const jr_result* r = &js.res[(size_t)i * repeat + k];
            if (r->pass == -2) { nskip++; continue; }
            if (r->pass < 0) { nbad++; continue; }
            const int o = r->ovl >= 0 && r->ovl < JR_MAX_OVL ? r->ovl : 0;
            mod[o].n++; mod[o].entry = r->entry;
            mod[o].us += r->us; mod[o].rec_us += r->rec_us;
            if (r->pass) { mod[o].pass++; np++; }
            else { mod[o].fail++; nf++; if (mod[o].first_fail < 0) mod[o].first_fail = i * repeat + k; }
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        FILE* w = pass ? out : stdout;
        if (!w) continue;
        fprintf(w, "== job replay: %d recording(s) x %d, %.1f s, %d thread(s)%s%s\n", n, repeat, secs, threads,
                getenv("SPU_FLOAT_RZ") ? " [SPU_FLOAT_RZ set]" : "", s_interp ? " [SPU interpreter]" : "");
        fprintf(w, "%-6s %-8s %6s %6s %6s %10s %10s %10s\n", "ovl", "entry", "jobs", "pass", "FAIL", "rec_us", "replay_us", "best_us");
        for (int o = 0; o < JR_MAX_OVL; o++) {
            if (!mod[o].n) continue;
            fprintf(w, "%-6d 0x%05X  %6ld %6ld %6ld %10.1f %10.1f %10.1f\n", o, mod[o].entry, mod[o].n, mod[o].pass,
                    mod[o].fail, mod[o].rec_us / mod[o].n, mod[o].us / mod[o].n, mod[o].nrec ? mod[o].best / mod[o].nrec : 0.0);
        }
        fprintf(w, "TOTAL: %ld passed, %ld FAILED, %ld unreadable, %ld nondeterministic (repeat differs), %ld skipped\n",
                np, nf, nbad, ndet, nskip);
        if (s_native_jobs)
            fprintf(w, "native rewrites ran in %ld replayed job(s) (end registers compared: r0 r1 r3 r80..r127)\n",
                    s_native_jobs);
        if (s_api_native)
            fprintf(w, "native job-manager API (PS3_JOBREPLAY_API=native): %ld job(s) passed their second pass with the C API\n",
                    s_api_jobs);
        for (int o = 0; o < JR_MAX_OVL; o++) {   /* Track B2: the native job modules' pass */
            if (!s_nat_n[o]) continue;
            const wws_nmod* nm = wws_nmod_find(o);
            char rs[400] = ""; int rl = 0;
            for (int b = 0; b < 32 && rl < (int)sizeof rs - 40; b++) {
                if (!s_nat_why[o][b]) continue;
                const char* nmb = NULL;
                if (nm && nm->reasons) for (int q = 0; nm->reasons[q]; q++) if (q == b) { nmb = nm->reasons[q]; break; }
                rl += snprintf(rs + rl, sizeof rs - (size_t)rl, " %s:%ld", nmb ? nmb : "?", s_nat_why[o][b]);
            }
            fprintf(w, "[jobreplay] native %d (%s): %ld job(s): %ld exact, %ld declined%s%s%s, %ld WRONG; native %.2f us/job (best of repeats %.2f)\n",
                    o, nm ? nm->name : "?", s_nat_n[o], s_nat_ok[o], s_nat_decl[o], rl ? " (" : "", rl ? rs + 1 : "",
                    rl ? ")" : "", s_nat_fail[o], s_nat_ok[o] ? (double)s_nat_ns[o] / 1e3 / s_nat_ok[o] : 0.0,
                    s_nat_ok[o] ? (double)s_nat_best_ns[o] / 1e3 / s_nat_ok[o] : 0.0);
        }
        for (int o = 0; o < JR_MAX_OVL; o++) {
            if (mod[o].first_fail < 0) continue;
            const jr_result* r = &js.res[mod[o].first_fail];
            fprintf(w, "first FAIL of ovl %d: %s: %s\n", o, r->name, r->why);
        }
        if (pass) {   /* the file gets every result */
            for (int i = 0; i < n * repeat; i++) {
                const jr_result* r = &js.res[i];
                fprintf(w, "%s\t%s\t%.1f\t%.1f\t%016llX\t%s\n",
                        r->pass > 0 ? "PASS" : r->pass == 0 ? "FAIL" : r->pass == -2 ? "SKIP" : "BAD",
                        r->name, r->rec_us, r->us, (unsigned long long)r->hash, r->why);
            }
        }
        fflush(w);
    }
    if (out) fclose(out);
    printf("[jobreplay] report: %s\n", rp);
    fflush(stdout);
    return (nf || nbad || ndet || n == 0) ? 1 : 0;
}


/* (Dead Souls) a probe the lifted code can call at a function entry (a native rewrite that returns 0, see
 * tools/gs_task): while DS_GSTRACE runs, one GST_PROBE record (ch = tag, a = r3, b = r4, c = r5) with
 * 32 bytes at r4 and 128 bytes at r3. gs_task: tag 1 = 0x079B0, a worker (r3) takes a command (r4). */
__attribute__((visibility("default"))) void spu_gst_probe(spu_context* ctx, uint32_t tag)
{
    if (!(g_spu_jobrec_mode & SPU_JOBREC_TRACE) || !s_gst_f || t_gst_skip) return;
    if (gst_img_of(ctx) != s_gst_img && !gst_mine(ctx)) return;
    const uint32_t r3 = ctx->gpr[3]._u32[0] & SPU_LS_MASK, r4 = ctx->gpr[4]._u32[0] & SPU_LS_MASK;
    uint8_t pl[32 + 128];
    if (r4 + 32u <= SPU_LS_SIZE) memcpy(pl, ctx->ls + r4, 32); else memset(pl, 0, 32);
    if (r3 + 128u <= SPU_LS_SIZE) memcpy(pl + 32, ctx->ls + r3, 128); else memset(pl + 32, 0, 128);
    gst_write(ctx, GST_PROBE, tag, r3, r4, ctx->gpr[5]._u32[0], pl, sizeof pl);
}
