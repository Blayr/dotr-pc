/* fast.c - renderer=fast: GS primitives through the GPU's own pipeline (see fast.h).
 *
 * Render targets: a GS frame buffer (FBP, FBW, PSM) is an R16G16B16A16_UNORM texture ((c + 16) / 271), a z buffer (ZBP, FBW, ZPSM) a D32_FLOAT
 * depth buffer (z / 2^24, or / 2^32 for Z32), as wide as the buffer and as high as the scissors drawn with have
 * reached. Each covers a range of GS memory blocks. It is loaded from GS memory before it is first drawn into
 * (again) and written back when anything else reads those blocks; anything else writing them makes it reload.
 *
 * Textures: decoded from GS memory (with the CLUT version and TEXA in the key) into R8G8B8A8 textures, dropped
 * when their blocks are written. Sampling (nearest / bilinear with the GS's weights, the four wrap modes), the
 * texture function, fog and the alpha test are in fast_draw.hlsl; the blend is split between the shader (the
 * source colour's factor) and the hardware blend (the destination's, with the C value as dual-source alpha).
 *
 * What this does not do (yet) goes to the exact GPU path, after the targets there are written back: DATE, alpha
 * tests that keep some writes, SCANMSK, mipmaps, frame masks that are not whole channels, Ad as the blend's C, a
 * destination factor of 1 + C, no colour clamp while blending, region modes reaching past the texture. */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "fast.h"
#include "../../render/nr.h"
#include "gs_gpu.h"
#include "../gs_fast.h"
#include "fast_vs.h"
#include "fast_ps.h"
#include "fast_load_cs.h"
#include "fast_store_cs.h"
#include "fast_zstore_cs.h"
#include "fast_full_vs.h"
#include "fast_zload_ps.h"
#include "fast_tex_cs.h"

int gs_fast_on;
const char *gs_fast_writer = "?";   /* DOTR_FAST_TRACE: who calls gs_fast_mem_write */

/* counters (gs_fast_report): primitives drawn, handed to the exact path by reason, target loads / write-backs,
 * texture decodes, draw calls */
enum { R_DATE, R_SCANMSK, R_AFAIL, R_FPSM, R_MIP, R_REGION, R_FBMSK, R_CLAMP, R_BLEND, R_PABE, R_OTHER, R_N };
static const char *r_name[R_N] = { "DATE", "SCANMSK", "alpha fail", "frame format", "mipmaps", "region beyond texture",
                                   "frame mask", "no colour clamp", "blend", "PABE", "other" };
static unsigned long long n_fast, n_exact[R_N], n_load, n_store, n_tex, n_draws, n_prog;
#define EXACT(r) do { n_exact[r]++; return 0; } while (0)

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11UnorderedAccessView *mem_uav;
static ID3D11ShaderResourceView *mem_srv, *clut_srv;

static ID3D11VertexShader *vs_draw, *vs_full;
static ID3D11PixelShader *ps_draw, *ps_zload;
static ID3D11ComputeShader *cs_load, *cs_store, *cs_zstore, *cs_tex;
static ID3D11InputLayout *layout;
static ID3D11Buffer *vbuf, *cb_draw, *cb_conv;
static ID3D11RasterizerState *rs;
static ID3D11DepthStencilState *ds_zload;

#define RELEASE(p, T) do { if (p) { T##_Release(p); (p) = NULL; } } while (0)

/* ---- render targets ------------------------------------------------------------------------------------------ */

typedef struct ftarget {
    int used, depth;
    u32 bp, bw, psm;
    int w, h;
    u32 lo, hi;                  /* GS memory blocks it covers */
    int valid;                   /* holds what GS memory had when loaded (plus its own drawing) */
    int dirty;                   /* drawn into since it was last written back */
    int rx0, ry0, rx1, ry1;      /* ... where: the rectangle drawn since then (rx1, ry1 exclusive) */
    u32 dlo, dhi;                /* ... its GS memory blocks: only these are written back */
    int stale;                   /* GS memory under it outside that rectangle was written since it was loaded */
    u32 slo, shi;                /* ... those blocks: drawing there reloads it first */
    unsigned lru;
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11DepthStencilView *dsv;
    ID3D11UnorderedAccessView *uav;
    ID3D11ShaderResourceView *srv;
    ID3D11Texture2D *copy;           /* a copy of what a programmable-blend primitive draws over (F_PROG) */
    ID3D11ShaderResourceView *copy_srv;
} ftarget;

#define NT 16
static ftarget tg[NT];
static unsigned lru_clock;

/* ---- textures -------------------------------------------------------------------------------------------------- */

typedef struct ftex {
    int used;
    u32 tbp, tbw, tpsm, tw, th, cpsm, csa, clut, ta0, ta1, aem;
    u32 lo, hi;
    unsigned lru;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11UnorderedAccessView *uav;
} ftex;

#define NX 96
static ftex tx[NX];

/* ---- the batch: draws with one state ------------------------------------------------------------------------- */

typedef struct fvert { float x, y, z, r, g, b, a, f, s, t, q; float sp0[4], sp1[4]; } fvert;   /* sp: a sprite's set-up */

typedef struct fcb {   /* fast_draw.hlsl's fastc */
    float rt_w, rt_h;
    u32 flags;
    s32 tfx, tw, th, wms, wmt, minu, maxu, minv, maxv, atst, aref;
    u32 fogcol, dimx_lo, dimx_hi;
    s32 blend_c, fix, ks_mode, pabe_one, dfactor, bop;
    u32 rtex, ta0, ta1, aem;       /* a render target sampled as the texture (its PSM), TEXA */
    u32 prog;                      /* F_PROG: the blend's A | B << 2 | C << 4 | D << 6 */
    u32 pad1;
} fcb;

#define F_TME 1u
#define F_FST 2u
#define F_FGE 4u
#define F_ATE 8u
#define F_ABE 16u
#define F_TCC 32u
#define F_LIN 64u
#define F_FBA 128u
#define F_FB16 256u
#define F_DTHE 512u
#define F_PABE 1024u
#define F_DIRECT 2048u
#define F_DITHER_SRC 4096u
#define F_REVSUB 8192u
#define F_PROG 16384u   /* any blend, worked out in the shader from a copy of the target (blend_split cannot split it) */

typedef struct bstate {
    ftarget *ct, *zt;
    ftex *t;
    ftarget *tt;    /* or a render target sampled directly as the texture */
    fcb cb;
    int blend;      /* blend state index */
    int depth;      /* depth state index */
    D3D11_RECT sc;
    UINT8 wmask;    /* colour write mask */
    int prog;       /* F_PROG: each primitive is its own draw, over a fresh copy of the target under it */
    int pts;        /* the batch is a point list (the pixels of lines and points: gs_fast_pix) */
} bstate;

#define VB_VERTS (3 * 65536)
static fvert *vq;               /* the vertices queued for the batch */
static int nvq;
static bstate cur;              /* the batch's state */
static int vb_pos;              /* where the next batch goes in vbuf (a ring, appended to) */

/* blend states: key = dest factor (0 zero, 1 one, 2 src1, 3 inv src1) | op << 2 (0 add, 1 subtract, 2 rev subtract)
 * | enable << 4 | write mask << 5 */
static ID3D11BlendState *bs[1 << 9];
/* depth states: key = test (0 off, 1 always, 2 gequal, 3 greater) | write << 2 */
static ID3D11DepthStencilState *dss[8];

static void flush_batch(void);

/* bumped whenever a target or texture changes (written back, freed, loaded, decoded, dropped): gs_fast_prim reuses
 * the previous primitive's resolved state only within one epoch */
static unsigned fast_epoch;
static const char *why = "?";   /* DOTR_FAST_TRACE: what made the next write-back / load */
#define TRACE_ON (trace_lvl > 0)

/* DOTR_FAST_TRACE=2: GPU time of single operations (each waited for: slow), summed per kind for gs_fast_report */
static int trace_lvl = -1;
static double op_ms[4];   /* 0 draws, 1 target loads, 2 write-backs, 3 texture decodes */
static ID3D11Query *op_q[3];
static void op_begin(void)
{
    if (trace_lvl < 0) trace_lvl = getenv("DOTR_FAST_TRACE") ? atoi(getenv("DOTR_FAST_TRACE")) : 0;
    if (trace_lvl < 2) return;
    if (!op_q[0]) {
        D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        ID3D11Device_CreateQuery(dev, &qd, &op_q[0]);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        ID3D11Device_CreateQuery(dev, &qd, &op_q[1]); ID3D11Device_CreateQuery(dev, &qd, &op_q[2]);
    }
    ID3D11DeviceContext_Begin(ctx, (ID3D11Asynchronous *)op_q[0]);
    ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)op_q[1]);
}
static double op_end(int kind)
{
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dd;
    UINT64 a = 0, b = 0;
    double ms = 0;
    if (trace_lvl < 2) return 0;
    ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)op_q[2]);
    ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)op_q[0]);
    while (ID3D11DeviceContext_GetData(ctx, (ID3D11Asynchronous *)op_q[0], &dd, sizeof dd, 0) == S_FALSE) ;
    ID3D11DeviceContext_GetData(ctx, (ID3D11Asynchronous *)op_q[1], &a, sizeof a, 0);
    ID3D11DeviceContext_GetData(ctx, (ID3D11Asynchronous *)op_q[2], &b, sizeof b, 0);
    if (dd.Frequency && !dd.Disjoint && b >= a) ms = (double)(b - a) * 1000.0 / (double)dd.Frequency;
    op_ms[kind] += ms;
    return ms;
}

static u32 rd_blocks(u32 psm, u32 bp, u32 bw, int w, int h, u32 *lo, u32 *hi)
{
    gs_rect_blocks(psm, bp, bw, 0, 0, (u32)w - 1, (u32)h - 1, lo, hi);
    return *hi - *lo + 1;
}

