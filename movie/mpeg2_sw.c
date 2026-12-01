/* mpeg2_sw.c - the port's own MPEG-2 video decoder (Main profile at Main level, 4:2:0: what the game's PSS
 * movies use), behind the same interface as mpeg2_mf.c. Windows' decoder is not everywhere: Wine and Proton (the
 * Steam Deck, Linux) have none, and some Windows editions ship without it. This one needs nothing from the system.
 *
 * Written from ISO/IEC 13818-2. The variable-length code tables are the standard's (tables B-1 to B-15). Frame
 * pictures with frame or field prediction and frame or field DCT, field pictures, dual prime, both coefficient
 * tables, both scans, the non-linear quantiser scale, loaded matrices, concealment motion vectors. The IDCT is
 * the separable double-precision one (IEEE 1180 accurate). Output: frames in display order, as RGBA. Used through
 * mpeg2.c. Checked against another decoder on all the disc's movies with tools/m2vtest.c (~70-78 dB PSNR: the
 * IDCT's rounding). */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "mpeg2.h"

typedef struct sw_dec sw_dec;

/* ---- tables (ISO/IEC 13818-2 annex B) ------------------------------------------------------------------- */

static const uint8_t scan_tab[2][64] = {
    { 0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
      35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 },
    { 0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3, 11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43,
      51, 59, 20, 28, 5, 13, 6, 14, 21, 29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39, 47, 55, 63 } };

static const uint8_t default_intra[64] = {   /* raster order */
     8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83 };

static const uint8_t q_nonlinear[32] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 32, 36, 40, 44, 48, 52,
                                         56, 64, 72, 80, 88, 96, 104, 112 };

/* B-1 macroblock_address_increment: code, length for increments 1..33, then escape (+33) and stuffing */
static const uint8_t mba_code[35][2] = {
    {0x1,1},{0x3,3},{0x2,3},{0x3,4},{0x2,4},{0x3,5},{0x2,5},{0x7,7},{0x6,7},{0xb,8},{0xa,8},{0x9,8},{0x8,8},{0x7,8},{0x6,8},
    {0x17,10},{0x16,10},{0x15,10},{0x14,10},{0x13,10},{0x12,10},{0x23,11},{0x22,11},{0x21,11},{0x20,11},{0x1f,11},{0x1e,11},
    {0x1d,11},{0x1c,11},{0x1b,11},{0x1a,11},{0x19,11},{0x18,11},{0x8,11},{0xf,11} };

/* B-2..B-4 macroblock_type: bits quant 16, forward 8, backward 4, pattern 2, intra 1 */
enum { MB_INTRA = 1, MB_PATTERN = 2, MB_BACK = 4, MB_FWD = 8, MB_QUANT = 16 };
static const struct { uint8_t code, len, type; } mbt_i[] = { {1,1,MB_INTRA}, {1,2,MB_QUANT|MB_INTRA} };
static const struct { uint8_t code, len, type; } mbt_p[] = {
    {1,1,MB_FWD|MB_PATTERN}, {1,2,MB_PATTERN}, {1,3,MB_FWD}, {3,5,MB_INTRA}, {2,5,MB_QUANT|MB_FWD|MB_PATTERN},
    {1,5,MB_QUANT|MB_PATTERN}, {1,6,MB_QUANT|MB_INTRA} };
static const struct { uint8_t code, len, type; } mbt_b[] = {
    {2,2,MB_FWD|MB_BACK}, {3,2,MB_FWD|MB_BACK|MB_PATTERN}, {2,3,MB_BACK}, {3,3,MB_BACK|MB_PATTERN}, {2,4,MB_FWD},
    {3,4,MB_FWD|MB_PATTERN}, {3,5,MB_INTRA}, {2,5,MB_QUANT|MB_FWD|MB_BACK|MB_PATTERN}, {3,6,MB_QUANT|MB_FWD|MB_PATTERN},
    {2,6,MB_QUANT|MB_BACK|MB_PATTERN}, {1,6,MB_QUANT|MB_INTRA} };

/* B-9 coded_block_pattern (4:2:0): code, length for cbp 0..63 */
static const uint8_t cbp_code[64][2] = {
    {0x1,9},{0xb,5},{0x9,5},{0xd,6},{0xd,4},{0x17,7},{0x13,7},{0x1f,8},{0xc,4},{0x16,7},{0x12,7},{0x1e,8},{0x13,5},{0x1b,8},
    {0x17,8},{0x13,8},{0xb,4},{0x15,7},{0x11,7},{0x1d,8},{0x11,5},{0x19,8},{0x15,8},{0x11,8},{0xf,6},{0xf,8},{0xd,8},{0x3,9},
    {0xf,5},{0xb,8},{0x7,8},{0x7,9},{0xa,4},{0x14,7},{0x10,7},{0x1c,8},{0xe,6},{0xe,8},{0xc,8},{0x2,9},{0x10,5},{0x18,8},
    {0x14,8},{0x10,8},{0xe,5},{0xa,8},{0x6,8},{0x6,9},{0x12,5},{0x1a,8},{0x16,8},{0x12,8},{0xd,5},{0x9,8},{0x5,8},{0x5,9},
    {0xc,5},{0x8,8},{0x4,8},{0x4,9},{0x7,3},{0xa,5},{0x8,5},{0xc,6} };

/* B-10 motion_code magnitude 0..16 (a sign bit follows a non-zero one) */
static const uint8_t mv_code[17][2] = {
    {0x1,1},{0x1,2},{0x1,3},{0x1,4},{0x3,6},{0x5,7},{0x4,7},{0x3,7},{0xb,9},{0xa,9},{0x9,9},{0x11,10},{0x10,10},{0xf,10},
    {0xe,10},{0xd,10},{0xc,10} };

/* B-12, B-13 dct_dc_size */
static const uint16_t dcl_code[12] = { 0x4, 0x0, 0x1, 0x5, 0x6, 0xe, 0x1e, 0x3e, 0x7e, 0xfe, 0x1fe, 0x1ff };
static const uint8_t dcl_len[12] = { 3, 2, 2, 3, 3, 4, 5, 6, 7, 8, 9, 9 };
static const uint16_t dcc_code[12] = { 0x0, 0x1, 0x2, 0x6, 0xe, 0x1e, 0x3e, 0x7e, 0xfe, 0x1fe, 0x3fe, 0x3ff };
static const uint8_t dcc_len[12] = { 2, 2, 2, 3, 4, 5, 6, 7, 8, 9, 10, 10 };

