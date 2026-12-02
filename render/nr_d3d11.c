/* nr_d3d11.c - the native renderer's Direct3D 11 backend (nr.h): textures and one kind of draw. */
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <string.h>
#include "nr.h"
#include "nr_vs.h"
#include "nr_ps.h"
#include "nr_model1_vs.h"
#include "nr_model2_vs.h"
#include "nr_model5_vs.h"
#include "nr_model_ps.h"

#define RELEASE(p, T) do { if (p) { T##_Release(p); (p) = NULL; } } while (0)
#define VB_VERTS (3 * 16384)
#define MVB_BYTES (8u << 20)
#define MIB_IDX (1u << 20)

typedef struct dtex { ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; int w, h; } dtex;
typedef struct consts {          /* nr.hlsl's nrc */
    float size[2], offset, scale;
    int32_t textured, linear, tex_func, tex_alpha, wrap_u, wrap_v, blend, alpha_test, min_u, max_u, min_v, max_v;
    int32_t alpha_ref, five_bit;
    uint32_t dither[2];
    int32_t tw, th, set_alpha, image_five_bit, use_image, image_alpha, image_a0, image_a1, image_black0;
    float image_offset, image_scale;
    int32_t fog;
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
static ID3D11BlendState *bs[5 * 4];
static ID3D11DepthStencilState *ds[8];
static UINT vb_pos;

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
        d.RenderTarget[0].BlendEnable = b == NR_BLEND_ALPHA || b == NR_BLEND_ADD || b == NR_BLEND_SUB;
        d.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        d.RenderTarget[0].DestBlend = b == NR_BLEND_ALPHA ? D3D11_BLEND_INV_SRC1_ALPHA : D3D11_BLEND_ONE;
        d.RenderTarget[0].BlendOp = b == NR_BLEND_SUB ? D3D11_BLEND_OP_REV_SUBTRACT : D3D11_BLEND_OP_ADD;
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
    ID3D11RenderTargetView *rtv = (ID3D11RenderTargetView *)t->color;
    ID3D11ShaderResourceView *srv[2] = { dt ? dt->srv : NULL, (ID3D11ShaderResourceView *)s->image };
    consts c;
    memset(&c, 0, sizeof c);
    c.size[0] = (float)t->w; c.size[1] = (float)t->h; c.offset = t->offset; c.scale = t->scale;
    c.textured = dt || s->image; c.linear = s->linear; c.tex_func = s->tex_func; c.tex_alpha = s->tex_alpha;
    c.wrap_u = s->wrap_u; c.wrap_v = s->wrap_v; c.min_u = s->min_u; c.max_u = s->max_u; c.min_v = s->min_v; c.max_v = s->max_v;
    c.blend = s->blend; c.alpha_test = s->alpha_test; c.alpha_ref = s->alpha_ref; c.five_bit = s->five_bit;
    c.dither[0] = s->dither[0]; c.dither[1] = s->dither[1];
    c.tw = s->tex_w; c.th = s->tex_h; c.set_alpha = s->set_alpha;
    if (s->image) {
        c.use_image = 1; c.image_five_bit = s->image_five_bit; c.image_alpha = s->image_alpha;
        c.image_a0 = s->image_a0; c.image_a1 = s->image_a1; c.image_black0 = s->image_black0;
        c.image_offset = s->image_offset; c.image_scale = s->image_scale;
    }
    c.fog = s->fog; memcpy(c.fog_rgb, s->fog_rgb, sizeof c.fog_rgb);
    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return 0;
    memcpy(m.pData, &c, sizeof c);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb, 0);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, s->depth != NR_DEPTH_OFF ? (ID3D11DepthStencilView *)t->depth : NULL);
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

static void shutdown_(void)
{
    int i;
    for (i = 0; i < 5 * 4; i++) RELEASE(bs[i], ID3D11BlendState);
    for (i = 0; i < 8; i++) RELEASE(ds[i], ID3D11DepthStencilState);
    for (i = 0; i < 3; i++) { RELEASE(mvs[i], ID3D11VertexShader); RELEASE(mlayout[i], ID3D11InputLayout); }
    RELEASE(mps, ID3D11PixelShader); RELEASE(mvb, ID3D11Buffer); RELEASE(mib, ID3D11Buffer); RELEASE(mcb, ID3D11Buffer);
    mvb_pos = mib_pos = 0;
    RELEASE(vs, ID3D11VertexShader); RELEASE(ps, ID3D11PixelShader); RELEASE(layout, ID3D11InputLayout);
    RELEASE(vb, ID3D11Buffer); RELEASE(cb, ID3D11Buffer); RELEASE(rs, ID3D11RasterizerState);
    dev = NULL; ctx = NULL; vb_pos = 0;
}

static ID3D11Buffer *buffer(UINT bytes, UINT bind)
{
    D3D11_BUFFER_DESC d;
    ID3D11Buffer *b = NULL;
    memset(&d, 0, sizeof d);
    d.ByteWidth = bytes; d.BindFlags = bind; d.Usage = D3D11_USAGE_DYNAMIC; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(ID3D11Device_CreateBuffer(dev, &d, NULL, &b)) ? b : NULL;
}

const nr_backend *nr_d3d11_backend(void *device, void *context)
{
    static const nr_backend b = { "Direct3D 11", tex_create, tex_free, draw, model, shutdown_ };
    static const struct { const void *p; SIZE_T n; int ninf; } mv[3] = {
        { g_nr_model1_vs, sizeof g_nr_model1_vs, 1 }, { g_nr_model2_vs, sizeof g_nr_model2_vs, 2 },
        { g_nr_model5_vs, sizeof g_nr_model5_vs, NR_MAX_INF } };
    int i, k;
    static const D3D11_INPUT_ELEMENT_DESC el[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    D3D11_RASTERIZER_DESC r;
    dev = (ID3D11Device *)device; ctx = (ID3D11DeviceContext *)context;
    if (!dev || !ctx) return NULL;
    memset(&r, 0, sizeof r);
    r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_NONE; r.ScissorEnable = TRUE; r.DepthClipEnable = FALSE;
    vb = buffer(VB_VERTS * sizeof(nr_vertex), D3D11_BIND_VERTEX_BUFFER);
    cb = buffer(sizeof(consts), D3D11_BIND_CONSTANT_BUFFER);
    if (!vb || !cb || FAILED(ID3D11Device_CreateVertexShader(dev, g_nr_vs, sizeof g_nr_vs, NULL, &vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(dev, g_nr_ps, sizeof g_nr_ps, NULL, &ps)) ||
        FAILED(ID3D11Device_CreateInputLayout(dev, el, 3, g_nr_vs, sizeof g_nr_vs, &layout)) ||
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
    return &b;
}
