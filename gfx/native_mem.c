/* native_mem.c - the native renderer's targets, and where the newest of each piece of the PS2's graphics memory is.
 *
 * The game still says where it draws and what it samples by address in the GS's 4 MB. Here that memory is gs_vram, plain
 * CPU memory, where uploads go; and what is drawn goes into targets of the renderer's own (render/nr.h), one for each
 * buffer (address, width, format) the game draws into. For every block (256 bytes) one of them has the newest contents:
 * owner[] says which, and every change of hands gives the block a new version, so a target knows which of its pixels are
 * still what the memory holds. Pixels cross over only when somebody needs them on the other side:
 *   - a target drawn into or sampled where its pixels are out of date: loaded from gs_vram (not where the drawing covers
 *     them anyway: the game's clears);
 *   - gs_vram read (a texture, a palette, a copy, a capture) where a target is newest: read back, which waits for the GPU.
 * In the steady state of the game's screens neither happens (DOTR_NATIVE_STATS counts them). Two buffers over the same
 * memory, or textures uploaded where a picture was, just take the blocks from each other.
 *
 * What the native renderer has no word for is drawn by the exact CPU renderer into gs_vram (nat_cpu_draw). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gfx_internal.h"
#include "gs_fast.h"
#include "native.h"

#define NT 24
#define NBLK 16384
#define BITS(v, lo, n) ((u32)(((v) >> (lo)) & ((1ull << (n)) - 1)))

struct ntarget {
    int used, depth;
    u32 bp, bw, psm;
    int w, h;                    /* pixels */
    int bkw, bkh, mw, mh;        /* a block's pixels; blocks across and down */
    u16 *map;                    /* the block at each place */
    u32 ver[NBLK];               /* the version of each block its pixels are (0: none) */
    int ox0, oy0, ox1, oy1;      /* a rectangle (pixels, exclusive ends) all of whose blocks are its own */
    unsigned lru;
    void *obj, *copy;            /* the backend's; copy: what is sampled while drawing into it */
};

int gs_nat;
u32 nat_own_gen = 1;             /* changes with every change of hands */
u32 nat_draw_gen;                /* changes with every drawing (the window: is there something new) */
nat_counts nat_n;

static ntarget tg[NT];
static u8 owner[NBLK];           /* 0: gs_vram, else target + 1 */
static u32 ver[NBLK], gver = 1;
static unsigned clock_;
static unsigned read_ms = 0xFFFFFFFFu;
static u32 *buf;                 /* a target's pixels on their way */
static size_t buf_n;

static float zscale_of(u32 zpsm) { return zpsm == PSMZ32 ? 1.0f / 4294967296.0f : 1.0f / 16777216.0f; }
static u32 zmax_of(u32 zpsm) { return zpsm == PSMZ32 ? 0xFFFFFFFFu : zpsm == PSMZ24 ? 0xFFFFFFu : 0xFFFFu; }
static int is16(u32 p) { return p == PSMCT16 || p == PSMCT16S || p == PSMZ16 || p == PSMZ16S; }

static int trace(void)                       /* DOTR_NATIVE_TRACE=1: each crossing between two targets, or back to gs_vram */
{
    static int on = -1;
    if (on < 0) on = getenv("DOTR_NATIVE_TRACE") != NULL;
    return on;
}

static u32 *room(size_t n)
{
    if (n > buf_n) {
        u32 *p = (u32 *)realloc(buf, n * 4);
        if (!p) return NULL;
        buf = p; buf_n = n;
    }
    return buf;
}

/* ---- from a target to gs_vram ---------------------------------------------------------------------------------- */

