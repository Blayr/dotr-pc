/* vu1hle.h - the game's VU1 draw methods done in plain C instead of running the microprogram (included by vu1.c).
 *
 * The game has one VU1 program: a dispatcher at micro address 0 jumps to the draw method in VU memory word 0
 * (RhVu1Mac_ChangeDrawMethod). docs/NATIVE_GFX.md reads the methods; this file does 0x030, 0x1A4 and the battles'
 * lit 0x274 (see each function); for method 0x030 (transform,
 * directional light colour over an ambient, fog, perspective texture coordinates) with the same arithmetic as the
 * VU (round toward zero, flush to zero: the run's SSE mode, the same operations in the same order), so its output is
 * bit-identical to the interpreter's. Anything outside what it handles (the skinned loop, batches of fewer than two
 * vertices, any value at or beyond FLT_MAX, an Inf/NaN/denormal input) is left to the interpreter: nothing is
 * written until the whole run has been worked out.
 *
 *   DOTR_VU1HLE=0       off (the interpreter / translated microprogram for everything)
 *   DOTR_VU1HLE=verify  every run both ways from the same state: VU memory, the GIF packet, the carried matrix
 *                       registers and the end pc must match; differences are logged (the first 20 in detail).
 *                       verify:N checks one run in N (the others in C), for long runs
 *
 * State a method leaves for later runs: the matrices (vf24-30, vf16-19: a batch header of 0x7FFF reuses them) and
 * the end pc (the E bit's delay slot branches to 0, so MSCNT restarts at the dispatcher). Temporaries are not kept;
 * no method reads one before writing it.
 */
#ifndef DOTR_VU1HLE_H
#define DOTR_VU1HLE_H

static int hle_mode = -1;          /* 0 off, 1 on, 2 verify */
static unsigned hle_every = 1, hle_seen;   /* verify:N checks one run in N */
/* hle_runs, hle_declined: vu1.c (the stats line) */

#define HLE_MAXQ 1024
static u32 hle_waddr[HLE_MAXQ];    /* the run's memory writes, committed at the end */
static vu_vec hle_wval[HLE_MAXQ];
static int hle_nw;
#define DECLINE(r) do { hle_why[r]++; return 0; } while (0)

static __forceinline __m128 h_ld(u32 q) { return _mm_loadu_ps((const float *)(vu1.mem + ((q * 16u) & (VU1_MEM_BYTES - 1)))); }
static __forceinline __m128i h_ldi(u32 q) { return _mm_loadu_si128((const __m128i *)(vu1.mem + ((q * 16u) & (VU1_MEM_BYTES - 1)))); }
static __forceinline __m128 h_bc(__m128 v, int i)
{
    switch (i) {
    case 0: return _mm_shuffle_ps(v, v, 0x00);
    case 1: return _mm_shuffle_ps(v, v, 0x55);
    case 2: return _mm_shuffle_ps(v, v, 0xAA);
    default: return _mm_shuffle_ps(v, v, 0xFF);
    }
}
/* lanes (bit 0 = x) at or beyond FLT_MAX, NaN included: such a run goes to the interpreter (its exact path) */
static __forceinline int h_big(__m128 v) { return _mm_movemask_ps(_mm_castsi128_ps(big4(v))); }
/* lanes holding a denormal, Inf or NaN (an input the interpreter would clamp with vf_in) */
static __forceinline int h_odd(__m128 v)
{
    __m128i e = _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7F800000));
    __m128i m = _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7FFFFFFF));
    __m128i inf = _mm_cmpeq_epi32(e, _mm_set1_epi32(0x7F800000));
    __m128i den = _mm_andnot_si128(_mm_cmpeq_epi32(m, _mm_setzero_si128()), _mm_cmpeq_epi32(e, _mm_setzero_si128()));
    return _mm_movemask_ps(_mm_castsi128_ps(_mm_or_si128(inf, den)));
}
/* MAX / MINI on ordinary values: fs's bits when the comparison holds (ties included), else ft's */
static __forceinline __m128 h_max(__m128 a, __m128 b) { __m128 m = _mm_cmpge_ps(a, b); return _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b)); }
static __forceinline __m128 h_min(__m128 a, __m128 b) { __m128 m = _mm_cmple_ps(a, b); return _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b)); }
/* FTOI0/4: as the interpreter's (vf_in, scale, truncate, saturate at 2^31) */
static __forceinline __m128i h_ftoi(__m128 v, float sc)
{
    __m128 x = _mm_mul_ps(vf_in4_exact(_mm_castps_si128(v)), _mm_set1_ps(sc));
    __m128i r = _mm_cvttps_epi32(x), big = _mm_castps_si128(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f)));
    return _mm_or_si128(_mm_andnot_si128(big, r), _mm_and_si128(big, _mm_set1_epi32(0x7FFFFFFF)));
}
static int hle_direct;   /* method 0x030: outputs straight to VU memory (a decline lets the microprogram write them all again) */
static __forceinline void h_put(u32 q, __m128i v)
{
    if (hle_direct) { _mm_storeu_si128((__m128i *)(vu1.mem + (q & (VU1_MEM_BYTES / 16 - 1)) * 16), v); return; }
    hle_waddr[hle_nw] = q & (VU1_MEM_BYTES / 16 - 1);
    _mm_storeu_si128((__m128i *)hle_wval[hle_nw].u, v);
    hle_nw++;
}

static u32 hle_rgba_w;   /* the colour's alpha word for this run (ftoi0 of vf22.w) */

/* M * (x, y, z, 1) as the VU's MULAx / MADDAy / MADDAz / MADDw: products and sums rounded in that order */
static __forceinline __m128 h_xform4(__m128 a, __m128 b, __m128 c, __m128 d, __m128 v, int *bad)
{
    __m128 r = _mm_mul_ps(a, h_bc(v, 0)), p;
    *bad |= h_big(r);
    p = _mm_mul_ps(b, h_bc(v, 1)); *bad |= h_big(p); r = _mm_add_ps(r, p); *bad |= h_big(r);
    p = _mm_mul_ps(c, h_bc(v, 2)); *bad |= h_big(p); r = _mm_add_ps(r, p); *bad |= h_big(r);
    p = _mm_mul_ps(d, _mm_set1_ps(1.0f)); *bad |= h_big(p); r = _mm_add_ps(r, p); *bad |= h_big(r);
    return r;
}
static __forceinline __m128 h_xform3(__m128 a, __m128 b, __m128 c, __m128 v, int *bad)   /* MULAx MADDAy MADDz, xyz */
{
    __m128 r = _mm_mul_ps(a, h_bc(v, 0)), p;
    *bad |= h_big(r) & 7;
    p = _mm_mul_ps(b, h_bc(v, 1)); *bad |= h_big(p) & 7; r = _mm_add_ps(r, p); *bad |= h_big(r) & 7;
    p = _mm_mul_ps(c, h_bc(v, 2)); *bad |= h_big(p) & 7; r = _mm_add_ps(r, p); *bad |= h_big(r) & 7;
    return r;
}

/* M * v with v's own w (MULAx MADDAy MADDAz MADDw vf, vfw): the height fog's matrix on p3 */
static __forceinline __m128 h_xform4w(__m128 a, __m128 b, __m128 c, __m128 d, __m128 v, int *bad)
{
    __m128 r = _mm_mul_ps(a, h_bc(v, 0)), p;
    *bad |= h_big(r) & 2;
    p = _mm_mul_ps(b, h_bc(v, 1)); *bad |= h_big(p) & 2; r = _mm_add_ps(r, p); *bad |= h_big(r) & 2;
    p = _mm_mul_ps(c, h_bc(v, 2)); *bad |= h_big(p) & 2; r = _mm_add_ps(r, p); *bad |= h_big(r) & 2;
    p = _mm_mul_ps(d, h_bc(v, 3)); *bad |= h_big(p) & 2; r = _mm_add_ps(r, p); *bad |= h_big(r) & 2;
    return r;
}

