// nr.hlsl - the native renderer's Direct3D 11 shaders (nr_d3d11.c): a state of nr.h's nr_state on a triangle list
// (vs_main, ps_main) or on a model's strips (vs_model, ps_model: the transform, light and fog on the GPU).
// The colour arithmetic is the game's (integers, 128 = 1.0), so pictures come out as the emulated path draws them.

cbuffer nrc : register(b0)
{
    float2 size;                 // the target, pixels
    int2   pad_size;
    int    textured, linear_, tex_func, tex_alpha;
    int    wrap_u, wrap_v, blend, alpha_test;
    int    min_u, max_u, min_v, max_v;
    int    alpha_ref, five_bit;
    uint   dither0, dither1;
    int    tw, th, set_alpha, image_five_bit;
    int    use_image, image_alpha, image_a0, image_a1;
    int    image_black0, fog_on, image_w, image_page;
    float3 fog_rgb; int pad0;
};

Texture2D<uint4> tex : register(t0);
Texture2D<float4> image : register(t1);     // instead: a target's picture

// A colour target (R16G16B16A16_UNORM) holds (value + OFFSET) / SCALE: clamped at 255 as the PS2 does, with room below 0
// for what truncation takes off a blend on average (shade). Alpha: / 255. nr_d3d11.c reads and writes them so too.
static const float OFFSET = 16.0f, SCALE = 271.0f;

int3 five_bits(float3 v) { return min((int3)floor((clamp(v, 0.0f, 255.0f) + 4.0f) / 8.0f), 31) << 3; }   // as such a target keeps it

struct VIn  { float3 pos : POSITION; float4 col : COLOR; float3 uvq : TEXCOORD; float fog : FOG; };
struct VOut { float4 pos : SV_Position; noperspective float4 col : COLOR; noperspective float3 uvq : TEXCOORD; noperspective float fog : FOG; };

VOut vs_main(VIn i)
{
    VOut o;
    // pixel (x, y) is sampled at (x, y): half a pixel on, where the rasterizer samples
    o.pos = float4((i.pos.x + 0.5f) / size.x * 2.0f - 1.0f, 1.0f - (i.pos.y + 0.5f) / size.y * 2.0f, i.pos.z, 1.0f);
    o.col = i.col; o.uvq = i.uvq; o.fog = i.fog;
    return o;
}

int wrapc(int c, int n, int mode, int mn, int mx)
{
    if (mode == 0) return c & (n - 1);
    if (mode == 1) return clamp(c, 0, n - 1);
    if (mode == 2) return clamp(c, mn, mx);
    return (c & mn) | mx;
}

int4 texel(int x, int y)
{
    int3 p = int3(wrapc(x, tw, wrap_u, min_u, max_u), wrapc(y, th, wrap_v, min_v, max_v), 0);
    if (!use_image) return (int4)tex.Load(p);
    if (p.x >= image_w) { p.y += p.x / image_w * image_page; p.x %= image_w; }   // as the PS2's memory goes on
    float4 v = image.Load(p);
    float3 s = v.rgb * SCALE - OFFSET;
    int3 c = image_five_bit ? five_bits(s) : (int3)clamp(round(s), 0.0f, 255.0f);
    int a = (int)round(v.a * 255.0f);
    if (image_alpha != 0)
        a = (image_alpha == 1 && a >= 128) ? image_a1 : (image_black0 && !any(c)) ? 0 : image_a0;
    return int4(c, a);
}

int4 sample_tex(float2 uv)
{
    if (!linear_) {              // a point on a texel border takes the lower texel (the slack: interpolation rounding)
        int2 p = (int2)ceil(uv - 1.0f / 512.0f) - 1;
        return texel(p.x, p.y);
    }
    float2 f = uv - 0.5f;
    int2 p = (int2)floor(f), w = (int2)((f - (float2)p) * 16.0f);
    int4 a = texel(p.x, p.y) * (16 - w.x) + texel(p.x + 1, p.y) * w.x;
    int4 b = texel(p.x, p.y + 1) * (16 - w.x) + texel(p.x + 1, p.y + 1) * w.x;
    return (a * (16 - w.y) + b * w.y) >> 8;
}

int dither(int x, int y)
{
    uint i = (uint)((y & 3) * 4 + (x & 3)), n = ((i < 8 ? dither0 : dither1) >> ((i & 7) * 4)) & 0xF;
    return n >= 8 ? (int)n - 16 : (int)n;
}

struct POut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; };   // c1.a: the target's factor (dual-source blending)

