/* nr_d3d11.c - the native renderer's Direct3D 11 backend (nr.h): a device of its own, textures, targets, two kinds of draw
 * and the TV picture. Needs only what Direct3D 10 hardware has (feature level 10.0, shader model 4). */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <stdlib.h>
#include <string.h>
#include "nr.h"
#include "nr_vs.h"
#include "nr_ps.h"
#include "nr_model1_vs.h"
#include "nr_model2_vs.h"
#include "nr_model7_vs.h"
#include "nr_model_ps.h"
#include "nr_full_vs.h"
#include "nr_show_ps.h"
#include "nr_depth_ps.h"

#define RELEASE(p, T) do { if (p) { T##_Release(p); (p) = NULL; } } while (0)
#define VB_VERTS (3 * 16384)
#define MVB_BYTES (8u << 20)
#define MIB_IDX (1u << 20)

typedef struct dtex { ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; int w, h; } dtex;
typedef struct dtarget { ID3D11Texture2D *tex, *stage; ID3D11RenderTargetView *rtv; ID3D11DepthStencilView *dsv; ID3D11ShaderResourceView *srv; int w, h, depth; } dtarget;
#define OFFSET 16.0f             /* nr.hlsl */
#define SCALE 271.0f
typedef struct consts {          /* nr.hlsl's nrc */
    float size[2]; int32_t pad_size[2];
    int32_t textured, linear, tex_func, tex_alpha, wrap_u, wrap_v, blend, alpha_test, min_u, max_u, min_v, max_v;
    int32_t alpha_ref, five_bit;
    uint32_t dither[2];
    int32_t tw, th, set_alpha, image_five_bit, use_image, image_alpha, image_a0, image_a1, image_black0;
    int32_t fog, image_w, image_page;
    float fog_rgb[3];
    int32_t pad;
} consts;

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11VertexShader *vs;
static ID3D11PixelShader *ps;
static ID3D11InputLayout *layout;
static ID3D11VertexShader *mvs[3];           /* models: 1, 2, NR_MAX_INF influences a vertex */
static ID3D11InputLayout *mlayout[3];
static ID3D11PixelShader *mps;
static ID3D11Buffer *mvb, *mib, *mcb;
static UINT mvb_pos, mib_pos;
static ID3D11Buffer *vb, *cb;
static ID3D11RasterizerState *rs;
static ID3D11BlendState *bs[NR_BLENDS * 4];
static ID3D11DepthStencilState *ds[8];
static UINT vb_pos;
static ID3D11VertexShader *full_vs;
static ID3D11PixelShader *show_ps, *depth_ps;
static ID3D11Buffer *show_cb;
static ID3D11DepthStencilState *ds_write;
static ID3D11RasterizerState *rs_full;
static ID3D11Texture2D *pic, *pic_stage;                /* the TV picture */
static ID3D11RenderTargetView *pic_rtv;
static int pic_w, pic_h;

static void *tex_create(int w, int h, const uint32_t *rgba)
{
    D3D11_TEXTURE2D_DESC d;
    D3D11_SUBRESOURCE_DATA sd = { rgba, (UINT)w * 4, 0 };
    dtex *t = (dtex *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *t);
    if (!t) return NULL;
    memset(&d, 0, sizeof d);
    d.Width = (UINT)w; d.Height = (UINT)h; d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UINT; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, &sd, &t->tex)) ||
        FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t->tex, NULL, &t->srv))) {
        RELEASE(t->tex, ID3D11Texture2D);
        HeapFree(GetProcessHeap(), 0, t);
        return NULL;
    }
    t->w = w; t->h = h;
    return t;
}

static void tex_free(void *p)
{
    dtex *t = (dtex *)p;
    if (!t) return;
    RELEASE(t->srv, ID3D11ShaderResourceView);
    RELEASE(t->tex, ID3D11Texture2D);
    HeapFree(GetProcessHeap(), 0, t);
}

