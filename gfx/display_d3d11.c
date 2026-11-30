/* display_d3d11.c - a plain Win32 window that shows the GS output through a Direct3D 11 swap chain.
 *
 * The PS2 picture is copied into the middle of a back buffer whose shape matches the window, padded with black so
 * the picture keeps the TV's 4:3 shape; DXGI stretches that buffer to the window. Alt+Enter / F11 toggle a
 * borderless full screen (no display mode change). A lost device (driver update, GPU reset) is recreated. Pacing
 * is the runtime's 60 Hz clock: Present does not wait for the monitor. */
#define COBJMACROS
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include "display.h"

static HWND wnd;
static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static IDXGISwapChain *swap;
static ID3D11RenderTargetView *rtv;
static ID3D11Device *ext_dev;      /* the GPU renderer's device, shared (display_use_device) */
static int bw, bh;                 /* back buffer size */
static int px, py;                 /* where the picture sits in it */
static int cw = 640, ch = 480;     /* window client size */
static int focused, quit, f12, full;
static int max_tries;   /* window=maximized: asked again until the window manager has done it (display_pump) */
static RECT saved_rect;
static LONG saved_style;

static void ov_release(void);

static void release_chain(void)
{
    if (rtv) ID3D11RenderTargetView_Release(rtv);
    if (ctx) ID3D11DeviceContext_Release(ctx);
    if (swap) IDXGISwapChain_Release(swap);
    if (dev) ID3D11Device_Release(dev);
    rtv = NULL; ctx = NULL; swap = NULL; dev = NULL;
    bw = bh = 0;
    ov_release();
}

void display_use_device(void *d) { ext_dev = (ID3D11Device *)d; }

/* ---- a text strip over the top of the picture (display_set_overlay: the experiments' fusion preview) -------------
 * The text is drawn with GDI (Windows' fonts, antialiased, word-wrapped) into a bitmap the size of the back buffer,
 * white on a 60% black band across the picture's top, and blended over the picture with a fullscreen triangle
 * (premultiplied alpha). Its two small shaders are compiled at start-up by d3dcompiler_47 (Windows has it, so does
 * Wine); without it there is no strip. Only for the GPU renderers' picture (display_present_texture). */
static char ov_text[2048];
static int ov_dirty, ov_ok = -1, ov_tw, ov_th;
static ID3D11VertexShader *ov_vs;
static ID3D11PixelShader *ov_ps;
static ID3D11BlendState *ov_bs;
static ID3D11SamplerState *ov_ss;
static ID3D11Texture2D *ov_tex;
static ID3D11ShaderResourceView *ov_srv;

void display_set_overlay(const char *utf8)
{
    if (!utf8) utf8 = "";
    if (strcmp(utf8, ov_text)) { snprintf(ov_text, sizeof ov_text, "%s", utf8); ov_dirty = 1; }
}

static void ov_release(void)
{
    if (ov_srv) ID3D11ShaderResourceView_Release(ov_srv);
    if (ov_tex) ID3D11Texture2D_Release(ov_tex);
    ov_srv = NULL; ov_tex = NULL; ov_tw = ov_th = 0;
}