/* B-14 and B-15 dct coefficients: code, length per (run, level) entry below; then escape, end of block */
#define NRL 111
static const uint16_t b14[NRL + 2][2] = {
 {0x3,2},{0x4,4},{0x5,5},{0x6,7},{0x26,8},{0x21,8},{0xa,10},{0x1d,12},{0x18,12},{0x13,12},{0x10,12},{0x1a,13},{0x19,13},
 {0x18,13},{0x17,13},{0x1f,14},{0x1e,14},{0x1d,14},{0x1c,14},{0x1b,14},{0x1a,14},{0x19,14},{0x18,14},{0x17,14},{0x16,14},
 {0x15,14},{0x14,14},{0x13,14},{0x12,14},{0x11,14},{0x10,14},{0x18,15},{0x17,15},{0x16,15},{0x15,15},{0x14,15},{0x13,15},
 {0x12,15},{0x11,15},{0x10,15},{0x3,3},{0x6,6},{0x25,8},{0xc,10},{0x1b,12},{0x16,13},{0x15,13},{0x1f,15},{0x1e,15},
 {0x1d,15},{0x1c,15},{0x1b,15},{0x1a,15},{0x19,15},{0x13,16},{0x12,16},{0x11,16},{0x10,16},{0x5,4},{0x4,7},{0xb,10},
 {0x14,12},{0x14,13},{0x7,5},{0x24,8},{0x1c,12},{0x13,13},{0x6,5},{0xf,10},{0x12,12},{0x7,6},{0x9,10},{0x12,13},{0x5,6},
 {0x1e,12},{0x14,16},{0x4,6},{0x15,12},{0x7,7},{0x11,12},{0x5,7},{0x11,13},{0x27,8},{0x10,13},{0x23,8},{0x1a,16},{0x22,8},
 {0x19,16},{0x20,8},{0x18,16},{0xe,10},{0x17,16},{0xd,10},{0x16,16},{0x8,10},{0x15,16},{0x1f,12},{0x1a,12},{0x19,12},
 {0x17,12},{0x16,12},{0x1f,13},{0x1e,13},{0x1d,13},{0x1c,13},{0x1b,13},{0x1f,16},{0x1e,16},{0x1d,16},{0x1c,16},{0x1b,16},
 {0x1,6},{0x2,2} };
static const uint16_t b15[NRL + 2][2] = {
 {0x02,2},{0x06,3},{0x07,4},{0x1c,5},{0x1d,5},{0x05,6},{0x04,6},{0x7b,7},{0x7c,7},{0x23,8},{0x22,8},{0xfa,8},{0xfb,8},
 {0xfe,8},{0xff,8},{0x1f,14},{0x1e,14},{0x1d,14},{0x1c,14},{0x1b,14},{0x1a,14},{0x19,14},{0x18,14},{0x17,14},{0x16,14},
 {0x15,14},{0x14,14},{0x13,14},{0x12,14},{0x11,14},{0x10,14},{0x18,15},{0x17,15},{0x16,15},{0x15,15},{0x14,15},{0x13,15},
 {0x12,15},{0x11,15},{0x10,15},{0x02,3},{0x06,5},{0x79,7},{0x27,8},{0x20,8},{0x16,13},{0x15,13},{0x1f,15},{0x1e,15},
 {0x1d,15},{0x1c,15},{0x1b,15},{0x1a,15},{0x19,15},{0x13,16},{0x12,16},{0x11,16},{0x10,16},{0x05,5},{0x07,7},{0xfc,8},
 {0x0c,10},{0x14,13},{0x07,5},{0x26,8},{0x1c,12},{0x13,13},{0x06,6},{0xfd,8},{0x12,12},{0x07,6},{0x04,9},{0x12,13},
 {0x06,7},{0x1e,12},{0x14,16},{0x04,7},{0x15,12},{0x05,7},{0x11,12},{0x78,7},{0x11,13},{0x7a,7},{0x10,13},{0x21,8},
 {0x1a,16},{0x25,8},{0x19,16},{0x24,8},{0x18,16},{0x05,9},{0x17,16},{0x07,9},{0x16,16},{0x0d,10},{0x15,16},{0x1f,12},
 {0x1a,12},{0x19,12},{0x17,12},{0x16,12},{0x1f,13},{0x1e,13},{0x1d,13},{0x1c,13},{0x1b,13},{0x1f,16},{0x1e,16},{0x1d,16},
 {0x1c,16},{0x1b,16},{0x01,6},{0x06,4} };
static const uint8_t rl_level[NRL] = {
  1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
  1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18, 1, 2, 3, 4, 5, 1, 2, 3, 4, 1, 2, 3, 1, 2, 3, 1, 2, 3, 1, 2, 1, 2,
  1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
static const uint8_t rl_run[NRL] = {
  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 5, 5, 5, 6, 6, 6, 7, 7, 8, 8,
  9, 9,10,10,11,11,12,12,13,13,14,14,15,15,16,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31 };

/* lookup tables built from the code tables: index = the next n bits; entry = value << 8 | code length (0: none) */
#define V_ESC 0x7E
#define V_EOB 0x7F
static uint16_t lk_mba[1 << 11], lk_cbp[1 << 9], lk_mv[1 << 10], lk_dcl[1 << 9], lk_dcc[1 << 10];
static uint16_t lk_mbt[4][1 << 6];
static uint32_t lk_coef[2][1 << 16];   /* run << 16 | level << 8 | length; run V_ESC / V_EOB */
static double idct_c[8][8];
static int tables_built;

static void put_code(uint16_t *t, int bits, unsigned code, int len, unsigned val)
{
    unsigned i, n = 1u << (bits - len), base = code << (bits - len);
    for (i = 0; i < n; i++) t[base + i] = (uint16_t)(val << 8 | (unsigned)len);
}

static void build_tables(void)
{
    int i, t, u, x;
    if (tables_built) return;
    for (i = 0; i < 35; i++) put_code(lk_mba, 11, mba_code[i][0], mba_code[i][1], (unsigned)(i < 33 ? i + 1 : i == 33 ? 0xFE : 0xFF));
    for (i = 0; i < 64; i++) put_code(lk_cbp, 9, cbp_code[i][0], cbp_code[i][1], (unsigned)i);
    for (i = 0; i < 17; i++) put_code(lk_mv, 10, mv_code[i][0], mv_code[i][1], (unsigned)i);
    for (i = 0; i < 12; i++) put_code(lk_dcl, 9, dcl_code[i], dcl_len[i], (unsigned)i);
    for (i = 0; i < 12; i++) put_code(lk_dcc, 10, dcc_code[i], dcc_len[i], (unsigned)i);
    for (i = 0; i < 2; i++) put_code(lk_mbt[1], 6, mbt_i[i].code, mbt_i[i].len, mbt_i[i].type);
    for (i = 0; i < 7; i++) put_code(lk_mbt[2], 6, mbt_p[i].code, mbt_p[i].len, mbt_p[i].type);
    for (i = 0; i < 11; i++) put_code(lk_mbt[3], 6, mbt_b[i].code, mbt_b[i].len, mbt_b[i].type);
    for (t = 0; t < 2; t++) {
        const uint16_t (*tab)[2] = t ? b15 : b14;
        for (i = 0; i < NRL + 2; i++) {
            unsigned len = tab[i][1], n = 1u << (16 - len), base = (unsigned)tab[i][0] << (16 - len), k;
            unsigned run = i < NRL ? rl_run[i] : i == NRL ? V_ESC : V_EOB, lev = i < NRL ? rl_level[i] : 0;
            for (k = 0; k < n; k++) lk_coef[t][base + k] = run << 16 | lev << 8 | len;
        }
    }
    for (u = 0; u < 8; u++)
        for (x = 0; x < 8; x++) idct_c[u][x] = (u ? 0.5 : 0.5 / sqrt(2.0)) * cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0);
    tables_built = 1;
}