static ID3D11BlendState *blend_state(int b, int keep_rgb, int keep_alpha)
{
    int k = b * 4 + (keep_rgb ? 1 : 0) + (keep_alpha ? 2 : 0);
    if (!bs[k]) {
        D3D11_BLEND_DESC d;
        memset(&d, 0, sizeof d);
        d.RenderTarget[0].BlendEnable = b == NR_BLEND_ALPHA || b == NR_BLEND_ADD || b == NR_BLEND_SUB || b == NR_BLEND_DIFF;
        d.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        d.RenderTarget[0].DestBlend = b == NR_BLEND_ALPHA ? D3D11_BLEND_INV_SRC1_ALPHA : b == NR_BLEND_DIFF ? D3D11_BLEND_SRC1_ALPHA : D3D11_BLEND_ONE;
        d.RenderTarget[0].BlendOp = b == NR_BLEND_SUB ? D3D11_BLEND_OP_REV_SUBTRACT : b == NR_BLEND_DIFF ? D3D11_BLEND_OP_SUBTRACT : D3D11_BLEND_OP_ADD;
        d.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        d.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        d.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        d.RenderTarget[0].RenderTargetWriteMask = (UINT8)((keep_rgb ? 0 : 7) | (keep_alpha ? 0 : 8));
        if (FAILED(ID3D11Device_CreateBlendState(dev, &d, &bs[k]))) return NULL;
    }
    return bs[k];
}

static ID3D11DepthStencilState *depth_state(int mode, int write)
{
    int k = mode | (write ? 4 : 0);
    if (!ds[k]) {
        static const D3D11_COMPARISON_FUNC f[4] = { D3D11_COMPARISON_ALWAYS, D3D11_COMPARISON_ALWAYS,
                                                   D3D11_COMPARISON_GREATER_EQUAL, D3D11_COMPARISON_GREATER };
        D3D11_DEPTH_STENCIL_DESC d;
        memset(&d, 0, sizeof d);
        d.DepthEnable = mode != NR_DEPTH_OFF;
        d.DepthWriteMask = write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        d.DepthFunc = f[mode];
        if (FAILED(ID3D11Device_CreateDepthStencilState(dev, &d, &ds[k]))) return NULL;
    }
    return ds[k];
}

/* the state's constants, and everything but the shaders and buffers */
static int set_state(const nr_target *t, const nr_state *s, void *tex)
{
    static const float bf[4];
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_VIEWPORT vp = { 0, 0, (float)t->w, (float)t->h, 0, 1 };
    D3D11_RECT sc = { s->x0, s->y0, s->x1, s->y1 };
    dtex *dt = (dtex *)tex;
    ID3D11RenderTargetView *rtv = ((dtarget *)t->color)->rtv;
    ID3D11ShaderResourceView *srv[2] = { dt ? dt->srv : NULL, s->image ? ((dtarget *)s->image)->srv : NULL };
    consts c;
    memset(&c, 0, sizeof c);
    c.size[0] = (float)t->w; c.size[1] = (float)t->h;
    c.textured = dt || s->image; c.linear = s->linear; c.tex_func = s->tex_func; c.tex_alpha = s->tex_alpha;
    c.wrap_u = s->wrap_u; c.wrap_v = s->wrap_v; c.min_u = s->min_u; c.max_u = s->max_u; c.min_v = s->min_v; c.max_v = s->max_v;
    c.blend = s->blend; c.alpha_test = s->alpha_test; c.alpha_ref = s->alpha_ref; c.five_bit = s->five_bit;
    c.dither[0] = s->dither[0]; c.dither[1] = s->dither[1];
    c.tw = s->tex_w; c.th = s->tex_h; c.set_alpha = s->set_alpha;
    if (s->image) {
        c.use_image = 1; c.image_five_bit = s->image_five_bit; c.image_alpha = s->image_alpha;
        c.image_w = s->image_w; c.image_page = s->image_page;
        c.image_a0 = s->image_a0; c.image_a1 = s->image_a1; c.image_black0 = s->image_black0;
    }
    c.fog = s->fog; memcpy(c.fog_rgb, s->fog_rgb, sizeof c.fog_rgb);
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return 0;
    memcpy(m.pData, &c, sizeof c);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb, 0);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, s->depth != NR_DEPTH_OFF && t->depth ? ((dtarget *)t->depth)->dsv : NULL);
    ID3D11DeviceContext_OMSetBlendState(ctx, blend_state(s->blend, s->keep_rgb, s->keep_alpha), bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, depth_state(s->depth, s->depth_write), 0);
    ID3D11DeviceContext_RSSetState(ctx, rs);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(ctx, 1, &sc);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 1, &cb);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 1, &cb);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, srv);
    return 1;
}