static int ov_init(void)
{
    static const char vs_src[] =
        "struct V { float4 p : SV_Position; float2 t : TEXCOORD; };\n"
        "V main(uint id : SV_VertexID) { V o; float2 t = float2((id << 1) & 2, id & 2); o.t = t;\n"
        "  o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n";
    static const char ps_src[] =
        "Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
        "float4 main(float4 p : SV_Position, float2 uv : TEXCOORD) : SV_Target { return t0.Sample(s0, uv); }\n";
    typedef HRESULT (WINAPI *compile_fn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR,
                                        LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
    HMODULE m = LoadLibraryW(L"d3dcompiler_47.dll");
    compile_fn compile = m ? (compile_fn)(void *)GetProcAddress(m, "D3DCompile") : NULL;
    ID3DBlob *vb = NULL, *pb = NULL;
    D3D11_BLEND_DESC bd;
    D3D11_SAMPLER_DESC sd;
    int ok = 0;
    if (!compile || !dev) return 0;
    if (SUCCEEDED(compile(vs_src, sizeof vs_src - 1, "ov_vs", NULL, NULL, "main", "vs_4_0", 0, 0, &vb, NULL)) &&
        SUCCEEDED(compile(ps_src, sizeof ps_src - 1, "ov_ps", NULL, NULL, "main", "ps_4_0", 0, 0, &pb, NULL)) &&
        SUCCEEDED(ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &ov_vs)) &&
        SUCCEEDED(ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &ov_ps))) {
        memset(&bd, 0, sizeof bd);
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        memset(&sd, 0, sizeof sd);
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ok = SUCCEEDED(ID3D11Device_CreateBlendState(dev, &bd, &ov_bs)) && SUCCEEDED(ID3D11Device_CreateSamplerState(dev, &sd, &ov_ss));
    }
    if (vb) ID3D10Blob_Release(vb);
    if (pb) ID3D10Blob_Release(pb);
    return ok;
}

/* a badge at (cx, cy) in picture pixels: a filled disc with a white rim and a white symbol, anti-aliased by
 * distance: kind 'F' a violet disc with a swirl (fusion), 'P' a green disc with a plus (a power-up that applies) */
static float seg_dist(float x, float y, float ax, float ay, float bx, float by)
{
    float vx = bx - ax, vy = by - ay, wx = x - ax, wy = y - ay, t = (vx * wx + vy * wy) / (vx * vx + vy * vy + 1e-6f);
    float dx, dy;
    if (t < 0) t = 0; else if (t > 1) t = 1;
    dx = wx - t * vx; dy = wy - t * vy;
    return (float)sqrt(dx * dx + dy * dy);
}

static void ov_badge(unsigned char *img, int w, int h, int cx, int cy, char kind)
{
    const float R = 11.0f;
    float sx[64], sy[64];
    int ns = 0, x, y, i;
    unsigned char fr = kind == 'F' ? 120 : 30, fg = kind == 'F' ? 70 : 140, fb = kind == 'F' ? 170 : 60;
    if (kind == 'F') {   /* a spiral of two turns from the centre out */
        for (i = 0; i < 64; i++) {
            float t = (float)i / 63.0f * 12.566f, r = 1.0f + t * 0.6f;
            sx[ns] = cx + r * (float)cos(t); sy[ns] = cy + r * (float)sin(t); ns++;
        }
    }
    for (y = cy - 13; y <= cy + 13; y++)
        for (x = cx - 13; x <= cx + 13; x++) {
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = (float)sqrt(dx * dx + dy * dy), a, sym = 0;
            unsigned char *p;
            float r, g, b;
            if (x < 0 || y < 0 || x >= w || y >= h || d > R + 1) continue;
            a = d < R ? 1.0f : R + 1 - d;                          /* the disc's edge */
            r = fr; g = fg; b = fb;
            if (d > R - 2) { r = g = b = 255; }                    /* the rim */
            if (kind == 'F') {
                float m = 9e9f;
                for (i = 1; i < ns; i++) { float q = seg_dist(x + 0.5f, y + 0.5f, sx[i - 1], sy[i - 1], sx[i], sy[i]); if (q < m) m = q; }
                sym = 1.6f - m;
            } else {
                float ax = (float)fabs(dx), ay = (float)fabs(dy);
                if (ax < 6.5f && ay < 1.8f) sym = 1; else if (ay < 6.5f && ax < 1.8f) sym = 1;
            }
            if (sym > 1) sym = 1;
            if (sym > 0) { r = r + (255 - r) * sym; g = g + (255 - g) * sym; b = b + (255 - b) * sym; }
            p = img + ((size_t)y * w + x) * 4;   /* (over the strip's pixels, premultiplied) */
            p[0] = (unsigned char)(r * a + p[0] * (1 - a)); p[1] = (unsigned char)(g * a + p[1] * (1 - a));
            p[2] = (unsigned char)(b * a + p[2] * (1 - a)); p[3] = (unsigned char)(255 * a + p[3] * (1 - a));
        }
}