/* h_xform4 / h_xform3 with the overflow checks or-ed into accumulators (tested once a vertex) */
static __forceinline __m128 h_xform4v(__m128 a, __m128 b, __m128 c, __m128 d, __m128 v, __m128i *acc)
{
    __m128 r = _mm_mul_ps(a, h_bc(v, 0)), p, o;
    __m128i m = big4(r);
    p = _mm_mul_ps(b, h_bc(v, 1)); m = _mm_or_si128(m, big4(p)); r = _mm_add_ps(r, p); m = _mm_or_si128(m, big4(r));
    p = _mm_mul_ps(c, h_bc(v, 2)); m = _mm_or_si128(m, big4(p)); r = _mm_add_ps(r, p); m = _mm_or_si128(m, big4(r));
    o = _mm_mul_ps(d, _mm_set1_ps(1.0f)); m = _mm_or_si128(m, big4(o)); r = _mm_add_ps(r, o); m = _mm_or_si128(m, big4(r));
    *acc = _mm_or_si128(*acc, m);
    return r;
}
static __forceinline __m128 h_xform3v(__m128 a, __m128 b, __m128 c, __m128 v, __m128i *acc3)
{
    __m128 r = _mm_mul_ps(a, h_bc(v, 0)), p;
    __m128i m = big4(r);
    p = _mm_mul_ps(b, h_bc(v, 1)); m = _mm_or_si128(m, big4(p)); r = _mm_add_ps(r, p); m = _mm_or_si128(m, big4(r));
    p = _mm_mul_ps(c, h_bc(v, 2)); m = _mm_or_si128(m, big4(p)); r = _mm_add_ps(r, p); m = _mm_or_si128(m, big4(r));
    *acc3 = _mm_or_si128(*acc3, m);
    return r;
}

/* The skinned loop switches matrices with nearly every influence (a model's bones): the matrices of each block as
 * the loop prepares them (the normal rows times the light-direction matrix) kept per block address for the run
 * (VU memory's matrices and lights do not change during it). Same values the loop would compute again. */
typedef struct hle_bone { u32 gen; int odd; __m128 m24, m25, m26, m27, n28, n29, n30; } hle_bone;
static hle_bone hle_bones[1024];
static u32 hle_run_gen = 1;

/* The skinned batch of method 0x030: per vertex a qword (ST in x y, the number of influences in z), then per
 * influence (matrix block address in x, weight 4.12 in y), normal, position. The position and the light-multiplied
 * normal of each influence, times its weight, are summed in order from zero; then colour = ambient + diffuse *
 * max(N, 0) (one MADD), clamped; fog, XYZ and STQ as the plain loop. Matrices are reloaded when the address changes
 * (the first influence of a batch always, unless it is 0x7FFF). Returns 1 done, 0 declined (shape), -1 declined
 * (a value the VU would clamp). */
static int hle_skinned(u32 *pin, u32 *pout, u32 cnt, __m128 amb, __m128 dif, __m128 cmax, float fogk, float fogc,
                       float fogmax, __m128 *m24, __m128 *m25, __m128 *m26, __m128 *m27, __m128 *n28, __m128 *n29,
                       __m128 *n30)
{
    const __m128 zero = _mm_setzero_ps(), one = _mm_set1_ps(1.0f);
    __m128 l0 = h_ld(63), l1 = h_ld(64), l2 = h_ld(65);
    u32 in = *pin, out = *pout, last = 0x7FFF, k;
    int bad = 0;
    if ((h_odd(l0) | h_odd(l1) | h_odd(l2)) & 7) return -1;
    if (cnt < 1 || hle_nw + 1 + 3 * (int)cnt > HLE_MAXQ) return 0;
    h_put(out++, h_ldi(in++));   /* the GIF tag */
    for (k = 0; k < cnt; k++) {
        const s32 *vh = (const s32 *)(vu1.mem + (in * 16u & (VU1_MEM_BYTES - 1)));
        s16 ninf = (s16)(u16)vh[2];
        __m128 st = _mm_mul_ps(_mm_cvtepi32_ps(_mm_set_epi32(0, 0, vh[1], vh[0])), _mm_set1_ps(1.0f / 4096.0f));
        __m128 nsum = zero, psum = zero, c, q, f, stq, xyz;
        __m128i b4 = _mm_setzero_si128(), b3 = _mm_setzero_si128();
        float w, fog;
        int i;
        if (ninf < 1) return 0;
        in++;
        for (i = 0; i < ninf; i++) {
            const u16 *ih = (const u16 *)(vu1.mem + (in * 16u & (VU1_MEM_BYTES - 1)));
            u16 mat = ih[0];
            s32 wraw;
            __m128 wt, nn, pp, nt, pt;
            memcpy(&wraw, vu1.mem + ((in * 16u + 4u) & (VU1_MEM_BYTES - 1)), 4);
            if (mat != last) {
                hle_bone *bn = &hle_bones[mat & 0x3FF];
                last = mat;
                if (bn->gen != hle_run_gen) {
                    __m128 a, b2, c2;
                    int lbad = 0;
                    bn->gen = hle_run_gen;
                    bn->m24 = h_ld(mat + 0); bn->m25 = h_ld(mat + 1); bn->m26 = h_ld(mat + 2); bn->m27 = h_ld(mat + 3);
                    a = h_ld(mat + 4); b2 = h_ld(mat + 5); c2 = h_ld(mat + 6);
                    bn->odd = ((h_odd(bn->m24) | h_odd(bn->m25) | h_odd(bn->m26) | h_odd(bn->m27)) & 15) ||
                              ((h_odd(a) | h_odd(b2) | h_odd(c2)) & 7);
#define LM(src) _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(_mm_castps_si128(h_xform3(l0, l1, l2, (src), &lbad)), \
                    _mm_set_epi32(0, -1, -1, -1)), _mm_and_si128(_mm_castps_si128(src), _mm_set_epi32(-1, 0, 0, 0))))
                    bn->n28 = LM(a); bn->n29 = LM(b2); bn->n30 = LM(c2);
#undef LM
                    if (lbad) bn->odd = 1;
                }
                if (bn->odd) return -1;
                *m24 = bn->m24; *m25 = bn->m25; *m26 = bn->m26; *m27 = bn->m27;
                *n28 = bn->n28; *n29 = bn->n29; *n30 = bn->n30;
            }
            wt = _mm_mul_ps(_mm_cvtepi32_ps(_mm_set1_epi32(wraw)), _mm_set1_ps(1.0f / 4096.0f));
            nn = _mm_cvtepi32_ps(h_ldi(in + 1));
            pp = _mm_cvtepi32_ps(h_ldi(in + 2));
            in += 3;
            nt = h_xform3v(*n28, *n29, *n30, nn, &b3);
            pt = h_xform4v(*m24, *m25, *m26, *m27, pp, &b4);
            {   /* vf08 += nt * w (xyz matters), vf12 += pt * w (all lanes) */
                __m128 a = _mm_mul_ps(nt, wt); b3 = _mm_or_si128(b3, big4(a)); nsum = _mm_add_ps(a, nsum); b3 = _mm_or_si128(b3, big4(nsum));
                a = _mm_mul_ps(pt, wt); b4 = _mm_or_si128(b4, big4(a)); psum = _mm_add_ps(a, psum); b4 = _mm_or_si128(b4, big4(psum));
            }
        }
        bad |= _mm_movemask_ps(_mm_castsi128_ps(b4)) | (_mm_movemask_ps(_mm_castsi128_ps(b3)) & 7);
        if (bad) return -1;
        /* colour: ambient * 1 + diffuse * max(N, 0), then at most the maximum */
        c = h_max(nsum, zero);
        c = _mm_mul_ps(dif, c); bad |= h_big(c) & 7;
        c = _mm_add_ps(_mm_mul_ps(amb, one), c); bad |= h_big(c) & 7;
        c = h_min(c, cmax);
        w = _mm_cvtss_f32(h_bc(psum, 3));
        if (w == 0.0f) return 0;
        q = _mm_div_ps(one, h_bc(psum, 3)); bad |= h_big(q) & 1;
        {
            float acc = fogc * 1.0f, pr = fogk * w;
            f = _mm_sub_ss(_mm_set_ss(acc), _mm_set_ss(pr));
            bad |= h_big(_mm_set_ss(pr)) & 1; bad |= h_big(f) & 1;
            f = h_max(f, zero);
            f = h_min(f, _mm_set_ss(fogmax));
            fog = _mm_cvtss_f32(f);
        }
        xyz = _mm_mul_ps(psum, q); bad |= h_big(xyz) & 7;
        stq = _mm_mul_ps(_mm_shuffle_ps(st, one, 0x44), q); bad |= h_big(stq) & 7;   /* (s, t, 1) * Q */
        if (bad) return -1;
        {
            u32 wb;
            memcpy(&wb, &fogmax, 4);
            stq = _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(_mm_castps_si128(stq), _mm_set_epi32(0, -1, -1, -1)),
                                                _mm_set_epi32((int)wb, 0, 0, 0)));
            h_put(out++, _mm_castps_si128(stq));
            h_put(out++, _mm_or_si128(_mm_and_si128(h_ftoi(c, 1.0f), _mm_set_epi32(0, -1, -1, -1)),
                                      _mm_set_epi32((int)hle_rgba_w, 0, 0, 0)));
            xyz = _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(_mm_castps_si128(xyz), _mm_set_epi32(0, -1, -1, -1)),
                                                _mm_castps_si128(_mm_set_ps(fog, 0, 0, 0))));
            h_put(out++, h_ftoi(xyz, 16.0f));
        }
    }
    *pin = in; *pout = out;
    return 1;
}

