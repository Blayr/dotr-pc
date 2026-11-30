// fast_conv.hlsl - renderer=fast: between GS memory and the GPU's own surfaces (fast.c).
//   cs_load    a colour target from GS memory (frame buffer PSM -> R8G8B8A8_UINT)
//   cs_store   a colour target back to GS memory
//   cs_zstore  a depth buffer back to GS memory
//   vs_full / ps_zload   a depth buffer from GS memory (SV_Depth)
//   cs_tex     a texture decoded once (format, CLUT, TEXA) into R8G8B8A8_UINT
// Entry points chosen with -E; one file, one set of constants.
#include "gs_mem.hlsli"

cbuffer convc : register(b0)
{
    uint bp, bw, psm, w;
    uint h, zmax, cpsm, csa;
    uint clut_slot, ta0, ta1, aem;
    float zscale, pad0, pad1, pad2;
};

RWByteAddressBuffer memw : register(u0);
ByteAddressBuffer memr : register(t0);
StructuredBuffer<uint> cluts : register(t1);
RWTexture2D<uint4> surf_w : register(u1);
Texture2D<uint4> surf_r : register(t2);
Texture2D<float> depth_r : register(t3);

bool is16(uint p) { return p == PSMCT16 || p == PSMCT16S || p == PSMZ16 || p == PSMZ16S; }

uint mem_get(uint p, uint x, uint y)   // a frame / z buffer value (32 bits, or 16 in the low half)
{
    uint word, shift, mask;
    gs_locate(p, bp, bw, x, y, word, shift, mask);
    return (memr.Load(word * 4) >> shift) & mask;
}

// ---- colour targets ---------------------------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void cs_load(uint3 id : SV_DispatchThreadID)
{
    uint v, x = id.x, y = id.y;
    uint4 c;
    if (x >= w || y >= h) return;
    v = mem_get(psm, x, y);
    if (is16(psm)) c = uint4((v & 0x1F) << 3, ((v >> 5) & 0x1F) << 3, ((v >> 10) & 0x1F) << 3, (v & 0x8000) ? 0x80 : 0);
    else c = uint4(v & 0xFF, (v >> 8) & 0xFF, (v >> 16) & 0xFF, psm == PSMCT24 ? 0x80 : v >> 24);
    surf_w[uint2(x, y)] = c;
}

void mem_put(uint p, uint x, uint y, uint v)
{
    uint word, shift, mask, old;
    gs_locate(p, bp, bw, x, y, word, shift, mask);
    if (mask == 0xFFFFFFFFu) { memw.Store(word * 4, v); return; }
    memw.InterlockedAnd(word * 4, ~(mask << shift), old);   // 16-bit halves of one word: two threads
    memw.InterlockedOr(word * 4, (v & mask) << shift, old);
}

[numthreads(8, 8, 1)]
void cs_store(uint3 id : SV_DispatchThreadID)
{
    uint x = id.x, y = id.y;
    uint4 c;
    if (x >= w || y >= h) return;
    c = surf_r.Load(int3(x, y, 0));
    if (is16(psm)) {   // rounded: blended values carry the GS's truncation as a -3.5 bias (fast_draw.hlsl)
        uint3 q = min((c.rgb + 4) >> 3, 31u);
        mem_put(psm, x, y, q.r | (q.g << 5) | (q.b << 10) | ((c.a >> 7) << 15));
    }
    else mem_put(psm, x, y, c.r | (c.g << 8) | (c.b << 16) | (psm == PSMCT24 ? 0u : c.a << 24));
}

// ---- depth buffers ----------------------------------------------------------------------------------------------
[numthreads(8, 8, 1)]
void cs_zstore(uint3 id : SV_DispatchThreadID)
{
    uint x = id.x, y = id.y;
    float d, z;
    if (x >= w || y >= h) return;
    d = depth_r.Load(int3(x, y, 0));
    z = round(d / zscale);
    mem_put(psm, x, y, z >= (float)zmax ? zmax : (uint)z);
}

float4 vs_full(uint vid : SV_VertexID) : SV_Position
{
    float2 p = float2((vid << 1) & 2, vid & 2);   // one triangle over the whole target
    return float4(p.x * 2.0f - 1.0f, 1.0f - p.y * 2.0f, 0.0f, 1.0f);
}

float ps_zload(float4 pos : SV_Position) : SV_Depth
{
    return (float)mem_get(psm, (uint)pos.x, (uint)pos.y) * zscale;
}

// ---- textures ---------------------------------------------------------------------------------------------------
uint clut16(uint i) { return (cluts[clut_slot * 256 + (i >> 1)] >> ((i & 1) * 16)) & 0xFFFF; }

uint expand16(uint c)
{
    uint a;
    if (c & 0x8000) a = ta1;
    else a = (aem && !(c & 0x7FFF)) ? 0 : ta0;
    return ((c & 0x1F) << 3) | ((((c >> 5) & 0x1F) << 3) << 8) | ((((c >> 10) & 0x1F) << 3) << 16) | (a << 24);
}

uint clut_lookup(uint idx, bool is4)
{
    if (cpsm == PSMCT16 || cpsm == PSMCT16S) {
        uint i = is4 ? (csa * 16 + idx) & 511 : idx & 255;
        return expand16(clut16(i));
    } else {
        uint i = is4 ? ((csa & 15) * 16 + idx) & 255 : idx & 255;
        return clut16(i) | (clut16(i + 256) << 16);
    }
}

[numthreads(8, 8, 1)]
void cs_tex(uint3 id : SV_DispatchThreadID)
{
    uint x = id.x, y = id.y, v, t;
    if (x >= w || y >= h) return;
    v = mem_get(psm, x, y);
    switch (psm) {
    case PSMCT24: case PSMZ24: t = (v & 0xFFFFFF) | (((aem && !(v & 0xFFFFFF)) ? 0 : ta0) << 24); break;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: t = expand16(v); break;
    case PSMT8: case PSMT8H: t = clut_lookup(v, false); break;
    case PSMT4: case PSMT4HL: case PSMT4HH: t = clut_lookup(v, true); break;
    default: t = v; break;
    }
    surf_w[uint2(x, y)] = uint4(t & 0xFF, (t >> 8) & 0xFF, (t >> 16) & 0xFF, t >> 24);
}