/* the strip's bitmap for the back buffer (bw x bh) with the picture (w x h) at (px, py) */
static int ov_build(int w, int h)
{
    BITMAPINFO bi;
    HDC dc;
    HBITMAP bmp, old;
    HFONT font, oldf;
    void *bits = NULL;
    RECT r;
    wchar_t wt[2048];
    unsigned char *img;
    int badge[8][3], nbadge = 0, k;
    int band, x, y, pad = 5, fh = h / 28 > 11 ? h / 28 : 11;
    D3D11_TEXTURE2D_DESC td;
    if (ov_tw != bw || ov_th != bh) {
        ov_release();
        memset(&td, 0, sizeof td);
        td.Width = (UINT)bw; td.Height = (UINT)bh; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &ov_tex)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)ov_tex, NULL, &ov_srv))) { ov_release(); return 0; }
        ov_tw = bw; ov_th = bh;
    }
    img = (unsigned char *)calloc((size_t)bw * bh, 4);
    if (!img) return 0;
    {   /* "\x01B x y K" lines are badges, the rest the strip's text */
        char text[2048], *o = text;
        const char *l = ov_text;
        nbadge = 0;
        while (*l) {
            const char *e = strchr(l, '\n');
            size_t n = e ? (size_t)(e - l) : strlen(l);
            int bx, by; char k;
            if (l[0] == 1 && sscanf(l + 1, "B %d %d %c", &bx, &by, &k) == 3 && nbadge < 8) {
                badge[nbadge][0] = bx; badge[nbadge][1] = by; badge[nbadge][2] = k; nbadge++;
            } else {
                if (o != text) *o++ = '\n';
                memcpy(o, l, n); o += n;
            }
            l += n + (e ? 1 : 0);
        }
        *o = 0;
        MultiByteToWideChar(CP_UTF8, 0, text, -1, wt, 2048);
    }
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    dc = CreateCompatibleDC(NULL);
    bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (!dc || !bmp || !bits) { if (bmp) DeleteObject(bmp); if (dc) DeleteDC(dc); free(img); return 0; }
    old = (HBITMAP)SelectObject(dc, bmp);
    font = CreateFontW(-fh, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Tahoma");
    oldf = (HFONT)SelectObject(dc, font);
    SetTextColor(dc, RGB(255, 255, 255));
    SetBkMode(dc, TRANSPARENT);
    r.left = pad; r.top = pad; r.right = w - pad; r.bottom = h;
    DrawTextW(dc, wt, -1, &r, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
    band = wt[0] ? r.bottom + pad : 0;
    r.left = pad; r.right = w - pad;
    DrawTextW(dc, wt, -1, &r, DT_CENTER | DT_WORDBREAK);
    GdiFlush();
    for (y = 0; y < band && y < h; y++)
        for (x = 0; x < w; x++) {
            const unsigned char *s = (const unsigned char *)bits + ((size_t)y * w + x) * 4;
            unsigned cov = s[0] > s[1] ? (s[0] > s[2] ? s[0] : s[2]) : (s[1] > s[2] ? s[1] : s[2]);
            unsigned char *d = img + ((size_t)(y + py) * bw + (x + px)) * 4;
            if (y + py >= bh || x + px >= bw) continue;
            d[0] = d[1] = d[2] = (unsigned char)cov;                    /* premultiplied white */
            d[3] = (unsigned char)(150 + cov * (255 - 150) / 255);      /* over a 60% black band */
        }
    SelectObject(dc, oldf); DeleteObject(font);
    SelectObject(dc, old); DeleteObject(bmp); DeleteDC(dc);
    for (k = 0; k < nbadge; k++) {   /* badges, in picture pixels, drawn into the back buffer's copy */
        unsigned char *sub = img + ((size_t)py * bw + px) * 4;
        int yy, xx;
        unsigned char *tmp = (unsigned char *)calloc((size_t)w * h, 4);
        if (!tmp) break;
        for (yy = 0; yy < h; yy++) memcpy(tmp + (size_t)yy * w * 4, sub + (size_t)yy * bw * 4, (size_t)w * 4);
        ov_badge(tmp, w, h, badge[k][0], badge[k][1], (char)badge[k][2]);
        for (yy = 0; yy < h; yy++) memcpy(sub + (size_t)yy * bw * 4, tmp + (size_t)yy * w * 4, (size_t)w * 4);
        free(tmp);
        (void)xx;
    }
    ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)ov_tex, 0, NULL, img, (UINT)bw * 4, 0);
    free(img);
    return 1;
}