static void conv_constants(u32 bp, u32 bw, u32 psm, int w, int h, u32 zmax, float zscale, int ox, int oy)
{
    struct { u32 bp, bw, psm, w, h, zmax, cpsm, csa, clut_slot, ta0, ta1, aem; float zscale; u32 ox, oy; float p2; } k;
    D3D11_MAPPED_SUBRESOURCE m;
    memset(&k, 0, sizeof k);
    k.bp = bp; k.bw = bw; k.psm = psm; k.w = (u32)w; k.h = (u32)h; k.zmax = zmax; k.zscale = zscale; k.ox = (u32)ox; k.oy = (u32)oy;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb_conv, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, &k, sizeof k);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb_conv, 0);
    }
}

static float zscale_of(u32 zpsm) { return zpsm == PSMZ32 ? 1.0f / 4294967296.0f : 1.0f / 16777216.0f; }
static u32 zmax_of(u32 zpsm) { return zpsm == PSMZ32 ? 0xFFFFFFFFu : zpsm == PSMZ24 ? 0xFFFFFFu : 0xFFFFu; }

static void unbind_all(void)
{
    ID3D11UnorderedAccessView *nu[3] = { NULL, NULL, NULL };
    ID3D11ShaderResourceView *ns[4] = { NULL, NULL, NULL, NULL };
    ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 0, 3, nu, NULL);
    ID3D11DeviceContext_CSSetShaderResources(ctx, 0, 4, ns);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 4, ns);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
}

/* the target's pixels into GS memory */
static void target_store(ftarget *t)
{
    static u16 blk[16384];
    int nblk;
    if (!t->dirty) return;
    if (t->rx1 <= t->rx0 || t->ry1 <= t->ry0) { t->dirty = 0; return; }   /* nothing inside it was drawn */
    gs_gpu_need(t->dlo, t->dhi);
    flush_batch();
    unbind_all();
    conv_constants(t->bp, t->bw, t->psm, t->rx1, t->ry1, zmax_of(t->psm), zscale_of(t->psm), t->rx0, t->ry0);
    ID3D11DeviceContext_CSSetShader(ctx, t->depth ? cs_zstore : cs_store, NULL, 0);
    ID3D11DeviceContext_CSSetConstantBuffers(ctx, 0, 1, &cb_conv);
    ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 0, 1, &mem_uav, NULL);
    ID3D11DeviceContext_CSSetShaderResources(ctx, t->depth ? 3 : 2, 1, &t->srv);
    {
        int q = gs_gpu_tq_begin(3);
        op_begin();
        ID3D11DeviceContext_Dispatch(ctx, (UINT)(t->rx1 - t->rx0 + 7) / 8, (UINT)(t->ry1 - t->ry0 + 7) / 8, 1);
        op_end(2);
        gs_gpu_tq_end(q);
    }
    unbind_all();
    t->dirty = 0;
    n_store++;
    nblk = gs_native_on() ? gs_rect_blocklist(t->psm, t->bp, t->bw, (u32)t->rx0, (u32)t->ry0, (u32)t->rx1 - 1, (u32)t->ry1 - 1, 0, blk, 16384) : 0;
    {   /* only the rectangle drawn went to GS memory */
        u32 lo = t->dlo, hi = t->dhi;
        t->rx0 = t->ry0 = 0x7FFFFFFF; t->rx1 = t->ry1 = 0;
        t->dlo = lo; t->dhi = hi;
    }
    if (TRACE_ON) hw_log(2, "fast: write-back %s target %u/%u psm %02x %dx%d (blocks %u-%u): %s", t->depth ? "z" : "colour", t->bp, t->bw, t->psm, t->w, t->h, t->lo, t->hi, why);
    fast_epoch++;
    gs_gpu_note_mem_write(t->dlo, t->dhi, blk, nblk);
    {   /* textures decoded from those blocks are older now */
        int i;
        for (i = 0; i < NX; i++)
            if (tx[i].used && !(tx[i].hi < t->dlo || tx[i].lo > t->dhi)) tx[i].used = 0;
    }
}

/* GS memory into the target */
static void target_load(ftarget *t)
{
    gs_gpu_flush();   /* the exact path's queued drawing lands first */
    gs_gpu_need(t->lo, t->hi);
    unbind_all();
    conv_constants(t->bp, t->bw, t->psm, t->w, t->h, zmax_of(t->psm), zscale_of(t->psm), 0, 0);
    if (!t->depth) {
        ID3D11DeviceContext_CSSetShader(ctx, cs_load, NULL, 0);
        ID3D11DeviceContext_CSSetConstantBuffers(ctx, 0, 1, &cb_conv);
        ID3D11DeviceContext_CSSetShaderResources(ctx, 0, 1, &mem_srv);
        ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 2, 1, &t->uav, NULL);
        {
            int q = gs_gpu_tq_begin(3);
            op_begin();
            ID3D11DeviceContext_Dispatch(ctx, (UINT)(t->w + 7) / 8, (UINT)(t->h + 7) / 8, 1);
            op_end(1);
            gs_gpu_tq_end(q);
        }
    } else {
        D3D11_VIEWPORT vp = { 0, 0, (float)t->w, (float)t->h, 0, 1 };
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, t->dsv);
        ID3D11DeviceContext_OMSetDepthStencilState(ctx, ds_zload, 0);
        ID3D11DeviceContext_RSSetState(ctx, rs);
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        {
            D3D11_RECT r = { 0, 0, t->w, t->h };
            ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &r);
        }
        ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(ctx, vs_full, NULL, 0);
        ID3D11DeviceContext_PSSetShader(ctx, ps_zload, NULL, 0);
        ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cb_conv);
        ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &mem_srv);
        op_begin();
        ID3D11DeviceContext_Draw(ctx, 3, 0);
        op_end(1);
    }
    unbind_all();
    t->valid = 1;
    t->stale = 0;
    n_load++;
    if (TRACE_ON) hw_log(2, "fast: load %s target %u/%u psm %02x %dx%d", t->depth ? "z" : "colour", t->bp, t->bw, t->psm, t->w, t->h);
    fast_epoch++;
}

static void target_free(ftarget *t)
{
    fast_epoch++;
    if (nvq && (cur.ct == t || cur.zt == t || cur.tt == t)) flush_batch();   /* the queued draws use it */
    RELEASE(t->rtv, ID3D11RenderTargetView); RELEASE(t->dsv, ID3D11DepthStencilView);
    RELEASE(t->uav, ID3D11UnorderedAccessView); RELEASE(t->srv, ID3D11ShaderResourceView);
    RELEASE(t->tex, ID3D11Texture2D);
    RELEASE(t->copy_srv, ID3D11ShaderResourceView); RELEASE(t->copy, ID3D11Texture2D);
    t->used = 0;
}

static int target_alloc(ftarget *t)
{
    D3D11_TEXTURE2D_DESC d;
    memset(&d, 0, sizeof d);
    d.Width = (UINT)t->w; d.Height = (UINT)t->h; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    if (!t->depth) {
        D3D11_RENDER_TARGET_VIEW_DESC r;
        D3D11_UNORDERED_ACCESS_VIEW_DESC u;
        D3D11_SHADER_RESOURCE_VIEW_DESC s;
        /* 16-bit UNORM holding (c + 16) / 271: clamps at 255 as the GS does, with room below 0 for the blend's
         * truncation bias (fast_draw.hlsl) */
        d.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t->tex))) return 0;
        memset(&r, 0, sizeof r); r.Format = DXGI_FORMAT_R16G16B16A16_UNORM; r.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        memset(&u, 0, sizeof u); u.Format = DXGI_FORMAT_R16G16B16A16_UNORM; u.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        memset(&s, 0, sizeof s); s.Format = DXGI_FORMAT_R16G16B16A16_UNORM; s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        s.Texture2D.MipLevels = 1;
        if (FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)t->tex, &r, &t->rtv)) ||
            FAILED(ID3D11Device_CreateUnorderedAccessView(dev, (ID3D11Resource *)t->tex, &u, &t->uav)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t->tex, &s, &t->srv))) return 0;
    } else {
        D3D11_DEPTH_STENCIL_VIEW_DESC dv;
        D3D11_SHADER_RESOURCE_VIEW_DESC s;
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t->tex))) return 0;
        memset(&dv, 0, sizeof dv); dv.Format = DXGI_FORMAT_D32_FLOAT; dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        memset(&s, 0, sizeof s); s.Format = DXGI_FORMAT_R32_FLOAT; s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        s.Texture2D.MipLevels = 1;
        if (FAILED(ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)t->tex, &dv, &t->dsv)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t->tex, &s, &t->srv))) return 0;
    }
    return 1;
}

/* Another target over these blocks (a different view of the memory): written back and dropped */
static void evict_overlaps(u32 lo, u32 hi, const ftarget *keep)
{
    int i;
    why = "another view of its memory drawn into";
    for (i = 0; i < NT; i++) {
        ftarget *t = &tg[i];
        if (!t->used || t == keep || t->hi < lo || t->lo > hi) continue;
        target_store(t);
        target_free(t);
    }
}

/* The target for this buffer, at least h rows high and valid (loaded) */
static ftarget *target_get(int depth, u32 bp, u32 bw, u32 psm, int h)
{
    ftarget *t = NULL;
    int i, w = (int)bw * 64;
    u32 lo, hi;
    h = (h + 31) & ~31;
    if (h > 2048) h = 2048;
    for (i = 0; i < NT; i++)
        if (tg[i].used && tg[i].depth == depth && tg[i].bp == bp && tg[i].bw == bw && tg[i].psm == psm) { t = &tg[i]; break; }
    if (t && t->h < h) {   /* taller than it was: written back, made again */
        why = "grown taller";
        target_store(t);
        target_free(t);
        t = NULL;
    }
    if (!t) {
        rd_blocks(psm, bp, bw, w, h, &lo, &hi);
        evict_overlaps(lo, hi, NULL);
        for (i = 0; i < NT; i++) if (!tg[i].used) { t = &tg[i]; break; }
        if (!t) {   /* full: the least recently used goes */
            t = &tg[0];
            for (i = 1; i < NT; i++) if (tg[i].lru < t->lru) t = &tg[i];
            target_store(t);
            target_free(t);
        }
        memset(t, 0, sizeof *t);
        t->used = 1; t->depth = depth; t->bp = bp; t->bw = bw; t->psm = psm; t->w = w; t->h = h; t->lo = lo; t->hi = hi;
        t->rx0 = t->ry0 = 0x7FFFFFFF; t->rx1 = t->ry1 = 0;
        t->stale = 0;
        if (!target_alloc(t)) { target_free(t); return NULL; }
    }
    t->lru = ++lru_clock;
    if (!t->valid) target_load(t);
    return t;
}

