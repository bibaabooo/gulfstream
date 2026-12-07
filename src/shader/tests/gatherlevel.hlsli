// Gathers at a level (translator 109, README.md "Gathers at a level"): the console compiler's XB_GatherLevel<C> is
// image_gather4_l / image_gather4_l_o, which the host has no instruction for (D3D gather4 uses the view's top level).
// t1 is a 64 x 37 texture with all 7 levels (xshader_gputest --gather-levels F: 64, 32, .. 1 by 37, 18, 9, 4, 2, 1, 1),
// its texels random bits per level. The reference is the host's OWN Gather on a view of the one level the console
// selects (t2 .. t8, MostDetailedMip = level): footprint, address modes, border colour, format and component mapping
// are the host texture unit's, at the level D3D11.3 7.18.11 gives (max(MinLOD, min(MaxLOD, LOD + MipLODBias)), then
// the view's levels). The translation fetches the four texels with Load and picks the footprint by the host
// unit's measured rule (emit_hlsl.cpp xl_gather_left), so every footprint here must agree bit for bit with the unit's.
// Coordinates: texel centres of the level plus e / 4096 texel for e in {-2048 (corner), -9, -8 (the rounding tie of
// 16.8 fixed point), -7, 0, 7, 8, 2047}, exact in binary32 along U (power-of-two widths) and rounding in the product
// along V (heights 37, 18, 9: times 1 / h in binary32); texels from 2 before the edge to 2 past it; random coordinates
// in [-2, 2);
// NaN, +-inf, 1e30, -15. Levels: whole numbers -3 .. 9 (v_cvt_f32_i32), +-inf (v_cndmask of a constant), and the
// title's max(0, ceil(log2(x)) - 1) of random bits (NaN from the log becomes 0 at v_max_f32). Three immediate samplers:
// border / border transparent black (linear, MaxLOD 12), clamp / border opaque white (point, MaxLOD unbounded),
// border / clamp opaque black (linear, MinLOD 1, MaxLOD 4, MipLODBias 1); no offset and four constant offsets in
// [-8, 7]. Each thread hashes all 4 x 15 gathered values (FNV-1a: one differing value changes the hash).
// dispatch 64 1 1
#define RS "DescriptorTable(SRV(t0, numDescriptors=9), UAV(u0)), " \
           "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_BORDER, addressV=TEXTURE_ADDRESS_BORDER, borderColor=STATIC_BORDER_COLOR_TRANSPARENT_BLACK, maxLOD=12.0, maxAnisotropy=1), " \
           "StaticSampler(s1, filter=FILTER_MIN_MAG_MIP_POINT, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_BORDER, borderColor=STATIC_BORDER_COLOR_OPAQUE_WHITE, maxAnisotropy=1), " \
           "StaticSampler(s2, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_BORDER, addressV=TEXTURE_ADDRESS_CLAMP, borderColor=STATIC_BORDER_COLOR_OPAQUE_BLACK, minLOD=1.0, maxLOD=4.0, mipLODBias=1.0, maxAnisotropy=1)"
StructuredBuffer<uint> input : register(t0);
Texture2D<float4> tex : register(t1);
SamplerState S0 : register(s0);
SamplerState S1 : register(s1);
SamplerState S2 : register(s2);
RWStructuredBuffer<uint> output : register(u0);

#ifdef XL_HOST
Texture2D<float4> lv[7] : register(t2);
// D3D11.3 7.18.11 with the sampler's MinLOD, MaxLOD, MipLODBias; then the view's 7 levels
uint level_of(float level, float minl, float maxl, float bias) { return (uint)min(max(minl, min(maxl, level + bias)), 6.0); }
#define G0(S, MINL, MAXL, BIAS, uv, l) lv[NonUniformResourceIndex(level_of(l, MINL, MAXL, BIAS))].XL_GATHER(S, uv)
#define G(S, MINL, MAXL, BIAS, uv, l, o) lv[NonUniformResourceIndex(level_of(l, MINL, MAXL, BIAS))].XL_GATHER(S, uv, o)
#else
#define G0(S, MINL, MAXL, BIAS, uv, l) tex.XL_XGATHER(S, uv, l)
#define G(S, MINL, MAXL, BIAS, uv, l, o) tex.XL_XGATHER(S, uv, l, o)
#endif

uint fnv(uint h, float4 g) {
    h = (h ^ asuint(g.x)) * 0x01000193u;
    h = (h ^ asuint(g.y)) * 0x01000193u;
    h = (h ^ asuint(g.z)) * 0x01000193u;
    return (h ^ asuint(g.w)) * 0x01000193u;
}