static void ov_draw(int w, int h)
{
    D3D11_VIEWPORT vp;
    ID3D11ShaderResourceView *none = NULL;
    float bf[4] = { 0, 0, 0, 0 };
    if (!ov_text[0]) return;
    if (ov_ok < 0) ov_ok = ov_init();
    if (!ov_ok) return;
    if ((ov_dirty || ov_tw != bw || ov_th != bh) && !ov_build(w, h)) return;
    ov_dirty = 0;
    vp.TopLeftX = 0; vp.TopLeftY = 0; vp.Width = (float)bw; vp.Height = (float)bh; vp.MinDepth = 0; vp.MaxDepth = 1;
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &rtv, NULL);
    ID3D11DeviceContext_OMSetBlendState(ctx, ov_bs, bf, 0xFFFFFFFFu);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, NULL, 0);
    ID3D11DeviceContext_RSSetState(ctx, NULL);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, ov_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ov_ps, NULL, 0);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &ov_srv);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &ov_ss);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 1, &none);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
}

static int create_chain(void)
{
    DXGI_SWAP_CHAIN_DESC sd;
    IDXGIFactory *fac = NULL;
    HRESULT hr;
    memset(&sd, 0, sizeof sd);
    sd.BufferDesc.Width = 640;
    sd.BufferDesc.Height = 448;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 1;
    sd.OutputWindow = wnd;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    if (ext_dev) {   /* the GPU renderer's device: a swap chain from its own adapter's factory */
        IDXGIDevice *dd = NULL;
        IDXGIAdapter *ad = NULL;
        hr = E_FAIL;
        if (SUCCEEDED(ID3D11Device_QueryInterface(ext_dev, &IID_IDXGIDevice, (void **)&dd))) {
            if (SUCCEEDED(IDXGIDevice_GetAdapter(dd, &ad))) {
                if (SUCCEEDED(IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory, (void **)&fac))) {
                    hr = IDXGIFactory_CreateSwapChain(fac, (IUnknown *)ext_dev, &sd, &swap);
                    if (SUCCEEDED(hr)) IDXGIFactory_MakeWindowAssociation(fac, wnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
                    IDXGIFactory_Release(fac);
                    fac = NULL;
                }
                IDXGIAdapter_Release(ad);
            }
            IDXGIDevice_Release(dd);
        }
        if (FAILED(hr)) { swap = NULL; return 0; }
        dev = ext_dev; ID3D11Device_AddRef(dev);
        ID3D11Device_GetImmediateContext(dev, &ctx);
        bw = 640; bh = 448;
        return 1;
    }
    hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &swap,
                                       &dev, NULL, &ctx);
    if (FAILED(hr))   /* no usable GPU driver: Windows' software rasterizer still shows the picture */
        hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &swap,
                                           &dev, NULL, &ctx);
    if (FAILED(hr)) { release_chain(); return 0; }
    /* our own Alt+Enter (borderless), not DXGI's exclusive full screen at the PS2 resolution */
    if (SUCCEEDED(IDXGISwapChain_GetParent(swap, &IID_IDXGIFactory, (void **)&fac))) {
        IDXGIFactory_MakeWindowAssociation(fac, wnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        IDXGIFactory_Release(fac);
    }
    bw = 640; bh = 448;
    return 1;
}