static void unset(void)
{
    ID3D11ShaderResourceView *none[2] = { NULL, NULL };
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, none);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
}

/* n bytes into a ring buffer; where they are, or -1 */
static int put(ID3D11Buffer *b, UINT *pos, UINT size, UINT align, const void *data, UINT n)
{
    D3D11_MAPPED_SUBRESOURCE m;
    D3D11_MAP mode = D3D11_MAP_WRITE_NO_OVERWRITE;
    UINT at = (*pos + align - 1) / align * align;
    if (n > size) return -1;
    if (at + n > size) { mode = D3D11_MAP_WRITE_DISCARD; at = 0; }
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)b, 0, mode, 0, &m))) return -1;
    memcpy((char *)m.pData + at, data, n);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)b, 0);
    *pos = at + n;
    return (int)at;
}

static int draw(const nr_target *t, const nr_state *s, void *tex, const nr_vertex *v, int n)
{
    UINT stride = sizeof *v, off = 0;
    int at = put(vb, &vb_pos, VB_VERTS * sizeof *v, sizeof *v, v, (UINT)n * sizeof *v);
    if (at < 0 || !set_state(t, s, tex)) return 0;
    ID3D11DeviceContext_IASetInputLayout(ctx, layout);
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &off);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, (UINT)n, (UINT)at / sizeof *v);
    unset();
    return 1;
}

static int model(const nr_target *t, const nr_state *s, void *tex, const nr_model *m, int ninf, const void *v, int nv,
                 const uint16_t *idx, int ni)
{
    int k = ninf == 1 ? 0 : ninf == 2 ? 1 : 2, at, iat;
    UINT stride = (UINT)NR_MODEL_STRIDE(ninf), off = 0;
    D3D11_MAPPED_SUBRESOURCE mp;
    at = put(mvb, &mvb_pos, MVB_BYTES, stride, v, (UINT)nv * stride);
    iat = put(mib, &mib_pos, MIB_IDX * 2, 2, idx, (UINT)ni * 2);
    if (at < 0 || iat < 0 || !set_state(t, s, tex)) return 0;
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)mcb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return 0;
    memcpy(mp.pData, m, sizeof *m);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)mcb, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, mlayout[k]);
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &mvb, &stride, &off);
    ID3D11DeviceContext_IASetIndexBuffer(ctx, mib, DXGI_FORMAT_R16_UINT, 0);
    ID3D11DeviceContext_VSSetShader(ctx, mvs[k], NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 1, 1, &mcb);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 1, 1, &mcb);
    ID3D11DeviceContext_PSSetShader(ctx, mps, NULL, 0);
    ID3D11DeviceContext_DrawIndexed(ctx, (UINT)ni, (UINT)iat / 2, at / (int)stride);
    unset();
    return 1;
}

/* ---- targets --------------------------------------------------------------------------------------------------- */

static void target_free(void *p)
{
    dtarget *t = (dtarget *)p;
    if (!t) return;
    RELEASE(t->rtv, ID3D11RenderTargetView); RELEASE(t->dsv, ID3D11DepthStencilView); RELEASE(t->srv, ID3D11ShaderResourceView);
    RELEASE(t->stage, ID3D11Texture2D); RELEASE(t->tex, ID3D11Texture2D);
    HeapFree(GetProcessHeap(), 0, t);
}