int delta(uint k) {
    return k == 0 ? -2048 : k == 1 ? -9 : k == 2 ? -8 : k == 3 ? -7 : k == 4 ? 0 : k == 5 ? 7 : k == 6 ? 8 : 2047;
}

// 1 / h for the heights of the levels, rounded to binary32 (constants: both compilers multiply by the same number)
float inv_height(uint h) {
    return h == 37 ? asfloat(0x3d5d67c9u) : h == 18 ? asfloat(0x3d638e39u) : h == 9 ? asfloat(0x3de38e39u) :
           h == 4 ? 0.25 : h == 2 ? 0.5 : 1.0;
}

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    const uint t = id.x, seed = input[t], r = t * 0x9e3779b1u;
    const uint L = min((t >> 6) & 7, 6u);
    const uint w = 64u >> L, hh = max(37u >> L, 1u);
    const int e = delta((t >> 9) & 7), f = delta(((t >> 9) + (t >> 3)) & 7);
    // texels from 2 before the edge to 2 past it (no division: the console compiler's would be refused for other reasons)
    const int ku = (int)(((t & 63) * (w + 4)) >> 6) - 2, kv = (int)((((t * 7) & 63) * (hh + 4)) >> 6) - 2;
    // U: (k + 0.5 + e / 4096) / w, exact (w a power of two: 2^-12 / w built from its exponent)
    float u = (float)(4096 * ku + 2048 + e) * asfloat((115u - (6u - L)) << 23);
    // V: (k + 0.5 + f / 4096) times 1 / h rounded: the product V * h rounds in binary32 near the texel boundaries
    precise float v = (float)(4096 * kv + 2048 + f) * (1.0 / 4096.0);
    v = v * inv_height(hh);
    const uint pick = (r >> 8) & 7, special = (r >> 11) & 63;
    if (pick == 0) u = (float)(int)(seed & 0xffffffu) * (1.0 / 4194304.0) - 2.0;
    if (pick == 1) v = (float)(int)(seed >> 8) * (1.0 / 4194304.0) - 2.0;
    if (special == 0) u = asfloat(0x7fc00000u);
    if (special == 1) v = asfloat(0x7f800000u);
    if (special == 2) u = asfloat(0xff800000u);
    if (special == 3) v = 1.0e30;
    if (special == 4) u = -15.0;
    const uint lsel = (r >> 17) & 15;
    float level = (float)((int)L + (int)((t >> 12) & 1) - (lsel == 0 ? 3 : 0) + (lsel == 1 ? 2 : 0));
    if (lsel == 2) level = asfloat(0x7f800000u);
    if (lsel == 3) level = asfloat(0xff800000u);
    if ((t & 7) == 3) level = max(0.0, ceil(log2(asfloat(seed))) - 1.0);
    const float2 uv = float2(u, v);
    uint h = 0x811c9dc5u;
    h = fnv(h, G0(S0, 0.0, 12.0, 0.0, uv, level));
    h = fnv(h, G(S0, 0.0, 12.0, 0.0, uv, level, int2(2, 0)));
    h = fnv(h, G(S0, 0.0, 12.0, 0.0, uv, level, int2(-8, 7)));
    h = fnv(h, G(S0, 0.0, 12.0, 0.0, uv, level, int2(7, -8)));
    h = fnv(h, G(S0, 0.0, 12.0, 0.0, uv, level, int2(-1, -1)));
    h = fnv(h, G0(S1, 0.0, 3.402823466e+38, 0.0, uv, level));
    h = fnv(h, G(S1, 0.0, 3.402823466e+38, 0.0, uv, level, int2(2, 0)));
    h = fnv(h, G(S1, 0.0, 3.402823466e+38, 0.0, uv, level, int2(-8, 7)));
    h = fnv(h, G(S1, 0.0, 3.402823466e+38, 0.0, uv, level, int2(7, -8)));
    h = fnv(h, G(S1, 0.0, 3.402823466e+38, 0.0, uv, level, int2(-1, -1)));
    h = fnv(h, G0(S2, 1.0, 4.0, 1.0, uv, level));
    h = fnv(h, G(S2, 1.0, 4.0, 1.0, uv, level, int2(2, 0)));
    h = fnv(h, G(S2, 1.0, 4.0, 1.0, uv, level, int2(-8, 7)));
    h = fnv(h, G(S2, 1.0, 4.0, 1.0, uv, level, int2(7, -8)));
    h = fnv(h, G(S2, 1.0, 4.0, 1.0, uv, level, int2(-1, -1)));
    output[t] = h;
}