/* Back buffer shaped like a cw x ch window (in picture pixels) with a w x h picture centred in it at the TV's 4:3. */
void display_layout(int w, int h, int cw_, int ch_, int *nw, int *nh, int *x, int *y)
{
    double par = (4.0 / 3.0) / ((double)w / h);   /* how wide one picture pixel is on the TV */
    double win = (double)(cw_ > 0 ? cw_ : 1) / (ch_ > 0 ? ch_ : 1);
    *nw = w; *nh = h;
    if ((double)h * win / par >= w) *nw = (int)((double)h * win / par + 0.5);
    else *nh = (int)((double)w * par / win + 0.5);
    if (*nw > 4096) *nw = 4096;
    if (*nh > 4096) *nh = 4096;
    *x = (*nw - w) / 2; *y = (*nh - h) / 2;
}

/* black back buffer, the picture copied into its place */
static void draw_into(ID3D11DeviceContext *c, ID3D11RenderTargetView *target, ID3D11Resource *tex,
                      const hw_u32 *rgba, int w, int h, int x, int y)
{
    static const float black[4] = { 0, 0, 0, 1 };
    D3D11_BOX box;
    ID3D11DeviceContext_ClearRenderTargetView(c, target, black);
    box.left = (UINT)x; box.top = (UINT)y; box.front = 0;
    box.right = (UINT)(x + w); box.bottom = (UINT)(y + h); box.back = 1;
    ID3D11DeviceContext_UpdateSubresource(c, tex, 0, &box, rgba, (UINT)w * 4, 0);
}

static int layout(int w, int h)
{
    int nw, nh;
    ID3D11Texture2D *back = NULL;
    display_layout(w, h, cw, ch, &nw, &nh, &px, &py);
    if (nw != bw || nh != bh || !rtv) {
        if (rtv) { ID3D11RenderTargetView_Release(rtv); rtv = NULL; }
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
        if (FAILED(IDXGISwapChain_ResizeBuffers(swap, 1, (UINT)nw, (UINT)nh, DXGI_FORMAT_R8G8B8A8_UNORM, 0))) return 0;
        if (FAILED(IDXGISwapChain_GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&back))) return 0;
        ID3D11Device_CreateRenderTargetView(dev, (ID3D11Resource *)back, NULL, &rtv);
        ID3D11Texture2D_Release(back);
        if (!rtv) return 0;
        bw = nw; bh = nh;
    }
    return 1;
}

