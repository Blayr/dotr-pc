/* native2d.c - the game's 2D shapes to the native renderer (render/nr.h).
 *
 * With it on (DOTR_RENDERER=native, gs_nat) the game's two 2D primitive writers (ExSortPrim_Pipe, ExSortNode_Pipe:
 * gen/rules.json mod_hooks "native") put a marker in front of the registers they send: A+D register 0x7F, its value
 * NR_MARK | how many registers follow. The marker travels through the game's draw lists and the queues like everything
 * else, so the order against the models stays the game's. Here (on the thread that processes the GS) the registers after a
 * marker are taken together: the shape they describe is drawn by nr_triangles, or, when this does not handle it, they are
 * written as if there had been no marker. The state registers are written either way, so what follows finds them. What
 * comes without a marker (the library's clears) is taken a primitive at a time (gs_native_prim), and what cannot be drawn
 * here the CPU renderer draws (gs_draw.c). The other renderers and captures ignore register 0x7F.
 *
 * Textures: decoded here from GS memory (gs_vram) in plain C and kept by content (nr_tex_*). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_internal.h"
#include "gs_fast.h"
#include "native.h"

#define MAXREG 1024
#define MAXBLK (4096 + 8)          /* a 1024x1024 texture of 8 bits a texel */

static struct { u32 reg; u64 v; } q[MAXREG];
static int nq, want;
int gs_native_collecting;          /* registers are being collected: gs_write_reg hands them to gs_native_reg */

enum { W_PRIM, W_TEST, W_BLEND, W_FRAME, W_TFX, W_TEXFMT, W_TEXMEM, W_TARGET, W_OTHER, W_N };
static const char *const w_name[W_N] = { "primitive type", "tests", "blend", "frame format/mask", "texture function",
                                         "texture format", "texture drawn by the GPU", "target", "other" };
static unsigned long long n_native, n_old[W_N];
static int why;

int gs_native_on(void)
{
    return gs_nat;
}

/* ---- textures ------------------------------------------------------------------------------------------------ */

static u32 expand(u32 c, int c16, u32 ta0, u32 ta1, u32 aem)
{
    u32 r, g, b, a;
    if (!c16) return c;
    r = (c & 31) << 3; g = ((c >> 5) & 31) << 3; b = ((c >> 10) & 31) << 3;
    a = (c & 0x8000) ? ta1 : (aem && !(c & 0x7FFF)) ? 0 : ta0;
    return r | g << 8 | b << 16 | a << 24;
}

/* A quick hash of n bytes (a multiple of 64), eight 64-bit lanes at a time; k: where in the whole it is */
typedef struct hasher { u64 a[8], k; } hasher;
static void hash_start(hasher *h)
{
    static const u64 c[8] = { 0x9E3779B185EBCA87ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x85EBCA77C2B2AE63ull,
                              0x27D4EB2F165667C5ull, 0xFF51AFD7ED558CCDull, 0xC4CEB9FE1A85EC53ull, 0x2545F4914F6CDD1Dull };
    memcpy(h->a, c, sizeof c);
    h->k = 0x9FB21C651E98DF25ull;
}
static void hash_add(hasher *h, const void *p, size_t n)
{
    const u64 *w = (const u64 *)p;
    u64 k = h->k;
    for (n /= 64; n; n--, w += 8) {
        int i;
        for (i = 0; i < 8; i++) {
            u64 d = w[i], x = d ^ (k + (u64)i * 0xA0761D6478BD642Full);
            h->a[i] += (x & 0xFFFFFFFFu) * (x >> 32) + (d << 32 | d >> 32);
        }
        k += 0xE7037ED1A0B428DBull;
    }
    h->k = k;
}
static u64 hash_end(const hasher *h, u64 seed)
{
    u64 r = seed ^ h->k;
    int i;
    for (i = 0; i < 8; i++) { r = (r ^ h->a[i]) * 0x9E3779B97F4A7C15ull; r ^= r >> 32; }
    return r;
}

/* The texels lo..hi a coordinate range reaches, of a texture n across: what is wrapped or clamped, as the mode does */
static void reach(float a, float b, int n, u32 mode, int mn, int mx, u32 *lo, u32 *hi)
{
    int x0 = a < -1e6f ? -1000000 : (int)floorf(a) - 1, x1 = b > 1e6f ? 1000000 : (int)floorf(b) + 1;
    *lo = 0; *hi = (u32)n - 1;
    if (mode == 3 || (mode == 0 && (x0 < -1 || x1 > n))) return;
    if (mode == 2) { if (x0 < mn) x0 = mn; if (x1 < mn) x1 = mn; if (x0 > mx) x0 = mx; if (x1 > mx) x1 = mx; }
    if (x0 < 0) { if (mode == 0) return; x0 = 0; }
    if (x1 > n - 1) { if (mode == 0) return; x1 = n - 1; }
    if (x0 > x1) { if (x0 > n - 1) x0 = n - 1; x1 = x0; }
    *lo = (u32)x0; *hi = (u32)x1;
}