/* Method 0x030 (pairs 0x030-0x0E1). Returns 1 when done (memory written, packet kicked), 0 to leave it to the
 * interpreter (nothing changed). */
static int hle_m030(void)
{
    const __m128 one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
    __m128 amb, dif, cmax, l0, l1, l2, m24, m25, m26, m27, n28, n29, n30, m16, m17, m18, m19;
    float fogk, fogc, fogmax;
    u32 in = vif1.top & 0x3FF, out = (in + 0xE0) & 0x3FF, kick = out, rgba_w, carried = 0, end_pc = 0x09C;
    int bad = 0;

    hle_nw = 0;
    hle_direct = 1;
    hle_run_gen++;   /* the bone cache is per run */
    {   /* per run: vf21 ambient (xyz * I=1), vf22 diffuse scale (w: the colour's alpha word), vf23 maximum (xyz),
         * vf21.w = 1 * mem83.z (fog scale), vf23.w = mem83.w (fog bias) */
        __m128 c83 = h_ld(83);
        amb = h_ld(60); dif = h_ld(61); cmax = h_ld(62);
        if ((h_odd(amb) | h_odd(cmax)) & 7) return 0;
        if (h_odd(dif) & 15) return 0;
        if (h_odd(c83) & 12) return 0;
        amb = _mm_mul_ps(amb, one);
        fogk = _mm_cvtss_f32(_mm_mul_ps(one, h_bc(c83, 2)));   /* vf21.w = vf00.w * vf01.z */
        fogc = _mm_cvtss_f32(h_bc(c83, 3));
        rgba_w = (u32)_mm_cvtsi128_si32(_mm_shuffle_epi32(h_ftoi(dif, 1.0f), 0xFF));
        hle_rgba_w = rgba_w;
        fogmax = vu1.vf[6].f[3];   /* vf06.w: set once by the init routine (255), never written by the method */
        if (h_odd(_mm_set1_ps(fogmax)) & 1) return 0;
    }
    /* the matrices from the last run (a header of 0x7FFF keeps them) */
    m24 = _mm_loadu_ps(vu1.vf[24].f); m25 = _mm_loadu_ps(vu1.vf[25].f); m26 = _mm_loadu_ps(vu1.vf[26].f);
    m27 = _mm_loadu_ps(vu1.vf[27].f); n28 = _mm_loadu_ps(vu1.vf[28].f); n29 = _mm_loadu_ps(vu1.vf[29].f);
    n30 = _mm_loadu_ps(vu1.vf[30].f); m16 = _mm_loadu_ps(vu1.vf[16].f); m17 = _mm_loadu_ps(vu1.vf[17].f);
    m18 = _mm_loadu_ps(vu1.vf[18].f); m19 = _mm_loadu_ps(vu1.vf[19].f);
    for (;;) {
        const u16 *h = (const u16 *)(vu1.mem + in * 16);
        u16 x = h[0], mat = h[6];
        s16 z = (s16)h[4];
        u32 cnt = x & 0x7FFF, k;
        if (z < 0) {   /* the skinned loop (pairs 0x09D-0x0E1) */
            int r = hle_skinned(&in, &out, cnt, amb, dif, cmax, fogk, fogc, fogmax, &m24, &m25, &m26, &m27,
                                &n28, &n29, &n30);
            if (r <= 0) DECLINE(r == 0 ? 0 : 3);
            carried = 1;
            end_pc = 0x0E1;
            if (x & 0x8000) break;
            continue;
        }
        end_pc = 0x09C;
        if (cnt < 2 || hle_nw + 1 + 3 * (int)cnt > HLE_MAXQ) DECLINE(1);       /* short batches */
        if (mat != 0x7FFF) {   /* a new object: its matrices, the normal matrix times the light-direction matrix */
            __m128 a, n;
            l0 = h_ld(63); l1 = h_ld(64); l2 = h_ld(65);
            m24 = h_ld(mat + 0); m25 = h_ld(mat + 1); m26 = h_ld(mat + 2); m27 = h_ld(mat + 3);
#define LMUL(dst, src) do { n = (src); \
                a = _mm_mul_ps(l0, h_bc(n, 0)); bad |= h_big(a) & 7; \
                { __m128 p = _mm_mul_ps(l1, h_bc(n, 1)); bad |= h_big(p) & 7; a = _mm_add_ps(a, p); bad |= h_big(a) & 7; } \
                { __m128 p = _mm_mul_ps(l2, h_bc(n, 2)); bad |= h_big(p) & 7; a = _mm_add_ps(a, p); bad |= h_big(a) & 7; } \
                dst = _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(_mm_castps_si128(a), _mm_set_epi32(0, -1, -1, -1)), \
                                                    _mm_and_si128(_mm_castps_si128(n), _mm_set_epi32(-1, 0, 0, 0)))); } while (0)
            LMUL(n28, h_ld(mat + 4));
            LMUL(n29, h_ld(mat + 5));
            LMUL(n30, h_ld(mat + 6));
