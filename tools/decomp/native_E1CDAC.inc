/* native_E1CDAC.inc -- func_00E1CDAC (the game's box overlap test, VMX) decompiled.
 *
 *   r3 -> box B { center c_b, half-extent e_b } (two vec4), r4 -> box A { min, (pad), max }
 *   m = (A.min + A.max) / 2, h = m - A.min, d = m - B.c
 *   1. |d| <= e_b + |h| on x, y, z          (the axes of the boxes)
 *   2. |d x h| <= e_b' (|h| + 2^-16)'        (the cross-product axes; ' = the game's two permutes)
 *   r3 = 1 when both hold.
 *
 * Every value is computed once, in host lanes (the lifted code byte-swaps around every VMX op);
 * the registers the lifted function leaves behind are written the same. Anything the plain
 * arithmetic would not give exactly as the VMX rules do -- a denormal or a NaN anywhere, the
 * permute vectors not the game's constants -- goes to the lifted function (NATIVE_FALLBACK). */
#ifndef NATIVE_FALLBACK
#define NATIVE_FALLBACK(ctx) lifted_00E1CDAC(ctx)
#endif
static inline __attribute__((always_inline)) __m128i n_bsw(__m128i x) {
    return _mm_shuffle_epi8(x, _mm_set_epi8(12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3));
}
static inline __attribute__((always_inline)) __m128i n_ld(const uint8_t* vb, uint32_t ea) {
    return n_bsw(_mm_loadu_si128((const __m128i*)(vb + (ea & ~0xFu))));
}
/* nonzero lanes: a denormal or a NaN (the lanes the VMX rules treat specially) */
static inline __attribute__((always_inline)) __m128i n_spec(__m128 z) {
    const __m128 az = _mm_and_ps(z, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    return _mm_and_si128(_mm_castps_si128(_mm_cmp_ps(az, _mm_castsi128_ps(_mm_set1_epi32(0x00800000)), _CMP_NGE_UQ)),
                         _mm_castps_si128(az));
}
static inline __attribute__((always_inline)) void n_st(ppu_vr* r, __m128i x) { _mm_storeu_si128((__m128i*)r, n_bsw(x)); }
#define N_F(x) _mm_castsi128_ps(x)
#define N_I(x) _mm_castps_si128(x)

static void native_00E1CDAC(ppu_context* ctx)
{
    const uint8_t* vb = vm_base;
    const uint32_t r3 = (uint32_t)ctx->gpr[3], r4 = (uint32_t)ctx->gpr[4];
    const __m128 zero = _mm_setzero_ps(), half = _mm_set1_ps(0.5f);
    const __m128i absm = _mm_set1_epi32(0x7FFFFFFF);
    const __m128i a0 = n_ld(vb, r4), a2 = n_ld(vb, r4 + 0x20), b0 = n_ld(vb, r3), b1 = n_ld(vb, r3 + 0x10);
    __m128i sp = _mm_or_si128(_mm_or_si128(n_spec(N_F(a0)), n_spec(N_F(a2))), _mm_or_si128(n_spec(N_F(b0)), n_spec(N_F(b1))));
    const __m128 sum = _mm_add_ps(N_F(a0), N_F(a2));
    const __m128 m = _mm_fmadd_ps(sum, half, zero);
    const __m128 h = _mm_sub_ps(m, N_F(a0)), d = _mm_sub_ps(m, N_F(b0));
    const __m128i ah = _mm_and_si128(N_I(h), absm), ad = _mm_and_si128(N_I(d), absm);
    const __m128 s = _mm_add_ps(N_F(b1), N_F(ah));
    sp = _mm_or_si128(sp, _mm_or_si128(_mm_or_si128(n_spec(sum), n_spec(m)), _mm_or_si128(_mm_or_si128(n_spec(h), n_spec(d)), n_spec(s))));
    const __m128i z4 = _mm_setzero_si128();
    const __m128i t1a = _mm_alignr_epi8(ad, z4, 12), t1b = _mm_alignr_epi8(N_I(s), z4, 12);   /* [0, x, y, z] */
    if (__builtin_expect(!_mm_testz_si128(sp, sp), 0)) { NATIVE_FALLBACK(ctx); return; }
    const __m128 c1 = _mm_cmp_ps(N_F(t1b), N_F(t1a), _CMP_GE_OQ);
    const int m1 = _mm_movemask_ps(c1);
    const __m128i ones = _mm_set1_epi32(1);
    if (m1 != 15) {
        ctx->gpr[3] = 0; ctx->gpr[9] = 0;
        n_st(&ctx->vr[0], N_I(c1)); n_st(&ctx->vr[1], t1a); n_st(&ctx->vr[7], z4); n_st(&ctx->vr[8], b1);
        n_st(&ctx->vr[9], ones); n_st(&ctx->vr[10], N_I(h)); n_st(&ctx->vr[11], N_I(d)); n_st(&ctx->vr[12], b0);
        n_st(&ctx->vr[13], ah);
        ctx->cr = (ctx->cr & ~0x000000F0u) | ((uint32_t)((m1 == 0) << 1) << 4);
        return;
    }
    /* the cross-product axes */
    const uint32_t r2 = (uint32_t)ctx->gpr[2];
    const uint32_t p1 = __builtin_bswap32(*(const uint32_t*)(vb + (uint32_t)(r2 - 0x7EB8)));
    const uint32_t p2 = __builtin_bswap32(*(const uint32_t*)(vb + (uint32_t)(r2 - 0x7EB4)));
    const __m128i P1raw = _mm_loadu_si128((const __m128i*)(vb + (p1 & ~0xFu)));
    const __m128i P2raw = _mm_loadu_si128((const __m128i*)(vb + (p2 & ~0xFu)));
    /* the game's constants: P1 = words {0,1,0,3}, P2 = words {1,2,2,3} */
    const __m128i P1want = _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 12, 13, 14, 15);
    const __m128i P2want = _mm_setr_epi8(4, 5, 6, 7, 8, 9, 10, 11, 8, 9, 10, 11, 12, 13, 14, 15);
    if (__builtin_expect(!_mm_testc_si128(_mm_and_si128(_mm_cmpeq_epi8(P1raw, P1want), _mm_cmpeq_epi8(P2raw, P2want)), _mm_set1_epi32(-1)), 0)) {
        NATIVE_FALLBACK(ctx); return;
    }
    const __m128 eps = _mm_set1_ps(1.0f / 65536.0f);
    const __m128 hr = N_F(_mm_shuffle_epi32(N_I(h), _MM_SHUFFLE(1, 0, 2, 1)));   /* [h1, h2, h0, h1] */
    const __m128 dr = N_F(_mm_shuffle_epi32(N_I(d), _MM_SHUFFLE(1, 0, 2, 1)));
    const __m128 x1 = _mm_fmadd_ps(d, hr, zero);         /* d * h' */
    const __m128 x0 = _mm_fmadd_ps(h, dr, zero);         /* h * d' */
    const __m128 e = _mm_add_ps(N_F(ah), eps);
    const __m128 bp2 = N_F(_mm_shuffle_epi32(b1, _MM_SHUFFLE(3, 2, 2, 1)));
    const __m128 x = _mm_sub_ps(x1, x0);
    const __m128 ep1 = N_F(_mm_shuffle_epi32(N_I(e), _MM_SHUFFLE(3, 0, 1, 0)));
    const __m128 bp1 = N_F(_mm_shuffle_epi32(b1, _MM_SHUFFLE(3, 0, 1, 0)));
    const __m128 ep2 = N_F(_mm_shuffle_epi32(N_I(e), _MM_SHUFFLE(3, 2, 2, 1)));
    const __m128 y13 = _mm_fmadd_ps(bp2, ep1, zero);
    const __m128 y0 = _mm_fmadd_ps(bp1, ep2, zero);
    const __m128i ax = _mm_and_si128(N_I(x), absm);
    const __m128 r = _mm_add_ps(y0, y13);
    __m128i sp2 = _mm_or_si128(_mm_or_si128(n_spec(x1), n_spec(x0)), _mm_or_si128(n_spec(e), n_spec(x)));
    sp2 = _mm_or_si128(sp2, _mm_or_si128(_mm_or_si128(n_spec(y13), n_spec(y0)), n_spec(r)));
    if (__builtin_expect(!_mm_testz_si128(sp2, sp2), 0)) { NATIVE_FALLBACK(ctx); return; }
    const __m128i t2a = _mm_alignr_epi8(ax, z4, 12), t2b = _mm_alignr_epi8(N_I(r), z4, 12);
    const __m128 c2 = _mm_cmp_ps(N_F(t2b), N_F(t2a), _CMP_GE_OQ);
    const int m2 = _mm_movemask_ps(c2);
    const uint64_t res = m2 == 15;
    ctx->gpr[3] = res; ctx->gpr[9] = res; ctx->gpr[11] = p2;
    n_st(&ctx->vr[0], N_I(c2)); n_st(&ctx->vr[1], t2a); n_st(&ctx->vr[7], z4); n_st(&ctx->vr[8], b1);
    n_st(&ctx->vr[9], ones); n_st(&ctx->vr[10], N_I(ep1));
    _mm_storeu_si128((__m128i*)&ctx->vr[11], P2raw);
    n_st(&ctx->vr[12], N_I(ep2)); n_st(&ctx->vr[13], N_I(y13));
    ctx->cr = (ctx->cr & ~0x000000F0u) | ((uint32_t)((m2 == 15) << 3 | (m2 == 0) << 1) << 4);
}