/* the blocks of t among those with want[] set and its own: into gs_vram */
static void store(ntarget *t, const u8 *want)
{
    static u16 done[NBLK];
    int i, n = 0, x, y, five = is16(t->psm);
    u32 bw, bh, *px;
    const u32 *off = gs_block_layout(t->psm, &bw, &bh);
    const nr_backend *be = nr_be();
    float zs = zscale_of(t->psm);
    u32 zm = zmax_of(t->psm);
    if (!(px = room((size_t)t->w * t->h))) return;
    nr_flush();
    if (!be->target_read(t->obj, px, five, read_ms)) { hw_log(1, "native: a target could not be read back"); return; }
    for (i = 0; i < t->mw * t->mh; i++) {
        u32 b = t->map[i];
        const u32 *s = px + (size_t)(i / t->mw) * bh * t->w + (size_t)(i % t->mw) * bw;
        if (!want[b] || owner[b] != t - tg + 1) continue;
        for (y = 0; y < (int)bh; y++, s += t->w)
            for (x = 0; x < (int)bw; x++) {
                u32 o = off[y * bw + x], v = s[x];
                if (t->depth) {
                    float z;
                    memcpy(&z, &v, 4);
                    z = z / zs + 0.5f;
                    v = z >= (float)zm ? zm : (u32)z;
                }
                if (five) {
                    if (!t->depth) v = (v >> 3 & 31) | (v >> 11 & 31) << 5 | (v >> 19 & 31) << 10 | v >> 31 << 15;
                    ((u16 *)gs_vram)[b * 128 + o] = (u16)v;
                } else {
                    u32 *d = &gs_vram[b * 64 + o];
                    *d = t->psm == PSMCT24 || t->psm == PSMZ24 ? (*d & 0xFF000000u) | (v & 0xFFFFFF) : v;
                }
            }
        owner[b] = 0;                        /* (the target's pixels are still right: the version stays) */
        done[n++] = (u16)b;
    }
    t->ox1 = t->ox0 = 0;
    if (n) gs_mark_blocks(done, n);          /* (textures decoded from there are older) */
    nat_own_gen++;
    nat_n.stores++; nat_n.store_blocks += (unsigned)n;
    if (trace()) hw_log(2, "native: read back %s %u/%u psm %02x: %d blocks", t->depth ? "depth" : "colour", t->bp, t->bw, t->psm, n);
}

/* gs_vram is to be read there: what targets have newer is brought back */
void nat_cpu_read(const u16 *blk, int n)
{
    static u8 want[NBLK];
    int i, k, any = 0;
    if (!gs_nat) return;
    gs_sync_blocks(0, NBLK - 1);             /* (what the CPU renderer still draws) */
    for (i = 0; i < n; i++) if (owner[blk[i]]) any = 1;
    if (!any) return;
    for (i = 0; i < n; i++) want[blk[i]] = 1;
    for (i = 0; i < n; i++) if ((k = owner[blk[i]]) != 0) {
        store(&tg[k - 1], want);
        if (owner[blk[i]]) {                 /* (the GPU did not answer, or memory ran out: not again and again) */
            for (k = 0; k < n; k++) owner[blk[k]] = 0;
            break;
        }
    }
    for (i = 0; i < n; i++) want[blk[i]] = 0;
}

void nat_cpu_read_range(u32 lo, u32 hi)
{
    static u16 all[NBLK];
    int n = 0;
    u32 b;
    if (!gs_nat) return;
    for (b = lo; b <= hi && b < NBLK; b++) all[n++] = (u16)b;
    nat_cpu_read(all, n);
}

int nat_cpu_read_timeout(unsigned ms)
{
    int b;
    read_ms = ms;
    nat_cpu_read_range(0, NBLK - 1);
    read_ms = 0xFFFFFFFFu;
    for (b = 0; b < NBLK && !owner[b]; b++) ;
    return b == NBLK;
}

int nat_owned(const u16 *blk, int n)
{
    int i, k = 0;
    for (i = 0; i < n; i++) k += owner[blk[i]] != 0;
    return k;
}

/* gs_vram's blocks were written, or are about to be: they are the newest now */
void nat_cpu_wrote(const u16 *blk, int n)
{
    int i, k, changed = 0;
    for (i = 0; i < n; i++) {
        if ((k = owner[blk[i]]) != 0) { tg[k - 1].ox0 = tg[k - 1].ox1 = 0; owner[blk[i]] = 0; changed = 1; }
        ver[blk[i]] = ++gver;
    }
    if (changed) nat_own_gen++;
}

/* An upload into those blocks is about to be written to gs_vram. quarts: the quarters of blocks it fills; whole: what it
 * leaves of the blocks is nobody's (a palette or a piece of a paletted sheet: never beside part of a drawn picture). */