/* a block's content, hashed again only when it was written */
static u64 block_hash(u32 b)
{
    static u64 hv[16384];
    static u32 gen[16384];
    if (gen[b] != gs_block_gen[b] + 1) {
        hasher h;
        hash_start(&h); hash_add(&h, (const u8 *)gs_vram + b * 256u, 256);
        hv[b] = hash_end(&h, 0);
        gen[b] = gs_block_gen[b] + 1;
    }
    return hv[b];
}

static void palette(const fast_state *s, u32 n, int c16, u32 *pal)
{
    u32 i, base = n == 256 ? 0 : (c16 ? s->csa : s->csa & 15) * 16;
    for (i = 0; i < n; i++)
        if (c16) pal[i] = expand(gs.clut[(base + i) & 511], 1, s->ta0, s->ta1, s->aem);
        else { u32 e = (base + i) & 255; pal[i] = gs.clut[e] | (u32)gs.clut[e + 256] << 16; }
}

/* box: the texels the shape uses (u0 v0 u1 v1, inclusive). A texture's declared size often reaches past its picture,
 * into memory holding something else: only for these gs_vram must have what was drawn there last. */
static nr_texture *texture(const fast_state *s, u64 tex0, const u32 *box)
{
    /* what the last descriptors gave, good while none of its blocks is written (gs_block_gen) nor its palette changed */
    static struct memo { u64 tex0, pal; u32 gen, clut, own, ta; int nblk; u16 blk[MAXBLK]; nr_texture *t; nr_texkey k; } memo[256];
    static u32 *pix;
    struct memo *m;
    u32 pal[256], w = 1u << s->tw, h = 1u << s->th, x, y, n = 0, ta = s->ta0 | s->ta1 << 8 | s->aem << 16;
    int c16 = s->cpsm == PSMCT16 || s->cpsm == PSMCT16S, i, k16 = s->tpsm == PSMCT16 || s->tpsm == PSMCT16S;
    u64 ph = 0, ch;
    nr_texkey k;
    nr_texture *t;
    hasher hs;
    if (!s->tbw && !s->tbp) {           /* an effect drawn before it has a texture (TEX0 0): the PS2
                                                              * would read the screen's corner pixels; black */
        static const u32 black = 0x80000000u;
        k.hash = 1; k.w = k.h = 1;
        if (!(t = nr_tex_find(&k)) && !(t = nr_tex_make(&k, &black))) why = W_OTHER;
        return t;
    }
    if (s->tpsm == PSMT8) n = 256;
    else if (s->tpsm == PSMT4) n = 16;
    else if (s->tpsm != PSMCT32 && !k16) { why = W_TEXFMT; return NULL; }
    if (w > 1024 || h > 1024) { why = W_TEXFMT; return NULL; }
    tex0 &= ~(7ull << 61);                                   /* CLD: how the palette is loaded, not what it is */
    m = &memo[(tex0 * 0x9E3779B97F4A7C15ull) >> 56];
    if (m->tex0 != tex0 || !m->nblk) {                       /* a new one here: the blocks it is in */
        m->tex0 = tex0; m->t = NULL; m->own = m->clut = 0;
        m->nblk = gs_rect_blocklist(s->tpsm, s->tbp, s->tbw, 0, 0, w - 1, h - 1, 0, m->blk, MAXBLK);
        if (m->nblk <= 0) { m->nblk = 0; why = W_TEXFMT; return NULL; }
    }
    if (m->own != nat_own_gen) {
        static u16 used[MAXBLK];
        int nu = gs_rect_blocklist(s->tpsm, s->tbp, s->tbw, box[0], box[1], box[2], box[3], 0, used, MAXBLK), old;
        if (nu <= 0) { why = W_TEXMEM; return NULL; }
        /* Paletted: never drawn, so what was drawn about there since the upload is beside it (a sheet of pieces uploaded
         * one by one, a declared size larger than the picture): unless nothing of it was uploaded. */
        old = nat_owned(used, nu);
        if (n ? old == nu : old) {
            if (getenv("DOTR_NATIVE_TRACE")) hw_log(2, "native: texture %u/%u psm %02x %ux%u wrap %d %d texels %u %u - %u %u wants %d of %d drawn blocks (into %u/%u psm %02x)",
                                                    s->tbp, s->tbw, s->tpsm, w, h, s->wms, s->wmt, box[0], box[1], box[2], box[3], old, nu, s->fbp, s->fbw, s->fpsm);
            nat_cpu_read(used, nu);
        }
        else if (!old && !nat_owned(m->blk, m->nblk)) m->own = nat_own_gen;
    }
    if (n) {                                                 /* the palette, as the CLUT has it */
        if (m->clut == gs_clut_gen && m->ta == ta) ph = m->pal;
        else {
            palette(s, n, c16, pal);
            hash_start(&hs); hash_add(&hs, pal, n * 4); ph = hash_end(&hs, n);
        }
    }
    if (m->t && m->ta == ta && m->pal == ph) {
        if (m->gen != gs_write_gen) {
            for (i = 0; i < m->nblk && (s32)(gs_block_gen[m->blk[i]] - m->gen) <= 0; i++) ;
            if (i == m->nblk) m->gen = gs_write_gen;
        }
        if (m->gen == gs_write_gen && nr_tex_same(m->t, &m->k)) { m->clut = gs_clut_gen; return m->t; }
    }
    ch = 0;
    for (i = 0; i < m->nblk; i++) { ch = (ch ^ block_hash(m->blk[i])) * 0x9E3779B97F4A7C15ull; ch ^= ch >> 29; }
    k.hash = ch ^ ((ph ^ (tex0 & 0xFFFFC000ull) ^ ((u64)(k16 ? ta : 0) << 40)) * 0xC2B2AE3D27D4EB4Full);   /* (wherever it is: without its address) */
    k.w = (int)w; k.h = (int)h;
    if (!(t = nr_tex_find(&k))) {
        if (!pix && !(pix = (u32 *)malloc(1024 * 1024 * 4))) { why = W_OTHER; return NULL; }
        if (n && m->clut == gs_clut_gen && m->ta == ta)      /* (pal was not needed until now) */
            palette(s, n, c16, pal);
        {   /* block by block, in gs_rect_blocklist's order */
            u32 bw, bh, bx, by;
            const u32 *off = gs_block_layout(s->tpsm, &bw, &bh);
            const u16 *blk = m->blk;
            for (by = 0; by < h; by += bh)
                for (bx = 0; bx < w; bx += bw) {
                    const u8 *b = (const u8 *)gs_vram + *blk++ * 256u;
                    u32 mw = w - bx < bw ? w - bx : bw, mh = h - by < bh ? h - by : bh;
                    for (y = 0; y < mh; y++) {
                        const u32 *o = off + y * bw;
                        u32 *d = pix + (by + y) * w + bx;
                        if (s->tpsm == PSMT8) for (x = 0; x < mw; x++) d[x] = pal[b[o[x]]];
                        else if (s->tpsm == PSMT4) for (x = 0; x < mw; x++) d[x] = pal[(b[o[x] >> 1] >> ((o[x] & 1) * 4)) & 15];
                        else if (k16) for (x = 0; x < mw; x++) d[x] = expand(((const u16 *)b)[o[x]], 1, s->ta0, s->ta1, s->aem);
                        else for (x = 0; x < mw; x++) d[x] = ((const u32 *)b)[o[x]];
                    }
                }
        }
        if (!(t = nr_tex_make(&k, pix))) { why = W_OTHER; return NULL; }
    }
    m->gen = gs_write_gen; m->clut = gs_clut_gen; m->pal = ph; m->ta = ta; m->t = t; m->k = k;
    return t;
}

