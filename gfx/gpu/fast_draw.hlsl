// fast_draw.hlsl - renderer=fast: GS triangles and sprites through the GPU's own rasterizer, depth test and
// blending (fast.c). The texture function, fog and alpha test follow the GS's integer rules (as draw.hlsl's
// put_pixel); coverage, depth interpolation and the blend arithmetic are the hardware's, so close but not exact.

cbuffer fastc : register(b0)
{
    float2 rt_size;      // render target size (pixels)
    uint   flags;        // F_* below
    int    tfx;
    int    tw, th;       // texture size, log2
    int    wms, wmt;
    int    minu, maxu, minv, maxv;
    int    atst, aref;
    uint   fogcol;       // r | g << 8 | b << 16
    uint   dimx_lo, dimx_hi;
    int    blend_c;      // 0 As, 2 FIX (the blend's C)
    int    fix;
    int    ks_mode;      // the source colour's factor: 0 none, 1 C, 2 1, 3 1 - C, 4 1 + C (the destination's is the blend state's)
    int    pabe_one;     // PABE: a pixel without alpha bit 7 is not blended; its SRC1 value (0 or 1) that makes the blend leave Cs
    int    dfactor;      // the hardware blend's destination factor: 0 zero, 1 one, 2 SRC1 alpha, 3 1 - SRC1 alpha
    int    bop;          // its op: 0 add, 1 source - destination, 2 destination - source
    uint   rtex;         // the texture is a render target sampled directly (its PSM; 0: the decoded texture)
    uint   ta0, ta1, aem;   // TEXA, for a render target sampled as a 16- or 24-bit texture
    uint   prog;            // F_PROG: the blend's A | B << 2 | C << 4 | D << 6, | 256 on a 24-bit frame buffer
};

// Colour targets hold (c + KLO) / KDEN for colour values c (0-255): R16G16B16A16_UNORM clamps exactly at 255 as the
// GS does, and keeps values down to -KLO (the blend's truncation bias below). fast_conv.hlsl converts the same way.
#define KLO 16.0f
#define KDEN 271.0f

#define F_TME   1u
#define F_FST   2u
#define F_FGE   4u
#define F_ATE   8u
#define F_ABE   16u
#define F_TCC   32u
#define F_LIN   64u      // bilinear (MMAG)
#define F_FBA   128u
#define F_FB16  256u     // a 16-bit frame buffer: dither and quantize when not blending
#define F_DTHE  512u
#define F_PABE  1024u
#define F_DIRECT 2048u   // blending done here (the destination's factor is 0): no hardware blend
#define F_DITHER_SRC 4096u   // hardware blend: dither and the truncation's bias on the source part
#define F_REVSUB 8192u       // ... whose op is destination - source
#define F_PROG 16384u        // any blend, worked out here from dstc (a copy of the target under the primitive)

Texture2D<uint4> tex : register(t0);   // the decoded texture (R8G8B8A8_UINT), 2^tw x 2^th
Texture2D<float4> rtx : register(t1);  // or a render target with the texture's layout and format (fast.c), (c + KLO) / KDEN
Texture2D<float4> dstc : register(t2); // F_PROG: the target as the queued draws left it under this primitive

struct VIn {
    float3 pos : POSITION;    // x, y in pixels (the sample point at the pixel's centre), z for the depth buffer
    float4 col : COLOR;       // 0-255
    float  fog : FOG;         // 0-255
    float3 stq : TEXCOORD;    // STQ, or U V (texels) and 1 with FST
    float4 sp0 : SPRITE0;     // a sprite (sp1.w = 1): sprite_rows' first column, tx0, du, y0 (1/16 rows)
    float4 sp1 : SPRITE1;     //   y1, t0, t1
};
struct VOut {
    float4 pos : SV_Position;
    noperspective float4 col : COLOR;
    noperspective float  fog : FOG;
    noperspective float3 stq : TEXCOORD;
    nointerpolation float4 sp0 : SPRITE0;
    nointerpolation float4 sp1 : SPRITE1;
};

VOut vs_main(VIn i)
{
    VOut o;
    o.pos = float4(i.pos.x / rt_size.x * 2.0f - 1.0f, 1.0f - i.pos.y / rt_size.y * 2.0f, i.pos.z, 1.0f);
    o.col = i.col; o.fog = i.fog; o.stq = i.stq; o.sp0 = i.sp0; o.sp1 = i.sp1;
    return o;
}

int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

int wrapc(int c, int size, int mode, int mn, int mx)
{
    if (mode == 0) return c & (size - 1);
    if (mode == 1) return c < 0 ? 0 : c >= size ? size - 1 : c;
    if (mode == 2) return c < mn ? mn : c > mx ? mx : c;
    return (c & mn) | mx;
}