#undef LMUL
            if (((h_odd(l0) | h_odd(l1) | h_odd(l2)) & 7) || (h_odd(h_ld(mat + 4)) | h_odd(h_ld(mat + 5)) | h_odd(h_ld(mat + 6))) & 7)
                DECLINE(2);
            if ((h_odd(m24) | h_odd(m25) | h_odd(m26) | h_odd(m27)) & 15) DECLINE(2);
            m16 = h_ld(68); m17 = h_ld(69); m18 = h_ld(70); m19 = h_ld(71);
            carried = 1;
        }
        if (bad) DECLINE(3);
        h_put(out++, h_ldi(in++));   /* the GIF tag (the header qword itself) */
        for (k = 0; k < cnt; k++) {
            __m128 st = _mm_mul_ps(_mm_cvtepi32_ps(h_ldi(in)), _mm_set1_ps(1.0f / 4096.0f));
            __m128 nn = _mm_cvtepi32_ps(h_ldi(in + 1));
            __m128 pp = _mm_cvtepi32_ps(h_ldi(in + 2));
            __m128 c, p, v, q, f;
            float w, fog;
            in += 3;
            /* overflow checks: or-ed into two accumulators (every lane / x y z), tested once per vertex */
            __m128i b4 = _mm_setzero_si128(), b3 = _mm_setzero_si128();
#define B4(x) (b4 = _mm_or_si128(b4, big4(x)))
#define B3(x) (b3 = _mm_or_si128(b3, big4(x)))
            /* colour: (n28*nx + n29*ny + n30*nz) * diffuse, at least 0, plus ambient, at most the maximum */
            c = _mm_mul_ps(n28, h_bc(nn, 0)); B3(c);
            p = _mm_mul_ps(n29, h_bc(nn, 1)); B3(p); c = _mm_add_ps(c, p); B3(c);
            p = _mm_mul_ps(n30, h_bc(nn, 2)); B3(p); c = _mm_add_ps(c, p); B3(c);
            c = _mm_mul_ps(c, dif); B3(c);
            c = h_max(c, zero);
            c = _mm_add_ps(c, amb); B3(c);
            c = h_min(c, cmax);
            /* position: m24*x + m25*y + m26*z + m27*1 */
            v = _mm_mul_ps(m24, h_bc(pp, 0)); B4(v);
            p = _mm_mul_ps(m25, h_bc(pp, 1)); B4(p); v = _mm_add_ps(v, p); B4(v);
            p = _mm_mul_ps(m26, h_bc(pp, 2)); B4(p); v = _mm_add_ps(v, p); B4(v);
            p = _mm_mul_ps(m27, one); B4(p); v = _mm_add_ps(v, p); B4(v);
            w = _mm_cvtss_f32(h_bc(v, 3));
            if (w == 0.0f) DECLINE(4);
            q = _mm_div_ps(one, h_bc(v, 3)); B4(q);
            /* fog: mem83.w * 1 - mem83.z * w, between 0 and vf06.w */
            {
                __m128 pr = _mm_mul_ss(_mm_set_ss(fogk), _mm_set_ss(w));
                f = _mm_sub_ss(_mm_mul_ss(_mm_set_ss(fogc), _mm_set_ss(1.0f)), pr);
                B4(pr); B4(f);
                f = h_max(f, zero);
                f = h_min(f, _mm_set_ss(fogmax));
                fog = _mm_cvtss_f32(f);
            }
            bad |= _mm_movemask_ps(_mm_castsi128_ps(b4)) | (_mm_movemask_ps(_mm_castsi128_ps(b3)) & 7);
#undef B4
#undef B3
            if (bad) DECLINE(3);
            {
                __m128 xyz = _mm_mul_ps(v, q);   /* q in every lane: x y z times Q */
                __m128 xyzf = _mm_castsi128_ps(_mm_or_si128(
                    _mm_and_si128(_mm_castps_si128(xyz), _mm_set_epi32(0, -1, -1, -1)),
                    _mm_castps_si128(_mm_set_ps(fog, 0, 0, 0))));
                /* STQ: (s, t, 1) * Q (vf05 = s t 1 1), w kept from vf06 */
                __m128 v05 = _mm_shuffle_ps(st, one, 0x44);   /* s t 1 1 */
                __m128 stq = _mm_mul_ps(v05, q);
                __m128i rgba = _mm_or_si128(_mm_and_si128(h_ftoi(c, 1.0f), _mm_set_epi32(0, -1, -1, -1)),
                                            _mm_set_epi32((int)rgba_w, 0, 0, 0));
                /* w: vf06's, except the second-to-last vertex: the loop's tail stores that one from vf03, whose w is
                 * still the raw w of the last vertex's ST qword (the last one loaded) */
                {
                    u32 wbits;
                    if (k == cnt - 2) memcpy(&wbits, vu1.mem + ((in * 16u + 12u) & (VU1_MEM_BYTES - 1)), 4);   /* in: past this vertex already */
                    else memcpy(&wbits, &fogmax, 4);
                    stq = _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(_mm_castps_si128(stq), _mm_set_epi32(0, -1, -1, -1)),
                                                        _mm_set_epi32((int)wbits, 0, 0, 0)));
                }
                bad |= h_big(stq) & 7;
                bad |= h_big(xyz) & 7;
                if (bad) DECLINE(3);
                h_put(out++, _mm_castps_si128(stq));
                h_put(out++, rgba);
                h_put(out++, h_ftoi(xyzf, 16.0f));
            }
        }
        if (x & 0x8000) break;   /* the last batch */
    }
    /* commit: memory, the carried matrices, the end pc; then the packet */
    {
        int i;
        for (i = 0; i < hle_nw; i++) memcpy(vu1.mem + hle_waddr[i] * 16, hle_wval[i].u, 16);
    }
    if (carried) {
        _mm_storeu_ps(vu1.vf[24].f, m24); _mm_storeu_ps(vu1.vf[25].f, m25); _mm_storeu_ps(vu1.vf[26].f, m26);
        _mm_storeu_ps(vu1.vf[27].f, m27); _mm_storeu_ps(vu1.vf[28].f, n28); _mm_storeu_ps(vu1.vf[29].f, n29);
        _mm_storeu_ps(vu1.vf[30].f, n30); _mm_storeu_ps(vu1.vf[16].f, m16); _mm_storeu_ps(vu1.vf[17].f, m17);
        _mm_storeu_ps(vu1.vf[18].f, m18); _mm_storeu_ps(vu1.vf[19].f, m19);
    }
    vu1.vi[2] = 0;      /* both loops end with vi02 = 0 (a later 0x1A4 run's first cull test reads it) */
    vu1.tpc = end_pc;   /* the pair after the E bit's delay slot (its branch to 0 is not taken), of the last batch's loop */
    xgkick_at(kick * 16u);
    return 1;
}

/* Method 0x1A4 (pairs 0x1A4-0x210): 0x030's colour (as its skinned loop: ambient + diffuse * max(N, 0)) and texture,
 * with a second matrix (vf16-19) taking the transformed position p2 = M * p to clip space p3 = M2 * p2; Q = 1 / p3.w,
 * XYZ = p3.xyz * Q, fog from p2.z; the cull test per vertex (outside 1.28 * p3.w in x or y, beyond 3000 in z, or in
 * front of mem82.z) marks that vertex and the next two with ADC (0x8000 in the F word, sign-extended as MFIR does),
 * so the strip's triangles through it are not drawn. p2 (w: p3.w) and the ST (float s t, the raw z, the next vertex's
 * address) are written back over the input, for a second pass. The skinned loop and second passes: interpreter. */
/* lit: method 0x274, 0x1A4 with lighting's height fog: h = Mh (86-89) * p3 (with p3.w), height fog
 * min(c83.y - h.y * c83.x, 0) added to the depth fog after its clamp to vf06.w, then at least 0; vf16-19 end as
 * the clip matrix (68-71, loaded with every vertex), vf31.xy = c83.xy, and the clipper's vi11 = 1 */
