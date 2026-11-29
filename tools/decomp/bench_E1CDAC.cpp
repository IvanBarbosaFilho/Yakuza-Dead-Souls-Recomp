/* bench_E1CDAC.cpp -- the lifted func_00E1CDAC against native_E1CDAC: same outputs on random and
 * edge-case inputs, and ns per call. Build: ./build.sh bench_E1CDAC */
/* lifted_E1CDAC.inc brings ppu_recomp.h with the lifted file prologue */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "lifted_E1CDAC.inc"
#include "native_E1CDAC.inc"

static uint8_t* mem;
static uint32_t rnd_state = 12345;
static uint32_t rnd() { rnd_state ^= rnd_state << 13; rnd_state ^= rnd_state >> 17; rnd_state ^= rnd_state << 5; return rnd_state; }
static void put_f(uint32_t ea, float f) { uint32_t u; memcpy(&u, &f, 4); u = __builtin_bswap32(u); memcpy(mem + ea, &u, 4); }
static void put_u(uint32_t ea, uint32_t u) { u = __builtin_bswap32(u); memcpy(mem + ea, &u, 4); }
static float rf(int mode) {
    switch (mode) {
    case 0: return ((int)(rnd() % 20001) - 10000) / 100.0f;
    case 1: { uint32_t u = rnd(); float f; memcpy(&f, &u, 4); return f; }        /* any bits: NaN, inf, denormal */
    default: { uint32_t u = rnd() % 0x00800000u | (rnd() & 0x80000000u); float f; memcpy(&f, &u, 4); return (rnd() & 3) ? ((int)(rnd() % 201) - 100) / 10.0f : f; }
    }
}
int main(int argc, char** argv)
{
    const size_t MB = 64u << 20;
    mem = (uint8_t*)aligned_alloc(4096, MB); memset(mem, 0, MB);
    vm_base = mem;
    /* the TOC: r2 = 0x100000; the two permute pointers at r2-0x7EB8 / r2-0x7EB4 -- the game's
     * constants, read from the EBOOT by the caller (argv[1], argv[2]: the 16 bytes each, hex) */
    const uint32_t r2 = 0x100000, p1 = 0x200000, p2 = 0x200010;
    put_u(r2 - 0x7EB8, p1); put_u(r2 - 0x7EB4, p2);
    for (int k = 0; k < 16; k++) { unsigned b; sscanf(argv[1] + 2 * k, "%2x", &b); mem[p1 + k] = b; sscanf(argv[2] + 2 * k, "%2x", &b); mem[p2 + k] = b; }
    const int N = 4096; const uint32_t base = 0x300000;
    long bad = 0, ones = 0, total = 0;
    for (int mode = 0; mode < 3; mode++) for (int rep = 0; rep < 200; rep++) {
        for (int i = 0; i < N; i++) for (int j = 0; j < 16; j++) put_f(base + i * 64 + j * 4, rf(mode));
        for (int i = 0; i + 1 < N; i++) {
            ppu_context a, b; memset(&a, 0, sizeof a);
            for (int r = 0; r < 32; r++) { a.gpr[r] = rnd(); for (int l = 0; l < 4; l++) a.vr[r].w[l] = rnd(); }
            a.gpr[2] = r2; a.gpr[3] = base + i * 64; a.gpr[4] = base + (i + 1) * 64 - (rnd() & 1) * 32; a.vscr = VMX_NJ; a.cr = rnd();
            b = a;
            lifted_00E1CDAC(&a); native_00E1CDAC(&b);
            total++; ones += a.gpr[3] & 1;
            if (memcmp(&a, &b, sizeof a)) { if (bad++ < 5) { fprintf(stderr, "mismatch mode %d: r3 %llx/%llx cr %x/%x\n", mode, (unsigned long long)a.gpr[3], (unsigned long long)b.gpr[3], a.cr, b.cr);
                for (int r = 0; r < 32; r++) if (memcmp(&a.vr[r], &b.vr[r], 16)) fprintf(stderr, "   v%d %08x %08x %08x %08x / %08x %08x %08x %08x\n", r, a.vr[r].w[0], a.vr[r].w[1], a.vr[r].w[2], a.vr[r].w[3], b.vr[r].w[0], b.vr[r].w[1], b.vr[r].w[2], b.vr[r].w[3]);
                for (int r = 0; r < 32; r++) if (a.gpr[r] != b.gpr[r]) fprintf(stderr, "   r%d %llx / %llx\n", r, (unsigned long long)a.gpr[r], (unsigned long long)b.gpr[r]); } }
        }
    }
    printf("check: %ld calls, %ld true, %ld mismatches\n", total, ones, bad);
    /* timing: realistic inputs (mode 0), the same call sequence for both */
    for (int i = 0; i < N; i++) for (int j = 0; j < 16; j++) put_f(base + i * 64 + j * 4, rf(0));
    ppu_context c; memset(&c, 0, sizeof c); c.gpr[2] = r2; c.vscr = VMX_NJ;
    for (int which = 0; which < 2; which++) for (int pass = 0; pass < 3; pass++) {
        struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
        long acc = 0; const int R = 2000;
        for (int r = 0; r < R; r++) for (int i = 0; i + 1 < N; i++) {
            c.gpr[3] = base + i * 64; c.gpr[4] = base + (i + 1) * 64;
            if (which) native_00E1CDAC(&c); else lifted_00E1CDAC(&c);
            acc += c.gpr[3];
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        const double ns = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / ((double)R * (N - 1));
        printf("%s: %.2f ns/call (acc %ld)\n", which ? "native" : "lifted", ns, acc);
    }
    return 0;
}