static void *target_create(int w, int h, int depth)
{
    static const float zero[4];
    D3D11_TEXTURE2D_DESC d;
    dtarget *t = (dtarget *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *t);
    HRESULT hr;
    if (!t) return NULL;
    t->w = w; t->h = h; t->depth = depth;
    memset(&d, 0, sizeof d);
    d.Width = (UINT)w; d.Height = (UINT)h; d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.Format = depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R16G16B16A16_UNORM;
    d.BindFlags = depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    hr = ID3D11Device_CreateTexture2D(dev, &d, NULL, &t->tex);
    if (SUCCEEDED(hr) && depth) hr = ID3D11Device_CreateDepthStencilView(dev, (ID3D11Resource *)t->tex, NULL, &t->dsv);
    if (SUCCEEDED(hr) && !depth) hr = ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)t->tex, NULL, &t->rtv);
    if (SUCCEEDED(hr) && !depth) hr = ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)t->tex, NULL, &t->srv);
    if (FAILED(hr)) { target_free(t); return NULL; }
    if (depth) ID3D11DeviceContext_ClearDepthStencilView(ctx, t->dsv, D3D11_CLEAR_DEPTH, 0.0f, 0);
    else ID3D11DeviceContext_ClearRenderTargetView(ctx, t->rtv, zero);
    return t;
}

/* a triangle over the rectangle x y w h of a target */
static void full(ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, ID3D11PixelShader *p, int x, int y, int w, int h)
{
    D3D11_VIEWPORT vp = { (float)x, (float)y, (float)w, (float)h, 0, 1 };
    ID3D11DeviceContext_OMSetRenderTargets(ctx, rtv ? 1 : 0, rtv ? &rtv : NULL, dsv);
    ID3D11DeviceContext_OMSetBlendState(ctx, blend_state(NR_BLEND_NONE, 0, 0), NULL, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, dsv ? ds_write : depth_state(NR_DEPTH_OFF, 0), 0);
    ID3D11DeviceContext_RSSetState(ctx, rs_full);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, full_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, p, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
}

static void target_write(void *p, int x, int y, int w, int h, const void *px)
{
    dtarget *t = (dtarget *)p;
    if (t->depth) {                     /* by drawing: depth targets take no copies of a part */
        ID3D11Texture2D *z = NULL;
        ID3D11ShaderResourceView *v = NULL, *none = NULL;
        D3D11_TEXTURE2D_DESC d;
        D3D11_SUBRESOURCE_DATA sd = { NULL, (UINT)t->w * 4, 0 };
        float *all = (float *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)t->w * t->h * 4);   /* (the shader loads at the target's place) */
        int r;
        if (!all) return;
        for (r = 0; r < h; r++) memcpy(all + (size_t)(y + r) * t->w + x, (const float *)px + (size_t)r * w, (size_t)w * 4);
        memset(&d, 0, sizeof d);
        d.Width = (UINT)t->w; d.Height = (UINT)t->h; d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R32_FLOAT; d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        sd.pSysMem = all;
        if (SUCCEEDED(ID3D11Device_CreateTexture2D(dev, &d, &sd, &z)) &&
            SUCCEEDED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)z, NULL, &v))) {
            ID3D11DeviceContext_PSSetShaderResources(ctx, 4, 1, &v);
            full(NULL, t->dsv, depth_ps, x, y, w, h);
            ID3D11DeviceContext_PSSetShaderResources(ctx, 4, 1, &none);
        }
        RELEASE(v, ID3D11ShaderResourceView); RELEASE(z, ID3D11Texture2D);
        HeapFree(GetProcessHeap(), 0, all);
    } else {
        static uint16_t c8[256], a8[256];
        D3D11_BOX b = { (UINT)x, (UINT)y, 0, (UINT)(x + w), (UINT)(y + h), 1 };
        const uint8_t *s = (const uint8_t *)px;
        uint16_t *q = (uint16_t *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)w * h * 8);
        int i, n = w * h * 4;
        if (!q) return;
        if (!a8[255]) for (i = 0; i < 256; i++) {
            c8[i] = (uint16_t)(((float)i + OFFSET) / SCALE * 65535.0f + 0.5f);
            a8[i] = (uint16_t)(i * 257);
        }
        for (i = 0; i < n; i += 4) { q[i] = c8[s[i]]; q[i + 1] = c8[s[i + 1]]; q[i + 2] = c8[s[i + 2]]; q[i + 3] = a8[s[i + 3]]; }
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)t->tex, 0, &b, q, (UINT)w * 8, 0);
        HeapFree(GetProcessHeap(), 0, q);
    }
}