/* ---- the shape ----------------------------------------------------------------------------------------------- */

/* The GS state as an nr_state; 0 with why set when the native renderer has no such thing */
int gs_native_state_of(const fast_state *s, u64 tex0, float *uv, u32 *box, nr_state *o, int model)
{
    int from_target = 0;
    memset(o, 0, sizeof *o);
    if (s->fge) {
        o->fog = 1; o->fog_rgb[0] = (float)s->fogr; o->fog_rgb[1] = (float)s->fogg; o->fog_rgb[2] = (float)s->fogb;
    }
    if (s->date || s->scanmsk >= 2 || (s->abe && s->pabe)) { why = W_TEST; return 0; }
    if (s->ate && s->atst != 1) {
        if (s->atst != 6 || s->afail) { why = W_TEST; return 0; }
        o->alpha_test = 1; o->alpha_ref = s->aref;
    }
    if (s->fpsm != PSMCT32 && s->fpsm != PSMCT16 && s->fpsm != PSMCT16S) { why = W_FRAME; return 0; }
    {   /* a frame mask: the colours, the alpha, or both */
        u32 all = s->fpsm == PSMCT32 ? 0xFFFFFFu : 0xF8F8F8u, al = s->fpsm == PSMCT32 ? 0xFF000000u : 0x80000000u;
        u32 c = s->fbmsk & all, a = s->fbmsk & al;
        if ((c && c != all) || (a && a != al)) { why = W_FRAME; return 0; }
        o->keep_rgb = c != 0; o->keep_alpha = a != 0;
    }
    o->set_alpha = s->fba != 0;
    if (s->abe) {
        int m = s->a | s->b << 2 | s->c << 4 | s->d << 6;
        if (!s->colclamp) { why = W_BLEND; return 0; }
        if (m == (0 | 1 << 2 | 0 << 4 | 1 << 6)) o->blend = NR_BLEND_ALPHA;        /* (Cs - Cd) * As + Cd */
        else if (m == (0 | 2 << 2 | 0 << 4 | 1 << 6)) o->blend = NR_BLEND_ADD;     /* Cs * As + Cd */
        else if (m == (0 | 2 << 2 | 0 << 4 | 2 << 6)) o->blend = NR_BLEND_SCALE;   /* Cs * As */
        else if (m == (2 | 0 << 2 | 0 << 4 | 1 << 6)) o->blend = NR_BLEND_SUB;     /* Cd - Cs * As */
        else if (m == (0 | 1 << 2 | 0 << 4 | 2 << 6)) o->blend = NR_BLEND_DIFF;    /* (Cs - Cd) * As */
        else if (s->a == s->b && s->d == 0) o->blend = NR_BLEND_NONE;             /* nothing of it: Cs */
        else { why = W_BLEND; return 0; }
    }
    if (s->zte) {
        if (s->ztst == 0) { why = W_TEST; return 0; }
        o->depth_write = !s->zmsk;
        o->depth = s->ztst >= 2 ? (s->ztst == 2 ? NR_DEPTH_GEQUAL : NR_DEPTH_GREATER) : o->depth_write ? NR_DEPTH_ALWAYS : NR_DEPTH_OFF;
    }
    if (s->tme) {
        fast_state big;
        int none = !s->tbw && !s->tbp;       /* no texture assigned: texture() */
        if (s->tfx > 1 || (s->mxl && s->mmin >= 2)) { why = W_TFX; return 0; }
        if (!model && !none && ((s->wms == 2 && s->maxu >= 1 << s->tw) || (s->wmt == 2 && s->maxv >= 1 << s->th)) && s->maxu < 1024 && s->maxv < 1024) {
            big = *s;                        /* clamped to a region reaching past the texture's size: one as large as that */
            if (s->wms == 2) while (s->maxu >= 1 << big.tw) big.tw++;
            if (s->wmt == 2) while (s->maxv >= 1 << big.th) big.th++;
            tex0 = (tex0 & ~(0xFFull << 26)) | (u64)big.tw << 26 | (u64)big.th << 30;
            s = &big;
        }
        o->tex_func = s->tfx ? NR_TEX_DECAL : NR_TEX_MODULATE;
        o->tex_alpha = (int)s->tcc;
        o->linear = s->mmag;
        o->wrap_u = s->wms; o->wrap_v = s->wmt;
        if (s->wms >= 2) { o->min_u = s->minu; o->max_u = s->maxu; }
        if (s->wmt >= 2) { o->min_v = s->minv; o->max_v = s->maxv; }
        o->tex_w = 1 << s->tw; o->tex_h = 1 << s->th;
        reach(uv[0], uv[2], o->tex_w, s->wms, s->minu, s->maxu, &box[0], &box[2]);
        reach(uv[1], uv[3], o->tex_h, s->wmt, s->minv, s->maxv, &box[1], &box[3]);
        from_target = nat_source(s, box, o);
        if (!from_target) {
            if (s->tpsm == PSMT8 || s->tpsm == PSMT4) {   /* a piece of a sheet: not the texel around it bilinear touches */
                for (int i = 0; i < 2; i++) if (uv[i + 2] - uv[i] > 4) { uv[i] += 1.5f; uv[i + 2] -= 1.5f; }
                reach(uv[0], uv[2], o->tex_w, s->wms, s->minu, s->maxu, &box[0], &box[2]);
                reach(uv[1], uv[3], o->tex_h, s->wmt, s->minv, s->maxv, &box[1], &box[3]);
            }
            if (!(o->tex = texture(s, tex0, box))) return 0;
        }
        if (!from_target && !none && ((s->wms == 2 && s->maxu >= 1 << s->tw) || (s->wmt == 2 && s->maxv >= 1 << s->th) ||
            (s->wms == 3 && (s->minu | s->maxu) >= 1 << s->tw) || (s->wmt == 3 && (s->minv | s->maxv) >= 1 << s->th))) {
            why = W_TFX; return 0;                                                  /* reaches past the texture */
        }
    }
    o->x0 = s->scx0; o->y0 = s->scy0; o->x1 = s->scx1 + 1; o->y1 = s->scy1 + 1;
    o->five_bit = s->fpsm != PSMCT32;
    if (o->five_bit && s->dthe) { o->dither[0] = s->dimx_lo; o->dither[1] = s->dimx_hi; }
    return 1;
}