/* ---- bit reader -------------------------------------------------------------------------------------- */

typedef struct { const uint8_t *p; size_t n, pos; } br;   /* pos in bits; reads past the end give zeros */

static inline uint32_t br_show32(const br *b)
{
    size_t i = b->pos >> 3;
    uint64_t v = 0;
    int k;
    if (i + 8 <= b->n) {
        const uint8_t *q = b->p + i;
        v = (uint64_t)q[0] << 56 | (uint64_t)q[1] << 48 | (uint64_t)q[2] << 40 | (uint64_t)q[3] << 32 |
            (uint64_t)q[4] << 24 | (uint64_t)q[5] << 16 | (uint64_t)q[6] << 8 | q[7];
    } else
        for (k = 0; k < 8; k++) v = v << 8 | (i + k < b->n ? b->p[i + k] : 0);
    return (uint32_t)(v << (b->pos & 7) >> 32);
}
static inline uint32_t br_show(const br *b, int n) { return br_show32(b) >> (32 - n); }
static inline void br_skip(br *b, int n) { b->pos += (size_t)n; }
static inline uint32_t br_get(br *b, int n) { uint32_t v = n ? br_show(b, n) : 0; b->pos += (size_t)n; return v; }
static inline int br_more(const br *b) { return b->pos < b->n * 8; }

/* ---- decoder state ------------------------------------------------------------------------------------- */

typedef struct frame { uint8_t *y, *cb, *cr; int64_t pts; } frame;

struct sw_dec {
    mpeg2_frame_fn fn;
    void *user;
    /* input: the elementary stream not yet decoded */
    uint8_t *buf; size_t n, cap, scan;
    int64_t pending_pts;   /* PTS of the next picture start */
    /* sequence */
    int w, h, mbw, mbh, have_seq;
    int cw, ch;                         /* chroma plane size */
    uint8_t wi[64], wn[64];             /* intra / non-intra matrices, raster order */
    int mpeg2;
    /* picture */
    int ptype, fcode[2][2], dc_prec, pstruct, tff, fpfd, conceal, qtype, ivlc, alt, pending_pic, in_pic, skip_pic;
    int64_t pic_pts;
    frame fr[3];                        /* reference and current frames */
    frame *fwd, *bwd, *cur;             /* forward reference, backward reference (the newer one), being decoded */
    int have_bwd, have_fwd, out_bwd;    /* out_bwd: bwd not yet delivered */
    int second_field;
    /* slice / macroblock */
    int qscale, dc_pred[3], pmv[2][2][2], last_type, last_mvs[2][2][2], last_mtype, last_fsel[2][2];
    int16_t blk[64];
    uint32_t *rgba;
    int errors;
};

static char err[160];
const char *sw_error(void) { return err; }

/* ---- output ----------------------------------------------------------------------------------------------- */

static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* BT.601, studio range: the products per sample value, and a clamp over the reachable range */
static int t_y[256], t_rv[256], t_gu[256], t_gv[256], t_bu[256];
static uint8_t t_clamp[2048];
#define CLAMP(v) t_clamp[((v) >> 8) + 1024 - 512]

static void color_tables(void)
{
    int i;
    for (i = 0; i < 256; i++) {
        t_y[i] = (i - 16) * 298 + 128; t_rv[i] = 409 * (i - 128); t_gu[i] = -100 * (i - 128); t_gv[i] = -208 * (i - 128);
        t_bu[i] = 516 * (i - 128);
    }
    for (i = 0; i < 2048; i++) t_clamp[i] = clamp8(i - 512);
}

static void deliver(sw_dec *d, const frame *f)
{
    int x, y;
    for (y = 0; y < d->h; y++) {
        const uint8_t *yr = f->y + (size_t)y * d->w, *ur = f->cb + (size_t)(y >> 1) * d->cw, *vr = f->cr + (size_t)(y >> 1) * d->cw;
        uint32_t *o = d->rgba + (size_t)y * d->w;
        for (x = 0; x + 1 < d->w; x += 2) {   /* two pixels share their chroma */
            int rv = t_rv[vr[x >> 1]], g = t_gu[ur[x >> 1]] + t_gv[vr[x >> 1]], bu = t_bu[ur[x >> 1]], c0 = t_y[yr[x]], c1 = t_y[yr[x + 1]];
            o[x] = CLAMP(c0 + rv) | ((uint32_t)CLAMP(c0 + g) << 8) | ((uint32_t)CLAMP(c0 + bu) << 16) | 0xFF000000u;
            o[x + 1] = CLAMP(c1 + rv) | ((uint32_t)CLAMP(c1 + g) << 8) | ((uint32_t)CLAMP(c1 + bu) << 16) | 0xFF000000u;
        }
        if (x < d->w) {   /* an odd width's last pixel */
            int rv = t_rv[vr[x >> 1]], g = t_gu[ur[x >> 1]] + t_gv[vr[x >> 1]], bu = t_bu[ur[x >> 1]], c0 = t_y[yr[x]];
            o[x] = CLAMP(c0 + rv) | ((uint32_t)CLAMP(c0 + g) << 8) | ((uint32_t)CLAMP(c0 + bu) << 16) | 0xFF000000u;
        }
    }
    d->fn(d->user, d->rgba, d->w, d->h, f->pts >= 0 ? f->pts * 1000 / 9 : -1);
}

