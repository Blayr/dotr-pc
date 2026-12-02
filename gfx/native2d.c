/* native2d.c - the game's 2D shapes to the native renderer (render/nr.h), while the 3D is still the emulated GS.
 *
 * With DOTR_NATIVE=1 the game's two 2D primitive writers (ExSortPrim_Pipe, ExSortNode_Pipe: gen/rules.json mod_hooks
 * "native") put a marker in front of the registers they send: A+D register 0x7F, its value NR_MARK | how many
 * registers follow. The marker travels through the game's draw lists and the queues like everything else, so the
 * order against the 3D stays the game's. Here (on the thread that processes the GS) the registers after a marker are
 * taken together: the shape they describe is drawn by nr_triangles, or, when this does not handle it, they are written
 * as if there had been no marker. The state registers are written either way, so what follows finds them. Renderers
 * and captures without this ignore register 0x7F.
 *
 * Textures: decoded here from GS memory's CPU copy in plain C and kept by content (nr_tex_*). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_internal.h"
#include "gs_fast.h"
#include "gpu/fast.h"
#include "gpu/gs_gpu.h"
#include "native.h"

#define MAXREG 1024
#define MAXBLK (4096 + 8)          /* a 1024x1024 texture of 8 bits a texel */

static struct { u32 reg; u64 v; } q[MAXREG];
static int nq, want;
int gs_native_collecting;          /* registers are being collected: gs_write_reg hands them to gs_native_reg */

enum { W_PRIM, W_FOG, W_TEST, W_BLEND, W_FRAME, W_TFX, W_TEXFMT, W_TEXMEM, W_TARGET, W_OTHER, W_N };
static const char *const w_name[W_N] = { "primitive type", "fog", "tests", "blend", "frame format/mask", "texture function",
                                         "texture format", "texture drawn by the GPU", "target", "other" };
static unsigned long long n_native, n_old[W_N];
static int why;
static unsigned n_back;            /* texture memory read back from the GPU */
static u32 gs_gpu_fields;

int gs_native_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("DOTR_NATIVE") && getenv("DOTR_NATIVE")[0] == '1';
    return on;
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