static int map_read(ID3D11Texture2D *t, D3D11_MAPPED_SUBRESOURCE *m, unsigned ms)
{
    DWORD t0 = GetTickCount();
    HRESULT hr;
    if (ms == INFINITE) return SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)t, 0, D3D11_MAP_READ, 0, m));
    while ((hr = ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)t, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, m)) == DXGI_ERROR_WAS_STILL_DRAWING) {
        if (GetTickCount() - t0 > ms) return 0;
        Sleep(1);
    }
    return SUCCEEDED(hr);
}

static int target_read(void *p, void *px, int five_bit, unsigned ms)
{
    dtarget *t = (dtarget *)p;
    D3D11_MAPPED_SUBRESOURCE m;
    int x, y;
    if (!t->stage) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(t->tex, &d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &t->stage))) return 0;
    }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)t->stage, (ID3D11Resource *)t->tex);
    if (!map_read(t->stage, &m, ms)) return 0;
    for (y = 0; y < t->h; y++) {
        const uint8_t *row = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
        if (t->depth) memcpy((float *)px + (size_t)y * t->w, row, (size_t)t->w * 4);
        else {
            static uint8_t c[2][65536], a[65536];      /* a stored value as the target keeps it */
            uint8_t *o = (uint8_t *)px + (size_t)y * t->w * 4;
            const uint16_t *s = (const uint16_t *)row;
            const uint8_t *k = c[five_bit != 0];
            if (!a[65535]) for (x = 0; x < 65536; x++) {
                float v = (float)x / 65535.0f * SCALE - OFFSET;
                int f;
                v = v < 0 ? 0 : v > 255 ? 255 : v;
                f = (int)((v + 4.0f) / 8.0f);
                c[0][x] = (uint8_t)(v + 0.5f); c[1][x] = (uint8_t)((f > 31 ? 31 : f) << 3);
                a[x] = (uint8_t)((float)x / 257.0f + 0.5f);
            }
            for (x = 0; x < t->w * 4; x += 4) { o[x] = k[s[x]]; o[x + 1] = k[s[x + 1]]; o[x + 2] = k[s[x + 2]]; o[x + 3] = a[s[x + 3]]; }
        }
    }
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)t->stage, 0);
    return 1;
}

static void target_copy(void *dst, int dx, int dy, void *src, int x, int y, int w, int h)
{
    dtarget *d = (dtarget *)dst, *s = (dtarget *)src;
    D3D11_BOX b = { (UINT)x, (UINT)y, 0, (UINT)(x + w), (UINT)(y + h), 1 };
    if (d->depth && (d->w != s->w || d->h != s->h)) {          /* only whole depth targets can be copied: through the CPU */
        float *z = (float *)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)s->w * s->h * 4);
        if (z && w == s->w && target_read(s, z, 0, INFINITE)) target_write(d, 0, 0, w, h, z);
        if (z) HeapFree(GetProcessHeap(), 0, z);
        return;
    }
    if (d->depth) ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)d->tex, (ID3D11Resource *)s->tex);
    else ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)d->tex, 0, (UINT)dx, (UINT)dy, 0, (ID3D11Resource *)s->tex, 0, &b);
}

static void *show(const nr_show *s)
{
    struct { int32_t c[2][12]; int32_t ref1, half_rows, fixed_alpha, alpha, back_only, back[3]; } k;
    ID3D11ShaderResourceView *srv[2] = { NULL, NULL };
    D3D11_MAPPED_SUBRESOURCE m;
    int i;
    if (!pic || pic_w < s->w || pic_h < s->h) {
        D3D11_TEXTURE2D_DESC d;
        RELEASE(pic_rtv, ID3D11RenderTargetView); RELEASE(pic, ID3D11Texture2D); RELEASE(pic_stage, ID3D11Texture2D);
        memset(&d, 0, sizeof d);
        pic_w = s->w > 1024 ? s->w : 1024; pic_h = s->h > 1024 ? s->h : 1024;
        d.Width = (UINT)pic_w; d.Height = (UINT)pic_h; d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &pic)) ||
            FAILED(ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)pic, NULL, &pic_rtv))) { RELEASE(pic, ID3D11Texture2D); return NULL; }
    }
    memset(&k, 0, sizeof k);
    for (i = 0; i < 2; i++) {
        const nr_circuit *c = &s->c[i];
        int32_t v[12] = { c->image != NULL, c->bx, c->by, c->five_bit, c->dx, c->dy, c->magh ? c->magh : 1, c->magv ? c->magv : 1, c->dw, c->dh, c->opaque, 0 };
        memcpy(k.c[i], v, sizeof v);
        if (c->image) srv[i] = ((dtarget *)c->image)->srv;
    }
    k.ref1 = s->ref; k.half_rows = s->half_rows; k.fixed_alpha = s->fixed_alpha; k.alpha = s->alpha; k.back_only = s->back_only;
    for (i = 0; i < 3; i++) k.back[i] = (int32_t)(s->background >> (8 * i) & 255);
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)show_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return NULL;
    memcpy(m.pData, &k, sizeof k);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)show_cb, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 2, 1, &show_cb);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 2, 2, srv);
    full(pic_rtv, NULL, show_ps, 0, 0, s->w, s->h);
    srv[0] = srv[1] = NULL;
    ID3D11DeviceContext_PSSetShaderResources(ctx, 2, 2, srv);
    return pic;
}