/* test hook (movie/tools): the planes of each frame delivered, before the colour conversion */
void (*mpeg2_sw_yuv_hook)(const uint8_t *y, const uint8_t *cb, const uint8_t *cr, int w, int h);

static void output(sw_dec *d, const frame *f)
{
    if (mpeg2_sw_yuv_hook) mpeg2_sw_yuv_hook(f->y, f->cb, f->cr, d->w, d->h);
    deliver(d, f);
}

/* ---- headers --------------------------------------------------------------------------------------------- */

static int alloc_frames(sw_dec *d)
{
    int i;
    size_t ys = (size_t)d->mbw * 16 * d->mbh * 16, cs = ys / 4;
    for (i = 0; i < 3; i++) {
        free(d->fr[i].y);
        d->fr[i].y = (uint8_t *)calloc(ys + 2 * cs, 1);
        if (!d->fr[i].y) return 0;
        memset(d->fr[i].y + ys, 128, 2 * cs);
        d->fr[i].cb = d->fr[i].y + ys; d->fr[i].cr = d->fr[i].cb + cs;
    }
    free(d->rgba);
    d->rgba = (uint32_t *)malloc((size_t)d->w * d->h * 4);
    return d->rgba != NULL;
}

static void sequence_header(sw_dec *d, br *b)
{
    int w = (int)br_get(b, 12), h = (int)br_get(b, 12), i;
    br_skip(b, 4 + 4 + 18 + 1 + 10 + 1);   /* aspect, rate, bit rate, marker, vbv, constrained */
    if (br_get(b, 1)) for (i = 0; i < 64; i++) d->wi[scan_tab[0][i]] = (uint8_t)br_get(b, 8);
    else memcpy(d->wi, default_intra, 64);
    if (br_get(b, 1)) for (i = 0; i < 64; i++) d->wn[scan_tab[0][i]] = (uint8_t)br_get(b, 8);
    else memset(d->wn, 16, 64);
    if (!d->have_seq || w != d->w || h != d->h) {
        d->w = w; d->h = h; d->mbw = (w + 15) / 16; d->mbh = (h + 15) / 16;
        d->cw = d->mbw * 8; d->ch = d->mbh * 8;
        if (!alloc_frames(d)) { snprintf(err, sizeof err, "out of memory"); d->have_seq = 0; return; }
        d->have_bwd = d->have_fwd = d->out_bwd = 0;
    }
    d->have_seq = 1;
}

static void extension(sw_dec *d, br *b)
{
    int id = (int)br_get(b, 4), i;
    if (id == 1) {          /* sequence extension: size extensions only matter past 4095, MP@ML has none */
        d->mpeg2 = 1;
    } else if (id == 3) {   /* quant matrix extension */
        if (br_get(b, 1)) for (i = 0; i < 64; i++) d->wi[scan_tab[0][i]] = (uint8_t)br_get(b, 8);
        if (br_get(b, 1)) for (i = 0; i < 64; i++) d->wn[scan_tab[0][i]] = (uint8_t)br_get(b, 8);
    } else if (id == 8) {   /* picture coding extension */
        d->fcode[0][0] = (int)br_get(b, 4); d->fcode[0][1] = (int)br_get(b, 4);
        d->fcode[1][0] = (int)br_get(b, 4); d->fcode[1][1] = (int)br_get(b, 4);
        d->dc_prec = (int)br_get(b, 2); d->pstruct = (int)br_get(b, 2); d->tff = (int)br_get(b, 1);
        d->fpfd = (int)br_get(b, 1); d->conceal = (int)br_get(b, 1); d->qtype = (int)br_get(b, 1);
        d->ivlc = (int)br_get(b, 1); d->alt = (int)br_get(b, 1);
    }
}

static void finish_picture(sw_dec *d);

static void picture_header(sw_dec *d, br *b)
{
    if (d->in_pic) finish_picture(d);
    br_skip(b, 10);   /* temporal reference */
    d->ptype = (int)br_get(b, 3);
    br_skip(b, 16);   /* vbv delay */
    if (d->ptype == 2 || d->ptype == 3) {   /* MPEG-1 style codes: full_pel and f_code (MPEG-2 keeps them 0 / 7) */
        int fp = (int)br_get(b, 1), fc = (int)br_get(b, 3);
        d->fcode[0][0] = d->fcode[0][1] = fc; (void)fp;
        if (d->ptype == 3) { br_skip(b, 1); fc = (int)br_get(b, 3); d->fcode[1][0] = d->fcode[1][1] = fc; }
    }
    /* MPEG-1 defaults, replaced by the picture coding extension */
    d->dc_prec = 0; d->pstruct = 3; d->tff = 0; d->fpfd = 1; d->conceal = 0; d->qtype = 0; d->ivlc = 0; d->alt = 0;
    d->pending_pic = 1;
    d->pic_pts = d->pending_pts; d->pending_pts = -1;
}

/* the picture's first slice: the frames it uses */
static void start_picture(sw_dec *d)
{
    int i;
    d->pending_pic = 0;
    d->skip_pic = 0;
    if (!d->have_seq || d->ptype < 1 || d->ptype > 3) { d->skip_pic = 1; return; }
    if (d->pstruct != 3 && d->second_field) {   /* the second field of a field picture pair: same frame */
        d->in_pic = 1;
        return;
    }
    if (d->ptype == 3) {
        if (!d->have_fwd || !d->have_bwd) { d->skip_pic = 1; return; }   /* B before two references: dropped */
        for (i = 0; i < 3; i++) if (&d->fr[i] != d->fwd && &d->fr[i] != d->bwd) d->cur = &d->fr[i];
    } else {
        if (d->ptype == 2 && !d->have_bwd) { d->skip_pic = 1; return; }  /* P with no reference: dropped */
        if (d->out_bwd && d->have_bwd) { output(d, d->bwd); d->out_bwd = 0; }   /* the older reference is due now */
        /* the slot that is neither reference (the forward one is replaced) */
        for (i = 0; i < 3; i++) if (&d->fr[i] != d->bwd && &d->fr[i] != d->fwd) { d->cur = &d->fr[i]; break; }
        if (d->have_bwd) { d->fwd = d->bwd; d->have_fwd = 1; }
    }
    d->cur->pts = d->pic_pts;
    d->in_pic = 1;
}

static void finish_picture(sw_dec *d)
{
    if (!d->in_pic) return;
    d->in_pic = 0;
    if (d->pstruct != 3 && !d->second_field) { d->second_field = 1; return; }   /* wait for the other field */
    d->second_field = 0;
    if (d->ptype == 3) output(d, d->cur);
    else { d->bwd = d->cur; d->have_bwd = 1; d->out_bwd = 1; }
}