POut shade(float4 col, float2 uv, float fog, int x, int y)
{
    POut o;
    int4 c = (int4)(col + 1.0f / 512.0f);
    if (textured) {
        int4 t = sample_tex(uv);
        int a = c.a;
        if (tex_func == 0) { c = clamp((c * t) >> 7, 0, 255); if (!tex_alpha) c.a = a; }
        else { c.rgb = t.rgb; if (tex_alpha) c.a = t.a; }
    }
    if (fog_on) { int f = (int)fog; c.rgb = (f * c.rgb + (255 - f) * (int3)fog_rgb) >> 8; }
    if (alpha_test && c.a <= alpha_ref) discard;
    float3 s = (float3)c.rgb;
    float k = (float)c.a / 128.0f, keep = 0.0f;   // keep: how much of the target stays
    if (blend == 1) {
        // the PS2 floors source and target shares together; what that takes on average comes off the source's
        int g = c.a == 0 ? 128 : min(c.a & -c.a, 128);
        s = s * k - 0.5f * (1.0f - (float)g / 128.0f);
        keep = 1.0f - k;
    } else if (blend == 2) { s = (float3)((c.rgb * c.a) >> 7); keep = 1.0f; }
    else if (blend == 3) s = (float3)min((c.rgb * c.a) >> 7, 255);
    else if (blend == 4) { s = (float3)((c.rgb * c.a) >> 7); keep = 1.0f; }   // the hardware subtracts it
    else if (blend == 5) { s = s * k; keep = -k; }                      // the hardware takes k * target off
    if (five_bit) {
        int d = (dither0 | dither1) ? dither(x, y) : 0;
        if (blend == 0 || blend == 3) s = (float3)(clamp((int3)s + d, 0, 255) & 0xF8);
        else s += blend == 4 ? 3.5f - (float)d : (float)d - 3.5f;   // blended by the hardware: the dither, and what truncation takes on average
    }
    if (set_alpha) c.a |= 0x80;
    o.c0 = float4((s + OFFSET * (1.0f - keep)) / SCALE, (float)(c.a & 0xFF) / 255.0f);
    o.c1 = float4(0, 0, 0, blend == 1 || blend == 5 ? k : 0.0f);
    return o;
}

POut ps_main(VOut i)
{
    return shade(i.col, i.uvq.xy / (i.uvq.z == 0.0f ? 1.0f : i.uvq.z), i.fog + 1.0f / 512.0f, (int)i.pos.x, (int)i.pos.y);
}

// ---- models: nr_model's constants, and per vertex up to NINF bones' shares of its place and normal ------------------

#ifndef NINF
#define NINF 1
#endif

cbuffer modelc : register(b1)
{
    float4 bone[64];             // blocks of 7: the 4 columns of the matrix for places, the 3 for normals
    float4 light[3];             // the light directions, by column
    float4 ambient, diffuse, colour_max;
    float4 view[4];              // two_step: from what bone gives to the screen
    float4 height[4];            // height fog's matrix
    float  height_k, height_b, depth_k, depth_b;   // depth fog: depth_b - depth_k * distance
    float2 clip_z, origin;       // two_step: nearest and farthest; origin: the target's corner in screen coordinates
    float  zscale; int two_step, height_fog; float fog_max;
    float4 point_colour, point_place;              // point_light: its strength is colour.w - place.w * distance
    int    point_light; int3 pad1_;
};

struct MIn {
    int2 st : TEXCOORD;          // 1 / 4096 of the texture
    int4 p[NINF] : POSITION;     // x y z, bone (its block's first row)
    int4 n[NINF] : NORMAL;       // x y z, weight (4096 = 1)
};
struct MOut {
    float4 pos : SV_Position;
    noperspective float4 col : COLOR;
    float2 fog : FOG;            // what depth and height give, not limited yet
    float2 uv : TEXCOORD;
    float2 clip : SV_ClipDistance;
};