void nat_upload(const u16 *blk, int n, const u16 *quarts, int nq, int whole)
{
    static u8 cov[NBLK];
    static u16 part[NBLK];
    int i, np = 0;
    if (!whole && nat_owned(blk, n)) {
        for (i = 0; i < nq; i++) cov[quarts[i] >> 2] |= (u8)(1 << (quarts[i] & 3));
        for (i = 0; i < n; i++) if (owner[blk[i]] && cov[blk[i]] != 15) part[np++] = blk[i];
        for (i = 0; i < nq; i++) cov[quarts[i] >> 2] = 0;
        if (np) { nat_n.part_uploads++; nat_cpu_read(part, np); }
    }
    nat_cpu_wrote(blk, n);
}

/* ---- from gs_vram to a target ---------------------------------------------------------------------------------- */

static void load(ntarget *t, u8 *f, int bx0, int by0, int bx1, int by1)      /* f: per place of the map, to be loaded */
{
    const nr_backend *be = nr_be();
    u32 bw, bh;
    const u32 *off = gs_block_layout(t->psm, &bw, &bh);
    float zs = zscale_of(t->psm);
    int x, y, i, j, five = is16(t->psm), has24 = t->psm == PSMCT24 || t->psm == PSMZ24;
    nr_flush();
    for (y = by0; y < by1; y++)
        for (x = bx0; x < bx1; x++) {
            int ex = x, ey = y + 1, w, h;
            u32 *px;
            if (!f[y * t->mw + x]) continue;
            while (ex < bx1 && f[y * t->mw + ex]) ex++;
            for (; ey < by1; ey++) {
                for (i = x; i < ex && f[ey * t->mw + i]; i++) ;
                if (i < ex) break;
            }
            w = (ex - x) * (int)bw; h = (ey - y) * (int)bh;
            if (!(px = room((size_t)w * h))) return;
            for (j = y; j < ey; j++)
                for (i = x; i < ex; i++) {
                    u32 b = t->map[j * t->mw + i], *d = px + (size_t)(j - y) * bh * w + (size_t)(i - x) * bw, v;
                    int px_, py;
                    f[j * t->mw + i] = 0;
                    t->ver[b] = ver[b];
                    for (py = 0; py < (int)bh; py++, d += w)
                        for (px_ = 0; px_ < (int)bw; px_++) {
                            u32 o = off[py * bw + px_];
                            v = five ? ((const u16 *)gs_vram)[b * 128 + o] : gs_vram[b * 64 + o];
                            if (has24) v = (v & 0xFFFFFF) | 0x80000000u;
                            if (t->depth) { float z = (float)(has24 ? v & 0xFFFFFF : v) * zs; memcpy(&v, &z, 4); }
                            else if (five) v = (v & 31) << 3 | (v >> 5 & 31) << 11 | (v >> 10 & 31) << 19 | (v >> 15) << 31;
                            d[px_] = v;
                        }
                }
            be->target_write(t->obj, x * (int)bw, y * (int)bh, w, h, px);
            nat_n.load_blocks += (unsigned)((ex - x) * (ey - y));
        }
    nat_n.loads++;
}

/* t's pixels in the rectangle are to be the newest, except where cover says they are drawn over anyway (-1: except where
 * another target has newer ones); claim: and from now on they are the only newest ones */