/* ---- textures -------------------------------------------------------------------------------------------------- */

static int is_clut_fmt(u32 psm) { return psm == PSMT8 || psm == PSMT8H || psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH; }

static ftex *texture_get(const fast_state *s, u32 tlo, u32 thi)
{
    ftex *t = NULL;
    int i, w = 1 << s->tw, h = 1 << s->th;
    u32 clut = is_clut_fmt(s->tpsm) ? gs_gpu_clut_serial() : 0;
    u32 cpsm = is_clut_fmt(s->tpsm) ? s->cpsm : 0, csa = is_clut_fmt(s->tpsm) ? s->csa : 0;
    int expands = s->tpsm == PSMCT24 || s->tpsm == PSMZ24 || s->tpsm == PSMCT16 || s->tpsm == PSMCT16S ||
                  s->tpsm == PSMZ16 || s->tpsm == PSMZ16S || cpsm == PSMCT16 || cpsm == PSMCT16S;
    u32 ta0 = expands ? s->ta0 : 0, ta1 = expands ? s->ta1 : 0, aem = expands ? s->aem : 0;
    /* a render target drawn into over the texture's blocks (render to texture: the card faces): written back first,
     * which drops the decoded copies of those blocks */
    for (i = 0; i < NT; i++)
        if (tg[i].used && tg[i].dirty && !(tg[i].dhi < tlo || tg[i].dlo > thi)) target_store(&tg[i]);
    for (i = 0; i < NX; i++) {
        ftex *c = &tx[i];
        if (c->used && c->tbp == s->tbp && c->tbw == s->tbw && c->tpsm == s->tpsm && c->tw == s->tw && c->th == s->th &&
            c->cpsm == cpsm && c->csa == csa && c->clut == clut && c->ta0 == ta0 && c->ta1 == ta1 && c->aem == aem) {
            c->lru = ++lru_clock;
            return c;
        }
    }
    flush_batch();                /* the queued draws may use the slot this one takes */
    gs_gpu_flush();
    for (i = 0; i < NX; i++) if (!tx[i].used) { t = &tx[i]; break; }
    if (!t) {
        t = &tx[0];
        for (i = 1; i < NX; i++) if (tx[i].lru < t->lru) t = &tx[i];
    }
    if (t->tex) {   /* reuse the texture when it is the same size */
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(t->tex, &d);
        if ((int)d.Width != w || (int)d.Height != h) {
            RELEASE(t->srv, ID3D11ShaderResourceView); RELEASE(t->uav, ID3D11UnorderedAccessView); RELEASE(t->tex, ID3D11Texture2D);
        }
    }
    if (!t->tex) {
        D3D11_TEXTURE2D_DESC d;
        memset(&d, 0, sizeof d);
        d.Width = (UINT)w; d.Height = (UINT)h; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT; d.Format = DXGI_FORMAT_R8G8B8A8_UINT;
        d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t->tex)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t->tex, NULL, &t->srv)) ||
            FAILED(ID3D11Device_CreateUnorderedAccessView(dev, (ID3D11Resource *)t->tex, NULL, &t->uav))) {
            RELEASE(t->srv, ID3D11ShaderResourceView); RELEASE(t->uav, ID3D11UnorderedAccessView); RELEASE(t->tex, ID3D11Texture2D);
            t->used = 0;
            return NULL;
        }
    }
    t->used = 1; t->tbp = s->tbp; t->tbw = s->tbw; t->tpsm = s->tpsm; t->tw = s->tw; t->th = s->th;
    t->cpsm = cpsm; t->csa = csa; t->clut = clut; t->ta0 = ta0; t->ta1 = ta1; t->aem = aem; t->lo = tlo; t->hi = thi;
    t->lru = ++lru_clock;
    n_tex++;
    if (TRACE_ON) hw_log(2, "fast: decode tex %u/%u psm %02x %dx%d cpsm %02x csa %u clut %u (blocks %u-%u) wrap %d %d u %d-%d v %d-%d", s->tbp, s->tbw, s->tpsm, w, h, cpsm, csa, clut, tlo, thi, s->wms, s->wmt, s->minu, s->maxu, s->minv, s->maxv);
    fast_epoch++;
    {
        struct { u32 bp, bw, psm, w, h, zmax, cpsm, csa, clut_slot, ta0, ta1, aem; float zscale, p0, p1, p2; } k;
        D3D11_MAPPED_SUBRESOURCE m;
        flush_batch();
        gs_gpu_need(tlo, thi);
        unbind_all();
        memset(&k, 0, sizeof k);
        k.bp = s->tbp; k.bw = s->tbw; k.psm = s->tpsm; k.w = (u32)w; k.h = (u32)h; k.cpsm = cpsm; k.csa = csa;
        k.clut_slot = gs_gpu_clut_slot(); k.ta0 = ta0; k.ta1 = ta1; k.aem = aem;
        if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb_conv, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, &k, sizeof k);
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb_conv, 0);
        }
        {
            ID3D11ShaderResourceView *sv[2] = { mem_srv, clut_srv };
            ID3D11DeviceContext_CSSetShader(ctx, cs_tex, NULL, 0);
            ID3D11DeviceContext_CSSetConstantBuffers(ctx, 0, 1, &cb_conv);
            ID3D11DeviceContext_CSSetShaderResources(ctx, 0, 2, sv);
            ID3D11DeviceContext_CSSetUnorderedAccessViews(ctx, 1, 1, &t->uav, NULL);
            {
                int q = gs_gpu_tq_begin(3);
                op_begin();
                ID3D11DeviceContext_Dispatch(ctx, (UINT)(w + 7) / 8, (UINT)(h + 7) / 8, 1);
                { double dms = op_end(3); if (trace_lvl >= 2) hw_log(2, "fast: decode time %dx%d psm %02x at %u: %.3f ms", w, h, s->tpsm, s->tbp, dms); }
                gs_gpu_tq_end(q);
            }
        }
        unbind_all();
    }
    return t;
}

/* ---- pipeline states ------------------------------------------------------------------------------------------- */

static ID3D11BlendState *blend_state(int key)
{
    if (!bs[key]) {
        D3D11_BLEND_DESC d;
        static const D3D11_BLEND df[4] = { D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC1_ALPHA, D3D11_BLEND_INV_SRC1_ALPHA };
        static const D3D11_BLEND_OP op[3] = { D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_SUBTRACT, D3D11_BLEND_OP_REV_SUBTRACT };
        memset(&d, 0, sizeof d);
        d.RenderTarget[0].BlendEnable = (key >> 4) & 1;
        d.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        d.RenderTarget[0].DestBlend = df[key & 3];
        d.RenderTarget[0].BlendOp = op[(key >> 2) & 3];
        d.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        d.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        d.RenderTarget[0].RenderTargetWriteMask = (UINT8)((key >> 5) & 15);
        if (FAILED(ID3D11Device_CreateBlendState(dev, &d, &bs[key]))) return NULL;
    }
    return bs[key];
}

static ID3D11DepthStencilState *depth_state(int key)
{
    if (!dss[key]) {
        D3D11_DEPTH_STENCIL_DESC d;
        static const D3D11_COMPARISON_FUNC f[4] = { D3D11_COMPARISON_ALWAYS, D3D11_COMPARISON_ALWAYS,
                                                   D3D11_COMPARISON_GREATER_EQUAL, D3D11_COMPARISON_GREATER };
        memset(&d, 0, sizeof d);
        d.DepthEnable = (key & 3) != 0;
        d.DepthWriteMask = (key & 4) ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        d.DepthFunc = f[key & 3];
        if (FAILED(ID3D11Device_CreateDepthStencilState(dev, &d, &dss[key]))) return NULL;
    }
    return dss[key];
}

/* ---- the batch ------------------------------------------------------------------------------------------------- */