/* ---- blocks ------------------------------------------------------------------------------------------------ */

static void idct_put(int16_t *blk, uint8_t *dst, int stride, int add)
{
    double t[64];
    int u, v, x, y, rows[8], nr = 0;
    for (y = 0; y < 8; y++) {          /* rows: t[y][x] = sum_u c[u][x] F[y][u]; an empty row adds nothing */
        const int16_t *f = blk + y * 8;
        if (!(f[0] | f[1] | f[2] | f[3] | f[4] | f[5] | f[6] | f[7])) continue;
        rows[nr++] = y;
        for (x = 0; x < 8; x++) {
            double s = 0;
            for (u = 0; u < 8; u++) if (f[u]) s += idct_c[u][x] * f[u];
            t[y * 8 + x] = s;
        }
    }
    for (x = 0; x < 8; x++)
        for (y = 0; y < 8; y++) {
            double s = 0;
            int r, k;
            for (k = 0; k < nr; k++) { v = rows[k]; s += idct_c[v][y] * t[v * 8 + x]; }
            r = (int)(s + 4096.5) - 4096;   /* floor(s + 0.5): s stays well within +-4096 */
            if (r < -256) r = -256; else if (r > 255) r = 255;
            dst[y * stride + x] = clamp8(add ? dst[y * stride + x] + r : r);
        }
}

/* one block's coefficients into d->blk (dequantised, saturated, mismatch-controlled); 0 on a bitstream error */
static int read_block(sw_dec *d, br *b, int comp, int intra)
{
    int16_t *blk = d->blk;
    const uint8_t *scan = scan_tab[d->alt];
    const uint8_t *wm = intra ? d->wi : d->wn;
    const uint32_t *tab = lk_coef[intra && d->ivlc];
    int i, sum = 0, q = d->qtype ? q_nonlinear[d->qscale] : d->qscale * 2;
    memset(blk, 0, sizeof d->blk);
    if (intra) {
        int cc = comp < 4 ? 0 : comp - 3, size, diff = 0;
        uint16_t e = cc ? lk_dcc[br_show(b, 10)] : lk_dcl[br_show(b, 9)];
        if (!(e & 0xFF)) return 0;
        br_skip(b, e & 0xFF);
        size = e >> 8;
        if (size) {
            diff = (int)br_get(b, size);
            if (!(diff >> (size - 1))) diff -= (1 << size) - 1;
        }
        d->dc_pred[cc] += diff;
        blk[0] = (int16_t)(d->dc_pred[cc] << (3 - d->dc_prec));
        sum = blk[0];
        i = 1;
    } else {
        i = 0;
        if (br_show(b, 1)) {   /* the first coefficient's short code: '1s' = run 0, level 1 */
            int s = (int)br_show(b, 2) & 1, val;
            br_skip(b, 2);
            val = ((2 + 1) * wm[scan[0]] * q) / 32;
            blk[scan[0]] = (int16_t)(s ? -val : val);
            sum += blk[scan[0]];
            i = 1;
        }
    }
    for (;;) {
        uint32_t e = tab[br_show(b, 16)];
        int run, level, len = (int)(e & 0xFF), pos, val;
        if (!len) return 0;
        run = (int)(e >> 16);
        if (run == V_EOB) { br_skip(b, len); break; }
        br_skip(b, len);
        if (run == V_ESC) {
            run = (int)br_get(b, 6);
            level = (int)br_get(b, 12);
            if (level >= 2048) level -= 4096;
            if (level == 0 || level == -2048) return 0;
        } else {
            level = (int)((e >> 8) & 0xFF);
            if (br_get(b, 1)) level = -level;
        }
        i += run;
        if (i > 63) return 0;
        pos = scan[i];
        if (intra) val = (level * wm[pos] * q * 2) / 32;
        else val = ((2 * level + (level > 0 ? 1 : -1)) * wm[pos] * q) / 32;
        if (val > 2047) val = 2047; else if (val < -2048) val = -2048;
        blk[pos] = (int16_t)val;
        sum += val;
        i++;
    }
    if (!(sum & 1)) blk[63] ^= 1;
    return 1;
}

/* ---- motion compensation ---------------------------------------------------------------------------------- */

/* a w x h block from ref (plane pw x ph, row step rs, row start offset) at half-pel position (hx, hy) into dst
 * (row step ds); avg: averaged with what is there (bidirectional) */
static void mc_block(uint8_t *dst, int ds, const uint8_t *ref, int rs, int pw, int ph, int x, int y, int hx, int hy,
                     int w, int h, int avg)
{
    int i, j, xi = x + (hx >> 1), yi = y + (hy >> 1), fx = hx & 1, fy = hy & 1;
    if (xi < 0) xi = 0;
    if (yi < 0) yi = 0;
    if (xi + w + fx > pw) xi = pw - w - fx;
    if (yi + h + fy > ph) yi = ph - h - fy;
    for (j = 0; j < h; j++) {
        const uint8_t *s = ref + (size_t)(yi + j) * rs + xi, *s2 = s + rs;
        uint8_t *o = dst + (size_t)j * ds;
        for (i = 0; i < w; i++) {
            int p;
            if (fx && fy) p = (s[i] + s[i + 1] + s2[i] + s2[i + 1] + 2) >> 2;
            else if (fx) p = (s[i] + s[i + 1] + 1) >> 1;
            else if (fy) p = (s[i] + s2[i] + 1) >> 1;
            else p = s[i];
            o[i] = (uint8_t)(avg ? (o[i] + p + 1) >> 1 : p);
        }
    }
}

/* prediction of one macroblock from one reference, one direction: frame motion (one vector) or field motion (two,
 * each with its field select) in a frame picture, or in a field picture */
