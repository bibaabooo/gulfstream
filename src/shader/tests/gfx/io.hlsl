// own graphics test: pixel inputs of every interpolation kind, many parameters, the pixel position as floats and
// as integers, the front face (for the offline pipeline: SPI_PS_INPUT_ENA/CNTL, POS_FIXED_PT)
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0)"
// gfx --targets f,u
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut {
    float4 pos : SV_Position;
    float4 a : A0;
    centroid float4 b : B0;
    sample float2 c : C0;
    noperspective float4 d : D0;
    nointerpolation uint4 e : E0;
    noperspective centroid float3 f : F0;
    float g : G0;
    nointerpolation float4 h : H0;
};
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0 + i.pos.z);
    o.a = i.color * tint;
    o.b = float4(i.uv, i.uv.yx * 3.0);
    o.c = i.uv * 7.0 - 1.0;
    o.d = i.color.wzyx;
    o.e = uint4(asuint(i.pos.x), asuint(i.uv.y), 17, asuint(i.color.z) >> 3);
    o.f = i.pos * 2.0;
    o.g = i.uv.x + i.uv.y;
    o.h = float4(i.color.xy, i.uv);
    return o;
}
struct PSOut { float4 c : SV_Target0; uint4 u : SV_Target1; };
[RootSignature(RS)]
PSOut ps_main(VSOut i, bool front : SV_IsFrontFace)
{
    PSOut o;
    o.c = i.a + i.b * 0.5 + float4(i.c, i.g, 0) + i.d * 0.25 + float4(i.f, 1) + i.h + i.pos * 0.001;
    uint2 p = (uint2)i.pos.xy;
    o.u = uint4(i.e.xy ^ p, i.e.z + (front ? 1 : 0), i.e.w + p.x * 1000 + p.y);
    return o;
}