static int hle_m1a4(int lit)
{
    const __m128 one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
    __m128 amb, dif, cmax, c82, c83v, l0, l1, l2, m24, m25, m26, m27, n28, n29, n30, m16, m17, m18, m19;
    __m128 mh0 = h_ld(86), mh1 = h_ld(87), mh2 = h_ld(88), mh3 = h_ld(89);
    float fogk, fogc, fogmax;
    u32 in = vif1.top & 0x3FF, out = (in + 0xE0) & 0x3FF, kick = out, rgba_w, carried = 0, w90, clipreg = clip_latest, tag_y = 0;
    /* what the loop's first cull test of a batch sees (it tests "the vertex before", see below): vf31 (z: p2.z - c82.z,
     * w: 1.28 * p3.w of the last vertex) and vi02 (that vertex's sign flag), from the registers, then from the batch */
    vu_vec v31 = vu1.vf[31];
    u16 vi02 = vu1.vi[2];
    int bad = 0;

    hle_nw = 0;
    hle_direct = 0;
    memcpy(&w90, vu1.mem + 90 * 16, 4);   /* not 0: the clipper (0x35C) runs after the batches */
    {
        __m128 c83 = h_ld(83);
        c83v = c83;
        if (lit && ((h_odd(mh0) | h_odd(mh1) | h_odd(mh2) | h_odd(mh3)) & 15)) DECLINE(2);
        if (lit && (h_odd(c83) & 3)) DECLINE(2);
        amb = h_ld(60); dif = h_ld(61); cmax = h_ld(62); c82 = h_ld(82);
        if ((h_odd(amb) | h_odd(cmax)) & 7) DECLINE(2);
        if ((h_odd(dif) | h_odd(c82)) & 15) DECLINE(2);
        if (h_odd(c83) & 12) DECLINE(2);
        amb = _mm_mul_ps(amb, one);
        fogk = _mm_cvtss_f32(_mm_mul_ps(one, h_bc(c83, 2)));
        fogc = _mm_cvtss_f32(h_bc(c83, 3));
        rgba_w = (u32)_mm_cvtsi128_si32(_mm_shuffle_epi32(h_ftoi(dif, 1.0f), 0xFF));
        fogmax = vu1.vf[6].f[3];
        if (h_odd(_mm_set1_ps(fogmax)) & 1) DECLINE(2);
    }
    m24 = _mm_loadu_ps(vu1.vf[24].f); m25 = _mm_loadu_ps(vu1.vf[25].f); m26 = _mm_loadu_ps(vu1.vf[26].f);
    m27 = _mm_loadu_ps(vu1.vf[27].f); n28 = _mm_loadu_ps(vu1.vf[28].f); n29 = _mm_loadu_ps(vu1.vf[29].f);
    n30 = _mm_loadu_ps(vu1.vf[30].f); m16 = _mm_loadu_ps(vu1.vf[16].f); m17 = _mm_loadu_ps(vu1.vf[17].f);
    m18 = _mm_loadu_ps(vu1.vf[18].f); m19 = _mm_loadu_ps(vu1.vf[19].f);
    if (lit) {   /* 0x274 loads the clip matrix from memory with every vertex */
        m16 = h_ld(68); m17 = h_ld(69); m18 = h_ld(70); m19 = h_ld(71);
        if ((h_odd(m16) | h_odd(m17) | h_odd(m18) | h_odd(m19)) & 15) DECLINE(2);
    }
    for (;;) {
        const u16 *h = (const u16 *)(vu1.mem + in * 16);
        u16 x = h[0], mat = h[6];
        s16 z = (s16)h[4];
        u32 cnt = x & 0x7FFF, k, mark = 0;   /* (the cull counter restarts with each batch: vi03 = 0) */
        u32 c82u3;
        if (z < 0) DECLINE(0);
        if (cnt < 2 || hle_nw + 1 + 5 * (int)cnt > HLE_MAXQ) DECLINE(1);
        memcpy(&c82u3, vu1.mem + 82 * 16 + 12, 4);
        if (mat != 0x7FFF) {
            __m128 a, b2, c2;
            l0 = h_ld(63); l1 = h_ld(64); l2 = h_ld(65);
            m24 = h_ld(mat + 0); m25 = h_ld(mat + 1); m26 = h_ld(mat + 2); m27 = h_ld(mat + 3);
            a = h_ld(mat + 4); b2 = h_ld(mat + 5); c2 = h_ld(mat + 6);
            if ((h_odd(l0) | h_odd(l1) | h_odd(l2) | h_odd(a) | h_odd(b2) | h_odd(c2)) & 7) DECLINE(2);
            if ((h_odd(m24) | h_odd(m25) | h_odd(m26) | h_odd(m27)) & 15) DECLINE(2);
#define LM(src) _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(_mm_castps_si128(h_xform3(l0, l1, l2, (src), &bad)), \
                _mm_set_epi32(0, -1, -1, -1)), _mm_and_si128(_mm_castps_si128(src), _mm_set_epi32(-1, 0, 0, 0))))
            n28 = LM(a); n29 = LM(b2); n30 = LM(c2);