static void predict(sw_dec *d, const frame *ref, int mx, int my, int field_mc, const int mv[2][2], const int fsel[2],
                    int avg)
{
    int W = d->mbw * 16, H = d->mbh * 16, CW = d->cw, CH = d->ch;
    uint8_t *y = d->cur->y + (size_t)my * 16 * W + mx * 16;
    uint8_t *cb = d->cur->cb + (size_t)my * 8 * CW + mx * 8, *cr = d->cur->cr + (size_t)my * 8 * CW + mx * 8;
    if (d->pstruct == 3 && !field_mc) {
        int vx = mv[0][0], vy = mv[0][1], cx = vx / 2, cy = vy / 2;
        mc_block(y, W, ref->y, W, W, H, mx * 16, my * 16, vx, vy, 16, 16, avg);
        mc_block(cb, CW, ref->cb, CW, CW, CH, mx * 8, my * 8, cx, cy, 8, 8, avg);
        mc_block(cr, CW, ref->cr, CW, CW, CH, mx * 8, my * 8, cx, cy, 8, 8, avg);
    } else if (d->pstruct == 3) {   /* field prediction in a frame picture: each field of the macroblock on its own */
        int r;
        for (r = 0; r < 2; r++) {
            int vx = mv[r][0], vy = mv[r][1], cx = vx / 2, cy = vy / 2, fs = fsel[r];
            mc_block(y + r * W, 2 * W, ref->y + fs * W, 2 * W, W, H / 2, mx * 16, my * 8, vx, vy, 16, 8, avg);
            mc_block(cb + r * CW, 2 * CW, ref->cb + fs * CW, 2 * CW, CW, CH / 2, mx * 8, my * 4, cx, cy, 8, 4, avg);
            mc_block(cr + r * CW, 2 * CW, ref->cr + fs * CW, 2 * CW, CW, CH / 2, mx * 8, my * 4, cx, cy, 8, 4, avg);
        }
    } else {                        /* a field picture: the macroblock is 16x16 of this field */
        int bf = d->pstruct == 2, n = field_mc ? 2 : 1, r;   /* field_mc here: 16x8 prediction */
        uint8_t *fy = d->cur->y + bf * W, *fcb = d->cur->cb + bf * CW, *fcr = d->cur->cr + bf * CW;
        for (r = 0; r < n; r++) {
            int hh = 16 / n, vx = mv[r][0], vy = mv[r][1], cx = vx / 2, cy = vy / 2, fs = fsel[r];
            mc_block(fy + (size_t)(my * 16 + r * hh) * 2 * W + mx * 16, 2 * W, ref->y + fs * W, 2 * W, W, H / 2,
                     mx * 16, my * 16 + r * hh, vx, vy, 16, hh, avg);
            mc_block(fcb + (size_t)(my * 8 + r * hh / 2) * 2 * CW + mx * 8, 2 * CW, ref->cb + fs * CW, 2 * CW, CW, CH / 2,
                     mx * 8, my * 8 + r * hh / 2, cx, cy, 8, hh / 2, avg);
            mc_block(fcr + (size_t)(my * 8 + r * hh / 2) * 2 * CW + mx * 8, 2 * CW, ref->cr + fs * CW, 2 * CW, CW, CH / 2,
                     mx * 8, my * 8 + r * hh / 2, cx, cy, 8, hh / 2, avg);
        }
        (void)y; (void)cb; (void)cr;
    }
}

/* ---- macroblocks -------------------------------------------------------------------------------------------- */

static int read_mv_component(sw_dec *d, br *b, int fcode, int pred, int *out)
{
    uint16_t e = lk_mv[br_show(b, 10)];
    int code, rsize = fcode - 1, f = 1 << rsize, delta, v, low = -16 * f, high = 16 * f - 1;
    if (!(e & 0xFF)) return 0;
    br_skip(b, e & 0xFF);
    code = e >> 8;
    if (code && br_get(b, 1)) code = -code;
    if (f == 1 || code == 0) delta = code;
    else {
        int res = (int)br_get(b, rsize);
        delta = (abs(code) - 1) * f + res + 1;
        if (code < 0) delta = -delta;
    }
    v = pred + delta;
    if (v < low) v += 32 * f;
    else if (v > high) v -= 32 * f;
    *out = v;
    return 1;
}

static int read_dmv(br *b)
{
    if (!br_get(b, 1)) return 0;
    return br_get(b, 1) ? -1 : 1;
}

/* motion vectors of one direction s; mtype 1 field, 2 frame, 3 dual prime (frame pictures: as frame_motion_type;
 * field pictures: 1 field, 2 16x8, 3 dual prime). Fills mv[r][t], fsel[r] and dmv. */
static int read_motion(sw_dec *d, br *b, int s, int mtype, int mv[2][2], int fsel[2], int dmv[2])
{
    int fc0 = d->fcode[s][0], fc1 = d->fcode[s][1];
    int frame_pic = d->pstruct == 3;
    int two = frame_pic ? mtype == 1 : mtype == 2;
    int field_fmt = frame_pic ? mtype != 2 : 1;   /* vertical vectors in field units */
    int r;
    if (!two) {
        int vy;
        if (!frame_pic && mtype != 3) fsel[0] = (int)br_get(b, 1);
        if (!read_mv_component(d, b, fc0, d->pmv[0][s][0], &mv[0][0])) return 0;
        if (mtype == 3) dmv[0] = read_dmv(b);
        if (!read_mv_component(d, b, fc1, (frame_pic && field_fmt) ? d->pmv[0][s][1] >> 1 : d->pmv[0][s][1], &vy)) return 0;
        if (mtype == 3) dmv[1] = read_dmv(b);
        mv[0][1] = vy;
        d->pmv[0][s][0] = d->pmv[1][s][0] = mv[0][0];
        d->pmv[0][s][1] = d->pmv[1][s][1] = (frame_pic && field_fmt) ? vy * 2 : vy;
        return 1;
    }
    for (r = 0; r < 2; r++) {
        int vy;
        fsel[r] = (int)br_get(b, 1);
        if (!read_mv_component(d, b, fc0, d->pmv[r][s][0], &mv[r][0])) return 0;
        if (!read_mv_component(d, b, fc1, frame_pic ? d->pmv[r][s][1] >> 1 : d->pmv[r][s][1], &vy)) return 0;
        mv[r][1] = vy;
        d->pmv[r][s][0] = mv[r][0];
        d->pmv[r][s][1] = frame_pic ? vy * 2 : vy;
    }
    return 1;
}

/* dual prime: the two field predictions of a frame picture averaged, each made of its same-parity vector and the
 * derived opposite-parity one (7.6.3.6) */