static void flush_batch(void)
{
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    UINT stride = sizeof(fvert), off = 0;
    D3D11_VIEWPORT vp;
    ID3D11RenderTargetView *rtv;
    if (!nvq) return;
    if (vb_pos + nvq > VB_VERTS) { mode = D3D11_MAP_WRITE_DISCARD; vb_pos = 0; }
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)vbuf, 0, mode, 0, &m))) { nvq = 0; return; }
    memcpy((fvert *)m.pData + vb_pos, vq, (size_t)nvq * sizeof(fvert));
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)vbuf, 0);
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb_draw, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, &cur.cb, sizeof cur.cb);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb_draw, 0);
    }
    rtv = cur.ct ? cur.ct->rtv : NULL;
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, cur.zt ? cur.zt->dsv : NULL);
    {
        float bf[4] = { 0, 0, 0, 0 };
        ID3D11DeviceContext_OMSetBlendState(ctx, blend_state(cur.blend), bf, 0xFFFFFFFFu);
    }
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, depth_state(cur.depth), 0);
    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.MinDepth = 0; vp.MaxDepth = 1;
    vp.Width = cur.cb.rt_w; vp.Height = cur.cb.rt_h;
    ID3D11DeviceContext_RSSetState(ctx, rs);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &cur.sc);
    ID3D11DeviceContext_IASetInputLayout(ctx, layout);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, cur.pts ? D3D11_PRIMITIVE_TOPOLOGY_POINTLIST : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &vbuf, &stride, &off);
    ID3D11DeviceContext_VSSetShader(ctx, vs_draw, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &cb_draw);
    ID3D11DeviceContext_PSSetShader(ctx, ps_draw, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cb_draw);
    {
        ID3D11ShaderResourceView *sv[3] = { cur.t ? cur.t->srv : NULL, cur.tt ? cur.tt->srv : NULL,
                                            cur.prog && cur.ct ? cur.ct->copy_srv : NULL };
        ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 3, sv);
    }
    {   /* DOTR_FAST_TRACE=1: one line per draw (state, size); =2 also its GPU time (waits for each draw: slow) */
        static int trace = -1;
        double gms = 0;
        if (trace < 0) trace = getenv("DOTR_FAST_TRACE") ? atoi(getenv("DOTR_FAST_TRACE")) : 0;
        static unsigned long long ps_total;
        if (trace >= 2) {
            D3D11_QUERY_DESC pq = { D3D11_QUERY_PIPELINE_STATISTICS, 0 };
            ID3D11Query *ps = NULL;
            D3D11_QUERY_DATA_PIPELINE_STATISTICS pd;
            ID3D11Device_CreateQuery(dev, &pq, &ps);
            ID3D11DeviceContext_Begin(ctx, (ID3D11Asynchronous *)ps);
            op_begin();
            ID3D11DeviceContext_Draw(ctx, (UINT)nvq, (UINT)vb_pos);
            gms = op_end(0);
            ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)ps);
            while (ID3D11DeviceContext_GetData(ctx, (ID3D11Asynchronous *)ps, &pd, sizeof pd, 0) == S_FALSE) ;
            ps_total += pd.PSInvocations;
            hw_log(2, "fast px: %llu pixels shaded (%llu so far)", pd.PSInvocations, ps_total);
            ID3D11Query_Release(ps);
        } else {
            int q = gs_gpu_tq_begin(0);
            ID3D11DeviceContext_Draw(ctx, (UINT)nvq, (UINT)vb_pos);
            gs_gpu_tq_end(q);
        }
        if (trace)
            hw_log(2, "fast draw: %d verts, target %u/%u psm %02x %dx%d%s, flags %04x tfx %d ks %d blend %03x depth %d tex %s%s %.3f ms",
                   nvq, cur.ct ? cur.ct->bp : 0, cur.ct ? cur.ct->bw : 0, cur.ct ? cur.ct->psm : 0, cur.ct ? cur.ct->w : 0,
                   cur.ct ? cur.ct->h : 0, cur.zt ? " +z" : "", cur.cb.flags, cur.cb.tfx, cur.cb.ks_mode, cur.blend, cur.depth,
                   cur.t ? "yes " : "no", cur.t ? (cur.t->tw >= 9 || cur.t->th >= 9 ? "big" : "") : "", gms);
    }
    vb_pos += nvq;
    nvq = 0;
    n_draws++;
    {   /* hand the work to the GPU as it comes (DXVK otherwise submits it in a few late chunks): the GPU then draws
         * while the GS worker still works on the frame, instead of in one burst before Present, which the Deck's
         * clock management meets at its lowest clock half the time */
        static unsigned since;
        if (++since >= 8) { since = 0; ID3D11DeviceContext_Flush(ctx); }
    }
    {
        ID3D11ShaderResourceView *ns[3] = { NULL, NULL, NULL };
        ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 3, ns);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
    }
}

void gs_fast_flush(void) { if (gs_fast_on) { nr_flush(); flush_batch(); } }   /* (one of the two queues is empty) */

/* ---- primitives ------------------------------------------------------------------------------------------------ */

/* The blend as source factor (shader) and destination factor + op (hardware); 0 when it cannot be split so */
static int blend_split(const fast_state *s, int *ks_mode, int *dkey, int *direct)
{
    /* Cv = (A - B) * C + D: the factors of Cs and of Cd, in units of C (c) and 1 (one) */
    int sc = (s->a == 0) - (s->b == 0), s1 = (s->d == 0);
    int dc = (s->a == 1) - (s->b == 1), d1 = (s->d == 1);
    int op = 0, df;
    if (s->c == 1) return 0;                           /* Ad as C: not yet */
    /* source factor: 0, C, 1, 1 - C, 1 + C */
    if (sc == 0) *ks_mode = s1 ? 2 : 0;
    else if (sc == 1) *ks_mode = s1 ? 4 : 1;
    else if (sc == -1 && s1) *ks_mode = 3;
    else if (sc == -1 && !s1) { *ks_mode = 1; op = 2; }   /* - C * Cs: subtracted from the destination's part */
    else return 0;
    /* destination factor */
    if (dc == 0) df = d1 ? 1 : 0;
    else if (dc == 1 && !d1) df = 2;
    else if (dc == -1 && d1) df = 3;
    else if (dc == -1 && !d1) { if (op) return 0; df = 2; op = 1; }   /* src - C * Cd */
    else return 0;                                     /* 1 + C on the destination */
    *direct = (df == 0 && op == 0);
    *dkey = df | (op << 2);
    return 1;
}

/* the rectangle x0..x1 x y0..y1 (exclusive ends) drawn into t: grows its dirty rectangle and that rectangle's blocks */
static void target_mark(ftarget *t, int x0, int y0, int x1, int y1)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    if (x1 <= x0 || y1 <= y0) return;
    if (x0 >= t->rx0 && y0 >= t->ry0 && x1 <= t->rx1 && y1 <= t->ry1) return;   /* inside already */
    if (x0 < t->rx0) t->rx0 = x0;
    if (y0 < t->ry0) t->ry0 = y0;
    if (x1 > t->rx1) t->rx1 = x1;
    if (y1 > t->ry1) t->ry1 = y1;
    gs_rect_blocks(t->psm, t->bp, t->bw, (u32)t->rx0, (u32)t->ry0, (u32)t->rx1 - 1, (u32)t->ry1 - 1, &t->dlo, &t->dhi);
}

static void put_vert(fvert *o, const gs_vertex *v, const gs_vertex *cv, const fast_state *s, float zscale, u32 zmax)
{
    u32 z = v->z > zmax ? zmax : v->z;
    o->x = (float)v->x / 16.0f + 0.5f; o->y = (float)v->y / 16.0f + 0.5f;
    o->z = (float)z * zscale;
    o->r = cv->r; o->g = cv->g; o->b = cv->b; o->a = cv->a;
    o->f = v->f;
    if (s->fst) { o->s = (float)v->u / 16.0f; o->t = (float)v->v / 16.0f; o->q = 1.0f; }
    else { o->s = v->s; o->t = v->t; o->q = v->q; }
    memset(o->sp0, 0, sizeof o->sp0); memset(o->sp1, 0, sizeof o->sp1);
}

static unsigned last_epoch = ~0u;   /* resolve's cache: the previous state, resolved in this epoch */
u32 gs_fast_state_tag;               /* gs_draw.c: the gs_state_gen the state passed next was built from (0: unknown) */
static unsigned st_serial = 1;       /* changes whenever resolve's cached state (last_st) is replaced */
static unsigned cur_serial;          /* the batch's state is last_st of that serial (0: not known to be) */
static int resolve_hit;              /* the last resolve returned last_st itself */

/* The GS state as the fast renderer's batch state: 1 resolved into *out, 0 the exact path must draw it, 2 nothing
 * is drawn (depth test NEVER, scissor empty) */
static int prog_on = 1;   /* DOTR_FAST_PROG=0: those blends go to the exact path as before */