#undef LM
            m16 = h_ld(68); m17 = h_ld(69); m18 = h_ld(70); m19 = h_ld(71);
            if ((h_odd(m16) | h_odd(m17) | h_odd(m18) | h_odd(m19)) & 15) DECLINE(2);
            carried = 1;
        }
        if (bad) DECLINE(3);
        {   /* the loop tests each vertex one iteration late; its first iteration tests what the registers hold: vf02 =
             * light row 0 (loaded at every batch), vf31.w, vi02. A failure there marks vertices 0 and 1. */
            __m128 ph = h_ld(63), nz = _mm_setzero_ps();
            __m128 wa = _mm_set1_ps(fabsf(vf_in(c82u3))), wb = _mm_set1_ps(fabsf(vf_in(v31.u[3])));
            __m128 phx = vf_in4_exact(_mm_castps_si128(ph));
            u32 ga = (u32)_mm_movemask_ps(_mm_cmpgt_ps(phx, wa)), la = (u32)_mm_movemask_ps(_mm_cmplt_ps(phx, _mm_sub_ps(nz, wa)));
            u32 gb = (u32)_mm_movemask_ps(_mm_cmpgt_ps(phx, wb)), lb = (u32)_mm_movemask_ps(_mm_cmplt_ps(phx, _mm_sub_ps(nz, wb)));
            u32 pa = (ga & 1) | ((la & 1) << 1) | ((ga & 2) << 1) | ((la & 2) << 2) | ((ga & 4) << 2) | ((la & 4) << 3);
            u32 pb = (gb & 1) | ((lb & 1) << 1) | ((gb & 2) << 1) | ((lb & 2) << 2) | ((gb & 4) << 2) | ((lb & 4) << 3);
            clipreg = ((clipreg << 12) | (pa << 6) | pb) & 0xFFFFFF;
            if ((pb & 0xF) || (pa & 0x10) || vi02) mark = 2;   /* 3, one spent on the phantom's own (overwritten) store */
        }
        memcpy(&tag_y, vu1.mem + in * 16 + 4, 4);   /* SQ.y of the tag into word 81 (the clipper's tag: + 8 = fan) */
        h_put(out++, h_ldi(in++));
        for (k = 0; k < cnt; k++) {
            __m128i stw = h_ldi(in);
            __m128 st = _mm_mul_ps(_mm_cvtepi32_ps(stw), _mm_set1_ps(1.0f / 4096.0f));
            __m128 nn = _mm_cvtepi32_ps(h_ldi(in + 1)), pp = _mm_cvtepi32_ps(h_ldi(in + 2));
            __m128 p2, p3, nt, c, q, f, xyz, stq;
            float fog;
            u32 cb, ca, sflag, fail, adc, fword;
            u16 next = (u16)((in + 3) & 0xFFFF);
            p2 = h_xform4(m24, m25, m26, m27, pp, &bad);
            p3 = h_xform4(m16, m17, m18, m19, p2, &bad);
            nt = h_xform3(n28, n29, n30, nn, &bad);
            c = h_max(nt, zero);
            c = _mm_mul_ps(c, dif); bad |= h_big(c) & 7;
            c = _mm_add_ps(c, _mm_mul_ps(amb, one)); bad |= h_big(c) & 7;
            c = h_min(c, cmax);
            if (_mm_cvtss_f32(h_bc(p3, 3)) == 0.0f) DECLINE(4);
            q = _mm_div_ps(one, h_bc(p3, 3)); bad |= h_big(q) & 1;
            {
                float acc = fogc * 1.0f, pr = fogk * _mm_cvtss_f32(h_bc(p2, 2));
                f = _mm_sub_ss(_mm_set_ss(acc), _mm_set_ss(pr));
                bad |= h_big(_mm_set_ss(pr)) & 1; bad |= h_big(f) & 1;
                if (!lit) {
                    f = h_max(f, zero);
                    f = h_min(f, _mm_set_ss(fogmax));
                } else {   /* min(fog, vf06.w) + min(height fog, 0), at least 0 */
                    __m128 hv = h_xform4w(mh0, mh1, mh2, mh3, p3, &bad);
                    __m128 hf = _mm_sub_ss(_mm_set_ss(_mm_cvtss_f32(h_bc(c83v, 1)) * 1.0f),
                                           _mm_mul_ss(h_bc(hv, 1), _mm_set_ss(_mm_cvtss_f32(c83v))));
                    bad |= h_big(_mm_mul_ss(h_bc(hv, 1), _mm_set_ss(_mm_cvtss_f32(c83v)))) & 1; bad |= h_big(hf) & 1;
                    hf = h_min(hf, zero);
                    f = h_min(f, _mm_set_ss(fogmax));
                    f = _mm_add_ss(f, hf); bad |= h_big(f) & 1;
                    f = h_max(f, zero);
                }
                fog = _mm_cvtss_f32(f);
            }
            xyz = _mm_mul_ps(_mm_mul_ps(p3, one), q); bad |= h_big(xyz) & 7;
            stq = _mm_mul_ps(_mm_shuffle_ps(st, one, 0x44), q); bad |= h_big(stq) & 7;
            {   /* the cull test: CLIP of p2.xyz against 3000 (its +z) and against |1.28 * p3.w| (x, y); the sign of
                 * p2.z - mem82.z */
                __m128 wa = _mm_set1_ps(fabsf(_mm_cvtss_f32(h_bc(c82, 3))));
                float w31 = _mm_cvtss_f32(h_bc(p3, 3)) * _mm_cvtss_f32(c82);
                __m128 wb = _mm_set1_ps(fabsf(w31)), nz = _mm_setzero_ps();
                u32 ga = (u32)_mm_movemask_ps(_mm_cmpgt_ps(p2, wa));
                u32 gb = (u32)_mm_movemask_ps(_mm_cmpgt_ps(p2, wb)), lb = (u32)_mm_movemask_ps(_mm_cmplt_ps(p2, _mm_sub_ps(nz, wb)));
                float dz = _mm_cvtss_f32(h_bc(p2, 2)) - _mm_cvtss_f32(h_bc(c82, 2));
                bad |= h_big(_mm_set_ss(w31)) & 1;
                {   /* the two CLIP results as the clip register keeps them (6 bits each, the latest lowest) */
                    u32 la = (u32)_mm_movemask_ps(_mm_cmplt_ps(p2, _mm_sub_ps(nz, wa)));
                    ca = (ga & 1) | ((la & 1) << 1) | ((ga & 2) << 1) | ((la & 2) << 2) | ((ga & 4) << 2) | ((la & 4) << 3);
                    {
                        u32 gz = (gb >> 2) & 1, lz = (lb >> 2) & 1;
                        cb = (gb & 1) | ((lb & 1) << 1) | ((gb & 2) << 1) | ((lb & 2) << 2) | (gz << 4) | (lz << 5);
                    }
                    clipreg = ((clipreg << 12) | (ca << 6) | cb) & 0xFFFFFF;
                }
                sflag = dz < 0.0f;
                fail = (cb & 0xF) || (ca & 0x10) || sflag;
                v31.f[2] = dz; v31.f[3] = w31;   /* SUB.z and MULx.w of vf31 */
                vi02 = sflag ? 2 : 0;             /* FSAND vi02, 0x002 */
            }
            if (bad) DECLINE(3);
            /* a failing vertex marks itself and the next two */
            if (fail) mark = 3;
            adc = 0;
            if ((s32)mark > 0) { adc = 0x8000; mark--; }
            {
                __m128i xyzi = h_ftoi(xyz, 16.0f);
                s32 fi = _mm_cvtsi128_si32(h_ftoi(_mm_set_ss(fog), 16.0f));
                fword = (u32)(s32)(s16)(((u16)fi) | adc);
                xyzi = _mm_or_si128(_mm_and_si128(xyzi, _mm_set_epi32(0, -1, -1, -1)), _mm_set_epi32((int)fword, 0, 0, 0));
                stq = _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(_mm_castps_si128(stq), _mm_set_epi32(0, -1, -1, -1)),
                                                    _mm_set_epi32((s32)(s16)next, 0, 0, 0)));
                h_put(out++, _mm_castps_si128(stq));
                h_put(out++, _mm_or_si128(_mm_and_si128(h_ftoi(c, 1.0f), _mm_set_epi32(0, -1, -1, -1)),
                                          _mm_set_epi32((int)rgba_w, 0, 0, 0)));
                h_put(out++, xyzi);
                /* write-backs: ST (s t as floats, the raw z, the next vertex's address), p2 with p3.w */
                h_put(in + 1, _mm_or_si128(_mm_and_si128(_mm_castps_si128(st), _mm_set_epi32(0, 0, -1, -1)),
                                           _mm_or_si128(_mm_and_si128(stw, _mm_set_epi32(0, -1, 0, 0)),
                                                        _mm_set_epi32((s32)(s16)next, 0, 0, 0))));
                h_put(in + 2, _mm_castps_si128(_mm_shuffle_ps(p2, _mm_shuffle_ps(p2, p3, 0xFA), 0xC4)));
            }
            in += 3;
        }
        if (x & 0x8000) break;
    }
    {
        int i;
        for (i = 0; i < hle_nw; i++) memcpy(vu1.mem + hle_waddr[i] * 16, hle_wval[i].u, 16);
    }
    memcpy(vu1.mem + 81 * 16 + 4, &tag_y, 4);
    if (lit) { memcpy(&v31.u[0], vu1.mem + 83 * 16, 8); m16 = h_ld(68); m17 = h_ld(69); m18 = h_ld(70); m19 = h_ld(71); carried = 1; }
    vu1.vf[31] = v31;
    vu1.vi[2] = vi02;
    if (carried) {
        _mm_storeu_ps(vu1.vf[24].f, m24); _mm_storeu_ps(vu1.vf[25].f, m25); _mm_storeu_ps(vu1.vf[26].f, m26);
        _mm_storeu_ps(vu1.vf[27].f, m27); _mm_storeu_ps(vu1.vf[28].f, n28); _mm_storeu_ps(vu1.vf[29].f, n29);
        _mm_storeu_ps(vu1.vf[30].f, n30); _mm_storeu_ps(vu1.vf[16].f, m16); _mm_storeu_ps(vu1.vf[17].f, m17);
        _mm_storeu_ps(vu1.vf[18].f, m18); _mm_storeu_ps(vu1.vf[19].f, m19);
    }
    vu1.tpc = 0x35C;   /* the E bit's delay slot jumps to vi01 = 0x35C */
    xgkick_at(kick * 16u);
    if (w90 & 0xFFFF) {   /* the clipper, from what the main loop leaves it: the packet (vi12), vi11 = 0, vf22 with its
                           * w as an integer (FTOI0.w at 0x20A; the clipper's ITOF0 turns it back), vf21 and vf23 (its
                           * fog), the clip register */
        vu1.vi[12] = (u16)kick;
        vu1.vi[11] = (u16)lit;                              /* set in the jump's delay slot (0x210; 0x2EC: 1) */
        _mm_storeu_ps(vu1.vf[22].f, dif);
        vu1.vf[22].u[3] = rgba_w;
        _mm_storeu_ps(vu1.vf[21].f, amb); vu1.vf[21].f[3] = fogk;      /* ambient, fog scale (its fog) */
        _mm_storeu_ps(vu1.vf[23].f, cmax); vu1.vf[23].f[3] = fogc;     /* colour maximum, fog bias */
        clip_latest = clipreg;
        vu1.clip = clipreg;
        return 2;
    }
    return 1;
}