static void toggle_full(void)
{
    if (!full) {
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        GetWindowRect(wnd, &saved_rect);
        saved_style = GetWindowLongW(wnd, GWL_STYLE);
        GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongW(wnd, GWL_STYLE, (saved_style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(wnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        full = 1;
    } else {
        SetWindowLongW(wnd, GWL_STYLE, saved_style);
        SetWindowPos(wnd, NULL, saved_rect.left, saved_rect.top, saved_rect.right - saved_rect.left,
                     saved_rect.bottom - saved_rect.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER);
        full = 0;
    }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_CLOSE: quit = 1; return 0;
    case WM_SETFOCUS: focused = 1; break;
    case WM_KILLFOCUS: focused = 0; break;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED && LOWORD(lp) && HIWORD(lp)) { cw = LOWORD(lp); ch = HIWORD(lp); }
        break;
    case WM_KEYDOWN:
        if (wp == VK_F12 && !(lp & 0x40000000)) f12 = 1;
        if (wp == VK_F11 && !(lp & 0x40000000)) toggle_full();
        break;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && !(lp & 0x40000000)) { toggle_full(); return 0; }
        if (wp == VK_F10) return 0;
        break;
    case WM_SYSCHAR: if (wp == VK_RETURN) return 0; break;   /* no beep on Alt+Enter */
    default: break;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int display_open(int scale)
{
    WNDCLASSW wc;
    RECT r, work;
    int s = scale > 0 ? scale : 1;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));    /* the release exe's icon (loader/CMakeLists.txt) */
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"DotRPCWindow";
    RegisterClassW(&wc);
    /* 4:3 like the TV, as large as asked but inside the screen's work area */
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    for (;; s--) {
        r.left = 0; r.top = 0; r.right = 640 * s; r.bottom = 480 * s;
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        if (s <= 1 || (r.right - r.left <= work.right - work.left && r.bottom - r.top <= work.bottom - work.top)) break;
    }
    wnd = CreateWindowExW(0, wc.lpszClassName, L"Yu-Gi-Oh! The Duelists of the Roses - PC", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                          CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    if (!wnd) return 0;
    /* title bar and taskbar: the icon's own small and large pictures, not one scaled */
    {
        HICON sm = (HICON)LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                     GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        HICON big = (HICON)LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                      GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        if (sm) SendMessageW(wnd, WM_SETICON, ICON_SMALL, (LPARAM)sm);
        if (big) SendMessageW(wnd, WM_SETICON, ICON_BIG, (LPARAM)big);
    }
    GetClientRect(wnd, &r);
    if (r.right > 0 && r.bottom > 0) { cw = r.right; ch = r.bottom; }
    if (!create_chain()) { DestroyWindow(wnd); wnd = NULL; return 0; }
    focused = GetForegroundWindow() == wnd;
    {   /* DotR-PC.ini window=maximized | fullscreen (DOTR_WINDOW): start maximized, or in the borderless full screen
         * Alt+Enter gives */
        const char *ws = getenv("DOTR_WINDOW");
        if (ws && !strcmp(ws, "fullscreen")) toggle_full();
        else if (ws && !strcmp(ws, "maximized")) { ShowWindow(wnd, SW_MAXIMIZE); max_tries = 1; }
    }
    return 1;
}

void display_close(void)
{
    release_chain();
    if (wnd) DestroyWindow(wnd);
    wnd = NULL;
}

void display_present(const hw_u32 *rgba, int w, int h)
{
    ID3D11Texture2D *back = NULL;
    HRESULT hr;
    if (!wnd || w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    if (!swap && !create_chain()) return;   /* after a device loss: try again every frame */
    if (!layout(w, h)) return;
    if (FAILED(IDXGISwapChain_GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&back))) return;
    draw_into(ctx, rtv, (ID3D11Resource *)back, rgba, w, h, px, py);
    ID3D11Texture2D_Release(back);
    hr = IDXGISwapChain_Present(swap, 0, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) release_chain();
}

void display_present_texture(void *texture, int w, int h)
{
    static const float black[4] = { 0, 0, 0, 1 };
    ID3D11Texture2D *back = NULL;
    D3D11_BOX box;
    HRESULT hr;
    if (!wnd || !texture || w <= 0 || h <= 0 || w > 4096 || h > 4096) return;
    if (!swap && !create_chain()) return;
    if (!layout(w, h)) return;
    if (FAILED(IDXGISwapChain_GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&back))) return;
    ID3D11DeviceContext_ClearRenderTargetView(ctx, rtv, black);
    box.left = 0; box.top = 0; box.front = 0; box.right = (UINT)w; box.bottom = (UINT)h; box.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)back, 0, (UINT)px, (UINT)py, 0,
                                              (ID3D11Resource *)texture, 0, &box);
    ID3D11Texture2D_Release(back);
    ov_draw(w, h);
    hr = IDXGISwapChain_Present(swap, 0, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) release_chain();
}

void display_pump(void)
{
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    /* window=maximized: under Wine with a Wayland desktop (KDE on the Steam Deck) a maximize asked for right after
     * the window is made can come before the window manager has taken the window, and is dropped. Asked again
     * every quarter second (this runs each field) until the window is maximized, for at most 3 seconds; once it
     * has been, a window the player makes smaller stays so. */
    if (max_tries && wnd && !full) {
        if (IsZoomed(wnd)) max_tries = 0;
        else if (++max_tries > 180) max_tries = 0;
        else if (max_tries % 15 == 0) ShowWindow(wnd, SW_MAXIMIZE);
    }
}