static int is_vertex_reg(u32 r) { return (r >= 1 && r <= 5) || r == 0xC || r == 0xD; }

static nr_vertex mix(const nr_vertex *a, const nr_vertex *b, float t)
{
    nr_vertex o;
    const float *p = &a->x, *q = &b->x;
    float *r = &o.x;
    int i;
    for (i = 0; i < (int)(sizeof o / sizeof(float)); i++) r[i] = p[i] + (q[i] - p[i]) * t;
    return o;
}

/* a point: the pixel its place rounds to */
static int point(nr_vertex *t, const nr_vertex *v)
{
    nr_vertex c = *v;
    int k;
    c.x = floorf(v->x + 0.5f); c.y = floorf(v->y + 0.5f);
    for (k = 0; k < 6; k++) t[k] = c;
    t[0].x -= 0.5f; t[0].y -= 0.5f; t[1].x += 0.5f; t[1].y -= 0.5f; t[2].x -= 0.5f; t[2].y += 0.5f;
    t[3] = t[1]; t[4].x += 0.5f; t[4].y += 0.5f; t[5] = t[2];
    return 6;
}

/* A line: one pixel across its minor axis at each step of its major one, the first end's included and the second's not
 * (the GS's walk), so a band half a pixel to either side. Antialiased: the two pixels about it, alpha 128 on the line
 * down to 0 one pixel away, so two such bands. */