uint texel(int x, int y)
{
    if (rtex) {   // a render target read as the GS reads that buffer as a texture: 5-bit fields, TEXA for the alpha
        float4 v = rtx.Load(int3(x, y, 0));
        uint3 c = (uint3)clamp(round(v.rgb * KDEN - KLO), 0.0f, 255.0f);
        uint a8 = (uint)round(v.a * 255.0f), a;
        if (rtex == 0x02u || rtex == 0x0Au) {
            c = min((c + 4) >> 3, 31u) << 3;
            a = a8 >= 128 ? ta1 : ((aem && c.r == 0 && c.g == 0 && c.b == 0) ? 0 : ta0);
        } else if (rtex == 0x01u) a = (aem && c.r == 0 && c.g == 0 && c.b == 0) ? 0 : ta0;
        else a = a8;
        return c.r | (c.g << 8) | (c.b << 16) | (a << 24);
    }
    uint4 t = tex.Load(int3(x, y, 0));
    return t.r | (t.g << 8) | (t.b << 16) | (t.a << 24);
}

// sample(): nearest takes the lower texel on a border, bilinear the four around u - 0.5 with 4-bit weights (gs_draw.c)
// The float product x * y's rounding error, exactly (Dekker's split: no fused multiply-add needed)
float prod_err(float x, float y, float p)
{
    precise float xh = 4097.0f * x; xh = xh - (xh - x);
    precise float xl = x - xh;
    precise float yh = 4097.0f * y; yh = yh - (yh - y);
    precise float yl = y - yh;
    precise float e = ((xh * yh - p) + xh * yl + xl * yh) + xl * yl;
    return e;
}

// a - q * b for q near a / b, exactly enough to compare (the product's part exact, a - p exact by Sterbenz)
float resid(float a, float q, float b)
{
    precise float p = q * b;
    precise float r = (a - p) - prod_err(q, b, p);
    return r;
}

// a / b correctly rounded, as the exact renderer's double division rounded to float gives it (double has more than
// twice float's bits, so that double rounding is harmless; a quotient of floats is never exactly halfway): the GPU's
// float division (D3D allows 2.5 ulp) stepped toward the true quotient while the next float leaves a smaller
// remainder. fp64 division here cost a quarter of a heavy battle effect's GPU time on the Deck (Rhaimundos of the Red
// Sword: 225 -> ~175 ms a picture).
float div_rn(float a, float b)
{
    if (a == 0.0f || b == 0.0f) return a / b;
    float sg = ((a < 0.0f) != (b < 0.0f)) ? -1.0f : 1.0f;
    precise float aa = abs(a), bb = abs(b);
    precise float q = aa / bb;
    float r = resid(aa, q, bb);
    [unroll] for (int k = 0; k < 2; k++) {   // remainder > 0: the quotient is above q
        float qn = asfloat(r > 0.0f ? asuint(q) + 1u : asuint(q) - 1u);
        float rn = resid(aa, qn, bb);
        if (abs(rn) < abs(r)) { q = qn; r = rn; }
    }
    return sg * q;
}

uint sample_tex(float u, float v)
{
    int w = 1 << tw, h = 1 << th;
    if (!(flags & F_LIN)) {
        int x = wrapc((int)ceil(u) - 1, w, wms, minu, maxu);
        int y = wrapc((int)ceil(v) - 1, h, wmt, minv, maxv);
        return texel(x, y);
    } else {
        float fu = u - 0.5f, fv = v - 0.5f;
        int x0 = (int)floor(fu), y0 = (int)floor(fv);
        int au = (int)((fu - (float)x0) * 16.0f), av = (int)((fv - (float)y0) * 16.0f);
        int xa = wrapc(x0, w, wms, minu, maxu), xb = wrapc(x0 + 1, w, wms, minu, maxu);
        int ya = wrapc(y0, h, wmt, minv, maxv), yb = wrapc(y0 + 1, h, wmt, minv, maxv);
        uint t00 = texel(xa, ya), t10 = texel(xb, ya), t01 = texel(xa, yb), t11 = texel(xb, yb);
        uint outv = 0;
        [unroll] for (int k = 0; k < 32; k += 8) {
            int c00 = (t00 >> k) & 0xFF, c10 = (t10 >> k) & 0xFF, c01 = (t01 >> k) & 0xFF, c11 = (t11 >> k) & 0xFF;
            int top = c00 * (16 - au) + c10 * au, bot = c01 * (16 - au) + c11 * au;
            outv |= (uint)((top * (16 - av) + bot * av) >> 8) << k;
        }
        return outv;
    }
}

int dimx(int x, int y)
{
    uint i = (uint)((y & 3) * 4 + (x & 3)), w = i < 8 ? dimx_lo : dimx_hi, n = (w >> ((i & 7) * 4)) & 0xF;
    return n >= 8 ? (int)n - 16 : (int)n;
}