static void use(ntarget *t, int x0, int y0, int x1, int y1, int cover, int claim)
{
    static u8 f[NBLK * 4];
    static u16 back[NBLK];
    int bx0, by0, bx1, by1, x, y, n = 0, nb = 0, me = (int)(t - tg) + 1;
    t->lru = ++clock_;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    if (x0 >= x1 || y0 >= y1) return;
    if (x0 >= t->ox0 && x1 <= t->ox1 && y0 >= t->oy0 && y1 <= t->oy1) return;
    bx0 = x0 / t->bkw; by0 = y0 / t->bkh; bx1 = (x1 + t->bkw - 1) / t->bkw; by1 = (y1 + t->bkh - 1) / t->bkh;
    for (y = by0; y < by1; y++)
        for (x = bx0; x < bx1; x++) {
            int i = y * t->mw + x;
            u32 b = t->map[i];
            if (t->ver[b] == ver[b]) continue;
            if (cover < 0 && owner[b]) continue;
            if (cover > 0 && x * t->bkw >= x0 && y * t->bkh >= y0 && (x + 1) * t->bkw <= x1 && (y + 1) * t->bkh <= y1) continue;
            if (owner[b]) back[nb++] = (u16)b;
            f[i] = 1; n++;
        }
    if (nb) {
        nat_n.crossed++;                     /* another view of the same memory is needed here: by way of gs_vram */
        if (trace()) {
            const ntarget *o = &tg[owner[back[0]] - 1];
            hw_log(2, "native: %s %u/%u psm %02x (%d %d - %d %d, %s) needs %d blocks (%d loaded; %u...) of %s %u/%u psm %02x", t->depth ? "depth" : "colour", t->bp,
                   t->bw, t->psm, x0, y0, x1, y1, claim ? "drawn" : "read", nb, n, back[0], o->depth ? "depth" : "colour", o->bp, o->bw, o->psm);
        }
        nat_cpu_read(back, nb);
    }
    if (n) { gs_sync_blocks(0, NBLK - 1); load(t, f, bx0, by0, bx1, by1); }
    if (!claim) return;
    for (y = by0; y < by1; y++)
        for (x = bx0; x < bx1; x++) {
            u32 b = t->map[y * t->mw + x];
            if (owner[b] == me) continue;
            if (owner[b]) tg[owner[b] - 1].ox0 = tg[owner[b] - 1].ox1 = 0;
            owner[b] = (u8)me;
            t->ver[b] = ver[b] = ++gver;
            nat_own_gen++;
        }
    x0 = bx0 * t->bkw; y0 = by0 * t->bkh; x1 = bx1 * t->bkw; y1 = by1 * t->bkh;
    if ((x1 - x0) * (y1 - y0) >= (t->ox1 - t->ox0) * (t->oy1 - t->oy0)) { t->ox0 = x0; t->oy0 = y0; t->ox1 = x1; t->oy1 = y1; }
}

/* ---- targets --------------------------------------------------------------------------------------------------- */

static void drop(ntarget *t)
{
    static u8 all[NBLK];
    int i;
    memset(all, 1, sizeof all);
    for (i = 0; i < NBLK && owner[i] != t - tg + 1; i++) ;
    if (i < NBLK) store(t, all);
    for (; i < NBLK; i++) if (owner[i] == t - tg + 1) owner[i] = 0;
    nr_be()->target_free(t->obj);
    if (t->copy) nr_be()->target_free(t->copy);
    free(t->map);
    memset(t, 0, sizeof *t);
}

static ntarget *find(int depth, u32 bp, u32 bw, u32 psm)
{
    int i;
    for (i = 0; i < NT; i++)
        if (tg[i].used && tg[i].bp == bp && tg[i].bw == bw && tg[i].psm == psm && tg[i].depth == depth) return &tg[i];
    return NULL;
}