static int line(nr_vertex *t, const nr_vertex *a, const nr_vertex *b, int smooth, int aa)
{
    float dx = b->x - a->x, dy = b->y - a->y, len = fabsf(dx) > fabsf(dy) ? fabsf(dx) : fabsf(dy), s = aa ? 1.0f : 0.5f;
    int xmajor = fabsf(dx) >= fabsf(dy), k, j, m = 0;
    nr_vertex e[2], p[3][2];
    if (len < 1.0f / 32.0f) return point(t, a);
    e[0] = mix(a, b, -0.5f / len); e[1] = mix(a, b, 1.0f - 0.5f / len);
    for (k = 0; k < 2; k++) {
        if (!smooth) { e[k].r = b->r; e[k].g = b->g; e[k].b = b->b; e[k].a = b->a; }
        for (j = 0; j < 3; j++) {
            p[j][k] = e[k];
            if (xmajor) p[j][k].y += s * (float)(j - 1); else p[j][k].x += s * (float)(j - 1);
            if (aa) p[j][k].a = j == 1 ? 128.0f : 0.0f;
        }
    }
    for (j = 0; j < 2; j += aa ? 1 : 2) {
        const nr_vertex *u = p[j], *w = p[aa ? j + 1 : 2];
        t[m++] = u[0]; t[m++] = u[1]; t[m++] = w[0]; t[m++] = u[1]; t[m++] = w[1]; t[m++] = w[0];
    }
    return m;
}

/* DOTR_NATIVE_DUMP=<from>-<to>: every shape drawn in those fields, one line each */
static int dumping(void)
{
    static int on = -1, from, to;
    if (on < 0) { const char *e = getenv("DOTR_NATIVE_DUMP"); on = e && sscanf(e, "%d-%d", &from, &to) == 2; }
    return on && (int)hw_vblank_count() >= from && (int)hw_vblank_count() <= to;
}

/* the pixels a sprite's side covers, from the corners' places: those sampled from the lower on, up to before the upper */
static void span(float a, float b, int *lo, int *hi)
{
    float l = a < b ? a : b, h = a < b ? b : a;
    *lo = (int)ceilf(l); *hi = (int)ceilf(h);
}

static nr_vertex v[MAXREG];        /* the shape: its vertices, which of them complete a primitive, their depth values */
static u8 kick[MAXREG];
static u32 zi[MAXREG];