/* The microprogram from start until it reaches pair stop (the clipper's per-triangle part): the translation when it
 * is in use, else the interpreter */
static void hle_run_until(u32 start, u32 stop)
{
    runst st;
    unsigned int csr;
    vu1.tpc = start;
    csr = run_begin(&st);
#ifdef VU1X_GENERATED_OK
    if (vu1x_state == 1) {   /* the translated blocks (gen_vu1x.py ends one before each of its STOPS) */
        while (st.pc != stop)
            if (bx_table[st.pc](&st)) break;
        run_end(&st, csr);
        return;
    }
#endif
    while (st.pc != stop)
        if (pair_step(&st, st.pc, *(const u32 *)(vu1.micro + st.pc * 8), *(const u32 *)(vu1.micro + st.pc * 8 + 4), 0, 0, 0))
            break;
    run_end(&st, csr);
}

/* One culled triangle's clipping in the generated C (gfx/vu1x/vu1clip.py); 0: it was put back (an overflow), the
 * caller clips it with the translation. Counted for the stats line. */
static int hle_clip_tri(void)
{
#if defined(VU1X_GENERATED_OK) && defined(VU1X_CLIP)
    static int on = -1;
    if (on < 0) on = !(getenv("DOTR_VU1HLE_CLIPX") && getenv("DOTR_VU1HLE_CLIPX")[0] == '0');
    if (!on || vu1x_state != 1) return 0;
    hle_tris++;
    if (clip_tri_x()) return 1;
    hle_tris_back++;
#endif
    return 0;
}

static __forceinline u16 h_ilw(u32 q, int lane) { u16 v; memcpy(&v, vu1.mem + ((q * 16u + lane * 4u) & (VU1_MEM_BYTES - 1)), 2); return v; }
static __forceinline void h_sq(u32 q, __m128i v) { _mm_storeu_si128((__m128i *)(vu1.mem + ((q * 16u) & (VU1_MEM_BYTES - 1))), v); }
static __forceinline __m128i h_itof0(__m128i v) { return _mm_castps_si128(_mm_cvtepi32_ps(v)); }

/* The clipper (0x35C-0x57C, docs/NATIVE_GFX.md) entered as the main loop leaves it: its prologue and the loop that
 * rewrites every vertex of the packet from the main loop's write-backs here, the clipping of each culled triangle
 * (0x382 until it is back at 0x576) in the interpreter, from the registers the loop would have. The same memory,
 * packets and registers as the microprogram (DOTR_VU1HLE=verify checks it). 0: not this packet's shape (nothing
 * done: the caller runs the microprogram). */
static int hle_clipper(void)
{
    u32 v15 = vu1.vi[12], q, n = 0;
    __m128i r07, r08, r09, r10, r11, r12, r13 = _mm_setzero_si128(), r14 = r13, r15 = r13;
    u16 v01, v02, v10, v14;
    /* every batch of the packet needs three vertices or more (the loop counts down from count - 2) */
    for (q = v15;; ) {
        u16 x = h_ilw(q, 0);
        if ((x & 0x7FFF) < 3 || ++n > 64) return 0;
        q = (q + 1 + 3 * (x & 0x7FFF)) & 0x3FF;
        if (x & 0x8000) break;
    }
    vu1.vf[22].f[3] = (float)vu1.vf[22].s[3];          /* 35C ITOF0.w vf22 */
    _mm_storeu_si128((__m128i *)vu1.vf[24].u, h_ldi(82));   /* 35D vf24 = mem82 */
    vu1.vi[4] = 0x51;
    xgkick_at(0x51 * 16u);                                /* 362, in the branch's delay slot: always */
    vu1.vi[12] = v15 == 0x320 ? 0x16B : 0x32B;
    for (;;) {
        vu1.vi[9] = 0x7FFF;                               /* 366, every batch */
        v10 = h_ilw(v15, 0);                              /* 364 */
        v15 = (v15 + 1) & 0xFFFF;
        v14 = (u16)((v10 & 0x7FFF) - 2);
        v01 = h_ilw(v15, 3);
        v02 = h_ilw(v15 + 3, 3);
        r08 = h_itof0(h_ldi(v15 + 1));
        r11 = h_itof0(h_ldi(v15 + 4));
        r07 = h_ldi(v01 - 2u); r09 = h_ldi(v01 - 1u);
        r10 = h_ldi(v02 - 2u); r12 = h_ldi(v02 - 1u);
        v15 = (v15 + 6) & 0xFFFF;
        h_sq(v15 - 6u, r07); h_sq(v15 - 4u, r09); h_sq(v15 - 5u, r08);
        h_sq(v15 - 3u, r10); h_sq(v15 - 1u, r12); h_sq(v15 - 2u, r11);
        for (;;) {
            v01 = h_ilw(v15, 3);                          /* 378 */
            r14 = h_ldi(v15 + 1);
            v02 = h_ilw(v15 + 2, 3);
            v15 = (v15 + 3) & 0xFFFF;
            r13 = h_ldi(v01 - 2u);
            r14 = h_itof0(r14);
            r15 = h_ldi(v01 - 1u);
            h_sq(v15 - 3u, r13); h_sq(v15 - 1u, r15); h_sq(v15 - 2u, r14);
            if ((s16)v02 < 0) {   /* ADC: the triangle is clipped by the microprogram (0x382 ... 0x576) */
                vu1.vi[1] = v01; vu1.vi[2] = v02; vu1.vi[10] = v10; vu1.vi[14] = v14; vu1.vi[15] = v15;
                _mm_storeu_si128((__m128i *)vu1.vf[7].u, r07); _mm_storeu_si128((__m128i *)vu1.vf[8].u, r08);
                _mm_storeu_si128((__m128i *)vu1.vf[9].u, r09); _mm_storeu_si128((__m128i *)vu1.vf[10].u, r10);
                _mm_storeu_si128((__m128i *)vu1.vf[11].u, r11); _mm_storeu_si128((__m128i *)vu1.vf[12].u, r12);
                _mm_storeu_si128((__m128i *)vu1.vf[13].u, r13); _mm_storeu_si128((__m128i *)vu1.vf[14].u, r14);
                _mm_storeu_si128((__m128i *)vu1.vf[15].u, r15);
                if (!hle_clip_tri()) hle_run_until(0x382, 0x576);
                v01 = vu1.vi[1]; v02 = vu1.vi[2]; v10 = vu1.vi[10]; v14 = vu1.vi[14]; v15 = vu1.vi[15];
                r07 = _mm_loadu_si128((const __m128i *)vu1.vf[7].u); r08 = _mm_loadu_si128((const __m128i *)vu1.vf[8].u);
                r09 = _mm_loadu_si128((const __m128i *)vu1.vf[9].u); r10 = _mm_loadu_si128((const __m128i *)vu1.vf[10].u);
                r11 = _mm_loadu_si128((const __m128i *)vu1.vf[11].u); r12 = _mm_loadu_si128((const __m128i *)vu1.vf[12].u);
                r13 = _mm_loadu_si128((const __m128i *)vu1.vf[13].u); r14 = _mm_loadu_si128((const __m128i *)vu1.vf[14].u);
                r15 = _mm_loadu_si128((const __m128i *)vu1.vf[15].u);
            }
            v14 = (u16)(v14 - 1);                         /* 576 */
            if (v14 == 0) break;
        }
        if ((s16)v10 < 0) break;                         /* 57A: the last batch (EOP) */
    }
    vu1.vi[1] = v01; vu1.vi[2] = v02; vu1.vi[10] = v10; vu1.vi[14] = v14; vu1.vi[15] = v15;
    _mm_storeu_si128((__m128i *)vu1.vf[7].u, r07); _mm_storeu_si128((__m128i *)vu1.vf[8].u, r08);
    _mm_storeu_si128((__m128i *)vu1.vf[9].u, r09); _mm_storeu_si128((__m128i *)vu1.vf[10].u, r10);
    _mm_storeu_si128((__m128i *)vu1.vf[11].u, r11); _mm_storeu_si128((__m128i *)vu1.vf[12].u, r12);
    _mm_storeu_si128((__m128i *)vu1.vf[13].u, r13); _mm_storeu_si128((__m128i *)vu1.vf[14].u, r14);
    _mm_storeu_si128((__m128i *)vu1.vf[15].u, r15);
    vu1.tpc = 0x57E;
    return 1;
}