static void dual_prime_frame(sw_dec *d, int mx, int my, const int mv[2], const int dmv[2])
{
    int W = d->mbw * 16, H = d->mbh * 16, CW = d->cw, CH = d->ch, r;
    uint8_t *y = d->cur->y + (size_t)my * 16 * W + mx * 16;
    uint8_t *cb = d->cur->cb + (size_t)my * 8 * CW + mx * 8, *cr = d->cur->cr + (size_t)my * 8 * CW + mx * 8;
    const frame *ref = d->fwd;
    for (r = 0; r < 2; r++) {   /* r: the field of the macroblock being predicted */
        int k, vx[2], vy[2], fs[2];
        /* same parity */
        vx[0] = mv[0]; vy[0] = mv[1]; fs[0] = r;
        /* opposite parity: vector scaled by the field distance, plus dmv, with the parity line offset */
        {   /* m: the distance to the other-parity reference field; e: the half-line between the parities */
            int m = d->tff ? (r == 0 ? 1 : 3) : (r == 0 ? 3 : 1), e = r == 0 ? -1 : 1;
            vx[1] = ((mv[0] * m + (mv[0] > 0)) >> 1) + dmv[0];
            vy[1] = ((mv[1] * m + (mv[1] > 0)) >> 1) + e + dmv[1];
            fs[1] = !r;
        }
        for (k = 0; k < 2; k++) {
            int cx = vx[k] / 2, cy = vy[k] / 2;
            mc_block(y + r * W, 2 * W, ref->y + fs[k] * W, 2 * W, W, H / 2, mx * 16, my * 8, vx[k], vy[k], 16, 8, k);
            mc_block(cb + r * CW, 2 * CW, ref->cb + fs[k] * CW, 2 * CW, CW, CH / 2, mx * 8, my * 4, cx, cy, 8, 4, k);
            mc_block(cr + r * CW, 2 * CW, ref->cr + fs[k] * CW, 2 * CW, CW, CH / 2, mx * 8, my * 4, cx, cy, 8, 4, k);
        }
    }
}

static void put_blocks(sw_dec *d, br *b, int mx, int my, int cbp, int intra, int dct_field, int *ok)
{
    int W = d->mbw * 16, CW = d->cw, k;
    int bf = d->pstruct == 2, fp = d->pstruct != 3;   /* field picture: rows of one field */
    for (k = 0; k < 6; k++) {
        uint8_t *dst;
        int stride;
        if (!(cbp & (32 >> k))) continue;
        if (!read_block(d, b, k, intra)) { *ok = 0; return; }
        if (k < 4) {
            if (fp) { dst = d->cur->y + bf * W + (size_t)(my * 16 + (k >> 1) * 8) * 2 * W + mx * 16 + (k & 1) * 8; stride = 2 * W; }
            else if (dct_field) { dst = d->cur->y + (size_t)(my * 16 + (k >> 1)) * W + mx * 16 + (k & 1) * 8; stride = 2 * W; }
            else { dst = d->cur->y + (size_t)(my * 16 + (k >> 1) * 8) * W + mx * 16 + (k & 1) * 8; stride = W; }
        } else {
            uint8_t *pl = k == 4 ? d->cur->cb : d->cur->cr;
            if (fp) { dst = pl + bf * CW + (size_t)my * 8 * 2 * CW + mx * 8; stride = 2 * CW; }
            else { dst = pl + (size_t)my * 8 * CW + mx * 8; stride = CW; }
        }
        idct_put(d->blk, dst, stride, !intra);
    }
}

static void reset_dc(sw_dec *d) { d->dc_pred[0] = d->dc_pred[1] = d->dc_pred[2] = 1 << (7 + d->dc_prec); }

/* a skipped macroblock: P copies from the forward reference with a zero vector, B repeats the previous one's
 * prediction */
static void skipped_mb(sw_dec *d, int mx, int my)
{
    static const int fs0[2] = { 0, 1 };
    int zero[2][2] = { { 0, 0 }, { 0, 0 } }, fsel_cur[2];
    reset_dc(d);
    if (d->ptype == 2) {
        memset(d->pmv, 0, sizeof d->pmv);
        fsel_cur[0] = fsel_cur[1] = d->pstruct == 2;   /* field picture: same parity field */
        if (d->pstruct == 3) predict(d, d->fwd, mx, my, 0, zero, fs0, 0);
        else predict(d, d->fwd, mx, my, 0, zero, fsel_cur, 0);
        return;
    }
    {
        int t = d->last_type, avg = 0;
        if (t & MB_FWD) { predict(d, d->fwd, mx, my, d->last_mtype == (d->pstruct == 3 ? 1 : 2), (const int (*)[2])d->last_mvs[0], d->last_fsel[0], 0); avg = 1; }
        if (t & MB_BACK) predict(d, d->bwd, mx, my, d->last_mtype == (d->pstruct == 3 ? 1 : 2), (const int (*)[2])d->last_mvs[1], d->last_fsel[1], avg);
    }
}

static int macroblock(sw_dec *d, br *b, int mx, int my)
{
    int type, mtype = 2, dct_field = 0, cbp, ok = 1, s;
    int mv[2][2][2], fsel[2][2], dmv[2] = { 0, 0 };
    uint16_t e = lk_mbt[d->ptype][br_show(b, 6)];
    if (!(e & 0xFF)) return 0;
    br_skip(b, e & 0xFF);
    type = e >> 8;
    memset(mv, 0, sizeof mv);
    fsel[0][0] = fsel[0][1] = fsel[1][0] = fsel[1][1] = d->pstruct == 2;
    if (type & (MB_FWD | MB_BACK)) {
        if (d->pstruct == 3) { if (!d->fpfd) mtype = (int)br_get(b, 2); }
        else mtype = (int)br_get(b, 2);
    } else if (d->pstruct != 3) mtype = 1;   /* field picture, no motion: field prediction */
    if (d->pstruct == 3 && !d->fpfd && (type & (MB_INTRA | MB_PATTERN))) dct_field = (int)br_get(b, 1);
    if (type & MB_QUANT) d->qscale = (int)br_get(b, 5);
    if (type & MB_INTRA) {
        if (d->conceal) {   /* concealment vectors: read, kept as predictors, not used */
            int cm = d->pstruct == 3 ? 2 : 1;
            if (!read_motion(d, b, 0, cm, mv[0], fsel[0], dmv)) return 0;
            br_skip(b, 1);
        } else memset(d->pmv, 0, sizeof d->pmv);
        put_blocks(d, b, mx, my, 63, 1, dct_field, &ok);
        d->last_type = type;
        return ok;
    }
    reset_dc(d);
    for (s = 0; s < 2; s++)
        if (type & (s ? MB_BACK : MB_FWD))
            if (!read_motion(d, b, s, mtype, mv[s], fsel[s], dmv)) return 0;
    cbp = (type & MB_PATTERN) ? -1 : 0;
    if (cbp) {
        uint16_t c = lk_cbp[br_show(b, 9)];
        if (!(c & 0xFF)) return 0;
        br_skip(b, c & 0xFF);
        cbp = c >> 8;
    }
    /* prediction */
    if (d->ptype == 2 && !(type & MB_FWD)) {   /* P, no motion: zero vector frame prediction, predictors reset */
        int z[2][2] = { { 0, 0 }, { 0, 0 } }, f2[2];
        memset(d->pmv, 0, sizeof d->pmv);
        f2[0] = f2[1] = d->pstruct == 2;
        predict(d, d->fwd, mx, my, 0, z, f2, 0);
        mtype = d->pstruct == 3 ? 2 : 1;
    } else if (mtype == 3) {
        if (d->pstruct == 3) dual_prime_frame(d, mx, my, mv[0][0], dmv);
        else predict(d, d->fwd, mx, my, 0, mv[0], fsel[0], 0);   /* field dual prime: approximated by same parity */
    } else {
        int fm = d->pstruct == 3 ? mtype == 1 : mtype == 2, avg = 0;
        if (type & MB_FWD) { predict(d, d->fwd, mx, my, fm, mv[0], fsel[0], 0); avg = 1; }
        if (type & MB_BACK) predict(d, d->bwd, mx, my, fm, mv[1], fsel[1], avg);
    }
    d->last_type = type; d->last_mtype = mtype;
    memcpy(d->last_mvs, mv, sizeof mv); memcpy(d->last_fsel, fsel, sizeof fsel);
    if (cbp) put_blocks(d, b, mx, my, cbp, 0, dct_field, &ok);
    return ok;
}