/* n vertices of primitives of that type in state s: 1 drawn, 0 (why set) not handled */
static int emit(const fast_state *s, u32 type, int n)
{
    static nr_vertex out[12 * MAXREG];
    const gs_ctx *c = &gs.ctx[(gs.prim >> 9) & 1];
    u32 box[4], zmax;
    float zscale, uv[4] = { 1e9f, 1e9f, -1e9f, -1e9f };
    nr_state st;
    nr_target tg;
    nat_dest dst;
    int i, m = 0, k, aa = (int)(gs.prim >> 7) & 1 && s->abe, plain, zplain, boxed = 0;
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
    for (i = 0; i < n; i++) {
        float q = v[i].q == 0 ? 1 : v[i].q, u = v[i].u / q, t = v[i].v / q;
        if (u < uv[0]) uv[0] = u;
        if (t < uv[1]) uv[1] = t;
        if (u > uv[2]) uv[2] = u;
        if (t > uv[3]) uv[3] = t;
    }
    if (!nat_begin(s, s->zte && (s->ztst >= 2 || !s->zmsk), &dst, &tg, &zscale, &zmax)) { why = W_TARGET; return 0; }
    if (!gs_native_state_of(s, c->tex0, uv, box, &st, 0)) return 0;
    if (dumping())
        hw_log(2, "dump: type %u n %d frame %u/%u psm %02x z %u blend %d depth %d/%d atest %d tex %u/%u psm %02x %dx%d %s fn %d wrap %d %d uv %.1f %.1f - %.1f %.1f at %.1f %.1f - %.1f %.1f rgba %.0f %.0f %.0f %.0f",
               type, n, s->fbp, s->fbw, s->fpsm, s->zbp, st.blend, st.depth, st.depth_write, st.alpha_test, s->tbp, s->tbw, s->tpsm, 1 << s->tw, 1 << s->th,
               !s->tme ? "none" : st.image ? "image" : "memory", st.tex_func, st.wrap_u, st.wrap_v, uv[0], uv[1], uv[2], uv[3], v[0].x, v[0].y, v[n - 1].x, v[n - 1].y,
               v[n - 1].r, v[n - 1].g, v[n - 1].b, v[n - 1].a);
    if (st.x1 > tg.w) st.x1 = tg.w;
    if (st.y1 > tg.h) st.y1 = tg.h;
    if (st.x0 >= st.x1 || st.y0 >= st.y1) return 1;
    /* sprites that replace what is under them (the game's clears): what was there is not needed */
    plain = type == 6 && st.blend == NR_BLEND_NONE && !st.alpha_test && !st.keep_rgb && !st.keep_alpha && st.depth <= NR_DEPTH_ALWAYS;
    zplain = type == 6 && st.depth == NR_DEPTH_ALWAYS && st.depth_write && !st.alpha_test;
    for (i = 0; i < n; i++) v[i].z = (float)(zi[i] > zmax ? zmax : zi[i]) * zscale;
    for (i = type == 0 ? 0 : type == 6 || type < 3 ? 1 : 2; i < n; i += type == 6 || type == 1 ? 2 : type == 3 ? 3 : 1) {
        nr_vertex t[12];
        if (!kick[i]) continue;
        if (type == 0) k = point(t, &v[i]);
        else if (type < 3) k = line(t, &v[i - 1], &v[i], s->iip, aa);
        else if (type == 6) {                 /* a sprite: the second corner's colour and depth; q of each corner its own */
            nr_vertex p = v[i - 1], e = v[i];
            p.r = e.r; p.g = e.g; p.b = e.b; p.a = e.a; p.z = e.z; p.fog = e.fog;
            p.u /= p.q == 0 ? 1 : p.q; p.v /= p.q == 0 ? 1 : p.q; e.u /= e.q == 0 ? 1 : e.q; e.v /= e.q == 0 ? 1 : e.q;
            p.q = e.q = 1;
            t[0] = p; t[1] = e; t[1].y = p.y; t[1].v = p.v; t[2] = p; t[2].y = e.y; t[2].v = e.v;
            t[3] = t[1]; t[4] = e; t[5] = t[2];
            k = 6;
            if (plain || zplain) {
                int x0, y0, x1, y1;
                span(p.x, e.x, &x0, &x1); span(p.y, e.y, &y0, &y1);
                if (x0 < st.x0) x0 = st.x0;
                if (y0 < st.y0) y0 = st.y0;
                if (x1 > st.x1) x1 = st.x1;
                if (y1 > st.y1) y1 = st.y1;
                if (x0 < x1 && y0 < y1) nat_draws(&dst, &st, x0, y0, x1, y1, plain, zplain);
                boxed = 1;
            }
        } else {
            t[0] = type == 5 ? v[0] : v[i - 2]; t[1] = v[i - 1]; t[2] = v[i];
            if (!s->iip) for (k = 0; k < 2; k++) { t[k].r = t[2].r; t[k].g = t[2].g; t[k].b = t[2].b; t[k].a = t[2].a; }
            k = 3;
        }
        memcpy(out + m, t, sizeof *t * (size_t)k);
        m += k;
        while (k--) {
            if (t[k].x < bx0) bx0 = t[k].x;
            if (t[k].x > bx1) bx1 = t[k].x;
            if (t[k].y < by0) by0 = t[k].y;
            if (t[k].y > by1) by1 = t[k].y;
        }
    }
    if (!m) return 1;
    if (!boxed) {
        int x0 = bx0 < -1e6f ? 0 : (int)bx0 - 1, y0 = by0 < -1e6f ? 0 : (int)by0 - 1;
        int x1 = bx1 > 1e6f ? tg.w : (int)bx1 + 2, y1 = by1 > 1e6f ? tg.h : (int)by1 + 2;
        if (x0 < st.x0) x0 = st.x0;
        if (y0 < st.y0) y0 = st.y0;
        if (x1 > st.x1) x1 = st.x1;
        if (y1 > st.y1) y1 = st.y1;
        if (x0 >= x1 || y0 >= y1) return 1;
        nat_draws(&dst, &st, x0, y0, x1, y1, 0, 0);
    }
    nr_triangles(&tg, &st, out, m);
    return 1;
}