/* the target for that buffer, at least h rows high */
static ntarget *get(int depth, u32 bp, u32 bw, u32 psm, int h)
{
    ntarget *t = find(depth, bp, bw, psm);
    const nr_backend *be = nr_be();
    u32 kw, kh;
    int i, n;
    void *obj;
    u16 *map;
    if (t && t->h >= h) { t->lru = ++clock_; return t; }
    h = h <= 512 ? 512 : h <= 1024 ? 1024 : 2048;
    gs_block_layout(psm, &kw, &kh);
    n = (int)(bw * 64 / kw) * (int)(h / kh);
    if (n > NBLK * 4 || !(map = (u16 *)malloc((size_t)n * 2))) return NULL;
    nr_flush();
    if (gs_rect_blocklist(psm, bp, bw, 0, 0, bw * 64 - 1, (u32)h - 1, 0, map, n) != n ||
        !(obj = be->target_create((int)bw * 64, h, depth))) { free(map); return NULL; }
    if (t) {                                 /* grown: what it has goes along */
        be->target_copy(obj, 0, 0, t->obj, 0, 0, t->w, t->h);
        be->target_free(t->obj);
        if (t->copy) { be->target_free(t->copy); t->copy = NULL; }
        free(t->map);
        {   /* (blocks the old one did not reach: not its pixels, even where the numbers wrapped round) */
            static u8 in[NBLK];
            memset(in, 0, sizeof in);
            for (i = 0; i < t->mw * t->mh; i++) in[map[i]] = 1;
            for (i = 0; i < NBLK; i++) if (!in[i]) t->ver[i] = 0;
        }
    } else {
        for (i = 0; i < NT && tg[i].used; i++) ;
        if (i == NT) {
            int k;
            for (i = 0, k = 1; k < NT; k++) if (tg[k].lru < tg[i].lru) i = k;
            drop(&tg[i]);
        }
        t = &tg[i];
        memset(t, 0, sizeof *t);
        t->used = 1; t->depth = depth; t->bp = bp; t->bw = bw; t->psm = psm;
    }
    t->w = (int)bw * 64; t->h = h; t->bkw = (int)kw; t->bkh = (int)kh; t->mw = t->w / (int)kw; t->mh = h / (int)kh;
    t->map = map; t->obj = obj;
    t->lru = ++clock_;
    nat_n.targets++;
    return t;
}

/* The targets the state draws into, and the numbers its depth values go through. 0: there is none. */
int nat_begin(const fast_state *s, int depth, nat_dest *d, nr_target *t, float *zscale, u32 *zmax)
{
    ntarget *c, *z = NULL;
    memset(t, 0, sizeof *t);
    if (!s->fbw) return 0;
    if (!(c = get(0, s->fbp, s->fbw, s->fpsm, s->scy1 + 1))) return 0;
    if (depth) {                             /* both of one size */
        if (!(z = get(1, s->zbp, s->fbw, s->zpsm, c->h))) return 0;
        if (z->h != c->h && !(c = get(0, s->fbp, s->fbw, s->fpsm, z->h))) return 0;
        if (!c->used || !z->used || c->h != z->h) return 0;
    }
    d->c = c; d->z = z;
    t->color = c->obj; t->depth = z ? z->obj : NULL; t->w = c->w; t->h = c->h;
    *zscale = zscale_of(s->zpsm); *zmax = zmax_of(s->zpsm);
    return 1;
}

/* About to draw into the rectangle (exclusive ends, within the scissor). cover: every pixel of it is replaced, not mixed
 * with what was there; zcover: so is the depth */
void nat_draws(const nat_dest *d, const nr_state *st, int x0, int y0, int x1, int y1, int cover, int zcover)
{
    use(d->c, x0, y0, x1, y1, cover, 1);
    if (d->z) use(d->z, x0, y0, x1, y1, zcover, st->depth_write);
    nat_draw_gen++;
}

/* The texture is (partly) something drawn: into st, to be sampled from its target. box: the texels used. self: it is the
 * target drawn into. 1 yes, 0 no: gs_vram has it. */
