/* bench_dispatch.c -- what the RSX thread pays to decode gs_task's command words: the recorded blocks
 * (extract_blocks.py) walked header by header through the engine's rsx_dispatch_burst, no-op sink.
 *   bench_dispatch <blocks.bin> <trace seconds> */
#include "rsx_dispatch.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static void nop_clear(void* u, const rsx_dispatch* r, u32 m) {}
static void nop_begin(void* u, const rsx_dispatch* r, u32 p) {}
static void nop_end(void* u, const rsx_dispatch* r) {}
static void nop_da(void* u, const rsx_dispatch* r, u32 a, u32 b) {}
static void nop_ia(void* u, const rsx_dispatch* r, const u8* d, u32 n) {}
static void nop_flip(void* u, const rsx_dispatch* r, u32 a) {}
int main(int argc, char** argv)
{
    FILE* f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char* buf = malloc(sz); fread(buf, 1, sz, f); fclose(f);
    const double secs = atof(argv[2]);
    rsx_dispatch_sink sink = { 0, nop_clear, nop_begin, nop_end, nop_da, nop_da, nop_ia, nop_flip };
    rsx_dispatch* rsx = calloc(1, sizeof *rsx); rsx_dispatch_init(rsx, &sink);
    rsx->no_seen = 1;   /* as in the game (PS3RECOMP_DSP_SEEN unset) */
    long words = 0, hdrs = 0;
    for (int pass = 0; pass < 6; pass++) {
        struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
        words = hdrs = 0;
        for (long p = 0; p + 4 <= sz;) {
            u32 len; memcpy(&len, buf + p, 4); p += 4;
            const u32* w = (const u32*)(buf + p); const u32 n = len / 4; p += len;
            for (u32 i = 0; i < n;) {
                const u32 h = __builtin_bswap32(w[i]);
                if ((h & 0xE0000003u) == 0x20000000u || (h & 3u) == 1u || (h & 3u) == 2u || h == 0x00020000u) { i++; continue; }   /* jump / call / return */
                const u32 cnt = (h >> 18) & 0x7FFu, m = h & 0xFFFCu, incr = (h >> 29) == 0;
                if (!cnt) { i++; continue; }
                if (i + 1 + cnt > n) break;
                rsx_dispatch_burst(rsx, ((h >> 13) & 7u) << 13 | (m & 0x1FFCu), incr, w + i + 1, cnt);
                words += cnt + 1; hdrs++; i += 1 + cnt;
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        const double ms = ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
        printf("pass %d: %ld headers, %ld words in %.2f ms -> %.2f ns/word; %.3f core at the trace's rate\n",
               pass, hdrs, words, ms, ms * 1e6 / words, ms / 1e3 / secs);
    }
}
