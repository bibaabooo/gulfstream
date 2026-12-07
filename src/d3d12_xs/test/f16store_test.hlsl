// Kernel of f16store_test: binary32 words stored through a half-float Texture3D UAV (u0) and Texture2D UAV (u1) of
// R16G16B16A16_FLOAT, R16G16_FLOAT or R16_FLOAT (chans 4 / 2 / 1), the host side of a translated volume store's float
// arm (the translator stores asfloat(register) to a typed UAV declared float4; the bound view's format converts and
// drops the channels it lacks). Root: SRV t0 (input words), descriptor table u0..u1, 5 root constants b0.
// mode 0: texel i, channel c stores inputs[(i + c) % count] (every listed input passes through every channel).
// mode 1: texel i, channel c stores the word base + chans i + c (a contiguous slice of all 2^32 words).
// mode 2: texel i, channel c stores f16tof32 of the half (chans i + c) & 0xffff: the float arm of a translated d16 store
// up to translator 113, which loses NaN halves on the RTX 5080 (the control of mode 3).
// mode 3: the same halves widened by xl_half_to_float, the float arm since translator 114 (vol32): the text the
// translator emits (src/shader/xl_half_widen.hlsli), which must give every half back unchanged.
// Compiled as the translator compiles (xshader_api.cpp: cs_6_6, -Gis, -HV 2021).
ByteAddressBuffer inputs : register(t0);
RWTexture3D<float4> volume : register(u0);
RWTexture2D<float4> flat : register(u1);
cbuffer Args : register(b0) { uint base; uint count; uint mode; uint texels; uint chans; }
#define XL_HLSL_TEXT(...) __VA_ARGS__
#include "../../shader/xl_half_widen.hlsli"

[numthreads(256, 1, 1)] void cs(uint3 id : SV_DispatchThreadID) {
    const uint i = id.x;
    if (i >= texels) return;
    uint4 w;
    if (mode == 0) {
        w = uint4(inputs.Load(4 * (i % count)), inputs.Load(4 * ((i + 1) % count)),
                  inputs.Load(4 * ((i + 2) % count)), inputs.Load(4 * ((i + 3) % count)));
    } else {
        w = (base + chans * i) + uint4(0, 1, 2, 3);
    }
    const uint4 halves = (chans * i + uint4(0, 1, 2, 3)) & 0xffffu;
    const float4 v = mode == 2 ? f16tof32(halves) : mode == 3 ? xl_half_to_float(halves) : asfloat(w);
    volume[uint3(i & 1023, (i >> 10) & 1023, i >> 20)] = v;
    flat[uint2(i & 2047, i >> 11)] = v;
}