int nat_source(const fast_state *s, const u32 *box, nr_state *st)
{
    ntarget *t;
    int x, y, own = 0, other = 0, all = 1, x0 = (int)box[0], y0 = (int)box[1], x1, y1, five = s->tpsm == PSMCT16 || s->tpsm == PSMCT16S;
    void *obj;
    if (s->tpsm != PSMCT32 && s->tpsm != PSMCT24 && !five) return 0;
    if (!(t = find(0, s->tbp, s->tbw, s->tpsm)) && s->tpsm == PSMCT24) t = find(0, s->tbp, s->tbw, PSMCT32);
    if (!t || box[0] >= (u32)t->w || box[1] >= (u32)t->h) return 0;
    x1 = box[2] < (u32)t->w ? (int)box[2] : t->w - 1; y1 = box[3] < (u32)t->h ? (int)box[3] : t->h - 1;
    /* (box: the corners' own texels, which the far edges lie on but do not sample, and one more each way: those may be
     * something else's memory, the depth buffer behind a picture) */
    if (x1 - x0 > 4) { x0++; x1 -= 2; }
    if (y1 - y0 > 4) { y0++; y1 -= 2; }
    if (!(x0 >= t->ox0 && x1 < t->ox1 && y0 >= t->oy0 && y1 < t->oy1)) {
        for (y = y0 / t->bkh; y <= y1 / t->bkh; y++)
            for (x = x0 / t->bkw; x <= x1 / t->bkw; x++) {
                u32 b = t->map[y * t->mw + x];
                if (owner[b] == t - tg + 1) own++;
                else if (t->ver[b] != ver[b]) { all = 0; if (owner[b]) other++; }
            }
        if (!own && !all) return 0;
        /* (a picture declared larger than it is: what lies behind it is not worth fetching from another target) */
        use(t, x0, y0, x1 + 1, y1 + 1, other <= own ? -1 : 0, 0);
    }
    t->lru = ++clock_;
    obj = t->obj;
    if (t->bp == s->fbp && t->bw == s->fbw) {      /* drawing into itself: from a copy as it is now */
        if (!t->copy && !(t->copy = nr_be()->target_create(t->w, t->h, 0))) return 0;
        nr_flush();
        nr_be()->target_copy(t->copy, (int)box[0], (int)box[1], t->obj, (int)box[0], (int)box[1],
                             (box[2] < (u32)t->w ? (int)box[2] + 1 : t->w) - (int)box[0], (box[3] < (u32)t->h ? (int)box[3] + 1 : t->h) - (int)box[1]);
        obj = t->copy;
        nat_n.copies++;
    }
    st->image = obj; st->image_w = t->w; st->image_page = five ? 64 : 32;
    st->image_five_bit = five;
    st->image_alpha = s->tpsm == PSMCT32 ? NR_IMAGE_ALPHA : five ? NR_IMAGE_ALPHA_BIT : NR_IMAGE_ALPHA_NONE;
    st->image_a0 = (int32_t)s->ta0; st->image_a1 = (int32_t)s->ta1; st->image_black0 = (int32_t)s->aem;
    return 1;
}

/* The CPU renderer is to draw: it reads blocks rlo..rhi (a texture; rlo > rhi: none) and reads and writes the n ranges */
void nat_cpu_draw(u32 rlo, u32 rhi, const u32 *lo, const u32 *hi, int n)
{
    static u16 all[NBLK];
    int i, k;
    u32 b;
    nr_flush();
    if (rlo <= rhi) nat_cpu_read_range(rlo, rhi);
    for (i = 0; i < n; i++) {
        nat_cpu_read_range(lo[i], hi[i]);
        for (k = 0, b = lo[i]; b <= hi[i] && b < NBLK; b++) all[k++] = (u16)b;
        nat_cpu_wrote(all, k);
    }
    nat_draw_gen++;
    nat_n.cpu_prims++;
}

/* A copy within the memory, from a drawn picture into a place of the same format: done by the GPU into that place's
 * target. 0: not such a one. */
int nat_copy(u32 sbp, u32 sbw, u32 spsm, u32 sx, u32 sy, u32 dbp, u32 dbw, u32 dpsm, u32 dx, u32 dy, u32 w, u32 h)
{
    ntarget *s, *d;
    static u16 blk[NBLK];
    int n;
    if (spsm != dpsm || (spsm != PSMCT32 && spsm != PSMCT16 && spsm != PSMCT16S) || !dbw || dy + h > 1024) return 0;
    if (!(s = find(0, sbp, sbw, spsm)) || sx + w > (u32)s->w || sy + h > (u32)s->h || dx + w > dbw * 64) return 0;
    n = gs_rect_blocklist(spsm, sbp, sbw, sx, sy, sx + w - 1, sy + h - 1, 0, blk, NBLK);
    if (n <= 0 || !nat_owned(blk, n)) return 0;
    if (!(d = get(0, dbp, dbw, dpsm, (int)(dy + h))) || !(s = find(0, sbp, sbw, spsm)) || s == d) return 0;
    use(s, (int)sx, (int)sy, (int)(sx + w), (int)(sy + h), 0, 0);
    use(d, (int)dx, (int)dy, (int)(dx + w), (int)(dy + h), 1, 1);
    nr_flush();
    nr_be()->target_copy(d->obj, (int)dx, (int)dy, s->obj, (int)sx, (int)sy, (int)w, (int)h);
    nat_draw_gen++;
    nat_n.copies++;
    return 1;
}