static bstate res_st;                /* resolve's result: the state of the last primitive resolved (serial st_serial) */
static int resolve(const fast_state *s, u32 tlo, u32 thi, const bstate **out)
{
    bstate st;
    int ks_mode = 0, dkey = 0, direct = 0, fb16, need_h, i, prog = 0;
    UINT8 wmask = 15;
    ftex *t = NULL;
    static fast_state last_s;       /* the previous primitive's state, resolved into last_st in epoch last_epoch */
    static u32 last_tag;
    resolve_hit = 0;
    if (nr_pending()) nr_flush();          /* native shapes queued before this primitive */
    if (last_epoch == fast_epoch &&
        ((gs_fast_state_tag && gs_fast_state_tag == last_tag) || !memcmp(s, &last_s, sizeof *s))) {   /* the same state */
        *out = &res_st;   /* no copy: tens of thousands of primitives a picture share one state */
        resolve_hit = 1;
        return 1;
    }
    /* what it cannot draw: the exact path */
    if (s->date) EXACT(R_DATE);
    if (s->scanmsk >= 2) EXACT(R_SCANMSK);
    if (s->fbw == 0) EXACT(R_OTHER);
    if (s->ate && s->atst != 1 && s->afail != 0) EXACT(R_AFAIL);
    if (s->fpsm != PSMCT32 && s->fpsm != PSMCT24 && s->fpsm != PSMCT16 && s->fpsm != PSMCT16S) EXACT(R_FPSM);
    if (s->zte && s->ztst == 0) return 2;              /* depth test NEVER: nothing drawn */
    if (s->tme && s->mxl) EXACT(R_MIP);
    if (s->tme && ((s->wms >= 2 && (u32)(s->wms == 2 ? s->maxu : (s->minu | s->maxu)) >= (1u << s->tw)) ||
                   (s->wmt >= 2 && (u32)(s->wmt == 2 ? s->maxv : (s->minv | s->maxv)) >= (1u << s->th)))) EXACT(R_REGION);
    fb16 = s->fpsm == PSMCT16 || s->fpsm == PSMCT16S;
    {   /* frame mask: whole channels only (on a 16-bit buffer: each 5-bit field and the alpha bit, as the GS takes
         * FBMSK's bits 3-7, 11-15, 19-23 and 31 there) */
        u32 m = s->fbmsk;
        if (s->fpsm == PSMCT24) m |= 0xFF000000u;
        if (fb16) {
            static const u32 field[4] = { 0xF8u, 0xF800u, 0xF80000u, 0x80000000u };
            for (i = 0; i < 4; i++) {
                u32 f = m & field[i];
                if (f == field[i]) wmask &= (UINT8)~(1u << i);
                else if (f) EXACT(R_FBMSK);
            }
        } else {
            for (i = 0; i < 4; i++) {
                u32 c = (m >> (i * 8)) & 0xFF;
                if (c == 0xFF) wmask &= (UINT8)~(1u << i);
                else if (c != 0) EXACT(R_FBMSK);
            }
        }
    }
    if (s->abe) {
        if (!s->colclamp) EXACT(R_CLAMP);
        if (!blend_split(s, &ks_mode, &dkey, &direct)) {
            if (!prog_on) EXACT(R_BLEND);
            prog = 1;   /* the shader blends, from a copy of the target */
        } else if (s->pabe && !(direct || ((dkey & 3) >= 2 && (dkey >> 2) == 0))) {
            if (!prog_on) EXACT(R_PABE);
            prog = 1;
        }
    }
    /* the targets: as high as the scissor reaches */
    need_h = s->scy1 + 1;
    memset(&st, 0, sizeof st);
    {
        int zwrite = s->zte && !s->zmsk;
        int zt_used = s->zte && (s->ztst >= 2 || zwrite);
        ftarget *ct, *zt = NULL;
        if (zt_used) {   /* colour and depth the same size: the taller of the two */
            for (i = 0; i < NT; i++)
                if (tg[i].used && ((!tg[i].depth && tg[i].bp == s->fbp && tg[i].bw == s->fbw && tg[i].psm == s->fpsm) ||
                                   (tg[i].depth && tg[i].bp == s->zbp && tg[i].bw == s->fbw && tg[i].psm == s->zpsm)) &&
                    tg[i].h > need_h) need_h = tg[i].h;
        }
        if (s->tme) {   /* a render target with the texture's layout and format: sampled directly (below) */
            int k;
            for (k = 0; k < NT; k++) {
                ftarget *r = &tg[k];
                u32 rw, rh;
                if (!r->used || r->depth || !r->valid || r->bp != s->tbp || r->bw != s->tbw || r->psm != s->tpsm) continue;
                if (r->stale) break;   /* GS memory under it changed: decoded from memory */
                if (s->tpsm != PSMCT32 && s->tpsm != PSMCT24 && s->tpsm != PSMCT16 && s->tpsm != PSMCT16S) break;
                if (r->bp == s->fbp && r->bw == s->fbw && r->psm == s->fpsm) break;   /* drawing into itself: decoded */
                rw = s->wms == 2 ? (u32)(s->maxu > s->minu ? s->maxu : s->minu) + 1 : s->wms == 3 ? (u32)(s->minu | s->maxu) + 1 : 1u << s->tw;
                rh = s->wmt == 2 ? (u32)(s->maxv > s->minv ? s->maxv : s->minv) + 1 : s->wmt == 3 ? (u32)(s->minv | s->maxv) + 1 : 1u << s->th;
                if (rw > (u32)r->w || rh > (u32)r->h) break;   /* reaches past it: GS memory beyond, decoded */
                st.tt = r;
                break;
            }
            if (!st.tt) {
                t = texture_get(s, tlo, thi);
                if (!t) return 0;
            }
        }
        ct = target_get(0, s->fbp, s->fbw, s->fpsm, need_h);
        if (!ct) return 0;
        if (zt_used) {
            zt = target_get(1, s->zbp, s->fbw, s->zpsm, ct->h);
            if (!zt || zt->h != ct->h) {   /* the colour target grew past it: again, both as high */
                ct = target_get(0, s->fbp, s->fbw, s->fpsm, zt ? zt->h : need_h);
                if (!ct || !zt || zt->h != ct->h) return 0;
            }
        }
        if (st.tt && !st.tt->used) return 0;   /* freed by the targets' set-up (another view of its memory) */
        if (t && !t->used) {   /* dropped by a target written back over it: decoded again */
            t = texture_get(s, tlo, thi);
            if (!t) return 0;
        }
        st.ct = ct; st.zt = zt;
        st.depth = zt ? ((s->ztst >= 2 ? s->ztst : 1) | (zwrite ? 4 : 0)) : 0;
    }
    st.t = t;
    st.cb.rt_w = (float)st.ct->w; st.cb.rt_h = (float)st.ct->h;
    st.cb.flags = (s->tme ? F_TME : 0) | (s->fst ? F_FST : 0) | (s->fge ? F_FGE : 0) |
                  ((s->ate && s->atst != 1) ? F_ATE : 0) | (s->abe ? F_ABE : 0) | (s->tcc ? F_TCC : 0) |
                  (s->mmag ? F_LIN : 0) | (s->fba ? F_FBA : 0) | (fb16 ? F_FB16 : 0) | (s->dthe ? F_DTHE : 0) |
                  ((s->abe && s->pabe) ? F_PABE : 0) | (direct ? F_DIRECT : 0) |
                  ((s->abe && !direct) ? F_DITHER_SRC : 0) | ((s->abe && !direct && (dkey >> 2) == 2) ? F_REVSUB : 0);
    st.cb.tfx = (s32)s->tfx; st.cb.tw = (s32)s->tw; st.cb.th = (s32)s->th; st.cb.wms = s->wms; st.cb.wmt = s->wmt;
    st.cb.minu = s->minu; st.cb.maxu = s->maxu; st.cb.minv = s->minv; st.cb.maxv = s->maxv;
    st.cb.atst = s->atst; st.cb.aref = s->aref;
    st.cb.fogcol = s->fogr | (s->fogg << 8) | (s->fogb << 16);
    st.cb.dimx_lo = s->dimx_lo; st.cb.dimx_hi = s->dimx_hi;
    st.cb.blend_c = s->c; st.cb.fix = s->fix; st.cb.ks_mode = ks_mode;
    st.cb.pabe_one = (dkey & 3) == 3;
    st.cb.dfactor = (s->abe && !direct) ? (dkey & 3) : 0;
    if (st.tt) { st.cb.rtex = s->tpsm; st.cb.ta0 = s->ta0; st.cb.ta1 = s->ta1; st.cb.aem = s->aem; }   /* the hardware blend (none: as a factor of 0) */
    st.cb.bop = (s->abe && !direct) ? (dkey >> 2) : 0;
    if (!s->tme) { st.cb.tfx = 0; st.cb.tw = st.cb.th = 0; st.cb.wms = st.cb.wmt = 0; st.cb.minu = st.cb.maxu = st.cb.minv = st.cb.maxv = 0; }
    st.blend = (s->abe && !direct) ? (dkey | 16) : 0;
    st.blend |= wmask << 5;
    st.wmask = wmask;
    if (prog) {   /* no hardware blend: the shader writes the blended value */
        st.prog = 1;
        st.blend = wmask << 5;
        st.cb.flags = (st.cb.flags & ~(F_DIRECT | F_DITHER_SRC | F_REVSUB)) | F_PROG;
        st.cb.prog = (u32)(s->a | s->b << 2 | s->c << 4 | s->d << 6) | (s->fpsm == PSMCT24 ? 256u : 0u);
        st.cb.ks_mode = 0; st.cb.dfactor = 0; st.cb.bop = 0; st.cb.pabe_one = 0;
    }
    {   /* GS scissor (inclusive) as a rectangle, within the target */
        int x1 = s->scx1 + 1, y1 = s->scy1 + 1;
        if (x1 > st.ct->w) x1 = st.ct->w;
        if (y1 > st.ct->h) y1 = st.ct->h;
        st.sc.left = s->scx0; st.sc.top = s->scy0; st.sc.right = x1; st.sc.bottom = y1;
        if (st.sc.right <= st.sc.left || st.sc.bottom <= st.sc.top) return 2;   /* nothing inside */
    }
    last_s = *s; res_st = st; last_epoch = fast_epoch; last_tag = gs_fast_state_tag; st_serial++;
    *out = &res_st;
    return 1;
}

/* drawing over GS memory written since the target was loaded (pixels x0..x1, y0..y1 inclusive): written back and
 * loaded again first */
static void stale_fix(const bstate *st, int x0_, int y0_, int x1_, int y1_)
{
    int r;
    if (!st->ct->stale && !(st->zt && st->zt->stale)) return;
    for (r = 0; r < 2; r++) {
        ftarget *t = r ? st->zt : st->ct;
        u32 blo, bhi;
        int x0 = x0_, y0 = y0_, x1 = x1_, y1 = y1_;
        if (!t || !t->stale) continue;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 >= t->w) x1 = t->w - 1;
        if (y1 >= t->h) y1 = t->h - 1;
        if (x1 < x0 || y1 < y0) continue;
        gs_rect_blocks(t->psm, t->bp, t->bw, (u32)x0, (u32)y0, (u32)x1, (u32)y1, &blo, &bhi);
        if (bhi < t->slo || blo > t->shi) continue;
        why = "drawn over GS memory written since it was loaded";
        target_store(t);
        target_load(t);   /* epoch moved: the cached state stays usable (same targets), the next primitive re-checks */
    }
}

/* F_PROG: what the queued draws made of the target, copied under the box x0..x1, y0..y1 (pixels, inclusive) for the
 * shader to blend with; 0 when no copy can be made (the caller sends the primitive to the exact path) */
static int prog_copy(ftarget *t, int x0, int y0, int x1, int y1)
{
    D3D11_BOX b;
    if (!t->copy) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(t->tex, &d);
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE; d.CPUAccessFlags = 0; d.MiscFlags = 0; d.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t->copy))) return 0;
        if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t->copy, NULL, &t->copy_srv))) {
            RELEASE(t->copy, ID3D11Texture2D);
            return 0;
        }
    }
    flush_batch();   /* the copy holds everything drawn before */
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= t->w) x1 = t->w - 1;
    if (y1 >= t->h) y1 = t->h - 1;
    if (x1 < x0 || y1 < y0) return 1;
    b.left = (UINT)x0; b.top = (UINT)y0; b.right = (UINT)x1 + 1; b.bottom = (UINT)y1 + 1; b.front = 0; b.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)t->copy, 0, (UINT)x0, (UINT)y0, 0,
                                              (ID3D11Resource *)t->tex, 0, &b);
    n_prog++;
    return 1;
}