/* A run at the dispatcher with a method this file does: 1 when it was done here */
static int hle_try(void)
{
    u32 m, csr;
    int done;
    memcpy(&m, vu1.mem, 4);
    m &= 0xFFFF;
    if (m != 0x030 && m != 0x1A4 && m != 0x274) return 0;
    if (hle_mode == 1 && gs_native_model_run(m)) return 1;   /* native3d.c: the GPU does it */
    csr = _mm_getcsr();
    _mm_setcsr((csr & ~0x6000u & ~0x3Fu) | 0x6000u | 0x8040u | 0x1F80u);   /* as run_begin: RZ, FTZ, DAZ, masked */
    done = m == 0x030 ? hle_m030() : hle_m1a4(m == 0x274);
    _mm_setcsr(csr);
    if (done == 2) {   /* the clipper: here, its clipping in the interpreter; or all of it in the microprogram */
        static int clip_c = -1;
        if (clip_c < 0) clip_c = !(getenv("DOTR_VU1HLE_CLIP") && getenv("DOTR_VU1HLE_CLIP")[0] == '0');
        int ok;
        _mm_setcsr((csr & ~0x6000u & ~0x3Fu) | 0x6000u | 0x8040u | 0x1F80u);
        ok = clip_c && hle_clipper();
        _mm_setcsr(csr);
        if (!ok) run_program();
    }
    if (done) hle_runs++; else hle_declined++;
    return done;
}

/* DOTR_VU1HLE=verify: the interpreter's run and this file's from the same state, compared */
static void run_program(void);   /* vu1x_run's own choice (translated or interpreted) */
static int hle_verify_run(void)
{
    static vu1_state *before, *after_i;
    static int checked, differ;
    u32 hi_, hh;
    int done, i, first = -1;
    if (!before) {
        before = (vu1_state *)malloc(sizeof *before); after_i = (vu1_state *)malloc(sizeof *after_i);
        if (!before || !after_i) return 0;
    }
    /* the GIF parser's state is not saved: the interpreter's run (xk_mode 2) only hashes its packets, and with GS
     * processing on the worker thread that state belongs to the worker (restoring it from here hung the GS) */
    memcpy(before, &vu1, sizeof vu1);
    xk_mode = 2; xk_hash = 0; xk_kicks = 0;
    run_program();
    hi_ = xk_hash;
    memcpy(after_i, &vu1, sizeof vu1);
    /* back to the state before, and this file's run for real (its packet drawn and hashed) */
    memcpy(&vu1, before, sizeof vu1);
    xk_mode = 1; xk_hash = 0; xk_kicks = 0;
    done = hle_try();
    hh = xk_hash;
    xk_mode = 0;
    if (!done) {   /* declined: the interpreter's run for real */
        memcpy(&vu1, before, sizeof vu1);
        run_program();
        return 1;
    }
    checked++;
    for (i = 0; i < (int)(VU1_MEM_BYTES / 16); i++)
        if (memcmp(vu1.mem + i * 16, after_i->mem + i * 16, 16)) { first = i; break; }
    {
        int regs = memcmp(&vu1.vf[24], &after_i->vf[24], 7 * 16) || memcmp(&vu1.vf[16], &after_i->vf[16], 4 * 16);
        if (first >= 0 || hh != hi_ || regs || vu1.tpc != after_i->tpc) {
            if (differ++ < 20) {
                hw_log(0, "vu1hle: run %d differs: gif %08x/%08x, regs %s, tpc %03x/%03x, first memory qword %03x (top %03x)",
                       checked, hi_, hh, regs ? "differ" : "same", after_i->tpc, vu1.tpc, first, vif1.top);
                if (first < 0 && hh != hi_) {   /* same memory, different packet: VU memory at the first kick */
                    int j, n = 0;
                    u32 o = (vif1.top + 0xE0) & 0x3FF;
                    for (j = 0; j < (int)(VU1_MEM_BYTES / 16) && n < 12; j++)
                        if (memcmp(xk_first[0] + j * 16, xk_first[1] + j * 16, 16)) {
                            /* xk_first[1]: the interpreter's (xk_mode 2), [0]: this file's (xk_mode 1) */
                            const u32 *a = (const u32 *)(xk_first[1] + j * 16), *c = (const u32 *)(xk_first[0] + j * 16);
                            hw_log(0, "vu1hle:   at the first kick, out+%03x (qword %03x): interpreter %08x %08x %08x %08x, here %08x %08x %08x %08x",
                                   (j - (int)o) & 0x3FF, j, a[0], a[1], a[2], a[3], c[0], c[1], c[2], c[3]);
                            n++;
                        }
                }
                if (first >= 0) {   /* every differing qword (up to 12), as offsets from the output start, and the batches */
                    int j, n = 0;
                    u32 o = (vif1.top + 0xE0) & 0x3FF, b = vif1.top & 0x3FF;
                    for (;;) {
                        const u16 *h = (const u16 *)(before->mem + b * 16);
                        hw_log(0, "vu1hle:   batch at %03x: count %u%s, z %d, matrix %04x", b, h[0] & 0x7FFF,
                               (h[0] & 0x8000) ? " (last)" : "", (s16)h[4], h[6]);
                        b = (b + 1 + 3 * (h[0] & 0x7FFF)) & 0x3FF;
                        if ((h[0] & 0x8000) || ++n > 8) break;
                    }
                    for (j = 0, n = 0; j < (int)(VU1_MEM_BYTES / 16) && n < 12; j++)
                        if (memcmp(vu1.mem + j * 16, after_i->mem + j * 16, 16)) {
                            const u32 *a = (const u32 *)(after_i->mem + j * 16), *c = (const u32 *)(vu1.mem + j * 16);
                            hw_log(0, "vu1hle:   out+%03x: interpreter %08x %08x %08x %08x, here %08x %08x %08x %08x",
                                   (j - (int)o) & 0x3FF, a[0], a[1], a[2], a[3], c[0], c[1], c[2], c[3]);
                            n++;
                        }
                }
            }
        }
    }
    if ((checked & 1023) == 0) hw_log(2, "vu1hle: %d runs checked, %d differ, %llu declined", checked, differ,
                                      (unsigned long long)hle_declined);
    return 1;
}

/* vu1x_run calls this first: 1 when the run was taken care of here */
static int hle_dispatch(void)
{
    if (hle_mode < 0) {
        const char *e = getenv("DOTR_VU1HLE");
        hle_mode = !e ? 1 : (e[0] == '0') ? 0 : (e[0] == 'v') ? 2 : 1;
        if (hle_mode == 2 && strchr(e, ':')) hle_every = (unsigned)atoi(strchr(e, ':') + 1) ? (unsigned)atoi(strchr(e, ':') + 1) : 1;
        if (hle_mode) hw_log(2, "vu1hle: draw method 0x030 in C%s", hle_mode == 2 ? " (verified against the interpreter)" : "");
    }
    if (!hle_mode || (vu1.tpc & 0x7FF) != 0) return 0;
    if (hle_mode == 2) {
        u32 m;
        memcpy(&m, vu1.mem, 4);
        if ((m & 0xFFFF) != 0x030 && (m & 0xFFFF) != 0x1A4 && (m & 0xFFFF) != 0x274) return 0;
        if (++hle_seen % hle_every) return hle_try();
        return hle_verify_run();
    }
    return hle_try();
}

#endif