static u64 hash64(u64 h, const void *p, size_t n)   /* n a multiple of 8 */
{
    const u64 *w = (const u64 *)p;
    for (n /= 8; n; n--, w++) { h = (h ^ *w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    return h;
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

/* box: the texels the shape uses (u0 v0 u1 v1, inclusive). A texture's declared size often reaches past its picture,
 * into memory holding something else: only these must be what the GPU has. must: no old path to go back to. */
static nr_texture *texture(const fast_state *s, u64 tex0, const u32 *box, int must)
{
    /* what the last descriptors gave, good while none of its blocks is written (gs_block_gen) */
    static struct memo { u64 tex0; u32 gen, ta, back_f; int back_n, nblk, npal; u16 blk[MAXBLK]; nr_texture *t; nr_texkey k; } memo[128];
    static u32 *pix;
    struct memo *m;
    u32 pal[256], w = 1u << s->tw, h = 1u << s->th, x, y, n = 0;
    u32 cbp = (u32)(tex0 >> 37) & 0x3FFF, csm = (u32)(tex0 >> 55) & 1, ta = s->ta0 | s->ta1 << 8 | s->aem << 16;
    int c16 = s->cpsm == PSMCT16 || s->cpsm == PSMCT16S, i, j, k16 = s->tpsm == PSMCT16 || s->tpsm == PSMCT16S;
    nr_texkey k;
    nr_texture *t;
    if (s->tpsm == PSMT8) n = 256;
    else if (s->tpsm == PSMT4) n = 16;
    else if (s->tpsm != PSMCT32 && !k16) { why = W_TEXFMT; return NULL; }
    if ((n && csm) || w > 1024 || h > 1024) { why = W_TEXFMT; return NULL; }
    tex0 &= ~(7ull << 61);                                   /* CLD: how the palette is loaded, not what it is */
    m = &memo[(tex0 * 0x9E3779B97F4A7C15ull) >> 57];
    if (m->tex0 != tex0 || !m->nblk) {                       /* a new one here: the blocks it and its palette are in */
        m->tex0 = tex0; m->t = NULL; m->back_n = 0;
        m->nblk = gs_rect_blocklist(s->tpsm, s->tbp, s->tbw, 0, 0, w - 1, h - 1, 0, m->blk, MAXBLK - 8);
        if (m->nblk <= 0) { m->nblk = 0; why = W_TEXFMT; return NULL; }
        m->npal = n ? gs_rect_blocklist(c16 ? s->cpsm : PSMCT32, cbp, 1, 0, 0, n == 256 ? 15 : 7, n == 256 ? 15 : 1, 0, m->blk + m->nblk, 8) : 0;
        m->nblk += m->npal;
    }
    {
        static u16 used[MAXBLK];
        int nu = gs_rect_blocklist(s->tpsm, s->tbp, s->tbw, box[0], box[1], box[2], box[3], 0, used, MAXBLK), old, npal;
        u16 *pb;
        if (nu <= 0) { why = W_TEXMEM; return NULL; }
        /* Paletted: never drawn by the GPU, so what it drew about there since the upload is beside it (a sheet of
         * pieces uploaded one by one, a declared size larger than the picture): unless nothing of it was uploaded. */
        old = gs_gpu_cpu_behind(used, nu, 15, n != 0);
        if (n ? old == nu : old) {
            u32 lo = 16383, hi = 0;
            if (gs_gpu_fields - m->back_f > 60) m->back_n = 0;
            if (m->back_n >= 4 && !must) { why = W_TEXMEM; return NULL; }
            if (m->back_n < 4) {   /* read back, which waits for the GPU; not for ever (what is drawn anew all the time) */
                m->back_n++; m->back_f = gs_gpu_fields;
                for (i = 0; i < nu; i++) { if (used[i] < lo) lo = used[i]; if (used[i] > hi) hi = used[i]; }
                gs_gpu_sync_cpu(lo, hi);
                n_back++;
            }
        }
        if (n) {                                             /* the palette: all of it */
            pb = m->blk + (m->nblk - m->npal); npal = m->npal;
            if (gs_gpu_cpu_behind(pb, npal, n == 16 ? 1 : 15, 0)) {
                for (i = 0; i < npal; i++) gs_gpu_sync_cpu(pb[i], pb[i]);
                n_back++;
            }
        }
    }
    if (m->t && m->ta == ta) {
        if (m->gen != gs_write_gen) {
            for (i = 0; i < m->nblk && (s32)(gs_block_gen[m->blk[i]] - m->gen) <= 0; i++) ;
            if (i == m->nblk) m->gen = gs_write_gen;
        }
        if (m->gen == gs_write_gen && nr_tex_find(&m->k) == m->t) return m->t;
    }
    for (i = 0; i < (int)n; i++) {
        j = n == 256 ? (i & 0xE7) | ((i & 8) << 1) | ((i & 16) >> 1) : i;
        x = n == 256 ? (u32)j & 15 : (u32)i & 7; y = n == 256 ? (u32)j >> 4 : (u32)i >> 3;
        pal[i] = expand(gs_read_pixel(c16 ? s->cpsm : PSMCT32, cbp, 1, x, y), c16, s->ta0, s->ta1, s->aem);
    }
    k.hash = 0xCBF29CE484222325ull ^ (tex0 & 0x3FFFFFFFFull) ^ ((u64)ta << 40);
    j = m->nblk - m->npal;
    for (i = 0; i < j; i++) k.hash = hash64(k.hash, (const u8 *)gs_vram + m->blk[i] * 256u, 256);
    if (n) k.hash = hash64(k.hash, pal, n * 4);
    k.w = (int)w; k.h = (int)h;
    if (!(t = nr_tex_find(&k))) {
        if (!pix && !(pix = (u32 *)malloc(1024 * 1024 * 4))) { why = W_OTHER; return NULL; }
        for (y = 0; y < h; y++)
            for (x = 0; x < w; x++) {
                u32 c = gs_read_pixel(s->tpsm, s->tbp, s->tbw, x, y);
                pix[y * w + x] = n ? pal[c] : expand(c, k16, s->ta0, s->ta1, s->aem);
            }
        if (!(t = nr_tex_make(&k, pix))) { why = W_OTHER; return NULL; }
    }
    m->gen = gs_write_gen; m->ta = ta; m->t = t; m->k = k;
    return t;
}

/* ---- the shape ----------------------------------------------------------------------------------------------- */

/* The GS state as an nr_state; 0 with why set when the native renderer has no such thing */
int gs_native_state_of(const fast_state *s, u64 tex0, float *uv, u32 *box, nr_state *o, int *from_target, int model)
{
    *from_target = 0;
    memset(o, 0, sizeof *o);
    if (s->fge) {
        if (!model) { why = W_FOG; return 0; }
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
        else { why = W_BLEND; return 0; }
    }
    if (s->zte) {
        if (s->ztst == 0) { why = W_TEST; return 0; }
        o->depth_write = !s->zmsk;
        o->depth = s->ztst >= 2 ? (s->ztst == 2 ? NR_DEPTH_GEQUAL : NR_DEPTH_GREATER) : o->depth_write ? NR_DEPTH_ALWAYS : NR_DEPTH_OFF;
    }
    if (s->tme) {
        if (s->tfx > 1 || s->mxl) { why = W_TFX; return 0; }
        o->tex_func = s->tfx ? NR_TEX_DECAL : NR_TEX_MODULATE;
        o->tex_alpha = (int)s->tcc;
        o->linear = s->mmag;
        o->wrap_u = s->wms; o->wrap_v = s->wmt;
        if (s->wms >= 2) { o->min_u = s->minu; o->max_u = s->maxu; }
        if (s->wmt >= 2) { o->min_v = s->minv; o->max_v = s->maxv; }
        o->tex_w = 1 << s->tw; o->tex_h = 1 << s->th;
        reach(uv[0], uv[2], o->tex_w, s->wms, s->minu, s->maxu, &box[0], &box[2]);
        reach(uv[1], uv[3], o->tex_h, s->wmt, s->minv, s->maxv, &box[1], &box[3]);
        *from_target = gs_fast_native_source(s, box, NULL);
        if (!*from_target) {
            if (s->tpsm == PSMT8 || s->tpsm == PSMT4) {   /* a piece of a sheet: not the texel around it bilinear touches */
                for (int i = 0; i < 2; i++) if (uv[i + 2] - uv[i] > 4) { uv[i] += 1.5f; uv[i + 2] -= 1.5f; }
                reach(uv[0], uv[2], o->tex_w, s->wms, s->minu, s->maxu, &box[0], &box[2]);
                reach(uv[1], uv[3], o->tex_h, s->wmt, s->minv, s->maxv, &box[1], &box[3]);
            }
            if (!(o->tex = texture(s, tex0, box, model))) return 0;
        }
        if (!*from_target && (s->wms == 2 && s->maxu >= 1 << s->tw) || (s->wmt == 2 && s->maxv >= 1 << s->th) ||
            (s->wms == 3 && (s->minu | s->maxu) >= 1 << s->tw) || (s->wmt == 3 && (s->minv | s->maxv) >= 1 << s->th)) {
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

/* The vertices q[first..last) with the state as written: 1 drawn, 0 (why set) not handled */
static int shape(int first, int last)
{
    static nr_vertex v[MAXREG], out[12 * MAXREG];
    static u8 kick[MAXREG];
    static u32 zi[MAXREG];
    u32 box[4];
    const fast_state *s = gs_native_state();
    u32 type = (u32)(gs.prim & 7);
    const gs_ctx *c = &gs.ctx[(gs.prim >> 9) & 1];
    s32 ox = (s32)(c->xyoffset & 0xFFFF), oy = (s32)((c->xyoffset >> 32) & 0xFFFF);
    float zscale, tw, th;
    u32 zmax, rgba = (u32)gs.rgbaq;
    nr_state st;
    nr_target tg;
    float qf = 1, sf = 0, tf = 0, uf = 0, vf = 0;
    int i, n = 0, m = 0, k, from_target, aa = (int)(gs.prim >> 7) & 1 && s && s->abe;
    float uv[4] = { 1e9f, 1e9f, -1e9f, -1e9f };
    float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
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
            w->r = (float)(rgba & 0xFF); w->g = (float)((rgba >> 8) & 0xFF); w->b = (float)((rgba >> 16) & 0xFF);
            w->a = (float)(rgba >> 24);
            if (s->fst) { w->u = uf; w->v = vf; w->q = 1; } else { w->u = sf * tw; w->v = tf * th; w->q = qf; }
            kick[n++] = q[i].reg < 0xC;
        }
        }
    }
    for (i = 0; i < n; i++) {
        float q = v[i].q == 0 ? 1 : v[i].q, u = v[i].u / q, t = v[i].v / q;
        if (u < uv[0]) uv[0] = u;
        if (t < uv[1]) uv[1] = t;
        if (u > uv[2]) uv[2] = u;
        if (t > uv[3]) uv[3] = t;
    }
    if (!gs_native_state_of(s, c->tex0, uv, box, &st, &from_target, 0)) return 0;
    if (!gs_fast_native_begin(s, st.depth != NR_DEPTH_OFF, &tg, &zscale, &zmax)) { why = W_TARGET; return 0; }
    if (from_target && !gs_fast_native_source(s, box, &st)) { why = W_TEXMEM; return 0; }   /* (setting the target up dropped it) */
    if (st.x1 > tg.w) st.x1 = tg.w;
    if (st.y1 > tg.h) st.y1 = tg.h;
    for (i = 0; i < n; i++) v[i].z = (float)(zi[i] > zmax ? zmax : zi[i]) * zscale;
    for (i = type == 0 ? 0 : type == 6 || type < 3 ? 1 : 2; i < n; i += type == 6 || type == 1 ? 2 : type == 3 ? 3 : 1) {
        nr_vertex t[12];
        if (!kick[i]) continue;
        if (type == 0) k = point(t, &v[i]);
        else if (type < 3) k = line(t, &v[i - 1], &v[i], s->iip, aa);
        else if (type == 6) {                 /* a sprite: the second corner's colour and depth; q of each corner its own */
            nr_vertex p = v[i - 1], e = v[i];
            p.r = e.r; p.g = e.g; p.b = e.b; p.a = e.a; p.z = e.z;
            p.u /= p.q == 0 ? 1 : p.q; p.v /= p.q == 0 ? 1 : p.q; e.u /= e.q == 0 ? 1 : e.q; e.v /= e.q == 0 ? 1 : e.q;
            p.q = e.q = 1;
            t[0] = p; t[1] = e; t[1].y = p.y; t[1].v = p.v; t[2] = p; t[2].y = e.y; t[2].v = e.v;
            t[3] = t[1]; t[4] = e; t[5] = t[2];
            k = 6;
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
    if (m && st.x0 < st.x1 && st.y0 < st.y1) {
        int x0 = (int)bx0 - 1, y0 = (int)by0 - 1, x1 = (int)bx1 + 2, y1 = (int)by1 + 2;
        nr_triangles(&tg, &st, out, m);
        gs_fast_native_mark(x0 > st.x0 ? x0 : st.x0, y0 > st.y0 ? y0 : st.y0, x1 < st.x1 ? x1 : st.x1,
                            y1 < st.y1 ? y1 : st.y1, st.depth_write);
    }
    return 1;
}

/* DOTR_NATIVE_STATS: each kind of state not handled, once */
static void note_old(void)
{
    static u64 seen[256];
    static int n;
    const gs_ctx *c = &gs.ctx[(gs.prim >> 9) & 1];
    u64 k = hash64(0, &c->test, 8) ^ hash64(1, &c->alpha, 8) ^ ((gs.prim & 0x7FF) << 32) ^ (c->tex0 & 0x7FF00003FFFull) ^ (u64)why << 60;
    int i;
    for (i = 0; i < n; i++) if (seen[i] == k) return;
    if (n == 256) return;
    seen[n++] = k;
    hw_log(2, "native: not handled (%s): prim %03llx test %05llx alpha %010llx tex0 %016llx frame %016llx zbuf %09llx", w_name[why],
           (unsigned long long)gs.prim & 0x7FF, (unsigned long long)c->test, (unsigned long long)c->alpha,
           (unsigned long long)c->tex0, (unsigned long long)c->frame, (unsigned long long)c->zbuf);
}

static void run(void)
{
    int first = 0, last, i, done;
    while (first < nq && !is_vertex_reg(q[first].reg)) { gs_write_reg(q[first].reg, q[first].v); first++; }
    for (last = first; last < nq && is_vertex_reg(q[last].reg); last++) ;
    done = first < last && shape(first, last);
    if (done) n_native++;
    else {
        if (first < last) { n_old[why]++; if (getenv("DOTR_NATIVE_STATS")) note_old(); }
        for (i = first; i < last; i++) gs_write_reg(q[i].reg, q[i].v);
    }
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
    gs_gpu_fields++;
    if (every < 0) every = getenv("DOTR_NATIVE_STATS") ? atoi(getenv("DOTR_NATIVE_STATS")) : 0;
    if (every <= 0 || ++n % every || !gs_native_on()) return;
    b[0] = 0;
    for (i = 0; i < W_N; i++) if (n_old[i]) o += snprintf(b + o, sizeof b - (size_t)o, ", %llu %s", n_old[i], w_name[i]);
    hw_log(2, "native: %llu shapes in %llu draws (%llu triangles), textures %llu made / %llu found, %u read back; to the old path: %s",
           n_native, nr_stats.draws, nr_stats.tris, nr_stats.tex_made, nr_stats.tex_found, n_back, o ? b + 2 : "none");
    if (n_model | n_model_not)
        hw_log(2, "native: %llu models (%llu triangles), %llu not drawn", n_model, nr_stats.model_tris, n_model_not);
    n_model = n_model_not = 0;
    n_native = 0; n_back = 0; memset(n_old, 0, sizeof n_old); memset(&nr_stats, 0, sizeof nr_stats);
}