int gs_fast_prim(const fast_state *s, const gs_vertex *v, int type, const gpu_prim *gp, u32 tlo, u32 thi)
{
    const bstate *sp;
    int i, rr;
    if (!gs_fast_on) return 0;
    rr = resolve(s, tlo, thi, &sp);
    if (rr != 1) return rr == 2;
    if (sp->ct->stale || (sp->zt && sp->zt->stale)) {   /* drawing over GS memory written since the target was loaded */
        int k, nv = type == 6 ? 2 : 3;
        s32 mnx = v[0].x, mxx = v[0].x, mny = v[0].y, mxy = v[0].y;
        for (k = 1; k < nv; k++) {
            if (v[k].x < mnx) mnx = v[k].x;
            if (v[k].x > mxx) mxx = v[k].x;
            if (v[k].y < mny) mny = v[k].y;
            if (v[k].y > mxy) mxy = v[k].y;
        }
        stale_fix(sp, mnx >> 4, mny >> 4, (mxx + 15) >> 4, (mxy + 15) >> 4);
    }
    if (sp->prog) {   /* its own draw, over a copy of the target under its box */
        int k, nv = type == 6 ? 2 : 3;
        s32 mnx = v[0].x, mxx = v[0].x, mny = v[0].y, mxy = v[0].y;
        for (k = 1; k < nv; k++) {
            if (v[k].x < mnx) mnx = v[k].x;
            if (v[k].x > mxx) mxx = v[k].x;
            if (v[k].y < mny) mny = v[k].y;
            if (v[k].y > mxy) mxy = v[k].y;
        }
        if (!prog_copy(sp->ct, mnx >> 4, mny >> 4, (mxx + 15) >> 4, (mxy + 15) >> 4)) return 0;
    }
    /* the batch goes on while the state is the same: known without comparing when both are resolve's cached state */
    if (nvq && (nvq + 6 > VB_VERTS || (cur_serial != st_serial && memcmp(sp, &cur, sizeof cur) != 0))) {
        flush_batch();
        if (last_epoch != fast_epoch) { last_epoch = ~0u; return gs_fast_prim(s, v, type, gp, tlo, thi); }   /* never, but safe */
    }
    if (cur_serial != st_serial) { cur = *sp; cur_serial = st_serial; }   /* cur holds res_st of that serial already */
    {
        float zs = zscale_of(s->zpsm);
        u32 zm = zmax_of(s->zpsm);
        fvert *o = vq + nvq;
        if (type == 6) {   /* a sprite: two triangles; colour, z and fog of the second vertex */
            gs_vertex c0 = v[1], c1 = v[1], c2 = v[1], c3 = v[1];
            c0.x = v[0].x; c0.y = v[0].y; c0.s = v[0].s; c0.t = v[0].t; c0.u = v[0].u; c0.v = v[0].v;
            c1.y = v[0].y; c1.t = v[0].t; c1.v = v[0].v;               /* (x1, y0) */
            c2.x = v[0].x; c2.s = v[0].s; c2.u = v[0].u;               /* (x0, y1) */
            if (!s->fst) { c0.q = v[0].q; c1.q = v[0].q; c2.q = v[0].q; }   /* q from where the s, t come from */
            put_vert(&o[0], &c0, &c0, s, zs, zm); put_vert(&o[1], &c1, &c1, s, zs, zm); put_vert(&o[2], &c2, &c2, s, zs, zm);
            put_vert(&o[3], &c1, &c1, s, zs, zm); put_vert(&o[4], &c3, &c3, s, zs, zm); put_vert(&o[5], &c2, &c2, s, zs, zm);
            for (i = 0; i < 6; i++) {   /* sprite_rows' texture set-up: the shader works out u v as it does */
                o[i].sp0[0] = (float)gp->spx0; o[i].sp0[1] = gp->stx0; o[i].sp0[2] = gp->sdu; o[i].sp0[3] = (float)gp->sy0;
                o[i].sp1[0] = (float)gp->sy1; o[i].sp1[1] = gp->st0; o[i].sp1[2] = gp->st1; o[i].sp1[3] = 1.0f;
            }
            nvq += 6;
        } else {           /* a triangle; flat shading takes the last vertex's colour */
            for (i = 0; i < 3; i++) put_vert(&o[i], &v[i], s->iip ? &v[i] : &v[2], s, zs, zm);
            nvq += 3;
        }
    }
    sp->ct->dirty = 1;
    if (sp->zt && (sp->depth & 4)) sp->zt->dirty = 1;
    {   /* the primitive's box in pixels, within the scissor: what the targets now hold newer than GS memory */
        int k, nv = type == 6 ? 2 : 3;
        s32 mnx = v[0].x, mxx = v[0].x, mny = v[0].y, mxy = v[0].y;
        int x0, y0, x1, y1;
        for (k = 1; k < nv; k++) {
            if (v[k].x < mnx) mnx = v[k].x;
            if (v[k].x > mxx) mxx = v[k].x;
            if (v[k].y < mny) mny = v[k].y;
            if (v[k].y > mxy) mxy = v[k].y;
        }
        x0 = mnx >> 4; y0 = mny >> 4; x1 = ((mxx + 15) >> 4) + 1; y1 = ((mxy + 15) >> 4) + 1;
        if (x0 < (int)sp->sc.left) x0 = (int)sp->sc.left;
        if (y0 < (int)sp->sc.top) y0 = (int)sp->sc.top;
        if (x1 > (int)sp->sc.right) x1 = (int)sp->sc.right;
        if (y1 > (int)sp->sc.bottom) y1 = (int)sp->sc.bottom;
        target_mark(sp->ct, x0, y0, x1, y1);
        if (sp->zt && (sp->depth & 4)) target_mark(sp->zt, x0, y0, x1, y1);
    }
    n_fast++;
    if (sp->prog) flush_batch();   /* the next one blends over this one's result */
    return 1;
}

/* A run of triangles in one state (gs_draw.c gs_draw_tri_run: one GIF run of a strip, fan or list): v the run's
 * vertices, idx three indices per triangle into v. Each vertex is converted once (a strip's vertex belongs to three
 * triangles) and the state is resolved once. The same vertices in the same order and the same dirty rectangle as
 * one gs_fast_prim per triangle, so the same pictures. 1: all queued (or nothing to draw); 0: the caller draws them
 * one at a time (the exact path, a programmable blend, a stale target, a run too long for the vertex buffer). */
#define FT_MAXV 2048
int gs_fast_tris(const fast_state *s, const gs_vertex *v, int nv, const u16 *idx, int ntri, u32 tlo, u32 thi)
{
    static fvert cv[FT_MAXV];
    const bstate *sp;
    int rr, k, i;
    if (!gs_fast_on) return 0;
    if (ntri <= 0) return 1;
    if (3 * ntri > VB_VERTS - 6 || nv > FT_MAXV) return 0;
    rr = resolve(s, tlo, thi, &sp);
    if (rr == 2) return 1;   /* nothing of it can be drawn (as gs_fast_prim reports each) */
    if (rr != 1) return 0;
    if (sp->prog || sp->ct->stale || (sp->zt && sp->zt->stale)) return 0;
    if (nvq && (nvq + 3 * ntri > VB_VERTS || (cur_serial != st_serial && memcmp(sp, &cur, sizeof cur) != 0))) {
        flush_batch();
        if (last_epoch != fast_epoch) return 0;
    }
    if (cur_serial != st_serial) { cur = *sp; cur_serial = st_serial; }
    {
        float zs = zscale_of(s->zpsm);
        u32 zm = zmax_of(s->zpsm);
        s32 mnx = 0x7FFFFFFF, mxx = -0x7FFFFFFF, mny = 0x7FFFFFFF, mxy = -0x7FFFFFFF;
        fvert *o = vq + nvq;
        for (i = 0; i < nv; i++) put_vert(&cv[i], &v[i], &v[i], s, zs, zm);
        for (k = 0; k < ntri; k++, o += 3) {
            const u16 *t = idx + 3 * k;
            for (i = 0; i < 3; i++) {
                const gs_vertex *w = &v[t[i]];
                o[i] = cv[t[i]];
                if (w->x < mnx) mnx = w->x;
                if (w->x > mxx) mxx = w->x;
                if (w->y < mny) mny = w->y;
                if (w->y > mxy) mxy = w->y;
            }
            if (!s->iip) {   /* flat shading: the last vertex's colour */
                const fvert *c = &cv[t[2]];
                o[0].r = o[1].r = c->r; o[0].g = o[1].g = c->g; o[0].b = o[1].b = c->b; o[0].a = o[1].a = c->a;
            }
        }
        nvq += 3 * ntri;
        sp->ct->dirty = 1;
        if (sp->zt && (sp->depth & 4)) sp->zt->dirty = 1;
        {   /* the union of the triangles' boxes, as gs_fast_prim marks them one by one */
            int x0 = mnx >> 4, y0 = mny >> 4, x1 = ((mxx + 15) >> 4) + 1, y1 = ((mxy + 15) >> 4) + 1;
            if (x0 < (int)sp->sc.left) x0 = (int)sp->sc.left;
            if (y0 < (int)sp->sc.top) y0 = (int)sp->sc.top;
            if (x1 > (int)sp->sc.right) x1 = (int)sp->sc.right;
            if (y1 > (int)sp->sc.bottom) y1 = (int)sp->sc.bottom;
            target_mark(sp->ct, x0, y0, x1, y1);
            if (sp->zt && (sp->depth & 4)) target_mark(sp->zt, x0, y0, x1, y1);
        }
    }
    n_fast += (unsigned long long)ntri;
    return 1;
}