/* ---- the TV picture -------------------------------------------------------------------------------------------- */

/* as the display registers say (gs_display.c): the window's texture, w x h at its top left */
void *nat_picture(int w, int h)
{
    nr_show k;
    int i, half = (gs.smode2 & 1) && (gs.smode2 & 2);
    ntarget *t[2] = { NULL, NULL };
    if (!gs_nat || w <= 0 || h <= 0) return NULL;
    memset(&k, 0, sizeof k);
    nr_flush();
    for (i = 0; i < 2; i++) {
        u64 fb = gs.dispfb[i], d = gs.display[i];
        u32 fbp = BITS(fb, 0, 9) * 32, fbw = BITS(fb, 9, 6), psm = BITS(fb, 15, 5);
        nr_circuit *c = &k.c[i];
        int rows, cols;
        if (!((gs.pmode >> i) & 1)) continue;
        c->bx = (s32)BITS(fb, 32, 11); c->by = (s32)BITS(fb, 43, 11);
        c->dx = (s32)BITS(d, 0, 12); c->dy = (s32)BITS(d, 12, 11);
        c->magh = (s32)BITS(d, 23, 4) + 1; c->magv = (s32)BITS(d, 27, 2) + 1;
        c->dw = (s32)BITS(d, 32, 12) + 1; c->dh = (s32)BITS(d, 44, 11) + 1;
        c->five_bit = psm == PSMCT16 || psm == PSMCT16S; c->opaque = psm == PSMCT24;
        if (!fbw || (psm != PSMCT32 && psm != PSMCT24 && !c->five_bit)) continue;
        cols = c->dw / c->magh; rows = c->dh / c->magv;
        if (half) rows = (rows + 1) / 2;
        if (!(t[i] = get(0, fbp, fbw, psm, c->by + rows < 2048 ? c->by + rows : 2048))) continue;
        use(t[i], c->bx, c->by, c->bx + cols, c->by + rows, 0, 0);
    }
    for (i = 0; i < 2; i++) if (t[i] && t[i]->used) k.c[i].image = t[i]->obj;
    k.ref = !((gs.pmode) & 1) || ((gs.pmode & 2) && (k.c[1].dx < k.c[0].dx || k.c[1].dy < k.c[0].dy));
    k.half_rows = half;
    k.fixed_alpha = (s32)((gs.pmode >> 5) & 1); k.alpha = (s32)BITS(gs.pmode, 8, 8); k.back_only = (s32)((gs.pmode >> 7) & 1);
    k.background = (u32)(gs.bgcolor & 0xFFFFFF);
    k.w = w; k.h = h;
    nr_frame();
    return nr_be()->show(&k);
}

int nat_picture_read(u32 *rgba, int w, int h)
{
    return nat_picture(w, h) && nr_be()->show_read(rgba, w, h);
}

/* ---- set-up ---------------------------------------------------------------------------------------------------- */

/* gs_vram was replaced wholesale */
void nat_reset(void)
{
    int i;
    if (!gs_nat) return;
    nr_flush();
    for (i = 0; i < NBLK; i++) { owner[i] = 0; ver[i] = ++gver; }
    for (i = 0; i < NT; i++) tg[i].ox0 = tg[i].ox1 = 0;
    nat_own_gen++;
}

int nat_init(void)
{
    if (gs_nat) return 1;
    if (!nr_init(nr_d3d11_backend())) return 0;
    gs_nat = 1;
    nat_reset();
    return 1;
}

void nat_shutdown(void)
{
    int i;
    if (!gs_nat) return;
    nr_flush();
    for (i = 0; i < NT; i++) if (tg[i].used) {
        nr_be()->target_free(tg[i].obj);
        if (tg[i].copy) nr_be()->target_free(tg[i].copy);
        free(tg[i].map);
    }
    memset(tg, 0, sizeof tg); memset(owner, 0, sizeof owner);
    nr_shutdown();
    free(buf); buf = NULL; buf_n = 0;
    gs_nat = 0;
}

void *nat_device(void) { return gs_nat ? nr_be()->device() : NULL; }