static int show_read(uint32_t *rgba, int w, int h)
{
    D3D11_MAPPED_SUBRESOURCE m;
    int y;
    if (!pic || w > pic_w || h > pic_h) return 0;
    if (!pic_stage) {
        D3D11_TEXTURE2D_DESC d;
        ID3D11Texture2D_GetDesc(pic, &d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &d, NULL, &pic_stage))) return 0;
    }
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)pic_stage, (ID3D11Resource *)pic);
    if (!map_read(pic_stage, &m, INFINITE)) return 0;
    for (y = 0; y < h; y++) memcpy(rgba + (size_t)y * w, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)pic_stage, 0);
    return 1;
}

static void *device(void) { return dev; }

static void shutdown_(void)
{
    int i;
    RELEASE(full_vs, ID3D11VertexShader); RELEASE(show_ps, ID3D11PixelShader); RELEASE(depth_ps, ID3D11PixelShader);
    RELEASE(show_cb, ID3D11Buffer); RELEASE(ds_write, ID3D11DepthStencilState); RELEASE(rs_full, ID3D11RasterizerState);
    RELEASE(pic_rtv, ID3D11RenderTargetView); RELEASE(pic, ID3D11Texture2D); RELEASE(pic_stage, ID3D11Texture2D);
    for (i = 0; i < NR_BLENDS * 4; i++) RELEASE(bs[i], ID3D11BlendState);
    for (i = 0; i < 8; i++) RELEASE(ds[i], ID3D11DepthStencilState);
    for (i = 0; i < 3; i++) { RELEASE(mvs[i], ID3D11VertexShader); RELEASE(mlayout[i], ID3D11InputLayout); }
    RELEASE(mps, ID3D11PixelShader); RELEASE(mvb, ID3D11Buffer); RELEASE(mib, ID3D11Buffer); RELEASE(mcb, ID3D11Buffer);
    mvb_pos = mib_pos = 0;
    RELEASE(vs, ID3D11VertexShader); RELEASE(ps, ID3D11PixelShader); RELEASE(layout, ID3D11InputLayout);
    RELEASE(vb, ID3D11Buffer); RELEASE(cb, ID3D11Buffer); RELEASE(rs, ID3D11RasterizerState);
    RELEASE(ctx, ID3D11DeviceContext); RELEASE(dev, ID3D11Device);
    vb_pos = 0;
}

static ID3D11Buffer *buffer(UINT bytes, UINT bind)
{
    D3D11_BUFFER_DESC d;
    ID3D11Buffer *b = NULL;
    memset(&d, 0, sizeof d);
    d.ByteWidth = bytes; d.BindFlags = bind; d.Usage = D3D11_USAGE_DYNAMIC; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(ID3D11Device_CreateBuffer(dev, &d, NULL, &b)) ? b : NULL;
}

