// own graphics test 5: several render targets (float and uint), depth export, the position and front-face
// inputs, a flat (nointerpolation) input
// gfx --targets f,f,u --depth
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), CBV(b0)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; nointerpolation uint id : ID0; };
struct PSOut { float4 c0 : SV_Target0; float4 c1 : SV_Target1; uint4 c2 : SV_Target2; float depth : SV_Depth; };
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.color = i.color * tint;
    o.uv = i.uv;
    o.id = (uint)(i.color.x * 255.0) * 3 + 7;
    return o;
}
[RootSignature(RS)]
PSOut ps_main(VSOut i, bool ff : SV_IsFrontFace)
{
    PSOut o;
    o.c0 = i.color * float4(i.uv, 1.0, 1.0);
    o.c1 = float4(i.pos.xy, i.pos.z, i.pos.w);
    o.c2 = uint4(i.id, ff ? 1 : 2, (uint)i.pos.x, (uint)i.pos.y);
    o.depth = i.pos.z * 0.5 + 0.25;
    return o;
}