/* ---- the pixels of lines and points ------------------------------------------------------------------------- */

/* gs_draw.c walks a line or point as the exact renderer does (draw_line / draw_point) and hands each pixel here: one
 * vertex of a point list (a 1x1 square around the pixel's centre covers that pixel only), with the sprite set-up a
 * 1x1 sprite there had (texture coordinate the pixel's own). The state is resolved once per line, not per pixel:
 * lines were ~220,000 single-pixel sprites a picture in some battle animations (silk, webs), each checked as a
 * primitive and sent as two triangles (6 vertices), 80 ms of CPU time and 100 MB of vertices a picture. */
static bstate px_st;
static int px_on, px_x0, px_y0, px_x1, px_y1;
static u32 px_zmax;
static float px_zscale;
static unsigned px_n;

/* 1: the pixels can follow (or nothing will be drawn); 0: the exact path must draw the whole primitive.
 * bx0..by1: a box (pixels, inclusive) around every pixel the walk can give */
int gs_fast_pix_begin(const fast_state *s, u32 tlo, u32 thi, int bx0, int by0, int bx1, int by1)
{
    bstate st;
    const bstate *sp;
    int rr;
    px_on = 0;
    if (!gs_fast_on) return 0;
    rr = resolve(s, tlo, thi, &sp);
    if (rr != 1) return rr == 2;
    st = *sp;
    stale_fix(&st, bx0, by0, bx1, by1);
    if (st.prog && (prog_on == 2 || !prog_copy(st.ct, bx0, by0, bx1, by1))) return 0;   /* a line's pixels do not overlap: one copy */
    st.pts = 1;
    if (nvq && memcmp(&st, &cur, sizeof st) != 0) flush_batch();
    cur = st;
    cur_serial = 0;
    px_st = st;
    px_zmax = zmax_of(s->zpsm); px_zscale = zscale_of(s->zpsm);
    px_x0 = px_y0 = 0x7FFFFFFF; px_x1 = px_y1 = -0x7FFFFFFF;
    px_n = 0;
    px_on = 1;
    return 1;
}

void gs_fast_pix(int x, int y, int r, int g, int b, int a, u32 z, int f, float u, float v)
{
    fvert *o;
    if (!px_on) return;
    if (nvq + 1 > VB_VERTS) { flush_batch(); cur = px_st; }
    o = vq + nvq++;
    o->x = (float)x + 0.5f; o->y = (float)y + 0.5f;
    o->z = (float)(z > px_zmax ? px_zmax : z) * px_zscale;
    o->r = (float)r; o->g = (float)g; o->b = (float)b; o->a = (float)a; o->f = (float)f;
    o->s = 0.0f; o->t = 0.0f; o->q = 1.0f;
    o->sp0[0] = (float)x; o->sp0[1] = u * 16.0f; o->sp0[2] = 0.0f; o->sp0[3] = 0.0f;
    o->sp1[0] = 0.0f; o->sp1[1] = v * 16.0f; o->sp1[2] = v * 16.0f; o->sp1[3] = 1.0f;
    if (x < px_x0) px_x0 = x;
    if (x > px_x1) px_x1 = x;
    if (y < px_y0) px_y0 = y;
    if (y > px_y1) px_y1 = y;
    px_n++;
}

void gs_fast_pix_end(void)
{
    if (!px_on) return;
    px_on = 0;
    if (!px_n) return;
    px_st.ct->dirty = 1;
    if (px_st.zt && (px_st.depth & 4)) px_st.zt->dirty = 1;
    {
        int x0 = px_x0, y0 = px_y0, x1 = px_x1 + 1, y1 = px_y1 + 1;
        if (x0 < (int)px_st.sc.left) x0 = (int)px_st.sc.left;
        if (y0 < (int)px_st.sc.top) y0 = (int)px_st.sc.top;
        if (x1 > (int)px_st.sc.right) x1 = (int)px_st.sc.right;
        if (y1 > (int)px_st.sc.bottom) y1 = (int)px_st.sc.bottom;
        target_mark(px_st.ct, x0, y0, x1, y1);
        if (px_st.zt && (px_st.depth & 4)) target_mark(px_st.zt, x0, y0, x1, y1);
    }
    n_fast += px_n;
    if (px_st.prog) flush_batch();
}

/* ---- the native renderer, into the same targets ----------------------------------------------------------------- */

static ftarget *nt_c, *nt_z;

int gs_fast_native_begin(const fast_state *s, int depth, nr_target *t, float *zscale, u32 *zmax)
{
    static u32 k[8];
    static unsigned epoch = ~0u;
    u32 n[8] = { s->fbp, s->fbw, s->fpsm, depth ? s->zbp : 0, depth ? s->zpsm : 0, (u32)depth, (u32)s->scy1, 1 };
    if (!gs_fast_on || s->fbw == 0) return 0;
    if (nvq) flush_batch();                        /* what was queued before this shape */
    if (epoch != fast_epoch || memcmp(k, n, sizeof k) || !nt_c || !nt_c->valid) {
        int h = s->scy1 + 1;
        nr_flush();                                /* setting targets up may write one back */
        nt_z = NULL;
        nt_c = target_get(0, s->fbp, s->fbw, s->fpsm, h);
        if (nt_c && depth) {
            nt_z = target_get(1, s->zbp, s->fbw, s->zpsm, nt_c->h);
            if (nt_z && nt_z->h != nt_c->h) nt_c = target_get(0, s->fbp, s->fbw, s->fpsm, nt_z->h);
            if (!nt_c || !nt_z || nt_z->h != nt_c->h || !nt_z->used) { nt_c = NULL; return 0; }
        }
        if (!nt_c || !nt_c->used) { nt_c = NULL; return 0; }
        memcpy(k, n, sizeof k);
        epoch = fast_epoch;
    }
    if (nt_c->stale || (nt_z && nt_z->stale)) return 0;
    memset(t, 0, sizeof *t);
    t->color = nt_c->rtv; t->depth = nt_z ? nt_z->dsv : NULL; t->w = nt_c->w; t->h = nt_c->h;
    t->offset = 16.0f; t->scale = 271.0f;          /* fast_draw.hlsl KLO, KDEN */
    *zscale = zscale_of(s->zpsm); *zmax = zmax_of(s->zpsm);
    return 1;
}

/* The texture is a render target with its layout and format (resolve's test, but for the texels used): into st, to be sampled
 * directly. box: the texels used. 1 yes (with st NULL: only asked), 0 no. */
int gs_fast_native_source(const fast_state *s, const u32 *box, nr_state *st)
{
    int k;
    for (k = 0; k < NT; k++) {
        ftarget *r = &tg[k];
        if (!r->used || r->depth || !r->valid || r->bp != s->tbp || r->bw != s->tbw || r->psm != s->tpsm) continue;
        if ((s->tpsm != PSMCT32 && s->tpsm != PSMCT24 && s->tpsm != PSMCT16 && s->tpsm != PSMCT16S)) return 0;
        if (r->bp == s->fbp && r->bw == s->fbw && r->psm == s->fpsm) return 0;
        if (box[0] + 1 >= (u32)r->w || box[1] + 1 >= (u32)r->h || box[2] > (u32)r->w + 1 || box[3] > (u32)r->h + 1) return 0;
        /* (box: the corners' own texels, which the far edges lie on but do not sample, and one more each way) */
        if (r->stale) {   /* GS memory under it was written: only beside what is used? */
            u32 lo, hi;
            gs_rect_blocks(r->psm, r->bp, r->bw, box[0], box[1], box[2] < (u32)r->w ? box[2] : (u32)r->w - 1,
                           box[3] < (u32)r->h ? box[3] : (u32)r->h - 1, &lo, &hi);
            if (!(hi < r->slo || lo > r->shi)) return 0;
        }
        if (st) {
            st->image = r->srv; st->image_offset = 16.0f; st->image_scale = 271.0f;
            st->image_five_bit = s->tpsm == PSMCT16 || s->tpsm == PSMCT16S;
            st->image_alpha = s->tpsm == PSMCT32 ? NR_IMAGE_ALPHA : st->image_five_bit ? NR_IMAGE_ALPHA_BIT : NR_IMAGE_ALPHA_NONE;
            st->image_a0 = (int32_t)s->ta0; st->image_a1 = (int32_t)s->ta1; st->image_black0 = (int32_t)s->aem;
        }
        return 1;
    }
    return 0;
}

void gs_fast_native_mark(int x0, int y0, int x1, int y1, int depth_write)
{
    nt_c->dirty = 1;
    target_mark(nt_c, x0, y0, x1, y1);
    if (nt_z && depth_write) { nt_z->dirty = 1; target_mark(nt_z, x0, y0, x1, y1); }
}

/* 1 when a target holds pixels for one of those blocks that GS memory lacks: exactly the blocks its drawn rectangle is in */
int gs_fast_holds_newer(const u16 *blk, int n)
{
    static struct { u32 bp, bw, psm; int rx0, ry0, rx1, ry1; u8 in[2048]; } m[NT];
    static u16 list[16384];
    int i, k;
    for (i = 0; i < NT; i++) {
        const ftarget *t = &tg[i];
        if (!t->used || !t->dirty || t->rx1 <= t->rx0 || t->ry1 <= t->ry0) continue;
        for (k = 0; k < n && (blk[k] < t->dlo || blk[k] > t->dhi); k++) ;
        if (k == n) continue;
        if (m[i].bp != t->bp || m[i].bw != t->bw || m[i].psm != t->psm || m[i].rx0 != t->rx0 || m[i].ry0 != t->ry0 ||
            m[i].rx1 != t->rx1 || m[i].ry1 != t->ry1) {
            int nl = gs_rect_blocklist(t->psm, t->bp, t->bw, (u32)t->rx0, (u32)t->ry0, (u32)t->rx1 - 1, (u32)t->ry1 - 1, 0, list, 16384);
            if (nl < 0) return 1;
            m[i].bp = t->bp; m[i].bw = t->bw; m[i].psm = t->psm;
            m[i].rx0 = t->rx0; m[i].ry0 = t->ry0; m[i].rx1 = t->rx1; m[i].ry1 = t->ry1;
            memset(m[i].in, 0, sizeof m[i].in);
            while (nl--) m[i].in[list[nl] >> 3] |= (u8)(1 << (list[nl] & 7));
        }
        for (; k < n; k++) if (m[i].in[blk[k] >> 3] & 1 << (blk[k] & 7)) return 1;
    }
    return 0;
}