int display_focused(void) { return focused; }
int display_quit(void) { return quit; }
int display_take_f12(void) { int v = f12; f12 = 0; return v; }

double display_now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* Headless check of the present path without a window: a device (GPU, else WARP), an off-screen render target
 * shaped as the back buffer for a cw x ch window, the same draw_into as the window, read back through a staging
 * texture. Returns 0 when every pixel is right, else a code saying what failed. */
int display_selftest(const hw_u32 *rgba, int w, int h, int cw_, int ch_, int *mismatches)
{
    ID3D11Device *d = NULL;
    ID3D11DeviceContext *c = NULL;
    ID3D11Texture2D *tex = NULL, *stage = NULL;
    ID3D11RenderTargetView *target = NULL;
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE m;
    int nw, nh, x, y, i, j, bad = 0, rc = 0;
    *mismatches = 0;
    display_layout(w, h, cw_, ch_, &nw, &nh, &x, &y);
    if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &d, NULL, &c)) &&
        FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &d, NULL, &c)))
        return 1;
    memset(&td, 0, sizeof td);
    td.Width = (UINT)nw; td.Height = (UINT)nh; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(d, &td, NULL, &tex))) { rc = 2; goto out; }
    if (FAILED(ID3D11Device_CreateRenderTargetView(d, (ID3D11Resource *)tex, NULL, &target))) { rc = 3; goto out; }
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(ID3D11Device_CreateTexture2D(d, &td, NULL, &stage))) { rc = 4; goto out; }
    draw_into(c, target, (ID3D11Resource *)tex, rgba, w, h, x, y);
    ID3D11DeviceContext_CopyResource(c, (ID3D11Resource *)stage, (ID3D11Resource *)tex);
    if (FAILED(ID3D11DeviceContext_Map(c, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &m))) { rc = 5; goto out; }
    for (j = 0; j < nh; j++) {
        const hw_u32 *row = (const hw_u32 *)((const BYTE *)m.pData + (size_t)j * m.RowPitch);
        for (i = 0; i < nw; i++) {
            int in = i >= x && i < x + w && j >= y && j < y + h;
            hw_u32 want = in ? rgba[(j - y) * w + (i - x)] : 0xFF000000u;
            if (row[i] != want) bad++;
        }
    }
    ID3D11DeviceContext_Unmap(c, (ID3D11Resource *)stage, 0);
    *mismatches = bad;
    if (bad) rc = 6;
out:
    if (stage) ID3D11Texture2D_Release(stage);
    if (target) ID3D11RenderTargetView_Release(target);
    if (tex) ID3D11Texture2D_Release(tex);
    if (c) ID3D11DeviceContext_Release(c);
    if (d) ID3D11Device_Release(d);
    return rc;
}

/* ---- picture recorder (DotR-PC.ini recorder=<n>, DOTR_RECORDER): the last n new pictures kept on the GPU ----------
 * For glitches that last a frame or two (a flash, a flicker): each new picture the GPU renderer presents is copied,
 * GPU to GPU (cheap: no read-back, no wait), into a ring of n textures; a report (L3 + R3, F12) writes them out as
 * rec_NNN.bmp, oldest first, with the time of each in rec.txt. Off by default (n textures of the picture's size:
 * ~1.2 MB each of GPU memory). Game thread only, like the present. */
typedef struct rec_slot { ID3D11Texture2D *tex; int w, h; double t; unsigned seq; } rec_slot;
static rec_slot *rec;
static int rec_n = -1;
static unsigned rec_seq;

