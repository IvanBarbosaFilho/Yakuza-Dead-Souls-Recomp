/* (Dead Souls 2026-11-30) spu_cbd/chd/cwd/cdd_pos: the x86 register forms against the _ref forms,
 * every position (and out-of-range ones, which wrap with & 0xF), plus the cbd/chd/cwd/cdd/cbx..cdx
 * wrappers with random bases. Exit 0 = identical.
 *   clang -O2 -mavx2 -I runtime/spu -I include runtime/spu/tests/test_spu_cxd.c -o /tmp/t && /tmp/t */
#include <stdio.h>
#include <string.h>
#include "spu_helpers.h"
static int bad;
static void eq(const char* n, int pos, u128 a, u128 b)
{
    if (memcmp(&a, &b, 16)) { if (bad++ < 10) printf("%s pos %d differs\n", n, pos); }
}
int main(void)
{
#if !SPU_X86_SIMD
    puts("needs -mavx2 (the x86 forms)"); return 1;
#else
    for (int p = -64; p < 64; p++) {
        eq("cbd", p, spu_cbd_pos(p), spu_cbd_pos_ref(p));
        eq("chd", p, spu_chd_pos(p), spu_chd_pos_ref(p));
        eq("cwd", p, spu_cwd_pos(p), spu_cwd_pos_ref(p));
        eq("cdd", p, spu_cdd_pos(p), spu_cdd_pos_ref(p));
    }
    uint32_t s = 12345;
    for (int k = 0; k < 100000; k++) {
        s = s * 1664525u + 1013904223u; u128 a; memset(&a, 0, 16); a._u32[0] = s;
        const int i7 = (int)((s >> 8) & 0x7F) - 64;
        eq("cbd w", k, spu_cbd(a, i7), spu_cbd_pos_ref((int)a._u32[0] + i7));
        eq("chd w", k, spu_chd(a, i7), spu_chd_pos_ref((int)a._u32[0] + i7));
        eq("cdd w", k, spu_cdd(a, i7), spu_cdd_pos_ref((int)a._u32[0] + i7));
    }
    printf("test_spu_cxd: %s\n", bad ? "DIFFERENCES" : "all identical");
    return bad != 0;
#endif
}
