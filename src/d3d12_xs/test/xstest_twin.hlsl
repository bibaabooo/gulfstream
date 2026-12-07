// xstest --depth-twin (xstest_twin.cpp): plain host DXIL by the translator's binding rule (src\shader\xs_rootsig.h:
// descriptor k of the table in root parameter i at register k, space 100 + i; a root view or root constants of
// parameter i at register 0, space 100 + i). One entry point per view type: each declares the one it uses.
//
// Compute (root signature A): parameter 0 a table of one UAV, parameter 1 a table of one SRV, parameter 2 a root UAV
// (raw buffer), parameter 3 four root constants.
cbuffer Args : register(b0, space103) { uint slice; uint size; uint pattern; uint offset; };

// The class pattern of the 1024-class fixture: every class 0..1023 on a 256 x 256 texture, 64 texels each.
uint class_of(uint x, uint y) { return (x + y * 256u) * 263u & 1023u; }

RWTexture2DArray<uint> codes : register(u0, space100);   // an R16_UINT view of the depth plane (its twin)
[numthreads(8, 8, 1)] void codes_cs(uint3 id : SV_DispatchThreadID) {   // every 16-bit code once: texel x + size y
    codes[uint3(id.xy, slice)] = ((id.x + id.y * size) ^ pattern) & 0xFFFFu;
}
[numthreads(8, 8, 1)] void checker_cs(uint3 id : SV_DispatchThreadID) {   // half the texels of one slice
    if (((id.x ^ id.y) & 1u) == 0) codes[uint3(id.xy, slice)] = (id.x * 3u + id.y * 5u + pattern) & 0xFFFFu;
}

RWTexture2DArray<float> depth32 : register(u0, space100);   // an R32_FLOAT view of a D32_FLOAT_S8X24 depth plane (check O)
[numthreads(8, 8, 1)] void depth32_cs(uint3 id : SV_DispatchThreadID) {   // half the texels: normal floats in [0.5, 1)
    if (((id.x ^ id.y) & 1u) == 0)
        depth32[uint3(id.xy, slice)] = asfloat(0x3F000000u | (((id.x + id.y * size) * 2654435761u ^ pattern) & 0x7FFFFFu));
}

RWTexture2DArray<float> class_codes : register(u0, space100);   // an R16_UNORM view (the title's format 56)
[numthreads(8, 8, 1)] void classes_cs(uint3 id : SV_DispatchThreadID) {   // the class codes, the title's way
    class_codes[uint3(id.xy, slice)] = class_of(id.x, id.y) / 65535.0;
}

RWTexture2DArray<uint> stencil : register(u0, space100);   // an R8_UINT view of plane 1 (the title's format 62)
[numthreads(8, 8, 1)] void stencil_write_cs(uint3 id : SV_DispatchThreadID) {
    stencil[uint3(id.xy, slice)] = (id.x ^ (id.y * 3u) ^ pattern) & 0xFFu;
}

Texture2DArray<uint4> stencil_view : register(t0, space101);   // X16_TYPELESS_G8_UINT (120)
RWByteAddressBuffer result : register(u0, space102);
[numthreads(8, 8, 1)] void stencil_read_cs(uint3 id : SV_DispatchThreadID) {
    // What the view gives, packed g | r << 8 | b << 16 | a << 24 (the stencil is G; R, B zero; A one).
    const uint4 v = stencil_view.Load(int4(id.xy, slice, 0));
    result.Store(offset + (id.x + id.y * size) * 4,
                 (v.g & 0xFFu) | (v.r & 0xFFu) << 8 | (v.b & 0xFFu) << 16 | (v.a & 0xFFu) << 24);
}

// Graphics (root signature B: parameter 0 four root constants). Mode 0: instance i is a one-texel quad over texel
// (i % size, i / size) at depth (i + bias) * asfloat(0x37800080); mode 1: one full-target rectangle at depth
// (first + bias) * asfloat(0x37800080). The pixel stage writes (code + 1) | bias << 20 into an R32_UINT target.
cbuffer DrawArgs : register(b0, space100) { uint draw_mode; uint first; uint draw_size; uint bias; };
struct VOut { float4 position : SV_Position; nointerpolation uint code : CODE; };
VOut quad_vs(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    const float2 corner = float2(vertex & 1u, vertex >> 1);   // a strip: (0,0) (1,0) (0,1) (1,1)
    uint code = first;
    float2 lo = 0, hi = 1;
    if (draw_mode == 0) {
        code = instance;
        const float2 texel = float2(instance % draw_size, instance / draw_size);
        lo = texel / draw_size;
        hi = (texel + 1) / draw_size;
    }
    const float2 uv = lerp(lo, hi, corner);
    VOut o;
    o.position = float4(uv.x * 2 - 1, 1 - uv.y * 2, (code + bias) * asfloat(0x37800080u), 1);
    o.code = code;
    return o;
}
uint quad_ps(VOut v) : SV_Target { return (v.code + 1) | bias << 20; }