/* The vertices q[first..last) with the state as written: 1 drawn, 0 (why set) not handled */
static int shape(int first, int last)
{
    const fast_state *s = gs_native_state();
    const gs_ctx *c = &gs.ctx[(gs.prim >> 9) & 1];
    s32 ox = (s32)(c->xyoffset & 0xFFFF), oy = (s32)((c->xyoffset >> 32) & 0xFFFF);
    u32 type = (u32)(gs.prim & 7), rgba = (u32)gs.rgbaq;
    float tw, th, qf = 1, sf = 0, tf = 0, uf = 0, vf = 0;
    int i, n = 0;
    why = W_OTHER;
    if (!s) return 0;
    if (type > 6) { why = W_PRIM; return 0; }
    tw = (float)(1 << s->tw); th = (float)(1 << s->th);
    for (i = first; i < last; i++) {
        u64 d = q[i].v;
        u32 a = (u32)d, b = (u32)(d >> 32);
        switch (q[i].reg) {
        case 1: rgba = a; memcpy(&qf, &b, 4); break;
        case 2: memcpy(&sf, &a, 4); memcpy(&tf, &b, 4); break;
        case 3: uf = (float)(a & 0x3FFF) / 16.0f; vf = (float)((a >> 16) & 0x3FFF) / 16.0f; break;
        default: {
            nr_vertex *w = &v[n];
            u32 z = (q[i].reg == 4 || q[i].reg == 0xC) ? b & 0xFFFFFF : b;
            w->x = (float)((s32)(a & 0xFFFF) - ox) / 16.0f; w->y = (float)((s32)(a >> 16) - oy) / 16.0f;
            zi[n] = z;
            w->fog = (float)(q[i].reg == 4 || q[i].reg == 0xC ? b >> 24 : (u32)(gs.fog >> 56));
            w->r = (float)(rgba & 0xFF); w->g = (float)((rgba >> 8) & 0xFF); w->b = (float)((rgba >> 16) & 0xFF);
            w->a = (float)(rgba >> 24);
            if (s->fst) { w->u = uf; w->v = vf; w->q = 1; } else { w->u = sf * tw; w->v = tf * th; w->q = qf; }
            kick[n++] = q[i].reg < 0xC;
        }
        }
    }
    return emit(s, type, n);
}

static void note_old(void);
static unsigned long long n_single;

/* One primitive as gs_draw_prim has it (nothing marked it): 1 drawn, 0 the CPU renderer is to */
int gs_native_prim(const gs_vertex *g)
{
    const fast_state *s = gs_native_state();
    u32 type = (u32)(gs.prim & 7);
    int i, n = type == 0 ? 1 : type < 3 || type == 6 ? 2 : 3;
    why = W_OTHER;
    if (type > 6) return 1;
    if (s) {
        for (i = 0; i < n; i++) {
            nr_vertex *w = &v[i];
            w->x = (float)g[i].x / 16.0f; w->y = (float)g[i].y / 16.0f;
            w->r = g[i].r; w->g = g[i].g; w->b = g[i].b; w->a = g[i].a;
            if (s->fst) { w->u = (float)g[i].u / 16.0f; w->v = (float)g[i].v / 16.0f; w->q = 1; }
            else { w->u = g[i].s * (float)(1 << s->tw); w->v = g[i].t * (float)(1 << s->th); w->q = g[i].q; }
            w->fog = g[i].f;
            zi[i] = g[i].z; kick[i] = 1;
        }
        if (emit(s, type < 3 || type == 6 ? type == 2 ? 1 : type : 3, n)) { n_single++; return 1; }
    }
    n_old[why]++;
    if (getenv("DOTR_NATIVE_STATS")) note_old();
    return 0;
}