static void slice(sw_dec *d, br *b, int vpos)
{
    int mbh_pic = d->pstruct == 3 ? d->mbh : d->mbh / 2, addr, my = vpos - 1;
    if (d->pending_pic) start_picture(d);
    if (d->skip_pic || !d->in_pic || my >= mbh_pic) return;
    d->qscale = (int)br_get(b, 5);
    if (br_get(b, 1)) { br_skip(b, 8); while (br_get(b, 1)) br_skip(b, 8); }   /* intra_slice etc., extra info */
    reset_dc(d);
    memset(d->pmv, 0, sizeof d->pmv);
    addr = my * d->mbw - 1;
    for (;;) {
        int inc = 0, mx, myy;
        for (;;) {   /* macroblock_address_increment, with escapes and stuffing */
            uint16_t e = lk_mba[br_show(b, 11)];
            if (!(e & 0xFF)) {
                if (!br_show(b, 23)) return;   /* the start code that ends the slice */
                d->errors++;
                return;
            }
            br_skip(b, e & 0xFF);
            if ((e >> 8) == 0xFE) inc += 33;
            else if ((e >> 8) != 0xFF) { inc += e >> 8; break; }
        }
        if (addr >= my * d->mbw) {   /* not the slice's first: macroblocks in between are skipped */
            int k;
            for (k = 1; k < inc; k++) {
                int a = addr + k;
                if (a / d->mbw >= mbh_pic) return;
                skipped_mb(d, a % d->mbw, a / d->mbw);
            }
        }
        addr += inc;
        mx = addr % d->mbw; myy = addr / d->mbw;
        if (myy >= mbh_pic) return;
        if (!macroblock(d, b, mx, myy)) { d->errors++; return; }
        if (!br_more(b) || !br_show(b, 23)) return;   /* next start code */
    }
}

/* ---- start codes ------------------------------------------------------------------------------------------- */

static void unit(sw_dec *d, const uint8_t *p, size_t n)
{
    br b;
    int code = p[3];
    b.p = p + 4; b.n = n - 4; b.pos = 0;
    if (code == 0x00) picture_header(d, &b);
    else if (code >= 0x01 && code <= 0xAF) { if (d->have_seq) slice(d, &b, code); }
    else {
        if (d->in_pic && code != 0xB5 && code != 0xB2) finish_picture(d);   /* sequence, GOP, end: picture over */
        if (code == 0xB3) sequence_header(d, &b);
        else if (code == 0xB5) extension(d, &b);
    }
}

static size_t next_start(const uint8_t *p, size_t from, size_t n)
{
    size_t i;
    for (i = from; i + 3 < n; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) return i;
    return (size_t)-1;
}

/* every complete unit (from a start code to the next) in the buffer */
static void run_units(sw_dec *d, int all)
{
    size_t s = next_start(d->buf, 0, d->n), e;
    if (s == (size_t)-1) { if (d->n > 3) { memmove(d->buf, d->buf + d->n - 3, 3); d->n = 3; } return; }
    for (;;) {
        e = next_start(d->buf, s + 4 > d->scan ? s + 4 : d->scan, d->n);
        if (e == (size_t)-1) {
            if (all) { unit(d, d->buf + s, d->n - s); s = d->n; }
            break;
        }
        unit(d, d->buf + s, e - s);
        s = e;
        d->scan = 0;
    }
    if (s > 0) { memmove(d->buf, d->buf + s, d->n - s); d->n -= s; }
    d->scan = d->n > 3 ? d->n - 3 : 0;   /* already searched up to here */
    if (d->scan < 4) d->scan = 0;
}

/* ---- interface --------------------------------------------------------------------------------------------- */

sw_dec *sw_open(int width, int height, double fps, mpeg2_frame_fn fn, void *user)
{
    sw_dec *d = (sw_dec *)calloc(1, sizeof *d);
    (void)width; (void)height; (void)fps;   /* the sequence header has them */
    build_tables();
    color_tables();
    if (!d) { snprintf(err, sizeof err, "out of memory"); return NULL; }
    d->fn = fn; d->user = user; d->pending_pts = -1;
    return d;
}

int sw_feed(sw_dec *d, const uint8_t *data, uint32_t size, int64_t pts90)
{
    if (d->n + size > d->cap) {
        size_t nc = d->cap ? d->cap : (1u << 20);
        uint8_t *nb;
        while (nc < d->n + size) nc *= 2;
        nb = (uint8_t *)realloc(d->buf, nc);
        if (!nb) { snprintf(err, sizeof err, "out of memory"); return 0; }
        d->buf = nb; d->cap = nc;
    }
    if (pts90 >= 0 && d->pending_pts < 0) d->pending_pts = pts90;
    memcpy(d->buf + d->n, data, size);
    d->n += size;
    run_units(d, 0);
    return 1;
}

void sw_drain(sw_dec *d)
{
    run_units(d, 1);
    if (d->in_pic) finish_picture(d);
    if (d->out_bwd && d->have_bwd) { output(d, d->bwd); d->out_bwd = 0; }
}

void sw_close(sw_dec *d)
{
    int i;
    if (!d) return;
    for (i = 0; i < 3; i++) free(d->fr[i].y);
    free(d->rgba); free(d->buf); free(d);
}

int sw_errors(const sw_dec *d) { return d->errors; }