/* ---- GS memory used by others ---------------------------------------------------------------------------------- */

void gs_fast_mem_read(u32 lo, u32 hi)
{
    int i;
    if (!gs_fast_on) return;
    nr_flush();
    why = "something reads GS memory";
    for (i = 0; i < NT; i++)
        if (tg[i].used && tg[i].dirty && !(tg[i].dhi < lo || tg[i].dlo > hi)) target_store(&tg[i]);
}

void gs_fast_mem_write(u32 lo, u32 hi)
{
    int i;
    if (!gs_fast_on) return;
    why = "something writes GS memory";
    fast_epoch++;
    if (TRACE_ON)
        for (i = 0; i < NT; i++)
            if (tg[i].used && !(tg[i].hi < lo || tg[i].lo > hi))
                hw_log(2, "fast: GS memory %u-%u written over target %u/%u psm %02x (%s)", lo, hi, tg[i].bp, tg[i].bw, tg[i].psm, gs_fast_writer);
    for (i = 0; i < NT; i++) {
        ftarget *t = &tg[i];
        if (!t->used || t->hi < lo || t->lo > hi) continue;
        if (t->valid && !(t->dirty && !(t->dhi < lo || t->dlo > hi))) {
            /* not over what it drew: its copy there is out of date, which matters only if it draws there (it
             * reloads then) - texture uploads into memory a buffer's assumed height reaches */
            if (!t->stale) { t->slo = lo; t->shi = hi; } else { if (lo < t->slo) t->slo = lo; if (hi > t->shi) t->shi = hi; }
            t->stale = 1;
            continue;
        }
        nr_flush();
        target_store(t);
        t->valid = 0;
    }
    for (i = 0; i < NX; i++)
        if (tx[i].used && !(tx[i].hi < lo || tx[i].lo > hi)) tx[i].used = 0;
}

void gs_fast_mem_reset(void)
{
    int i;
    if (!gs_fast_on) return;
    nr_flush();
    fast_epoch++;
    nvq = 0;
    for (i = 0; i < NT; i++) if (tg[i].used) { tg[i].valid = 0; tg[i].dirty = 0; }
    for (i = 0; i < NX; i++) tx[i].used = 0;
}

/* ---- set-up ---------------------------------------------------------------------------------------------------- */

void gs_fast_shutdown(void)
{
    int i;
    nr_shutdown();
    for (i = 0; i < NT; i++) target_free(&tg[i]);
    for (i = 0; i < NX; i++) {
        RELEASE(tx[i].srv, ID3D11ShaderResourceView); RELEASE(tx[i].uav, ID3D11UnorderedAccessView);
        RELEASE(tx[i].tex, ID3D11Texture2D);
        tx[i].used = 0;
    }
    for (i = 0; i < (int)(sizeof bs / sizeof bs[0]); i++) RELEASE(bs[i], ID3D11BlendState);
    for (i = 0; i < 8; i++) RELEASE(dss[i], ID3D11DepthStencilState);
    RELEASE(vs_draw, ID3D11VertexShader); RELEASE(vs_full, ID3D11VertexShader);
    RELEASE(ps_draw, ID3D11PixelShader); RELEASE(ps_zload, ID3D11PixelShader);
    RELEASE(cs_load, ID3D11ComputeShader); RELEASE(cs_store, ID3D11ComputeShader);
    RELEASE(cs_zstore, ID3D11ComputeShader); RELEASE(cs_tex, ID3D11ComputeShader);
    RELEASE(layout, ID3D11InputLayout); RELEASE(vbuf, ID3D11Buffer); RELEASE(cb_draw, ID3D11Buffer);
    RELEASE(cb_conv, ID3D11Buffer); RELEASE(rs, ID3D11RasterizerState); RELEASE(ds_zload, ID3D11DepthStencilState);
    free(vq); vq = NULL; nvq = 0; vb_pos = 0;
    gs_fast_on = 0;
}

static ID3D11Buffer *buffer(UINT bytes, UINT bind)
{
    D3D11_BUFFER_DESC d;
    ID3D11Buffer *b = NULL;
    memset(&d, 0, sizeof d);
    d.ByteWidth = bytes; d.BindFlags = bind; d.Usage = D3D11_USAGE_DYNAMIC; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateBuffer(dev, &d, NULL, &b))) return NULL;
    return b;
}

int gs_fast_init(void)
{
    static const D3D11_INPUT_ELEMENT_DESC el[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "FOG", 0, DXGI_FORMAT_R32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "SPRITE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 44, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "SPRITE", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 60, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    {
        const char *e = getenv("DOTR_FAST_PROG");
        prog_on = e ? atoi(e) : 1;   /* (2: not for the pixels of lines and points) */
    }
    void *d, *c, *mu, *ms, *cs;
    if (gs_fast_on) return 1;
    if (!gs_gpu_on) return 0;
    gs_gpu_internals(&d, &c, &mu, &ms, &cs);
    dev = (ID3D11Device *)d; ctx = (ID3D11DeviceContext *)c;
    mem_uav = (ID3D11UnorderedAccessView *)mu; mem_srv = (ID3D11ShaderResourceView *)ms; clut_srv = (ID3D11ShaderResourceView *)cs;
    if (FAILED(ID3D11Device_CreateVertexShader(dev, g_fast_vs, sizeof g_fast_vs, NULL, &vs_draw)) ||
        FAILED(ID3D11Device_CreatePixelShader(dev, g_fast_ps, sizeof g_fast_ps, NULL, &ps_draw)) ||
        FAILED(ID3D11Device_CreateVertexShader(dev, g_fast_full_vs, sizeof g_fast_full_vs, NULL, &vs_full)) ||
        FAILED(ID3D11Device_CreatePixelShader(dev, g_fast_zload_ps, sizeof g_fast_zload_ps, NULL, &ps_zload)) ||
        FAILED(ID3D11Device_CreateComputeShader(dev, g_fast_load_cs, sizeof g_fast_load_cs, NULL, &cs_load)) ||
        FAILED(ID3D11Device_CreateComputeShader(dev, g_fast_store_cs, sizeof g_fast_store_cs, NULL, &cs_store)) ||
        FAILED(ID3D11Device_CreateComputeShader(dev, g_fast_zstore_cs, sizeof g_fast_zstore_cs, NULL, &cs_zstore)) ||
        FAILED(ID3D11Device_CreateComputeShader(dev, g_fast_tex_cs, sizeof g_fast_tex_cs, NULL, &cs_tex)) ||
        FAILED(ID3D11Device_CreateInputLayout(dev, el, 6, g_fast_vs, sizeof g_fast_vs, &layout)))
        goto fail;
    vbuf = buffer(VB_VERTS * sizeof(fvert), D3D11_BIND_VERTEX_BUFFER);
    cb_draw = buffer((sizeof(fcb) + 15) & ~15u, D3D11_BIND_CONSTANT_BUFFER);
    cb_conv = buffer(64, D3D11_BIND_CONSTANT_BUFFER);
    vq = (fvert *)malloc(VB_VERTS * sizeof(fvert));
    if (!vbuf || !cb_draw || !cb_conv || !vq) goto fail;
    {
        D3D11_RASTERIZER_DESC r;
        D3D11_DEPTH_STENCIL_DESC z;
        memset(&r, 0, sizeof r);
        r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_NONE; r.DepthClipEnable = FALSE; r.ScissorEnable = TRUE;
        if (FAILED(ID3D11Device_CreateRasterizerState(dev, &r, &rs))) goto fail;
        memset(&z, 0, sizeof z);
        z.DepthEnable = TRUE; z.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; z.DepthFunc = D3D11_COMPARISON_ALWAYS;
        if (FAILED(ID3D11Device_CreateDepthStencilState(dev, &z, &ds_zload))) goto fail;
    }
    memset(tg, 0, sizeof tg);
    memset(tx, 0, sizeof tx);
    gs_fast_on = 1;
    if (gs_native_on())
        hw_log(2, nr_init(nr_d3d11_backend(dev, ctx)) ? "gfx: the native renderer draws the 2D it can (DOTR_NATIVE)" : "gfx: the native renderer could not start");
    return 1;
fail:
    hw_log(1, "gpu: the fast renderer could not start; the exact GPU renderer draws");
    gs_fast_shutdown();
    return 0;
}

/* one line of counters since the last call (tools, DOTR_GPU_STATS) */
void gs_fast_report(char *buf, int size)
{
    int i, n;
    n = snprintf(buf, (size_t)size, "fast: %llu primitives drawn in %llu draws, %llu target loads, %llu write-backs, %llu texture decodes, %llu blend copies; exact path:",
                 n_fast, n_draws, n_load, n_store, n_tex, n_prog);
    for (i = 0; i < R_N && n < size; i++) if (n_exact[i]) n += snprintf(buf + n, (size_t)(size - n), " %s %llu", r_name[i], n_exact[i]);
    if (trace_lvl >= 2 && n < size)
        n += snprintf(buf + n, (size_t)(size - n), "; GPU ms: draws %.2f, target loads %.2f, write-backs %.2f, texture decodes %.2f",
                      op_ms[0], op_ms[1], op_ms[2], op_ms[3]);
    memset(op_ms, 0, sizeof op_ms);
    n_fast = n_draws = n_load = n_store = n_tex = n_prog = 0;
    memset(n_exact, 0, sizeof n_exact);
}
