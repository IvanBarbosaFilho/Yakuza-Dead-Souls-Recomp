/* hle_test.c -- replays the oracle (gsoracle.py oracle.bin) through gs_hle_cmd: for every command, the
 * bytes the SPU read are put in guest memory, the bytes it wrote are poisoned, the HLE runs, and every
 * byte the SPU wrote must equal what the HLE wrote. Per type: commands, handled, passed, first failures. */
#include "gs_hle.h"
#include "spu_helpers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xmmintrin.h>
#include <time.h>

typedef struct { uint32_t ea, n; const uint8_t* b; } blk;
static long* atexit_hist_ptr;
static long long hle_ns[256];

static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
/* the task's local store at load time: the SPU ELF's PT_LOAD segments (32-bit, big-endian) */
static int load_ls(const char* path, uint8_t* ls)
{
    FILE* f = fopen(path, "rb");
    if (!f) { perror(path); return 0; }
    static uint8_t e[1 << 20];
    const size_t n = fread(e, 1, sizeof e, f); fclose(f);
    memset(ls, 0, 256 * 1024);
    const uint32_t phoff = be32(e + 28); const uint16_t phes = be16(e + 42), phn = be16(e + 44);
    for (int i = 0; i < phn; i++) {
        const uint8_t* ph = e + phoff + (size_t)i * phes;
        if (be32(ph) != 1) continue;
        const uint32_t off = be32(ph + 4), va = be32(ph + 8), fs = be32(ph + 16);
        if (off + fs <= n && va + fs <= 256 * 1024) memcpy(ls + va, e + off, fs);
    }
    return 1;
}

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: hle_test <spu_0003 elf> <oracle.bin> [type]\n"); return 2; }
    const int only = argc > 3 ? atoi(argv[3]) : -1;
    static uint8_t image[256 * 1024];
    if (!load_ls(argv[1], image)) return 2;
    argv++;
    FILE* f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    fseek(f, 0, SEEK_END); const long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t* buf = malloc((size_t)sz);
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) return 2;
    fclose(f);
    uint8_t* mem = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    uint8_t* ref = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) { perror("mmap"); return 2; }
    _mm_setcsr(0x1F80u | 0xE040u);        /* the SPU threads' MXCSR: round toward zero, FTZ, DAZ */
    /* GS_LS_SNAPSHOT=<file>: start from the task's own local store as the trace first saw it (its caches,
     * its shader ring cursor), the running workers dropped */
    const char* snap = getenv("GS_LS_SNAPSHOT");
    if (snap && *snap) {
        FILE* sf = fopen(snap, "rb");
        if (!sf || fread(image, 1, sizeof image, sf) != sizeof image) { fprintf(stderr, "bad snapshot\n"); return 2; }
        fclose(sf);
        /* idle: no worker running (count 0, all 12 on the free stack at pool+0x110, each with its buffer),
         * no DMA slot in use (12 x 64 B at the slot base, pool+0xB0) */
        const uint32_t P = 0xBC90;
        #define PUT32(a, v) do { uint32_t _v = (v); image[(a)] = _v >> 24; image[(a)+1] = _v >> 16; image[(a)+2] = _v >> 8; image[(a)+3] = _v; } while (0)
        PUT32(P + 0xC0, 0);
        for (int k = 0; k < 12; k++) {
            const uint32_t W = 0xBDD0 + 0x80 * k;
            memset(image + W, 0, 0x80);
            PUT32(W + 8, 0x38B80 + 0x800 * k);
            PUT32(P + 0x110 + 4 * k, W);
            PUT32(P + 0xE0 + 4 * k, 0);
        }
        const uint32_t slots = be32(image + P + 0xB0);
        PUT32(P + 0xB4, 0); PUT32(P + 0xB8, 0);
        for (int k = 0; k < 12; k++) memset(image + slots + 64 * k, 0, 4);
    }
    gs_hle h;
    if (!gs_hle_init(&h, mem, image)) return 2;
    long n[256] = {0}, handled[256] = {0}, pass[256] = {0}; int shown[256] = {0};
    /* index the stream: reads (time, offset) and commands (time, offset) */
    typedef struct { uint64_t t; long o; } rec;
    rec* gets = malloc(sizeof(rec) * (size_t)(sz / 24 + 1)); rec* cmds = malloc(sizeof(rec) * (size_t)(sz / 52 + 1));
    long ng_all = 0, nc_all = 0;
    for (long o = 0; o + 20 <= sz; ) {
        uint64_t t; memcpy(&t, buf + o + 4, 8);
        if (!memcmp(buf + o, "GGET", 4) || !memcmp(buf + o, "GRNG", 4)) { uint32_t len; memcpy(&len, buf + o + 16, 4); gets[ng_all++] = (rec){ t, o }; o += 20 + len; }
        else if (!memcmp(buf + o, "GCMD", 4)) {
            uint32_t np; memcpy(&np, buf + o + 16, 4);
            cmds[nc_all++] = (rec){ t, o };
            o += 20 + 32;
            for (uint32_t i = 0; i < np; i++) { uint32_t len; memcpy(&len, buf + o + 4, 4); o += 8 + len; }
        } else { fprintf(stderr, "bad record at %ld\n", o); return 2; }
    }
    /* GS_WINDOW_MS (trace time, default 30): the reads up to that long after a command are in memory
     * when it runs (the task reads its inputs after taking the command) */
    const char* we = getenv("GS_WINDOW_MS");
    const uint64_t win = (uint64_t)((we ? atof(we) : 30.0) * 1e6);
    long gi = 0;
    blk bl[4096];
    for (long ci = 0; ci < nc_all; ci++) {
        const long o0 = cmds[ci].o;
        while (gi < ng_all && gets[gi].t <= cmds[ci].t + win) {
            const long go = gets[gi].o; uint32_t ea, len; memcpy(&ea, buf + go + 12, 4); memcpy(&len, buf + go + 16, 4);
            /* a read goes to the memory; the SPU's fragment-program ring writes to the reference copy */
            memcpy((buf[go + 1] == 'R' ? ref : mem) + ea, buf + go + 20, len);
            gi++;
        }
        uint32_t np; memcpy(&np, buf + o0 + 16, 4);
        const uint8_t* cmd = buf + o0 + 20;
        long o = o0 + 52;
        uint32_t k = 0; const uint32_t ng = 0;
        for (uint32_t i = 0; i < np && k < 4096; i++, k++) {
            memcpy(&bl[k].ea, buf + o, 4); memcpy(&bl[k].n, buf + o + 4, 4); bl[k].b = buf + o + 8;
            o += 8 + bl[k].n;
        }
        const int ty = cmd[3] | (cmd[0] | cmd[1] | cmd[2] ? 255 : 0);
        n[ty & 255]++;
        if (only >= 0 && ty != only) { gs_hle_cmd(&h, cmd); continue; }   /* state only */
        for (uint32_t i = ng; i < k; i++) memset(mem + bl[i].ea, 0xCD, bl[i].n);
        struct timespec ta, tb; clock_gettime(CLOCK_MONOTONIC, &ta);
        const int hd = gs_hle_cmd(&h, cmd);
        clock_gettime(CLOCK_MONOTONIC, &tb);
        hle_ns[ty & 255] += (tb.tv_sec - ta.tv_sec) * 1000000000LL + (tb.tv_nsec - ta.tv_nsec);
        if (!hd) continue;
        handled[ty & 255]++;
        int ok = 1; uint32_t bad_ea = 0; uint8_t want = 0, got = 0;
        for (uint32_t i = ng; i < k && ok; i++)
            for (uint32_t j = 0; j < bl[i].n; j++) {
                const uint32_t ea = bl[i].ea + j;
                int later = 0;
                for (uint32_t q = i + 1; q < k; q++) if (ea >= bl[q].ea && ea < bl[q].ea + bl[q].n) { later = 1; break; }
                if (later) continue;
                if (mem[ea] != bl[i].b[j]) { ok = 0; bad_ea = ea; want = bl[i].b[j]; got = mem[ea]; break; }
            }
        if (!ok && ty == 5 && k >= 1) {
            /* the ring placement depends on the RSX's progress: equal if the HLE's program (at the address it
             * emitted) is the SPU's program (at the address the SPU emitted), byte for byte */
            uint32_t vs = 0, vh = 0, dst = be32(cmd + 16), len = be32(cmd + 24);
            uint8_t img[8]; int have = 0;
            int got_b = 0;
            for (uint32_t q = 0; q < 8; q++)                 /* the SPU's final bytes, from however many writes */
                for (uint32_t i = 0; i < k; i++)
                    if (bl[i].ea <= dst + q && dst + q < bl[i].ea + bl[i].n) { img[q] = bl[i].b[dst + q - bl[i].ea]; got_b |= 1 << q; }
            have = got_b == 0xFF;
            if (have && be32(img) == 0x000408E4u && be32(mem + dst) == 0x000408E4u) {
                vs = be32(img + 4); vh = be32(mem + dst + 4);
                const uint32_t es = 0x40500000u + (vs & ~3u), eh = 0x40500000u + (vh & ~3u);
                static long c_same, c_diff, c_unver, c_noref;
                int zero_h = 1, zero_s = 1;
                for (uint32_t q = 0; q < len && (zero_h || zero_s); q++) { if (mem[eh + q]) zero_h = 0; if (ref[es + q]) zero_s = 0; }
                if (zero_h) c_unver++;                       /* the HLE reused a program loaded before the trace */
                else if (zero_s) c_noref++;                  /* the SPU's program was written before the trace */
                else if (!memcmp(ref + es, mem + eh, len) && (vs & 3u) == (vh & 3u)) { c_same++; ok = 1; }
                else {
                    c_diff++;
                    if (getenv("GS_T5") && c_diff <= 2) {
                        fprintf(stderr, "DIFF spu @%08X hle @%08X len %u:", es, eh, len);
                        int shown_d = 0;
                        for (uint32_t q = 0; q + 4 <= len && shown_d < 12; q += 4)
                            if (memcmp(ref + es + q, mem + eh + q, 4)) { fprintf(stderr, " [%u: %08X/%08X]", q / 4, be32(ref + es + q), be32(mem + eh + q)); shown_d++; }
                        fprintf(stderr, "\n");
                    }
                }
                if (getenv("GS_T5")) { static int n5; if (++n5 % 500 == 0 || c_diff == 1)
                    fprintf(stderr, "type 5 by content: same %ld, different %ld, HLE reused a pre-trace program %ld, SPU's pre-trace %ld\n", c_same, c_diff, c_unver, c_noref); }
            }
        }
        if (ok) { pass[ty & 255]++; continue; }
        if (getenv("GS_FAIL_HIST")) { static long hist[16]; static int init; hist[ci * 16 / nc_all]++;
            if (!init++) atexit_hist_ptr = hist; }
        if (shown[ty & 255]++ < 3) {
            printf("type %d FAIL at 0x%08X: want %02X got %02X; cmd", ty, bad_ea, want, got);
            for (int i = 0; i < 32; i += 4) printf(" %02X%02X%02X%02X", cmd[i], cmd[i + 1], cmd[i + 2], cmd[i + 3]);
            printf("\n");
            for (uint32_t i = ng; i < k; i++) {
                printf("   spu %4u B @%08X:", bl[i].n, bl[i].ea);
                for (uint32_t j = 0; j < bl[i].n && j < 64; j += 4) printf(" %02X%02X%02X%02X", bl[i].b[j], bl[i].b[j+1], bl[i].b[j+2], bl[i].b[j+3]);
                printf("\n   hle          :");
                for (uint32_t j = 0; j < bl[i].n && j < 64; j += 4) printf(" %02X%02X%02X%02X", mem[bl[i].ea+j], mem[bl[i].ea+j+1], mem[bl[i].ea+j+2], mem[bl[i].ea+j+3]);
                printf("\n");
            }
        }
    }
    if (atexit_hist_ptr) { printf("failures by sixteenth of the trace:"); for (int i = 0; i < 16; i++) printf(" %ld", atexit_hist_ptr[i]); printf("\n"); }
    printf("type   commands  handled  passed\n");
    for (int t = 0; t < 256; t++)
        if (n[t]) printf("%4d %10ld %8ld %7ld%s   %.2f us/command\n", t, n[t], handled[t], pass[t], handled[t] && pass[t] == handled[t] ? "  OK" : "    ",
                         handled[t] ? hle_ns[t] / 1e3 / handled[t] : 0.0);
    { long long ns = 0; long cn = 0; for (int t = 0; t < 256; t++) { ns += hle_ns[t]; cn += handled[t]; }
      printf("all: %ld commands, %.1f ms in the HLE, %.2f us/command\n", cn, ns / 1e6, cn ? ns / 1e3 / cn : 0.0); }
    return 0;
}
