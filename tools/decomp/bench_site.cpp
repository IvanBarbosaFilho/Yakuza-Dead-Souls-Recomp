/* bench_site.cpp -- the cost of a lifted call site around func_00E1CDAC: the site at 0x00E1D8B8
 * (ppu_recomp_030.cpp) as the lifter writes it (spill to ctx, call, reload every volatile and the
 * non-volatile vector registers), against the same work with the leaf inlined on locals. */
#include "lifted_E1CDAC.inc"
#include "native_E1CDAC.inc"
#include <time.h>
static uint8_t* mem;
static void put_f(uint32_t ea, float f) { uint32_t u; memcpy(&u, &f, 4); u = __builtin_bswap32(u); memcpy(mem + ea, &u, 4); }
static void put_u(uint32_t ea, uint32_t u) { u = __builtin_bswap32(u); memcpy(mem + ea, &u, 4); }
__attribute__((noinline)) static long site_lifted(ppu_context* ctx, int n, uint32_t base)
{
    uint64_t r0 = 0, r1 = ctx->gpr[1], r2 = ctx->gpr[2], r3 = 0, r4 = 0, r6 = 0, r7 = 0, r8 = 0, r9 = 0, r10 = 0, r11 = 0; uint32_t xca = 0, cr6 = 0, cr7 = 0;
    ppu_vr v0 = ctx->vr[0], v1 = ctx->vr[1], v5 = ctx->vr[5], v6 = ctx->vr[6], v7 = ctx->vr[7], v8 = ctx->vr[8], v9 = ctx->vr[9], v10 = ctx->vr[10], v11 = ctx->vr[11], v12 = ctx->vr[12], v13 = ctx->vr[13];
    ppu_vr v20 = ctx->vr[20], v21 = ctx->vr[21], v22 = ctx->vr[22], v23 = ctx->vr[23], v24 = ctx->vr[24], v25 = ctx->vr[25], v26 = ctx->vr[26], v27 = ctx->vr[27], v28 = ctx->vr[28], v29 = ctx->vr[29], v30 = ctx->vr[30], v31 = ctx->vr[31];
    long acc = 0;
    for (int i = 0; i < n; i++) {
        r3 = base + i * 64; r4 = base + (i + 1) * 64;
        ctx->lr = 0x00E1D8B8; ctx->vr[31] = v31; ctx->gpr[3] = r3; ctx->gpr[4] = r4; ctx->vr[0] = v0; ctx->vr[1] = v1; ctx->vr[9] = v9; ctx->vr[10] = v10; ctx->vr[11] = v11; ctx->vr[12] = v12; ctx->vr[13] = v13; NATIVE_OR_LIFTED(ctx); r0 = ctx->gpr[0]; r1 = ctx->gpr[1]; r2 = ctx->gpr[2]; r3 = ctx->gpr[3]; r4 = ctx->gpr[4]; r6 = ctx->gpr[6]; r7 = ctx->gpr[7]; r8 = ctx->gpr[8]; r9 = ctx->gpr[9]; r10 = ctx->gpr[10]; r11 = ctx->gpr[11]; v0 = ctx->vr[0]; v1 = ctx->vr[1]; v5 = ctx->vr[5]; v6 = ctx->vr[6]; v7 = ctx->vr[7]; v8 = ctx->vr[8]; v9 = ctx->vr[9]; v10 = ctx->vr[10]; v11 = ctx->vr[11]; v12 = ctx->vr[12]; v13 = ctx->vr[13]; xca = ctx->xer & 0x20000000u; cr6 = (ctx->cr >> 4) & 0xFu; cr7 = ctx->cr & 0xFu; v20 = ctx->vr[20]; v21 = ctx->vr[21]; v22 = ctx->vr[22]; v23 = ctx->vr[23]; v24 = ctx->vr[24]; v25 = ctx->vr[25]; v26 = ctx->vr[26]; v27 = ctx->vr[27]; v28 = ctx->vr[28]; v29 = ctx->vr[29]; v30 = ctx->vr[30]; v31 = ctx->vr[31];
        acc += r3 + (v0.w[0] ^ v1.w[1] ^ v9.w[2] ^ v12.w[3] ^ v20.w[0] ^ v31.w[1]) + cr6 + r9 + r11;
        __asm__ volatile("" : "+m"(*ctx));   /* the caller's own code between calls */
    }
    (void)r0; (void)r1; (void)r2; (void)r4; (void)r6; (void)r7; (void)r8; (void)r10; (void)xca; (void)cr7; (void)v5; (void)v6; (void)v7; (void)v8; (void)v10; (void)v11; (void)v13;
    (void)v21; (void)v22; (void)v23; (void)v24; (void)v25; (void)v26; (void)v27; (void)v28; (void)v29; (void)v30;
    return acc;
}
int main()
{
    mem = (uint8_t*)aligned_alloc(4096, 64u << 20); memset(mem, 0, 64u << 20); vm_base = mem;
    const uint32_t r2 = 0x100000, p1 = 0x200000, p2 = 0x200010, base = 0x300000; const int N = 4096;
    put_u(r2 - 0x7EB8, p1); put_u(r2 - 0x7EB4, p2);
    const uint8_t P1[16] = {0,1,2,3,4,5,6,7,0,1,2,3,12,13,14,15}, P2[16] = {4,5,6,7,8,9,10,11,8,9,10,11,12,13,14,15};
    memcpy(mem + p1, P1, 16); memcpy(mem + p2, P2, 16);
    uint32_t s = 1; for (int i = 0; i < N * 16; i++) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; put_f(base + i * 4, ((int)(s % 20001) - 10000) / 100.0f); }
    static ppu_context c; memset(&c, 0, sizeof c); c.gpr[2] = r2; c.vscr = VMX_NJ;
    for (int pass = 0; pass < 3; pass++) {
        struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
        long acc = 0; for (int r = 0; r < 2000; r++) acc += site_lifted(&c, N - 1, base);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        printf("%s site: %.2f ns/call (acc %ld)\n", SITE_NAME, ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / (2000.0 * (N - 1)), acc);
    }
}