struct POut {
    float4 c0 : SV_Target0;
    float4 c1 : SV_Target1;   // dual-source: .a is the blend's C / 128 (SRC1_ALPHA)
};

POut ps_main(VOut i)
{
    POut o;
    int x = (int)i.pos.x, y = (int)i.pos.y;
    int r = (int)i.col.r, g = (int)i.col.g, b = (int)i.col.b, a = (int)i.col.a, cc;
    if (flags & F_TME) {
        float u, v;
        uint t;
        int tr, tg, tb, ta;
        if (i.sp1.w != 0.0f) {   // a sprite: u v as sprite_rows steps them (draw.hlsl sprite_pixel), exact on texel edges
            int sy0 = (int)i.sp0.w, sy1 = (int)i.sp1.x;
            precise float st0 = i.sp1.y, st1 = i.sp1.z;
            precise float ty = (sy1 == sy0) ? st0 : st0 + div_rn((st1 - st0) * (float)((y << 4) - sy0), (float)(sy1 - sy0));
            precise float tx = i.sp0.y + i.sp0.z * (float)(x - (int)i.sp0.x);
            u = tx / 16.0f; v = ty / 16.0f;
        } else if (flags & F_FST) { u = i.stq.x; v = i.stq.y; }
        else {
            float q = i.stq.z == 0.0f ? 1.0f : i.stq.z;
            u = i.stq.x / q * (float)(1 << tw);
            v = i.stq.y / q * (float)(1 << th);
        }
        t = sample_tex(u, v);
        tr = t & 0xFF; tg = (t >> 8) & 0xFF; tb = (t >> 16) & 0xFF; ta = t >> 24;
        if (tfx == 0) {
            r = clamp255((r * tr) >> 7); g = clamp255((g * tg) >> 7); b = clamp255((b * tb) >> 7);
            a = (flags & F_TCC) ? clamp255((a * ta) >> 7) : a;
        } else if (tfx == 1) {
            r = tr; g = tg; b = tb; a = (flags & F_TCC) ? ta : a;
        } else if (tfx == 2) {
            r = clamp255(((r * tr) >> 7) + a); g = clamp255(((g * tg) >> 7) + a); b = clamp255(((b * tb) >> 7) + a);
            a = (flags & F_TCC) ? clamp255(ta + a) : a;
        } else {
            r = clamp255(((r * tr) >> 7) + a); g = clamp255(((g * tg) >> 7) + a); b = clamp255(((b * tb) >> 7) + a);
            a = (flags & F_TCC) ? ta : a;
        }
    }
    if (flags & F_FGE) {
        int f = (int)i.fog;
        r = (f * r + (255 - f) * (int)(fogcol & 0xFF)) >> 8;
        g = (f * g + (255 - f) * (int)((fogcol >> 8) & 0xFF)) >> 8;
        b = (f * b + (255 - f) * (int)((fogcol >> 16) & 0xFF)) >> 8;
    }
    if (flags & F_ATE) {   // fast.c takes only AFAIL=KEEP here: a failing pixel writes nothing
        bool passed;
        switch (atst) {
        case 0: passed = false; break;
        case 1: passed = true; break;
        case 2: passed = a < aref; break;
        case 3: passed = a <= aref; break;
        case 4: passed = a == aref; break;
        case 5: passed = a >= aref; break;
        case 6: passed = a > aref; break;
        default: passed = a != aref; break;
        }
        if (!passed) discard;
    }
    if (flags & F_PROG) {   // the GS's blend exactly: Cv = ((A - B) * C >> 7) + D, any A B C D (fast.c F_PROG)
        float4 dv = dstc.Load(int3(x, y, 0));
        int3 cs = int3(r, g, b), cd = (int3)clamp(round(dv.rgb * KDEN - KLO), 0.0f, 255.0f), cv;
        int ad = (int)round(dv.a * 255.0f);
        uint pa = prog & 3u, pb = (prog >> 2) & 3u, pc = (prog >> 4) & 3u, pd = (prog >> 6) & 3u;
        if (prog & 256u) ad = 0x80;                          // PSMCT24: no alpha, read as 1.0
        else if (flags & F_FB16) {                           // PSMCT16: its one alpha bit, 5-bit colours as written back
            ad = (ad & 0x80) ? 0x80 : 0;
            cd = min((cd + 4) >> 3, 31) << 3;
        }
        int3 va = pa == 0u ? cs : pa == 1u ? cd : int3(0, 0, 0);
        int3 vb = pb == 0u ? cs : pb == 1u ? cd : int3(0, 0, 0);
        int3 vd = pd == 0u ? cs : pd == 1u ? cd : int3(0, 0, 0);
        int c = pc == 0u ? a : pc == 1u ? ad : fix;            // (C = 3, reserved: FIX, as the exact renderer)
        if ((flags & F_PABE) && !(a & 0x80)) cv = cs;        // PABE: not blended
        else cv = (((va - vb) * c) >> 7) + vd;
        if ((flags & F_FB16) && (flags & F_DTHE)) cv += dimx(x, y);
        cv = clamp(cv, 0, 255);                              // COLCLAMP (fast.c takes only that)
        if (flags & F_FB16) cv &= 0xF8;
        if (flags & F_FBA) a |= 0x80;
        o.c0 = float4(((float3)cv + KLO) / KDEN, (float)(a & 0xFF) / 255.0f);
        o.c1 = float4(0, 0, 0, 0);
        return o;
    }
    cc = blend_c == 0 ? a : fix;
    o.c1 = float4(0, 0, 0, (float)cc / 128.0f);
    float3 src = float3(r, g, b);   // the source part for the target (set from r g b below unless worked out here)
    bool exact_src = false;
    if (flags & F_ABE) {
        bool off = (flags & F_PABE) && !(a & 0x80);   // PABE: not blended
        if (!off && !(flags & F_DIRECT) && dfactor >= 2) {
            // The GS floors the whole (A - B) * C >> 7, destination included; the hardware works the destination's
            // share out exactly. So the source's share is left unfloored and what the floor takes on average comes
            // off it (a black overlay fading the picture: its source share is 0, the floor of a negative product).
            float c = (float)cc / 128.0f;
            src = ks_mode == 0 ? float3(0, 0, 0) : ks_mode == 1 ? src * c : ks_mode == 3 ? src * (1.0f - c) :
                  ks_mode == 4 ? src * (1.0f + c) : src;
            {   // the floor takes a multiple of g / 128 (g: C's lowest set bit), (1 - g / 128) / 2 on average: 0 at C = 128
                int g = cc == 0 ? 128 : min(cc & -cc, 128);
                float loss = 0.5f * (1.0f - (float)g / 128.0f);
                src += (bop == 2) ? loss : -loss;
            }
            exact_src = true;
        }
        if (off) o.c1.a = (float)pabe_one;
        else if (ks_mode == 0) { r = 0; g = 0; b = 0; }
        else if (ks_mode == 1) { r = (r * cc) >> 7; g = (g * cc) >> 7; b = (b * cc) >> 7; }
        else if (ks_mode == 3) { r = (r * (128 - cc)) >> 7; g = (g * (128 - cc)) >> 7; b = (b * (128 - cc)) >> 7; }
        else if (ks_mode == 4) { r = r + ((r * cc) >> 7); g = g + ((g * cc) >> 7); b = b + ((b * cc) >> 7); }
        if (flags & F_DIRECT) { r = clamp255(r); g = clamp255(g); b = clamp255(b); }
    }
    float bias = 0.0f;
    if ((flags & F_FB16) && (!(flags & F_ABE) || (flags & F_DIRECT))) {   // not blended by the hardware: as the GS stores it
        if (flags & F_DTHE) { int dv = dimx(x, y); r = clamp255(r + dv); g = clamp255(g + dv); b = clamp255(b + dv); }
        r &= 0xF8; g &= 0xF8; b &= 0xF8;
    } else if ((flags & (F_FB16 | F_ABE)) == (F_FB16 | F_ABE) && (flags & F_DITHER_SRC)) {
        // The GS dithers each blended value and keeps 5 bits of it, and the next layer blends with that. The hardware
        // adds source and destination parts, so the dither goes into the source part, with -3.5 for what the
        // truncation takes on average; the write-back rounds (fast_conv). One layer over opaque pixels comes out as
        // the GS's; deep stacks drift a little (the intro's ~76 cloud layers: 1-2% darker; -3 would fix them and put
        // every eighth pixel of a single overlay one step too bright).
        bias = ((flags & F_DTHE) ? (float)dimx(x, y) : 0.0f) - 3.5f;
        if (flags & F_REVSUB) bias = -bias;   // destination - source: the source part takes it negated
    }
    if (flags & F_FBA) a |= 0x80;
    if (!exact_src) src = float3(r, g, b);
    {   // the source part in the target's offset scale: the destination's offset times its factor is taken off again
        float f = dfactor == 0 ? 0.0f : dfactor == 1 ? 1.0f : dfactor == 2 ? o.c1.a : 1.0f - o.c1.a;
        float k = bop == 0 ? KLO * (1.0f - f) : bop == 1 ? KLO * (1.0f + f) : -KLO * (1.0f - f);
        o.c0 = float4(((src + bias) + k) / KDEN, (float)(a & 0xFF) / 255.0f);
    }
    return o;
}