const nr_backend *nr_d3d11_backend(void)
{
    static const nr_backend b = { "Direct3D 11", tex_create, tex_free, draw, model, target_create, target_free,
                                  target_write, target_read, target_copy, show, show_read, device, shutdown_ };
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D11_DEPTH_STENCIL_DESC zd;
    const char *cap = getenv("DOTR_NATIVE_LEVEL");             /* "10": as on Direct3D 10 hardware (checking) */
    int from = cap && cap[0] == '1' && cap[1] == '0' ? 2 : 0;
    static const struct { const void *p; SIZE_T n; int ninf; } mv[3] = {
        { g_nr_model1_vs, sizeof g_nr_model1_vs, 1 }, { g_nr_model2_vs, sizeof g_nr_model2_vs, 2 },
        { g_nr_model7_vs, sizeof g_nr_model7_vs, NR_MAX_INF } };
    int i, k;
    static const D3D11_INPUT_ELEMENT_DESC el[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "FOG", 0, DXGI_FORMAT_R32_FLOAT, 0, 40, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    D3D11_RASTERIZER_DESC r;
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels + from, 3 - from, D3D11_SDK_VERSION, &dev, NULL, &ctx)))
        return NULL;
    memset(&r, 0, sizeof r);
    r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_NONE; r.ScissorEnable = TRUE; r.DepthClipEnable = FALSE;
    vb = buffer(VB_VERTS * sizeof(nr_vertex), D3D11_BIND_VERTEX_BUFFER);
    cb = buffer(sizeof(consts), D3D11_BIND_CONSTANT_BUFFER);
    if (!vb || !cb || FAILED(ID3D11Device_CreateVertexShader(dev, g_nr_vs, sizeof g_nr_vs, NULL, &vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(dev, g_nr_ps, sizeof g_nr_ps, NULL, &ps)) ||
        FAILED(ID3D11Device_CreateInputLayout(dev, el, 4, g_nr_vs, sizeof g_nr_vs, &layout)) ||
        FAILED(ID3D11Device_CreateRasterizerState(dev, &r, &rs))) { shutdown_(); return NULL; }
    mvb = buffer(MVB_BYTES, D3D11_BIND_VERTEX_BUFFER);
    mib = buffer(MIB_IDX * 2, D3D11_BIND_INDEX_BUFFER);
    mcb = buffer(sizeof(nr_model), D3D11_BIND_CONSTANT_BUFFER);
    if (!mvb || !mib || !mcb || FAILED(ID3D11Device_CreatePixelShader(dev, g_nr_model_ps, sizeof g_nr_model_ps, NULL, &mps))) { shutdown_(); return NULL; }
    for (i = 0; i < 3; i++) {
        D3D11_INPUT_ELEMENT_DESC e[1 + 2 * NR_MAX_INF];
        int n = 0;
        memset(e, 0, sizeof e);
        e[n].SemanticName = "TEXCOORD"; e[n++].Format = DXGI_FORMAT_R16G16_SINT;
        for (k = 0; k < 2 * mv[i].ninf; k++, n++) {
            e[n].SemanticName = k & 1 ? "NORMAL" : "POSITION"; e[n].SemanticIndex = (UINT)k / 2;
            e[n].Format = DXGI_FORMAT_R16G16B16A16_SINT; e[n].AlignedByteOffset = 4 + 8 * (UINT)k;
        }
        if (FAILED(ID3D11Device_CreateVertexShader(dev, mv[i].p, mv[i].n, NULL, &mvs[i])) ||
            FAILED(ID3D11Device_CreateInputLayout(dev, e, (UINT)n, mv[i].p, mv[i].n, &mlayout[i]))) { shutdown_(); return NULL; }
    }
    memset(&zd, 0, sizeof zd);
    zd.DepthEnable = TRUE; zd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; zd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    r.ScissorEnable = FALSE;
    show_cb = buffer(128, D3D11_BIND_CONSTANT_BUFFER);
    if (!show_cb || FAILED(ID3D11Device_CreateDepthStencilState(dev, &zd, &ds_write)) ||
        FAILED(ID3D11Device_CreateRasterizerState(dev, &r, &rs_full)) ||
        FAILED(ID3D11Device_CreateVertexShader(dev, g_nr_full_vs, sizeof g_nr_full_vs, NULL, &full_vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(dev, g_nr_show_ps, sizeof g_nr_show_ps, NULL, &show_ps)) ||
        FAILED(ID3D11Device_CreatePixelShader(dev, g_nr_depth_ps, sizeof g_nr_depth_ps, NULL, &depth_ps))) { shutdown_(); return NULL; }
    return &b;
}
