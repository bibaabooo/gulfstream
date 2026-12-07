// Kernel of unormstore_test (vol32): binary32 words stored through an R8G8B8A8_UNORM Texture3D UAV (u0) and Texture2D
// UAV (u1), the host side of a translated volume store's float arm on such a view (asfloat(register) to a typed UAV:
// the bound view's format converts). Root: descriptor table u0..u1, 4 root constants b0.
// Texel i, channel c stores the word base + 4 i + c (a contiguous slice of all 2^32 words); mode 2 (--emulated): the
// value the translator's xl_unorm_8888 (src/shader/xl_unorm8.hlsli, the emitted text) makes of it.
// Compiled as the translator compiles (xshader_api.cpp: cs_6_6, -Gis, -HV 2021).
RWTexture3D<float4> volume : register(u0);
RWTexture2D<float4> flat : register(u1);
cbuffer Args : register(b0) { uint base; uint count; uint mode; uint texels; }
#define XL_HLSL_TEXT(...) __VA_ARGS__
#include "../../shader/xl_unorm8.hlsli"

[numthreads(256, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
    const uint i = id.x;
    if (i >= texels) return;
    float4 v = asfloat((base + 4 * i) + uint4(0, 1, 2, 3));
    if (mode == 2) v = xl_unorm_8888(v);   // the translator's selection (--emulated)
    volume[uint3(i & 1023, (i >> 10) & 1023, i >> 20)] = v;
    flat[uint2(i & 2047, i >> 11)] = v;
}