MOut vs_model(MIn i)
{
    MOut o;
    float4 p = 0;
    float3 n = 0, nv = 0;
    [unroll] for (int k = 0; k < NINF; k++) {
        int b = i.p[k].w;
        float w = (float)i.n[k].w / 4096.0f;
        if (w != 0.0f) {
            p += (bone[b] * (float)i.p[k].x + bone[b + 1] * (float)i.p[k].y + bone[b + 2] * (float)i.p[k].z + bone[b + 3]) * w;
            nv += (bone[b].xyz * (float)i.n[k].x + bone[b + 1].xyz * (float)i.n[k].y + bone[b + 2].xyz * (float)i.n[k].z) * w;
            n += (bone[b + 4].xyz * (float)i.n[k].x + bone[b + 5].xyz * (float)i.n[k].y + bone[b + 6].xyz * (float)i.n[k].z) * w;
        }
    }
    n = light[0].xyz * n.x + light[1].xyz * n.y + light[2].xyz * n.z;
    float3 l = max(n, 0.0f);
    if (point_light) {           // the game's own formula: towards it over the distance squared, each part at most 1
        float3 d = point_place.xyz - p.xyz;
        float len = max(length(d), 1e-6f);
        float lit = dot(min(d / (len * len), 1.0f), nv);
        l += min(max(point_colour.rgb * lit, 0.0f) * max(point_colour.w - point_place.w * len, 0.0f), point_colour.rgb);
    }
    o.col = float4(floor(min(ambient.rgb + diffuse.rgb * l, colour_max.rgb)), floor(diffuse.a));
    float dist = p.w;
    o.clip = 1.0f;
    if (two_step) {
        dist = p.z;
        o.clip = float2(p.z - clip_z.x, clip_z.y - p.z);
        p = view[0] * p.x + view[1] * p.y + view[2] * p.z + view[3];
        if (point_light) dist = p.w;
    }
    o.fog.x = depth_b - depth_k * dist;
    o.fog.y = height_fog ? height_b - (height[0] * p.x + height[1] * p.y + height[2] * p.z + height[3] * p.w).y * height_k : 0.0f;
    o.uv = float2(i.st) / 4096.0f * float2(tw, th);
    // the game's screen places are in sixteenths of a pixel and whole depth steps, towards zero
    float3 s = p.xyz;
    if (p.w > 1e-3f) { s.xy = floor(p.xy / p.w * 16.0f) / 16.0f * p.w; s.z = floor(p.z / p.w) * p.w; }
    o.pos = float4(((s.x - origin.x * p.w) + 0.5f * p.w) / size.x * 2.0f - p.w,
                   p.w - ((s.y - origin.y * p.w) + 0.5f * p.w) / size.y * 2.0f, s.z * zscale, p.w);
    return o;
}

POut ps_model(MOut i)
{
    float f = max(min(i.fog.x, fog_max) + min(i.fog.y, 0.0f), 0.0f);
    return shade(i.col, i.uv, f + 1.0f / 512.0f, (int)i.pos.x, (int)i.pos.y);
}

// ---- the TV picture (nr_show): two buffers laid over each other, and depth pictures put into a depth target ----------

float4 vs_full(uint id : SV_VertexID) : SV_Position      // one triangle over the whole target
{
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p.x * 2.0f - 1.0f, 1.0f - p.y * 2.0f, 0.0f, 1.0f);
}

struct circ { int4 a, b, c; };           // a: on, bx, by, five_bit; b: dx, dy, magh, magv; c: dw, dh, opaque
cbuffer showc : register(b2)
{
    circ c0, c1;
    int  ref1, half_rows, fixed_alpha, alpha_;
    int  back_only; int3 back;
};
Texture2D<float4> show0 : register(t2);
Texture2D<float4> show1 : register(t3);

bool circ_pixel(circ c, circ r, Texture2D<float4> t, int2 p, out int4 v)
{
    int2 q = p * r.b.zw + r.b.xy - c.b.xy;
    float4 f;
    v = 0;
    if (!c.a.x || any(q < 0)) return false;
    q /= c.b.zw;
    if (any(q >= c.c.xy / c.b.zw)) return false;
    if (half_rows) q.y >>= 1;
    f = t.Load(int3((c.a.yz + q) & 2047, 0));
    v.rgb = c.a.w ? five_bits(f.rgb * SCALE - OFFSET) : (int3)clamp(round(f.rgb * SCALE - OFFSET), 0.0f, 255.0f);
    v.a = (int)round(f.a * 255.0f);
    if (c.a.w) v.a = v.a >= 128 ? 128 : 0;
    if (c.c.z) v.a = 128;
    return true;
}

float4 ps_show(float4 pos : SV_Position) : SV_Target
{
    int4 p1, p2;
    circ r = c0;
    if (ref1) r = c1;
    bool h1 = circ_pixel(c0, r, show0, (int2)pos.xy, p1), h2 = circ_pixel(c1, r, show1, (int2)pos.xy, p2);
    if (back_only || !h2) p2.rgb = back;
    if (h1) {
        int a = fixed_alpha ? alpha_ : min(p1.a * 2, 255);
        if (a < 255) { int3 v = p1.rgb * a + p2.rgb * (255 - a); p1.rgb = (v + 1 + (v >> 8)) >> 8; }
    } else p1.rgb = p2.rgb;
    return float4((float3)p1.rgb / 255.0f, 1.0f);
}

Texture2D<float> depth_in : register(t4);
float ps_depth(float4 pos : SV_Position) : SV_Depth { return depth_in.Load(int3(pos.xy, 0)); }