void display_record_texture(void *texture, int w, int h)
{
    rec_slot *s;
    D3D11_TEXTURE2D_DESC td;
    D3D11_BOX box;
    if (rec_n < 0) {
        const char *e = getenv("DOTR_RECORDER");
        rec_n = e ? atoi(e) : 0;
        if (rec_n > 600) rec_n = 600;
        if (rec_n > 0 && !(rec = (rec_slot *)calloc((size_t)rec_n, sizeof *rec))) rec_n = 0;
        if (rec_n > 0) hw_log(2, "display: recording the last %d pictures for reports", rec_n);
    }
    if (rec_n <= 0 || !texture || !dev || !ctx || w <= 0 || h <= 0) return;
    s = &rec[rec_seq % (unsigned)rec_n];
    if (s->tex && (s->w < w || s->h < h)) { ID3D11Texture2D_Release(s->tex); s->tex = NULL; }
    if (!s->tex) {
        ID3D11Texture2D_GetDesc((ID3D11Texture2D *)texture, &td);
        td.Width = (UINT)w; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = 0; td.CPUAccessFlags = 0; td.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &s->tex))) { s->tex = NULL; return; }
        s->w = w; s->h = h;
    }
    box.left = 0; box.top = 0; box.front = 0; box.right = (UINT)w; box.bottom = (UINT)h; box.back = 1;
    ID3D11DeviceContext_CopySubresourceRegion(ctx, (ID3D11Resource *)s->tex, 0, 0, 0, 0, (ID3D11Resource *)texture, 0, &box);
    s->w = w; s->h = h; s->t = display_now_ms(); s->seq = ++rec_seq;
}

int gfx_write_bmp(const char *path, const hw_u32 *rgba, int w, int h);

/* write the recording into dir (rec_000.bmp ... oldest first); the number of pictures written */
int display_dump_recording(const char *dir)
{
    unsigned first, i;
    int written = 0;
    char path[MAX_PATH];
    FILE *idx;
    hw_u32 *buf = NULL;
    size_t cap = 0;
    double t_last;
    if (rec_n <= 0 || !rec_seq || !dev || !ctx) return 0;
    first = rec_seq > (unsigned)rec_n ? rec_seq - (unsigned)rec_n : 0;
    t_last = rec[(rec_seq - 1) % (unsigned)rec_n].t;
    snprintf(path, sizeof path, "%s\\rec.txt", dir);
    idx = fopen(path, "w");
    if (idx) fprintf(idx, "the last %u new pictures before the report, oldest first (ms before the newest)\n", rec_seq - first);
    for (i = first; i < rec_seq; i++) {
        rec_slot *s = &rec[i % (unsigned)rec_n];
        ID3D11Texture2D *stage = NULL;
        D3D11_TEXTURE2D_DESC td;
        D3D11_MAPPED_SUBRESOURCE m;
        int y, x, bgra;
        if (!s->tex) continue;
        ID3D11Texture2D_GetDesc(s->tex, &td);
        bgra = td.Format == DXGI_FORMAT_B8G8R8A8_UNORM || td.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &stage))) continue;
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)stage, (ID3D11Resource *)s->tex);
        if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &m))) {
            if ((size_t)s->w * (size_t)s->h > cap) { free(buf); cap = (size_t)s->w * (size_t)s->h; buf = (hw_u32 *)malloc(cap * 4); }
            if (buf) {
                for (y = 0; y < s->h; y++) {
                    const hw_u32 *row = (const hw_u32 *)((const unsigned char *)m.pData + (size_t)y * m.RowPitch);
                    for (x = 0; x < s->w; x++) {
                        hw_u32 p = row[x];
                        buf[y * s->w + x] = bgra ? ((p & 0xFF00FF00u) | ((p >> 16) & 0xFF) | ((p & 0xFF) << 16)) : p;
                    }
                }
                snprintf(path, sizeof path, "%s\\rec_%03d.bmp", dir, written);
                if (gfx_write_bmp(path, buf, s->w, s->h)) {
                    if (idx) fprintf(idx, "rec_%03d.bmp  %8.1f ms\n", written, s->t - t_last);
                    written++;
                }
            }
            ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)stage, 0);
        }
        ID3D11Texture2D_Release(stage);
    }
    free(buf);
    if (idx) fclose(idx);
    return written;
}