/* DOTR_NATIVE_STATS: each kind of state not handled, once */
static void note_old(void)
{
    static u64 seen[256];
    static int n;
    const gs_ctx *c = &gs.ctx[(gs.prim >> 9) & 1];
    u64 k = (c->test * 0x9E3779B97F4A7C15ull) ^ (c->alpha * 0xC2B2AE3D27D4EB4Full) ^ ((gs.prim & 0x7FF) << 32) ^ (c->tex0 & 0x7FF00003FFFull) ^ (u64)why << 60;
    int i;
    for (i = 0; i < n; i++) if (seen[i] == k) return;
    if (n == 256) return;
    seen[n++] = k;
    hw_log(2, "native: not handled (%s): prim %03llx test %05llx alpha %010llx tex0 %016llx frame %016llx zbuf %09llx clamp %011llx tex1 %llx", w_name[why],
           (unsigned long long)gs.prim & 0x7FF, (unsigned long long)c->test, (unsigned long long)c->alpha,
           (unsigned long long)c->tex0, (unsigned long long)c->frame, (unsigned long long)c->zbuf, (unsigned long long)c->clamp,
           (unsigned long long)c->tex1);
}

static void run(void)
{
    int first = 0, last, i, done;
    while (first < nq && !is_vertex_reg(q[first].reg)) { gs_write_reg(q[first].reg, q[first].v); first++; }
    for (last = first; last < nq && is_vertex_reg(q[last].reg); last++) ;
    done = first < last && shape(first, last);
    if (done) n_native++;
    else for (i = first; i < last; i++) gs_write_reg(q[i].reg, q[i].v);      /* (a primitive at a time: gs_native_prim) */
    for (i = last; i < nq; i++) gs_write_reg(q[i].reg, q[i].v);
}

static unsigned long long n_model, n_model_not;
void gs_native_count(int old, const char *w)
{
    if (!old) { n_model++; return; }
    n_model_not++;
    if (w) hw_log(2, "native: a model not drawn: %s", w);
    else if (getenv("DOTR_NATIVE_STATS")) note_old();
}

/* gs_write_reg: a marker, or a register after one; 1 when taken */
int gs_native_reg(u32 reg, u64 v)
{
    if (!gs_native_collecting) {
        if ((u32)v == NR_MODEL_MARK) { gs_native_model((u32)(v >> 32)); return 1; }
        if (((u32)v & 0xFFFF0000u) != NR_MARK || !gs_native_on() || !nr_on()) return 1;   /* not for this renderer */
        want = (int)(v & 0xFFFF);
        if (want <= 0 || want > MAXREG) return 1;
        nq = 0;
        gs_native_collecting = 1;
        return 1;
    }
    q[nq].reg = reg; q[nq].v = v;
    if (++nq == want) { gs_native_collecting = 0; run(); }
    return 1;
}

/* DOTR_NATIVE_STATS=<fields>: what went where since the last line */
void gs_native_field(void)
{
    static int every = -1, n;
    char b[400];
    int i, o = 0;
    if (every < 0) every = getenv("DOTR_NATIVE_STATS") ? atoi(getenv("DOTR_NATIVE_STATS")) : 0;
    if (every <= 0 || ++n % every || !gs_native_on()) return;
    b[0] = 0;
    for (i = 0; i < W_N; i++) if (n_old[i]) o += snprintf(b + o, sizeof b - (size_t)o, ", %llu %s", n_old[i], w_name[i]);
    hw_log(2, "native: %llu shapes and %llu single primitives in %llu draws (%llu triangles), textures %llu made / %llu found, %llu MB; to the CPU renderer: %s",
           n_native, n_single, nr_stats.draws, nr_stats.tris, nr_stats.tex_made, nr_stats.tex_found, nr_stats.tex_bytes >> 20, o ? b + 2 : "none");
    hw_log(2, "native: memory: %u targets made, %u loads (%u blocks), %u read back (%u blocks; %u for another view, %u uploads beside), %u copies, %u CPU primitives",
           nat_n.targets, nat_n.loads, nat_n.load_blocks, nat_n.stores, nat_n.store_blocks, nat_n.crossed, nat_n.part_uploads, nat_n.copies, nat_n.cpu_prims);
    if (n_model | n_model_not)
        hw_log(2, "native: %llu models (%llu triangles; %u with height fog, %u with a point light), %llu not drawn", n_model,
               nr_stats.model_tris, gs_native_methods[0], gs_native_methods[1], n_model_not);
    memset(gs_native_methods, 0, sizeof gs_native_methods);
    memset(&nat_n, 0, sizeof nat_n);
    n_model = n_model_not = 0;
    n_native = n_single = 0; memset(n_old, 0, sizeof n_old);
    { unsigned long long kept = nr_stats.tex_bytes; memset(&nr_stats, 0, sizeof nr_stats); nr_stats.tex_bytes = kept; }
}
