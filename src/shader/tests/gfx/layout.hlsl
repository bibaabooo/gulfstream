// own graphics test: an input layout of many formats and three input slots, one per-instance element (for the
// offline pipeline: the vertex fetch becomes input-assembler elements). The bench's vertex buffer (POSITION float3,
// COLOR float4, TEXCOORD float2, 36 bytes) is bound to slots 0, 1 and 2 and read here through other formats.
// gfx --layout POSITION:0:6:0:0;CA:0:28:0:12;CB:0:34:0:16;CC:0:12:0:20;CD:0:24:1:28;CE:0:18:1:0;CF:0:2:2:12:1;CG:0:37:1:8
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct VSIn {
    float3 pos : POSITION;
    float4 a : CA;   // R8G8B8A8_UNORM of the colour's first float
    float2 b : CB;   // R16G16_FLOAT
    uint4 c : CC;    // R16G16B16A16_UINT
    float4 d : CD;   // R10G10B10A2_UNORM, slot 1
    int2 e : CE;     // R32G32_SINT, slot 1
    float4 f : CF;   // R32G32B32A32_FLOAT, slot 2, per instance
    float2 g : CG;   // R16G16_SNORM, slot 1
};
struct VSOut { float4 pos : SV_Position; float4 a : A0; nointerpolation uint4 u : U0; float4 b : B0; };
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.a = i.a + float4(i.b, i.g) * 0.5;
    o.u = i.c + uint4(asuint(i.e), 0, 0);
    o.b = i.d + i.f;
    return o;
}
struct PSOut { float4 c : SV_Target0; uint4 u : SV_Target1; float4 b : SV_Target2; };
[RootSignature(RS)]
PSOut ps_main(VSOut i)
{
    PSOut o;
    o.c = i.a;
    o.u = i.u;
    o.b = i.b;
    return o;
}
