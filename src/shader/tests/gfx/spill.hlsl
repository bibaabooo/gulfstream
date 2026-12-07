// own graphics test: root arguments beyond 32 user registers (graphics spill: s[0:1] points at the dwords from 32 on, and
// in an offline vertex stage at the vertex buffer descriptors after them)
// gfx --targets f
#define RS "RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), RootConstants(num32BitConstants=20, b1), CBV(b0), CBV(b2), CBV(b3), CBV(b4), RootConstants(num32BitConstants=18, b5)"
cbuffer C : register(b0) { float4 offset_scale; float4 tint; };
cbuffer K : register(b1) { float4 k0, k1, k2, k3, k4; };
cbuffer C2 : register(b2) { float4 c2; };
cbuffer C3 : register(b3) { float4 c3; };
cbuffer C4 : register(b4) { float4 c4; };
cbuffer K5 : register(b5) { float4 k5; float2 k6; float4 kx[(18+3)/4]; };
struct VSIn { float3 pos : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 color : COLOR0; float2 uv : TEXCOORD0; };
[RootSignature(RS)]
VSOut vs_main(VSIn i)
{
    VSOut o;
    o.pos = float4(i.pos.xy * offset_scale.zw + offset_scale.xy, i.pos.z, 1.0);
    o.color = i.color * tint + c4 * 0.001 + k5 * 0.002 + k4 * 0.003;
    o.uv = i.uv + k6;
    return o;
}
[RootSignature(RS)]
float4 ps_main(VSOut i) : SV_Target0 { return i.color + c4 * 0.01 + k5 * 0.02 + float4(k6, i.uv) + k4 * 0.5 + c3; }
